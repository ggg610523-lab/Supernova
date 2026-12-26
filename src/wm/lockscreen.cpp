#include "lockscreen.h"

#include "apps.h"
#include <compositor.h>
#include "i18n.h"
#include "icons.h"
#include "imageload.h"
#include "lockconfig.h"
#include "motion.h"
#include "text.h"
#include "theme.h"
#include "watchmotion.h"

#include <fontconfig/fontconfig.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <iterator>
#include <unordered_map>

#ifdef WIN11WM_HAVE_PAM
#include <security/pam_appl.h>
#endif

namespace wm {
namespace {

constexpr float kPi = 3.14159265358979323846f;

bool fileExists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

std::string homeOf(const std::string& user) {
    if (struct passwd* pw = getpwnam(user.c_str())) return pw->pw_dir ? pw->pw_dir : "";
    return {};
}

std::string avatarFor(const std::string& user) {
    if (user.empty()) return {};
    const std::string accounts = "/var/lib/AccountsService/icons/" + user;
    if (fileExists(accounts)) return accounts;
    const std::string home = homeOf(user);
    if (home.empty()) return {};
    for (const char* leaf : {"/.face", "/.face.icon", "/.face.png"}) {
        const std::string p = home + leaf;
        if (fileExists(p)) return p;
    }
    return {};
}

std::string displayName(const struct passwd& pw) {
    if (!pw.pw_gecos || !pw.pw_gecos[0]) return pw.pw_name ? pw.pw_name : "";
    std::string g = pw.pw_gecos;
    const size_t comma = g.find(',');
    if (comma != std::string::npos) g.resize(comma);
    return g.empty() ? (pw.pw_name ? pw.pw_name : "") : g;
}

bool usableShell(const char* shell) {
    if (!shell || !shell[0]) return true;
    const std::string s = shell;
    return s.find("nologin") == std::string::npos && s.find("/false") == std::string::npos;
}

std::string sessionId() {
    const char* v = std::getenv("XDG_SESSION_ID");
    if (!v || !v[0]) return {};
    std::string s = v;
    for (char& c : s)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') c = '_';
    return s;
}

bool sessionLocked() {
    const std::string sid = sessionId();
    if (sid.empty()) return false;
    const std::string cmd = "loginctl show-session '" + sid + "' -p LockedHint --value 2>/dev/null";
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return false;
    char buf[64] = {};
    const bool ok = std::fgets(buf, sizeof(buf), f) != nullptr;
    pclose(f);
    return ok && trim(buf) == "yes";
}

void runDetached(const std::string& cmd) {
    if (!cmd.empty()) launchApp(cmd);
}

void drawTextCentered(Compositor& comp, Text& text, const std::string& s, int px,
                      Weight weight, const Color& color, const Rect& box, float opacity) {
    if (s.empty()) return;
    const TextTex t = text.get(s, px, weight);
    if (!t.tex) return;
    comp.drawText(t, Rect(box.x + (box.w - t.w) / 2, box.y + (box.h - t.h) / 2, t.w, t.h),
                  color, opacity);
}

void drawTextLeft(Compositor& comp, Text& text, const std::string& s, int px,
                  Weight weight, const Color& color, int x, int centerY, float opacity) {
    if (s.empty()) return;
    const TextTex t = text.get(s, px, weight);
    if (!t.tex) return;
    comp.drawText(t, Rect(x, centerY - t.h / 2, t.w, t.h), color, opacity);
}

void drawTextRight(Compositor& comp, Text& text, const std::string& s, int px, Weight weight,
                   const Color& color, int right, int centerY, float opacity) {
    if (s.empty()) return;
    const TextTex t = text.get(s, px, weight);
    if (!t.tex) return;
    comp.drawText(t, Rect(right - t.w, centerY - t.h / 2, t.w, t.h), color, opacity);
}

Weight weightOf(int w) {
    if (w <= 0) return Weight::Regular;
    if (w == 1) return Weight::Medium;
    return Weight::Bold;
}

std::string two(int v) {
    char b[8];
    std::snprintf(b, sizeof b, "%02d", v);
    return b;
}

std::string formatTime(const struct tm& lt, bool use24h, bool leading) {
    if (use24h) return two(lt.tm_hour) + ":" + two(lt.tm_min);
    int h = lt.tm_hour % 12;
    if (h == 0) h = 12;
    return (leading ? two(h) : std::to_string(h)) + ":" + two(lt.tm_min);
}

std::string formatDate(const struct tm& lt, int fmt) {
    char b[96] = {};
    const char* pattern = "%A, %B %e";
    switch (fmt) {
        case 1: pattern = "%e %B %Y"; break;
        case 2: pattern = "%Y-%m-%d"; break;
        case 3: pattern = "%B %e"; break;
        case 4: pattern = "%a, %d %b"; break;
        default: break;
    }
    std::strftime(b, sizeof b, pattern, &lt);
    return b;
}

std::string upper(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string compactUpper(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// Draws a string with extra letter spacing (editorial caps).
void drawSpacedCentered(Compositor& comp, Text& text, const std::string& s, int px,
                        Weight weight, const Color& c, int cx, int cy, float opacity,
                        int spacing) {
    if (s.empty()) return;
    const TextTex full = text.get(s, px, weight);
    if (!full.tex) return;
    const int total = full.w + spacing * int(s.size() > 0 ? s.size() - 1 : 0);
    int x = cx - total / 2;
    for (size_t i = 0; i < s.size(); ++i) {
        const std::string ch(1, s[i]);
        const TextTex t = text.get(ch, px, weight);
        if (!t.tex) continue;
        comp.drawText(t, Rect(x, cy - t.h / 2, t.w, t.h), c, opacity);
        x += t.w + spacing;
    }
}

uint32_t accentHex(const LockConfig& c) { return c.autoColor ? c.extracted : c.accentColor; }

// ---- CPU image helpers for the lock wallpaper texture ----------------------

void boxDownscale(const unsigned char* src, int sw, int sh, unsigned char* dst, int dw, int dh) {
    for (int y = 0; y < dh; ++y) {
        const int y0 = int(int64_t(y) * sh / dh);
        int y1 = int(int64_t(y + 1) * sh / dh);
        if (y1 <= y0) y1 = std::min(sh, y0 + 1);
        for (int x = 0; x < dw; ++x) {
            const int x0 = int(int64_t(x) * sw / dw);
            int x1 = int(int64_t(x + 1) * sw / dw);
            if (x1 <= x0) x1 = std::min(sw, x0 + 1);
            uint32_t r = 0, g = 0, b = 0, a = 0;
            for (int sy = y0; sy < y1; ++sy) {
                const unsigned char* row = src + (size_t(sy) * size_t(sw) + size_t(x0)) * 4;
                for (int sx = x0; sx < x1; ++sx, row += 4) {
                    r += row[0]; g += row[1]; b += row[2]; a += row[3];
                }
            }
            const uint32_t n = uint32_t(std::max(1, (y1 - y0) * (x1 - x0)));
            unsigned char* out = dst + (size_t(y) * size_t(dw) + size_t(x)) * 4;
            out[0] = static_cast<unsigned char>(r / n);
            out[1] = static_cast<unsigned char>(g / n);
            out[2] = static_cast<unsigned char>(b / n);
            out[3] = static_cast<unsigned char>(a / n);
        }
    }
}

void boxBlurPass(unsigned char* px, int w, int h, int radius, bool horizontal) {
    if (radius <= 0 || w <= 1 || h <= 1) return;
    std::vector<unsigned char> tmp(size_t(w) * size_t(h) * 4);
    const int outer = horizontal ? h : w;
    const int inner = horizontal ? w : h;
    for (int o = 0; o < outer; ++o) {
        int sum[4] = {0, 0, 0, 0};
        int count = 0;
        const auto sample = [&](int i, int sign) {
            i = std::clamp(i, 0, inner - 1);
            const int x = horizontal ? i : o;
            const int y = horizontal ? o : i;
            const unsigned char* p = px + (size_t(y) * w + x) * 4;
            for (int c = 0; c < 4; ++c) sum[c] += sign * p[c];
        };
        for (int i = -radius; i <= radius; ++i) {
            sample(i, +1);
            ++count;
        }
        for (int i = 0; i < inner; ++i) {
            const int x = horizontal ? i : o;
            const int y = horizontal ? o : i;
            unsigned char* d = tmp.data() + (size_t(y) * w + x) * 4;
            for (int c = 0; c < 4; ++c) d[c] = static_cast<unsigned char>(sum[c] / count);
            sample(i - radius, -1);
            sample(i + radius + 1, +1);
        }
    }
    std::memcpy(px, tmp.data(), tmp.size());
}

void boxBlur(unsigned char* px, int w, int h, int radius, int passes) {
    for (int p = 0; p < passes; ++p) {
        boxBlurPass(px, w, h, radius, true);
        boxBlurPass(px, w, h, radius, false);
    }
}

std::string resolveFontFile(const char* const* families, int count) {
    if (!FcInit()) return {};
    for (int i = 0; i < count; ++i) {
        FcPattern* pat = FcNameParse(reinterpret_cast<const FcChar8*>(families[i]));
        if (!pat) continue;
        FcConfigSubstitute(nullptr, pat, FcMatchPattern);
        FcDefaultSubstitute(pat);
        FcResult result = FcResultNoMatch;
        FcPattern* match = FcFontMatch(nullptr, pat, &result);
        FcPatternDestroy(pat);
        if (!match) continue;
        FcChar8* path = nullptr;
        const bool ok = result != FcResultNoMatch &&
                        FcPatternGetString(match, FC_FILE, 0, &path) == FcResultMatch &&
                        path != nullptr;
        if (ok) {
            std::string out = reinterpret_cast<const char*>(path);
            FcPatternDestroy(match);
            if (fileExists(out)) return out;
            continue;
        }
        FcPatternDestroy(match);
    }
    return {};
}

}  // namespace

struct LockScreen::Impl {
    struct User {
        std::string name;
        std::string display;
        std::string avatar;
    };

    // ---- studio UI row model ------------------------------------------------
    enum RowKind { RButton, RSlider, RChoice, RThumb, RToggle };
    enum Group {
        GNone = 0,
        GClose, GSave, GReset, GTab, GTabPrev, GTabNext,
        GBlur, GDim, GGradStrength, GZoom, GPanX, GPanY, GSlideSec,
        GClockStyle, GClockSize, GClockWeight, GClockX, GClockY, GUse24, GDateFmt,
        GFace, GClockColor, GAccentColor, GAutoColor, GGradient,
        GDepth, GDepthInt, GParallax, GFgMask, GGlass, GGlassOp, GEntrance,
        GWallpaper, GWallPrev, GWallNext,
        GAddWidget, GSelectWidget, GRemoveWidget, GWidgetW, GWidgetH, GEditText,
        GSlideshow,
    };
    struct Row {
        int kind = RButton;
        int group = GNone;
        int index = 0;
        float norm = 0.0f;
        Rect r;
    };

    std::string assetDir;
    bool noAuth = false;
    Mode mode = Mode::Lock;
    bool active = false;
    bool revealDirty = false;
    motion::Spring reveal;
    std::string user;
    std::string password;
    std::string error;
    std::string typedError;
    std::vector<User> users;
    int userIndex = 0;
    double lastPoll = 0.0;
    double suppressUntil = 0.0;
    int lastMinute = -1;
    int lastSecond = -1;
    // Weather and media pushed by the shell from its own probes so the clock
    // widgets are live instead of placeholder values.
    std::string weatherCity = "Cupertino";
    int weatherTemp = 72;
    std::string weatherCondition = "Partly Cloudy";
    bool mediaPresent = false;
    std::string mediaTitle;
    std::string mediaArtist;

    // iOS-style lock surface: the clock layer is shown first; tapping, pressing
    // Enter or swiping up raises the passcode layer.
    bool credentialSheet = false;
    bool keypad = true;
    // Setting: when false the sheet uses the macOS-style profile and password
    // field instead of the mobile PIN keypad.
    bool keypadEnabled = true;
    // Unlock animation: the passcode layer slides down and the whole lock
    // surface fades while the desktop underneath is already painted.
    bool closing = false;
    double closeStart = 0.0;
    bool pointerDown = false;
    int pressX = 0;
    int pressY = 0;
    Rect ccButton;
    bool ccRequested = false;
    Rect fieldRect;
    Rect unlockRect;
    Rect cancelRect;
    Rect keypadToggleRect;
    Rect keyRects[12];
    int hoverKey = -1;
    Rect powerButton;
    bool powerMenu = false;
    std::vector<Rect> userRects;
    Rect powerRects[3];
    int hoverPower = -1;
    int hoverUser = -1;
    Rect customizeButton;

    // ---- HyperOS customization state ---------------------------------------
    LockConfig cfg;
    bool cfgLoaded = false;
    std::vector<std::string> wallpapers;
    uint32_t extracted = 0x4CC2FF;
    std::unordered_map<std::string, uint32_t> extractCache;
    double entranceStart = 0.0;
    double slideshowLast = 0.0;
    // Auto-persistence. Any edit bumps cfgDirtyAt and is written shortly after
    // the last change; the config file's mtime is watched so edits made by the
    // Mayonnaise studio app show up here without a restart.
    double cfgDirtyAt = 0.0;
    double lastCfgPoll = 0.0;
    double lastLocalSave = -100000.0;
    long long cfgMtime = 0;

    // wallpaper texture cache (lock screen renders its own wallpaper so blur,
    // zoom, pan and slideshow all work without touching the session wallpaper)
    struct WallBase {
        std::string path;
        std::vector<unsigned char> rgba;
        int w = 0, h = 0;
    } base;
    GLuint wallTex = 0;
    int wallTexW = 0, wallTexH = 0;
    std::string texPath;
    int texQ = -1;
    std::unordered_map<std::string, GLuint> thumbTex;

    // extra typefaces for the clock font selector
    Text serifText;
    Text monoText;
    int serifState = 0, monoState = 0;  // 0 untried, 1 ready, -1 failed

    // parallax
    float parallaxX = 0.0f, parallaxY = 0.0f;
    float targetParallaxX = 0.0f, targetParallaxY = 0.0f;
    double lastStats = 0.0;
    int cpuPct = 12, ramPct = 34, batteryPct = 87;
    bool batteryCharging = false;
    bool hasBattery = false;
    unsigned long long lastCpuTotal = 0, lastCpuIdle = 0;

    // studio
    bool studio = false;
    bool studioOpen = false;
    // When the Mayonnaise sidebar is present the shell draws only the black
    // backdrop, the preview card and its animation; the sidebar itself is that
    // client window.
    bool externalSidebar = false;
    bool externalSidebarSeen = false;
    // The sidebar app is started once the lock screen appears and kept hidden
    // behind the lock until Customize opens it, so its slide-in starts with no
    // app launch delay.
    bool sidebarPreloaded = false;
    double sidebarLaunchAt = 0.0;
    WatchMotion studioMotion;
    double studioAnim = 0.0;
    // The Mayonnaise sidebar maps some time after the launch request, so its
    // slide-in starts when the client actually appears instead of following
    // the preview card's already-finished spring.
    WatchMotion sidebarMotion;
    bool sidebarMotionStarted = false;
    double sidebarAnim = 0.0;
    double studioStart = 0.0;
    int tab = 0;
    int selectedWidget = -1;
    int wallPage = 0;
    bool editingText = false;
    bool draggingSlider = false;
    bool draggingScroll = false;
    int scrollStartY = 0;
    float scrollStartVal = 0.0f;
    float studioScroll = 0.0f;
    float studioScrollTarget = 0.0f;
    float studioScrollMax = 0.0f;
    double lastStudioTick = 0.0;
    double tabAnimStart = 0.0;
    std::unordered_map<int, float> animVal;
    std::unordered_map<int, float> animTarget;
    // The shell's liquid glass shader and Settings-tuned values, set each draw.
    bool glassOn = true;
    GlassSettings glassCfg;
    int viewTop = 0, viewBottom = 0;
    Rect studioPanelRect;
    Rect studioContentRect;
    int dragGroup = GNone;
    int dragWidget = -1;
    int dragMode = 0;  // 0 move, 1 resize
    int dragStartX = 0, dragStartY = 0;
    float dragStartWx = 0.0f, dragStartWy = 0.0f, dragStartWw = 0.0f, dragStartWh = 0.0f;
    std::vector<Row> rows;
    std::vector<Rect> previewWidgetRects;
    Rect previewView;
    int hoverRow = -1;
    std::string toast;
    double toastUntil = 0.0;

    // ------------------------------------------------------------- startup
    long long configFileMtime() const {
        const std::string p = configPath("lockscreen");
        if (p.empty()) return 0;
        struct stat st {};
        if (stat(p.c_str(), &st) != 0) return 0;
        return static_cast<long long>(st.st_mtim.tv_sec) * 1000000000LL +
               static_cast<long long>(st.st_mtim.tv_nsec);
    }

    void loadConfig() {
        cfg = loadLockConfig();
        cfgLoaded = true;
        wallpapers = lockWallpaperLibrary(assetDir);
        extracted = cfg.extracted;
        if (cfg.clockStyle < 0 || cfg.clockStyle > 4) cfg.clockStyle = 0;
        if (cfg.dateFormat < 0 || cfg.dateFormat > 4) cfg.dateFormat = 0;
        slideshowLast = nowMs();
        cfgMtime = configFileMtime();
    }

    void markConfigDirty() { cfgDirtyAt = nowMs(); }

    void persistNow() {
        cfg.extracted = extracted;
        saveLockConfig(cfg);
        cfgDirtyAt = 0.0;
        lastLocalSave = nowMs();
        cfgMtime = configFileMtime();
    }

    // Re-read settings written by another process (the Mayonnaise studio app).
    void reloadConfig() {
        cfg = loadLockConfig();
        if (cfg.clockStyle < 0 || cfg.clockStyle > 4) cfg.clockStyle = 0;
        if (cfg.dateFormat < 0 || cfg.dateFormat > 4) cfg.dateFormat = 0;
        wallpapers = lockWallpaperLibrary(assetDir);
        extracted = cfg.extracted;
        selectedWidget = std::min(selectedWidget, int(cfg.widgets.size()) - 1);
        editingText = false;
        dragWidget = -1;
        slideshowLast = nowMs();
        cfgMtime = configFileMtime();
    }

    void launchSidebarApp() {
        const std::string app = lockscreenSidebarAppPath();
        if (app.empty()) return;
        std::string quoted = "'";
        for (char ch : app) {
            if (ch == '\'') quoted += "'\\''";
            else quoted += ch;
        }
        quoted += "'";
        launchApp(quoted);
        sidebarPreloaded = true;
        sidebarLaunchAt = nowMs();
    }

    // Called by the shell once the lock surface is up, when the Wayland socket
    // and display are ready for the preloaded app.
    void preloadSidebar(bool present, double now) {
        if (!active || studio || studioOpen) return;
        const std::string app = lockscreenSidebarAppPath();
        if (app.empty()) return;
        if (present) {
            sidebarPreloaded = true;
            return;
        }
        if (sidebarPreloaded && now - sidebarLaunchAt < 2500.0) return;
        launchSidebarApp();
    }

    void openStudio() {
        // Customize opens the Mayonnaise sidebar as its own sheet over the live
        // lock screen, using the same Apple Watch studio transition as before.
        // The in-shell sidebar stays as the fallback when the companion binary
        // is not available.
        externalSidebar = false;
        externalSidebarSeen = false;
        if (!lockscreenSidebarAppPath().empty()) {
            if (!sidebarPreloaded) launchSidebarApp();
            externalSidebar = true;
        }
        studio = true;
        studioOpen = true;
        studioStart = nowMs();
        studioAnim = 0.0;
        studioMotion.beginOpen();
        sidebarMotion = WatchMotion{};
        sidebarMotionStarted = false;
        sidebarAnim = 0.0;
        tab = 0;
        studioScroll = 0.0f;
        studioScrollTarget = 0.0f;
        studioScrollMax = 0.0f;
        tabAnimStart = studioStart;
        lastStudioTick = studioStart;
        animTarget.clear();
        draggingScroll = false;
        selectedWidget = cfg.widgets.empty() ? -1 : 0;
        editingText = false;
        draggingSlider = false;
        dragWidget = -1;
    }

    void closeStudio() {
        if (cfgDirtyAt > 0.0) persistNow();
        studioOpen = false;
        studioMotion.beginClose();
        editingText = false;
        draggingSlider = false;
        draggingScroll = false;
        dragWidget = -1;
    }

    void showToast(const std::string& msg) {
        toast = msg;
        toastUntil = nowMs() + 1800.0;
    }

    // -------------------------------------------------------------- accounts
    void loadUsers() {
        users.clear();
        const uid_t me = getuid();
        if (const struct passwd* self = getpwuid(me)) {
            User u;
            u.name = self->pw_name ? self->pw_name : "";
            u.display = displayName(*self);
            u.avatar = avatarFor(u.name);
            if (!u.name.empty()) users.push_back(std::move(u));
        }
        setpwent();
        while (struct passwd* pw = getpwent()) {
            if (!pw->pw_name || !pw->pw_name[0]) continue;
            if (pw->pw_uid < 1000 || pw->pw_uid >= 65534) continue;
            if (!usableShell(pw->pw_shell)) continue;
            const std::string name = pw->pw_name;
            if (std::any_of(users.begin(), users.end(),
                            [&](const User& u) { return u.name == name; }))
                continue;
            User u;
            u.name = name;
            u.display = displayName(*pw);
            u.avatar = avatarFor(name);
            users.push_back(std::move(u));
        }
        endpwent();
        if (users.size() > 1)
            std::sort(users.begin() + 1, users.end(),
                      [](const User& a, const User& b) { return a.display < b.display; });
        userIndex = 0;
        for (size_t i = 0; i < users.size(); ++i)
            if (users[i].name == user) userIndex = int(i);
    }

    const User* selected() const {
        if (users.empty()) return nullptr;
        return &users[size_t(std::clamp(userIndex, 0, int(users.size()) - 1))];
    }

#ifdef WIN11WM_HAVE_PAM
    static int conversation(int n, const struct pam_message** msg,
                            struct pam_response** resp, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (!self || n <= 0 || !msg || !resp) return PAM_CONV_ERR;
        struct pam_response* out =
            static_cast<struct pam_response*>(std::calloc(size_t(n), sizeof(*out)));
        if (!out) return PAM_BUF_ERR;
        for (int i = 0; i < n; ++i) {
            switch (msg[i]->msg_style) {
                case PAM_PROMPT_ECHO_OFF:
                    out[i].resp = strdup(self->password.c_str());
                    break;
                case PAM_PROMPT_ECHO_ON:
                    out[i].resp = strdup(self->user.c_str());
                    break;
                case PAM_ERROR_MSG:
                case PAM_TEXT_INFO:
                    if (msg[i]->msg && msg[i]->msg[0]) self->typedError = msg[i]->msg;
                    break;
                default:
                    break;
            }
        }
        *resp = out;
        return PAM_SUCCESS;
    }

    bool pamAuth(const std::string& name) {
        struct pam_conv conv = {&Impl::conversation, this};
        struct pam_handle* pamh = nullptr;
        int rc = pam_start("login", name.c_str(), &conv, &pamh);
        if (rc != PAM_SUCCESS) return false;
        rc = pam_authenticate(pamh, PAM_SILENT);
        if (rc == PAM_SUCCESS) rc = pam_acct_mgmt(pamh, PAM_SILENT);
        pam_end(pamh, rc);
        return rc == PAM_SUCCESS;
    }
#else
    bool pamAuth(const std::string&) {
        typedError = i18n::tr("PAM support is unavailable");
        return false;
    }
#endif

    void beginClose() {
        closing = true;
        closeStart = nowMs();
        credentialSheet = true;
        error.clear();
    }

    bool authenticate() {
        if (noAuth) {
            if (mode == Mode::Lock) {
                runDetached("loginctl unlock-session");
                suppressUntil = nowMs() + 2500.0;
            }
            beginClose();
            return true;
        }
        if (password.empty()) {
            error = i18n::tr("Enter your password");
            return true;
        }
        const User* u = selected();
        if (!u) {
            error = i18n::tr("No user selected");
            return true;
        }
        user = u->name;
        typedError.clear();
        const bool ok = pamAuth(user);
        password.clear();
        if (ok) {
            if (mode == Mode::Lock) {
                runDetached("loginctl unlock-session");
                suppressUntil = nowMs() + 2500.0;
            }
            beginClose();
        } else {
            error = typedError.empty() ? std::string(i18n::tr("Incorrect password"))
                                       : typedError;
        }
        return true;
    }

    bool submit() {
        if (!active) return false;
        return authenticate();
    }

    bool cycleUser(int delta) {
        if (mode != Mode::Login || users.size() < 2) return false;
        userIndex = (userIndex + delta + int(users.size())) % int(users.size());
        error.clear();
        password.clear();
        return true;
    }

    bool pollLock(double now) {
        if (active || mode != Mode::Lock || now < suppressUntil) return false;
        if (now - lastPoll < 1000.0) return false;
        lastPoll = now;
        if (!sessionLocked()) return false;
        start(Mode::Lock);
        return true;
    }

    void start(Mode m) {
        loadConfig();
        mode = m;
        active = true;
        credentialSheet = (m == Mode::Login);
        keypad = keypadEnabled;
        closing = false;
        closeStart = 0.0;
        pointerDown = false;
        powerMenu = false;
        hoverKey = -1;
        password.clear();
        error.clear();
        typedError.clear();
        reveal.value = 0.0;
        reveal.velocity = 0.0;
        reveal.configureIOS(0.28, 0.86);
        revealDirty = true;
        lastMinute = -1;
        lastSecond = -1;
        entranceStart = nowMs();
        slideshowLast = nowMs();
        studio = false;
        studioOpen = false;
        studioAnim = 0.0;
        studioMotion = WatchMotion{};
        sidebarMotion = WatchMotion{};
        sidebarMotionStarted = false;
        sidebarAnim = 0.0;
        sidebarPreloaded = false;
        sidebarLaunchAt = 0.0;
        externalSidebar = false;
        externalSidebarSeen = false;
        editingText = false;
        parallaxX = parallaxY = targetParallaxX = targetParallaxY = 0.0f;
        if (const char* env = std::getenv("USER"); env && env[0]) user = env;
        if (user.empty()) {
            if (const struct passwd* pw = getpwuid(getuid())) user = pw->pw_name ? pw->pw_name : "";
        }
        loadUsers();
        wallpapers = lockWallpaperLibrary(assetDir);
        if (m == Mode::Lock) {
            if (const char* env = std::getenv("WIN11WM_LOCK_STUDIO")) {
                if (env[0] == '1') openStudio();
            }
        }
    }

    // ------------------------------------------------------- system probes
    bool probeStats(double now) {
        if (now - lastStats < 1000.0) return false;
        lastStats = now;
        const int oldCpu = cpuPct, oldRam = ramPct, oldBat = batteryPct;
        const bool oldHas = hasBattery, oldCh = batteryCharging;
        if (FILE* f = std::fopen("/proc/stat", "r")) {
            char line[256] = {};
            if (std::fgets(line, sizeof line, f)) {
                unsigned long long userT = 0, niceT = 0, sysT = 0, idleT = 0, iow = 0, irq = 0, sirq = 0;
                std::sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu", &userT, &niceT,
                            &sysT, &idleT, &iow, &irq, &sirq);
                const unsigned long long total = userT + niceT + sysT + idleT + iow + irq + sirq;
                if (lastCpuTotal > 0 && total > lastCpuTotal) {
                    const double dt = double(total - lastCpuTotal);
                    const double di = double(idleT - lastCpuIdle);
                    cpuPct = std::clamp(int(std::lround((1.0 - di / dt) * 100.0)), 0, 100);
                }
                lastCpuTotal = total;
                lastCpuIdle = idleT;
            }
            std::fclose(f);
        }
        if (FILE* f = std::fopen("/proc/meminfo", "r")) {
            char line[256] = {};
            unsigned long long total = 0, avail = 0;
            while (std::fgets(line, sizeof line, f)) {
                if (std::sscanf(line, "MemTotal: %llu", &total) == 1) continue;
                if (std::sscanf(line, "MemAvailable: %llu", &avail) == 1) continue;
            }
            std::fclose(f);
            if (total > 0) ramPct = std::clamp(int(std::lround((1.0 - double(avail) / double(total)) * 100.0)), 0, 100);
        }
        hasBattery = false;
        if (FILE* f = std::fopen("/sys/class/power_supply/BAT0/capacity", "r")) {
            int pct = 0;
            if (std::fscanf(f, "%d", &pct) == 1) {
                batteryPct = std::clamp(pct, 0, 100);
                hasBattery = true;
            }
            std::fclose(f);
        }
        if (FILE* f = std::fopen("/sys/class/power_supply/BAT0/status", "r")) {
            char st[32] = {};
            if (std::fgets(st, sizeof st, f)) batteryCharging = std::strncmp(st, "Charging", 8) == 0;
            std::fclose(f);
        }
        return oldCpu != cpuPct || oldRam != ramPct || oldBat != batteryPct ||
               oldHas != hasBattery || oldCh != batteryCharging;
    }

    // --------------------------------------------------------- wallpaper GL
    void ensureWallpaper(Compositor& comp, const std::string& path, float blur) {
        const int q = int(std::lround(std::clamp(blur, 0.0f, 1.0f) * 20.0f));
        if (path != base.path) {
            int w = 0, h = 0, fw = 0, fh = 0;
            std::vector<unsigned char> px;
            if (loadImageScaled(path, 1280, &px, &w, &h, &fw, &fh) && w > 0 && h > 0) {
                base.path = path;
                base.rgba = std::move(px);
                base.w = w;
                base.h = h;
                auto it = extractCache.find(path);
                if (it == extractCache.end()) {
                    const uint32_t acc = extractAccentColor(path);
                    extractCache[path] = acc;
                    extracted = acc;
                } else {
                    extracted = it->second;
                }
                cfg.extracted = extracted;
                texQ = -1;
            }
        }
        if (base.rgba.empty()) return;
        if (texPath != path || texQ != q) {
            std::vector<unsigned char> out;
            int w = base.w, h = base.h;
            if (q == 0) {
                out = base.rgba;
            } else {
                int dw = w, dh = h;
                const int maxD = 480;
                if (std::max(w, h) > maxD) {
                    const double s = double(maxD) / double(std::max(w, h));
                    dw = std::max(1, int(std::lround(w * s)));
                    dh = std::max(1, int(std::lround(h * s)));
                }
                out.resize(size_t(dw) * size_t(dh) * 4);
                boxDownscale(base.rgba.data(), w, h, out.data(), dw, dh);
                boxBlur(out.data(), dw, dh, std::max(1, q / 2 + 1), 2);
                w = dw;
                h = dh;
            }
            if (wallTex) comp.destroyTexture(wallTex);
            wallTex = 0;
            comp.uploadTexture(&wallTex, out.data(), w, h);
            wallTexW = w;
            wallTexH = h;
            texPath = path;
            texQ = q;
        }
    }

    GLuint thumbFor(Compositor& comp, const std::string& path) {
        auto it = thumbTex.find(path);
        if (it != thumbTex.end()) return it->second;
        std::vector<unsigned char> px;
        int w = 0, h = 0;
        GLuint tex = 0;
        if (loadImageScaled(path, 200, &px, &w, &h, nullptr, nullptr) && w > 0 && h > 0)
            comp.uploadTexture(&tex, px.data(), w, h);
        thumbTex[path] = tex;
        return tex;
    }

    Text* faceFor(Text& main) {
        if (cfg.fontFace == int(LockFontFace::Serif)) {
            if (serifState == 0) {
                static const char* const families[] = {"Georgia", "Noto Serif", "DejaVu Serif",
                                                       "Liberation Serif", "serif"};
                const std::string path = resolveFontFile(families, 5);
                serifState = (!path.empty() && serifText.initFromFile(path)) ? 1 : -1;
            }
            if (serifState == 1 && serifText.ready()) return &serifText;
        } else if (cfg.fontFace == int(LockFontFace::Mono)) {
            if (monoState == 0) {
                static const char* const families[] = {"JetBrains Mono", "Noto Sans Mono",
                                                       "DejaVu Sans Mono", "Liberation Mono",
                                                       "monospace"};
                const std::string path = resolveFontFile(families, 5);
                monoState = (!path.empty() && monoText.initFromFile(path)) ? 1 : -1;
            }
            if (monoState == 1 && monoText.ready()) return &monoText;
        }
        return &main;
    }

    // ------------------------------------------------------------ tick logic
    bool tick(double now) {
        bool changed = false;
        if (!active) return pollLock(now);
        if (closing) {
            if (now - closeStart >= 320.0) {
                active = false;
                closing = false;
                credentialSheet = false;
                password.clear();
                studio = false;
                sidebarPreloaded = false;
                externalSidebar = false;
                externalSidebarSeen = false;
            }
            return true;
        }
        if (!reveal.settled(1.0, 0.002)) {
            reveal.step(1.0, 1.0 / 60.0);
            changed = true;
        } else {
            reveal.value = 1.0;
        }
        mode = mode;
        if (probeStats(now)) changed = true;
        if (mode == Mode::Lock) {
            const time_t t = time(nullptr);
            struct tm lt {};
            localtime_r(&t, &lt);
            if (lt.tm_min != lastMinute) {
                lastMinute = lt.tm_min;
                changed = true;
            }
            if (lt.tm_sec != lastSecond) {
                lastSecond = lt.tm_sec;
                changed = true;
            }
        }
        // Smooth pointer parallax.
        if (std::abs(targetParallaxX - parallaxX) > 0.001f ||
            std::abs(targetParallaxY - parallaxY) > 0.001f) {
            parallaxX += (targetParallaxX - parallaxX) * 0.14f;
            parallaxY += (targetParallaxY - parallaxY) * 0.14f;
            changed = true;
        }
        // Slideshow rotation.
        if (cfg.slideshow && !wallpapers.empty() && now - slideshowLast >= cfg.slideshowSeconds * 1000.0) {
            slideshowLast = now;
            std::string cur = resolveLockWallpaper(cfg, assetDir);
            size_t idx = 0;
            for (size_t i = 0; i < wallpapers.size(); ++i)
                if (wallpapers[i] == cur) idx = i;
            idx = (idx + 1) % wallpapers.size();
            cfg.wallpaper = wallpapers[idx];
            changed = true;
        }
        // Auto-persistence: write shortly after the last edit, and pick up
        // changes written by the Mayonnaise studio app while unlocked/on lock.
        if (cfgDirtyAt > 0.0 && now - cfgDirtyAt > 220.0) persistNow();
        if (now - lastCfgPoll > 400.0) {
            lastCfgPoll = now;
            const long long m = configFileMtime();
            if (m != cfgMtime && cfgDirtyAt <= 0.0 && !draggingSlider && dragWidget < 0 &&
                now - lastLocalSave > 500.0) {
                reloadConfig();
                changed = true;
            }
        }
        if (studio) {
            const double dt = lastStudioTick > 0.0
                                  ? std::clamp((now - lastStudioTick) / 1000.0, 0.0, 0.05)
                                  : 1.0 / 60.0;
            lastStudioTick = now;
            // The studio enters and leaves with the shared Apple Watch
            // long-press motion model used by the wallpaper switcher.
            if (studioMotion.step(dt)) {
                studioAnim = std::clamp(studioMotion.progress, 0.0, 1.0);
                changed = true;
            } else if (studioAnim != (studioOpen ? 1.0 : 0.0)) {
                studioAnim = studioOpen ? 1.0 : 0.0;
                changed = true;
            }
            // Slide the Mayonnaise sidebar in on the same Watch spring once
            // its window has mapped.
            if (externalSidebar && externalSidebarSeen) {
                if (!sidebarMotionStarted) {
                    sidebarMotionStarted = true;
                    sidebarMotion.beginOpen();
                    sidebarAnim = 0.0;
                    changed = true;
                }
                if (sidebarMotion.step(dt)) {
                    sidebarAnim = std::clamp(sidebarMotion.progress, 0.0, 1.0);
                    changed = true;
                } else if (sidebarAnim != 1.0) {
                    sidebarAnim = 1.0;
                    changed = true;
                }
            }
            if (!studioOpen && studioAnim <= 0.001 && studioMotion.settled()) {
                studioAnim = 0.0;
                studio = false;
                externalSidebar = false;
                externalSidebarSeen = false;
                studioMotion = WatchMotion{};
                sidebarMotion = WatchMotion{};
                sidebarMotionStarted = false;
                sidebarAnim = 0.0;
            }
            // Apple Watch-like settle: every switch and selection eases on a
            // short damping curve instead of snapping.
            for (const auto& kv : animTarget) {
                float& v = animVal[kv.first];
                v += (kv.second - v) * float(motion::expFraction(dt, 0.09));
                if (std::abs(kv.second - v) < 0.002f) v = kv.second;
            }
            if (!draggingScroll) {
                studioScroll +=
                    (studioScrollTarget - studioScroll) * float(motion::expFraction(dt, 0.11));
                if (std::abs(studioScrollTarget - studioScroll) < 0.2f)
                    studioScroll = studioScrollTarget;
            }
            changed = true;
        }
        return changed;
    }

    // ------------------------------------------------------------- lock draw
    void drawWallpaperLayer(Compositor& comp, int W, int H) {
        drawWallpaperLayer(comp, Rect(0, 0, W, H), 0.0f, 1.0f);
    }

    void drawWallpaperLayer(Compositor& comp, const Rect& dst, float radius, float alpha) {
        const std::string path = resolveLockWallpaper(cfg, assetDir);
        ensureWallpaper(comp, path, cfg.blur);
        const float zoom = std::clamp(cfg.zoom, 1.0f, 2.0f);
        const float vis = 1.0f / zoom;
        const float offX = parallaxX * cfg.parallax * 0.03f;
        const float offY = parallaxY * cfg.parallax * 0.03f;
        float u0 = 0.5f - vis * 0.5f + cfg.panX * 0.5f * (1.0f - vis) + offX;
        float v0 = 0.5f - vis * 0.5f - cfg.panY * 0.5f * (1.0f - vis) + offY;
        u0 = std::clamp(u0, 0.0f, 1.0f - vis);
        v0 = std::clamp(v0, 0.0f, 1.0f - vis);
        if (wallTex) {
            comp.drawTexUV(wallTex, dst, u0, v0, u0 + vis, v0 + vis, radius,
                           rgb(0xFFFFFF), alpha, true, false);
        } else {
            comp.drawWallpaper();
        }
    }

    void drawOverlays(Compositor& comp, int W, int H, float a) {
        drawOverlaysIn(comp, Rect(0, 0, W, H), 0.0f, a);
    }

    void drawOverlaysIn(Compositor& comp, const Rect& area, float radius, float a) {
        const uint32_t acc = accentHex(cfg);
        const Color accent = rgb(acc);
        const float str = std::clamp(cfg.gradientStrength, 0.0f, 1.0f);
        if (cfg.gradient == int(LockGradientStyle::Sunset)) {
            comp.drawGradient(area, radius, rgb(0xFF6A3D, 0.55f * str + 0.10f),
                              rgb(0x2A1152, 0.70f * str + 0.10f), a);
        } else if (cfg.gradient == int(LockGradientStyle::Ocean)) {
            comp.drawGradient(area, radius, rgb(0x0A4D8C, 0.58f * str + 0.08f),
                              rgb(0x00A6A6, 0.48f * str + 0.08f), a);
        } else if (cfg.gradient == int(LockGradientStyle::Aurora)) {
            comp.drawGradient(area, radius, rgb(0x3CD6A0, 0.48f * str + 0.08f),
                              rgb(0x7A4CFF, 0.60f * str + 0.08f), a);
        } else if (cfg.gradient == int(LockGradientStyle::Vignette)) {
            comp.drawGradient(Rect(area.x, area.y, area.w, int(area.h * 0.42f)), radius,
                              rgb(0x000000, 0.46f * str), rgb(0x000000, 0.0f), a);
            comp.drawGradient(Rect(area.x, area.y + int(area.h * 0.58f), area.w,
                                   int(area.h * 0.42f)),
                              radius, rgb(0x000000, 0.0f), rgb(0x000000, 0.52f * str), a);
        }
        if (cfg.dim > 0.001f)
            comp.drawRect(area, radius, rgb(0x000000),
                          std::clamp(cfg.dim, 0.0f, 1.0f) * 0.82f * a);
        // A faint accent wash at the edge keeps the palette tied to the photo.
        if (cfg.depthEffect) {
            comp.drawGradient(Rect(area.x, area.y, area.w, int(area.h * 0.35f)), radius,
                              Color{accent.r, accent.g, accent.b, 0.10f * cfg.depthIntensity},
                              Color{accent.r, accent.g, accent.b, 0.0f}, a);
        }
    }

    void drawClock(Compositor& comp, Text& main, const Rect& view, float a, double now,
                   float pX, float pY) {
        const int W = view.w, H = view.h;
        const float shiftX = -pX * cfg.parallax * 12.0f;
        const int cx = view.x + int(std::lround(cfg.clockX * W + shiftX));
        const int cy = view.y + int(std::lround(cfg.clockY * H - pY * cfg.parallax * 6.0f));
        const Weight wt = weightOf(cfg.clockWeight);
        const Color clockCol = rgb(cfg.clockColor);
        const Color shadow = rgb(0x000000, 0.38f);
        const uint32_t accHex = accentHex(cfg);
        const Color accent = rgb(accHex);
        const time_t nowT = time(nullptr);
        struct tm lt {};
        localtime_r(&nowT, &lt);

        Text& ft = *faceFor(main);
        const int style = std::clamp(cfg.clockStyle, 0, 4);
        const float sz = std::clamp(cfg.clockSize, 0.6f, 1.6f);

        if (style == int(LockClockStyle::Hyper)) {
            int px = std::clamp(int(W * 0.19f * sz), 44, 300);
            px = std::min(px, int(H * 0.40f));
            const std::string tm = formatTime(lt, cfg.use24h, false);
            const int datePx = std::clamp(px / 12, 12, 20);
            const std::string date = formatDate(lt, cfg.dateFormat);
            const TextTex dt = main.get(date, datePx, Weight::Medium);
            const int pillW = (dt.tex ? dt.w : 0) + 46;
            const int pillH = datePx + 18;
            const int pillY = cy - int(px * 0.60f) - pillH;
            if (cfg.glass && dt.tex) {
                const Rect pill(cx - pillW / 2, pillY, pillW, pillH);
                comp.drawRect(pill, pillH * 0.5f, rgb(0x000000, 0.30f), a * 0.82f);
                comp.drawRect(Rect(pill.x, pill.y, pill.w, 1), 0.0f, rgb(0xFFFFFF, 0.16f), a * 0.8f);
                comp.drawRect(Rect(pill.x + 14, pill.y + pillH / 2 - 3, 6, 6), 3.0f,
                              accent, a);
                drawTextCentered(comp, main, date, datePx, Weight::Medium,
                                 rgb(0xFFFFFF, 0.94f),
                                 Rect(pill.x + 12, pill.y, pill.w - 12, pill.h), a);
            } else {
                drawTextCentered(comp, main, date, datePx, Weight::Medium,
                                 rgb(0xFFFFFF, 0.92f), Rect(view.x, pillY, W, pillH), a);
            }
            const TextTex tt = ft.get(tm, px, wt);
            if (tt.tex) {
                const int tx = cx - tt.w / 2;
                const int ty = cy - tt.h / 2;
                comp.drawText(tt, Rect(tx + 2, ty + 5, tt.w, tt.h), shadow, a * 0.55f);
                comp.drawText(tt, Rect(tx, ty, tt.w, tt.h), clockCol, a);
                if (!cfg.use24h) {
                    const char* ampm = lt.tm_hour < 12 ? "AM" : "PM";
                    drawTextLeft(comp, main, ampm, std::max(11, px / 12), Weight::Bold,
                                 rgb(0xFFFFFF, 0.86f), tx + tt.w + 12,
                                 ty + int(tt.h * 0.62f), a);
                }
            }
        } else if (style == int(LockClockStyle::Minimal)) {
            int px = std::clamp(int(W * 0.105f * sz), 36, 160);
            px = std::min(px, int(H * 0.26f));
            const std::string tm = formatTime(lt, cfg.use24h, false);
            const std::string date = formatDate(lt, cfg.dateFormat);
            drawTextCentered(comp, ft, date, std::max(12, px / 5), Weight::Medium,
                             rgb(0xFFFFFF, 0.78f), Rect(view.x, cy - px - 16, W, 24), a);
            const TextTex tt = ft.get(tm, px, wt);
            if (tt.tex) {
                comp.drawText(tt, Rect(cx - tt.w / 2 + 1, cy - tt.h / 2 + 3, tt.w, tt.h), shadow, a * 0.45f);
                comp.drawText(tt, Rect(cx - tt.w / 2, cy - tt.h / 2, tt.w, tt.h), clockCol, a);
                comp.drawRect(Rect(cx - 18, cy + tt.h / 2 + 10, 36, 3), 1.5f, accent, a);
            }
            if (!cfg.use24h) {
                const char* ampm = lt.tm_hour < 12 ? "AM" : "PM";
                drawTextCentered(comp, main, ampm, std::max(11, px / 6), Weight::Bold,
                                 rgb(0xFFFFFF, 0.72f), Rect(view.x, cy + px / 2 + 20, W, 20), a);
            }
        } else if (style == int(LockClockStyle::Vertical)) {
            int px = std::clamp(int(W * 0.135f * sz), 44, 200);
            px = std::min(px, int(H * 0.26f));
            const int hh = cfg.use24h ? lt.tm_hour : (lt.tm_hour % 12 == 0 ? 12 : lt.tm_hour % 12);
            const std::string hline = two(hh);
            const std::string mline = two(lt.tm_min);
            const int lh = int(px * 1.0f);
            const bool stacked = true;
            (void)stacked;
            const TextTex ht = ft.get(hline, px, wt);
            const TextTex mt = ft.get(mline, px, wt);
            if (ht.tex && mt.tex) {
                const int ty = cy - lh;
                comp.drawText(ht, Rect(cx - ht.w / 2 + 2, ty + 5, ht.w, ht.h), shadow, a * 0.5f);
                comp.drawText(ht, Rect(cx - ht.w / 2, ty, ht.w, ht.h), clockCol, a);
                comp.drawText(mt, Rect(cx - mt.w / 2 + 2, ty + lh + 2 + 5, mt.w, mt.h), shadow, a * 0.5f);
                comp.drawText(mt, Rect(cx - mt.w / 2, ty + lh + 2, mt.w, mt.h), clockCol, a);
            }
            drawTextCentered(comp, main, formatDate(lt, cfg.dateFormat), std::max(12, px / 6),
                             Weight::Medium, rgb(0xFFFFFF, 0.84f),
                             Rect(view.x, cy + lh + 18, W, 24), a);
        } else if (style == int(LockClockStyle::Editorial)) {
            int px = std::clamp(int(W * 0.16f * sz), 42, 230);
            px = std::min(px, int(H * 0.32f));
            const std::string tm = formatTime(lt, cfg.use24h, false);
            const std::string date = compactUpper(formatDate(lt, cfg.dateFormat));
            const int datePx = std::clamp(px / 8, 11, 17);
            const TextTex dt = main.get(date, datePx, Weight::Medium);
            const int spacing = std::max(2, datePx / 4);
            const int dw = (dt.tex ? dt.w : 0) + spacing * int(date.size() > 0 ? date.size() - 1 : 0);
            const int dateY = cy - int(px * 0.68f);
            drawSpacedCentered(comp, main, date, datePx, Weight::Medium, rgb(0xFFFFFF, 0.86f),
                               cx, dateY, a, spacing);
            comp.drawRect(Rect(cx - std::min(60, dw / 3), dateY + datePx / 2 + 12,
                               std::min(120, std::max(36, dw / 2)), 2),
                          1.0f, accent, a * 0.9f);
            const TextTex tt = ft.get(tm, px, wt);
            if (tt.tex) {
                comp.drawText(tt, Rect(cx - tt.w / 2 + 1, cy - tt.h / 2 + 3, tt.w, tt.h), shadow, a * 0.42f);
                comp.drawText(tt, Rect(cx - tt.w / 2, cy - tt.h / 2, tt.w, tt.h), clockCol, a);
            }
            const std::string sub = cfg.use24h ? std::string("24 HOUR") : (lt.tm_hour < 12 ? "AM" : "PM");
            drawSpacedCentered(comp, main, sub, std::max(10, datePx - 2), Weight::Medium,
                               accent, cx, cy + px / 2 + 26, a * 0.92f, 3);
        } else {
            // Classic analog face.
            const int r = std::clamp(int(H * 0.17f * sz), 52, 210);
            const Rect disc(cx - r, cy - r, r * 2, r * 2);
            if (cfg.glass) comp.drawRect(disc, float(r), rgb(0x000000, 0.24f), a * 0.86f);
            comp.drawArc(cx, cy, float(r - 1), 2.0f, 0.0f, 1.0f, rgb(0xFFFFFF, 0.22f), a);
            for (int i = 0; i < 12; ++i) {
                const float ang = float(i) * kPi / 6.0f;
                const bool major = i % 3 == 0;
                const float len = major ? r * 0.10f : r * 0.055f;
                const float rr = r * 0.86f - len * 0.5f;
                const int tx = cx + int(std::lround(std::sin(ang) * rr));
                const int ty = cy - int(std::lround(std::cos(ang) * rr));
                comp.drawRectRotated(tx, ty, major ? 3 : 2, int(len), ang, 1.0f,
                                     rgb(0xFFFFFF, major ? 0.92f : 0.45f), a);
            }
            const float sec = float(lt.tm_sec);
            const float minA = (float(lt.tm_min) + sec / 60.0f) * kPi / 30.0f;
            const float hourA = (float(lt.tm_hour % 12) + float(lt.tm_min) / 60.0f) * kPi / 6.0f;
            const auto hand = [&](float ang, float len, int thick, const Color& col) {
                const float rr = len * 0.5f;
                const int hx = cx + int(std::lround(std::sin(ang) * rr));
                const int hy = cy - int(std::lround(std::cos(ang) * rr));
                comp.drawRectRotated(hx, hy, thick, int(len), ang, float(thick) * 0.5f, col, a);
            };
            hand(hourA, r * 0.48f, 5, clockCol);
            hand(minA, r * 0.68f, 3, clockCol);
            hand(sec * kPi / 30.0f, r * 0.76f, 2, accent);
            comp.drawRect(Rect(cx - 4, cy - 4, 8, 8), 4.0f, accent, a);
            drawTextCentered(comp, main, formatDate(lt, cfg.dateFormat), std::max(12, r / 7),
                             Weight::Medium, rgb(0xFFFFFF, 0.86f),
                             Rect(view.x, cy + r + 14, W, 24), a);
        }
    }

    Rect widgetRect(const LockWidget& w, const Rect& view) const {
        return Rect(view.x + int(std::lround(w.x * view.w)), view.y + int(std::lround(w.y * view.h)),
                    std::max(40, int(std::lround(w.w * view.w))),
                    std::max(28, int(std::lround(w.h * view.h))));
    }

    void drawLockWidget(Compositor& comp, Text& main, Text& clockFace, const LockWidget& w,
                        const Rect& view, float a, bool liquidGlass, const GlassSettings& glass,
                        float uiScale) {
        const Rect r = widgetRect(w, view);
        if (r.empty()) return;
        const float rad = std::min(22.0f, r.h * 0.28f);
        if (cfg.glass) {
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
                gp.cornerRadius = rad;
                gp.opacity = a;
                gp.shadowOpacity = glass.shadowOpacity * 0.3f;
                comp.drawLiquidGlass(r, gp);
                comp.drawRect(r, rad, rgb(0x000000, 0.16f + (0.4f - cfg.glassOpacity) * 0.2f), a);
            } else {
                comp.drawRect(r, rad, rgb(0x000000, 0.30f + cfg.glassOpacity * 0.35f), a * 0.92f);
            }
            comp.drawRect(r, rad, rgb(0xFFFFFF, 0.10f), a * 0.6f);
        } else {
            comp.drawRect(r, 10.0f, rgb(0x000000, 0.28f), a * 0.85f);
        }
        const uint32_t accHex = accentHex(cfg);
        const Color accent = rgb(accHex);
        const Color white = rgb(0xFFFFFF);
        const Color muted = rgb(0xFFFFFF, 0.70f);
        const int pad = std::max(8, int(r.h * 0.16f));
        // Preview cards are a scaled-down copy of the full lock screen, so the
        // layout scale comes from the view scale rather than raw pixel height;
        // otherwise preview text stays full size and spills out of its widget.
        const float k = std::clamp(r.h / std::max(1.0f, 84.0f * uiScale), 0.72f, 1.35f) *
                        uiScale;
        const time_t nowT = time(nullptr);
        struct tm lt {};
        localtime_r(&nowT, &lt);

        switch (w.kind) {
            case LockWidgetKind::Weather: {
                const int sunR = std::max(6, int(12 * k));
                const int sx = r.x + pad + sunR;
                const int sy = r.y + r.h / 2;
                comp.drawRect(Rect(sx - sunR, sy - sunR, sunR * 2, sunR * 2), float(sunR), rgb(0xFFD166), a);
                comp.drawRect(Rect(sx - sunR * 2 - 3, sy + 2, sunR * 2 + 16, sunR),
                              float(sunR) * 0.5f, rgb(0xFFFFFF, 0.92f), a);
                drawTextLeft(comp, main, std::to_string(weatherTemp) + "\u00B0",
                             int(24 * k), Weight::Bold, white,
                             sx + sunR * 2 + 16, sy - int(7 * k), a);
                drawTextLeft(comp, main,
                             weatherCondition.empty() ? std::string("Clear") : weatherCondition,
                             int(11 * k), Weight::Medium, muted,
                             sx + sunR * 2 + 16, sy + int(14 * k), a);
                break;
            }
            case LockWidgetKind::Battery: {
                const int pct = hasBattery ? batteryPct : 100;
                const int bw = std::min(int(38 * k), r.w / 2 - pad);
                const int bh = std::max(13, int(17 * k));
                const int bx = r.x + pad;
                const int by = r.y + r.h / 2 - bh / 2;
                comp.drawRect(Rect(bx, by, bw, bh), 4.0f, rgb(0xFFFFFF, 0.55f), a);
                comp.drawRect(Rect(bx + 2, by + 2, bw - 4, bh - 4), 2.0f, rgb(0x000000, 0.55f), a);
                const int fillW = int((bw - 4) * std::clamp(pct / 100.0f, 0.0f, 1.0f));
                comp.drawRect(Rect(bx + 2, by + 2, std::max(1, fillW), bh - 4), 2.0f,
                              pct <= 20 ? rgb(0xFF453A) : rgb(0x34C759), a);
                comp.drawRect(Rect(bx + bw, by + bh / 3, 3, bh / 3), 1.5f, rgb(0xFFFFFF, 0.55f), a);
                drawTextLeft(comp, main, std::to_string(pct) + "%", int(20 * k), Weight::Bold,
                             white, bx + bw + 14, r.y + r.h / 2 - int(5 * k), a);
                drawTextLeft(comp, main, batteryCharging ? "Charging" : "Battery", int(11 * k),
                             Weight::Medium, muted, bx + bw + 14,
                             r.y + r.h / 2 + int(14 * k), a);
                break;
            }
            case LockWidgetKind::Date: {
                char dn[8] = {};
                std::snprintf(dn, sizeof dn, "%d", lt.tm_mday);
                drawTextLeft(comp, main, dn, int(30 * k), Weight::Bold, white, r.x + pad,
                             r.y + r.h / 2 - int(4 * k), a);
                char mon[32] = {};
                std::strftime(mon, sizeof mon, "%A", &lt);
                drawTextLeft(comp, main, mon, int(12 * k), Weight::Medium, muted,
                             r.x + pad + int(52 * k), r.y + r.h / 2 - int(6 * k), a);
                char mon2[32] = {};
                std::strftime(mon2, sizeof mon2, "%B %Y", &lt);
                drawTextLeft(comp, main, mon2, int(11 * k), Weight::Regular, rgb(0xFFFFFF, 0.55f),
                             r.x + pad + int(52 * k), r.y + r.h / 2 + int(13 * k), a);
                break;
            }
            case LockWidgetKind::Calendar: {
                char mon[32] = {};
                std::strftime(mon, sizeof mon, "%B %Y", &lt);
                drawTextLeft(comp, main, mon, int(12 * k), Weight::Bold, white,
                             r.x + pad, r.y + int(14 * k), a);
                // First day of the month and how many days it has.
                struct tm first = lt;
                first.tm_mday = 1;
                mktime(&first);
                const int firstWd = first.tm_wday;  // 0 Sunday
                const int days = (lt.tm_mon == 11) ? 31 : 0;
                int total = days;
                if (total == 0) {
                    struct tm next = first;
                    next.tm_mon += 1;
                    mktime(&next);
                    total = int((mktime(&next) - mktime(&first)) / 86400);
                    if (total <= 0) total = 30;
                }
                const int cols = 7;
                const int top = r.y + int(28 * k);
                const int cellW = std::max(6, (r.w - 2 * pad) / cols);
                const int cellH = std::max(7, std::min(int(12 * k), (r.h - 30) / 6));
                const int dx0 = r.x + pad;
                const char* wd = "SMTWTFS";
                for (int c = 0; c < cols; ++c) {
                    const TextTex t = main.get(std::string(1, wd[c]), std::max(7, int(8 * k)), Weight::Medium);
                    if (t.tex)
                        comp.drawText(t, Rect(dx0 + c * cellW + (cellW - t.w) / 2, top, t.w, t.h),
                                      rgb(0xFFFFFF, 0.45f), a);
                }
                for (int d = 1; d <= total; ++d) {
                    const int cell = firstWd + d - 1;
                    const int row = cell / cols;
                    const int col = cell % cols;
                    const int y = top + int(11 * k) + row * cellH;
                    if (y + cellH > r.bottom()) break;
                    const bool today = d == lt.tm_mday;
                    if (today)
                        comp.drawRect(Rect(dx0 + col * cellW + 1, y, cellW - 2, cellH), 4.0f, accent, a);
                    const TextTex t = main.get(std::to_string(d), std::max(7, int(8 * k)),
                                               today ? Weight::Bold : Weight::Regular);
                    if (t.tex)
                        comp.drawText(t, Rect(dx0 + col * cellW + (cellW - t.w) / 2,
                                              y + (cellH - t.h) / 2, t.w, t.h),
                                      today ? rgb(0xFFFFFF) : rgb(0xFFFFFF, 0.78f), a);
                }
                break;
            }
            case LockWidgetKind::Music: {
                const int cy = r.y + r.h / 2;
                const int nx = r.x + pad + int(10 * k);
                comp.drawRect(Rect(nx - 5, cy + int(4 * k), 10, 8), 5.0f, accent, a);
                comp.drawRect(Rect(nx + 4, cy - int(14 * k), 3, int(19 * k)), 1.5f, accent, a);
                comp.drawRect(Rect(nx + 4, cy - int(14 * k), int(9 * k), 4), 2.0f, accent, a);
                const bool has = mediaPresent && !mediaTitle.empty();
                const std::string line = has && !mediaArtist.empty() ? mediaArtist : "Now Playing";
                const int textX = nx + int(20 * k);
                const int maxW = std::max(10, r.right() - pad - textX);
                int smallPx = std::max(7, int(11 * k));
                int mainPx = std::max(8, int(15 * k));
                while (smallPx > 7 && main.measure(line, smallPx, Weight::Medium) > maxW) --smallPx;
                const std::string title = has ? mediaTitle : std::string("No media");
                std::string shown = title;
                while (mainPx > 8 && main.measure(shown, mainPx, Weight::Bold) > maxW) --mainPx;
                while (shown.size() > 1 && main.measure(shown, mainPx, Weight::Bold) > maxW) {
                    shown.pop_back();
                }
                drawTextLeft(comp, main, line, smallPx, Weight::Medium, muted, textX,
                             cy - int(8 * k), a);
                drawTextLeft(comp, main, shown, mainPx, Weight::Bold, white, textX,
                             cy + int(9 * k), a);
                break;
            }
            case LockWidgetKind::System: {
                const int rowH = std::max(8, (r.h - pad * 2) / 3);
                const int cx = r.x + pad;
                const int rx = r.right() - pad;
                const int row0 = r.y + pad + rowH / 2;
                const int row1 = row0 + rowH;
                const int row2 = row1 + rowH;
                drawTextLeft(comp, main, "System", std::max(7, int(11 * k)), Weight::Medium, muted,
                             cx, row0, a);
                const int barH = std::max(3, int(5 * k));
                const auto barRow = [&](const std::string& label, int pct, int cy, const Color& col) {
                    const int px = std::max(7, int(10 * k));
                    const TextTex lab = main.get(label, px, Weight::Medium);
                    drawTextLeft(comp, main, label, px, Weight::Medium, white, cx, cy, a);
                    const int bx = cx + (lab.tex ? lab.w : 0) + std::max(4, int(8 * k));
                    const int bw = std::max(6, rx - bx);
                    comp.drawRect(Rect(bx, cy - barH / 2, bw, barH), barH * 0.5f,
                                  rgb(0xFFFFFF, 0.18f), a);
                    comp.drawRect(Rect(bx, cy - barH / 2,
                                       std::max(1, int(bw * std::clamp(pct, 0, 100) / 100.0f)),
                                       barH),
                                  barH * 0.5f, col, a);
                };
                barRow("CPU " + std::to_string(cpuPct) + "%", cpuPct, row1, accent);
                barRow("RAM " + std::to_string(ramPct) + "%", ramPct, row2, rgb(0x34C759));
                break;
            }
            case LockWidgetKind::Text: {
                Text& tf = cfg.fontFace == int(LockFontFace::Serif) ? clockFace : main;
                std::string s = cfg.customText.empty() ? std::string("...") : cfg.customText;
                const int maxW = r.w - pad * 2;
                int px = int(20 * k);
                while (px > 9 && tf.measure(s, px, weightOf(cfg.clockWeight)) > maxW) --px;
                // Wrap onto two lines when it still does not fit.
                if (tf.measure(s, px, weightOf(cfg.clockWeight)) > maxW) {
                    std::string line1, line2;
                    for (char c : s) {
                        if (tf.measure(line1 + c, px, weightOf(cfg.clockWeight)) <= maxW) line1 += c;
                        else line2 += c;
                    }
                    const TextTex t1 = tf.get(line1, px, weightOf(cfg.clockWeight));
                    const TextTex t2 = secondLineCache(tf, line2, px);
                    (void)t2;
                    if (t1.tex)
                        comp.drawText(t1, Rect(r.x + (r.w - t1.w) / 2, r.y + r.h / 2 - int(px * 0.85f),
                                              t1.w, t1.h), white, a);
                    if (t2.tex)
                        comp.drawText(t2, Rect(r.x + (r.w - t2.w) / 2, r.y + r.h / 2 + int(px * 0.15f),
                                              t2.w, t2.h), white, a);
                } else {
                    drawTextCentered(comp, tf, s, px, weightOf(cfg.clockWeight), white, r, a);
                }
                break;
            }
        }
    }

