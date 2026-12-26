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
#include <compositor.h>
#include "i18n.h"
#include "imageload.h"
#include "text.h"
#include "theme.h"

namespace wm {
#ifdef WIN11WM_WAYLAND
// The Wayland build has no Xlib Button constants; match the shell's own enum.
constexpr unsigned Button1 = 1, Button2 = 2, Button3 = 3, Button4 = 4, Button5 = 5;
#endif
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

// Curated desktop theme palettes. A theme is a wallpaper plus a stable
// accent, a three-colour palette and a light/dark mode, derived from its path
// so the same picture always comes back as the same theme across restarts.
struct ThemePalette {
    uint32_t accent;
    uint32_t swatch[3];
    bool light;
};
constexpr ThemePalette kThemePalettes[] = {
    {0x4CC2FF, {0x0A84FF, 0x5E5CE6, 0x32D74B}, false},  // Supernova Blue
    {0xFF9F0A, {0xFF9F0A, 0xFF375F, 0xBF5AF2}, false},  // Ember
    {0x30D158, {0x30D158, 0x64D2FF, 0x0A84FF}, false},  // Forest
    {0xBF5AF2, {0xBF5AF2, 0xFF375F, 0xFFD60A}, false},  // Violet
    {0x0A84FF, {0x0A84FF, 0x64D2FF, 0xE5E5EA}, true},   // Daylight
    {0xFFD60A, {0xFFD60A, 0xFF9F0A, 0xFF453A}, true},   // Sandstone
};
constexpr int kThemePaletteCount = int(sizeof(kThemePalettes) / sizeof(kThemePalettes[0]));

const ThemePalette& themePaletteFor(const std::string& path, bool bundled) {
    if (bundled) return kThemePalettes[0];
    uint32_t h = 2166136261u;
    for (unsigned char c : path) {
        h ^= c;
        h *= 16777619u;
    }
    return kThemePalettes[1 + (h % uint32_t(kThemePaletteCount - 1))];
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

int galleryColumns(int screenW) {
    if (screenW >= 1480) return 5;
    if (screenW < 700) return 2;
    if (screenW < 1000) return 3;
    return 4;
}

// Walks one picture folder a couple of levels deep and appends wallpaper
// images. Hidden files and duplicates are skipped, and the list is capped so
// opening the gallery stays fast on a full Pictures directory.
void collectGalleryImages(const std::string& dir, int depth, std::vector<std::string>* out,
                          std::set<std::string>& seen) {
    constexpr size_t kMaxGallery = 120;
    if (dir.empty() || out->size() >= kMaxGallery || !directory(dir)) return;
    std::vector<std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            names.emplace_back(e->d_name);
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
        if (out->size() >= kMaxGallery) break;
        const std::string path = dir + "/" + name;
        if (directory(path)) {
            if (depth > 0) collectGalleryImages(path, depth - 1, out, seen);
            continue;
        }
        if (!regularFile(path) || !isWallpaperImage(path)) continue;
        if (seen.insert(path).second) out->push_back(path);
    }
}

}  // namespace

void WallpaperSwitcher::init(const std::string& assetDir) {
    assetDir_ = assetDir;
    bundledPath_ = assetDir + "/wallpaper/wallpaper.png";
    // The library folder is where images copied in by hand are found even before
    // the picker has ever been used. Creating it is the one write init does.
    const std::string dir = configPath("wallpapers");
    if (!dir.empty() && !directory(dir)) mkdir(dir.c_str(), 0755);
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
        const ThemePalette& pal = themePaletteFor(path, e.bundled);
        e.mode = pal.light ? theme::Mode::Light : theme::Mode::Dark;
        e.accent = pal.accent;
        for (int k = 0; k < 3; ++k) e.palette[k] = pal.swatch[k];
        entries_.push_back(std::move(e));
    }
    shown_.clear();
    for (size_t i = 0; i < entries_.size(); ++i) shown_.push_back(int(i));
    if (!shown_.empty())
        index_ = clampi(index_, 0, int(shown_.size()) - 1);
    else
        index_ = 0;
}

