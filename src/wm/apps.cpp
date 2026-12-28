#include "apps.h"

#include "i18n.h"

#include "theme.h"
#include "util.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace wm {
namespace {

// Defined further down, beside the other config-path helpers; the Smart Apps
// store needs it before then.
std::string configFile(const char* leaf);

std::string lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// Locale suffixes to look for in .desktop keys (Name[zh_CN], GenericName[fr],
// ...), best first. English is the unlocalized field, so it needs none.
std::vector<std::string> localeSuffixes() {
    switch (i18n::current()) {
        case i18n::Lang::Spanish: return {"es_ES", "es"};
        case i18n::Lang::French: return {"fr_FR", "fr"};
        case i18n::Lang::German: return {"de_DE", "de"};
        case i18n::Lang::Portuguese: return {"pt_BR", "pt"};
        case i18n::Lang::Russian: return {"ru_RU", "ru"};
        case i18n::Lang::Chinese: return {"zh_CN", "zh_Hans", "zh"};
        default: return {};
    }
}

// Exec= lines may contain field codes (%f, %U, %i ...) which are meaningless
// without a file argument list; drop them and collapse the whitespace.
std::string stripFieldCodes(const std::string& exec) {
    std::string out;
    out.reserve(exec.size());
    for (size_t i = 0; i < exec.size(); ++i) {
        if (exec[i] == '%' && i + 1 < exec.size()) {
            const char c = exec[i + 1];
            if (c == '%') {
                out += '%';
                ++i;
                continue;
            }
            if (std::strchr("fFuUdDnNickvm", c)) {
                ++i;
                continue;
            }
        }
        out += exec[i];
    }
    std::string clean;
    bool space = false;
    for (char c : out) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            space = true;
            continue;
        }
        if (space && !clean.empty()) clean += ' ';
        space = false;
        clean += c;
    }
    return trim(clean);
}

struct DesktopEntry {
    AppEntry app;
    bool typeApplication = false;
    bool hidden = false;
    bool noDisplay = false;
};

// Reads one .desktop file. Returns false unless it is a usable Application
// entry (the same bar the Start menu applies), in which case `out` is filled.
bool parseDesktopFile(const std::string& path, AppEntry* out) {
    std::ifstream in(path);
    if (!in) return false;

    DesktopEntry e;
    bool inEntry = false;
    std::string line;
    std::string comment;
    // Localized copies of the human-readable fields, with the winning suffix's
    // rank, so Name[zh_CN] beats Name[zh_Hans] beats Name[zh].
    const std::vector<std::string> locales = localeSuffixes();
    std::string localName, localGeneric, localComment;
    int nameRank = 9999, genericRank = 9999, commentRank = 9999;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        if (t[0] == '[') {
            // Only the main group matters; [Desktop Action ...] groups carry
            // their own Exec and must not leak into the entry.
            inEntry = (t == "[Desktop Entry]");
            continue;
        }
        if (!inEntry) continue;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = t.substr(0, eq);
        const size_t bracket = key.find('[');
        if (bracket != std::string::npos) {
            const size_t close = key.find(']', bracket);
            if (close == std::string::npos) continue;
            const std::string base = key.substr(0, bracket);
            const std::string suffix = key.substr(bracket + 1, close - bracket - 1);
            int rank = -1;
            for (size_t i = 0; i < locales.size(); ++i) {
                if (suffix == locales[i]) {
                    rank = static_cast<int>(i);
                    break;
                }
            }
            if (rank < 0) continue;  // a language this UI is not showing
            const std::string val = trim(t.substr(eq + 1));
            if (base == "Name" && rank < nameRank) {
                localName = val;
                nameRank = rank;
            } else if (base == "GenericName" && rank < genericRank) {
                localGeneric = val;
                genericRank = rank;
            } else if (base == "Comment" && rank < commentRank) {
                localComment = val;
                commentRank = rank;
            }
            continue;
        }
        const std::string val = trim(t.substr(eq + 1));

        if (key == "Name") e.app.name = val;
        else if (key == "Exec") e.app.exec = stripFieldCodes(val);
        else if (key == "GenericName") e.app.generic = val;
        else if (key == "Comment") comment = val;
        else if (key == "Icon") e.app.icon = val;
        else if (key == "Terminal") e.app.terminal = (val == "true");
        else if (key == "Type") e.typeApplication = (val == "Application");
        else if (key == "Hidden") e.hidden = (val == "true");
        else if (key == "NoDisplay") e.noDisplay = (val == "true");
        else if (key == "StartupWMClass") e.app.wmClass = lower(val);
    }

    if (!e.typeApplication || e.hidden || e.noDisplay) return false;
    if (nameRank < 9999 && !localName.empty()) e.app.name = localName;
    if (genericRank < 9999) e.app.generic = localGeneric;
    if (commentRank < 9999) comment = localComment;
    if (e.app.name.empty() || e.app.exec.empty()) return false;

    if (!e.app.generic.empty()) e.app.generic += ' ';
    e.app.generic += comment;
    e.app.searchKey = lower(e.app.name + " " + e.app.generic);
    *out = std::move(e.app);
    return true;
}

void parseDesktop(const std::string& path, std::vector<AppEntry>* out,
                  std::set<std::string>* seen) {
    AppEntry app;
    if (!parseDesktopFile(path, &app)) return;
    const std::string dedup = lower(app.name);
    if (!seen->insert(dedup).second) return;
    out->push_back(std::move(app));
}

// A file's icon name, guessed from its extension. Only a guess: an icon theme
// that ships nothing for the name simply falls back to a letter tile.
std::string fileIcon(const std::string& name) {
    const size_t dot = name.rfind('.');
    const std::string ext = dot == std::string::npos ? std::string() : lower(name.substr(dot + 1));
    if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "gif" || ext == "webp" ||
        ext == "bmp" || ext == "svg") {
        return "image-x-generic";
    }
    if (ext == "pdf") return "application-pdf";
    if (ext == "sh" || ext == "bash" || ext == "run" || ext == "appimage" || ext == "exe") {
        return "application-x-executable";
    }
    if (ext == "mp4" || ext == "mkv" || ext == "webm" || ext == "avi" || ext == "mov") {
        return "video-x-generic";
    }
    if (ext == "mp3" || ext == "flac" || ext == "ogg" || ext == "wav") return "audio-x-generic";
    if (ext == "zip" || ext == "tar" || ext == "gz" || ext == "xz" || ext == "zst" ||
        ext == "7z" || ext == "rar") {
        return "package-x-generic";
    }
    return "text-plain";
}

std::vector<std::string> dataDirs() {
    std::vector<std::string> dirs;
    if (const char* home = std::getenv("HOME")) {
        dirs.push_back(std::string(home) + "/.local/share/applications");
    }
    if (const char* xdg = std::getenv("XDG_DATA_DIRS")) {
        std::stringstream ss(xdg);
        std::string part;
        while (std::getline(ss, part, ':')) {
            if (!part.empty()) dirs.push_back(part + "/applications");
        }
    }
    dirs.emplace_back("/usr/local/share/applications");
    dirs.emplace_back("/usr/share/applications");
    return dirs;
}

}  // namespace

bool containsFold(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    return lower(haystack).find(lower(needle)) != std::string::npos;
}

