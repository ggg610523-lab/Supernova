#include "wallpaper_switcher.h"

#include <X11/keysym.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <sstream>

#include "apps.h"
#include "compositor.h"
#include "i18n.h"
#include "imageload.h"
#include "text.h"
#include "theme.h"

namespace wm {
namespace {

constexpr int kThumbMax = 1080;   // longest side of a cached preview
constexpr double kHoldOpenMs = 520.0;

bool regularFile(const std::string& path) {
    struct stat st {};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool directory(const std::string& path) {
    struct stat st {};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> readLines(const std::string& path) {
    std::vector<std::string> out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (!line.empty() && line[0] != '#') out.push_back(line);
    }
    return out;
}

std::string joinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (const std::string& line : lines) {
        out += line;
        out += '\n';
    }
    return out;
}

std::string libraryPath() { return configPath("wallpaper-library"); }

// Adds a path once, preserving insertion order. Returns true when it was new.
bool addLibraryPath(const std::string& path) {
    if (path.empty()) return false;
    std::vector<std::string> lines = readLines(libraryPath());
    if (std::find(lines.begin(), lines.end(), path) != lines.end()) return false;
    lines.push_back(path);
    writeFileAtomic(libraryPath(), joinLines(lines));
    return true;
}

std::string prettyName(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base.resize(dot);
    for (char& c : base) {
        if (c == '_' || c == '-') c = ' ';
    }
    if (!base.empty() && base[0] >= 'a' && base[0] <= 'z')
        base[0] = char(base[0] - 'a' + 'A');
    return base;
}

std::string shellQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

}  // namespace

void WallpaperSwitcher::init(const std::string& assetDir) {
    assetDir_ = assetDir;
    bundledPath_ = assetDir + "/wallpaper/wallpaper.png";
    // The library folder is where images copied in by hand are found even before
    // the picker has ever been used. Creating it is the one write init does.
    const std::string dir = configPath("wallpapers");
    if (!dir.empty() && !directory(dir)) mkdir(dir.c_str(), 0755);
    favorites_ = readLines(configPath("wallpaper-favorites"));
}

// ------------------------------------------------------------------ library

void WallpaperSwitcher::refresh() {
    entries_.clear();
    std::vector<std::string> paths;

    const auto add = [&](const std::string& raw) {
        const std::string path = trim(raw);
        if (!regularFile(path) || !isWallpaperImage(path)) return;
        if (std::find(paths.begin(), paths.end(), path) != paths.end()) return;
        paths.push_back(path);
    };

    currentPath_ = loadWallpaperPath();
    add(currentPath_);

    for (const std::string& line : readLines(libraryPath())) add(line);
    for (const std::string& line : favorites_) add(line);

    // Anything dropped straight into the wallpapers folder, in name order.
    const std::string dir = configPath("wallpapers");
    if (directory(dir)) {
        std::vector<std::string> here;
        if (DIR* d = opendir(dir.c_str())) {
            while (dirent* e = readdir(d)) {
                if (e->d_name[0] == '.') continue;
                here.push_back(dir + "/" + e->d_name);
            }
            closedir(d);
        }
        std::sort(here.begin(), here.end());
        for (const std::string& p : here) add(p);
    }

    // The bundled photograph is always the last card, so the gallery can never
    // be empty.
    add(bundledPath_);

    entries_.reserve(paths.size());
    for (const std::string& path : paths) {
        Entry e;
        e.path = path;
        e.bundled = path == bundledPath_;
        e.name = e.bundled ? i18n::tr("Supernova") : prettyName(path);
        entries_.push_back(std::move(e));
    }
    rebuildShown();
}

void WallpaperSwitcher::rebuildShown() {
    shown_.clear();
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!favoriteOnly_) {
            shown_.push_back(int(i));
            continue;
        }
        const auto& fav = favorites_;
        if (std::find(fav.begin(), fav.end(), entries_[i].path) != fav.end())
            shown_.push_back(int(i));
    }
    if (!shown_.empty())
        index_ = clampi(index_, 0, int(shown_.size()) - 1);
    else
        index_ = 0;
}

const WallpaperSwitcher::Thumb* WallpaperSwitcher::thumbFor(const std::string& path) const {
    const auto it = thumbs_.find(path);
    return it == thumbs_.end() ? nullptr : &it->second;
}

void WallpaperSwitcher::loadThumb(Compositor& comp, const std::string& path) {
    if (path.empty()) return;
    auto it = thumbs_.find(path);
    if (it != thumbs_.end() && (it->second.loaded || it->second.failed)) return;

    Thumb t;
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
    if (!loadImageScaled(path, kThumbMax, &rgba, &w, &h, &t.fullW, &t.fullH)) {
        t.failed = true;
        thumbs_[path] = t;
        return;
    }
    comp.uploadTexture(&t.tex, rgba.data(), w, h);
    t.w = w;
    t.h = h;
    t.loaded = t.tex != 0;
    t.failed = !t.loaded;
    thumbs_[path] = t;
}

bool WallpaperSwitcher::addToLibrary(const std::string& path) {
    return addLibraryPath(path);
}

// --------------------------------------------------------------------- open