const WallpaperSwitcher::Thumb* WallpaperSwitcher::thumbFor(const std::string& path) const {
    const auto it = thumbs_.find(path);
    return it == thumbs_.end() ? nullptr : &it->second;
}

void WallpaperSwitcher::preload(Compositor& comp) {
    refresh();
    for (const Entry& e : entries_) loadThumb(comp, e.path);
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
    openMotion_.beginOpen();
    dragging_ = dragArmed_ = false;
    dragIndex_ = -1;
    dragVel_ = 0.0;
    pendingApply_.clear();
    selectPath_ = focusPath;
    gallery_ = false;
    galleryAnim_ = 0.0;
    gallerySpring_.adopt(0.0, true);
    galleryScroll_ = 0;
    hoverGallery_ = -1;
    galleryRects_.clear();
    toast_.clear();
    toastUntil_ = 0.0;
    lastTick_ = 0.0;
    return true;
}

void WallpaperSwitcher::close() {
    if (!open_ && openAnim_ <= 0.001) return;
    open_ = false;
    openMotion_.beginClose();
    closing_ = true;
    gallery_ = false;
    galleryAnim_ = 0.0;
    gallerySpring_.adopt(0.0, true);
    dragging_ = dragArmed_ = false;
    dragIndex_ = -1;
}

void WallpaperSwitcher::openGallery() {
    galleryPaths_.clear();
    std::set<std::string> seen;
    constexpr size_t kMaxGallery = 120;

    const auto add = [&](const std::string& path) {
        if (galleryPaths_.size() >= kMaxGallery) return;
        if (!regularFile(path) || !isWallpaperImage(path)) return;
        if (seen.insert(path).second) galleryPaths_.push_back(path);
    };

    // Library wallpapers first so the current set is easy to jump back to.
    for (const Entry& e : entries_) add(e.path);

    const std::string wallpapersDir = configPath("wallpapers");
    if (!wallpapersDir.empty()) collectGalleryImages(wallpapersDir, 1, &galleryPaths_, seen);
    if (!assetDir_.empty()) collectGalleryImages(assetDir_ + "/wallpaper", 2, &galleryPaths_, seen);

    if (const char* home = std::getenv("HOME")) {
        const std::string h(home);
        collectGalleryImages(h + "/Pictures", 2, &galleryPaths_, seen);
        collectGalleryImages(h + "/Downloads", 1, &galleryPaths_, seen);
        collectGalleryImages(h + "/.local/share/backgrounds", 1, &galleryPaths_, seen);
    }
    collectGalleryImages("/usr/share/backgrounds", 1, &galleryPaths_, seen);
    collectGalleryImages("/usr/share/wallpapers", 1, &galleryPaths_, seen);

    galleryScroll_ = 0;
    galleryMaxScroll_ = 0;
    hoverGallery_ = -1;
    gallery_ = true;
}