std::string desktopDir() {
    const char* home = std::getenv("HOME");
    if (!home) return {};
    // user-dirs.dirs wins when it exists: a session that has been localised into
    // another language keeps its folders wherever that file says they are.
    std::ifstream in(std::string(home) + "/.config/user-dirs.dirs");
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = trim(line);
        if (t.rfind("XDG_DESKTOP_DIR", 0) != 0) continue;
        const size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string v = trim(t.substr(eq + 1));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
            v = v.substr(1, v.size() - 2);
        }
        // The file stores $HOME/Desktop rather than an absolute path.
        if (v.rfind("$HOME", 0) == 0) v = std::string(home) + v.substr(5);
        while (v.size() > 1 && v.back() == '/') v.pop_back();
        // An unset Desktop entry points at $HOME itself. Never show the home
        // folder's icons on the desktop; use the Desktop folder instead.
        if (!v.empty() && v != home) return v;
    }
    return std::string(home) + "/Desktop";
}

std::vector<DesktopItem> scanDesktop() {
    std::vector<DesktopItem> items;
    const std::string dir = desktopDir();
    if (dir.empty()) return items;
    DIR* d = opendir(dir.c_str());
    if (!d) return items;

    std::vector<std::string> names;
    while (dirent* ent = readdir(d)) {
        const char* n = ent->d_name;
        // "." and ".." are hidden by definition; hidden files are not shown,
        // which is what every desktop does.
        if (n[0] == '.') continue;
        names.emplace_back(n);
    }
    closedir(d);
    std::sort(names.begin(), names.end());

    for (const std::string& n : names) {
        const std::string path = dir + "/" + n;
        struct stat st {};
        if (::stat(path.c_str(), &st) != 0) continue;
        DesktopItem item;
        item.path = path;
        item.isDir = S_ISDIR(st.st_mode) != 0;

        if (item.isDir) {
            item.name = n;
            item.icon = "folder";
            items.push_back(std::move(item));
            continue;
        }
        // An installer's launcher: show the entry's own name and icon, and run
        // its Exec rather than handing the file to a viewer.
        const size_t len = n.size();
        if (len > 8 && n.compare(len - 8, 8, ".desktop") == 0) {
            AppEntry app;
            if (parseDesktopFile(path, &app)) {
                item.name = app.name.empty() ? n.substr(0, len - 8) : app.name;
                item.icon = app.icon;
                item.exec = app.exec;
                item.isDesktopEntry = true;
                items.push_back(std::move(item));
                continue;
            }
        }
        item.name = n;
        item.icon = fileIcon(n);
        items.push_back(std::move(item));
    }
    return items;
}

std::string tabletFolderDir() {
    const std::string d = desktopDir();
    return d.empty() ? std::string{} : d + "/tablet";
}

// The folder is a pure convenience: whether it exists or not, the tablet home
// screen reads it. Making it on first use just means the user can see where a
// launcher goes without having to guess.
bool ensureTabletFolder() {
    const std::string dir = tabletFolderDir();
    if (dir.empty()) return false;
    struct stat st {};
    if (::stat(dir.c_str(), &st) == 0) return S_ISDIR(st.st_mode) != 0;
    return ::mkdir(dir.c_str(), 0755) == 0;
}

std::vector<DesktopItem> scanTabletFolder() { return scanDesktopFolder(tabletFolderDir()); }

std::vector<DesktopItem> scanDesktopFolder(const std::string& dir) {
    std::vector<DesktopItem> items;
    if (dir.empty()) return items;
    DIR* d = opendir(dir.c_str());
    if (!d) return items;

    std::vector<std::string> names;
    while (dirent* ent = readdir(d)) {
        if (ent->d_name[0] == '.') continue;
        names.emplace_back(ent->d_name);
    }
    closedir(d);
    std::sort(names.begin(), names.end());

    for (const std::string& n : names) {
        // Only .desktop launchers are recognised: the folder is the curated list
        // the home screen shows, so a stray file or another folder belongs to
        // the desktop, not to the grid.
        const size_t len = n.size();
        if (len <= 8 || n.compare(len - 8, 8, ".desktop") != 0) continue;
        const std::string path = dir + "/" + n;
        AppEntry app;
        if (!parseDesktopFile(path, &app)) continue;
        DesktopItem item;
        item.path = path;
        item.isDesktopEntry = true;
        item.name = app.name.empty() ? n.substr(0, len - 8) : app.name;
        item.icon = app.icon;
        item.exec = app.exec;
        items.push_back(std::move(item));
    }
    return items;
}

bool usableDesktopName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    if (name.find('/') != std::string::npos) return false;
    // scanDesktop() hides dotfiles, so a hidden entry would be created and then
    // never be seen or opened again.
    if (name[0] == '.') return false;
    for (const char ch : name)
        if (static_cast<unsigned char>(ch) < 0x20) return false;
    return true;
}