bool WallpaperSwitcher::open(int screenW, int screenH, const std::string& focusPath) {
    screenW_ = std::max(320, screenW);
    screenH_ = std::max(240, screenH);
    refresh();

    // A focus path wins (the picker just returned it); otherwise start on the
    // wallpaper the desktop is actually showing.
    std::string want = focusPath.empty() ? currentPath_ : focusPath;
    int found = -1;
    for (size_t i = 0; i < shown_.size(); ++i) {
        if (entries_[size_t(shown_[i])].path == want) {
            found = int(i);
            break;
        }
    }
    if (found < 0 && favoriteOnly_) {
        favoriteOnly_ = false;
        rebuildShown();
        for (size_t i = 0; i < shown_.size(); ++i) {
            if (entries_[size_t(shown_[i])].path == want) {
                found = int(i);
                break;
            }
        }
    }
    if (found < 0 && !shown_.empty()) {
        for (size_t i = 0; i < shown_.size(); ++i) {
            if (entries_[size_t(shown_[i])].path == currentPath_) {
                found = int(i);
                break;
            }
        }
    }
    index_ = found >= 0 ? found : 0;
    scroll_ = double(index_);
    scrollSpring_.adopt(scroll_, true);

    open_ = true;
    closing_ = false;
    openAnim_ = 0.0;
    openSpring_.adopt(0.0, true);
    dragging_ = dragArmed_ = false;
    dragIndex_ = -1;
    dragVel_ = 0.0;
    pendingApply_.clear();
    selectPath_ = focusPath;
    toast_.clear();
    toastUntil_ = 0.0;
    lastTick_ = 0.0;
    return true;
}

void WallpaperSwitcher::close() {
    if (!open_ && openAnim_ <= 0.001) return;
    open_ = false;
    closing_ = true;
    dragging_ = dragArmed_ = false;
    dragIndex_ = -1;
}

bool WallpaperSwitcher::takeApply(std::string* path) {
    if (pendingApply_.empty()) return false;
    if (path) *path = pendingApply_;
    pendingApply_.clear();
    return true;
}

bool WallpaperSwitcher::takeReopen() {
    if (!reopen_) return false;
    reopen_ = false;
    return true;
}

// ------------------------------------------------------------------ geometry

WallpaperSwitcher::Metrics WallpaperSwitcher::metricsFor(int screenW, int screenH) const {
    Metrics m;
    double aspect = double(screenW) / double(std::max(1, screenH));
    aspect = std::clamp(aspect, 1.15, 2.2);
    const int maxCardH = int(double(screenH) * 0.56);
    int w = int(double(maxCardH) * aspect);
    const int maxW = int(double(screenW) * 0.62);
    w = std::min(w, maxW);
    w = std::max(160, w);
    m.cardW = w;
    m.cardH = std::max(120, int(double(w) / aspect));
    m.stride = int(double(w) * 1.18);
    m.centerX = screenW / 2;
    m.centerY = int(double(screenH) * 0.52);
    m.aspect = float(aspect);
    return m;
}

Rect WallpaperSwitcher::cardRect(int i, const Metrics& m) const {
    const double d = double(i) - scroll_;
    const double dc = std::min(2.2, std::abs(d));
    const double reveal = 0.94 + 0.06 * clamp01(openAnim_);
    const double scale = (1.0 - std::min(0.26, dc * 0.14)) * reveal;
    const int w = std::max(24, int(std::lround(double(m.cardW) * scale)));
    const int h = std::max(18, int(std::lround(double(m.cardH) * scale)));
    const int x = int(std::lround(double(m.centerX) + d * double(m.stride) - double(w) / 2.0));
    const int y = int(std::lround(double(m.centerY) + dc * 12.0 - double(h) / 2.0 +
                                  (1.0 - clamp01(openAnim_)) * 26.0));
    return Rect{x, y, w, h};
}

void WallpaperSwitcher::visibleRange(int screenW, int* first, int* last) const {
    if (shown_.empty()) {
        *first = 0;
        *last = -1;
        return;
    }
    const Metrics m = metricsFor(screenW, screenH_);
    const double reach = double(screenW) / double(std::max(1, m.stride)) + 1.2;
    *first = clampi(int(std::floor(scroll_ - reach)), 0, int(shown_.size()) - 1);
    *last = clampi(int(std::ceil(scroll_ + reach)), 0, int(shown_.size()) - 1);
}

int WallpaperSwitcher::cardAt(int x, int y, int screenW, int screenH) const {
    if (shown_.empty()) return -1;
    const Metrics m = metricsFor(screenW, screenH);
    int first = 0, last = -1;
    visibleRange(screenW, &first, &last);
    int best = -1;
    double bestD = 1e9;
    for (int i = first; i <= last; ++i) {
        if (!cardRect(i, m).contains(x, y)) continue;
        const double d = std::abs(double(i) - scroll_);
        if (d < bestD) {
            bestD = d;
            best = i;
        }
    }
    return best;
}

// -------------------------------------------------------------------- input