bool WallpaperSwitcher::takeApply(std::string* path, theme::Mode* mode,
                                  uint32_t* accent) {
    if (pendingApply_.empty()) return false;
    if (path) *path = pendingApply_;
    if (mode) *mode = pendingMode_;
    if (accent) *accent = pendingAccent_;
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
    const double reveal = watchScale(openAnim_);
    // Centre card is full size; neighbours settle at 82%.
    double scale = (1.0 - std::min(0.18, dc * 0.18)) * reveal;
    if (!open_ && closing_ && dc < 0.5)
        scale += (1.0 - clamp01(openAnim_)) * 0.06;  // selected card expands away
    const int w = std::max(24, int(std::lround(double(m.cardW) * scale)));
    const int h = std::max(18, int(std::lround(double(m.cardH) * scale)));
    const int x = int(std::lround(double(m.centerX) + d * double(m.stride) - double(w) / 2.0));
    const int y = int(std::lround(double(m.centerY) + dc * 12.0 - double(h) / 2.0 +
                                  watchRise(openAnim_)));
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
        if (gallery_ || galleryAnim_ > 0.001) {
            gallery_ = false;
            hoverGallery_ = -1;
        } else {
            openGallery();
        }
        return Press::Handled;
    }
    if (gallery_ && galleryAnim_ > 0.35) {
        for (size_t i = 0; i < galleryRects_.size() && i < galleryPaths_.size(); ++i) {
            const Rect& r = galleryRects_[i];
            if (r.w <= 0 || !r.contains(x, y)) continue;
            const std::string path = galleryPaths_[i];
            addToLibrary(path);
            selectPath_ = path;
            refresh();
            int found = -1;
            for (size_t k = 0; k < shown_.size(); ++k) {
                if (entries_[size_t(shown_[k])].path == path) {
                    found = int(k);
                    break;
                }
            }
            if (found >= 0) {
                index_ = found;
                scroll_ = double(index_);
                scrollSpring_.adopt(scroll_, true);
            }
            gallery_ = false;
            hoverGallery_ = -1;
            showToast(i18n::tf("%d added", 1), nowMs());
            return Press::Handled;
        }
        return Press::Handled;
    }
    // While the gallery is fading out, do not let clicks reach the carousel
    // underneath it.
    if (galleryAnim_ > 0.001) return Press::Handled;
    if (shown_.empty()) return Press::Handled;

    if (editRect_.contains(x, y)) {
        editSelected();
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
        else if (editRect_.contains(x, y) && !shown_.empty()) hb = 2;
        else if (trashRect_.contains(x, y) && !shown_.empty()) hb = 3;
        else if (setRect_.contains(x, y) && !shown_.empty()) hb = 4;
    }
    if (hb != hoverButton_) {
        hoverButton_ = hb;
        changed = true;
    }
    const int hc = open_ && !gallery_ ? cardAt(x, y, screenW_, screenH_) : -1;
    if (hc != hoverCard_) {
        hoverCard_ = hc;
        changed = true;
    }
    int hg = -1;
    if (open_ && gallery_) {
        for (size_t i = 0; i < galleryRects_.size(); ++i) {
            const Rect& r = galleryRects_[i];
            if (r.w > 0 && r.contains(x, y)) {
                hg = int(i);
                break;
            }
        }
    }
    if (hg != hoverGallery_) {
        hoverGallery_ = hg;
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
        // A press that never became a swipe is the tap that applies a theme.
        applyIndex(dragIndex_);
    } else if (armed) {
        // A click on the empty backdrop dismisses the selector.
        close();
    }
    dragIndex_ = -1;
    return true;
}

bool WallpaperSwitcher::axis(double delta) {
    if (!active() || !open_) return false;
    if (gallery_) {
        galleryScroll_ = clampi(galleryScroll_ + (delta > 0.0 ? 120 : -120), 0,
                                std::max(0, galleryMaxScroll_));
        return true;
    }
    if (shown_.empty()) return false;
    const int step = delta > 0.0 ? 1 : -1;
    index_ = clampi(index_ + step, 0, int(shown_.size()) - 1);
    if (!dragging_) scrollSpring_.adopt(scroll_, false);
    return true;
}

bool WallpaperSwitcher::key(int sym) {
    if (!active() || !open_ || closing_) return false;
    if (gallery_ || galleryAnim_ > 0.001) {
        if (sym == XK_Escape) {
            gallery_ = false;
            hoverGallery_ = -1;
            return true;
        }
        if (!gallery_) return true;
        if (sym == XK_Up || sym == XK_Left) {
            galleryScroll_ = clampi(galleryScroll_ - 120, 0, std::max(0, galleryMaxScroll_));
            return true;
        }
        if (sym == XK_Down || sym == XK_Right) {
            galleryScroll_ = clampi(galleryScroll_ + 120, 0, std::max(0, galleryMaxScroll_));
            return true;
        }
        return true;
    }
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
    if (sym == XK_e || sym == XK_E) {
        editSelected();
        return true;
    }
    return false;
}

// -------------------------------------------------------------------- actions