namespace {

bool pathExists(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

// Depth-first removal, so a folder goes together with everything inside it. Links
// are unlinked rather than followed, so a symlink on the desktop cannot lead the
// delete out of the desktop and into whatever it points at.
bool removeTree(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return false;
    if (S_ISDIR(st.st_mode)) {
        if (DIR* d = opendir(path.c_str())) {
            while (dirent* e = readdir(d)) {
                const char* n = e->d_name;
                if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0'))) continue;
                removeTree(path + "/" + n);
            }
            closedir(d);
        }
        return ::rmdir(path.c_str()) == 0;
    }
    return ::unlink(path.c_str()) == 0;
}

}  // namespace

bool createDesktopFolder(const std::string& base, std::string* made) {
    const std::string dir = desktopDir();
    if (dir.empty() || !usableDesktopName(base)) return false;
    // "New Folder", then "New Folder 2" and up. A second folder should never fail
    // just because the first is still there, so the number is part of the name
    // rather than a collision the user has to clear.
    for (int n = 1; n < 1000; ++n) {
        const std::string name = n == 1 ? base : base + " " + std::to_string(n);
        if (pathExists(dir + "/" + name)) continue;
        if (::mkdir((dir + "/" + name).c_str(), 0755) == 0) {
            if (made) *made = name;
            return true;
        }
        // Something else took the name between the check and the mkdir. Anything
        // else -- a read-only desktop, a full disk -- is not worth retrying.
        if (errno != EEXIST) return false;
    }
    return false;
}

bool renameDesktopEntry(const std::string& path, const std::string& name) {
    const std::string dir = desktopDir();
    if (dir.empty() || path.empty() || !usableDesktopName(name)) return false;
    const std::string to = dir + "/" + name;
    if (to == path) return true;  // renamed to what it already is
    // Refuse to land on top of something else rather than replace it.
    if (pathExists(to)) return false;
    return ::rename(path.c_str(), to.c_str()) == 0;
}

bool deleteDesktopEntry(const std::string& path) {
    if (path.empty()) return false;
    return removeTree(path);
}

std::string createDesktopLauncher(const AppEntry& app) {
    const std::string dir = desktopDir();
    if (dir.empty() || app.exec.empty()) return {};
    const auto clean = [](const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (const char ch : s) {
            if (ch == '\n' || ch == '\r') out.push_back(' ');
            else out.push_back(ch);
        }
        return out;
    };
    std::string stem;
    const std::string source = app.name.empty() ? std::string("Application") : app.name;
    for (const unsigned char ch : source) {
        if (ch == '/' || ch == '\\' || ch < 0x20) continue;
        stem.push_back(static_cast<char>(ch));
    }
    while (!stem.empty() && std::isspace(static_cast<unsigned char>(stem.front()))) stem.erase(stem.begin());
    while (!stem.empty() && std::isspace(static_cast<unsigned char>(stem.back()))) stem.pop_back();
    if (stem.empty()) stem = "Application";
    if (stem.front() == '.') stem.insert(stem.begin(), '_');
    if (stem.size() > 64) stem.resize(64);

    std::string text = "[Desktop Entry]\nVersion=1.0\nType=Application\nName=";
    text += clean(source);
    text += "\nExec=";
    text += clean(app.exec);
    text += '\n';
    if (!app.icon.empty()) text += "Icon=" + clean(app.icon) + "\n";
    if (!app.wmClass.empty()) text += "StartupWMClass=" + clean(app.wmClass) + "\n";
    if (app.terminal) text += "Terminal=true\n";

    for (int n = 1; n < 1000; ++n) {
        const std::string name =
            n == 1 ? stem + ".desktop" : stem + " " + std::to_string(n) + ".desktop";
        const std::string path = dir + "/" + name;
        if (pathExists(path)) continue;
        if (!writeFileAtomic(path, text)) return {};
        return path;
    }
    return {};
}

namespace {

// "term.desktop" -> {"term", ".desktop"}: split so a freed name keeps its suffix.
void splitExtension(const std::string& base, std::string* stem, std::string* ext) {
    *stem = base;
    *ext = ".desktop";
    if (base.size() > 8 && base.compare(base.size() - 8, 8, ".desktop") == 0)
        *stem = base.substr(0, base.size() - 8);
    else
        *ext = std::string();
}

std::string joinUnique(const std::string& dir, const std::string& stem, const std::string& ext) {
    for (int n = 1; n < 1000; ++n) {
        const std::string name = n == 1 ? stem + ext : stem + " " + std::to_string(n) + ext;
        struct stat st {};
        if (::stat((dir + "/" + name).c_str(), &st) != 0) return dir + "/" + name;
    }
    return {};
}

}  // namespace

// The store lives beside the shell's other settings; keeping the launchers there
// means the desktop can hand one over without deleting it.
std::string smartStoreDir() {
    const std::string leaf = configFile("smart-store");
    if (leaf.empty()) return {};
    // configFile() names the file; the directory above it has to exist before a
    // rename can land in it.
    const std::string win11wm = leaf.substr(0, leaf.rfind('/'));
    if (!win11wm.empty()) {
        const std::string config = win11wm.substr(0, win11wm.rfind('/'));
        if (!config.empty()) ::mkdir(config.c_str(), 0700);
        ::mkdir(win11wm.c_str(), 0700);
    }
    ::mkdir(leaf.c_str(), 0700);
    return leaf;
}

std::string stashDesktopEntry(const std::string& path) {
    const std::string dir = smartStoreDir();
    if (dir.empty() || path.empty()) return {};
    const size_t slash = path.rfind('/');
    const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.empty()) return {};
    std::string stem, ext;
    splitExtension(base, &stem, &ext);
    // A folder has no launcher suffix to protect; its whole name is the stem.
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        stem = base;
        ext.clear();
    }
    const std::string dest = joinUnique(dir, stem, ext);
    if (dest.empty()) return {};
    if (::rename(path.c_str(), dest.c_str()) != 0) {
        log("cannot move %s into the Smart Apps store: %s", path.c_str(), std::strerror(errno));
        return {};
    }
    return dest;
}

bool restoreStashedEntry(const std::string& storedPath) {
    const std::string dir = desktopDir();
    if (dir.empty() || storedPath.empty()) return false;
    struct stat st {};
    if (::stat(storedPath.c_str(), &st) != 0) return false;
    const size_t slash = storedPath.rfind('/');
    const std::string base = slash == std::string::npos ? storedPath : storedPath.substr(slash + 1);
    std::string stem, ext;
    splitExtension(base, &stem, &ext);
    if (S_ISDIR(st.st_mode)) {
        stem = base;
        ext.clear();
    }
    const std::string dest = joinUnique(dir, stem, ext);
    if (dest.empty()) return false;
    return ::rename(storedPath.c_str(), dest.c_str()) == 0;
}

std::vector<AppEntry> scanApps() {
    std::vector<AppEntry> apps;
    std::set<std::string> seen;
    for (const std::string& dir : dataDirs()) {
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        std::vector<std::string> names;
        while (dirent* ent = readdir(d)) {
            const char* n = ent->d_name;
            const size_t len = std::strlen(n);
            if (len > 8 && std::strcmp(n + len - 8, ".desktop") == 0) names.emplace_back(n);
        }
        closedir(d);
        // Deterministic order: readdir order is filesystem dependent.
        std::sort(names.begin(), names.end());
        for (const std::string& n : names) parseDesktop(dir + "/" + n, &apps, &seen);
    }
    // This shell's bundled File Explorer replaces the host's file manager in the
    // app list. The host entries (Nautilus, Dolphin, Thunar, ...) stay on the
    // host; only win11wm's own launcher list is wired this way.
    {
        const std::string explorerPath = explorerAppPath();
        const std::string explorerExec = explorerPath.empty() ? "explorer" : explorerPath;
        auto quote = [](const std::string& s) {
            std::string out = "'";
            for (char c : s) {
                if (c == '\'') out += "'\\''";
                else out += c;
            }
            out += "'";
            return out;
        };
        std::vector<AppEntry> kept;
        bool hasExplorer = false;
        for (AppEntry& e : apps) {
            const std::string ex = lower(e.exec);
            const std::string wm = e.wmClass;
            const std::string nm = lower(e.name);
            const bool explorerEntry =
                wm == "explorer" || ex.rfind("explorer", 0) == 0 ||
                ex.find("/explorer") != std::string::npos || nm == "file explorer";
            if (explorerEntry) {
                if (!hasExplorer) {
                    e.exec = quote(explorerExec);
                    kept.push_back(std::move(e));
                    hasExplorer = true;
                }
                continue;
            }
            const bool otherFileManager =
                ex.find("nautilus") != std::string::npos || wm.find("nautilus") != std::string::npos ||
                ex.find("dolphin") != std::string::npos || ex.find("thunar") != std::string::npos ||
                ex.find("nemo") != std::string::npos || ex.find("pcmanfm") != std::string::npos ||
                nm == "files" || nm == "file manager";
            if (otherFileManager) continue;
            kept.push_back(std::move(e));
        }
        apps = std::move(kept);
        if (!hasExplorer) {
            AppEntry explorer;
            explorer.name = i18n::tr("File Explorer");
            explorer.exec = quote(explorerExec);
            explorer.generic = "files folders explorer file manager trash";
            explorer.icon = "explorer";
            explorer.wmClass = "explorer";
            explorer.searchKey = lower(explorer.name + " " + explorer.generic);
            apps.push_back(std::move(explorer));
        }
    }

    // Settings is part of the shell, not something installed, so it is appended
    // after the scan and then sorted in with everything else. Its sentinel Exec is
    // intercepted by the shell before any process could be forked.
    AppEntry settings;
    settings.name = i18n::tr("Settings");
    settings.exec = kSettingsExec;
    settings.generic =
        "win11wm supernova shell system preferences appearance display wallpaper";
    settings.icon = "preferences-system";
    settings.wmClass = "win11wm-settings";
    settings.searchKey = lower(settings.name + " " + settings.generic);
    apps.push_back(settings);

    AppEntry legacy;
    legacy.name = i18n::tr("Legacy Settings");
    legacy.exec = kLegacySettingsExec;
    legacy.generic = "legacy internal settings shell fallback";
    legacy.icon = "preferences-system";
    legacy.wmClass = "win11wm-settings-legacy";
    legacy.searchKey = lower(legacy.name + " " + legacy.generic);
    apps.push_back(legacy);
    std::sort(apps.begin(), apps.end(),
              [](const AppEntry& a, const AppEntry& b) { return a.name < b.name; });
    return apps;
}

