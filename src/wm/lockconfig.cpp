#include "lockconfig.h"

#include "imageload.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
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

// The lock screen settings live in the shell's config directory. These helpers
// duplicate the tiny path + atomic-write pieces from apps.cpp rather than depend
// on the shell's X11 translation unit, so the Mayonnaise studio app can link
// this file on its own and write exactly the same format.
std::string configDir() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) {
        if (xdg[0] == '/') return std::string(xdg) + "/win11wm";
    }
    if (const char* home = std::getenv("HOME")) {
        if (home[0] == '/') return std::string(home) + "/.config/win11wm";
    }
    return {};
}

std::string configPath(const char* leaf) {
    const std::string dir = configDir();
    if (dir.empty() || !leaf || !leaf[0]) return {};
    return dir + "/" + leaf;
}

std::string trim(const std::string& s);

std::string sessionWallpaperPath() {
    const std::string path = configPath("wallpaper");
    if (path.empty()) return {};
    std::ifstream in(path);
    std::string line;
    if (!std::getline(in, line)) return {};
    return trim(line);
}

bool writeFileAtomic(const std::string& path, const std::string& text) {
    if (path.empty()) return false;
    const size_t slash = path.find_last_of('/');
    if (slash != std::string::npos) {
        const std::string dir = path.substr(0, slash);
        for (size_t i = 1; i < dir.size(); ++i) {
            if (dir[i] != '/') continue;
            mkdir(dir.substr(0, i).c_str(), 0755);
        }
        mkdir(dir.c_str(), 0755);
    }
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        out << text;
        if (!out) return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

bool regularFile(const std::string& path) {
    struct stat st {};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

int parseInt(const std::string& s, int fallback) {
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    return end && end != s.c_str() ? int(v) : fallback;
}

float parseFloat(const std::string& s, float fallback) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    return end && end != s.c_str() ? float(v) : fallback;
}

uint32_t parseHex(const std::string& s, uint32_t fallback) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    const unsigned long v = std::strtoul(s.c_str(), &end, 16);
    return end && end != s.c_str() ? uint32_t(v) : fallback;
}

void collectImages(const std::string& dir, int depth, std::vector<std::string>* out,
                   std::set<std::string>& seen, size_t cap) {
    struct stat st {};
    if (dir.empty() || out->size() >= cap || stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
        return;
    std::vector<std::string> names;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] != '.') names.emplace_back(e->d_name);
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
        if (out->size() >= cap) break;
        const std::string path = dir + "/" + name;
        struct stat pst {};
        if (stat(path.c_str(), &pst) != 0) continue;
        if (S_ISDIR(pst.st_mode)) {
            if (depth > 0) collectImages(path, depth - 1, out, seen, cap);
            continue;
        }
        if (!regularFile(path) || !isWallpaperImage(path)) continue;
        if (seen.insert(path).second) out->push_back(path);
    }
}

}  // namespace

LockConfig defaultLockConfig() {
    LockConfig c;
    c.widgets.push_back(LockWidget{LockWidgetKind::Weather, 0.07f, 0.56f, 0.27f, 0.12f});
    c.widgets.push_back(LockWidget{LockWidgetKind::Battery, 0.66f, 0.57f, 0.27f, 0.10f});
    return c;
}