    // Text::get uploads through GL and needs the compositor; the caller passes a
    // Text reference that is already bound to the live context, so this helper
    // just reuses it.
    TextTex secondLineCache(Text& tf, const std::string& s, int px) {
        return tf.get(s, px, weightOf(cfg.clockWeight));
    }

    void drawForegroundDepth(Compositor& comp, const Rect& view, float a, float pX,
                             float radius) {
        if (!cfg.depthEffect) return;
        const int W = view.w, H = view.h;
        const float d = std::clamp(cfg.depthIntensity, 0.0f, 1.0f);
        const uint32_t acc = accentHex(cfg);
        const Color base = rgb(acc);
        const int hillH = int(H * (0.58f + 0.10f * d));
        const int shift = int(-pX * cfg.parallax * 34.0f);
        const Color top{base.r * 0.30f, base.g * 0.30f, base.b * 0.30f, 0.0f};
        const Color bot{base.r * 0.20f, base.g * 0.20f, base.b * 0.20f, 0.62f * d};
        if (radius > 0.001f) {
            comp.drawGradient(Rect(view.x, view.y + H - hillH, W, hillH), radius, top, bot, a);
        } else {
            comp.drawGradient(Rect(shift - 60, H - hillH, W + 120, hillH), float(hillH) * 0.42f,
                              top, bot, a);
        }
        if (cfg.foregroundMask) {
            const int aw = int(W * 0.34f);
            const int ax = radius > 0.001f ? view.x + W / 2 - aw / 2 : W / 2 - aw / 2 + shift * 2;
            const Rect arch(ax, view.y + H - hillH + 14 - (radius > 0.001f ? 0 : 0), aw, hillH);
            comp.drawRect(arch, float(aw) * 0.42f,
                          Color{base.r * 0.58f, base.g * 0.58f, base.b * 0.58f, 0.34f * d}, a);
        }
    }

#if 0
    // ---------------------------------------------------------------- studio
    void rowLabel(Compositor& comp, Text& text, const Rect& panel, int y, const std::string& label) {
        (void)panel;
        (void)y;
        (void)label;
        (void)comp;
    }