namespace {

bool pathIsDirectory(const std::string& path) {
    struct stat st;
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string shellQuotePath(const std::string& value) {
    std::string out = "'";
    for (char ch : value) {
        if (ch == '\'') out += "'\\''";
        else out += ch;
    }
    out += "'";
    return out;
}

std::string quoteProgram(const std::string& program) {
    return program.find_first_of(" '\"") == std::string::npos ? program : shellQuotePath(program);
}

/// The bundled File Explorer: an explicit override wins, then the copy built
/// beside win11wm, then the per-user install, then PATH.
std::string fileManagerProgram() {
    if (const char* env = std::getenv("WIN11WM_FILE_MANAGER"); env && *env) return env;
    const std::string bundled = explorerAppPath();
    if (!bundled.empty()) return bundled;
    if (const char* home = std::getenv("HOME")) {
        const std::string local = std::string(home) + "/.local/bin/explorer";
        if (access(local.c_str(), X_OK) == 0) return local;
    }
    return "explorer";
}

}  // namespace

std::string openPathCommand(const std::string& path) {
    // The shell ships its own file manager, so folders never depend on the
    // session's MIME defaults; files still open in whatever handles them.
    if (pathIsDirectory(path)) return quoteProgram(fileManagerProgram()) + " " + shellQuotePath(path);
    return "xdg-open " + shellQuotePath(path);
}

void launchApp(const std::string& exec) {
    if (exec.empty()) return;
    const pid_t pid = fork();
    if (pid < 0) {
        log("fork failed while launching \"%s\"", exec.c_str());
        return;
    }
    if (pid == 0) {
        // New session: the app never sees the WM's terminal signals and can
        // never become a zombie we would have to reap.
        setsid();
        // Signal dispositions survive exec, so an app launched from here would
        // inherit the WM's SIGCHLD/SIGPIPE = SIG_IGN. A process that ignores
        // SIGCHLD cannot wait() for its own children (the kernel reaps them
        // first and waitpid fails with ECHILD), which makes multi-process apps
        // such as Firefox abort at start-up. Give the app the defaults back.
        std::signal(SIGCHLD, SIG_DFL);
        std::signal(SIGPIPE, SIG_DFL);
        // Launch into *this* shell, not the host session it may be running inside: an X11 shell
        // nested on Wayland must not hand its clients the host's WAYLAND_DISPLAY, and a Wayland
        // compositor nested in a session must not hand them its host DISPLAY.
#ifdef WIN11WM_WAYLAND
        unsetenv("DISPLAY");
#else
        // libwayland defaults to wayland-0 when WAYLAND_DISPLAY is unset, so
        // unsetting it alone still lets SDL apps (Settings, Explorer) open on
        // the host Wayland session. Force the X11 video driver for this
        // private X server, and cover both SDL2 and SDL3 variable names.
        unsetenv("WAYLAND_DISPLAY");
        unsetenv("WAYLAND_SOCKET");
        unsetenv("XDG_SESSION_TYPE");
        setenv("SDL_VIDEODRIVER", "x11", 1);
        setenv("SDL_VIDEO_DRIVER", "x11", 1);
#endif
        execl("/bin/sh", "sh", "-c", exec.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    log("launched: %s", exec.c_str());
}

// ---------------------------------------------------------------- taskbar pins
namespace {

// One pin per line, fields tab separated in the order of AppEntry: name, exec,
// icon, wmClass, terminal. Tabs are the only thing a .desktop string could
// contain that would break the line format, so they are squeezed out on write.
std::string pinField(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    }
    return out;
}

std::vector<std::string> splitTabs(const std::string& line) {
    std::vector<std::string> out;
    size_t a = 0;
    while (true) {
        const size_t tab = line.find('\t', a);
        if (tab == std::string::npos) {
            out.push_back(line.substr(a));
            return out;
        }
        out.push_back(line.substr(a, tab - a));
        a = tab + 1;
    }
}

// mkdir -p: $HOME/.config is not guaranteed to exist on a fresh account, and a
// single mkdir() cannot create a whole chain of missing parents.
void makeDirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i < path.size() && path[i] != '/') continue;
        const std::string dir = path.substr(0, i);
        if (dir.empty() || isDirectory(dir)) continue;
        ::mkdir(dir.c_str(), 0700);
    }
}

// Write via a sibling temp file and rename over the target, so a crash halfway
// through leaves the previous file intact instead of a truncated one. Creates the
// config directory if it is missing.
bool writeFileAtomicImpl(const std::string& path, const std::string& text) {
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos) makeDirs(path.substr(0, slash));
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        out << text;
        if (!out) return false;
    }
    return ::rename(tmp.c_str(), path.c_str()) == 0;
}

// $XDG_CONFIG_HOME/win11wm/<leaf>, else $HOME/.config/win11wm/<leaf>. Empty when
// neither variable names an absolute path, which is the only way these settings
// cannot be stored at all.
std::string configFile(const char* leaf) {
    std::string base;
    if (const char* env = std::getenv("XDG_CONFIG_HOME")) {
        if (env[0] == '/') base = env;
    }
    if (base.empty()) {
        if (const char* home = std::getenv("HOME")) {
            if (home[0] == '/') base = std::string(home) + "/.config";
        }
    }
    if (base.empty()) return {};
    return base + "/win11wm/" + leaf;
}

}  // namespace

std::string configPath(const char* leaf) { return configFile(leaf); }

bool writeFileAtomic(const std::string& path, const std::string& text) {
    return writeFileAtomicImpl(path, text);
}

namespace {

// Tabs and newlines are the field and record separators in the saved layout, so
// they cannot survive inside a name or a path. Same treatment the taskbar pins
// get, for the same reason.
std::string layoutField(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    }
    return out;
}

// The saved form of one app: a full snapshot of the entry, so a folder keeps
// working -- and keeps its icon -- even if the .desktop file it came from is
// gone. exec non-empty means "run this", empty means "hand path to openPathCommand".
std::string layoutRecord(const char* kind, const TabletEntry& e) {
    std::ostringstream t;
    t << kind << '\t' << layoutField(e.name) << '\t' << layoutField(e.exec) << '\t'
      << layoutField(e.path) << '\t' << layoutField(e.icon) << '\t'
      << layoutField(e.wmClass) << '\n';
    return t.str();
}

TabletEntry layoutEntry(const std::vector<std::string>& f) {
    TabletEntry e;
    if (f.size() > 1) e.name = f[1];
    if (f.size() > 2) e.exec = f[2];
    if (f.size() > 3) e.path = f[3];
    if (f.size() > 4) e.icon = f[4];
    if (f.size() > 5) e.wmClass = f[5];
    return e;
}