LockConfig loadLockConfig() {
    LockConfig c = defaultLockConfig();
    const std::string path = configPath("lockscreen");
    if (path.empty()) return c;
    std::ifstream in(path);
    if (!in) return c;
    std::vector<LockWidget> widgets;
    bool sawWidgets = false;
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(line.substr(0, eq));
        const std::string val = trim(line.substr(eq + 1));

        if (key == "wallpaper") c.wallpaper = val;
        else if (key == "blur") c.blur = std::clamp(parseFloat(val, c.blur), 0.0f, 1.0f);
        else if (key == "dim") c.dim = std::clamp(parseFloat(val, c.dim), 0.0f, 1.0f);
        else if (key == "gradient") c.gradient = std::clamp(parseInt(val, c.gradient), 0, 4);
        else if (key == "gradientStrength")
            c.gradientStrength = std::clamp(parseFloat(val, c.gradientStrength), 0.0f, 1.0f);
        else if (key == "zoom") c.zoom = std::clamp(parseFloat(val, c.zoom), 1.0f, 2.0f);
        else if (key == "panX") c.panX = std::clamp(parseFloat(val, c.panX), -1.0f, 1.0f);
        else if (key == "panY") c.panY = std::clamp(parseFloat(val, c.panY), -1.0f, 1.0f);
        else if (key == "slideshow") c.slideshow = val == "1" || val == "true";
        else if (key == "slideshowSeconds")
            c.slideshowSeconds = std::clamp(parseInt(val, c.slideshowSeconds), 5, 3600);
        else if (key == "clockStyle") c.clockStyle = std::clamp(parseInt(val, c.clockStyle), 0, 4);
        else if (key == "clockSize") c.clockSize = std::clamp(parseFloat(val, c.clockSize), 0.6f, 1.6f);
        else if (key == "clockWeight") c.clockWeight = std::clamp(parseInt(val, c.clockWeight), 0, 2);
        else if (key == "clockColor") c.clockColor = parseHex(val, c.clockColor);
        else if (key == "clockX") c.clockX = std::clamp(parseFloat(val, c.clockX), 0.1f, 0.9f);
        else if (key == "clockY") c.clockY = std::clamp(parseFloat(val, c.clockY), 0.1f, 0.85f);
        else if (key == "use24h") c.use24h = val != "0" && val != "false";
        else if (key == "dateFormat") c.dateFormat = std::clamp(parseInt(val, c.dateFormat), 0, 4);
        else if (key == "fontFace") c.fontFace = std::clamp(parseInt(val, c.fontFace), 0, 2);
        else if (key == "depthEffect") c.depthEffect = val == "1" || val == "true";
        else if (key == "depthIntensity")
            c.depthIntensity = std::clamp(parseFloat(val, c.depthIntensity), 0.0f, 1.0f);
        else if (key == "parallax") c.parallax = std::clamp(parseFloat(val, c.parallax), 0.0f, 1.0f);
        else if (key == "foregroundMask") c.foregroundMask = val == "1" || val == "true";
        else if (key == "glass") c.glass = val == "1" || val == "true";
        else if (key == "glassOpacity")
            c.glassOpacity = std::clamp(parseFloat(val, c.glassOpacity), 0.05f, 0.8f);
        else if (key == "entranceAnim") c.entranceAnim = val != "0" && val != "false";
        else if (key == "autoColor") c.autoColor = val != "0" && val != "false";
        else if (key == "accentColor") c.accentColor = parseHex(val, c.accentColor);
        else if (key == "extractedAccent") c.extractedAccent = val;
        else if (key == "customText") c.customText = val;
        else if (key == "widget") {
            // kind,x,y,w,h
            std::stringstream ss(val);
            std::string part;
            std::vector<std::string> parts;
            while (std::getline(ss, part, ',')) parts.push_back(trim(part));
            if (parts.size() == 5) {
                LockWidget w;
                w.kind = static_cast<LockWidgetKind>(std::clamp(parseInt(parts[0], 0), 0, 6));
                w.x = std::clamp(parseFloat(parts[1], 0.1f), 0.0f, 0.95f);
                w.y = std::clamp(parseFloat(parts[2], 0.1f), 0.0f, 0.95f);
                w.w = std::clamp(parseFloat(parts[3], 0.25f), 0.08f, 0.9f);
                w.h = std::clamp(parseFloat(parts[4], 0.10f), 0.05f, 0.9f);
                widgets.push_back(w);
                sawWidgets = true;
            }
        }
    }
    if (sawWidgets) c.widgets = widgets;
    // An extracted colour saved from the previous session keeps the accent right
    // even before the wallpaper has been decoded again.
    if (!c.extractedAccent.empty())
        c.extracted = parseHex(c.extractedAccent, c.extracted);
    return c;
}