WallpaperSwitcher::Press WallpaperSwitcher::press(int x, int y, unsigned button) {
    if (!active()) return Press::Ignored;
    if (!open_ || closing_) return Press::Handled;

    if (button == Button4) {
        axis(1.0);
        return Press::Handled;
    }
    if (button == Button5) {
        axis(-1.0);
        return Press::Handled;
    }
    if (button == Button3) {
        // A right click is the "put it away" gesture on both mouse and pen.
        close();
        return Press::Handled;
    }
    if (button != Button1) return Press::Handled;

    if (closeRect_.contains(x, y)) {
        close();
        return Press::Handled;
    }
    if (addRect_.contains(x, y)) {
        // The picker is a real client; the sheet has to go away so the dialog is
        // visible and can take the pointer and keyboard.
        const std::string mailbox = configPath("wallpaper-add");
        const std::string command =
            "tmp=$(mktemp) && zenity --file-selection --multiple --title='Add Wallpapers' "
            "--file-filter='Images | *.png *.jpg *.jpeg *.bmp *.tga' > \"$tmp\" && "
            "mv \"$tmp\" " + shellQuote(mailbox) + " || rm -f \"$tmp\"";
        close();
        addPending_ = true;
        launchApp(command);
        return Press::OpenedPicker;
    }
    if (allRect_.contains(x, y)) {
        if (favoriteOnly_) {
            favoriteOnly_ = false;
            rebuildShown();
            scroll_ = double(index_);
            scrollSpring_.adopt(scroll_, true);
        }
        return Press::Handled;
    }
    if (favRect_.contains(x, y)) {
        if (!favoriteOnly_) {
            favoriteOnly_ = true;
            rebuildShown();
            scroll_ = double(index_);
            scrollSpring_.adopt(scroll_, true);
        }
        return Press::Handled;
    }
    if (shown_.empty()) return Press::Handled;

    if (heartRect_.contains(x, y)) {
        toggleFavorite();
        return Press::Handled;
    }
    if (trashRect_.contains(x, y)) {
        removeSelected();
        return Press::Handled;
    }
    if (setRect_.contains(x, y)) {
        applyIndex(index_);
        return Press::Handled;
    }

    dragArmed_ = true;
    dragging_ = false;
    dragStartX_ = x;
    dragStartY_ = y;
    dragStartScroll_ = scroll_;
    dragIndex_ = cardAt(x, y, screenW_, screenH_);
    lastDragX_ = x;
    lastDragMs_ = nowMs();
    dragVel_ = 0.0;
    pressButton_ = int(button);
    return Press::Handled;
}

bool WallpaperSwitcher::motion(int x, int y) {
    if (!active()) return false;
    bool changed = false;

    int hb = -1;
    if (open_ && !closing_) {
        if (closeRect_.contains(x, y)) hb = 0;
        else if (addRect_.contains(x, y)) hb = 1;
        else if (heartRect_.contains(x, y) && !shown_.empty()) hb = 2;
        else if (trashRect_.contains(x, y) && !shown_.empty()) hb = 3;
        else if (setRect_.contains(x, y) && !shown_.empty()) hb = 4;
        else if (allRect_.contains(x, y)) hb = 5;
        else if (favRect_.contains(x, y)) hb = 6;
    }
    if (hb != hoverButton_) {
        hoverButton_ = hb;
        changed = true;
    }
    const int hc = open_ ? cardAt(x, y, screenW_, screenH_) : -1;
    if (hc != hoverCard_) {
        hoverCard_ = hc;
        changed = true;
    }

    if (dragArmed_) {
        const int dx = x - dragStartX_;
        const int dy = y - dragStartY_;
        if (!dragging_ && std::abs(dx) > 6 && std::abs(dx) >= std::abs(dy))
            dragging_ = true;
        if (dragging_ && !shown_.empty()) {
            const Metrics m = metricsFor(screenW_, screenH_);
            const double last = double(std::max(0, int(shown_.size()) - 1));
            double s = dragStartScroll_ - double(dx) / double(std::max(1, m.stride));
            if (s < 0.0) s = -motion::rubberBand(-s, 0.9, 0.55);
            else if (s > last) s = last + motion::rubberBand(s - last, 0.9, 0.55);
            scroll_ = s;
            scrollSpring_.adopt(s, false);

            const double now = nowMs();
            const double dt = (now - lastDragMs_) / 1000.0;
            if (dt > 0.001) {
                const double vx = double(x - lastDragX_) / dt;
                dragVel_ = dragVel_ * 0.65 + vx * 0.35;
                lastDragX_ = x;
                lastDragMs_ = now;
            }
            changed = true;
        }
    }
    return changed;
}

bool WallpaperSwitcher::release(int x, int y) {
    if (!active()) return false;
    const bool armed = dragArmed_;
    dragArmed_ = false;
    pressButton_ = -1;
    if (!open_) return true;

    if (dragging_) {
        dragging_ = false;
        if (!shown_.empty()) {
            const Metrics m = metricsFor(screenW_, screenH_);
            const double perSec = -dragVel_ / double(std::max(1, m.stride));
            const double predicted = scroll_ + perSec * 0.12;
            index_ = clampi(int(std::lround(predicted)), 0, int(shown_.size()) - 1);
            scrollSpring_.adopt(scroll_, false);
            scrollSpring_.velocity = std::clamp(perSec * 0.85, -14.0, 14.0);
        }
        dragVel_ = 0.0;
    } else if (armed && dragIndex_ >= 0) {
        // A press that never became a swipe is the tap that applies a face.
        applyIndex(dragIndex_);
    }
    dragIndex_ = -1;
    return true;
}

bool WallpaperSwitcher::axis(double delta) {
    if (!active() || !open_ || shown_.empty()) return false;
    const int step = delta > 0.0 ? 1 : -1;
    index_ = clampi(index_ + step, 0, int(shown_.size()) - 1);
    if (!dragging_) scrollSpring_.adopt(scroll_, false);
    return true;
}