std::vector<std::string> splitFields(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : line) {
        if (c == '\t') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}
}  // namespace

bool sameTabletApp(const TabletEntry& a, const TabletEntry& b) {
    if (!a.exec.empty() || !b.exec.empty()) return a.exec == b.exec && a.name == b.name;
    return a.path == b.path && a.name == b.name;
}

void removeTabletAppFromHome(std::vector<TabletItem>& home, const TabletEntry& app) {
    for (size_t i = 0; i < home.size();) {
        TabletItem& item = home[i];
        if (!item.isFolder) {
            if (sameTabletApp(item.app, app)) {
                home.erase(home.begin() + long(i));
                continue;
            }
            ++i;
            continue;
        }
        TabletFolder& f = item.folder;
        f.apps.erase(std::remove_if(f.apps.begin(), f.apps.end(),
                                    [&](const TabletEntry& a) { return sameTabletApp(a, app); }),
                     f.apps.end());
        if (f.apps.size() >= 2) {
            ++i;
            continue;
        }
        // A folder with too little left in it stops being a folder: its remainder
        // takes its place on the grid as plain icons.
        const std::vector<TabletEntry> rest = f.apps;
        home.erase(home.begin() + long(i));
        for (const TabletEntry& a : rest) {
            TabletItem plain;
            plain.app = a;
            home.insert(home.begin() + long(i), std::move(plain));
            ++i;
        }
    }
}

TabletLayout loadTabletLayoutFile() {
    TabletLayout layout;
    const std::string path = configFile("tablet-layout");
    if (path.empty()) return layout;
    std::ifstream in(path);
    if (!in) return layout;

    // A folder is a header followed by its apps, so it is read into `pending` and
    // flushed when the next header -- or the end of the file -- turns up.
    TabletItem pending;
    bool inFolder = false;
    auto flush = [&] {
        if (!inFolder) return;
        // Two apps is what makes a folder a folder; anything less goes back on the
        // grid as plain icons rather than being kept as a folder of one.
        if (pending.folder.apps.size() >= 2) {
            layout.home.push_back(pending);
        } else {
            for (const TabletEntry& e : pending.folder.apps) {
                TabletItem item;
                item.app = e;
                layout.home.push_back(std::move(item));
            }
        }
        pending = TabletItem{};
        inFolder = false;
    };

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = splitFields(line);
        const std::string& kind = f[0];
        if (kind == "folder" && f.size() > 1) {
            flush();
            pending.isFolder = true;
            pending.folder.name = f[1];
            inFolder = true;
        } else if (kind == "in" && inFolder) {
            pending.folder.apps.push_back(layoutEntry(f));
        } else if (kind == "dock" && f.size() > 3) {
            flush();
            if (int(layout.dock.size()) < metrics::kTabletDockMax)
                layout.dock.push_back(layoutEntry(f));
        } else if (kind == "app" && f.size() > 3) {
            flush();
            TabletItem item;
            item.app = layoutEntry(f);
            layout.home.push_back(std::move(item));
        }
    }
    flush();

    // An app in both places would show twice on one screen, which is exactly what
    // the dock is there to prevent, so a repeat is taken off the grid by the same
    // rule that moves an app into the dock at runtime.
    for (const TabletEntry& d : layout.dock) removeTabletAppFromHome(layout.home, d);

    return layout;
}

bool saveTabletLayoutFile(const TabletLayout& layout) {
    const std::string path = configFile("tablet-layout");
    if (path.empty()) {
        log("cannot save the tablet layout: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    std::ostringstream text;
    text << "# win11wm tablet home screen\n";
    for (const TabletEntry& e : layout.dock) text << layoutRecord("dock", e);
    for (const TabletItem& item : layout.home) {
        if (item.isFolder) {
            text << "folder\t" << layoutField(item.folder.name) << '\n';
            for (const TabletEntry& e : item.folder.apps) text << layoutRecord("in", e);
        } else {
            text << layoutRecord("app", item.app);
        }
    }
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write the tablet layout to %s", path.c_str());
        return false;
    }
    log("saved the tablet layout (%zu dock, %zu home) to %s", layout.dock.size(),
        layout.home.size(), path.c_str());
    return true;
}

std::string pinnedPath() { return configFile("pinned"); }

int loadTaskbarHeight() {
    const std::string path = configFile("taskbar-height");
    if (path.empty()) return metrics::kTaskbarDefaultH;
    std::ifstream in(path);
    int height = 0;
    // Unreadable, unparsable or out-of-range -- including a value left by a build
    // with different limits -- falls back to the default. A bad setting must never
    // be the reason the WM comes up wrong.
    if (!(in >> height) || height < metrics::kTaskbarMinH || height > metrics::kTaskbarMaxH) {
        return metrics::kTaskbarDefaultH;
    }
    return height;
}

void saveTaskbarHeight(int height) {
    if (height < metrics::kTaskbarMinH || height > metrics::kTaskbarMaxH) return;
    const std::string path = configFile("taskbar-height");
    if (path.empty()) {
        log("cannot save taskbar height: no XDG_CONFIG_HOME or HOME");
        return;
    }
    if (!writeFileAtomicImpl(path, std::to_string(height) + "\n")) {
        log("cannot write taskbar height to %s", path.c_str());
        return;
    }
    log("saved taskbar height %d to %s", height, path.c_str());
}

theme::Mode loadThemeMode() {
    const std::string path = configFile("theme-mode");
    if (path.empty()) return theme::Mode::Dark;
    std::ifstream in(path);
    std::string mode;
    if (!(in >> mode)) return theme::Mode::Dark;
    // A file from a future build, or one the user has edited, must not stop the
    // shell coming up -- an unrecognised palette is simply not a palette.
    if (mode == "light") return theme::Mode::Light;
    return theme::Mode::Dark;
}

void saveThemeMode(theme::Mode m) {
    const std::string path = configFile("theme-mode");
    if (path.empty()) {
        log("cannot save theme mode: no XDG_CONFIG_HOME or HOME");
        return;
    }
    const std::string word = (m == theme::Mode::Light) ? "light\n" : "dark\n";
    if (!writeFileAtomicImpl(path, word)) {
        log("cannot write theme mode to %s", path.c_str());
        return;
    }
    log("saved theme mode %s to %s", word.c_str(), path.c_str());
}

uint32_t loadThemeAccent() {
    const std::string path = configFile("theme-accent");
    if (path.empty()) return 0;
    std::ifstream in(path);
    std::string text;
    if (!(in >> text)) return 0;
    if (!text.empty() && text[0] == '#') text.erase(text.begin());
    if (text.empty()) return 0;
    char* end = nullptr;
    const unsigned long v = std::strtoul(text.c_str(), &end, 16);
    if (end == text.c_str() || *end != '\0' || v > 0xFFFFFFul) return 0;
    return uint32_t(v & 0xFFFFFFu);
}

void saveThemeAccent(uint32_t hex) {
    const std::string path = configFile("theme-accent");
    if (path.empty()) return;
    char buf[16] = {};
    std::snprintf(buf, sizeof buf, "%06X\n", hex & 0xFFFFFFu);
    writeFileAtomicImpl(path, buf);
}

// The wallpaper path the WM should bake: the first token of configFile
// ("wallpaper"), or empty when there is no file. A hand-written absolute path
// is exactly the contract; nothing here validates it beyond being non-empty,
// because an unreadable image already falls back to the procedural backdrop.
std::string loadWallpaperPath() {
    const std::string path = configFile("wallpaper");
    if (path.empty()) return {};
    std::ifstream in(path);
    std::string word;
    if (!(in >> word)) return {};
    return word;
}

std::vector<AppEntry> loadPinned() {
    PinnedList pins;
    const std::string path = pinnedPath();
    if (path.empty()) return pins;
    std::ifstream in(path);
    if (!in) return pins;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = splitTabs(line);
        // name and exec are the only fields a pin cannot work without; the rest
        // are the icon and the class used to recognise the app's windows.
        if (f.size() < 2 || f[0].empty() || f[1].empty()) continue;
        AppEntry e;
        e.name = f[0];
        e.exec = f[1];
        if (f.size() > 2) e.icon = f[2];
        if (f.size() > 3) e.wmClass = f[3];
        if (f.size() > 4) e.terminal = f[4] == "1";
        e.searchKey = lower(e.name);
        // The same launcher twice: a hand-edited file, or a write from an older
        // WM that did not know about pinning. First line wins.
        const bool dup = std::any_of(pins.begin(), pins.end(), [&](const AppEntry& p) {
            return p.exec == e.exec;
        });
        if (dup) continue;
        pins.push_back(e);
    }
    return pins;
}