    void drawSliderRow(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                       const std::string& label, float norm, const std::string& value) {
        const int rowH = 34;
        const Color labelCol = rgb(0xFFFFFF, 0.86f);
        drawTextLeft(comp, text, label, 12, Weight::Medium, labelCol, px, y + rowH / 2, 1.0f);
        drawTextRight(comp, text, value, 11, Weight::Medium, rgb(0xFFFFFF, 0.60f),
                      px + pw, y + rowH / 2, 1.0f);
        const int tx = px + 116;
        const int tw = std::max(30, pw - 116 - 54);
        const int ty = y + rowH / 2;
        comp.drawRect(Rect(tx, ty - 2, tw, 4), 2.0f, rgb(0xFFFFFF, 0.18f), 1.0f);
        const float n = std::clamp(norm, 0.0f, 1.0f);
        comp.drawRect(Rect(tx, ty - 2, int(tw * n), 4), 2.0f, rgb(accentHex(cfg)), 1.0f);
        const int kx = tx + int(tw * n);
        comp.drawRect(Rect(kx - 6, ty - 6, 12, 12), 6.0f, rgb(0xFFFFFF), 1.0f);
        rows.push_back(Row{RSlider, group, 0, n, Rect(tx, ty - 3, tw, 6)});
        y += rowH;
    }

