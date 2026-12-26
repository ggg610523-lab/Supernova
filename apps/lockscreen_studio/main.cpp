// Lockscreen Studio — wallpaper, clock and widget customization for the lock
// screen, built on Mayonnaise.
//
//   lockscreen-studio
//
// Every control writes ~/.config/win11wm/lockscreen as soon as it changes, so
// the settings survive a restart and the shell's lock screen (which watches the
// file) picks them up without being told. The left pane is a live preview of
// the lock surface; the right pane scrolls through the sections.
#include <mayonnaise/mayonnaise.hpp>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "imageload.h"
#include "lockconfig.h"

using namespace mayo;

namespace {

constexpr float kPi = 3.14159265358979323846f;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

Color hexColor(uint32_t hex, float a = 1.0f) {
    return Color::rgb8(int((hex >> 16) & 0xff), int((hex >> 8) & 0xff), int(hex & 0xff), a);
}

Color alpha(const Color& c, float a) { return c.withAlpha(a); }

FontWeight weightOf(int w) {
    switch (w) {
        case 0: return FontWeight::Regular;
        case 1: return FontWeight::Medium;
        default: return FontWeight::Bold;
    }
}

const char* kMonthsShort[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
const char* kMonthsLong[] = {"January", "February", "March",     "April",   "May",      "June",
                             "July",    "August",   "September", "October", "November", "December"};
const char* kDaysShort[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
const char* kDaysLong[] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                           "Thursday", "Friday", "Saturday"};

std::string formatTime(const struct tm& lt, bool use24h) {
    char buf[16];
    if (use24h) {
        std::snprintf(buf, sizeof buf, "%02d:%02d", lt.tm_hour, lt.tm_min);
    } else {
        int h = lt.tm_hour % 12;
        if (h == 0) h = 12;
        std::snprintf(buf, sizeof buf, "%02d:%02d", h, lt.tm_min);
    }
    return buf;
}

std::string formatDate(const struct tm& lt, int fmt) {
    char buf[80];
    const int m = std::clamp(lt.tm_mon, 0, 11);
    const int d = lt.tm_mday;
    const int wd = std::clamp(lt.tm_wday, 0, 6);
    switch (fmt) {
        case 0:
            std::snprintf(buf, sizeof buf, "%s, %s %d", kDaysLong[wd], kMonthsLong[m], d);
            break;
        case 1:
            std::snprintf(buf, sizeof buf, "%d %s %d", d, kMonthsLong[m], lt.tm_year + 1900);
            break;
        case 2:
            std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", lt.tm_year + 1900, m + 1, d);
            break;
        case 3:
            std::snprintf(buf, sizeof buf, "%s %d", kMonthsLong[m], d);
            break;
        default:
            std::snprintf(buf, sizeof buf, "%s %d", kDaysShort[wd], d);
            break;
    }
    return buf;
}

std::string assetDir() {
    if (const char* env = std::getenv("WIN11WM_ASSETS")) {
        if (std::filesystem::is_directory(env)) return env;
    }
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
    if (ec) dir = std::filesystem::current_path(ec);
    for (int i = 0; i < 8 && !dir.empty(); ++i) {
        const std::filesystem::path candidate = dir / "assets";
        if (std::filesystem::is_directory(candidate, ec)) return candidate.string();
        dir = dir.parent_path();
    }
    return {};
}

// ---------------------------------------------------------------------------
// State shared by the preview and the controls
// ---------------------------------------------------------------------------

struct StudioState : std::enable_shared_from_this<StudioState> {
    wm::LockConfig cfg;
    std::string assets;
    std::vector<std::string> wallpapers;
    uint32_t extracted = 0x4CC2FF;
    FontFamily serifFam = 0;
    FontFamily monoFam = 0;

    // Preview image cache: the base photo plus a few downscaled copies used as
    // a cheap, smooth blur (the small copy is stretched back over the card).
    // Decoding a 5K wallpaper takes seconds in stb_image, so the base image and
    // accent colour are loaded on a worker and handed back through app.post.
    std::string basePath;
    bool loading = false;
    std::shared_ptr<ImageData> base;
    std::unordered_map<int, std::shared_ptr<ImageData>> blurCache;

    std::function<void()> invalidateUi;
    std::function<void(std::function<void()>)> post;

    uint32_t accent() const { return cfg.autoColor ? extracted : cfg.accentColor; }

    Font clockFont(float size, FontWeight w) const {
        FontFamily fam = 0;
        if (cfg.fontFace == 1 && serifFam) fam = serifFam;
        else if (cfg.fontFace == 2 && monoFam) fam = monoFam;
        return Font{size, w, size * 1.16f, fam, false};
    }

    std::shared_ptr<ImageData> image(float blur) {
        if (!base || wm::resolveLockWallpaper(cfg, assets) != basePath) return nullptr;
        const int q = std::clamp(int(std::lround(std::clamp(blur, 0.0f, 1.0f) * 5.0f)), 0, 5);
        const auto it = blurCache.find(q);
        if (it != blurCache.end()) return it->second;
        static const int kDims[6] = {1024, 420, 200, 100, 48, 24};
        auto img = q == 0 ? base : base->scaledToFit(kDims[q]);
        blurCache[q] = img;
        return img;
    }

    void loadImageAsync() {
        const std::string path = wm::resolveLockWallpaper(cfg, assets);
        if (path.empty()) return;
        if (path == basePath && (base || loading)) return;
        basePath = path;
        base.reset();
        blurCache.clear();
        loading = true;
        auto self = shared_from_this();
        auto deliver = post;
        std::thread([self, path, deliver]() {
            // Decode once: the downscaled RGBA builds the preview texture and
            // feeds the accent extractor, instead of decoding the photo twice.
            int w = 0, h = 0;
            std::vector<unsigned char> rgba;
            std::shared_ptr<ImageData> img;
            uint32_t acc = 0x4CC2FF;
            if (wm::loadImageScaled(path, 1280, &rgba, &w, &h, nullptr, nullptr) && w > 0 && h > 0) {
                img = ImageData::fromPixels(w, h, std::span<const std::uint8_t>(rgba.data(), rgba.size()));
                if (img) img->setRetainPixels(true);
                acc = wm::extractAccentColorPixels(rgba.data(), w, h);
            }
            auto finish = [self, path, img, acc]() {
                if (self->basePath != path) return;
                self->loading = false;
                self->base = img;
                if (img) {
                    self->extracted = acc;
                    self->cfg.extracted = acc;
                }
                self->blurCache.clear();
                if (self->invalidateUi) self->invalidateUi();
            };
            if (deliver) deliver(finish);
            else finish();
        }).detach();
    }

    void commit() {
        cfg.extracted = extracted;
        wm::saveLockConfig(cfg);
        loadImageAsync();
        if (invalidateUi) invalidateUi();
    }
};

void addStudioWidget(StudioState& st, int kind) {
    if (st.cfg.widgets.size() >= 12) return;
    wm::LockWidget w;
    w.kind = static_cast<wm::LockWidgetKind>(std::clamp(kind, 0, 6));
    const int n = int(st.cfg.widgets.size());
    w.x = 0.08f + 0.06f * float(n % 4);
    w.y = 0.50f + 0.05f * float((n / 4) % 3);
    w.w = w.kind == wm::LockWidgetKind::Calendar ? 0.32f : 0.27f;
    w.h = w.kind == wm::LockWidgetKind::Calendar ? 0.22f : 0.11f;
    st.cfg.widgets.push_back(w);
}

// ---------------------------------------------------------------------------
// Preview painting
// ---------------------------------------------------------------------------

void drawOverlays(Painter& p, const StudioState& st, const Rect& card) {
    const wm::LockConfig& cfg = st.cfg;
    const float str = std::clamp(cfg.gradientStrength, 0.0f, 1.0f);
    const uint32_t accHex = st.accent();
    switch (cfg.gradient) {
        case int(wm::LockGradientStyle::Sunset):
            p.fillVerticalGradient(card, 0, hexColor(0xFF6A3D, 0.55f * str + 0.10f),
                                   hexColor(0x2A1152, 0.70f * str + 0.10f));
            break;
        case int(wm::LockGradientStyle::Ocean):
            p.fillVerticalGradient(card, 0, hexColor(0x0A4D8C, 0.58f * str + 0.08f),
                                   hexColor(0x00A6A6, 0.48f * str + 0.08f));
            break;
        case int(wm::LockGradientStyle::Aurora):
            p.fillVerticalGradient(card, 0, hexColor(0x3CD6A0, 0.48f * str + 0.08f),
                                   hexColor(0x7A4CFF, 0.60f * str + 0.08f));
            break;
        case int(wm::LockGradientStyle::Vignette):
            p.fillVerticalGradient(Rect{card.x, card.y, card.width, card.height * 0.42f}, 0,
                                   Color::black(0.46f * str), Color::black(0));
            p.fillVerticalGradient(
                Rect{card.x, card.y + card.height * 0.58f, card.width, card.height * 0.42f}, 0,
                Color::black(0), Color::black(0.52f * str));
            break;
        default:
            break;
    }
    if (cfg.dim > 0.001f)
        p.fillRect(card, Color::black(std::clamp(cfg.dim, 0.0f, 1.0f) * 0.82f));
    if (cfg.depthEffect)
        p.fillVerticalGradient(Rect{card.x, card.y, card.width, card.height * 0.35f}, 0,
                               hexColor(accHex, 0.12f * cfg.depthIntensity), hexColor(accHex, 0.0f));
}

void drawDepthHill(Painter& p, const StudioState& st, const Rect& card) {
    if (!st.cfg.depthEffect) return;
    const float inten = std::clamp(st.cfg.depthIntensity, 0.0f, 1.0f);
    const float w = card.width, h = card.height;
    p.fillCircle({card.x + w * 0.5f, card.y + h * 1.36f}, w * 0.94f, hexColor(0x0B0E18, 0.42f * inten));
    p.fillCircle({card.x + w * 0.34f, card.y + h * 1.30f}, w * 0.58f,
                 hexColor(st.accent(), 0.12f * inten));
    p.fillVerticalGradient(Rect{card.x, card.y + h * 0.72f, w, h * 0.28f}, 0, Color::black(0),
                           Color::black(0.72f * inten));
}

void drawClockPreview(Painter& p, const StudioState& st, const Rect& card) {
    const wm::LockConfig& cfg = st.cfg;
    const float cw = card.width, ch = card.height;
    const Color accent = hexColor(st.accent());
    const Color ink = hexColor(cfg.clockColor);
    const Color shadow = Color::black(0.38f);
    const FontWeight wt = weightOf(cfg.clockWeight);
    const float sz = std::clamp(cfg.clockSize, 0.6f, 1.6f);
    std::time_t t = std::time(nullptr);
    struct tm lt {};
    localtime_r(&t, &lt);
    const float cx = card.x + cfg.clockX * cw;
    const float cy = card.y + cfg.clockY * ch;
    const std::string date = formatDate(lt, cfg.dateFormat);
    const std::string tm = formatTime(lt, cfg.use24h);
    const int style = std::clamp(cfg.clockStyle, 0, 4);

    if (style == int(wm::LockClockStyle::Hyper)) {
        float px = std::clamp(cw * 0.185f * sz, 28.0f, 130.0f);
        px = std::min(px, ch * 0.38f);
        const Font tf = st.clockFont(px, wt);
        const float tw = p.measureText(tm, tf);
        const float dateSize = std::clamp(px * 0.125f, 9.0f, 15.0f);
        const Font df = st.clockFont(dateSize, FontWeight::Medium);
        const float dw = p.measureText(date, df);
        const float pillW = dw + 40.0f;
        const float pillH = dateSize + 14.0f;
        const float pillY = cy - px * 0.68f - pillH;
        if (cfg.glass) {
            const Rect pill{cx - pillW * 0.5f, pillY, pillW, pillH};
            p.fillRoundedRect(pill, pillH * 0.5f,
                              Color::black(0.22f + cfg.glassOpacity * 0.65f));
            p.fillCircle({pill.x + 13.0f, pill.y + pillH * 0.5f}, 2.8f, accent);
            p.drawText(date, Rect{pill.x + 10.0f, pill.y, pillW - 16.0f, pillH}, df,
                       Color::white(0.94f), TextAlign::Center);
        } else {
            p.drawText(date, Rect{card.x, pillY, cw, pillH}, df, Color::white(0.92f),
                       TextAlign::Center);
        }
        const char* ap = lt.tm_hour < 12 ? "AM" : "PM";
        const Font af = st.clockFont(std::max(10.0f, px * 0.14f), FontWeight::Bold);
        const float aw = cfg.use24h ? 0.0f : p.measureText(ap, af) + 5.0f;
        const float total = tw + aw;
        const Rect tr{cx - total * 0.5f, cy - px * 0.60f, tw, px * 1.22f};
        p.drawText(tm, Rect{tr.x + 2.0f, tr.y + 3.0f, tr.width, tr.height}, tf, shadow);
        p.drawText(tm, tr, tf, ink);
        if (!cfg.use24h)
            p.drawText(ap, Rect{tr.right() + 5.0f, cy + px * 0.06f, 48.0f, px * 0.28f}, af,
                       Color::white(0.86f));
    } else if (style == int(wm::LockClockStyle::Minimal)) {
        float px = std::clamp(cw * 0.115f * sz, 22.0f, 84.0f);
        px = std::min(px, ch * 0.26f);
        const Font tf = st.clockFont(px, wt);
        const Rect tr{cx - cw * 0.4f, cy - px * 0.62f, cw * 0.8f, px * 1.24f};
        p.drawText(tm, Rect{tr.x + 1.5f, tr.y + 2.5f, tr.width, tr.height}, tf, shadow,
                   TextAlign::Center);
        p.drawText(tm, tr, tf, ink, TextAlign::Center);
        const Font df = st.clockFont(std::clamp(px * 0.16f, 9.0f, 15.0f), FontWeight::Medium);
        const Rect dr{card.x, cy + px * 0.74f, cw, 22.0f};
        std::string upper = date;
        for (char& ch : upper) ch = char(std::toupper(static_cast<unsigned char>(ch)));
        p.drawText(upper, dr, df, alpha(ink, 0.82f), TextAlign::Center);
        p.fillRoundedRect(Rect{cx - 16.0f, dr.y - 8.0f, 32.0f, 2.0f}, 1.0f, accent);
    } else if (style == int(wm::LockClockStyle::Vertical)) {
        float px = std::clamp(cw * 0.17f * sz, 30.0f, 118.0f);
        px = std::min(px, ch * 0.30f);
        const Font tf = st.clockFont(px, wt);
        const std::string hh = tm.substr(0, 2);
        const std::string mm = tm.substr(3, 2);
        const Rect hr{cx - cw * 0.4f, cy - px * 1.18f, cw * 0.8f, px * 1.12f};
        const Rect mr{cx - cw * 0.4f, cy + px * 0.02f, cw * 0.8f, px * 1.12f};
        p.drawText(hh, Rect{hr.x + 1.5f, hr.y + 2.5f, hr.width, hr.height}, tf, shadow,
                   TextAlign::Center);
        p.drawText(hh, hr, tf, ink, TextAlign::Center);
        p.drawText(mm, Rect{mr.x + 1.5f, mr.y + 2.5f, mr.width, mr.height}, tf, shadow,
                   TextAlign::Center);
        p.drawText(mm, mr, tf, ink, TextAlign::Center);
        p.fillCircle({cx, cy - px * 0.04f}, std::max(2.2f, px * 0.035f), accent);
        const Font df = st.clockFont(std::clamp(px * 0.15f, 9.0f, 15.0f), FontWeight::Medium);
        p.drawText(date, Rect{card.x, mr.bottom() + 4.0f, cw, 22.0f}, df, alpha(ink, 0.86f),
                   TextAlign::Center);
    } else if (style == int(wm::LockClockStyle::Editorial)) {
        float px = std::clamp(cw * 0.175f * sz, 30.0f, 120.0f);
        px = std::min(px, ch * 0.36f);
        const Font tf = st.clockFont(px, wt);
        const float dateSize = std::clamp(px * 0.14f, 9.0f, 15.0f);
        const Font df = st.clockFont(dateSize, FontWeight::Medium);
        const Rect dr{card.x, cy - px * 0.92f, cw, 20.0f};
        p.drawText(date, dr, df, alpha(ink, 0.86f), TextAlign::Center);
        const float tw = p.measureText(tm, tf);
        const Rect tr{cx - tw * 0.5f, cy - px * 0.58f, tw, px * 1.22f};
        p.drawText(tm, Rect{tr.x + 2.0f, tr.y + 3.0f, tr.width, tr.height}, tf, shadow);
        p.drawText(tm, tr, tf, ink);
        p.fillRoundedRect(Rect{cx - tw * 0.5f, tr.bottom() + 5.0f, tw, 2.0f}, 1.0f, accent);
        if (!cfg.use24h) {
            const Font af = st.clockFont(std::max(9.0f, px * 0.12f), FontWeight::Bold);
            p.drawText(lt.tm_hour < 12 ? "AM" : "PM",
                       Rect{tr.right() + 6.0f, cy + px * 0.05f, 40.0f, 18.0f}, af, alpha(ink, 0.8f));
        }
    } else {
        const float r = std::clamp(std::min(cw, ch) * 0.17f * sz, 34.0f, 110.0f);
        const Point c{cx, cy};
        if (cfg.glass) {
            p.fillCircle(c, r * 1.14f, Color::black(0.20f + cfg.glassOpacity * 0.5f));
            p.strokeCircle(c, r * 1.14f, Color::white(0.18f), 1.2f);
        }
        p.strokeCircle(c, r, Color::white(0.78f), 2.0f);
        for (int i = 0; i < 12; ++i) {
            const float ang = float(i) * kPi / 6.0f - kPi / 2.0f;
            const float len = i % 3 == 0 ? std::max(4.0f, r * 0.13f) : std::max(2.5f, r * 0.07f);
            const Point dir{std::cos(ang), std::sin(ang)};
            p.drawLine(c + dir * (r - len), c + dir * r,
                       Color::white(i % 3 == 0 ? 0.92f : 0.55f), i % 3 == 0 ? 2.0f : 1.2f);
        }
        const float hourAng = (float(lt.tm_hour % 12) + float(lt.tm_min) / 60.0f) * kPi / 6.0f -
                              kPi / 2.0f;
        const float minAng = (float(lt.tm_min) + float(lt.tm_sec) / 60.0f) * kPi / 12.0f -
                             kPi / 2.0f;
        p.drawLine(c, c + Point{std::cos(hourAng), std::sin(hourAng)} * (r * 0.50f),
                   Color::white(0.95f), std::max(2.4f, r * 0.075f));
        p.drawLine(c, c + Point{std::cos(minAng), std::sin(minAng)} * (r * 0.76f),
                   Color::white(0.95f), std::max(1.8f, r * 0.05f));
        p.fillCircle(c, std::max(2.6f, r * 0.07f), accent);
        const Font df = st.clockFont(std::clamp(r * 0.22f, 9.0f, 15.0f), FontWeight::Medium);
        p.drawText(date, Rect{card.x, cy + r * 1.22f + 6.0f, cw, 22.0f}, df,
                   Color::white(0.90f), TextAlign::Center);
    }
}

void drawWidgetContents(Painter& p, const StudioState& st, const Rect& card) {
    const wm::LockConfig& cfg = st.cfg;
    const float cw = card.width, ch = card.height;
    std::time_t t = std::time(nullptr);
    struct tm lt {};
    localtime_r(&t, &lt);
    const Color accent = hexColor(st.accent());

    for (const wm::LockWidget& w : cfg.widgets) {
        Rect r{card.x + w.x * cw, card.y + w.y * ch, w.w * cw, w.h * ch};
        if (r.width < 12.0f || r.height < 8.0f) continue;
        const float radius = std::min(12.0f, r.height * 0.34f);
        if (cfg.glass) {
            p.fillRoundedRect(r, radius, Color::black(0.20f + cfg.glassOpacity * 0.60f));
            p.strokeRoundedRect(r, radius, Color::white(0.16f), 1.0f);
        }
        const float pad = std::min(10.0f, r.height * 0.20f);
        const Rect inner = r.inset(Insets(pad, pad + 1.0f, pad, pad + 1.0f));
        if (inner.width < 8.0f || inner.height < 8.0f) continue;
        const float fs = std::clamp(r.height * 0.25f, 9.0f, 20.0f);
        const Font big = st.clockFont(fs, FontWeight::Semibold);
        const Font small = st.clockFont(fs * 0.60f, FontWeight::Medium);
        const Color white = Color::white(0.95f);
        const Color soft = Color::white(0.68f);

        switch (w.kind) {
            case wm::LockWidgetKind::Weather: {
                const Rect top{inner.x, inner.y, inner.width * 0.72f, inner.height * 0.58f};
                p.drawText("22\xC2\xB0", top, big, white);
                const Rect bot{inner.x, inner.y + inner.height * 0.56f, inner.width * 0.72f,
                               inner.height * 0.44f};
                p.drawText("Clear", bot, small, soft);
                p.fillCircle({inner.right() - std::min(inner.height * 0.30f, inner.width * 0.2f),
                              inner.y + inner.height * 0.34f},
                             std::min(inner.height * 0.22f, inner.width * 0.14f), accent);
                break;
            }
            case wm::LockWidgetKind::Battery: {
                const Rect top{inner.x, inner.y, inner.width * 0.66f, inner.height * 0.60f};
                p.drawText("87%", top, big, white);
                p.drawText("Battery", Rect{inner.x, inner.y + inner.height * 0.56f,
                                           inner.width * 0.8f, inner.height * 0.44f},
                           small, soft);
                const Rect bar{inner.right() - 10.0f, inner.y + 2.0f, 6.0f,
                               inner.height - 4.0f};
                p.fillRoundedRect(bar, 3.0f, Color::white(0.22f));
                p.fillRoundedRect(Rect{bar.x, bar.y + bar.height * 0.13f, bar.width,
                                       bar.height * 0.87f},
                                  3.0f, hexColor(0x30D158));
                break;
            }
            case wm::LockWidgetKind::Date: {
                p.drawText(kDaysLong[std::clamp(lt.tm_wday, 0, 6)],
                           Rect{inner.x, inner.y, inner.width, inner.height * 0.46f}, small, soft);
                p.drawText(std::to_string(lt.tm_mday),
                           Rect{inner.x, inner.y + inner.height * 0.40f, inner.width,
                                inner.height * 0.60f},
                           big, white);
                break;
            }
            case wm::LockWidgetKind::Calendar: {
                p.drawText(std::string(kMonthsShort[std::clamp(lt.tm_mon, 0, 11)]) + " " +
                               std::to_string(lt.tm_year + 1900),
                           Rect{inner.x, inner.y, inner.width, inner.height * 0.30f}, small,
                           accent);
                p.drawText(std::to_string(lt.tm_mday),
                           Rect{inner.x, inner.y + inner.height * 0.28f, inner.width,
                                inner.height * 0.72f},
                           st.clockFont(fs * 1.55f, FontWeight::Bold), white);
                break;
            }
            case wm::LockWidgetKind::Music: {
                p.drawText("Now playing", Rect{inner.x, inner.y, inner.width, inner.height * 0.36f},
                           small, accent);
                const Rect line{inner.x, inner.y + inner.height * 0.36f, inner.width,
                                inner.height * 0.64f};
                p.drawText("Midnight City", line, big, white);
                p.fillRoundedRect(
                    Rect{inner.x, inner.bottom() - 2.0f, inner.width, 2.0f}, 1.0f,
                    Color::white(0.20f));
                p.fillRoundedRect(Rect{inner.x, inner.bottom() - 2.0f, inner.width * 0.45f, 2.0f},
                                  1.0f, accent);
                break;
            }
            case wm::LockWidgetKind::System: {
                p.drawText("CPU 12%", Rect{inner.x, inner.y, inner.width, inner.height * 0.36f},
                           small, white);
                p.drawText("RAM 34%", Rect{inner.x, inner.y + inner.height * 0.32f, inner.width,
                                           inner.height * 0.36f},
                           small, soft);
                p.fillRoundedRect(Rect{inner.x, inner.bottom() - 4.0f, inner.width * 0.5f, 4.0f},
                                  2.0f, accent);
                break;
            }
            case wm::LockWidgetKind::Text: {
                std::string text = cfg.customText.empty() ? "Custom text" : cfg.customText;
                Font tf = big;
                while (tf.size > 9.0f && p.measureText(text, tf) > inner.width)
                    tf = tf.withSize(tf.size - 1.0f);
                p.drawText(text, inner, tf, white, TextAlign::Center);
                break;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Custom widgets
// ---------------------------------------------------------------------------

class LockPreview : public Widget {
public:
    std::shared_ptr<StudioState> st;

    explicit LockPreview(std::shared_ptr<StudioState> s) : st(std::move(s)) {}

    bool expandsContent(Axis) const override { return true; }
    bool isInteractive() const override { return true; }

    // Dragging a widget moves it; dragging its bottom-right corner resizes it.
    // The changes are written to the config on each motion (auto-saved).
    bool onPointerDown(const PointerEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        for (int i = int(m_widgetRects.size()) - 1; i >= 0; --i) {
            const Rect& r = m_widgetRects[size_t(i)];
            if (!r.contains(e.position)) continue;
            if (i >= int(st->cfg.widgets.size())) break;
            m_selected = i;
            m_dragIndex = i;
            const float cornerX = std::max(10.0f, std::min(22.0f, r.width * 0.40f));
            const float cornerY = std::max(10.0f, std::min(22.0f, r.height * 0.40f));
            const bool inCorner = e.position.x >= r.right() - cornerX &&
                                  e.position.y >= r.bottom() - cornerY;
            m_dragMode = inCorner ? 1 : 0;
            m_dragStart = e.position;
            m_dragCardW = std::max(1.0f, m_card.width);
            m_dragCardH = std::max(1.0f, m_card.height);
            m_startWidget = st->cfg.widgets[size_t(i)];
            invalidate();
            return true;
        }
        m_selected = -1;
        m_dragIndex = -1;
        m_dragMode = 0;
        invalidate();
        return true;
    }

    void onPointerMove(const PointerEvent& e) override {
        if (m_dragIndex < 0 || m_dragIndex >= int(st->cfg.widgets.size())) return;
        wm::LockWidget& w = st->cfg.widgets[size_t(m_dragIndex)];
        const float dx = (e.position.x - m_dragStart.x) / m_dragCardW;
        const float dy = (e.position.y - m_dragStart.y) / m_dragCardH;
        if (m_dragMode == 0) {
            w.x = std::clamp(m_startWidget.x + dx, 0.0f, std::max(0.0f, 1.0f - w.w));
            w.y = std::clamp(m_startWidget.y + dy, 0.0f, std::max(0.0f, 1.0f - w.h));
        } else {
            w.w = std::clamp(m_startWidget.w + dx, 0.10f, 0.90f);
            w.h = std::clamp(m_startWidget.h + dy, 0.06f, 0.60f);
            w.x = std::min(m_startWidget.x, std::max(0.0f, 1.0f - w.w));
            w.y = std::min(m_startWidget.y, std::max(0.0f, 1.0f - w.h));
        }
        st->commit();
        invalidate();
    }

    void onPointerUp(const PointerEvent&) override {
        m_dragIndex = -1;
        m_dragMode = 0;
        invalidate();
    }

    Size measureContent(Size available) override {
        const float w = std::isfinite(available.width) && available.width > 0
                            ? std::min(available.width, 620.0f)
                            : 460.0f;
        float h = std::isfinite(available.height) && available.height > 80 ? available.height
                                                                           : w * 0.72f;
        return {w, h};
    }

    void draw(Painter& p) override {
        const Rect area = contentRect();
        if (area.width < 20.0f || area.height < 20.0f) return;
        const float aspect = 1.6f;  // 16:10: the shape of the desktop lock surface
        float w = area.width - 4.0f;
        float h = w / aspect;
        if (h > area.height - 4.0f) {
            h = area.height - 4.0f;
            w = h * aspect;
        }
        const Rect card{area.x + (area.width - w) * 0.5f, area.y + (area.height - h) * 0.5f, w, h};
        m_card = card;
        m_widgetRects.clear();
        for (const wm::LockWidget& g : st->cfg.widgets)
            m_widgetRects.push_back(Rect{card.x + g.x * card.width, card.y + g.y * card.height,
                                         g.w * card.width, g.h * card.height});
        p.drawShadow(Rect{card.x, card.y + 6.0f, card.width, card.height}, 24.0f,
                     Color::black(0.30f), 22.0f, {0, 8});
        p.pushClip(card, 22.0f);

        const wm::LockConfig& cfg = st->cfg;
        if (auto img = st->image(cfg.blur)) {
            const float zoom = std::clamp(cfg.zoom, 1.0f, 2.0f);
            const float vis = 1.0f / zoom;
            float u0 = 0.5f - vis * 0.5f + cfg.panX * 0.5f * (1.0f - vis);
            float v0 = 0.5f - vis * 0.5f - cfg.panY * 0.5f * (1.0f - vis);
            u0 = std::clamp(u0, 0.0f, 1.0f - vis);
            v0 = std::clamp(v0, 0.0f, 1.0f - vis);
            p.drawImage(card, *img, {}, 1.0f, Rect{u0, v0, vis, vis});
        } else {
            p.fillVerticalGradient(card, 0, Color::rgb8(28, 36, 64), Color::rgb8(8, 10, 22));
        }
        drawOverlays(p, *st, card);
        drawDepthHill(p, *st, card);
        drawClockPreview(p, *st, card);
        drawWidgetContents(p, *st, card);
        if (m_selected >= 0 && m_selected < int(m_widgetRects.size())) {
            const Rect& r = m_widgetRects[size_t(m_selected)];
            const Color accent = hexColor(st->accent(), 0.95f);
            p.strokeRoundedRect(r.outset(2.0f), 12.0f, accent, 1.8f);
            if (m_dragIndex == m_selected) {
                const float gx = r.right() - 6.0f;
                const float gy = r.bottom() - 6.0f;
                p.fillCircle({gx, gy}, 6.0f, accent);
                p.fillCircle({gx, gy}, 2.2f, Color::white());
            }
        }
        p.popClip();
        p.strokeRoundedRect(card, 22.0f, Color::white(0.14f), 1.0f);
    }

private:
    std::vector<Rect> m_widgetRects;
    Rect m_card;
    int m_selected = -1;
    int m_dragIndex = -1;
    int m_dragMode = 0;  // 0 = move, 1 = resize
    Point m_dragStart;
    float m_dragCardW = 1.0f, m_dragCardH = 1.0f;
    wm::LockWidget m_startWidget;
};

class WallpaperGallery : public Widget {
public:
    std::shared_ptr<StudioState> st;
    std::vector<std::string> paths;
    std::vector<std::shared_ptr<ImageData>> thumbs;

    explicit WallpaperGallery(std::shared_ptr<StudioState> s) : st(std::move(s)) {
        paths = wm::lockWallpaperLibrary(st->assets);
        thumbs.resize(paths.size());
    }

    // Thumbnails decode off the UI thread: the first paint shows the cells
    // straight away and each photo fills in as its worker finishes.
    void startLoading() {
        auto self = std::static_pointer_cast<WallpaperGallery>(shared_from_this());
        auto deliver = st->post;
        for (size_t i = 0; i < paths.size(); ++i) {
            std::thread([self, i, path = paths[i], deliver]() {
                int w = 0, h = 0;
                std::vector<unsigned char> rgba;
                std::shared_ptr<ImageData> img;
                if (wm::loadImageScaled(path, 180, &rgba, &w, &h, nullptr, nullptr) && w > 0 && h > 0)
                    img = ImageData::fromPixels(w, h, std::span<const std::uint8_t>(rgba.data(), rgba.size()));
                auto finish = [self, i, img]() {
                    if (i < self->thumbs.size()) self->thumbs[i] = img;
                    self->invalidate();
                };
                if (deliver) deliver(finish);
                else finish();
            }).detach();
        }
    }

    static constexpr int kCols = 3;
    static constexpr float kGap = 8.0f;
    static constexpr float kCellH = 66.0f;

    Size measureContent(Size available) override {
        const float w = std::isfinite(available.width) && available.width > 0 ? available.width
                                                                              : 480.0f;
        const int n = std::max(1, int(paths.size()));
        const int rows = (n + kCols - 1) / kCols;
        return {w, float(rows) * kCellH + float(rows - 1) * kGap};
    }

    bool onPointerDown(const PointerEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        const int idx = cellAt(e.position);
        if (idx < 0 || idx >= int(paths.size())) return false;
        st->cfg.wallpaper = paths[size_t(idx)];
        st->commit();
        invalidate();
        return true;
    }

    void draw(Painter& p) override {
        const Theme& t = theme();
        const Rect area = contentRect();
        if (area.width < 20.0f || paths.empty()) return;
        const float cellW = (area.width - kGap * (kCols - 1)) / kCols;
        const std::string resolved = wm::resolveLockWallpaper(st->cfg, st->assets);
        for (size_t i = 0; i < paths.size(); ++i) {
            const int col = int(i) % kCols;
            const int row = int(i) / kCols;
            const Rect cell{area.x + col * (cellW + kGap), area.y + row * (kCellH + kGap), cellW,
                            kCellH};
            const bool direct = paths[i] == st->cfg.wallpaper;
            const bool following = st->cfg.wallpaper.empty() && paths[i] == resolved;
            const bool active = direct || following;
            p.fillRoundedRect(cell, 12.0f, alpha(t.colors.fill, t.isDark() ? 0.40f : 0.70f));
            if (i < thumbs.size() && thumbs[i]) {
                const float iw = float(std::max(1, thumbs[i]->width()));
                const float ih = float(std::max(1, thumbs[i]->height()));
                const float imgAspect = iw / ih;
                const float cellAspect = cell.width / cell.height;
                Rect src{0, 0, 1, 1};
                if (imgAspect > cellAspect) {
                    const float sw = cellAspect / imgAspect;
                    src = Rect{(1.0f - sw) * 0.5f, 0, sw, 1};
                } else if (imgAspect < cellAspect) {
                    const float sh = imgAspect / cellAspect;
                    src = Rect{0, (1.0f - sh) * 0.5f, 1, sh};
                }
                p.drawImage(cell, *thumbs[i], 12.0f, 1.0f, src);
            } else {
                p.fillLinearGradient(cell, 12.0f, Color::rgb8(46, 62, 112), Color::rgb8(16, 20, 38),
                                     {cell.x, cell.y}, {cell.right(), cell.bottom()});
            }
            if (active) {
                p.strokeRoundedRect(cell, 12.0f, direct ? t.colors.accent : alpha(t.colors.accent, 0.65f),
                                    direct ? 2.5f : 1.6f);
                const Point badge{cell.right() - 12.0f, cell.y + 12.0f};
                p.fillCircle(badge, 8.0f, t.colors.accent);
                p.fillCircle(badge, 3.2f, t.colors.onAccent);
            }
        }
    }

private:
    int cellAt(Point pt) const {
        const Rect area = contentRect();
        if (area.width < 20.0f) return -1;
        const float cellW = (area.width - kGap * (kCols - 1)) / kCols;
        const float x = pt.x - area.x;
        const float y = pt.y - area.y;
        if (x < 0 || y < 0) return -1;
        const int col = int(x / (cellW + kGap));
        const int row = int(y / (kCellH + kGap));
        if (col < 0 || col >= kCols) return -1;
        const float localX = x - float(col) * (cellW + kGap);
        const float localY = y - float(row) * (kCellH + kGap);
        if (localX > cellW || localY > kCellH) return -1;
        return row * kCols + col;
    }
};

class StylePicker : public ControlView {
public:
    std::shared_ptr<StudioState> st;
    explicit StylePicker(std::shared_ptr<StudioState> s) : st(std::move(s)) {}

    static constexpr int kCount = 5;
    static constexpr float kGap = 8.0f;
    static constexpr float kHeight = 72.0f;

    Size measureContent(Size available) override {
        const float w = std::isfinite(available.width) && available.width > 0 ? available.width
                                                                              : 460.0f;
        return {w, kHeight};
    }

    bool onPointerDown(const PointerEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        const Rect area = contentRect();
        if (area.width < 20.0f) return false;
        const float cw = (area.width - kGap * (kCount - 1)) / kCount;
        const int idx = int((e.position.x - area.x) / (cw + kGap));
        if (idx < 0 || idx >= kCount || e.position.y < area.y || e.position.y > area.bottom())
            return false;
        st->cfg.clockStyle = idx;
        st->commit();
        invalidate();
        return true;
    }

    void draw(Painter& p) override {
        const Theme& t = theme();
        const Rect area = contentRect();
        if (area.width < 20.0f) return;
        const float cw = (area.width - kGap * (kCount - 1)) / kCount;
        static const char* kNames[5] = {"HyperOS", "Minimal", "Vertical", "Editorial", "Classic"};
        for (int i = 0; i < kCount; ++i) {
            const Rect cell{area.x + i * (cw + kGap), area.y, cw, kHeight};
            const bool on = st->cfg.clockStyle == i;
            p.fillRoundedRect(cell, 12.0f,
                              on ? t.colors.accent : alpha(t.colors.fill, t.isDark() ? 0.42f : 0.75f));
            if (on) p.strokeRoundedRect(cell, 12.0f, alpha(Color::white(), 0.35f), 1.0f);
            const Color fg = on ? Color::white() : t.colors.label;
            const Color soft = on ? Color::white(0.78f) : t.colors.secondaryLabel;
            const Rect glyph{cell.x + 6.0f, cell.y + 6.0f, cell.width - 12.0f, 42.0f};
            const float mini = std::clamp(std::min(glyph.width * 0.32f, 16.0f), 9.0f, 16.0f);
            const Font f = t.font(TextStyle::Body).withSize(mini).withWeight(FontWeight::Bold);
            if (i == 0) {
                p.drawText("12:34", Rect{glyph.x, glyph.y, glyph.width, glyph.height * 0.66f}, f,
                           fg, TextAlign::Center);
                p.fillRoundedRect(Rect{glyph.center().x - 17.0f, glyph.y + glyph.height * 0.66f,
                                       34.0f, 6.0f},
                                  3.0f, soft);
            } else if (i == 1) {
                const Font lf = f.withWeight(FontWeight::Medium).withSize(mini * 0.9f);
                p.drawText("12:34", Rect{glyph.x, glyph.y, glyph.width, glyph.height * 0.7f}, lf, fg,
                           TextAlign::Center);
                p.fillRoundedRect(Rect{glyph.center().x - 8.0f, glyph.y + glyph.height * 0.72f, 16.0f,
                                       2.0f},
                                  1.0f, soft);
            } else if (i == 2) {
                const Font sf = f.withSize(mini * 0.8f);
                p.drawText("12", Rect{glyph.x, glyph.y, glyph.width, glyph.height * 0.46f}, sf, fg,
                           TextAlign::Center);
                p.drawText("34", Rect{glyph.x, glyph.y + glyph.height * 0.42f, glyph.width,
                                      glyph.height * 0.46f},
                           sf, fg, TextAlign::Center);
            } else if (i == 3) {
                p.drawText("12:34", Rect{glyph.x, glyph.y + 2.0f, glyph.width, glyph.height * 0.66f},
                           f, fg, TextAlign::Center);
                p.fillRoundedRect(Rect{glyph.center().x - 18.0f, glyph.y + glyph.height * 0.76f,
                                       36.0f, 2.0f},
                                  1.0f, soft);
            } else {
                const Point c{glyph.center().x, glyph.y + glyph.height * 0.48f};
                const float r = std::min(glyph.height * 0.42f, glyph.width * 0.30f);
                p.strokeCircle(c, r, fg, 1.6f);
                p.drawLine(c, c + Point{0.0f, -r * 0.62f}, fg, 1.8f);
                p.drawLine(c, c + Point{r * 0.52f, r * 0.12f}, fg, 1.4f);
                p.fillCircle(c, 1.8f, fg);
            }
            const Font nf = t.font(TextStyle::Caption).withSize(11.0f).withWeight(
                on ? FontWeight::Semibold : FontWeight::Medium);
            p.drawText(kNames[i], Rect{cell.x, cell.bottom() - 22.0f, cell.width, 18.0f}, nf,
                       on ? Color::white() : t.colors.secondaryLabel, TextAlign::Center);
        }
    }
};

class SwatchGrid : public ControlView {
public:
    std::vector<uint32_t> colors;
    std::function<uint32_t()> current;
    std::function<void(uint32_t)> pick;

    static constexpr int kCols = 8;
    static constexpr float kSize = 26.0f;
    static constexpr float kGap = 8.0f;

    SwatchGrid(std::vector<uint32_t> cols, std::function<uint32_t()> cur,
               std::function<void(uint32_t)> onPick)
        : colors(std::move(cols)), current(std::move(cur)), pick(std::move(onPick)) {}

    Size measureContent(Size) override {
        const int rows = (int(colors.size()) + kCols - 1) / std::max(1, kCols);
        return {float(kCols) * kSize + float(kCols - 1) * kGap,
                float(rows) * kSize + float(std::max(0, rows - 1)) * kGap};
    }

    bool onPointerDown(const PointerEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        const Rect area = contentRect();
        const float x = e.position.x - area.x;
        const float y = e.position.y - area.y;
        if (x < 0 || y < 0) return false;
        const int col = int(x / (kSize + kGap));
        const int row = int(y / (kSize + kGap));
        if (col < 0 || col >= kCols) return false;
        if (x - col * (kSize + kGap) > kSize || y - row * (kSize + kGap) > kSize) return false;
        const int idx = row * kCols + col;
        if (idx < 0 || idx >= int(colors.size())) return false;
        if (pick) pick(colors[size_t(idx)]);
        invalidate();
        return true;
    }

    void draw(Painter& p) override {
        const Theme& t = theme();
        const Rect area = contentRect();
        const uint32_t sel = current ? current() : 0;
        for (size_t i = 0; i < colors.size(); ++i) {
            const int col = int(i) % kCols;
            const int row = int(i) / kCols;
            const Point c{area.x + col * (kSize + kGap) + kSize * 0.5f,
                          area.y + row * (kSize + kGap) + kSize * 0.5f};
            const bool on = colors[i] == sel;
            if (on) p.strokeCircle(c, kSize * 0.5f + 3.5f, t.colors.accent, 2.2f);
            p.fillCircle(c, kSize * 0.5f, hexColor(colors[i]));
            p.strokeCircle(c, kSize * 0.5f, alpha(t.colors.label, on ? 0.35f : 0.18f), 1.0f);
        }
    }
};

class TypeSpecimen : public Widget {
public:
    std::shared_ptr<StudioState> st;
    explicit TypeSpecimen(std::shared_ptr<StudioState> s) : st(std::move(s)) {}

    Size measureContent(Size available) override {
        const float w = std::isfinite(available.width) && available.width > 0 ? available.width
                                                                              : 460.0f;
        return {w, 76.0f};
    }

    void draw(Painter& p) override {
        const Theme& t = theme();
        const Rect r = contentRect();
        p.fillRoundedRect(r, 12.0f, alpha(t.colors.fill, t.isDark() ? 0.42f : 0.70f));
        std::time_t now = std::time(nullptr);
        struct tm lt {};
        localtime_r(&now, &lt);
        const std::string big = formatTime(lt, st->cfg.use24h);
        Font bf = st->clockFont(34.0f, weightOf(st->cfg.clockWeight));
        float wBig = p.measureText(big, bf);
        if (wBig > r.width * 0.52f) {
            bf = bf.withSize(std::max(14.0f, 34.0f * r.width * 0.52f / wBig));
            wBig = p.measureText(big, bf);
        }
        p.drawText(big, Rect{r.x + 18.0f, r.y, wBig, r.height}, bf, t.colors.label);
        const Font sf = st->clockFont(14.0f, FontWeight::Medium);
        p.drawText("Aa Bb Cc  0123456789",
                   Rect{r.x + wBig + 28.0f, r.y, r.width - wBig - 44.0f, r.height}, sf,
                   t.colors.secondaryLabel);
    }
};

// ---------------------------------------------------------------------------
// Control builders
// ---------------------------------------------------------------------------

FormRow sliderForm(const std::string& title, std::shared_ptr<StudioState> st, float value,
                   float min, float max, float step, std::function<std::string(float)> fmt,
                   std::function<void(wm::LockConfig&, float)> apply) {
    auto label = Label(fmt(value)).secondary().frame(46.0f, 20.0f).textAlign(TextAlign::Trailing);
    auto valueNode = label.node();
    auto slider = Slider(value, min, max).step(step).frame(140.0f, 24.0f);
    slider.onChange([st, valueNode, fmt, apply](float v) mutable {
        if (valueNode) valueNode->setText(fmt(v));
        apply(st->cfg, v);
        st->commit();
    });
    return FormRow(title, HStack({Element(slider), Element(label)}).spacing(8).align(Alignment::Center));
}

std::string pct(float v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%d%%", int(std::lround(v * 100.0f)));
    return buf;
}

}  // namespace

int main(int /*argc*/, char** /*argv*/) {
    if (!std::getenv("WAYLAND_DISPLAY") && std::getenv("DISPLAY")) setenv("SDL_VIDEODRIVER", "x11", 0);
    setenv("SDL_APP_NAME", "lockscreen-studio", 1);

    App app("lockscreen-studio", "lockscreen-studio");
    auto& window = app.createWindow({.title = "Lockscreen Studio",
                                     .width = 1180,
                                     .height = 780,
                                     .minWidth = 1000,
                                     .minHeight = 640,
                                     .resizable = true,
                                     .autosaveName = "main"});

    auto st = std::make_shared<StudioState>();
    st->assets = assetDir();
    st->cfg = wm::loadLockConfig();
    st->wallpapers = wm::lockWallpaperLibrary(st->assets);
    st->extracted = st->cfg.extracted ? st->cfg.extracted : 0x4CC2FF;
    st->post = [&app](std::function<void()> fn) { app.post(std::move(fn)); };
    if (auto serif = systemFontFamily("Georgia")) st->serifFam = *serif;
    if (auto mono = systemFontFamily("JetBrains Mono")) st->monoFam = *mono;
    st->loadImageAsync();

    auto buildUi = std::make_shared<std::function<Element()>>();
    *buildUi = [&window, &app, st, buildUi]() -> Element {
        const wm::LockConfig& cfg = st->cfg;

        auto preview = std::make_shared<LockPreview>(st);
        auto hint = Label("Drag widgets to move them \xC2\xB7 drag a corner to resize \xC2\xB7 saves automatically")
                        .font(TextStyle::Footnote)
                        .secondary()
                        .textAlign(TextAlign::Center);
        st->invalidateUi = [preview]() {
            if (preview) preview->invalidate();
        };

        auto leftCol = VStack({Element(preview), Element(hint)}).spacing(6).padding(Insets(0, 14, 14, 6));
        leftCol.width(330.0f);

        // ---- Wallpaper ----------------------------------------------------
        auto gallery = std::make_shared<WallpaperGallery>(st);
        gallery->startLoading();
        auto followDesk = Button("Use desktop wallpaper").onClick([st, gallery] {
            st->cfg.wallpaper.clear();
            st->commit();
            if (gallery) gallery->invalidate();
        });

        auto wallSection = FormSection(
            "Wallpaper",
            {FormRow(Element(gallery)),
             FormRow("Follow the desktop wallpaper", HStack({Spacer(), Element(followDesk)})
                                                         .align(Alignment::Center)),
             sliderForm("Blur", st, cfg.blur, 0.0f, 1.0f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.blur = v; }),
             sliderForm("Dimming", st, cfg.dim, 0.0f, 1.0f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.dim = v; }),
             FormRow("Gradient style",
                     SegmentedControl({"Off", "Vignette", "Sunset", "Ocean", "Aurora"}, cfg.gradient)
                         .onChange([st](int i) {
                             st->cfg.gradient = std::clamp(i, 0, 4);
                             st->commit();
                         })),
             sliderForm("Gradient strength", st, cfg.gradientStrength, 0.0f, 1.0f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.gradientStrength = v; }),
             sliderForm("Zoom", st, cfg.zoom, 1.0f, 2.0f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.zoom = v; }),
             sliderForm("Position X", st, cfg.panX, -1.0f, 1.0f, 0.02f,
                        [](float v) {
                            char buf[16];
                            std::snprintf(buf, sizeof buf, "%+d", int(std::lround(v * 100.0f)));
                            return std::string(buf);
                        },
                        [](wm::LockConfig& c, float v) { c.panX = v; }),
             sliderForm("Position Y", st, cfg.panY, -1.0f, 1.0f, 0.02f,
                        [](float v) {
                            char buf[16];
                            std::snprintf(buf, sizeof buf, "%+d", int(std::lround(v * 100.0f)));
                            return std::string(buf);
                        },
                        [](wm::LockConfig& c, float v) { c.panY = v; })});

        // ---- Clock --------------------------------------------------------
        auto stylePicker = std::make_shared<StylePicker>(st);
        auto clockSection = FormSection(
            "Clock",
            {FormRow(Element(stylePicker)),
             sliderForm("Clock size", st, cfg.clockSize, 0.6f, 1.6f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.clockSize = v; }),
             FormRow("Weight", SegmentedControl({"Regular", "Medium", "Bold"}, cfg.clockWeight)
                                    .onChange([st](int i) {
                                        st->cfg.clockWeight = std::clamp(i, 0, 2);
                                        st->commit();
                                    })),
             sliderForm("Horizontal position", st, cfg.clockX, 0.12f, 0.88f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.clockX = v; }),
             sliderForm("Vertical position", st, cfg.clockY, 0.10f, 0.80f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.clockY = v; }),
             FormRow("24-hour clock", Toggle("", cfg.use24h).onChange([st](bool on) {
                         st->cfg.use24h = on;
                         st->commit();
                     })),
             FormRow("Date format",
                     SegmentedControl({"Full", "D Mon Y", "Y-M-D", "Mon D", "Short"}, cfg.dateFormat)
                         .onChange([st](int i) {
                             st->cfg.dateFormat = std::clamp(i, 0, 4);
                             st->commit();
                         }))});

        // ---- Typeface -----------------------------------------------------
        auto specimen = std::make_shared<TypeSpecimen>(st);
        auto typeSection = FormSection(
            "Typeface",
            {FormRow("Clock font", SegmentedControl({"Inter", "Serif", "Mono"}, cfg.fontFace)
                                       .onChange([st](int i) {
                                           st->cfg.fontFace = std::clamp(i, 0, 2);
                                           st->commit();
                                       })),
             FormRow(Element(specimen))});

        // ---- Color --------------------------------------------------------
        const std::vector<uint32_t> kAccentSwatches = {0x4CC2FF, 0x5E5CE6, 0xFF9F0A, 0x30D158,
                                                       0xFF375F, 0xBF5AF2, 0x64D2FF, 0xFFD60A};
        const std::vector<uint32_t> kInkSwatches = {0xFFFFFF, 0xFFF1DC, 0xCFE8FF, 0xFFD1E0,
                                                    0xD8FFE8, 0x111111, 0x4CC2FF, 0xFFD166};
        auto accentSwatches = std::make_shared<SwatchGrid>(
            kAccentSwatches, [st] { return st->accent(); },
            [st](uint32_t c) {
                st->cfg.autoColor = false;
                st->cfg.accentColor = c;
                st->commit();
            });
        auto inkSwatches = std::make_shared<SwatchGrid>(
            kInkSwatches, [st] { return st->cfg.clockColor; },
            [st](uint32_t c) {
                st->cfg.clockColor = c;
                st->commit();
            });
        auto colorSection = FormSection(
            "Color",
            {FormRow("Auto color from wallpaper",
                     Toggle("", cfg.autoColor).onChange([st](bool on) {
                         st->cfg.autoColor = on;
                         st->commit();
                     }),
                     "Accent and depth glow follow the wallpaper's dominant color"),
             FormRow("Accent color", Element(accentSwatches)),
             FormRow("Clock color", Element(inkSwatches))});

        // ---- Widgets (rebuilt when the list changes) ----------------------
        auto widgetsTitle = Label("Widgets").font(TextStyle::Headline).weight(FontWeight::Semibold);
        auto widgetsCard = std::make_shared<FormCardView>();
        auto rebuildWidgets = std::make_shared<std::function<void()>>();
        *rebuildWidgets = [st, widgetsCard, rebuildWidgets]() {
            widgetsCard->clearChildren();
            std::vector<Element> addButtons;
            for (int k = 0; k < 7; ++k) {
                const auto kind = static_cast<wm::LockWidgetKind>(k);
                auto btn = Button(wm::lockWidgetKindName(kind)).onClick([st, k, rebuildWidgets] {
                    addStudioWidget(*st, k);
                    st->commit();
                    if (*rebuildWidgets) (*rebuildWidgets)();
                });
                addButtons.push_back(Element(btn));
            }
            auto row1 = HStack({addButtons[0], addButtons[1], addButtons[2], addButtons[3]}).spacing(6);
            auto row2 = HStack({addButtons[4], addButtons[5], addButtons[6], Spacer()}).spacing(6);
            auto addHint = Label("Add a widget card to the lock screen")
                               .font(TextStyle::Footnote)
                               .secondary();
            widgetsCard->addChild(
                FormRow(Element(VStack({Element(addHint), Element(row1), Element(row2)}).spacing(8)))
                    .node());

            const auto& widgets = st->cfg.widgets;
            if (widgets.empty()) {
                widgetsCard->addChild(
                    FormRow(Label("No widgets yet \xE2\x80\x94 pick one above.").secondary()).node());
            }
            for (int i = 0; i < int(widgets.size()); ++i) {
                const wm::LockWidget& w = widgets[size_t(i)];
                auto name = Label(wm::lockWidgetKindName(w.kind))
                                .font(TextStyle::Body)
                                .weight(FontWeight::Semibold);
                auto remove = Button("Remove")
                                  .style(ButtonStyle::Borderless)
                                  .onClick([st, i, rebuildWidgets] {
                                      if (i >= 0 && i < int(st->cfg.widgets.size())) {
                                          st->cfg.widgets.erase(st->cfg.widgets.begin() + i);
                                          st->commit();
                                      }
                                      if (*rebuildWidgets) (*rebuildWidgets)();
                                  });
                widgetsCard->addChild(
                    FormRow(Element(HStack({Element(name), Spacer(), Element(remove)})
                                        .align(Alignment::Center)))
                        .node());

                auto wSlider = Slider(w.w, 0.10f, 0.90f).step(0.01f).frame(96.0f, 24.0f);
                wSlider.onChange([st, i](float v) {
                    if (i >= 0 && i < int(st->cfg.widgets.size())) {
                        st->cfg.widgets[size_t(i)].w = v;
                        st->commit();
                    }
                });
                auto hSlider = Slider(w.h, 0.06f, 0.60f).step(0.01f).frame(96.0f, 24.0f);
                hSlider.onChange([st, i](float v) {
                    if (i >= 0 && i < int(st->cfg.widgets.size())) {
                        st->cfg.widgets[size_t(i)].h = v;
                        st->commit();
                    }
                });
                widgetsCard->addChild(
                    FormRow("Size",
                            HStack({Element(Label("W").secondary()), Element(wSlider),
                                    Element(Label("H").secondary()), Element(hSlider)})
                                .spacing(8)
                                .align(Alignment::Center))
                        .node());

                if (w.kind == wm::LockWidgetKind::Text) {
                    auto field = TextField("Text on the lock screen")
                                     .text(st->cfg.customText)
                                     .onChange([st](const std::string& t) {
                                         st->cfg.customText = t;
                                         st->commit();
                                     })
                                     .frame(220.0f, 28.0f);
                    widgetsCard->addChild(
                        FormRow("Custom text", Element(field)).node());
                }
            }
            widgetsCard->invalidateLayout();
            widgetsCard->invalidate();
        };
        (*rebuildWidgets)();

        // ---- Depth & glass ------------------------------------------------
        auto effectsSection = FormSection(
            "Depth & glass",
            {FormRow("Depth effect", Toggle("", cfg.depthEffect).onChange([st](bool on) {
                         st->cfg.depthEffect = on;
                         st->commit();
                     }),
                     "Foreground silhouette in front of the clock"),
             sliderForm("Depth intensity", st, cfg.depthIntensity, 0.0f, 1.0f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.depthIntensity = v; }),
             FormRow("Foreground silhouette", Toggle("", cfg.foregroundMask).onChange([st](bool on) {
                         st->cfg.foregroundMask = on;
                         st->commit();
                     })),
             sliderForm("Parallax", st, cfg.parallax, 0.0f, 1.0f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.parallax = v; }),
             FormRow("Glass widgets", Toggle("", cfg.glass).onChange([st](bool on) {
                         st->cfg.glass = on;
                         st->commit();
                     })),
             sliderForm("Glass opacity", st, cfg.glassOpacity, 0.05f, 0.80f, 0.01f, pct,
                        [](wm::LockConfig& c, float v) { c.glassOpacity = v; })});

        // ---- Motion -------------------------------------------------------
        auto motionSection = FormSection(
            "Motion",
            {FormRow("Entrance animation", Toggle("", cfg.entranceAnim).onChange([st](bool on) {
                         st->cfg.entranceAnim = on;
                         st->commit();
                     })),
             FormRow("Wallpaper slideshow", Toggle("", cfg.slideshow).onChange([st](bool on) {
                         st->cfg.slideshow = on;
                         st->commit();
                     })),
             sliderForm(
                 "Slideshow interval", st, float(cfg.slideshowSeconds), 5.0f, 180.0f, 5.0f,
                 [](float v) {
                     char buf[24];
                     std::snprintf(buf, sizeof buf, "%ds", int(std::lround(v)));
                     return std::string(buf);
                 },
                 [](wm::LockConfig& c, float v) { c.slideshowSeconds = int(std::lround(v)); })});

        auto saved = Label("All changes are saved automatically")
                         .font(TextStyle::Footnote)
                         .secondary();
        auto doneBtn = Button("Done")
                           .style(ButtonStyle::Prominent)
                           .onClick([&window, &app] {
                               window.close();
                               app.quit();
                           });
        auto resetBtn = Button("Reset to defaults")
                            .style(ButtonStyle::Destructive)
                            .onClick([&window, st, buildUi] {
                                st->cfg = wm::defaultLockConfig();
                                st->basePath.clear();
                                st->loading = false;
                                st->blurCache.clear();
                                st->base.reset();
                                st->extracted = 0x4CC2FF;
                                st->cfg.extracted = st->extracted;
                                st->commit();
                                window.setContent((*buildUi)());
                            });
        auto footer = HStack({Element(saved), Spacer(), Element(resetBtn), Element(doneBtn)})
                          .spacing(8)
                          .align(Alignment::Center);

        auto panel = VStack({Element(wallSection), Element(clockSection), Element(typeSection),
                             Element(colorSection), Element(widgetsTitle), Element(widgetsCard),
                             Element(effectsSection), Element(motionSection), Element(footer)})
                         .spacing(16)
                         .padding(Insets(14, 4, 28, 10));
        auto scroll = ScrollView(Element(panel));
        auto root = HStack({Element(leftCol), Element(scroll)}).spacing(2).padding(Insets(0, 2, 0, 0));
        return root;
    };

    window.setContent((*buildUi)());

    // Repaint the preview a few times a second so the clock stays live.
    auto tick = std::make_shared<std::function<void()>>();
    *tick = [&app, st, tick]() {
        if (st->invalidateUi) st->invalidateUi();
        app.after(0.35, *tick);
    };
    app.after(0.35, *tick);

    window.onKey([&window, &app](const KeyEvent& e) {
        if (e.key == Key::Escape || (e.primary() && e.key == Key::W)) {
            window.close();
            app.quit();
            return true;
        }
        return false;
    });

    return app.run();
}