void savePinned(const PinnedList& pins) {
    const std::string path = pinnedPath();
    if (path.empty()) {
        log("cannot save taskbar pins: no XDG_CONFIG_HOME or HOME");
        return;
    }
    std::ostringstream text;
    for (const AppEntry& e : pins) {
        text << pinField(e.name) << '\t' << pinField(e.exec) << '\t' << pinField(e.icon) << '\t'
             << pinField(e.wmClass) << '\t' << (e.terminal ? '1' : '0') << '\n';
    }
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write taskbar pins to %s", path.c_str());
        return;
    }
    log("saved %zu taskbar pin(s) to %s", pins.size(), path.c_str());
}

std::string recentsPath() { return configFile("recents"); }

std::vector<AppEntry> loadRecents() {
    PinnedList recents;
    const std::string path = recentsPath();
    if (path.empty()) return recents;
    std::ifstream in(path);
    if (!in) return recents;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = splitTabs(line);
        // A recent record is the launcher snapshot, so name and exec are the
        // only two fields it cannot work without.
        if (f.size() < 2 || f[0].empty() || f[1].empty()) continue;
        AppEntry e;
        e.name = f[0];
        e.exec = f[1];
        if (f.size() > 2) e.icon = f[2];
        if (f.size() > 3) e.wmClass = f[3];
        e.searchKey = lower(e.name);
        // The same launcher twice: a hand-edited file, or a write from an older
        // WM. First line wins, exactly as the pin file does.
        const bool dup = std::any_of(recents.begin(), recents.end(), [&](const AppEntry& r) {
            return r.exec == e.exec;
        });
        if (dup) continue;
        recents.push_back(e);
    }
    return recents;
}

void saveRecents(const PinnedList& recents) {
    const std::string path = recentsPath();
    if (path.empty()) {
        log("cannot save recent apps: no XDG_CONFIG_HOME or HOME");
        return;
    }
    std::ostringstream text;
    for (const AppEntry& e : recents) {
        text << pinField(e.name) << '\t' << pinField(e.exec) << '\t' << pinField(e.icon) << '\t'
             << pinField(e.wmClass) << '\n';
    }
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write recent apps to %s", path.c_str());
        return;
    }
    log("saved %zu recent app(s) to %s", recents.size(), path.c_str());
}

std::string recentFilesPath() { return configFile("recent-files"); }

RecentFileList loadRecentFiles() {
    RecentFileList files;
    const std::string path = recentFilesPath();
    if (path.empty()) return files;
    std::ifstream in(path);
    if (!in) return files;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = splitTabs(line);
        // A recent file cannot work without either a name or a path.
        if (f.size() < 2 || (f[0].empty() && f[1].empty())) continue;
        RecentFile r;
        r.name = f[0];
        r.path = f[1];
        if (f.size() > 2) r.icon = f[2];
        if (f.size() > 3) r.isDir = f[3] == "1";
        // The same file twice: a hand-edited file, or a write from an older WM.
        bool dup = false;
        for (const RecentFile& o : files) {
            if (o.path == r.path) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        files.push_back(std::move(r));
    }
    return files;
}

void saveRecentFiles(const RecentFileList& files) {
    const std::string path = recentFilesPath();
    if (path.empty()) {
        log("cannot save recent files: no XDG_CONFIG_HOME or HOME");
        return;
    }
    std::ostringstream text;
    for (const RecentFile& r : files) {
        text << pinField(r.name) << '\t' << pinField(r.path) << '\t' << pinField(r.icon)
             << '\t' << (r.isDir ? '1' : '0') << '\n';
    }
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write recent files to %s", path.c_str());
        return;
    }
    log("saved %zu recent file(s) to %s", files.size(), path.c_str());
}

std::string launchpadOrderPath() { return configFile("launchpad-order"); }

std::vector<std::string> loadLaunchpadOrder() {
    std::vector<std::string> order;
    const std::string path = launchpadOrderPath();
    if (path.empty()) return order;
    std::ifstream in(path);
    if (!in) return order;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        order.push_back(line);
    }
    return order;
}

void saveLaunchpadOrder(const std::vector<std::string>& order) {
    const std::string path = launchpadOrderPath();
    if (path.empty()) {
        log("cannot save the Launchpad order: no XDG_CONFIG_HOME or HOME");
        return;
    }
    std::ostringstream text;
    for (const std::string& exec : order) {
        for (char ch : exec) {
            if (ch == '\t' || ch == '\n' || ch == '\r') continue;
            text << ch;
        }
        text << '\n';
    }
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write the Launchpad order to %s", path.c_str());
        return;
    }
    log("saved %zu app(s) to the Launchpad order %s", order.size(), path.c_str());
}

// ---------------------------------------------------------------------------
// Desktop arrangement: the widget cards, and the cells the icons were dragged to
// ---------------------------------------------------------------------------

namespace {

// The saved word for a card kind. These words are the file format, so they are
// written out in full rather than as the enum's numbers: a build that reordered
// WidgetKind must not be able to move the user's cards.
const char* widgetKindWord(WidgetKind k) {
    switch (k) {
        case WidgetKind::Clock: return "clock";
        case WidgetKind::Battery: return "battery";
        case WidgetKind::Calendar: return "calendar";
        case WidgetKind::Weather: return "weather";
        case WidgetKind::DigitalClock: return "digital";
        case WidgetKind::SmartApps: return "smart";
    }
    return "clock";
}

bool widgetKindFromWord(const std::string& s, WidgetKind* out) {
    if (s == "clock") *out = WidgetKind::Clock;
    else if (s == "battery") *out = WidgetKind::Battery;
    else if (s == "calendar") *out = WidgetKind::Calendar;
    else if (s == "weather") *out = WidgetKind::Weather;
    else if (s == "digital") *out = WidgetKind::DigitalClock;
    else if (s == "smart") *out = WidgetKind::SmartApps;
    else return false;
    return true;
}

// A number read back from a file the user may have edited by hand. Anything that
// is not a plain integer reads as absent rather than as zero, so one broken line
// drops out instead of parking a card in the top-left corner.
bool fileInt(const std::string& s, int* out) {
    if (s.empty()) return false;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0') return false;
    *out = int(v);
    return true;
}

}  // namespace