    void drawToggleRow(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                       const std::string& label, bool on) {
        const int rowH = 34;
        drawTextLeft(comp, text, label, 12, Weight::Medium, rgb(0xFFFFFF, 0.86f), px,
                     y + rowH / 2, 1.0f);
        const int tw = 38, th = 20;
        const Rect r(px + pw - tw, y + rowH / 2 - th / 2, tw, th);
        comp.drawRect(r, th * 0.5f, on ? rgb(accentHex(cfg)) : rgb(0xFFFFFF, 0.18f), 1.0f);
        comp.drawRect(Rect(on ? r.right() - th + 2 : r.x + 2, r.y + 2, th - 4, th - 4),
                      (th - 4) * 0.5f, rgb(0xFFFFFF), 1.0f);
        rows.push_back(Row{RToggle, group, 0, on ? 1.0f : 0.0f, r.inflated(8)});
        y += rowH;
    }

    void drawSectionLabel(Compositor& comp, Text& text, int& y, int px,
                          const std::string& label) {
        drawTextLeft(comp, text, upper(label), 10, Weight::Bold, rgb(0xFFFFFF, 0.42f), px,
                     y + 9, 1.0f);
        y += 22;
    }

    void drawChipsRow(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                      const std::string& label, const std::vector<std::string>& opts,
                      int selected) {
        if (!label.empty()) {
            drawTextLeft(comp, text, label, 11, Weight::Medium, rgb(0xFFFFFF, 0.62f), px,
                         y + 16, 1.0f);
            y += 18;
        }
        const int n = int(opts.size());
        if (n <= 0) return;
        const int gap = 6;
        const int chipW = (pw - gap * (n - 1)) / n;
        const int chipH = 30;
        for (int i = 0; i < n; ++i) {
            const Rect r(px + i * (chipW + gap), y, chipW, chipH);
            const bool on = i == selected;
            comp.drawRect(r, 10.0f, on ? rgb(accentHex(cfg), 0.92f) : rgb(0xFFFFFF, 0.10f), 1.0f);
            drawTextCentered(comp, text, opts[size_t(i)], 10, Weight::Medium,
                             on ? rgb(0xFFFFFF) : rgb(0xFFFFFF, 0.78f), r, 1.0f);
            rows.push_back(Row{RChoice, group, i, 0.0f, r});
        }
        y += chipH + 10;
    }

    void drawButtonRow(Compositor& comp, Text& text, const Rect& r, int group, int index,
                       const std::string& label, bool primary) {
        comp.drawRect(r, r.h * 0.5f, primary ? rgb(accentHex(cfg)) : rgb(0xFFFFFF, 0.12f), 1.0f);
        drawTextCentered(comp, text, label, 12, Weight::Medium, rgb(0xFFFFFF), r, 1.0f);
        rows.push_back(Row{RButton, group, index, 0.0f, r});
    }

    void drawSwatches(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                      const std::string& label, const std::vector<uint32_t>& colors,
                      uint32_t selected) {
        drawTextLeft(comp, text, label, 11, Weight::Medium, rgb(0xFFFFFF, 0.62f), px,
                     y + 15, 1.0f);
        y += 20;
        const int n = int(colors.size());
        const int sw = 30;
        const int gap = 10;
        for (int i = 0; i < n; ++i) {
            const Rect r(px + i * (sw + gap), y, sw, sw);
            const bool on = (colors[size_t(i)] & 0xFFFFFF) == (selected & 0xFFFFFF);
            comp.drawRect(r.inflated(2), sw * 0.5f + 2, on ? rgb(accentHex(cfg)) : rgb(0xFFFFFF, 0.15f), 1.0f);
            comp.drawRect(r, sw * 0.5f, rgb(colors[size_t(i)]), 1.0f);
            rows.push_back(Row{RChoice, group, i, 0.0f, r});
        }
        y += sw + 10;
        (void)pw;
    }