bool saveLockConfig(const LockConfig& cfg) {
    const std::string path = configPath("lockscreen");
    if (path.empty()) return false;
    std::ostringstream out;
    out << "# win11wm lock screen customization\n";
    out << "wallpaper=" << cfg.wallpaper << "\n";
    out << "blur=" << cfg.blur << "\n";
    out << "dim=" << cfg.dim << "\n";
    out << "gradient=" << cfg.gradient << "\n";
    out << "gradientStrength=" << cfg.gradientStrength << "\n";
    out << "zoom=" << cfg.zoom << "\n";
    out << "panX=" << cfg.panX << "\n";
    out << "panY=" << cfg.panY << "\n";
    out << "slideshow=" << (cfg.slideshow ? 1 : 0) << "\n";
    out << "slideshowSeconds=" << cfg.slideshowSeconds << "\n";
    out << "clockStyle=" << cfg.clockStyle << "\n";
    out << "clockSize=" << cfg.clockSize << "\n";
    out << "clockWeight=" << cfg.clockWeight << "\n";
    char hex[16] = {};
    std::snprintf(hex, sizeof hex, "%06X", cfg.clockColor & 0xFFFFFFu);
    out << "clockColor=" << hex << "\n";
    out << "clockX=" << cfg.clockX << "\n";
    out << "clockY=" << cfg.clockY << "\n";
    out << "use24h=" << (cfg.use24h ? 1 : 0) << "\n";
    out << "dateFormat=" << cfg.dateFormat << "\n";
    out << "fontFace=" << cfg.fontFace << "\n";
    out << "depthEffect=" << (cfg.depthEffect ? 1 : 0) << "\n";
    out << "depthIntensity=" << cfg.depthIntensity << "\n";
    out << "parallax=" << cfg.parallax << "\n";
    out << "foregroundMask=" << (cfg.foregroundMask ? 1 : 0) << "\n";
    out << "glass=" << (cfg.glass ? 1 : 0) << "\n";
    out << "glassOpacity=" << cfg.glassOpacity << "\n";
    out << "entranceAnim=" << (cfg.entranceAnim ? 1 : 0) << "\n";
    out << "autoColor=" << (cfg.autoColor ? 1 : 0) << "\n";
    std::snprintf(hex, sizeof hex, "%06X", cfg.accentColor & 0xFFFFFFu);
    out << "accentColor=" << hex << "\n";
    std::snprintf(hex, sizeof hex, "%06X", cfg.extracted & 0xFFFFFFu);
    out << "extractedAccent=" << hex << "\n";
    out << "customText=" << cfg.customText << "\n";
    for (const LockWidget& w : cfg.widgets) {
        out << "widget=" << int(w.kind) << "," << w.x << "," << w.y << "," << w.w << ","
            << w.h << "\n";
    }
    return writeFileAtomic(path, out.str());
}

std::vector<std::string> lockWallpaperLibrary(const std::string& assetDir) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    const auto add = [&](const std::string& raw) {
        const std::string path = trim(raw);
        if (regularFile(path) && isWallpaperImage(path) && seen.insert(path).second)
            out.push_back(path);
    };
    add(assetDir + "/wallpaper/wallpaper.png");
    add(sessionWallpaperPath());
    if (const std::string lib = configPath("wallpaper-library"); !lib.empty()) {
        std::ifstream in(lib);
        std::string line;
        while (std::getline(in, line)) add(line);
    }
    collectImages(configPath("wallpapers"), 1, &out, seen, 48);
    if (const char* home = std::getenv("HOME")) {
        collectImages(std::string(home) + "/Pictures/Wallpapers", 1, &out, seen, 48);
    }
    if (out.empty()) add(assetDir + "/wallpaper/wallpaper.png");
    return out;
}