namespace {

std::optional<std::vector<Widget>> loadWidgetsNamed(const char* leaf) {
    const std::string path = configFile(leaf);
    if (path.empty()) return std::nullopt;
    std::ifstream in(path);
    if (!in) return std::nullopt;

    std::vector<Widget> out;
    // A Smart Apps card is a header followed by its apps, so each one is read into
    // `pending` and flushed when the next header (or the end of the file) turns up.
    // The other kinds are a single line and are pushed straight through.
    Widget pending;
    bool inSmart = false;
    auto flush = [&] {
        if (!inSmart) return;
        out.push_back(pending);
        pending = Widget{};
        inSmart = false;
    };

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = splitFields(line);
        if (inSmart && f[0] == "in" && f.size() >= 6) {
            WidgetApp app;
            app.name = f[1];
            app.exec = f[2];
            app.path = f[3];
            app.icon = f[4];
            app.wmClass = f[5];
            if (f.size() > 6) app.stash = f[6];
            // The same rule the desktop and Start menu live by: an entry with
            // neither a command nor a path is not something that can be opened.
            if (!app.exec.empty() || !app.path.empty()) pending.apps.push_back(std::move(app));
            continue;
        }
        flush();
        if (f.size() < 6) continue;
        WidgetKind kind;
        int x = 0, y = 0, w = 0, h = 0, page = 0;
        if (!widgetKindFromWord(f[0], &kind)) continue;
        if (!fileInt(f[1], &x) || !fileInt(f[2], &y) || !fileInt(f[3], &w) ||
            !fileInt(f[4], &h))
            continue;
        if (w <= 0 || h <= 0) continue;
        Widget widget;
        widget.kind = kind;
        widget.rect = Rect{x, y, w, h};
        widget.page = (fileInt(f[5], &page) && page > 0) ? page : 0;
        if (kind == WidgetKind::SmartApps) {
            // The grid travels with the card, so a resized folder comes back at the
            // size it was left. A file hand-edited out of range is clamped rather
            // than dropped: the card is still perfectly usable at 2x2.
            int cols = 2, rows = 2;
            if (f.size() > 6) fileInt(f[6], &cols);
            if (f.size() > 7) fileInt(f[7], &rows);
            widget.cols = std::clamp(cols, metrics::kSmartMin, metrics::kSmartMax);
            widget.rows = std::clamp(rows, metrics::kSmartMin, metrics::kSmartMaxRows);
            if (f.size() > 8) widget.name = f[8];
            pending = std::move(widget);
            inSmart = true;
            continue;
        }
        out.push_back(widget);
    }
    flush();
    // A file that holds no recognisable card reads as no file at all: the default
    // set is a better desktop than an empty one, and a missing file is how the
    // very first session reads anyway.
    if (out.empty()) return std::nullopt;
    return out;
}

bool saveWidgetsNamed(const char* leaf, const std::vector<Widget>& widgets) {
    const std::string path = configFile(leaf);
    if (path.empty()) {
        log("cannot save the widgets: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    std::ostringstream text;
    text << "# win11wm widgets: kind, x, y, w, h, page[, cols, rows, name]\n";
    for (const Widget& w : widgets) {
        text << widgetKindWord(w.kind) << '\t' << w.rect.x << '\t' << w.rect.y << '\t'
             << w.rect.w << '\t' << w.rect.h << '\t' << w.page;
        if (w.kind == WidgetKind::SmartApps) {
            text << '\t' << w.cols << '\t' << w.rows << '\t' << layoutField(w.name);
        }
        text << '\n';
        // A Smart Apps card's contents follow it as "in" records, the same shape
        // the tablet's own folders use: one app per line, a full snapshot of it.
        if (w.kind != WidgetKind::SmartApps) continue;
        for (const WidgetApp& a : w.apps) {
            text << "in\t" << layoutField(a.name) << '\t' << layoutField(a.exec) << '\t'
                 << layoutField(a.path) << '\t' << layoutField(a.icon) << '\t'
                 << layoutField(a.wmClass) << '\t' << layoutField(a.stash) << '\n';
        }
    }
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write the widgets to %s", path.c_str());
        return false;
    }
    log("saved %zu widget(s) to %s", widgets.size(), path.c_str());
    return true;
}

}  // namespace

std::optional<std::vector<Widget>> loadWidgets() { return loadWidgetsNamed("widgets"); }
bool saveWidgets(const std::vector<Widget>& widgets) {
    return saveWidgetsNamed("widgets", widgets);
}
std::optional<std::vector<Widget>> loadTabletWidgets() {
    return loadWidgetsNamed("tablet-widgets");
}
bool saveTabletWidgets(const std::vector<Widget>& widgets) {
    return saveWidgetsNamed("tablet-widgets", widgets);
}

std::map<std::string, Point> loadDesktopIconPlacement() {
    std::map<std::string, Point> out;
    const std::string path = configFile("desktop-icons");
    if (path.empty()) return out;
    std::ifstream in(path);
    if (!in) return out;

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = splitFields(line);
        // The path is the record: without it there is no icon to match, and
        // without both coordinates there is no cell to go to.
        if (f.size() < 3 || f[0].empty()) continue;
        int x = 0, y = 0;
        if (!fileInt(f[1], &x) || !fileInt(f[2], &y)) continue;
        out[f[0]] = Point{x, y};
    }
    return out;
}