    void drawStudio(Compositor& comp, Text& text, int screenW, int screenH) {
        rows.clear();
        previewWidgetRects.clear();
        const bool narrow = screenW < 900;
        Rect panel;
        Rect view;
        if (narrow) {
            const int ph = int(screenH * 0.54f);
            panel = Rect(8, screenH - ph - 8, screenW - 16, ph);
            view = Rect(0, 0, screenW, screenH - ph);
        } else {
            const int pw = std::clamp(int(screenW * 0.35f), 370, 440);
            panel = Rect(screenW - pw - 14, 14, pw, screenH - 28);
            view = Rect(0, 0, screenW - pw - 14, screenH);
        }
        previewView = view;

        // Preview widget hit rects (drawn outlines after the lock content).
        for (size_t i = 0; i < cfg.widgets.size(); ++i) {
            previewWidgetRects.push_back(widgetRect(cfg.widgets[i], view));
        }

        // Panel surface: dark glass with a soft border.
        comp.drawRect(panel.inflated(1), 27.0f, rgb(0xFFFFFF, 0.10f), 1.0f);
        comp.drawRect(panel, 26.0f, rgb(0x0E0E13, 0.88f), 1.0f);
        // Subtle accent glow at the top of the panel.
        comp.drawGradient(Rect(panel.x + 20, panel.y + 2, panel.w - 40, 90), 24.0f,
                          rgb(accentHex(cfg), 0.14f), rgb(accentHex(cfg), 0.0f), 1.0f);

        const int pad = 18;
        const int px = panel.x + pad;
        const int pw = panel.w - pad * 2;
        int y = panel.y + 16;

        // Header.
        drawTextLeft(comp, text, "Lockscreen Studio", 16, Weight::Bold, rgb(0xFFFFFF), px,
                     y + 14, 1.0f);
        const std::string sub = "Customize \u00B7 live preview";
        drawTextLeft(comp, text, sub, 10, Weight::Medium, rgb(0xFFFFFF, 0.50f), px, y + 34, 1.0f);
        const Rect close(panel.right() - pad - 28, y + 2, 28, 28);
        comp.drawRect(close, 14.0f, rgb(0xFFFFFF, 0.10f), 1.0f);
        comp.drawRectRotated(close.x + 14, close.y + 14, 12, 2.0f, -0.785f, 1.0f, rgb(0xFFFFFF, 0.85f), 1.0f);
        comp.drawRectRotated(close.x + 14, close.y + 14, 12, 2.0f, 0.785f, 1.0f, rgb(0xFFFFFF, 0.85f), 1.0f);
        rows.push_back(Row{RButton, GClose, 0, 0.0f, close.inflated(6)});
        y += 52;

        // Tabs.
        static const char* const kTabs[] = {"Wall", "Clock", "Type", "Color", "Widgets", "FX", "Motion"};
        const int tabCount = 7;
        const int tabGap = 4;
        const int tabW = (pw - tabGap * (tabCount - 1)) / tabCount;
        for (int i = 0; i < tabCount; ++i) {
            const Rect r(px + i * (tabW + tabGap), y, tabW, 28);
            const bool on = i == tab;
            comp.drawRect(r, 9.0f, on ? rgb(accentHex(cfg), 0.92f) : rgb(0xFFFFFF, 0.08f), 1.0f);
            drawTextCentered(comp, text, kTabs[i], 10, on ? Weight::Bold : Weight::Medium,
                             on ? rgb(0xFFFFFF) : rgb(0xFFFFFF, 0.66f), r, 1.0f);
            rows.push_back(Row{RChoice, GTab, i, 0.0f, r});
        }
        y += 40;

        // Footer (reserved) and toast.
        const int footerY = panel.bottom() - 52;
        const int contentBottom = footerY - 12;
        if (!toast.empty() && nowMs() < toastUntil) {
            const int tw = text.measure(toast, 10, Weight::Medium) + 24;
            const Rect tr(px + (pw - tw) / 2, footerY - 30, tw, 22);
            comp.drawRect(tr, 11.0f, rgb(accentHex(cfg), 0.85f), 1.0f);
            drawTextCentered(comp, text, toast, 10, Weight::Medium, rgb(0xFFFFFF), tr, 1.0f);
        }

        // ---------------------------------------------------------- tab pages
        if (tab == 0) {
            // Wallpaper gallery: 3 columns, 2 rows per page.
            int gridY = y;
            const int cols = 3;
            const int gap = 8;
            const int cellW = (pw - gap * (cols - 1)) / cols;
            const int cellH = std::min(86, std::max(54, (contentBottom - y - 300) / 2));
            const int perPage = cols * 2;
            const int pages = std::max(1, int((wallpapers.size() + perPage - 1) / perPage));
            wallPage = std::clamp(wallPage, 0, pages - 1);
            const int first = wallPage * perPage;
            const std::string cur = resolveLockWallpaper(cfg, assetDir);
            for (int slot = 0; slot < perPage; ++slot) {
                const int idx = first + slot;
                if (idx >= int(wallpapers.size())) break;
                const int col = slot % cols;
                const int row = slot / cols;
                const Rect r(px + col * (cellW + gap), gridY + row * (cellH + gap), cellW, cellH);
                const GLuint tex = thumbFor(comp, wallpapers[size_t(idx)]);
                if (tex) {
                    // Cover crop into the card.
                    comp.drawTexUV(tex, r, 0.0f, 0.0f, 1.0f, 1.0f, 12.0f, rgb(0xFFFFFF), 1.0f, true, false);
                } else {
                    comp.drawRect(r, 12.0f, rgb(0xFFFFFF, 0.10f), 1.0f);
                }
                const bool on = wallpapers[size_t(idx)] == cur;
                comp.drawRect(r, 12.0f, on ? rgb(accentHex(cfg), 0.25f) : rgb(0x000000, 0.12f), 1.0f);
                if (on) {
                    // Check mark.
                    comp.drawRect(Rect(r.right() - 24, r.y + 8, 16, 16), 8.0f, rgb(accentHex(cfg)), 1.0f);
                    comp.drawRectRotated(r.right() - 19, r.y + 16, 5, 2.0f, -0.7f, 1.0f, rgb(0xFFFFFF), 1.0f);
                    comp.drawRectRotated(r.right() - 14, r.y + 14, 9, 2.0f, 0.6f, 1.0f, rgb(0xFFFFFF), 1.0f);
                }
                rows.push_back(Row{RThumb, GWallpaper, idx, 0.0f, r});
            }
            gridY += 2 * (cellH + gap) + 2;
            if (pages > 1) {
                const Rect prev(px + pw - 74, y - 4, 32, 22);
                const Rect next(px + pw - 36, y - 4, 32, 22);
                comp.drawRect(prev, 8.0f, rgb(0xFFFFFF, 0.10f), 1.0f);
                comp.drawRect(next, 8.0f, rgb(0xFFFFFF, 0.10f), 1.0f);
                drawTextCentered(comp, text, "<", 12, Weight::Bold, rgb(0xFFFFFF, 0.8f), prev, 1.0f);
                drawTextCentered(comp, text, ">", 12, Weight::Bold, rgb(0xFFFFFF, 0.8f), next, 1.0f);
                rows.push_back(Row{RButton, GWallPrev, 0, 0.0f, prev});
                rows.push_back(Row{RButton, GWallNext, 0, 0.0f, next});
            }
            int yy = gridY;
            drawSliderRow(comp, text, yy, px, pw, GBlur, "Blur", cfg.blur,
                          std::to_string(int(std::lround(cfg.blur * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GDim, "Dimming", cfg.dim,
                          std::to_string(int(std::lround(cfg.dim * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GGradStrength, "Gradient", cfg.gradientStrength,
                          std::to_string(int(std::lround(cfg.gradientStrength * 100))) + "%");
            drawChipsRow(comp, text, yy, px, pw, GGradient, "Gradient style",
                         {"None", "Vignette", "Sunset", "Ocean", "Aurora"}, cfg.gradient);
            drawSliderRow(comp, text, yy, px, pw, GZoom, "Crop zoom",
                          (cfg.zoom - 1.0f), std::to_string(int(std::lround(cfg.zoom * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GPanX, "Position X", (cfg.panX + 1.0f) * 0.5f,
                          std::to_string(int(std::lround(cfg.panX * 100))));
            drawSliderRow(comp, text, yy, px, pw, GPanY, "Position Y", (cfg.panY + 1.0f) * 0.5f,
                          std::to_string(int(std::lround(cfg.panY * 100))));
            (void)contentBottom;
        } else if (tab == 1) {
            int yy = y;
            drawSectionLabel(comp, text, yy, px, "Clock style");
            const char* names[5] = {"HyperOS", "Minimal", "Vertical", "Editorial", "Classic"};
            const int gap = 6;
            const int tw = (pw - gap * 4) / 5;
            for (int i = 0; i < 5; ++i) {
                const Rect r(px + i * (tw + gap), yy, tw, 46);
                const bool on = cfg.clockStyle == i;
                comp.drawRect(r, 12.0f, on ? rgb(accentHex(cfg), 0.92f) : rgb(0xFFFFFF, 0.08f), 1.0f);
                drawTextCentered(comp, text, names[i], 9, on ? Weight::Bold : Weight::Medium,
                                 rgb(0xFFFFFF, on ? 1.0f : 0.72f), r, 1.0f);
                rows.push_back(Row{RChoice, GClockStyle, i, 0.0f, r});
            }
            yy += 58;
            drawSliderRow(comp, text, yy, px, pw, GClockSize, "Clock size",
                          (cfg.clockSize - 0.6f) / 1.0f,
                          std::to_string(int(std::lround(cfg.clockSize * 100))) + "%");
            drawChipsRow(comp, text, yy, px, pw, GClockWeight, "Weight",
                         {"Regular", "Medium", "Bold"}, cfg.clockWeight);
            drawSliderRow(comp, text, yy, px, pw, GClockX, "Position X",
                          (cfg.clockX - 0.12f) / 0.76f,
                          std::to_string(int(std::lround(cfg.clockX * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GClockY, "Position Y",
                          (cfg.clockY - 0.10f) / 0.70f,
                          std::to_string(int(std::lround(cfg.clockY * 100))) + "%");
            drawToggleRow(comp, text, yy, px, pw, GUse24, "24-hour clock", cfg.use24h);
            drawChipsRow(comp, text, yy, px, pw, GDateFmt, "Date format",
                         {"Full", "D Month Y", "Y-M-D", "Month D", "Short"},
                         cfg.dateFormat);
        } else if (tab == 2) {
            int yy = y;
            drawSectionLabel(comp, text, yy, px, "Typeface");
            Text& face = *faceFor(text);
            const int gap = 6;
            const int tw = (pw - gap * 2) / 3;
            for (int i = 0; i < 3; ++i) {
                const Rect r(px + i * (tw + gap), yy, tw, 54);
                const bool on = cfg.fontFace == i;
                comp.drawRect(r, 14.0f, on ? rgb(accentHex(cfg), 0.92f) : rgb(0xFFFFFF, 0.08f), 1.0f);
                const char* nm = lockFontFaceName(i);
                drawTextCentered(comp, text, nm, 12, Weight::Bold, rgb(0xFFFFFF), 
                                 Rect(r.x, r.y + 4, r.w, 22), 1.0f);
                drawTextCentered(comp, text, "Aa 12:34", 10, Weight::Regular,
                                 rgb(0xFFFFFF, on ? 0.92f : 0.6f),
                                 Rect(r.x, r.y + 24, r.w, 20), 1.0f);
                rows.push_back(Row{RChoice, GFace, i, 0.0f, r});
            }
            yy += 66;
            drawChipsRow(comp, text, yy, px, pw, GClockWeight, "Weight",
                         {"Regular", "Medium", "Bold"}, cfg.clockWeight);
            // Type specimen drawn in the selected face at the clock size.
            const Rect specimen(px, yy, pw, 74);
            comp.drawRect(specimen, 16.0f, rgb(0x000000, 0.28f), 1.0f);
            const std::string sample = "Aa Bb Cc 0123456789";
            int spx = 26;
            while (spx > 11 && face.measure(sample, spx, weightOf(cfg.clockWeight)) > pw - 28) --spx;
            drawTextCentered(comp, face, sample, spx, weightOf(cfg.clockWeight), rgb(0xFFFFFF),
                             specimen, 1.0f);
            yy += 86;
            drawSliderRow(comp, text, yy, px, pw, GClockSize, "Clock size",
                          (cfg.clockSize - 0.6f) / 1.0f,
                          std::to_string(int(std::lround(cfg.clockSize * 100))) + "%");
            drawChipsRow(comp, text, yy, px, pw, GDateFmt, "Date format",
                         {"Full", "D Month Y", "Y-M-D", "Month D", "Short"},
                         cfg.dateFormat);
            (void)contentBottom;
        } else if (tab == 3) {
            int yy = y;
            drawToggleRow(comp, text, yy, px, pw, GAutoColor,
                          "Auto color from wallpaper", cfg.autoColor);
            char hex[16] = {};
            std::snprintf(hex, sizeof hex, "#%06X", accentHex(cfg));
            drawTextLeft(comp, text, "Accent " + std::string(hex), 10, Weight::Medium,
                         rgb(0xFFFFFF, 0.45f), px, yy + 4, 1.0f);
            yy += 20;
            const uint32_t accents[] = {0x4CC2FF, 0x5E5CE6, 0xFF9F0A, 0x30D158,
                                        0xFF375F, 0xBF5AF2, 0x64D2FF, 0xFFD60A};
            drawSwatches(comp, text, yy, px, pw, GAccentColor, "Accent palette",
                         std::vector<uint32_t>(std::begin(accents), std::end(accents)),
                         accentHex(cfg));
            const uint32_t inks[] = {0xFFFFFF, 0xFFF1DC, 0xCFE8FF, 0xFFD1E0,
                                     0xD8FFE8, 0x111111, 0x4CC2FF, 0xFFD166};
            drawSwatches(comp, text, yy, px, pw, GClockColor, "Clock color",
                         std::vector<uint32_t>(std::begin(inks), std::end(inks)),
                         cfg.clockColor);
            drawChipsRow(comp, text, yy, px, pw, GGradient, "Gradient overlay",
                         {"None", "Vignette", "Sunset", "Ocean", "Aurora"}, cfg.gradient);
            drawSliderRow(comp, text, yy, px, pw, GGradStrength, "Gradient strength",
                          cfg.gradientStrength,
                          std::to_string(int(std::lround(cfg.gradientStrength * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GGlassOp, "Glass opacity",
                          (cfg.glassOpacity - 0.05f) / 0.75f,
                          std::to_string(int(std::lround(cfg.glassOpacity * 100))) + "%");
            drawToggleRow(comp, text, yy, px, pw, GGlass, "Glass widgets", cfg.glass);
        } else if (tab == 4) {
            int yy = y;
            drawSectionLabel(comp, text, yy, px, "Add widget");
            const int cols = 4;
            const int gap = 6;
            const int bw = (pw - gap * (cols - 1)) / cols;
            for (int k = 0; k < 7; ++k) {
                const int col = k % cols;
                const int row = k / cols;
                const Rect r(px + col * (bw + gap), yy + row * 38, bw, 32);
                comp.drawRect(r, 9.0f, rgb(0xFFFFFF, 0.09f), 1.0f);
                drawTextCentered(comp, text, "+ " + std::string(lockWidgetKindName(LockWidgetKind(k))),
                                 9, Weight::Medium, rgb(0xFFFFFF, 0.82f), r, 1.0f);
                rows.push_back(Row{RChoice, GAddWidget, k, 0.0f, r});
            }
            yy += 84;
            drawSectionLabel(comp, text, yy, px, "On screen");
            if (cfg.widgets.empty()) {
                drawTextLeft(comp, text, "No widgets yet. Drag any widget in the preview.",
                             11, Weight::Regular, rgb(0xFFFFFF, 0.45f), px, yy + 10, 1.0f);
                yy += 28;
            } else {
                const int listCols = 2;
                const int lw = (pw - gap) / listCols;
                for (size_t i = 0; i < cfg.widgets.size(); ++i) {
                    const int col = int(i) % listCols;
                    const int row = int(i) / listCols;
                    const Rect r(px + col * (lw + gap), yy + row * 36, lw, 30);
                    const bool on = int(i) == selectedWidget;
                    comp.drawRect(r, 9.0f, on ? rgb(accentHex(cfg), 0.85f) : rgb(0xFFFFFF, 0.09f), 1.0f);
                    drawTextCentered(comp, text, lockWidgetKindName(cfg.widgets[i].kind), 10,
                                     Weight::Medium, rgb(0xFFFFFF, on ? 1.0f : 0.72f), r, 1.0f);
                    rows.push_back(Row{RChoice, GSelectWidget, int(i), 0.0f, r});
                }
                const int rowsUsed = int((cfg.widgets.size() + 1) / 2);
                yy += rowsUsed * 36 + 6;
            }
            if (selectedWidget >= 0 && selectedWidget < int(cfg.widgets.size())) {
                const LockWidget& w = cfg.widgets[size_t(selectedWidget)];
                drawSliderRow(comp, text, yy, px, pw, GWidgetW, "Widget width",
                              (w.w - 0.10f) / 0.70f,
                              std::to_string(int(std::lround(w.w * 100))) + "%");
                drawSliderRow(comp, text, yy, px, pw, GWidgetH, "Widget height",
                              (w.h - 0.06f) / 0.40f,
                              std::to_string(int(std::lround(w.h * 100))) + "%");
                if (w.kind == LockWidgetKind::Text) {
                    const Rect er(px, yy, pw, 32);
                    const bool on = editingText;
                    comp.drawRect(er, 9.0f, on ? rgb(accentHex(cfg), 0.85f) : rgb(0xFFFFFF, 0.10f), 1.0f);
                    const std::string t = editingText ? (cfg.customText + "|") : cfg.customText;
                    drawTextLeft(comp, text, t.empty() ? "Tap to edit text" : t, 11, Weight::Medium,
                                 rgb(0xFFFFFF, 0.9f), er.x + 12, er.y + er.h / 2, 1.0f);
                    rows.push_back(Row{RButton, GEditText, 0, 0.0f, er});
                    yy += 38;
                }
                const Rect rm(px, yy, pw, 32);
                comp.drawRect(rm, 9.0f, rgb(0xFF453A, 0.24f), 1.0f);
                drawTextCentered(comp, text, "Remove selected widget", 11, Weight::Medium,
                                 rgb(0xFF8A80), rm, 1.0f);
                rows.push_back(Row{RButton, GRemoveWidget, 0, 0.0f, rm});
                yy += 38;
            }
            drawTextLeft(comp, text, "Drag widgets in the preview to move \u00B7 corner to resize",
                         9, Weight::Regular, rgb(0xFFFFFF, 0.42f), px, yy + 8, 1.0f);
        } else if (tab == 5) {
            int yy = y;
            drawSectionLabel(comp, text, yy, px, "Depth effect");
            drawToggleRow(comp, text, yy, px, pw, GDepth, "Layered depth effect", cfg.depthEffect);
            drawSliderRow(comp, text, yy, px, pw, GDepthInt, "Depth intensity", cfg.depthIntensity,
                          std::to_string(int(std::lround(cfg.depthIntensity * 100))) + "%");
            drawToggleRow(comp, text, yy, px, pw, GFgMask, "Foreground silhouette", cfg.foregroundMask);
            drawSliderRow(comp, text, yy, px, pw, GParallax, "Parallax strength", cfg.parallax,
                          std::to_string(int(std::lround(cfg.parallax * 100))) + "%");
            yy += 8;
            drawSectionLabel(comp, text, yy, px, "Visual effects");
            drawToggleRow(comp, text, yy, px, pw, GGlass, "Glassmorphism cards", cfg.glass);
            drawSliderRow(comp, text, yy, px, pw, GGlassOp, "Glass opacity",
                          (cfg.glassOpacity - 0.05f) / 0.75f,
                          std::to_string(int(std::lround(cfg.glassOpacity * 100))) + "%");
        } else {
            int yy = y;
            drawSectionLabel(comp, text, yy, px, "Motion");
            drawToggleRow(comp, text, yy, px, pw, GEntrance, "Entrance animation", cfg.entranceAnim);
            drawToggleRow(comp, text, yy, px, pw, GEntrance, "Clock fade & slide", cfg.entranceAnim);
            drawSliderRow(comp, text, yy, px, pw, GParallax, "Parallax movement", cfg.parallax,
                          std::to_string(int(std::lround(cfg.parallax * 100))) + "%");
            yy += 8;
            drawSectionLabel(comp, text, yy, px, "Wallpaper slideshow");
            drawToggleRow(comp, text, yy, px, pw, GSlideshow, "Slideshow", cfg.slideshow);
            drawSliderRow(comp, text, yy, px, pw, GSlideSec, "Interval",
                          (cfg.slideshowSeconds - 5) / 175.0f,
                          std::to_string(cfg.slideshowSeconds) + " s");
            drawSliderRow(comp, text, yy, px, pw, GZoom, "Crop zoom",
                          (cfg.zoom - 1.0f), std::to_string(int(std::lround(cfg.zoom * 100))) + "%");
        }

        // Footer buttons.
        const int gap = 8;
        const int saveW = int((pw - gap) * 0.58f);
        const Rect save(px, footerY, saveW, 38);
        const Rect reset(px + saveW + gap, footerY, pw - saveW - gap, 38);
        drawButtonRow(comp, text, save, GSave, 0, "Save & Apply", true);
        drawButtonRow(comp, text, reset, GReset, 0, "Reset", false);

        // Preview outlines and handles.
        for (size_t i = 0; i < previewWidgetRects.size(); ++i) {
            const Rect r = previewWidgetRects[i];
            if (r.empty()) continue;
            const bool on = int(i) == selectedWidget;
            if (on) {
                comp.drawRect(Rect(r.x - 2, r.y - 2, r.w + 4, 2), 1.0f, rgb(accentHex(cfg)), 1.0f);
                comp.drawRect(Rect(r.x - 2, r.bottom(), r.w + 4, 2), 1.0f, rgb(accentHex(cfg)), 1.0f);
                comp.drawRect(Rect(r.x - 2, r.y - 2, 2, r.h + 4), 1.0f, rgb(accentHex(cfg)), 1.0f);
                comp.drawRect(Rect(r.right(), r.y - 2, 2, r.h + 4), 1.0f, rgb(accentHex(cfg)), 1.0f);
                const Rect handle(r.right() - 10, r.bottom() - 10, 20, 20);
                comp.drawRect(handle, 10.0f, rgb(accentHex(cfg)), 1.0f);
                comp.drawRect(handle.inflated(-6), 4.0f, rgb(0xFFFFFF), 1.0f);
            } else {
                comp.drawRect(Rect(r.x - 1, r.y - 1, r.w + 2, 2), 1.0f, rgb(0xFFFFFF, 0.22f), 1.0f);
                comp.drawRect(Rect(r.x - 1, r.bottom(), r.w + 2, 2), 1.0f, rgb(0xFFFFFF, 0.22f), 1.0f);
                comp.drawRect(Rect(r.x - 1, r.y - 1, 2, r.h + 2), 1.0f, rgb(0xFFFFFF, 0.22f), 1.0f);
                comp.drawRect(Rect(r.right(), r.y - 1, 2, r.h + 2), 1.0f, rgb(0xFFFFFF, 0.22f), 1.0f);
            }
        }
        if (editingText) {
            const int ew = std::min(pw - 20, 260);
            const Rect hint(panel.x + (panel.w - ew) / 2, panel.y + 86, ew, 24);
            comp.drawRect(hint, 12.0f, rgb(accentHex(cfg), 0.9f), 1.0f);
            drawTextCentered(comp, text, "Type custom text \u00B7 Esc to finish", 10,
                             Weight::Medium, rgb(0xFFFFFF), hint, 1.0f);
        }
    }

#endif

    // ---------------------------------------------------------------- studio (Fluent mobile-style sheet)
    bool rowVisible(int y, int h) const {
        return y >= viewTop - 1 && y + h <= viewBottom + 1;
    }

    void studioLayout(int screenW, int screenH, Rect& panel, Rect& view) const {
        Rect avail;
        if (screenW < 900) {
            const int ph = int(screenH * 0.60f);
            panel = Rect(6, screenH - ph - 6, screenW - 12, ph);
            avail = Rect(0, 0, screenW, screenH - ph);
        } else {
            const int pw = std::clamp(int(screenW * 0.44f), 540, 640);
            panel = Rect(screenW - pw - 12, 12, pw, screenH - 24);
            avail = Rect(0, 0, screenW - pw - 12, screenH);
        }
        // The lock screen preview is a rounded card with the screen's own
        // aspect, centred in the space beside (or above) the studio sheet.
        const float aspect =
            std::clamp(float(screenW) / float(std::max(1, screenH)), 1.15f, 2.2f);
        const int margin = screenW < 900 ? 16 : 30;
        const int maxW = std::max(120, avail.w - margin * 2);
        const int maxH = std::max(90, avail.h - margin * 2);
        int cw = std::min(maxW, int(float(maxH) * aspect));
        int ch = int(float(cw) / aspect);
        if (ch > maxH) {
            ch = maxH;
            cw = int(float(ch) * aspect);
        }
        cw = std::max(120, cw);
        ch = std::max(80, ch);
        view = Rect(avail.x + (avail.w - cw) / 2, avail.y + (avail.h - ch) / 2, cw, ch);
    }

    // Every studio surface uses the shell's own liquid glass shader (the same
    // LiquidGlass library and GlassSettings as the taskbar and widgets), never
    // a private acrylic fallback.
    void studioGlassSurface(Compositor& comp, const Rect& r, float radius, float alpha = 1.0f,
                            bool hot = false, bool pressed = false, float shadow = 0.35f,
                            bool button = true) const {
        if (glassOn) {
            LiquidGlassParams gp;
            gp.blurAmount = glassCfg.blur;
            gp.refraction = glassCfg.refraction;
            gp.chromAberration = glassCfg.chromAberration;
            gp.edgeHighlight = glassCfg.edgeHighlight;
            gp.specular = glassCfg.specular;
            gp.fresnel = glassCfg.fresnel;
            gp.zRadius = glassCfg.zRadius;
            gp.saturation = glassCfg.saturation;
            gp.brightness = glassCfg.brightness;
            gp.cornerRadius = radius;
            gp.opacity = alpha;
            gp.shadowOpacity = glassCfg.shadowOpacity * shadow;
            gp.button = button;
            gp.hovered = hot;
            gp.pressed = pressed;
            comp.drawLiquidGlass(r, gp);
        } else {
            comp.drawRect(r, radius, rgb(0x333333), alpha);
        }
    }

    void drawSliderRow(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                       const std::string& label, float norm, const std::string& value) {
        const int rowH = 76;
        if (rowVisible(y, rowH)) {
            drawTextLeft(comp, text, label, 14, Weight::Medium, rgb(0xF2F2F2), px + 2, y + 22,
                         1.0f);
            drawTextRight(comp, text, value, 13, Weight::Medium, rgb(0xB0B0B0), px + pw - 2,
                          y + 22, 1.0f);
            const int ty = y + 54;
            comp.drawRect(Rect(px, ty - 4, pw, 8), 4.0f, rgb(0x4A4A4A), 1.0f);
            const float n = std::clamp(norm, 0.0f, 1.0f);
            const int fx = px + int(std::lround(float(pw) * n));
            comp.drawRect(Rect(px, ty - 4, std::max(8, fx - px), 8), 4.0f, theme::kAccent,
                          1.0f);
            comp.drawRect(Rect(fx - 13, ty - 13, 26, 26), 13.0f, rgb(0xF5F5F5), 1.0f);
            comp.drawRect(Rect(fx - 6, ty - 6, 12, 12), 6.0f, theme::kAccentDeep, 1.0f);
            rows.push_back(Row{RSlider, group, 0, n, Rect(px, ty - 22, pw, 44)});
        }
        y += rowH;
    }

    void drawToggleRow(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                       const std::string& label, bool on) {
        const int rowH = 68, cardH = 56;
        if (rowVisible(y, rowH)) {
            const Rect card(px, y + 4, pw, cardH);
            animTarget[group] = on ? 1.0f : 0.0f;
            auto avIt = animVal.find(group);
            const float av = avIt == animVal.end() ? (on ? 1.0f : 0.0f) : avIt->second;
            studioGlassSurface(comp, card, 10.0f);
            drawTextLeft(comp, text, label, 14, Weight::Medium, rgb(0xF2F2F2), px + 18,
                         card.y + card.h / 2, 1.0f);
            const int tw = 64, th = 36;
            const Rect tr(card.right() - 18 - tw, card.y + (cardH - th) / 2, tw, th);
            comp.drawRect(tr, 18.0f, mixColor(rgb(0x1E1E1E, 0.45f), theme::kAccentDeep, av),
                          1.0f);
            const int knobX = tr.x + 4 + int(std::lround(av * float(tw - th)));
            comp.drawRect(Rect(knobX, tr.y + 4, 28, 28), 14.0f, rgb(0xF5F5F5), 1.0f);
            rows.push_back(Row{RToggle, group, 0, av, card});
        }
        y += rowH;
    }

    void drawSectionLabel(Compositor& comp, Text& text, int& y, int px,
                          const std::string& label) {
        const int h = 34;
        if (rowVisible(y, h))
            drawTextLeft(comp, text, upper(label), 11, Weight::Bold, rgb(0x9E9E9E), px + 4,
                         y + 18, 1.0f);
        y += h;
    }

    void drawChipsRow(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                      const std::string& label, const std::vector<std::string>& opts,
                      int selected) {
        const int n = int(opts.size());
        if (n <= 0) return;
        int yy = y;
        if (!label.empty()) {
            const int lh = 34;
            if (rowVisible(yy, lh))
                drawTextLeft(comp, text, label, 13, Weight::Medium, rgb(0xD0D0D0), px + 2,
                             yy + 16, 1.0f);
            yy += lh;
        }
        const int cols = n <= 3 ? n : (n == 4 ? 2 : 3);
        const int gap = 8, chipH = 54;
        const int totalRows = (n + cols - 1) / cols;
        const int chipW = (pw - gap * (cols - 1)) / cols;
        for (int i = 0; i < n; ++i) {
            const int row = i / cols, col = i % cols;
            const Rect r(px + col * (chipW + gap), yy + row * (chipH + gap), chipW, chipH);
            if (!rowVisible(r.y, chipH)) continue;
            const bool on = i == selected;
            studioGlassSurface(comp, r, 10.0f);
            if (on) comp.drawRect(r, 10.0f, theme::kAccentDeep, 0.82f);
            drawTextCentered(comp, text, opts[size_t(i)], 12, on ? Weight::Bold : Weight::Medium,
                             on ? rgb(0xFFFFFF) : rgb(0xE0E0E0), r, 1.0f);
            rows.push_back(Row{RChoice, group, i, 0.0f, r});
        }
        y = yy + totalRows * chipH + (totalRows - 1) * gap + 12;
    }

    void drawButtonRow(Compositor& comp, Text& text, const Rect& r, int group, int index,
                       const std::string& label, bool primary) {
        if (!rowVisible(r.y, r.h)) return;
        studioGlassSurface(comp, r, 10.0f);
        if (primary) comp.drawRect(r, 10.0f, theme::kAccentDeep, 0.82f);
        drawTextCentered(comp, text, label, 15, Weight::Bold,
                         primary ? rgb(0xFFFFFF) : rgb(0xF0F0F0), r, 1.0f);
        rows.push_back(Row{RButton, group, index, 0.0f, r});
    }

    void drawSwatches(Compositor& comp, Text& text, int& y, int px, int pw, int group,
                      const std::string& label, const std::vector<uint32_t>& colors,
                      uint32_t selected) {
        const int lh = 34;
        if (rowVisible(y, lh))
            drawTextLeft(comp, text, label, 13, Weight::Medium, rgb(0xD0D0D0), px + 2, y + 16,
                         1.0f);
        y += lh;
        const int n = int(colors.size());
        const int cols = 4, gap = 12, sw = 56;
        const int totalRows = (n + cols - 1) / cols;
        for (int i = 0; i < n; ++i) {
            const int row = i / cols, col = i % cols;
            const Rect r(px + col * (sw + gap), y + row * (sw + gap), sw, sw);
            if (!rowVisible(r.y, sw)) continue;
            const bool on = (colors[size_t(i)] & 0xFFFFFF) == (selected & 0xFFFFFF);
            if (on) comp.drawRect(r.inflated(3), sw * 0.5f + 3, theme::kAccent, 1.0f);
            comp.drawRect(r, sw * 0.5f, rgb(colors[size_t(i)]), 1.0f);
            if (on) comp.drawRect(r.inflated(-18), 10.0f, theme::kAccentDeep, 1.0f);
            rows.push_back(Row{RChoice, group, i, 0.0f, r});
        }
        y += totalRows * sw + (totalRows - 1) * gap + 14;
        (void)pw;
    }

    void drawPreviewWidgetHandles(Compositor& comp) {
        for (size_t i = 0; i < previewWidgetRects.size(); ++i) {
            const Rect r = previewWidgetRects[i];
            if (r.empty()) continue;
            const bool on = int(i) == selectedWidget;
            if (on) {
                comp.drawRect(Rect(r.x - 2, r.y - 2, r.w + 4, 2), 1.0f, theme::kAccent, 1.0f);
                comp.drawRect(Rect(r.x - 2, r.bottom(), r.w + 4, 2), 1.0f, theme::kAccent,
                              1.0f);
                comp.drawRect(Rect(r.x - 2, r.y - 2, 2, r.h + 4), 1.0f, theme::kAccent,
                              1.0f);
                comp.drawRect(Rect(r.right(), r.y - 2, 2, r.h + 4), 1.0f, theme::kAccent,
                              1.0f);
                const Rect handle(r.right() - 12, r.bottom() - 12, 24, 24);
                comp.drawRect(handle, 12.0f, theme::kAccentDeep, 1.0f);
                comp.drawRect(handle.inflated(-8), 4.0f, rgb(0xFFFFFF), 1.0f);
            } else {
                comp.drawRect(Rect(r.x - 1, r.y - 1, r.w + 2, 2), 1.0f, rgb(0xFFFFFF, 0.22f),
                              1.0f);
                comp.drawRect(Rect(r.x - 1, r.bottom(), r.w + 2, 2), 1.0f,
                              rgb(0xFFFFFF, 0.22f), 1.0f);
                comp.drawRect(Rect(r.x - 1, r.y - 1, 2, r.h + 2), 1.0f,
                              rgb(0xFFFFFF, 0.22f), 1.0f);
                comp.drawRect(Rect(r.right(), r.y - 1, 2, r.h + 2), 1.0f,
                              rgb(0xFFFFFF, 0.22f), 1.0f);
            }
        }
    }

    void drawStudio(Compositor& comp, Text& text, int screenW, int screenH) {
        rows.clear();
        previewWidgetRects.clear();
        Rect panel, finalView;
        studioLayout(screenW, screenH, panel, finalView);
        const Rect view = previewView.empty() ? finalView : previewView;
        for (size_t i = 0; i < cfg.widgets.size(); ++i)
            previewWidgetRects.push_back(widgetRect(cfg.widgets[i], view));
        // With the Mayonnaise sidebar open, the shell keeps the animated black
        // backdrop and live preview card and leaves the right sheet to the app.
        if (externalSidebar) {
            drawPreviewWidgetHandles(comp);
            return;
        }
        // Slide the sheet in with the same spring as the wallpaper switcher:
        // from the right on desktop, from the bottom on a narrow screen.
        if (screenW < 900)
            panel.y += int(std::lround(watchPanelSlide(studioAnim, float(panel.h))));
        else
            panel.x += int(std::lround(watchPanelSlide(studioAnim, float(panel.w))));
        studioPanelRect = panel;

        // The panel is a sheet of the shell's liquid glass, not a solid slab.
        studioGlassSurface(comp, panel, 26.0f, 1.0f, false, false, 1.0f, false);

        const int pad = 16;
        const int px = panel.x + pad;
        const int pw = panel.w - pad * 2;
        int y = panel.y + 14;

        // Header.
        drawTextLeft(comp, text, "Lockscreen Studio", 20, Weight::Bold, rgb(0xF5F5F5), px,
                     y + 22, 1.0f);
        drawTextLeft(comp, text, "Customize", 12, Weight::Regular, rgb(0xA8A8A8), px, y + 46,
                     1.0f);
        const Rect close(panel.right() - pad - 48, y + 4, 48, 48);
        studioGlassSurface(comp, close, 10.0f);
        comp.drawRectRotated(close.x + 24, close.y + 24, 18, 2.6f, -0.785f, 1.3f,
                             rgb(0xF5F5F5), 1.0f);
        comp.drawRectRotated(close.x + 24, close.y + 24, 18, 2.6f, 0.785f, 1.3f,
                             rgb(0xF5F5F5), 1.0f);
        rows.push_back(Row{RButton, GClose, 0, 0.0f, close});
        y += 68;

        // Tabs: two rows of large touch buttons.
        static const char* const kTabs[] = {"Wallpaper", "Clock", "Type", "Color",
                                            "Widgets", "Effects", "Motion"};
        const int tabGap = 8, tabH = 50;
        const int tabW = (pw - tabGap * 3) / 4;
        for (int i = 0; i < 7; ++i) {
            const int row = i / 4, col = i % 4;
            const Rect r(px + col * (tabW + tabGap), y + row * (tabH + tabGap), tabW, tabH);
            const bool on = i == tab;
            const int key = 10000 + i;
            animTarget[key] = on ? 1.0f : 0.0f;
            auto avIt = animVal.find(key);
            const float av = avIt == animVal.end() ? (on ? 1.0f : 0.0f) : avIt->second;
            studioGlassSurface(comp, r, 10.0f);
            if (av > 0.001f) comp.drawRect(r, 10.0f, theme::kAccentDeep, av * 0.82f);
            drawTextCentered(comp, text, kTabs[i], 12,
                             av > 0.5f ? Weight::Bold : Weight::Medium,
                             mixColor(rgb(0xDDDDDD), rgb(0xFFFFFF), av), r, 1.0f);
            rows.push_back(Row{RChoice, GTab, i, 0.0f, r});
        }
        y += 2 * tabH + tabGap + 14;

        // Footer: huge Reset / Done buttons.
        const int footerH = 56;
        const int footerY = panel.bottom() - 14 - footerH;
        const int contentTop = y;
        const int contentBottom = footerY - 12;
        studioContentRect = Rect(px, contentTop, pw, std::max(0, contentBottom - contentTop));
        viewTop = contentTop;
        viewBottom = contentBottom;
        studioScroll = std::clamp(studioScroll, 0.0f, studioScrollMax);

        // Content (scrolled by dragging the sheet or the mouse wheel).
        const float tabT = float(easeOutCubic(
            std::clamp((nowMs() - tabAnimStart) / 260.0, 0.0, 1.0)));
        const int tabRise = int((1.0f - tabT) * 22.0f);
        int yy = contentTop - int(std::lround(studioScroll)) + tabRise;
        if (tab == 0) {
            // Wallpaper gallery: 3 columns, 2 rows per page.
            const int cols = 3, gap = 10, cellH = 100;
            const int cellW = (pw - gap * (cols - 1)) / cols;
            const int perPage = cols * 2;
            const int pages = std::max(1, int((wallpapers.size() + perPage - 1) / perPage));
            wallPage = std::clamp(wallPage, 0, pages - 1);
            const int first = wallPage * perPage;
            const std::string cur = resolveLockWallpaper(cfg, assetDir);
            for (int slot = 0; slot < perPage; ++slot) {
                const int idx = first + slot;
                if (idx >= int(wallpapers.size())) break;
                const Rect r(px + (slot % cols) * (cellW + gap),
                             yy + (slot / cols) * (cellH + gap), cellW, cellH);
                if (!rowVisible(r.y, cellH)) continue;
                const GLuint tex = thumbFor(comp, wallpapers[size_t(idx)]);
                if (tex)
                    comp.drawTexUV(tex, r, 0.0f, 0.0f, 1.0f, 1.0f, 10.0f, rgb(0xFFFFFF),
                                   1.0f, true, false);
                else
                    studioGlassSurface(comp, r, 10.0f);
                const bool on = wallpapers[size_t(idx)] == cur;
                if (on) {
                    comp.drawRect(r.inflated(3), 12.0f, theme::kAccent, 1.0f);
                    comp.drawRect(Rect(r.right() - 30, r.y + 8, 22, 22), 11.0f,
                                  theme::kAccentDeep, 1.0f);
                    comp.drawRectRotated(r.right() - 24, r.y + 20, 6, 2.6f, -0.7f, 1.3f,
                                         rgb(0xFFFFFF), 1.0f);
                    comp.drawRectRotated(r.right() - 17, r.y + 17, 11, 2.6f, 0.6f, 1.3f,
                                         rgb(0xFFFFFF), 1.0f);
                }
                rows.push_back(Row{RThumb, GWallpaper, idx, 0.0f, r});
            }
            yy += 2 * (cellH + gap) + 2;
            if (pages > 1) {
                const Rect prev(px, yy, 72, 48);
                const Rect next(px + pw - 72, yy, 72, 48);
                if (rowVisible(yy, 48)) {
                    studioGlassSurface(comp, prev, 10.0f);
                    studioGlassSurface(comp, next, 10.0f);
                    drawTextCentered(comp, text, "<", 16, Weight::Bold, rgb(0xF0F0F0), prev,
                                     1.0f);
                    drawTextCentered(comp, text, ">", 16, Weight::Bold, rgb(0xF0F0F0), next,
                                     1.0f);
                    drawTextCentered(comp, text,
                                     std::to_string(wallPage + 1) + " / " +
                                         std::to_string(pages),
                                     13, Weight::Medium, rgb(0xC0C0C0),
                                     Rect(px + 72, yy, pw - 144, 48), 1.0f);
                    rows.push_back(Row{RButton, GWallPrev, 0, 0.0f, prev});
                    rows.push_back(Row{RButton, GWallNext, 0, 0.0f, next});
                }
                yy += 62;
            }
            drawSliderRow(comp, text, yy, px, pw, GBlur, "Blur", cfg.blur,
                          std::to_string(int(std::lround(cfg.blur * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GDim, "Dimming", cfg.dim,
                          std::to_string(int(std::lround(cfg.dim * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GGradStrength, "Gradient",
                          cfg.gradientStrength,
                          std::to_string(int(std::lround(cfg.gradientStrength * 100))) + "%");
            drawChipsRow(comp, text, yy, px, pw, GGradient, "Gradient style",
                         {"None", "Vignette", "Sunset", "Ocean", "Aurora"}, cfg.gradient);
            drawSliderRow(comp, text, yy, px, pw, GZoom, "Crop zoom", (cfg.zoom - 1.0f),
                          std::to_string(int(std::lround(cfg.zoom * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GPanX, "Position X",
                          (cfg.panX + 1.0f) * 0.5f,
                          std::to_string(int(std::lround(cfg.panX * 100))));
            drawSliderRow(comp, text, yy, px, pw, GPanY, "Position Y",
                          (cfg.panY + 1.0f) * 0.5f,
                          std::to_string(int(std::lround(cfg.panY * 100))));
        } else if (tab == 1) {
            drawSectionLabel(comp, text, yy, px, "Clock style");
            drawChipsRow(comp, text, yy, px, pw, GClockStyle, "",
                         {"HyperOS", "Minimal", "Vertical", "Editorial", "Classic"},
                         cfg.clockStyle);
            drawSliderRow(comp, text, yy, px, pw, GClockSize, "Clock size",
                          (cfg.clockSize - 0.6f),
                          std::to_string(int(std::lround(cfg.clockSize * 100))) + "%");
            drawChipsRow(comp, text, yy, px, pw, GClockWeight, "Weight",
                         {"Regular", "Medium", "Bold"}, cfg.clockWeight);
            drawSliderRow(comp, text, yy, px, pw, GClockX, "Position X",
                          (cfg.clockX - 0.12f) / 0.76f,
                          std::to_string(int(std::lround(cfg.clockX * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GClockY, "Position Y",
                          (cfg.clockY - 0.10f) / 0.70f,
                          std::to_string(int(std::lround(cfg.clockY * 100))) + "%");
            drawToggleRow(comp, text, yy, px, pw, GUse24, "24-hour clock", cfg.use24h);
            drawChipsRow(comp, text, yy, px, pw, GDateFmt, "Date format",
                         {"Full", "D Month Y", "Y-M-D", "Month D", "Short"},
                         cfg.dateFormat);
        } else if (tab == 2) {
            drawSectionLabel(comp, text, yy, px, "Typeface");
            Text& face = *faceFor(text);
            const int gap = 8;
            const int tw = (pw - gap * 2) / 3;
            for (int i = 0; i < 3; ++i) {
                const Rect r(px + i * (tw + gap), yy, tw, 92);
                if (!rowVisible(r.y, 92)) continue;
                const bool on = cfg.fontFace == i;
                studioGlassSurface(comp, r, 10.0f);
                if (on) comp.drawRect(r, 10.0f, theme::kAccentDeep, 0.82f);
                drawTextCentered(comp, text, lockFontFaceName(i), 13, Weight::Bold,
                                 rgb(0xFFFFFF), Rect(r.x, r.y + 10, r.w, 30), 1.0f);
                drawTextCentered(comp, text, "Aa 12:34", 11, Weight::Regular,
                                 on ? rgb(0xFFFFFF) : rgb(0xC0C0C0),
                                 Rect(r.x, r.y + 44, r.w, 30), 1.0f);
                rows.push_back(Row{RChoice, GFace, i, 0.0f, r});
            }
            yy += 104;
            drawChipsRow(comp, text, yy, px, pw, GClockWeight, "Weight",
                         {"Regular", "Medium", "Bold"}, cfg.clockWeight);
            const int sh = 96;
            if (rowVisible(yy, sh)) {
                const Rect specimen(px, yy, pw, sh);
                studioGlassSurface(comp, specimen, 10.0f);
                const std::string sample = "Aa Bb Cc 0123456789";
                int spx = 30;
                while (spx > 11 &&
                       face.measure(sample, spx, weightOf(cfg.clockWeight)) > pw - 28)
                    --spx;
                drawTextCentered(comp, face, sample, spx, weightOf(cfg.clockWeight),
                                 rgb(0xF5F5F5), specimen, 1.0f);
            }
            yy += sh + 14;
            drawSliderRow(comp, text, yy, px, pw, GClockSize, "Clock size",
                          (cfg.clockSize - 0.6f),
                          std::to_string(int(std::lround(cfg.clockSize * 100))) + "%");
            drawChipsRow(comp, text, yy, px, pw, GDateFmt, "Date format",
                         {"Full", "D Month Y", "Y-M-D", "Month D", "Short"},
                         cfg.dateFormat);
        } else if (tab == 3) {
            drawToggleRow(comp, text, yy, px, pw, GAutoColor,
                          "Auto color from wallpaper", cfg.autoColor);
            char hex[16] = {};
            std::snprintf(hex, sizeof hex, "#%06X", accentHex(cfg));
            drawSectionLabel(comp, text, yy, px, std::string("Accent ") + hex);
            const uint32_t accents[] = {0x4CC2FF, 0x5E5CE6, 0xFF9F0A, 0x30D158,
                                        0xFF375F, 0xBF5AF2, 0x64D2FF, 0xFFD60A};
            drawSwatches(comp, text, yy, px, pw, GAccentColor, "Accent palette",
                         std::vector<uint32_t>(std::begin(accents), std::end(accents)),
                         accentHex(cfg));
            const uint32_t inks[] = {0xFFFFFF, 0xFFF1DC, 0xCFE8FF, 0xFFD1E0,
                                     0xD8FFE8, 0x111111, 0x4CC2FF, 0xFFD166};
            drawSwatches(comp, text, yy, px, pw, GClockColor, "Clock color",
                         std::vector<uint32_t>(std::begin(inks), std::end(inks)),
                         cfg.clockColor);
            drawChipsRow(comp, text, yy, px, pw, GGradient, "Gradient overlay",
                         {"None", "Vignette", "Sunset", "Ocean", "Aurora"}, cfg.gradient);
            drawSliderRow(comp, text, yy, px, pw, GGradStrength, "Gradient strength",
                          cfg.gradientStrength,
                          std::to_string(int(std::lround(cfg.gradientStrength * 100))) + "%");
            drawSliderRow(comp, text, yy, px, pw, GGlassOp, "Glass opacity",
                          (cfg.glassOpacity - 0.05f) / 0.75f,
                          std::to_string(int(std::lround(cfg.glassOpacity * 100))) + "%");
            drawToggleRow(comp, text, yy, px, pw, GGlass, "Glass widgets", cfg.glass);
        } else if (tab == 4) {
            drawSectionLabel(comp, text, yy, px, "Add widget");
            const int cols = 2, gap = 10, bw = (pw - gap) / cols, bh = 56;
            for (int k = 0; k < 7; ++k) {
                const Rect r(px + (k % cols) * (bw + gap), yy + (k / cols) * (bh + 10), bw,
                             bh);
                if (!rowVisible(r.y, bh)) continue;
                studioGlassSurface(comp, r, 10.0f);
                drawTextCentered(comp, text,
                                 "+ " + std::string(lockWidgetKindName(LockWidgetKind(k))), 13,
                                 Weight::Medium, rgb(0xEBEBEB), r, 1.0f);
                rows.push_back(Row{RChoice, GAddWidget, k, 0.0f, r});
            }
            yy += 4 * (bh + 10) + 8;
            drawSectionLabel(comp, text, yy, px, "On screen");
            if (cfg.widgets.empty()) {
                const Rect er(px, yy, pw, 56);
                if (rowVisible(er.y, 56))
                    drawTextCentered(comp, text, "No widgets yet", 13, Weight::Regular,
                                     rgb(0xA8A8A8), er, 1.0f);
                yy += 64;
            } else {
                const int listCols = 2, lgap = 10;
                const int lw = (pw - lgap) / listCols;
                const int lh = 52;
                for (size_t i = 0; i < cfg.widgets.size(); ++i) {
                    const int col = int(i) % listCols, row = int(i) / listCols;
                    const Rect r(px + col * (lw + lgap), yy + row * (lh + 8), lw, lh);
                    if (!rowVisible(r.y, lh)) continue;
                    const bool on = int(i) == selectedWidget;
                    studioGlassSurface(comp, r, 10.0f);
                    if (on) comp.drawRect(r, 10.0f, theme::kAccentDeep, 0.82f);
                    drawTextCentered(comp, text, lockWidgetKindName(cfg.widgets[i].kind), 12,
                                     Weight::Medium, on ? rgb(0xFFFFFF) : rgb(0xDCDCDC), r,
                                     1.0f);
                    rows.push_back(Row{RChoice, GSelectWidget, int(i), 0.0f, r});
                }
                const int rowsUsed = int((cfg.widgets.size() + 1) / 2);
                yy += rowsUsed * (lh + 8) + 6;
            }
            if (selectedWidget >= 0 && selectedWidget < int(cfg.widgets.size())) {
                const LockWidget& w = cfg.widgets[size_t(selectedWidget)];
                drawSliderRow(comp, text, yy, px, pw, GWidgetW, "Widget width",
                              (w.w - 0.10f) / 0.70f,
                              std::to_string(int(std::lround(w.w * 100))) + "%");
                drawSliderRow(comp, text, yy, px, pw, GWidgetH, "Widget height",
                              (w.h - 0.06f) / 0.40f,
                              std::to_string(int(std::lround(w.h * 100))) + "%");
                if (w.kind == LockWidgetKind::Text) {
                    const Rect er(px, yy, pw, 56);
                    if (rowVisible(er.y, 56)) {
                        const bool on = editingText;
                        studioGlassSurface(comp, er, 10.0f);
                        if (on) comp.drawRect(er, 10.0f, theme::kAccentDeep, 0.82f);
                        const std::string t =
                            editingText ? (cfg.customText + "|") : cfg.customText;
                        drawTextLeft(comp, text, t.empty() ? "Tap to edit text" : t, 13,
                                     Weight::Medium, rgb(0xF0F0F0), er.x + 16,
                                     er.y + er.h / 2, 1.0f);
                        rows.push_back(Row{RButton, GEditText, 0, 0.0f, er});
                    }
                    yy += 66;
                }
                const Rect rm(px, yy, pw, 56);
                drawButtonRow(comp, text, rm, GRemoveWidget, 0, "Remove selected widget",
                              false);
                yy += 66;
            }
            if (rowVisible(yy, 26))
                drawTextLeft(comp, text, "Drag widgets in the preview \u00B7 corner to resize",
                             12, Weight::Regular, rgb(0x9E9E9E), px + 2, yy + 12, 1.0f);
            yy += 32;
        } else if (tab == 5) {
            drawSectionLabel(comp, text, yy, px, "Depth effect");
            drawToggleRow(comp, text, yy, px, pw, GDepth, "Layered depth effect",
                          cfg.depthEffect);
            drawSliderRow(comp, text, yy, px, pw, GDepthInt, "Depth intensity",
                          cfg.depthIntensity,
                          std::to_string(int(std::lround(cfg.depthIntensity * 100))) + "%");
            drawToggleRow(comp, text, yy, px, pw, GFgMask, "Foreground silhouette",
                          cfg.foregroundMask);
            drawSliderRow(comp, text, yy, px, pw, GParallax, "Parallax strength",
                          cfg.parallax,
                          std::to_string(int(std::lround(cfg.parallax * 100))) + "%");
            yy += 8;
            drawSectionLabel(comp, text, yy, px, "Visual effects");
            drawToggleRow(comp, text, yy, px, pw, GGlass, "Glassmorphism cards", cfg.glass);
            drawSliderRow(comp, text, yy, px, pw, GGlassOp, "Glass opacity",
                          (cfg.glassOpacity - 0.05f) / 0.75f,
                          std::to_string(int(std::lround(cfg.glassOpacity * 100))) + "%");
        } else {
            drawSectionLabel(comp, text, yy, px, "Motion");
            drawToggleRow(comp, text, yy, px, pw, GEntrance, "Entrance animation",
                          cfg.entranceAnim);
            drawSliderRow(comp, text, yy, px, pw, GParallax, "Parallax movement",
                          cfg.parallax,
                          std::to_string(int(std::lround(cfg.parallax * 100))) + "%");
            yy += 8;
            drawSectionLabel(comp, text, yy, px, "Wallpaper slideshow");
            drawToggleRow(comp, text, yy, px, pw, GSlideshow, "Slideshow",
                          cfg.slideshow);
            drawSliderRow(comp, text, yy, px, pw, GSlideSec, "Interval",
                          (cfg.slideshowSeconds - 5) / 175.0f,
                          std::to_string(cfg.slideshowSeconds) + " s");
            drawSliderRow(comp, text, yy, px, pw, GZoom, "Crop zoom", (cfg.zoom - 1.0f),
                          std::to_string(int(std::lround(cfg.zoom * 100))) + "%");
        }

        const int totalH = yy - contentTop + int(std::lround(studioScroll)) - tabRise;
        studioScrollMax = std::max(0.0f, float(totalH - (contentBottom - contentTop) + 12));
        studioScroll = std::clamp(studioScroll, 0.0f, studioScrollMax);
        studioScrollTarget = std::clamp(studioScrollTarget, 0.0f, studioScrollMax);

        // Scrollbar.
        if (studioScrollMax > 1.0f && contentBottom > contentTop) {
            const int trackH = contentBottom - contentTop;
            const int thumbH = std::max(36, int(float(trackH) * float(trackH) /
                                                float(trackH + studioScrollMax)));
            const int thumbY = contentTop + int(float(trackH - thumbH) *
                                                (studioScroll / studioScrollMax));
            comp.drawRect(Rect(panel.right() - 7, contentTop, 4, trackH), 2.0f,
                          rgb(0xFFFFFF, 0.16f), 1.0f);
            comp.drawRect(Rect(panel.right() - 7, thumbY, 4, thumbH), 2.0f,
                          rgb(0xFFFFFF, 0.55f), 1.0f);
        }

        // Footer buttons drawn after content so they always stay on top.
        comp.drawRect(Rect(px, footerY - 10, pw, 1), 0.0f, rgb(0xFFFFFF, 0.18f), 1.0f);
        const int gap = 10;
        const int resetW = int(float(pw - gap) * 0.38f);
        const Rect reset(px, footerY, resetW, footerH);
        const Rect done(px + resetW + gap, footerY, pw - resetW - gap, footerH);
        viewTop = 0;
        viewBottom = 1000000;
        drawButtonRow(comp, text, reset, GReset, 0, "Reset", false);
        drawButtonRow(comp, text, done, GSave, 0, "Done", true);

        // Widget outlines and handles in the preview.
        drawPreviewWidgetHandles(comp);

        // Toast and text-edit hint sit above the footer.
        if (!toast.empty() && nowMs() < toastUntil) {
            const int tw = text.measure(toast, 12, Weight::Medium) + 36;
            const Rect tr(panel.x + (panel.w - tw) / 2, footerY - 52, tw, 36);
            comp.drawRect(tr, 10.0f, theme::kAccentDeep, 1.0f);
            drawTextCentered(comp, text, toast, 12, Weight::Medium, rgb(0xFFFFFF), tr, 1.0f);
        }
        if (editingText) {
            const int ew = std::min(pw - 20, 320);
            const Rect hint(panel.x + (panel.w - ew) / 2, footerY - 52, ew, 36);
            comp.drawRect(hint, 10.0f, theme::kAccentDeep, 1.0f);
            drawTextCentered(comp, text, "Type custom text \u00B7 Esc to finish", 12,
                             Weight::Medium, rgb(0xFFFFFF), hint, 1.0f);
        }
    }

    // ------------------------------------------------------ studio input
    float normForSlider(const Row& row, int x) const {
        if (row.r.w <= 0) return 0.0f;
        return std::clamp(float(x - row.r.x) / float(row.r.w), 0.0f, 1.0f);
    }

    void setSlider(int group, float norm) {
        norm = std::clamp(norm, 0.0f, 1.0f);
        switch (group) {
            case GBlur: cfg.blur = norm; break;
            case GDim: cfg.dim = norm; break;
            case GGradStrength: cfg.gradientStrength = norm; break;
            case GZoom: cfg.zoom = 1.0f + norm; break;
            case GPanX: cfg.panX = norm * 2.0f - 1.0f; break;
            case GPanY: cfg.panY = norm * 2.0f - 1.0f; break;
            case GSlideSec: cfg.slideshowSeconds = 5 + int(std::lround(norm * 175.0f)); break;
            case GClockSize: cfg.clockSize = 0.6f + norm; break;
            case GClockX: cfg.clockX = 0.12f + norm * 0.76f; break;
            case GClockY: cfg.clockY = 0.10f + norm * 0.70f; break;
            case GGlassOp: cfg.glassOpacity = 0.05f + norm * 0.75f; break;
            case GDepthInt: cfg.depthIntensity = norm; break;
            case GParallax: cfg.parallax = norm; break;
            case GWidgetW:
                if (selectedWidget >= 0 && selectedWidget < int(cfg.widgets.size()))
                    cfg.widgets[size_t(selectedWidget)].w = 0.10f + norm * 0.70f;
                break;
            case GWidgetH:
                if (selectedWidget >= 0 && selectedWidget < int(cfg.widgets.size()))
                    cfg.widgets[size_t(selectedWidget)].h = 0.06f + norm * 0.40f;
                break;
            default: break;
        }
        markConfigDirty();
    }

    void addWidget(int kind) {
        if (cfg.widgets.size() >= 12) return;
        LockWidget w;
        w.kind = static_cast<LockWidgetKind>(std::clamp(kind, 0, 6));
        const int n = int(cfg.widgets.size());
        w.x = 0.08f + 0.06f * float(n % 4);
        w.y = 0.50f + 0.05f * float((n / 4) % 3);
        w.w = kind == int(LockWidgetKind::Calendar) ? 0.32f : 0.27f;
        w.h = kind == int(LockWidgetKind::Calendar) ? 0.22f : 0.11f;
        cfg.widgets.push_back(w);
        selectedWidget = int(cfg.widgets.size()) - 1;
        markConfigDirty();
        showToast(std::string("Added ") + lockWidgetKindName(w.kind));
    }

    void removeSelectedWidget() {
        if (selectedWidget < 0 || selectedWidget >= int(cfg.widgets.size())) return;
        const std::string nm = lockWidgetKindName(cfg.widgets[size_t(selectedWidget)].kind);
        cfg.widgets.erase(cfg.widgets.begin() + selectedWidget);
        selectedWidget = std::min(selectedWidget, int(cfg.widgets.size()) - 1);
        editingText = false;
        markConfigDirty();
        showToast("Removed " + nm);
    }

    static constexpr uint32_t kAccentSwatches[8] = {0x4CC2FF, 0x5E5CE6, 0xFF9F0A, 0x30D158,
                                                    0xFF375F, 0xBF5AF2, 0x64D2FF, 0xFFD60A};
    static constexpr uint32_t kInkSwatches[8] = {0xFFFFFF, 0xFFF1DC, 0xCFE8FF, 0xFFD1E0,
                                                 0xD8FFE8, 0x111111, 0x4CC2FF, 0xFFD166};

    void clickRow(const Row& row) {
        const bool pureUi = row.group == GClose || row.group == GSave || row.group == GTab ||
                            row.group == GWallPrev || row.group == GWallNext ||
                            row.group == GSelectWidget || row.group == GEditText;
        switch (row.group) {
            case GClose: closeStudio(); break;
            case GSave:
                persistNow();
                closeStudio();
                break;
            case GReset:
                cfg = defaultLockConfig();
                selectedWidget = -1;
                editingText = false;
                studioScroll = 0.0f;
                studioScrollTarget = 0.0f;
                showToast("Reset to defaults");
                break;
            case GTab:
                tab = std::clamp(row.index, 0, 6);
                editingText = false;
                wallPage = 0;
                studioScroll = 0.0f;
                studioScrollTarget = 0.0f;
                tabAnimStart = nowMs();
                draggingScroll = false;
                break;
            case GWallPrev: --wallPage; break;
            case GWallNext: ++wallPage; break;
            case GWallpaper:
                if (row.index >= 0 && row.index < int(wallpapers.size())) {
                    cfg.wallpaper = wallpapers[size_t(row.index)];
                    slideshowLast = nowMs();
                }
                break;
            case GGradient: cfg.gradient = std::clamp(row.index, 0, 4); break;
            case GClockStyle: cfg.clockStyle = std::clamp(row.index, 0, 4); break;
            case GClockWeight: cfg.clockWeight = std::clamp(row.index, 0, 2); break;
            case GFace: cfg.fontFace = std::clamp(row.index, 0, 2); break;
            case GDateFmt: cfg.dateFormat = std::clamp(row.index, 0, 4); break;
            case GUse24: cfg.use24h = !cfg.use24h; break;
            case GSlideshow: cfg.slideshow = !cfg.slideshow; slideshowLast = nowMs(); break;
            case GDepth: cfg.depthEffect = !cfg.depthEffect; break;
            case GFgMask: cfg.foregroundMask = !cfg.foregroundMask; break;
            case GGlass: cfg.glass = !cfg.glass; break;
            case GEntrance: cfg.entranceAnim = !cfg.entranceAnim; break;
            case GAutoColor: cfg.autoColor = !cfg.autoColor; break;
            case GClockColor:
                if (row.index >= 0 && row.index < 8) cfg.clockColor = kInkSwatches[row.index];
                break;
            case GAccentColor:
                if (row.index >= 0 && row.index < 8) {
                    cfg.autoColor = false;
                    cfg.accentColor = kAccentSwatches[row.index];
                }
                break;
            case GAddWidget: addWidget(row.index); break;
            case GSelectWidget:
                selectedWidget = row.index;
                editingText = false;
                break;
            case GRemoveWidget: removeSelectedWidget(); break;
            case GEditText:
                editingText = !editingText;
                break;
            default: break;
        }
        if (!pureUi) markConfigDirty();
    }

    uint32_t savedExtracted = 0x4CC2FF;

    void studioPress(int x, int y) {
        if (editingText) editingText = false;
        draggingScroll = false;
        draggingSlider = false;
        dragWidget = -1;
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
            Rect hit = it->r;
            if (it->kind == RSlider)
                hit = Rect(hit.x - 10, hit.y - 14, hit.w + 20, hit.h + 28);
            else if (it->kind == RChoice || it->kind == RButton || it->kind == RToggle ||
                     it->kind == RThumb)
                hit = hit.inflated(2);
            if (!hit.contains(x, y)) continue;
            if (it->kind == RSlider) {
                draggingSlider = true;
                dragGroup = it->group;
                if (x < it->r.x) setSlider(it->group, 0.0f);
                else setSlider(it->group, normForSlider(*it, x));
            } else if (it->kind == RToggle) {
                switch (it->group) {
                    case GUse24: cfg.use24h = !cfg.use24h; break;
                    case GSlideshow: cfg.slideshow = !cfg.slideshow; slideshowLast = nowMs(); break;
                    case GDepth: cfg.depthEffect = !cfg.depthEffect; break;
                    case GFgMask: cfg.foregroundMask = !cfg.foregroundMask; break;
                    case GGlass: cfg.glass = !cfg.glass; break;
                    case GEntrance: cfg.entranceAnim = !cfg.entranceAnim; break;
                    case GAutoColor: cfg.autoColor = !cfg.autoColor; break;
                    default: break;
                }
                markConfigDirty();
            } else {
                clickRow(*it);
            }
            return;
        }
        // Drag inside the sheet body scrolls the controls (touch-style).
        if (studioContentRect.contains(x, y)) {
            draggingScroll = true;
            scrollStartY = y;
            scrollStartVal = studioScroll;
            return;
        }
        if (studioPanelRect.contains(x, y)) return;
        // Preview widgets: click selects; drag moves; corner resizes.
        for (int i = int(previewWidgetRects.size()) - 1; i >= 0; --i) {
            const Rect r = previewWidgetRects[size_t(i)];
            if (!r.contains(x, y)) continue;
            selectedWidget = i;
            editingText = false;
            draggingSlider = false;
            dragWidget = i;
            dragStartX = x;
            dragStartY = y;
            const LockWidget& w = cfg.widgets[size_t(i)];
            dragStartWx = w.x;
            dragStartWy = w.y;
            dragStartWw = w.w;
            dragStartWh = w.h;
            const bool inCorner = x >= r.right() - 26 && y >= r.bottom() - 26;
            dragMode = inCorner ? 1 : 0;
            return;
        }
        dragWidget = -1;
    }

    void studioMove(int x, int y) {
        if (draggingScroll) {
            studioScroll = std::clamp(scrollStartVal - float(y - scrollStartY), 0.0f,
                                      studioScrollMax);
            studioScrollTarget = studioScroll;
            return;
        }
        if (draggingSlider) {
            for (const Row& r : rows) {
                if (r.kind == RSlider && r.group == dragGroup) {
                    setSlider(dragGroup, normForSlider(r, x));
                    return;
                }
            }
            return;
        }
        if (dragWidget >= 0 && dragWidget < int(cfg.widgets.size())) {
            LockWidget& w = cfg.widgets[size_t(dragWidget)];
            const float vw = std::max(1, previewView.w);
            const float vh = std::max(1, previewView.h);
            const float dx = float(x - dragStartX) / vw;
            const float dy = float(y - dragStartY) / vh;
            if (dragMode == 0) {
                w.x = std::clamp(dragStartWx + dx, 0.0f, std::max(0.0f, 1.0f - w.w));
                w.y = std::clamp(dragStartWy + dy, 0.0f, std::max(0.0f, 1.0f - w.h));
            } else {
                w.w = std::clamp(dragStartWw + dx, 0.10f, 0.90f);
                w.h = std::clamp(dragStartWh + dy, 0.06f, 0.60f);
                w.x = std::min(w.x, std::max(0.0f, 1.0f - w.w));
                w.y = std::min(w.y, std::max(0.0f, 1.0f - w.h));
            }
            markConfigDirty();
        }
    }

    void studioRelease() {
        draggingSlider = false;
        if (draggingScroll) studioScrollTarget = studioScroll;
        draggingScroll = false;
        dragGroup = GNone;
        dragWidget = -1;
        dragMode = 0;
    }

};

LockScreen::LockScreen() : impl_(std::make_unique<Impl>()) {}
LockScreen::~LockScreen() = default;

void LockScreen::init(const std::string& assetDir, bool noAuth) {
    impl_->assetDir = assetDir;
    impl_->noAuth = noAuth;
    impl_->loadConfig();
    if (const char* env = std::getenv("USER"); env && env[0]) impl_->user = env;
    if (impl_->user.empty()) {
        if (const struct passwd* pw = getpwuid(getuid()))
            impl_->user = pw->pw_name ? pw->pw_name : "";
    }
}

void LockScreen::shutdown() {
    impl_->active = false;
    impl_->studio = false;
}

void LockScreen::start(Mode mode) { impl_->start(mode); }
void LockScreen::stop() {
    impl_->active = false;
    impl_->sidebarPreloaded = false;
}
bool LockScreen::active() const { return impl_->active; }

bool LockScreen::tick(double nowMs) { return impl_->tick(nowMs); }

bool LockScreen::handleText(const std::string& utf8) {
    if (!impl_->active || impl_->closing || utf8.empty()) return false;
    if (impl_->studio) {
        if (!impl_->studioOpen || !impl_->editingText) return true;
        for (unsigned char ch : utf8) {
            if (ch < 0x20 || ch == 0x7F) continue;
            if (impl_->cfg.customText.size() < 48) impl_->cfg.customText.push_back(char(ch));
        }
        impl_->markConfigDirty();
        return true;
    }
    for (unsigned char ch : utf8) {
        if (ch < 0x20 || ch == 0x7F) continue;
        if (impl_->password.size() < 128) impl_->password.push_back(char(ch));
    }
    impl_->error.clear();
    return true;
}

bool LockScreen::handleKey(uint32_t sym, const std::string& typed, bool pressed) {
    if (!impl_->active || impl_->closing || !pressed) return false;
    if (impl_->studio) {
        if (!impl_->studioOpen) return true;
        if (sym == XKB_KEY_Escape) {
            if (impl_->editingText) impl_->editingText = false;
            else impl_->closeStudio();
            return true;
        }
        if (impl_->editingText) {
            if (sym == XKB_KEY_BackSpace) {
                if (!impl_->cfg.customText.empty()) {
                    impl_->cfg.customText.pop_back();
                    while (!impl_->cfg.customText.empty() &&
                           (static_cast<unsigned char>(impl_->cfg.customText.back()) & 0xC0) == 0x80)
                        impl_->cfg.customText.pop_back();
                    impl_->markConfigDirty();
                }
                return true;
            }
            if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
                impl_->editingText = false;
                return true;
            }
            if (!typed.empty()) return handleText(typed);
            return true;
        }
        if (sym == XKB_KEY_Tab) {
            impl_->tab = (impl_->tab + 1) % 7;
            impl_->editingText = false;
            impl_->wallPage = 0;
            return true;
        }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            impl_->persistNow();
            impl_->showToast("Saved & applied");
            return true;
        }
        return true;
    }

    if (!impl_->credentialSheet) {
        switch (sym) {
            case XKB_KEY_Return:
            case XKB_KEY_KP_Enter:
            case XKB_KEY_space:
            case XKB_KEY_Up:
            case XKB_KEY_Down:
            case XKB_KEY_Tab:
                impl_->credentialSheet = true;
                impl_->error.clear();
                return true;
            case XKB_KEY_Escape:
                return false;
            default:
                if (!typed.empty()) {
                    impl_->credentialSheet = true;
                    return handleText(typed);
                }
                return false;
        }
    }

    switch (sym) {
        case XKB_KEY_Return:
        case XKB_KEY_KP_Enter:
            return impl_->submit();
        case XKB_KEY_BackSpace:
            if (!impl_->password.empty()) {
                impl_->password.pop_back();
                impl_->error.clear();
                return true;
            }
            return false;
        case XKB_KEY_Escape:
            if (!impl_->password.empty() || !impl_->error.empty()) {
                impl_->password.clear();
                impl_->error.clear();
                return true;
            }
            if (impl_->mode == Mode::Lock) {
                impl_->credentialSheet = false;
                impl_->keypad = impl_->keypadEnabled;
                return true;
            }
            return false;
        case XKB_KEY_Tab:
        case XKB_KEY_Down:
        case XKB_KEY_Right:
            return impl_->cycleUser(1);
        case XKB_KEY_Up:
        case XKB_KEY_Left:
            return impl_->cycleUser(-1);
        default:
            break;
    }
    return handleText(typed);
}

bool LockScreen::takeControlCentreRequest() {
    const bool want = impl_->ccRequested;
    impl_->ccRequested = false;
    return want;
}

void LockScreen::cancelPointerPress() { impl_->pointerDown = false; }

bool LockScreen::studioActive() const { return impl_ && impl_->studioOpen; }

bool LockScreen::studioVisible() const { return impl_ && impl_->active && impl_->studio; }

float LockScreen::studioAnimProgress() const {
    return impl_ ? float(impl_->studioAnim) : 0.0f;
}

float LockScreen::studioSidebarProgress() const {
    return impl_ ? float(impl_->sidebarAnim) : 0.0f;
}

void LockScreen::preloadSidebar(bool present, double nowMs) {
    if (impl_) impl_->preloadSidebar(present, nowMs);
}

void LockScreen::setKeypadEnabled(bool on) {
    if (!impl_) return;
    impl_->keypadEnabled = on;
    if (!on) impl_->keypad = false;
}

bool LockScreen::syncEnvironment(const std::string& city, int temp,
                                 const std::string& condition, bool mediaOn,
                                 const std::string& title, const std::string& artist) {
    if (!impl_) return false;
    bool changed = false;
    if (impl_->weatherCity != city) { impl_->weatherCity = city; changed = true; }
    if (impl_->weatherTemp != temp) { impl_->weatherTemp = temp; changed = true; }
    if (impl_->weatherCondition != condition) { impl_->weatherCondition = condition; changed = true; }
    if (impl_->mediaPresent != mediaOn) { impl_->mediaPresent = mediaOn; changed = true; }
    if (impl_->mediaTitle != title) { impl_->mediaTitle = title; changed = true; }
    if (impl_->mediaArtist != artist) { impl_->mediaArtist = artist; changed = true; }
    return changed;
}

void LockScreen::setSidebarPresent(bool present, double nowMs) {
    if (!impl_ || !impl_->externalSidebar || !impl_->studioOpen) return;
    if (present) {
        impl_->externalSidebarSeen = true;
        return;
    }
    // The app may take a moment to map after launch; only a sidebar that was
    // seen, or one that never arrives, ends the studio.
    if (impl_->externalSidebarSeen || nowMs - impl_->studioStart > 6000.0) {
        impl_->sidebarPreloaded = false;
        impl_->closeStudio();
    }
}

bool LockScreen::controllerNav(int dx, int dy, bool activate, bool back) {
    if (!impl_->active || impl_->closing) return false;
    if (impl_->studio) {
        if (!impl_->studioOpen) return true;
        if (back || (dy > 0 && !activate)) {
            if (impl_->editingText) impl_->editingText = false;
            else impl_->closeStudio();
            return true;
        }
        if (dx) {
            impl_->tab = (impl_->tab + dx + 7) % 7;
            impl_->wallPage = 0;
            return true;
        }
        return false;
    }
    if (!impl_->credentialSheet) {
        if (activate || dy < 0) {
            impl_->credentialSheet = true;
            impl_->error.clear();
            return true;
        }
        return false;
    }
    if (activate) return impl_->submit();
    if (back) {
        if (!impl_->password.empty() || !impl_->error.empty()) {
            impl_->password.clear();
            impl_->error.clear();
            return true;
        }
        if (impl_->mode == Mode::Lock) {
            impl_->credentialSheet = false;
            impl_->keypad = impl_->keypadEnabled;
            return true;
        }
        return false;
    }
    if (dx) return impl_->cycleUser(dx);
    if (dy) return impl_->cycleUser(dy);
    return false;
}

void LockScreen::pointerMove(int x, int y) {
    if (!impl_->active || impl_->closing) return;
    // Parallax follows the pointer over the whole screen.
    {
        const int W = std::max(1, impl_->previewView.w > 0 ? impl_->previewView.w : 1280);
        const int H = std::max(1, impl_->previewView.h > 0 ? impl_->previewView.h : 800);
        impl_->targetParallaxX = std::clamp((float(x) / float(W)) * 2.0f - 1.0f, -1.0f, 1.0f);
        impl_->targetParallaxY = std::clamp((float(y) / float(H)) * 2.0f - 1.0f, -1.0f, 1.0f);
    }
    if (impl_->studio) {
        if (impl_->studioOpen) impl_->studioMove(x, y);
        return;
    }
    impl_->hoverPower = -1;
    if (impl_->powerMenu) {
        for (int i = 0; i < 3; ++i)
            if (impl_->powerRects[i].contains(x, y)) impl_->hoverPower = i;
    }
    impl_->hoverUser = -1;
    if (impl_->credentialSheet) {
        for (size_t i = 0; i < impl_->userRects.size(); ++i)
            if (impl_->userRects[i].contains(x, y)) impl_->hoverUser = int(i);
    }
    impl_->hoverKey = -1;
    if (impl_->credentialSheet && impl_->keypad) {
        for (int i = 0; i < 12; ++i)
            if (impl_->keyRects[i].contains(x, y)) impl_->hoverKey = i;
    }
}

bool LockScreen::pointerButton(int x, int y, unsigned button, bool pressed) {
    if (!impl_->active || impl_->closing) return false;
    if (impl_->studio) {
        if (!impl_->studioOpen) return true;
        if (button == 4 || button == 5) {
            impl_->studioScrollTarget =
                std::clamp(impl_->studioScrollTarget + (button == 4 ? -96.0f : 96.0f),
                           0.0f, impl_->studioScrollMax);
            return true;
        }
        if (button != 1) return true;
        if (pressed) impl_->studioPress(x, y);
        else impl_->studioRelease();
        return true;
    }
    if (button != 1) return false;

    if (!pressed) {
        if (!impl_->credentialSheet && impl_->pointerDown) {
            const int dx = x - impl_->pressX;
            const int dy = y - impl_->pressY;
            impl_->pointerDown = false;
            if (dy < -36 || (std::abs(dx) < 14 && std::abs(dy) < 14)) {
                impl_->credentialSheet = true;
                impl_->error.clear();
                return true;
            }
        }
        impl_->pointerDown = false;
        return false;
    }

    if (impl_->powerMenu) {
        for (int i = 0; i < 3; ++i) {
            if (impl_->powerRects[i].contains(x, y)) {
                if (i == 0) runDetached("loginctl suspend");
                else if (i == 1) runDetached("loginctl reboot");
                else runDetached("loginctl poweroff");
                impl_->powerMenu = false;
                return true;
            }
        }
        impl_->powerMenu = false;
        return true;
    }

    if (impl_->powerButton.contains(x, y)) {
        impl_->powerMenu = true;
        return true;
    }

    if (!impl_->credentialSheet && impl_->customizeButton.contains(x, y)) {
        if (impl_->mode == Mode::Lock) impl_->openStudio();
        return true;
    }

    if (!impl_->credentialSheet && impl_->ccButton.contains(x, y)) {
        impl_->ccRequested = true;
        return true;
    }

    if (!impl_->credentialSheet) {
        impl_->pointerDown = true;
        impl_->pressX = x;
        impl_->pressY = y;
        return true;
    }

    for (size_t i = 0; i < impl_->userRects.size(); ++i) {
        if (impl_->userRects[i].contains(x, y)) {
            impl_->userIndex = int(i);
            impl_->error.clear();
            impl_->password.clear();
            return true;
        }
    }
    if (impl_->keypad) {
        for (int i = 0; i < 12; ++i) {
            if (!impl_->keyRects[i].contains(x, y)) continue;
            if (i == 9) {
                impl_->keypad = false;
            } else if (i == 11) {
                if (!impl_->password.empty()) impl_->password.pop_back();
                impl_->error.clear();
            } else {
                const char digit = i < 9 ? char('1' + i) : '0';
                if (impl_->password.size() < 128) impl_->password.push_back(digit);
                impl_->error.clear();
            }
            return true;
        }
    } else if (impl_->keypadEnabled && impl_->keypadToggleRect.contains(x, y)) {
        impl_->keypad = true;
        return true;
    }
    if (impl_->unlockRect.contains(x, y)) return impl_->submit();
    if (impl_->mode == Mode::Lock && impl_->cancelRect.contains(x, y)) {
        impl_->credentialSheet = false;
        impl_->keypad = impl_->keypadEnabled;
        impl_->password.clear();
        impl_->error.clear();
        return true;
    }
    return impl_->fieldRect.contains(x, y);
}

// Draws the lock surface inside `view` (full screen when no studio is open).
static void drawLockContent(LockScreen::Impl& d, Compositor& comp, Text& text, IconStore& icons,
                            const Rect& view, int screenW, int screenH, bool tablet,
                            bool liquidGlass, const GlassSettings& glass, bool previewMode) {
    const float open = float(std::clamp(d.reveal.value, 0.0, 1.0));
    const float close = d.closing
                            ? float(std::clamp((nowMs() - d.closeStart) / 320.0, 0.0, 1.0))
                            : 0.0f;
    const bool preview = previewMode;
    const float previewA = preview ? watchAlpha(d.studioAnim) : 1.0f;
    const float a = open * (1.0f - close) * previewA;
    if (a <= 0.001f) return;

    const Color white = rgb(0xFFFFFF);
    const Color muted = rgb(0xFFFFFF, 0.62f);
    const Color dim = rgb(0xFFFFFF, 0.38f);
    const Color accent = rgb(0x0A84FF);
    const bool sheet = d.credentialSheet && !preview;
    const bool touch = tablet || screenW < 640;
    const float cardRadius =
        preview ? std::clamp(float(std::min(view.w, view.h)) * 0.085f, 14.f, 46.f) : 0.f;
    const float acc = 0.0f;
    (void)acc;

    if (preview) {
        d.drawWallpaperLayer(comp, view, cardRadius, a);
        d.drawOverlaysIn(comp, view, cardRadius, a);
    } else {
        d.drawWallpaperLayer(comp, screenW, screenH);
        d.drawOverlays(comp, screenW, screenH, a);
    }

    // Entrance animation: clock and widgets rise and fade in on unlock-to-lock.
    float entrance = 1.0f;
    if (d.cfg.entranceAnim) {
        const double e = (nowMs() - d.entranceStart) / 650.0;
        entrance = float(easeOutCubic(std::clamp(e, 0.0, 1.0)));
    }
    const int rise = int((1.0f - entrance) * 26.0f);
    const float ea = a * (0.15f + 0.85f * entrance);

    // Widgets sit under the clock, except the clock stays the hero.
    const float uiScale =
        preview ? std::min(float(view.w) / float(std::max(1, screenW)),
                           float(view.h) / float(std::max(1, screenH)))
                : 1.0f;
    for (const LockWidget& w : d.cfg.widgets) {
        d.drawLockWidget(comp, text, *d.faceFor(text), w, view, ea, liquidGlass, glass,
                         uiScale);
    }

    // The clock is drawn with a vertical entrance offset; temporarily shift the
    // anchor rather than every style's internals.
    if (rise != 0) {
        const int cx = view.x + int(std::lround(d.cfg.clockX * view.w));
        (void)cx;
        const float savedY = d.cfg.clockY;
        d.cfg.clockY = std::clamp(savedY + float(-rise) / std::max(1, view.h), 0.0f, 1.0f);
        d.drawClock(comp, text, view, ea, nowMs(), d.parallaxX, d.parallaxY);
        d.cfg.clockY = savedY;
    } else {
        d.drawClock(comp, text, view, ea, nowMs(), d.parallaxX, d.parallaxY);
    }

    d.drawForegroundDepth(comp, view, a, d.parallaxX, cardRadius);

    // iOS/status bar bits stay in the lock's own visual language.
    const LockScreen::Impl::User* selected = d.selected();
    const int uiX = preview ? view.x : 0;
    const int uiY = preview ? view.y : 0;
    const int uiW = preview ? view.w : screenW;
    const int pad = preview ? std::max(12, view.w / 28)
                            : (touch ? 24 : std::max(40, screenW / 24));
    const int statusY = preview ? std::max(10, view.h / 36) : (touch ? 12 : 16);
    if (selected && !selected->display.empty() && !preview) {
        drawTextLeft(comp, text, selected->display, touch ? 11 : 12, Weight::Medium,
                     rgb(0xFFFFFF, 0.58f), pad, statusY + 8, a);
    }
    // Power symbol instead of the battery glyph. Tapping it still opens the
    // lock screen's power menu (Sleep / Restart / Shut Down).
    const int ps = touch ? 24 : 22;
    const int pwrX = uiX + uiW - pad - ps;
    const int pwrY = uiY + statusY + 10 - ps / 2;
    const IconTex pwr = icons.get("lucide-power", ps, IconTheme::Shell);
    if (pwr.valid()) {
        comp.drawTex(pwr.tex, Rect(pwrX, pwrY, ps, ps), 0.0f, white, a * 0.88f, true, true);
    } else {
        comp.drawRect(Rect(pwrX + 3, pwrY + 3, ps - 6, ps - 6), float(ps) * 0.5f,
                      rgb(0xFFFFFF, 0.72f), a);
    }
    d.powerButton = Rect(pwrX - 10, pwrY - 8, ps + 20, ps + 16);

    // Lock controls (Customize + Control Centre) only on the plain clock layer.
    d.customizeButton = Rect();
    d.ccButton = Rect();
    if (!sheet && !preview) {
        const int shortcut = touch ? 54 : 46;
        const int rowCy = screenH - (touch ? 76 : 64);
        const int sy = rowCy - shortcut / 2;

        // Customize button (left): a sparkle/slider glyph opens the Studio.
        if (d.mode == LockScreen::Mode::Lock) {
            const Rect cu(pad, sy, shortcut, shortcut);
            comp.drawRect(cu, float(shortcut) / 2.0f, rgb(0x1C1C1E, 0.42f), a);
            comp.drawRect(cu, float(shortcut) / 2.0f, rgb(0xFFFFFF, 0.12f), a);
            const int gx = cu.x + cu.w / 2;
            const int gy = cu.y + cu.h / 2;
            // Three slider lines = customization.
            for (int i = 0; i < 3; ++i) {
                const int ly = gy - 8 + i * 8;
                const int lw = int(shortcut * 0.42f);
                comp.drawRect(Rect(gx - lw / 2, ly, lw, 2), 1.0f, rgb(0xFFFFFF, 0.92f), a);
                const int kx = gx - lw / 2 + (i == 0 ? lw / 4 : (i == 1 ? lw * 3 / 4 : lw / 2));
                comp.drawRect(Rect(kx - 3, ly - 2, 6, 6), 3.0f, rgb(0xFFFFFF), a);
            }
            d.customizeButton = cu;
            drawTextCentered(comp, text, i18n::tr("Customize"), 10, Weight::Medium,
                             rgb(0xFFFFFF, 0.72f),
                             Rect(cu.x - 26, cu.bottom() + 8, cu.w + 52, 16), a);
        }

        // Control Centre button (right).
        const Rect cc(screenW - pad - shortcut, sy, shortcut, shortcut);
        comp.drawRect(cc, float(shortcut) / 2.0f, rgb(0x1C1C1E, 0.42f), a);
        comp.drawRect(cc, float(shortcut) / 2.0f, rgb(0xFFFFFF, 0.12f), a);
        const int ccx = cc.x + cc.w / 2;
        const int ccy = cc.y + cc.h / 2;
        // Clean two-slider glyph: bright white tracks with round white knobs.
        const int trackW = std::max(18, int(shortcut * 0.52f));
        const int trackH = std::max(3, int(shortcut * 0.06f));
        const int knobR = std::max(4, int(shortcut * 0.09f));
        const int rowGap = std::max(6, int(shortcut * 0.15f));
        for (int i = 0; i < 2; ++i) {
            const int ly = ccy + (i == 0 ? -rowGap : rowGap);
            comp.drawRect(Rect(ccx - trackW / 2, ly - trackH / 2, trackW, trackH),
                          float(trackH) / 2.0f, rgb(0xFFFFFF, 0.88f), a);
            const int kx = ccx - trackW / 2 + (i == 0 ? trackW / 3 : trackW * 2 / 3);
            comp.drawRect(Rect(kx - knobR, ly - knobR, knobR * 2, knobR * 2), float(knobR),
                          rgb(0xFFFFFF), a);
        }
        d.ccButton = cc;
        drawTextCentered(comp, text, i18n::tr("Control Centre"), 10, Weight::Medium,
                         rgb(0xFFFFFF, 0.72f),
                         Rect(cc.x - 30, cc.bottom() + 8, cc.w + 60, 16), a);

        // iPhone-style home indicator belongs to the touch layout only, not the
        // desktop lock screen.
        if (touch) {
            const int hw = std::min(180, int(screenW * 0.34f));
            comp.drawRect(Rect((screenW - hw) / 2, screenH - 16, hw, 5), 2.5f,
                          rgb(0xFFFFFF, 0.82f), a);
        }
    }

    // ------------------------------------------------------ passcode layer
    if (sheet) {
        comp.drawRect(Rect(0, 0, screenW, screenH), 0.0f, rgb(0x000000, 0.58f), a);
        const int uiShift = int((1.0f - open) * 30.0f + close * 60.0f);
        const int titleY =
            int(screenH * (d.mode == LockScreen::Mode::Login ? (touch ? 0.36f : 0.34f) : (touch ? 0.34f : 0.30f))) +
            uiShift;

        const bool macStyle = !d.keypad;
        d.userRects.clear();
        if (d.mode == LockScreen::Mode::Login || macStyle) {
            int uy = titleY - 58;
            if (d.mode == LockScreen::Mode::Login && d.users.size() > 1) {
                const int chip = touch ? 34 : 30;
                const int gap = 8;
                const int maxChips = std::min<int>(5, int(d.users.size()));
                const int total = maxChips * chip + (maxChips - 1) * gap;
                int x = (screenW - total) / 2;
                for (int i = 0; i < maxChips; ++i) {
                    const Rect r(x, titleY - 98, chip, chip);
                    const bool on = i == d.userIndex;
                    comp.drawRect(r, float(chip) / 2.0f, on ? accent : rgb(0xFFFFFF, 0.14f), a);
                    const std::string initial =
                        d.users[size_t(i)].display.empty()
                            ? "?"
                            : d.users[size_t(i)].display.substr(0, 1);
                    drawTextCentered(comp, text, initial, std::max(11, chip / 2), Weight::Bold,
                                     white, r, a);
                    d.userRects.push_back(r);
                    x += chip + gap;
                }
            }
            const int av = touch ? 40 : 36;
            const std::string name =
                selected ? selected->display : std::string(i18n::tr("User"));
            const TextTex nt = text.get(name, touch ? 17 : 16, Weight::Medium);
            const int groupW = av + 10 + (nt.tex ? nt.w : 0);
            const int gx = (screenW - groupW) / 2;
            const Rect avatarRect(gx, uy, av, av);
            if (selected && !selected->avatar.empty()) {
                const IconTex ic = icons.get(selected->avatar, av, IconTheme::Hatter);
                if (ic.valid())
                    comp.drawTex(ic.tex, avatarRect, float(av) / 2.0f, white, a, true, true);
                else
                    comp.drawRect(avatarRect, float(av) / 2.0f, accent, a);
            } else {
                comp.drawRect(avatarRect, float(av) / 2.0f, rgb(0xFFFFFF, 0.16f), a);
                const std::string initial =
                    selected && !selected->display.empty() ? selected->display.substr(0, 1) : "?";
                drawTextCentered(comp, text, initial, av / 2, Weight::Bold, white, avatarRect, a);
            }
            drawTextLeft(comp, text, name, touch ? 17 : 16, Weight::Medium, white,
                         avatarRect.right() + 10, avatarRect.y + av / 2, a);
        }

        if (!macStyle) {
            drawTextCentered(comp, text,
                             i18n::tr(d.mode == LockScreen::Mode::Login ? "Enter Password" : "Enter Passcode"),
                             touch ? 15 : 15, Weight::Medium, rgb(0xFFFFFF, 0.92f),
                             Rect(0, titleY, screenW, 20), a);

            const int dotsY = titleY + 34;
            const int count = std::min<int>(12, int(d.password.size()));
            const int slots = std::max(6, count);
            const int dot = touch ? 9 : 8;
            const int gap = touch ? 18 : 16;
            const int total = slots * gap - (gap - dot);
            int dx = (screenW - total) / 2;
            for (int i = 0; i < slots; ++i) {
                const Rect r(dx, dotsY, dot, dot);
                comp.drawRect(r, float(dot) / 2.0f, i < count ? white : rgb(0xFFFFFF, 0.22f), a);
                dx += gap;
            }
            if (!d.password.empty()) {
                d.unlockRect = Rect(dx + 4, dotsY - 10, 30, 30);
                comp.drawRect(d.unlockRect, 15.0f, accent, a);
                comp.drawRectRotated(d.unlockRect.x + 9, d.unlockRect.y + 15, 9, 2.0f, -0.7f, 1.0f, white, a);
                comp.drawRectRotated(d.unlockRect.x + 16, d.unlockRect.y + 13, 15, 2.0f, 0.6f, 1.0f, white, a);
            } else {
                d.unlockRect = Rect{};
            }
        } else {
            d.unlockRect = Rect{};
        }

        int y = macStyle ? titleY + 18 : titleY + 34 + 42;
        if (!d.error.empty()) {
            drawTextCentered(comp, text, d.error, touch ? 13 : 12, Weight::Regular,
                             rgb(0xFF453A), Rect(pad, y - 8, screenW - 2 * pad, 20), a);
            y += 22;
        }

        for (Rect& r : d.keyRects) r = Rect{};
        d.keypadToggleRect = Rect{};
        if (d.keypad) {
            d.fieldRect = Rect{};
            const int gapX = touch ? 16 : 14;
            int gapY = touch ? 12 : 10;
            int keyD = touch ? 92 : 88;
            const int rows = 4;
            const auto blockH = [&] { return keyD * rows + gapY * (rows - 1); };
            const int bottomLimit = screenH - (touch ? 100 : 82);
            int top = std::min(int(screenH * 0.52f), bottomLimit - blockH());
            top = std::max(top, y);
            while (keyD > 52 && top + blockH() > bottomLimit) {
                keyD -= 4;
                if (gapY > 6) --gapY;
            }
            y = std::max(0, top);
            const int totalW = keyD * 3 + gapX * 2;
            const int kx = (screenW - totalW) / 2;
            const char* labels[12] = {"1", "2", "3", "4", "5", "6", "7", "8", "9",
                                      "ABC", "0", "<"};
            const char* letters[8] = {"ABC", "DEF", "GHI", "JKL",
                                      "MNO", "PQRS", "TUV", "WXYZ"};
            for (int i = 0; i < 12; ++i) {
                const int row = i / 3;
                const int col = i % 3;
                const Rect r(kx + col * (keyD + gapX), y + row * (keyD + gapY), keyD, keyD);
                d.keyRects[i] = r;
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
                    gp.cornerRadius = float(keyD) * 0.5f;
                    gp.opacity = a;
                    gp.shadowOpacity = glass.shadowOpacity * 0.35f;
                    gp.button = true;
                    gp.hovered = d.hoverKey == i;
                    comp.drawLiquidGlass(r, gp);
                    comp.drawRect(r, float(keyD) * 0.5f, rgb(0x1C1C1E, 0.16f), a);
                } else {
                    comp.drawRect(r, float(keyD) * 0.5f, rgb(0xFFFFFF, 0.12f), a);
                }
                const int numPx = i == 9 || i == 11 ? (touch ? 16 : 15) : (touch ? 34 : 32);
                const Rect numBox(r.x, r.y + int(r.h * 0.22f), r.w, int(r.h * 0.42f));
                drawTextCentered(comp, text, labels[i], numPx,
                                 i == 9 || i == 11 ? Weight::Medium : Weight::Regular,
                                 white, numBox, a);
                if (i >= 1 && i <= 8) {
                    drawTextCentered(comp, text, letters[i - 1], touch ? 10 : 9,
                                     Weight::Medium, rgb(0xFFFFFF, 0.52f),
                                     Rect(r.x, r.y + int(r.h * 0.62f), r.w, 14), a);
                }
            }
        } else {
            const int fieldW = std::min(screenW - 2 * pad, 360);
            d.fieldRect = Rect((screenW - fieldW) / 2, y + 8, fieldW, touch ? 54 : 50);
            comp.drawRect(d.fieldRect, 14.0f, rgb(0x1C1C1E, 0.55f), a);
            comp.drawRect(d.fieldRect, 14.0f,
                          d.error.empty() ? rgb(0xFFFFFF, 0.14f) : rgb(0xFF453A, 0.72f), a);
            if (d.password.empty()) {
                drawTextLeft(comp, text,
                             i18n::tr(macStyle ? "Enter Password" : "Password"),
                             touch ? 16 : 15, Weight::Regular, dim, d.fieldRect.x + 18,
                             d.fieldRect.y + d.fieldRect.h / 2, a);
            } else {
                int px = d.fieldRect.x + 18;
                const int dy = d.fieldRect.y + d.fieldRect.h / 2;
                for (size_t i = 0; i < d.password.size() && i < 24; ++i) {
                    comp.drawRect(Rect(px, dy - 4, 8, 8), 4.0f, white, a);
                    px += 14;
                }
            }
            d.unlockRect = Rect(d.fieldRect.right() - 44, d.fieldRect.y + 4, 44,
                                d.fieldRect.h - 8);
            comp.drawRect(d.unlockRect, float(d.unlockRect.h) / 2.0f, accent, a);
            drawTextCentered(comp, text, ">", 21, Weight::Bold, white, d.unlockRect, a);
            if (d.keypadEnabled) {
                d.keypadToggleRect = Rect(screenW / 2 - 82, d.fieldRect.bottom() + 18, 164, 32);
                drawTextCentered(comp, text, i18n::tr("Use PIN keypad"), touch ? 14 : 13,
                                 Weight::Medium, rgb(0xFFFFFF, 0.72f), d.keypadToggleRect, a);
            }
        }

        d.cancelRect = Rect(screenW / 2 - 60, screenH - (touch ? 72 : 64), 120, 30);
        if (d.mode == LockScreen::Mode::Lock) {
            drawTextCentered(comp, text, i18n::tr("Cancel"), touch ? 14 : 13, Weight::Medium,
                             muted, d.cancelRect, a);
        } else {
            d.cancelRect = Rect{};
        }

        if (touch) {
            const int hw = std::min(180, int(screenW * 0.34f));
            comp.drawRect(Rect((screenW - hw) / 2, screenH - 16, hw, 5), 2.5f,
                          rgb(0xFFFFFF, 0.82f), a);
        }
    }

    if (d.powerMenu && !preview) {
        comp.drawRect(Rect(0, 0, screenW, screenH), 0.0f, rgb(0x000000, 0.48f), a);
        const int menuW = std::min(screenW - 2 * pad, 320);
        const int menuH = 236;
        const int mx = (screenW - menuW) / 2;
        const int my = (screenH - menuH) / 2;
        comp.drawRect(Rect(mx, my, menuW, menuH), 28.0f, rgb(0x1C1C1E, 0.96f), a);
        drawTextCentered(comp, text, i18n::tr("Power"), 17, Weight::Medium, white,
                         Rect(mx, my + 18, menuW, 26), a);
        const char* labels[3] = {i18n::tr("Sleep"), i18n::tr("Restart"),
                                 i18n::tr("Shut Down")};
        for (int i = 0; i < 3; ++i) {
            const Rect r(mx + 16, my + 54 + i * 56, menuW - 32, 48);
            d.powerRects[i] = r;
            if (d.hoverPower == i)
                comp.drawRect(r, 14.0f, rgb(0xFFFFFF, 0.08f), a);
            drawTextLeft(comp, text, labels[i], 15, Weight::Regular, white, r.x + 16,
                         r.y + r.h / 2, a);
        }
    } else {
        for (Rect& r : d.powerRects) r = Rect{};
    }
}

void LockScreen::draw(Compositor& comp, Text& text, IconStore& icons, int screenW,
                      int screenH, bool tablet, bool liquidGlass,
                      const GlassSettings& glass) {
    if (!impl_->active) return;
    impl_->glassOn = liquidGlass;
    impl_->glassCfg = glass;
    if (impl_->studio) {
        Rect panel, finalView;
        impl_->studioLayout(screenW, screenH, panel, finalView);
        const float a = watchAlpha(impl_->studioAnim);
        // Hide the passcode sheet while editing: studio always shows the clock
        // layer as its live preview (and as the base of the transition).
        const bool savedSheet = impl_->credentialSheet;
        impl_->credentialSheet = false;
        // Keep the lock screen itself under the fade. Without this the first
        // frames cover almost nothing and the desktop shows through.
        if (a < 0.985f) {
            drawLockContent(*impl_, comp, text, icons, Rect(0, 0, screenW, screenH),
                            screenW, screenH, tablet, liquidGlass, glass, false);
        }
        // Same reveal as the home screen wallpaper switcher: a solid black
        // backdrop fades in, and the lock screen preview sits in a rounded
        // card that scales up and rises on the open spring.
        if (a > 0.001f) {
            comp.drawRect(Rect(0, 0, screenW, screenH), 0.0f,
                          Color{0.f, 0.f, 0.f, 1.f}, a);
        }
        const float scale = watchScale(impl_->studioAnim);
        const int rise = int(std::lround(watchRise(impl_->studioAnim)));
        const int cw = std::max(24, int(std::lround(finalView.w * scale)));
        const int ch = std::max(18, int(std::lround(finalView.h * scale)));
        const Rect card(finalView.x + (finalView.w - cw) / 2,
                        finalView.y + (finalView.h - ch) / 2 + rise, cw, ch);
        impl_->previewView = card;
        for (int s = 1; s <= 16; ++s) {
            const float t = float(s) / 17.0f;
            comp.drawRect(Rect{card.x + 6, card.y + card.h - 5 + s, card.w - 12, 1}, 0.f,
                          Color{0.f, 0.f, 0.f, 1.f}, 0.16f * a * (1.f - t) * (1.f - t));
        }
        drawLockContent(*impl_, comp, text, icons, card, screenW, screenH, tablet,
                        liquidGlass, glass, true);
        impl_->credentialSheet = savedSheet;
        impl_->drawStudio(comp, text, screenW, screenH);
        return;
    }
    impl_->previewView = Rect(0, 0, screenW, screenH);
    drawLockContent(*impl_, comp, text, icons, impl_->previewView, screenW, screenH, tablet,
                    liquidGlass, glass, false);
}

void requestSessionLock() { runDetached("loginctl lock-session"); }

}  // namespace wm