std::string resolveLockWallpaper(const LockConfig& cfg, const std::string& assetDir) {
    if (!cfg.wallpaper.empty() && regularFile(cfg.wallpaper)) return cfg.wallpaper;
    const std::string session = sessionWallpaperPath();
    if (!session.empty() && regularFile(session)) return session;
    return assetDir + "/wallpaper/wallpaper.png";
}

uint32_t extractAccentColorPixels(const unsigned char* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return 0x4CC2FF;
    // Quantise into a coarse 3D histogram and pick the most popular bucket
    // weighted toward saturated pixels, so a blue sky wins over grey pavement.
    struct Bin {
        double r = 0, g = 0, b = 0, weight = 0;
    };
    Bin bins[4][4][4];
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const unsigned char* p = &rgba[(size_t(y) * size_t(w) + size_t(x)) * 4];
            if (p[3] < 16) continue;
            const int ri = p[0] * 4 / 256, gi = p[1] * 4 / 256, bi = p[2] * 4 / 256;
            const int mx = std::max({p[0], p[1], p[2]});
            const int mn = std::min({p[0], p[1], p[2]});
            const double sat = mx > 0 ? double(mx - mn) / double(mx) : 0.0;
            const double lum = (0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]) / 255.0;
            // Mid-bright saturated colours read well as an accent; very dark and
            // washed-out pixels contribute little.
            const double weight = 0.15 + sat * 1.8 * (0.35 + 0.65 * (1.0 - std::abs(lum - 0.55) * 1.4));
            Bin& bin = bins[ri][gi][bi];
            bin.r += p[0] * weight;
            bin.g += p[1] * weight;
            bin.b += p[2] * weight;
            bin.weight += weight;
        }
    }
    Bin* best = nullptr;
    for (auto& plane : bins)
        for (auto& row : plane)
            for (Bin& b : row)
                if (b.weight > 0.0 && (!best || b.weight > best->weight)) best = &b;
    if (!best || best->weight <= 0.0) return 0x4CC2FF;
    int r = std::clamp(int(best->r / best->weight), 0, 255);
    int g = std::clamp(int(best->g / best->weight), 0, 255);
    int b = std::clamp(int(best->b / best->weight), 0, 255);
    // Lift the colour a little so it reads on a dark scrim.
    const int mx = std::max({r, g, b});
    if (mx < 120) {
        const double k = 140.0 / std::max(mx, 1);
        r = std::clamp(int(r * k), 0, 255);
        g = std::clamp(int(g * k), 0, 255);
        b = std::clamp(int(b * k), 0, 255);
    }
    return (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

uint32_t extractAccentColor(const std::string& path) {
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
    if (!loadImageScaled(path, 48, &rgba, &w, &h, nullptr, nullptr) || w <= 0 || h <= 0)
        return 0x4CC2FF;
    return extractAccentColorPixels(rgba.data(), w, h);
}

const char* lockClockStyleName(int style) {
    static const char* const names[] = {"HyperOS", "Minimal", "Vertical", "Editorial", "Classic"};
    return names[std::clamp(style, 0, 4)];
}

const char* lockFontFaceName(int face) {
    static const char* const names[] = {"Inter", "Serif", "Mono"};
    return names[std::clamp(face, 0, 2)];
}

const char* lockGradientName(int style) {
    static const char* const names[] = {"None", "Vignette", "Sunset", "Ocean", "Aurora"};
    return names[std::clamp(style, 0, 4)];
}

const char* lockWidgetKindName(LockWidgetKind kind) {
    static const char* const names[] = {"Weather", "Battery", "Date", "Calendar",
                                        "Music",   "System",  "Text"};
    return names[std::clamp(int(kind), 0, 6)];
}

}  // namespace wm