bool WallpaperSwitcher::key(int sym) {
    if (!active() || !open_ || closing_) return false;
    if (sym == XK_Escape) {
        close();
        return true;
    }
    if (shown_.empty()) return true;
    if (sym == XK_Left || sym == XK_Up) {
        index_ = clampi(index_ - 1, 0, int(shown_.size()) - 1);
        return true;
    }
    if (sym == XK_Right || sym == XK_Down) {
        index_ = clampi(index_ + 1, 0, int(shown_.size()) - 1);
        return true;
    }
    if (sym == XK_Return || sym == XK_KP_Enter || sym == XK_space) {
        applyIndex(index_);
        return true;
    }
    if (sym == XK_Delete || sym == XK_BackSpace) {
        removeSelected();
        return true;
    }
    if (sym == XK_f || sym == XK_F) {
        toggleFavorite();
        return true;
    }
    return false;
}

// -------------------------------------------------------------------- actions

void WallpaperSwitcher::applyIndex(int i) {
    if (i < 0 || i >= int(shown_.size())) return;
    const Entry& e = entries_[size_t(shown_[size_t(i)])];
    pendingApply_ = e.path;
    index_ = i;
    // The sheet fades onto the newly baked wallpaper; the manager applies it on
    // the same tick the path is taken.
    close();
}

void WallpaperSwitcher::toggleFavorite() {
    if (shown_.empty() || index_ < 0 || index_ >= int(shown_.size())) return;
    const std::string path = entries_[size_t(shown_[size_t(index_)])].path;
    auto it = std::find(favorites_.begin(), favorites_.end(), path);
    if (it == favorites_.end()) {
        favorites_.push_back(path);
        showToast(i18n::tr("Added to Favorites"), nowMs());
    } else {
        favorites_.erase(it);
        showToast(i18n::tr("Removed from Favorites"), nowMs());
    }
    writeFileAtomic(configPath("wallpaper-favorites"), joinLines(favorites_));
    if (favoriteOnly_) {
        const int keep = index_;
        rebuildShown();
        if (shown_.empty()) {
            index_ = 0;
            scroll_ = 0.0;
            scrollSpring_.adopt(0.0, true);
        } else {
            index_ = clampi(keep, 0, int(shown_.size()) - 1);
        }
    }
}

void WallpaperSwitcher::removeSelected() {
    if (shown_.empty() || index_ < 0 || index_ >= int(shown_.size())) return;
    const Entry e = entries_[size_t(shown_[size_t(index_)])];
    if (e.bundled) {
        showToast(i18n::tr("The bundled wallpaper can't be removed"), nowMs());
        return;
    }

    std::vector<std::string> lib = readLines(libraryPath());
    lib.erase(std::remove(lib.begin(), lib.end(), e.path), lib.end());
    writeFileAtomic(libraryPath(), joinLines(lib));

    favorites_.erase(std::remove(favorites_.begin(), favorites_.end(), e.path),
                     favorites_.end());
    writeFileAtomic(configPath("wallpaper-favorites"), joinLines(favorites_));

    if (e.path == currentPath_) {
        currentPath_ = bundledPath_;
        pendingApply_ = bundledPath_;
    }

    const int keep = index_;
    refresh();
    if (shown_.empty()) {
        index_ = 0;
        scroll_ = 0.0;
        scrollSpring_.adopt(0.0, true);
    } else {
        index_ = clampi(keep, 0, int(shown_.size()) - 1);
        scroll_ = double(index_);
        scrollSpring_.adopt(scroll_, true);
    }
    showToast(i18n::tr("Removed from the wallpaper library"), nowMs());
}

void WallpaperSwitcher::showToast(const std::string& msg, double nowMs) {
    toast_ = msg;
    toastUntil_ = nowMs + 2400.0;
}