bool saveDesktopIconPlacement(const std::map<std::string, Point>& placement) {
    const std::string path = configFile("desktop-icons");
    if (path.empty()) {
        log("cannot save the desktop icon positions: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    std::ostringstream text;
    text << "# win11wm desktop icons: path, x, y\n";
    for (const auto& entry : placement) {
        text << layoutField(entry.first) << '\t' << entry.second.x << '\t'
             << entry.second.y << '\n';
    }
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write the desktop icon positions to %s", path.c_str());
        return false;
    }
    log("saved %zu desktop icon position(s) to %s", placement.size(), path.c_str());
    return true;
}

// Whether the desktop keeps folders and widgets from stacking. Missing or
// unreadable reads as true: keeping the desktop tidy is the point of the
// arrangement, and the option exists to switch the guard *off*.
bool loadDesktopNoOverlap() {
    const std::string path = configFile("desktop-no-overlap");
    if (path.empty()) return true;
    std::ifstream in(path);
    int v = 1;
    if (!(in >> v)) return true;
    return v != 0;
}

bool saveDesktopNoOverlap(bool on) {
    const std::string path = configFile("desktop-no-overlap");
    if (path.empty()) {
        log("cannot save the desktop overlap option: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    if (!writeFileAtomicImpl(path, std::string(on ? "1\n" : "0\n"))) {
        log("cannot write the desktop overlap option to %s", path.c_str());
        return false;
    }
    log("saved desktop no-overlap %d to %s", on ? 1 : 0, path.c_str());
    return true;
}

bool loadTabletMode() {
    const std::string path = configFile("tablet-mode");
    if (path.empty()) return false;
    std::ifstream in(path);
    int v = 0;
    if (!(in >> v)) return false;
    return v != 0;
}

bool saveTabletMode(bool on) {
    const std::string path = configFile("tablet-mode");
    if (path.empty()) {
        log("cannot save the tablet mode option: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    if (!writeFileAtomicImpl(path, std::string(on ? "1\n" : "0\n"))) {
        log("cannot write the tablet mode option to %s", path.c_str());
        return false;
    }
    log("saved tablet mode %d to %s", on ? 1 : 0, path.c_str());
    return true;
}

bool loadLiquidGlass() {
    const std::string path = configFile("liquid-glass");
    if (path.empty()) return true;
    std::ifstream in(path);
    int v = 1;
    if (!(in >> v)) return true;
    return v != 0;
}

bool saveLiquidGlass(bool on) {
    const std::string path = configFile("liquid-glass");
    if (path.empty()) {
        log("cannot save the liquid glass option: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    if (!writeFileAtomicImpl(path, std::string(on ? "1\n" : "0\n"))) {
        log("cannot write the liquid glass option to %s", path.c_str());
        return false;
    }
    log("saved liquid glass %d to %s", on ? 1 : 0, path.c_str());
    return true;
}

bool loadLockKeypad() {
    const std::string path = configFile("lock-keypad");
    if (path.empty()) return true;
    std::ifstream in(path);
    int v = 1;
    if (!(in >> v)) return true;
    return v != 0;
}

bool saveLockKeypad(bool on) {
    const std::string path = configFile("lock-keypad");
    if (path.empty()) {
        log("cannot save the lock keypad option: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    if (!writeFileAtomicImpl(path, std::string(on ? "1\n" : "0\n"))) {
        log("cannot write the lock keypad option to %s", path.c_str());
        return false;
    }
    log("saved lock keypad %d to %s", on ? 1 : 0, path.c_str());
    return true;
}

GlassSettings loadGlassSettings() {
    GlassSettings out;
    const std::string path = configFile("glass-settings");
    if (path.empty()) return out;
    std::ifstream in(path);
    if (!in) return out;
    GlassSettings loaded;
    if (in >> loaded.blur >> loaded.refraction >> loaded.chromAberration >>
            loaded.edgeHighlight >> loaded.specular >> loaded.fresnel >> loaded.zRadius >>
            loaded.brightness >> loaded.saturation >> loaded.shadowOpacity) {
        const auto clamp01 = [](float v) { return std::clamp(v, 0.0f, 1.0f); };
        out.blur = clamp01(loaded.blur);
        out.refraction = clamp01(loaded.refraction);
        out.chromAberration = clamp01(loaded.chromAberration);
        out.edgeHighlight = clamp01(loaded.edgeHighlight);
        out.specular = clamp01(loaded.specular);
        out.fresnel = clamp01(loaded.fresnel);
        out.zRadius = std::clamp(loaded.zRadius, 0.0f, 100.0f);
        out.brightness = std::clamp(loaded.brightness, -0.5f, 0.5f);
        out.saturation = std::clamp(loaded.saturation, -1.0f, 1.0f);
        out.shadowOpacity = clamp01(loaded.shadowOpacity);
    }
    return out;
}

bool saveGlassSettings(const GlassSettings& settings) {
    const std::string path = configFile("glass-settings");
    if (path.empty()) {
        log("cannot save the liquid glass settings: no XDG_CONFIG_HOME or HOME");
        return false;
    }
    std::ostringstream text;
    text << "# win11wm liquid glass: blur refraction chromAberration edgeHighlight "
            "specular fresnel zRadius brightness saturation shadowOpacity\n"
         << settings.blur << ' ' << settings.refraction << ' ' << settings.chromAberration
         << ' ' << settings.edgeHighlight << ' ' << settings.specular << ' '
         << settings.fresnel << ' ' << settings.zRadius << ' ' << settings.brightness << ' '
         << settings.saturation << ' ' << settings.shadowOpacity << '\n';
    if (!writeFileAtomicImpl(path, text.str())) {
        log("cannot write the liquid glass settings to %s", path.c_str());
        return false;
    }
    log("saved liquid glass settings to %s", path.c_str());
    return true;
}

std::string widgetGalleryAppPath() {
    if (const char* env = std::getenv("SUPERNOVA_WIDGET_GALLERY_APP")) {
        if (env[0] != '\0' && access(env, X_OK) == 0) return env;
    }
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        std::string path(exe);
        const size_t slash = path.find_last_of('/');
        if (slash != std::string::npos) {
            path.resize(slash + 1);
            const std::string beside = path + "widget-gallery";
            if (access(beside.c_str(), X_OK) == 0) return beside;
            // In a development build the gallery keeps its app subdirectory.
            const std::string nested = path + "apps/widget_gallery/widget-gallery";
            if (access(nested.c_str(), X_OK) == 0) return nested;
        }
    }
    return {};
}

std::string lockscreenStudioAppPath() {
    if (const char* env = std::getenv("SUPERNOVA_LOCKSCREEN_STUDIO_APP")) {
        if (env[0] != '\0' && access(env, X_OK) == 0) return env;
    }
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        std::string path(exe);
        const size_t slash = path.find_last_of('/');
        if (slash != std::string::npos) {
            path.resize(slash + 1);
            const std::string beside = path + "lockscreen-studio";
            if (access(beside.c_str(), X_OK) == 0) return beside;
            // In a development build the studio keeps its app subdirectory.
            const std::string nested = path + "apps/lockscreen_studio/lockscreen-studio";
            if (access(nested.c_str(), X_OK) == 0) return nested;
        }
    }
    return {};
}

std::string lockscreenSidebarAppPath() {
    if (const char* env = std::getenv("SUPERNOVA_LOCKSCREEN_SIDEBAR_APP")) {
        if (env[0] != '\0' && access(env, X_OK) == 0) return env;
    }
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        std::string path(exe);
        const size_t slash = path.find_last_of('/');
        if (slash != std::string::npos) {
            path.resize(slash + 1);
            const std::string beside = path + "lockscreen-sidebar";
            if (access(beside.c_str(), X_OK) == 0) return beside;
            const std::string nested = path + "apps/lockscreen_sidebar/lockscreen-sidebar";
            if (access(nested.c_str(), X_OK) == 0) return nested;
        }
    }
    return {};
}

std::string explorerAppPath() {
    if (const char* env = std::getenv("SUPERNOVA_EXPLORER_APP")) {
        if (env[0] != '\0' && access(env, X_OK) == 0) return env;
    }
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        std::string path(exe);
        const size_t slash = path.find_last_of('/');
        if (slash != std::string::npos) {
            path.resize(slash + 1);
            const std::string beside = path + "explorer";
            if (access(beside.c_str(), X_OK) == 0) return beside;
            // In a development build Explorer keeps its app subdirectory.
            const std::string nested = path + "apps/explorer/explorer";
            if (access(nested.c_str(), X_OK) == 0) return nested;
        }
    }
    return {};
}

std::string settingsAppPath() {
    if (const char* env = std::getenv("SUPERNOVA_SETTINGS_APP")) {
        if (env[0] != '\0' && access(env, X_OK) == 0) return env;
    }
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        std::string path(exe);
        const size_t slash = path.find_last_of('/');
        if (slash != std::string::npos) {
            path.resize(slash + 1);
            path += "supernova-settings";
            if (access(path.c_str(), X_OK) == 0) return path;
        }
    }
    return {};
}

}  // namespace wm