void WallpaperSwitcher::applyIndex(int i) {
    if (i < 0 || i >= int(shown_.size())) return;
    const Entry& e = entries_[size_t(shown_[size_t(i)])];
    if (!regularFile(e.path)) {
        showToast(i18n::tr("This wallpaper file is missing"), nowMs());
        refresh();
        return;
    }
    pendingApply_ = e.path;
    pendingMode_ = e.mode;
    pendingAccent_ = e.accent;
    index_ = i;
    // The sheet fades onto the newly baked wallpaper; the manager applies it on
    // the same tick the path is taken.
    close();
}

void WallpaperSwitcher::editSelected() {
    if (shown_.empty() || index_ < 0 || index_ >= int(shown_.size())) return;
    const Entry e = entries_[size_t(shown_[size_t(index_)])];
    if (e.bundled) {
        showToast(i18n::tr("The bundled wallpaper can't be edited"), nowMs());
        return;
    }
    // The sheet is modal and grabs input, so get out of the way before the
    // editor launches; the file opens in the first image editor available.
    const std::string q = shellQuote(e.path);
    const std::string cmd =
        "if command -v gimp >/dev/null 2>&1; then gimp " + q +
        "; elif command -v krita >/dev/null 2>&1; then krita " + q +
        "; elif command -v pinta >/dev/null 2>&1; then pinta " + q +
        "; elif command -v kolourpaint >/dev/null 2>&1; then kolourpaint " + q +
        "; else xdg-open " + q + "; fi";
    close();
    launchApp(cmd);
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

    if (openMotion_.step(dt)) {
        openAnim_ = clamp01(openMotion_.progress);
        dirty = true;
    } else if (openAnim_ != (open_ ? 1.0 : 0.0)) {
        openAnim_ = open_ ? 1.0 : 0.0;
        dirty = true;
    }
    if (!open_ && openAnim_ <= 0.001 && openMotion_.settled()) {
        openAnim_ = 0.0;
        closing_ = false;
    }

    const double gTarget = gallery_ ? 1.0 : 0.0;
    if (gallerySpring_.value != galleryAnim_)
        gallerySpring_.adopt(galleryAnim_, true);
    if (!gallerySpring_.settled(gTarget)) {
        gallerySpring_.configureIOS(0.46, 0.88);
        gallerySpring_.step(gTarget, dt);
        galleryAnim_ = clamp01(gallerySpring_.value);
        dirty = true;
    } else if (galleryAnim_ != gTarget) {
        galleryAnim_ = gTarget;
        dirty = true;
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
        if (!closing_ && !gallery_) {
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

    // The gallery decodes one visible preview per tick too.
    if (open_ && gallery_ && !closing_ && !galleryPaths_.empty()) {
        const int cols = galleryColumns(screenW_);
        const int margin = 44, top = 112, bottom = screenH_ - 36, gap = 16;
        const int cellW = (screenW_ - 2 * margin - gap * (cols - 1)) / cols;
        const int cellH = std::max(90, cellW * 9 / 16);
        const int rowStride = cellH + gap;
        const int n = int(galleryPaths_.size());
        for (int i = 0; i < n; ++i) {
            const int row = i / cols;
            const int y = top + row * rowStride - galleryScroll_;
            if (y + cellH < top || y > bottom) continue;
            const std::string& path = galleryPaths_[size_t(i)];
            auto it = thumbs_.find(path);
            if (it != thumbs_.end() && (it->second.loaded || it->second.failed)) continue;
            loadThumb(comp, path);
            dirty = true;
            break;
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
    (void)liquidGlass;
    // Always the shell's liquid glass shader (the same GlassSettings tuned in
    // Settings), never the switcher's own acrylic fallback.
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
}

void WallpaperSwitcher::drawPill(Compositor& comp, const Rect& r, bool hot, bool liquidGlass,
                                 const GlassSettings& glass, float alpha) {
    (void)liquidGlass;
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

void WallpaperSwitcher::drawEditGlyph(Compositor& comp, const Rect& r, const Color& c,
                                      float alpha) {
    // A diagonal pencil: body from lower-left to upper-right plus a pointed tip.
    const int cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    const int len = int(double(r.w) * 0.44);
    const int th = std::max(3, int(double(r.w) * 0.11));
    comp.drawRectRotated(cx + 2, cy - 2, len, th, -0.785398f, float(th) * 0.35f, c, alpha);
    comp.drawRectRotated(cx - len / 3, cy + len / 3, th * 2, th * 2, -0.785398f, 1.f, c, alpha);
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
    const float a = watchAlpha(openAnim_);
    if (a <= 0.001f) return;

    const int W = screenW_, H = screenH_;
    const Color white{1.f, 1.f, 1.f, 1.f};
    const Color ink{1.f, 1.f, 1.f, 0.94f};
    const Color muted{1.f, 1.f, 1.f, 0.55f};
    const Color faint{1.f, 1.f, 1.f, 0.32f};

    // A blurred, dimmed copy of the live wallpaper, not a flat grey: the sheet
    // reads as the desktop zooming back while the faces come forward.
    comp.drawAcrylic(Rect{0, 0, W, H}, 0.f, Color{0.f, 0.f, 0.f, 1.f}, 0.65f,
                     Color{0.f, 0.f, 0.f, 0.f}, a, 1.12f);
    comp.drawGradient(Rect{0, 0, W, H}, 0.f, Color{0.f, 0.f, 0.f, 0.16f},
                      Color{0.f, 0.f, 0.f, 0.55f}, a);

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

    const bool galleryVisible = gallery_ || galleryAnim_ > 0.001;
    const float g = float(easeOutCubic(clamp01(galleryAnim_)));
    const float ga = a * g;
    const int gRise = int((1.0f - g) * 24.0f);
    const std::string addLabel = galleryVisible ? i18n::tr("Back") : i18n::tr("Add");
    const int addTextW = measure(addLabel, 13, Weight::Medium);
    const int addW = std::max(96, addTextW + (galleryVisible ? 36 : 58));
    addRect_ = Rect{W - 28 - addW, 26 + rise, addW, 44};
    drawPill(comp, addRect_, hoverButton_ == 1, liquidGlass, glass, a);
    const TextTex addTex = text.get(addLabel, 13, Weight::Medium);
    if (galleryVisible) {
        if (addTex.tex)
            comp.drawText(addTex,
                          Rect{addRect_.x + (addRect_.w - addTex.w) / 2,
                               addRect_.y + (addRect_.h - addTex.h) / 2, addTex.w,
                               addTex.h},
                          ink, a);
    } else {
        const Rect addIcon{addRect_.x + 16, addRect_.y + 12, 20, 20};
        drawPlusGlyph(comp, addIcon, ink, a);
        if (addTex.tex)
            comp.drawText(addTex, Rect{addIcon.right() + 8,
                                       addRect_.y + (addRect_.h - addTex.h) / 2,
                                       addTex.w, addTex.h},
                          ink, a);
    }

    centered(galleryVisible ? i18n::tr("Wallpaper Gallery") : i18n::tr("Wallpapers"), 22,
             Weight::Bold, ink, W / 2, 48 + rise, a);

    if (galleryVisible) {
        // ---- wallpaper gallery: a scrollable grid of every picture the shell
        // can find, opening a click straight into the library and carousel.
        const int cols = galleryColumns(W);
        const int margin = 44;
        const int top = 112 + gRise;
        const int bottom = H - 36 + gRise;
        const int gap = 16;
        const int cellW = (W - 2 * margin - gap * (cols - 1)) / cols;
        const int cellH = std::max(90, cellW * 9 / 16);
        const int rowStride = cellH + gap;
        const int n = int(galleryPaths_.size());
        const int rows = (n + cols - 1) / cols;
        const int contentH = rows > 0 ? rows * rowStride - gap : 0;
        const int viewH = std::max(100, bottom - top);
        galleryMaxScroll_ = std::max(0, contentH - viewH);
        galleryScroll_ = clampi(galleryScroll_, 0, galleryMaxScroll_);
        galleryRects_.assign(galleryPaths_.size(), Rect{0, 0, 0, 0});

        if (galleryPaths_.empty()) {
            centered(i18n::tr("No wallpapers found"), 20, Weight::Bold, ink, W / 2,
                     top + viewH / 2 - 10, ga);
            centered(i18n::tr("Add pictures to Pictures, Downloads or the wallpapers folder."),
                     13, Weight::Regular, muted, W / 2, top + viewH / 2 + 22, ga);
        }

        const double now = nowMs();
        for (int i = 0; i < n; ++i) {
            const int col = i % cols;
            const int row = i / cols;
            const Rect r{margin + col * (cellW + gap), top + row * rowStride - galleryScroll_,
                         cellW, cellH};
            if (r.y + r.h < top - 2 || r.y > bottom + 2) continue;
            galleryRects_[size_t(i)] = r;
            const float radius = 14.f;
            const bool hot = hoverGallery_ == i;
            if (hot) comp.drawRect(r.inflated(3), radius + 3.f, white, 0.78f * ga);

            const std::string& path = galleryPaths_[size_t(i)];
            const Thumb* th = thumbFor(path);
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
                comp.drawTexUV(th->tex, r, u0, v0, u1, v1, radius, white, ga, true, false);
            } else {
                comp.drawGradient(r, radius, rgb(0x2A2A30), rgb(0x121216), ga);
                const float pulse =
                    0.30f + 0.18f * float(0.5 + 0.5 * std::sin(now / 420.0 + i));
                comp.drawRect(r.inflated(-r.w / 6), radius * 0.8f, white, pulse * ga);
            }

            const bool inLibrary = std::any_of(
                entries_.begin(), entries_.end(),
                [&](const Entry& e) { return e.path == path; });
            if (inLibrary) {
                const int cx = r.x + r.w - 20, cy = r.y + 20;
                comp.drawRect(Rect{cx - 11, cy - 11, 22, 22}, 11.f,
                              Color{0.f, 0.f, 0.f, 0.55f}, ga);
                drawCheck(comp, Rect{cx - 7, cy - 7, 14, 14}, white, ga * 0.95f);
            }
        }

        if (galleryMaxScroll_ > 0) {
            const int trackX = W - 20, trackW = 4;
            const int thumbH = std::max(30, viewH * viewH / std::max(1, contentH));
            const int thumbY = top + (viewH - thumbH) * galleryScroll_ /
                                          std::max(1, galleryMaxScroll_);
            comp.drawRect(Rect{trackX, top, trackW, viewH}, 2.f, white, 0.14f * ga);
            comp.drawRect(Rect{trackX, thumbY, trackW, thumbH}, 2.f, white, 0.55f * ga);
        }

        if (!toast_.empty() && nowMs() < toastUntil_) {
            const double left = (toastUntil_ - nowMs()) / 2400.0;
            const float ta = float(std::clamp(left * 3.0, 0.0, 1.0));
            const int tw = measure(toast_, 12, Weight::Medium) + 36;
            const int th = 34;
            const Rect r{W / 2 - tw / 2, H - 70 - 52, tw, th};
            comp.drawAcrylic(r, float(th) * 0.5f, theme::kTaskbarTint, 0.90f,
                             theme::kShellLine, a * ta, theme::kTaskbarSaturate);
            centered(toast_, 12, Weight::Medium, ink, W / 2, r.y + th / 2, a * ta);
        }
        return;
    }

    const Metrics m = metricsFor(W, H);

    // ---- the carousel
    if (shown_.empty()) {
        centered(i18n::tr("No wallpapers yet"), 22, Weight::Bold, ink, W / 2, m.centerY - 8, a);
        centered(i18n::tr("Use Add to bring pictures into the library."), 13, Weight::Regular, muted,
                 W / 2, m.centerY + 24, a);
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

        for (const auto& item : order) {
            const int i = item.second;
            const double dc = item.first;
            const bool sel = dc < 0.5;
            const Rect r = cardRect(i, m);
            const float alpha = a * float(std::max(0.0, 1.0 - dc * 0.38));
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
            const Entry& e = entries_[size_t(shown_[size_t(i)])];
            if (sel) {
                // A slim accent rim lifts the centred theme above its neighbours.
                comp.drawRect(Rect{r.x - 2, r.y - 2, r.w + 4, r.h + 4}, radius + 2.0f,
                              rgb(e.accent), 0.60f * a);
            }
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
            }

            if (!sel) {
                // Side faces sit back in the dark rather than competing.
                comp.drawRect(r, radius, Color{0.f, 0.f, 0.f, 1.f},
                              0.30f * float(std::min(1.0, dc)) * a);
            } else {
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

        // ---- selected theme name, palette swatches and carousel dots
        const int n = int(shown_.size());
        const int active = clampi(int(std::lround(scroll_)), 0, std::max(0, n - 1));
        if (n > 0) {
            const Entry& ae = entries_[size_t(shown_[size_t(active)])];
            const int nameY = std::min(m.centerY + m.cardH / 2 + 24, H - 132);
            centered(ae.name, 14, Weight::Medium, ink, W / 2, nameY, a);
            const int swY = nameY + 22;
            for (int s = 0; s < 3; ++s) {
                const int sx = W / 2 - 22 + s * 15;
                comp.drawRect(Rect{sx - 4, swY - 4, 8, 8}, 4.f, rgb(ae.palette[s]), a * 0.95f);
            }
            const int mx = W / 2 + 23;
            const Color modeCol = ae.mode == theme::Mode::Light ? rgb(0xFFFFFF) : rgb(0x8E8E93);
            comp.drawRect(Rect{mx - 4, swY - 4, 8, 8}, 4.f, modeCol, a * 0.90f);
        }
        const int dotsY = std::min(m.centerY + m.cardH / 2 + 62, H - 96);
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
    const int bottomY = H - (H < 640 ? 58 : 70);
    const int setH = 54;
    const int setW = std::max(220, measure(i18n::tr("Set Wallpaper"), 15, Weight::Medium) + 72);
    setRect_ = Rect{W / 2 - setW / 2, bottomY, setW, setH};
    const int sideY = bottomY + (setH - 46) / 2;
    const int editW = std::max(88, measure(i18n::tr("Edit"), 13, Weight::Medium) + 40);
    const int deleteW = std::max(88, measure(i18n::tr("Delete"), 13, Weight::Medium) + 40);
    editRect_ = Rect{setRect_.x - 22 - editW, sideY, editW, 46};
    trashRect_ = Rect{setRect_.right() + 22, sideY, deleteW, 46};

    const bool usable = !shown_.empty();
    const bool setHot = hoverButton_ == 4;
    // The primary action is a solid blue pill, no liquid glass under it; a
    // disabled sheet keeps it grey.
    if (usable) {
        const Color blue = setHot ? rgb(0x2997FF) : rgb(0x0A84FF);
        comp.drawRect(setRect_, float(setH) * 0.5f, blue, a);
    } else {
        comp.drawRect(setRect_, float(setH) * 0.5f, theme::kTaskbarTint, 0.4f * a);
    }
    centered(i18n::tr("Set Wallpaper"), 15, Weight::Medium, usable ? white : faint,
             setRect_.x + setRect_.w / 2, setRect_.y + setRect_.h / 2,
             usable ? a : 0.4f * a);

    if (usable) {
        drawPill(comp, editRect_, hoverButton_ == 2, liquidGlass, glass, a);
        centered(i18n::tr("Edit"), 13, Weight::Medium, ink, editRect_.x + editRect_.w / 2,
                 editRect_.y + editRect_.h / 2, a);
        drawPill(comp, trashRect_, hoverButton_ == 3, liquidGlass, glass, a);
        centered(i18n::tr("Delete"), 13, Weight::Medium, ink,
                 trashRect_.x + trashRect_.w / 2, trashRect_.y + trashRect_.h / 2, a);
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