bool WallpaperSwitcher::processPicker() {
    const std::string mailbox = configPath("wallpaper-add");
    if (!regularFile(mailbox)) return false;
    std::ifstream in(mailbox);
    std::stringstream buffer;
    buffer << in.rdbuf();
    in.close();
    unlink(mailbox.c_str());

    std::string data = buffer.str();
    std::vector<std::string> picked;
    std::string current;
    for (char c : data) {
        if (c == '|' || c == '\n' || c == '\0') {
            if (!current.empty()) picked.push_back(trim(current));
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty()) picked.push_back(trim(current));

    std::string last;
    int added = 0;
    for (const std::string& path : picked) {
        if (!regularFile(path) || !isWallpaperImage(path)) continue;
        addToLibrary(path);
        last = path;
        ++added;
    }
    addPending_ = false;
    if (added <= 0) return false;

    favoriteOnly_ = false;
    selectPath_ = last;
    refresh();
    reopen_ = true;
    showToast(i18n::tf("%d added", added), nowMs());
    return true;
}

// --------------------------------------------------------------------- tick

bool WallpaperSwitcher::tick(double now, Compositor& comp, int screenW, int screenH) {
    bool dirty = false;
    if (screenW > 0) screenW_ = screenW;
    if (screenH > 0) screenH_ = screenH;

    if (processPicker()) dirty = true;

    if (!active()) {
        if (toastUntil_ > 0.0 && now > toastUntil_) toast_.clear();
        lastTick_ = now;
        return dirty;
    }

    double dt = lastTick_ > 0.0 ? (now - lastTick_) / 1000.0 : 1.0 / 60.0;
    lastTick_ = now;
    dt = std::clamp(dt, 1.0 / 240.0, 1.0 / 30.0);

    const double openTarget = open_ ? 1.0 : 0.0;
    if (openSpring_.value != openAnim_) openSpring_.adopt(openAnim_, true);
    if (!openSpring_.settled(openTarget)) {
        openSpring_.configureIOS(0.40, 0.86);
        openSpring_.step(openTarget, dt);
        openAnim_ = clamp01(openSpring_.value);
        dirty = true;
    } else if (openAnim_ != openTarget) {
        openAnim_ = openTarget;
        dirty = true;
    }
    if (!open_ && openAnim_ <= 0.001) {
        openAnim_ = 0.0;
        closing_ = false;
    }

    if (open_ && !shown_.empty()) {
        const double goal = double(index_);
        if (!dragging_) {
            if (scrollSpring_.value != scroll_) scrollSpring_.adopt(scroll_, true);
            if (!scrollSpring_.settled(goal)) {
                scrollSpring_.configureIOS(0.50, 0.88);
                scrollSpring_.step(goal, dt);
                scroll_ = scrollSpring_.value;
                dirty = true;
            } else if (scroll_ != goal) {
                scroll_ = goal;
                dirty = true;
            }
        }

        // Decode at most one preview per tick, nearest first, so a large folder
        // never makes the opening frames stutter.
        if (!closing_) {
            const int n = int(shown_.size());
            bool loaded = false;
            for (int radius = 0; radius <= 2 && !loaded; ++radius) {
                for (int sign = -1; sign <= 1 && !loaded; sign += 2) {
                    const int i = index_ + sign * radius;
                    if (i < 0 || i >= n) continue;
                    const std::string& path = entries_[size_t(shown_[size_t(i)])].path;
                    auto it = thumbs_.find(path);
                    if (it != thumbs_.end() && (it->second.loaded || it->second.failed))
                        continue;
                    loadThumb(comp, path);
                    loaded = true;
                }
                if (radius == 0) loaded = loaded;  // the centre is tried first
            }
            if (!loaded && index_ >= 0 && index_ < n) {
                const std::string& path = entries_[size_t(shown_[size_t(index_)])].path;
                auto it = thumbs_.find(path);
                if (it == thumbs_.end() || (!it->second.loaded && !it->second.failed))
                    loadThumb(comp, path);
            }
            if (loaded) dirty = true;
        }
    }

    if (toastUntil_ > 0.0) {
        if (now > toastUntil_) {
            toast_.clear();
            toastUntil_ = 0.0;
            dirty = true;
        } else {
            dirty = true;
        }
    }
    return dirty;
}

// --------------------------------------------------------------------- draw

void WallpaperSwitcher::drawCircleButton(Compositor& comp, const Rect& r, bool hot,
                                         bool liquidGlass, const GlassSettings& glass,
                                         float alpha) {
    if (liquidGlass) {
        LiquidGlassParams gp;
        gp.blurAmount = glass.blur;
        gp.refraction = glass.refraction;
        gp.chromAberration = glass.chromAberration;
        gp.edgeHighlight = glass.edgeHighlight;
        gp.specular = glass.specular;
        gp.fresnel = glass.fresnel;
        gp.zRadius = glass.zRadius;
        gp.saturation = glass.saturation;
        gp.brightness = glass.brightness;
        gp.cornerRadius = float(r.h) * 0.5f;
        gp.opacity = alpha;
        gp.shadowOpacity = glass.shadowOpacity * 0.35f;
        gp.button = true;
        gp.hovered = hot;
        comp.drawLiquidGlass(r, gp);
        comp.drawRect(r, float(r.h) * 0.5f, Color{0.f, 0.f, 0.f, 1.f}, 0.18f * alpha);
    } else {
        comp.drawAcrylic(r, float(r.h) * 0.5f, theme::kTaskbarTint,
                         theme::kTaskbarTintOpacity + (hot ? 0.06f : 0.f),
                         theme::kShellLine, alpha, theme::kTaskbarSaturate);
    }
}

void WallpaperSwitcher::drawPill(Compositor& comp, const Rect& r, bool hot, bool liquidGlass,
                                 const GlassSettings& glass, float alpha) {
    if (liquidGlass) {
        LiquidGlassParams gp;
        gp.blurAmount = glass.blur;
        gp.refraction = glass.refraction;
        gp.chromAberration = glass.chromAberration;
        gp.edgeHighlight = glass.edgeHighlight;
        gp.specular = glass.specular;
        gp.fresnel = glass.fresnel;
        gp.zRadius = glass.zRadius;
        gp.saturation = glass.saturation;
        gp.brightness = glass.brightness;
        gp.cornerRadius = float(r.h) * 0.5f;
        gp.opacity = alpha;
        gp.shadowOpacity = glass.shadowOpacity * 0.40f;
        gp.button = true;
        gp.hovered = hot;
        comp.drawLiquidGlass(r, gp);
        comp.drawRect(r, float(r.h) * 0.5f, Color{0.f, 0.f, 0.f, 1.f}, 0.16f * alpha);
    } else {
        comp.drawAcrylic(r, float(r.h) * 0.5f, theme::kTaskbarTint,
                         theme::kTaskbarTintOpacity + (hot ? 0.06f : 0.f),
                         theme::kShellLine, alpha, theme::kTaskbarSaturate);
    }
}

void WallpaperSwitcher::drawCloseGlyph(Compositor& comp, const Rect& r, const Color& c,
                                       float alpha) {
    const int len = int(double(r.w) * 0.36);
    const int th = std::max(2, int(double(r.w) * 0.075));
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    comp.drawRectRotated(cx, cy, len, th, 0.785398f, float(th) * 0.5f, c, alpha);
    comp.drawRectRotated(cx, cy, len, th, -0.785398f, float(th) * 0.5f, c, alpha);
}

void WallpaperSwitcher::drawPlusGlyph(Compositor& comp, const Rect& r, const Color& c,
                                      float alpha) {
    const int len = int(double(r.w) * 0.44);
    const int th = std::max(2, int(double(r.w) * 0.07));
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    comp.drawRect(Rect{cx - len / 2, cy - th / 2, len, th}, float(th) * 0.5f, c, alpha);
    comp.drawRect(Rect{cx - th / 2, cy - len / 2, th, len}, float(th) * 0.5f, c, alpha);
}

void WallpaperSwitcher::drawHeart(Compositor& comp, const Rect& r, const Color& c,
                                  float alpha) {
    // Two lobes and a rotated square: the classic heart, drawn from the shell's
    // primitives so it does not depend on a symbol font being installed.
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    const int lobeR = std::max(3, int(double(r.w) * 0.13));
    const int side = lobeR * 2;
    comp.drawRect(Rect{cx - lobeR * 2, cy - lobeR * 2, side, side}, float(lobeR), c, alpha);
    comp.drawRect(Rect{cx, cy - lobeR * 2, side, side}, float(lobeR), c, alpha);
    comp.drawRectRotated(cx, cy, side, side, 0.785398f, 2.f, c, alpha);
}

void WallpaperSwitcher::drawTrash(Compositor& comp, const Rect& r, const Color& c,
                                  float alpha) {
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    const int bodyW = int(double(r.w) * 0.36);
    const int bodyH = int(double(r.h) * 0.34);
    const int lidW = int(double(r.w) * 0.46);
    const int th = std::max(2, int(double(r.w) * 0.055));
    comp.drawRect(Rect{cx - lidW / 2, cy - bodyH / 2 - th * 2, lidW, th}, float(th) * 0.5f, c,
                  alpha);
    comp.drawRect(Rect{cx - th * 2, cy - bodyH / 2 - th * 2 - th * 2, th * 4, th},
                  float(th) * 0.5f, c, alpha);
    comp.drawRect(Rect{cx - bodyW / 2, cy - bodyH / 2, bodyW, bodyH}, float(th), c, alpha);
}

void WallpaperSwitcher::drawCheck(Compositor& comp, const Rect& r, const Color& c,
                                  float alpha) {
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    const int th = std::max(2, int(double(r.w) * 0.07));
    comp.drawRectRotated(cx - r.w / 8, cy + r.h / 12, int(r.w * 0.28), th, 0.785398f,
                         float(th) * 0.5f, c, alpha);
    comp.drawRectRotated(cx + r.w / 8, cy - r.h / 14, int(r.w * 0.44), th, -0.785398f,
                         float(th) * 0.5f, c, alpha);
}

void WallpaperSwitcher::draw(Compositor& comp, Text& text, int screenW, int screenH,
                             bool liquidGlass, const GlassSettings& glass) {
    if (!active()) return;
    screenW_ = std::max(320, screenW);
    screenH_ = std::max(240, screenH);
    const float a = float(easeOutCubic(clamp01(openAnim_)));
    if (a <= 0.001f) return;

    const int W = screenW_, H = screenH_;
    const Color white{1.f, 1.f, 1.f, 1.f};
    const Color ink{1.f, 1.f, 1.f, 0.94f};
    const Color muted{1.f, 1.f, 1.f, 0.55f};
    const Color faint{1.f, 1.f, 1.f, 0.32f};

    // A blurred, dimmed copy of the live wallpaper, not a flat grey: the sheet
    // reads as the desktop zooming back while the faces come forward.
    comp.drawAcrylic(Rect{0, 0, W, H}, 0.f, Color{0.f, 0.f, 0.f, 1.f}, 0.68f,
                     Color{0.f, 0.f, 0.f, 0.f}, a, 1.12f);
    comp.drawGradient(Rect{0, 0, W, H}, 0.f, Color{0.f, 0.f, 0.f, 0.18f},
                      Color{0.f, 0.f, 0.f, 0.58f}, a);

    const auto centered = [&](const std::string& s, int px, Weight w, const Color& c, int cx,
                              int cy, float alpha) {
        if (s.empty()) return;
        const TextTex t = text.get(s, px, w);
        if (!t.tex) return;
        comp.drawText(t, Rect{cx - t.w / 2, cy - t.h / 2, t.w, t.h}, c, alpha);
    };
    const auto measure = [&](const std::string& s, int px, Weight w) {
        return text.measure(s, px, w);
    };

    const int rise = int((1.0f - a) * 18.0f);

    // ---- top bar
    closeRect_ = Rect{28, 26 + rise, 44, 44};
    drawCircleButton(comp, closeRect_, hoverButton_ == 0, liquidGlass, glass, a);
    drawCloseGlyph(comp, closeRect_, ink, a);

    const std::string addLabel = i18n::tr("Add");
    const int addTextW = measure(addLabel, 13, Weight::Medium);
    const int addW = std::max(96, addTextW + 58);
    addRect_ = Rect{W - 28 - addW, 26 + rise, addW, 44};
    drawPill(comp, addRect_, hoverButton_ == 1, liquidGlass, glass, a);
    const Rect addIcon{addRect_.x + 16, addRect_.y + 12, 20, 20};
    drawPlusGlyph(comp, addIcon, ink, a);
    const TextTex addTex = text.get(addLabel, 13, Weight::Medium);
    if (addTex.tex)
        comp.drawText(addTex, Rect{addIcon.right() + 8,
                                   addRect_.y + (addRect_.h - addTex.h) / 2, addTex.w,
                                   addTex.h},
                      ink, a);

    centered(i18n::tr("Wallpapers"), 22, Weight::Bold, ink, W / 2, 48 + rise, a);

    // ---- filters
    const std::string allLabel = i18n::tr("All");
    const std::string favLabel = i18n::tr("Favorites");
    const int allW = std::max(58, measure(allLabel, 13, Weight::Medium) + 34);
    const int favW = std::max(88, measure(favLabel, 13, Weight::Medium) + 34);
    const int gap = 8;
    const int filtersW = allW + gap + favW;
    const int fy = 84 + rise;
    allRect_ = Rect{W / 2 - filtersW / 2, fy, allW, 34};
    favRect_ = Rect{allRect_.right() + gap, fy, favW, 34};

    drawPill(comp, allRect_, hoverButton_ == 5, liquidGlass, glass, a);
    if (!favoriteOnly_)
        comp.drawRect(allRect_, 17.f, white, 0.20f * a);
    centered(allLabel, 13, Weight::Medium, favoriteOnly_ ? ink : white, allRect_.x + allRect_.w / 2,
             allRect_.y + allRect_.h / 2, a);
    drawPill(comp, favRect_, hoverButton_ == 6, liquidGlass, glass, a);
    if (favoriteOnly_)
        comp.drawRect(favRect_, 17.f, white, 0.20f * a);
    centered(favLabel, 13, Weight::Medium, favoriteOnly_ ? white : ink,
             favRect_.x + favRect_.w / 2, favRect_.y + favRect_.h / 2, a);

    const Metrics m = metricsFor(W, H);

    // ---- the carousel
    if (shown_.empty()) {
        const std::string title = favoriteOnly_ ? i18n::tr("No favorites yet")
                                                : i18n::tr("No wallpapers yet");
        const std::string sub = favoriteOnly_
                                    ? i18n::tr("Tap the heart on a wallpaper to keep it here.")
                                    : i18n::tr("Use Add to bring pictures into the library.");
        centered(title, 22, Weight::Bold, ink, W / 2, m.centerY - 8, a);
        centered(sub, 13, Weight::Regular, muted, W / 2, m.centerY + 24, a);
    } else {
        int first = 0, last = -1;
        visibleRange(W, &first, &last);
        std::vector<std::pair<double, int>> order;
        order.reserve(size_t(std::max(0, last - first + 1)));
        for (int i = first; i <= last; ++i) {
            const double d = std::abs(double(i) - scroll_);
            if (d <= 2.4) order.emplace_back(d, i);
        }
        std::sort(order.begin(), order.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });

        const double now = nowMs();
        for (const auto& item : order) {
            const int i = item.second;
            const double dc = item.first;
            const bool sel = dc < 0.5;
            const Rect r = cardRect(i, m);
            const float alpha = a * float(std::max(0.0, 1.0 - dc * 0.30));
            if (alpha <= 0.01f) continue;
            const float radius =
                std::clamp(float(std::min(r.w, r.h)) * 0.085f, 14.f, 46.f);

            // Soft shadow under every card, strongest on the face in front.
            for (int s = 1; s <= 16; ++s) {
                const float t = float(s) / 17.0f;
                comp.drawRect(Rect{r.x + 6, r.y + r.h - 5 + s, r.w - 12, 1}, 0.f,
                              Color{0.f, 0.f, 0.f, 1.f},
                              0.16f * alpha * (1.f - t) * (1.f - t));
            }
            if (sel) {
                // A crisp white rim, the watchOS "this is the face" highlight.
                comp.drawRect(r.inflated(3), radius + 3.f, white, 0.72f * a);
            }

            const Entry& e = entries_[size_t(shown_[size_t(i)])];
            const Thumb* th = thumbFor(e.path);
            if (th && th->loaded && th->tex && th->w > 0 && th->h > 0) {
                float u0 = 0.f, v0 = 0.f, u1 = 1.f, v1 = 1.f;
                const float srcAspect = float(th->w) / float(th->h);
                const float dstAspect = float(r.w) / float(std::max(1, r.h));
                if (srcAspect > dstAspect) {
                    const float frac = dstAspect / srcAspect;
                    u0 = (1.f - frac) * 0.5f;
                    u1 = 1.f - u0;
                } else if (srcAspect < dstAspect) {
                    const float frac = srcAspect / dstAspect;
                    v0 = (1.f - frac) * 0.5f;
                    v1 = 1.f - v0;
                }
                comp.drawTexUV(th->tex, r, u0, v0, u1, v1, radius, white, alpha, true, false);
            } else {
                comp.drawGradient(r, radius, rgb(0x2A2A30), rgb(0x121216), alpha);
                const float pulse =
                    0.30f + 0.18f * float(0.5 + 0.5 * std::sin(now / 420.0 + i));
                comp.drawRect(r.inflated(-r.w / 5), radius * 0.8f, white, pulse * alpha);
            }

            if (!sel) {
                // Side faces sit back in the dark rather than competing.
                comp.drawRect(r, radius, Color{0.f, 0.f, 0.f, 1.f},
                              0.30f * float(std::min(1.0, dc)) * a);
            } else {
                // A whisper of a sheen so the centre reads as lit glass.
                comp.drawRect(Rect{r.x, r.y, r.w, r.h / 2}, radius,
                              Color{1.f, 1.f, 1.f, 1.f}, 0.035f * a);
                if (!e.path.empty() && e.path == currentPath_) {
                    const int bw = 74, bh = 23;
                    const Rect badge{r.x + 12, r.y + 12, bw, bh};
                    comp.drawRect(badge, float(bh) * 0.5f, Color{0.f, 0.f, 0.f, 0.52f}, a);
                    const TextTex bt = text.get(i18n::tr("Current"), 11, Weight::Medium);
                    if (bt.tex)
                        comp.drawText(bt, Rect{badge.x + (bw - bt.w) / 2,
                                               badge.y + (bh - bt.h) / 2, bt.w, bt.h},
                                      white, a * 0.9f);
                }
            }
        }

        // ---- name, resolution and dots under the carousel
        if (index_ >= 0 && index_ < int(shown_.size())) {
            const Entry& e = entries_[size_t(shown_[size_t(index_)])];
            const int infoY = std::min(m.centerY + m.cardH / 2 + 20, H - 150);
            centered(e.name, 18, Weight::Medium, ink, W / 2, infoY, a);
            const Thumb* th = thumbFor(e.path);
            if (th && th->loaded && th->fullW > 0) {
                const std::string res = std::to_string(th->fullW) + " \u00D7 " +
                                        std::to_string(th->fullH);
                centered(res, 12, Weight::Regular, muted, W / 2, infoY + 22, a);
            }
        }

        const int n = int(shown_.size());
        const int dotsY = std::min(m.centerY + m.cardH / 2 + 47, H - 112);
        const int active = clampi(int(std::lround(scroll_)), 0, std::max(0, n - 1));
        if (n <= 12) {
            const int gapDots = 15;
            const int total = (n - 1) * gapDots;
            for (int i = 0; i < n; ++i) {
                const int dx = W / 2 - total / 2 + i * gapDots;
                if (i == active) {
                    comp.drawRect(Rect{dx - 6, dotsY - 3, 12, 6}, 3.f, white, 0.94f * a);
                } else {
                    comp.drawRect(Rect{dx - 3, dotsY - 3, 6, 6}, 3.f, white, 0.34f * a);
                }
            }
        } else {
            centered(std::to_string(active + 1) + " / " + std::to_string(n), 12, Weight::Medium,
                     muted, W / 2, dotsY, a);
        }
    }

    // ---- bottom controls
    const int bottomY = H - (H < 640 ? 54 : 64);
    const int setH = 46;
    const int setW = std::max(184, measure(i18n::tr("Set Wallpaper"), 14, Weight::Medium) + 56);
    setRect_ = Rect{W / 2 - setW / 2, bottomY, setW, setH};
    heartRect_ = Rect{setRect_.x - 22 - 46, bottomY, 46, setH};
    trashRect_ = Rect{setRect_.right() + 22, bottomY, 46, setH};

    const bool usable = !shown_.empty();
    drawPill(comp, setRect_, hoverButton_ == 4, liquidGlass, glass, usable ? a : 0.4f * a);
    centered(i18n::tr("Set Wallpaper"), 14, Weight::Medium, usable ? ink : faint,
             setRect_.x + setRect_.w / 2, setRect_.y + setRect_.h / 2, a);

    if (usable) {
        drawCircleButton(comp, heartRect_, hoverButton_ == 2, liquidGlass, glass, a);
        bool fav = false;
        if (index_ >= 0 && index_ < int(shown_.size())) {
            const std::string& p = entries_[size_t(shown_[size_t(index_)])].path;
            fav = std::find(favorites_.begin(), favorites_.end(), p) != favorites_.end();
        }
        drawHeart(comp, heartRect_,
                  fav ? Color{1.f, 0.37f, 0.48f, 1.f} : Color{1.f, 1.f, 1.f, 0.62f}, a);
        drawCircleButton(comp, trashRect_, hoverButton_ == 3, liquidGlass, glass, a);
        drawTrash(comp, trashRect_, ink, a);
    }

    // ---- toast
    if (!toast_.empty() && nowMs() < toastUntil_) {
        const double left = (toastUntil_ - nowMs()) / 2400.0;
        const float ta = float(std::clamp(left * 3.0, 0.0, 1.0));
        const int tw = measure(toast_, 12, Weight::Medium) + 36;
        const int th = 34;
        const Rect r{W / 2 - tw / 2, bottomY - 52, tw, th};
        comp.drawAcrylic(r, float(th) * 0.5f, theme::kTaskbarTint, 0.90f, theme::kShellLine,
                         a * ta, theme::kTaskbarSaturate);
        centered(toast_, 12, Weight::Medium, ink, W / 2, r.y + th / 2, a * ta);
    }
}

// ------------------------------------------------------------------- apply

bool applyWallpaper(Compositor& comp, const std::string& path, std::string* error) {
    if (path.empty()) return false;

    const size_t dot = path.find_last_of('.');
    std::string ext = dot == std::string::npos ? std::string() : path.substr(dot + 1);
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    bool needsCache = ext != "png";
    for (char c : path) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            // The config file stores one path token; a space would truncate it.
            needsCache = true;
            break;
        }
    }

    std::string target = path;
    if (needsCache) {
        target = configPath("wallpaper-current.png");
        if (target.empty() || !convertImageToPng(path, target)) {
            if (error) *error = "could not decode " + path;
            return false;
        }
    }

    const std::string cfg = configPath("wallpaper");
    if (!cfg.empty()) writeFileAtomic(cfg, target + "\n");
    // Remember what the user chose even if it came from outside the library.
    addLibraryPath(path);
    return comp.setWallpaper(target, error);
}

}  // namespace wm
