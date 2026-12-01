// Widgets — the desktop widget gallery, built on Mayonnaise.
//
//   widget-gallery
//
// A frameless sheet with a sidebar of widget names and a live preview of the
// selected card on the right. A widget is added to the desktop by dragging its
// preview out of the window: the gallery writes the drop (kind and screen
// position) to ~/.config/win11wm/widget-drop and closes, and the shell picks it
// up on its next wake and places the card there.
#include <mayonnaise/mayonnaise.hpp>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace mayo;

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kSidebarMin = 280.0f;
constexpr float kSidebarMax = 360.0f;
constexpr float kHeaderHeight = 78.0f;

enum class Kind { Clock, Battery, Calendar, Weather, DigitalClock, SmartApps };

struct KindInfo {
    Kind kind;
    const char* request;   ///< the name the shell reads from widget-drop
    const char* name;
    const char* subtitle;
    float aspect;          ///< width / height of the preview card
};

const KindInfo kKinds[] = {
    {Kind::Clock, "clock", "Clock", "An analog clock for the desktop", 1.0f},
    {Kind::Battery, "battery", "Battery", "Charge state and battery health", 1.9f},
    {Kind::Calendar, "calendar", "Calendar", "The month at a glance", 0.92f},
    {Kind::Weather, "weather", "Weather", "Current conditions and the next hours", 0.92f},
    {Kind::DigitalClock, "digitalclock", "Digital Clock", "A large bedside-style time", 1.9f},
    {Kind::SmartApps, "smartapps", "Smart Apps", "A resizable folder of app icons", 1.0f},
};

const KindInfo& infoFor(Kind kind) {
    for (const KindInfo& k : kKinds)
        if (k.kind == kind) return k;
    return kKinds[0];
}

std::string configDir() {
    if (const char* env = std::getenv("XDG_CONFIG_HOME")) {
        if (env[0] == '/') return std::string(env) + "/win11wm";
    }
    if (const char* home = std::getenv("HOME")) {
        if (home[0] == '/') return std::string(home) + "/.config/win11wm";
    }
    return {};
}

// The shell and the gallery agree on one small mailbox: a kind and the screen
// point the card was let go at. The shell consumes and deletes it.
void writeDropRequest(Kind kind, int x, int y) {
    const std::string dir = configDir();
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream out(dir + "/widget-drop", std::ios::trunc);
    if (!out) return;
    out << infoFor(kind).request << ' ' << x << ' ' << y << '\n';
}

// Under the Wayland shell the drag belongs to the compositor, because a client
// never sees the pointer leave its surface. This marker says the press that is
// now running started on a preview; the shell consumes it on release.
void writeDragStart(Kind kind) {
    const std::string dir = configDir();
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream out(dir + "/widget-drag", std::ios::trunc);
    if (!out) return;
    out << infoFor(kind).request << '\n';
}

std::string readLine(const std::string& path) {
    std::ifstream f(path);
    std::string line;
    if (f && std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        return line;
    }
    return {};
}

struct WeatherReading {
    std::string city = "Cupertino";
    int temp = 72;
    std::string condition = "Partly Cloudy";
    int high = 78;
    int low = 64;
};

// The same config the shell reads, so the preview never disagrees with the card
// that actually lands on the wallpaper.
WeatherReading readWeather() {
    WeatherReading r;
    std::ifstream f(configDir() + "/weather");
    std::string line;
    while (std::getline(f, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        while (!val.empty() && (val.back() == ' ' || val.back() == '\r')) val.pop_back();
        size_t start = 0;
        while (start < val.size() && val[start] == ' ') ++start;
        val = val.substr(start);
        if (key == "city" && !val.empty()) r.city = val;
        else if (key == "condition" && !val.empty()) r.condition = val;
        else if (key == "temp") r.temp = std::atoi(val.c_str());
        else if (key == "high") r.high = std::atoi(val.c_str());
        else if (key == "low") r.low = std::atoi(val.c_str());
    }
    return r;
}

struct BatteryState {
    int percent = -1;
    bool charging = false;
    bool full = false;
};

BatteryState readBattery() {
    BatteryState out;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/power_supply", ec)) {
        const std::string base = entry.path().string();
        if (readLine(base + "/type") != "Battery") continue;
        const std::string cap = readLine(base + "/capacity");
        if (cap.empty()) continue;
        out.percent = std::clamp(std::atoi(cap.c_str()), 0, 100);
        const std::string status = readLine(base + "/status");
        out.charging = status == "Charging";
        out.full = status == "Full";
        return out;
    }
    return out;
}

// The shell's own liquid-glass switch (`~/.config/win11wm/liquid-glass`), so a
// glass desktop gets glass previews and an opaque one keeps the colour cards.
bool readLiquidGlass() {
    std::ifstream f(configDir() + "/liquid-glass");
    int v = 1;
    if (!(f >> v)) return true;
    return v != 0;
}

bool gLiquidGlass = true;

Color alpha(const Color& c, float a) { return Color{c.r, c.g, c.b, c.a * a}; }

std::string lower(std::string s) {
    for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// --- card painting ---------------------------------------------------------
// The previews are drawn from primitives in the same spirit as the shell's
// cards, so the gallery shows the widget rather than an icon standing in for it.

void drawCardShell(Painter& p, const Rect& card, float radius, const Color& top,
                   const Color& bottom) {
    p.drawShadow(card, radius, Color::black(gLiquidGlass ? 0.22f : 0.28f), 30, {0, 10});
    if (gLiquidGlass)
        p.drawMaterial(card, CornerRadii(radius), Material::Glass);
    else
        p.fillVerticalGradient(card, radius, top, bottom);
}

// The shell keys the weather panel to the condition; the same three sky pairs
// keep the preview from promising a clear card that lands as a rain one.
void weatherColors(const std::string& condition, Color& top, Color& bottom) {
    const std::string c = lower(condition);
    const bool wet = c.find("rain") != std::string::npos ||
                     c.find("drizzle") != std::string::npos ||
                     c.find("shower") != std::string::npos ||
                     c.find("storm") != std::string::npos ||
                     c.find("snow") != std::string::npos;
    const bool clear = !wet && (c.find("clear") != std::string::npos ||
                                c.find("sun") != std::string::npos);
    if (wet) {
        top = Color::hex(0x5A6B7E);
        bottom = Color::hex(0x333F4D);
    } else if (clear) {
        top = Color::hex(0x54A9E8);
        bottom = Color::hex(0x1E6FB4);
    } else {
        top = Color::hex(0x7E93A8);
        bottom = Color::hex(0x4A5C70);
    }
}

void drawAnalogClock(Painter& p, const Rect& card) {
    const float radius = std::min(card.width, card.height) * 0.5f;
    drawCardShell(p, card, std::min(28.0f, radius * 0.22f), Color::hex(0x1B1B1D),
                  Color::hex(0x000000));
    const Point c = card.center();
    const float R = std::min(card.width, card.height) * 0.5f;
    const float pad = R * 0.12f;

    std::time_t now = std::time(nullptr);
    std::tm lt{};
    localtime_r(&now, &lt);
    const float hourAng = (lt.tm_hour % 12 + lt.tm_min / 60.0f + lt.tm_sec / 3600.0f) * kPi / 6.0f;
    const float minAng = (lt.tm_min + lt.tm_sec / 60.0f) * kPi / 30.0f;
    const float secAng = lt.tm_sec * kPi / 30.0f;

    for (int i = 0; i < 60; ++i) {
        const float a = i * kPi / 30.0f;
        const bool major = i % 5 == 0;
        const float len = major ? R * 0.10f : R * 0.05f;
        const float th = major ? std::max(2.0f, R * 0.026f) : std::max(1.0f, R * 0.012f);
        const float at = R - pad - len * 0.5f;
        const Point dir{std::sin(a), -std::cos(a)};
        const Point mid{c.x + dir.x * at, c.y + dir.y * at};
        p.drawLine({mid.x - dir.x * len * 0.5f, mid.y - dir.y * len * 0.5f},
                   {mid.x + dir.x * len * 0.5f, mid.y + dir.y * len * 0.5f},
                   Color::white(major ? 0.92f : 0.40f), th);
    }

    const Font numeral = theme().font(TextStyle::Caption).withWeight(FontWeight::Medium);
    const float nr = R - pad - R * 0.26f;
    p.drawText("12", Rect{c.x - 14, c.y - nr - 9, 28, 18}, numeral, Color::white(0.9f),
               TextAlign::Center);
    p.drawText("3", Rect{c.x + nr - 14, c.y - 9, 28, 18}, numeral, Color::white(0.9f),
               TextAlign::Center);
    p.drawText("6", Rect{c.x - 14, c.y + nr - 9, 28, 18}, numeral, Color::white(0.9f),
               TextAlign::Center);
    p.drawText("9", Rect{c.x - nr - 14, c.y - 9, 28, 18}, numeral, Color::white(0.9f),
               TextAlign::Center);

    const auto hand = [&](float a, float len, float thick, float tail) {
        const Point dir{std::sin(a), -std::cos(a)};
        p.drawLine({c.x - dir.x * tail, c.y - dir.y * tail},
                   {c.x + dir.x * len, c.y + dir.y * len}, Color::white(), thick);
    };
    hand(hourAng, R * 0.46f, std::max(3.0f, R * 0.074f), R * 0.08f);
    hand(minAng, R * 0.66f, std::max(2.0f, R * 0.052f), R * 0.10f);
    hand(secAng, R * 0.74f, std::max(1.0f, R * 0.018f), R * 0.16f);
    p.fillCircle(c, std::max(3.0f, R * 0.03f), Color::white());
}

void drawBattery(Painter& p, const Rect& card) {
    const BatteryState b = readBattery();
    const bool has = b.percent >= 0;
    const int value = has ? b.percent : 0;
    Color top = Color::hex(0x6C7480), bottom = Color::hex(0x424955);
    if (has) {
        if (b.charging || b.full || value > 40) {
            top = Color::hex(0x22B573);
            bottom = Color::hex(0x0E8A63);
        } else if (value > 20) {
            top = Color::hex(0xF0A21C);
            bottom = Color::hex(0xC0700A);
        } else {
            top = Color::hex(0xEF4D4D);
            bottom = Color::hex(0xB0242A);
        }
    }
    drawCardShell(p, card, 26, top, bottom);
    const Color ink = Color::white();

    const float pad = 22;
    const float ringD = std::min(card.height - 2 * pad, card.width * 0.42f);
    const Point rc{card.x + pad + ringD * 0.5f, card.center().y};
    const float r = ringD * 0.5f - 9;
    const float thick = std::max(7.0f, ringD * 0.13f);
    p.strokeCircle(rc, r, Color::white(0.25f), thick);
    if (has && value > 0)
        p.drawArc(rc, r, -kPi / 2, 2 * kPi * value / 100.0f, ink, thick);

    const Font pctFont = theme().font(TextStyle::Title3).withWeight(FontWeight::Bold);
    const std::string pctText = has ? std::to_string(value) + "%" : "--";
    p.drawText(pctText, Rect{rc.x - ringD * 0.5f, rc.y - ringD * 0.22f, ringD, ringD * 0.44f},
               pctFont, ink, TextAlign::Center);

    const float tx = rc.x + ringD * 0.5f + pad;
    const Font title = theme().font(TextStyle::Headline).withWeight(FontWeight::Medium);
    const Font sub = theme().font(TextStyle::Subheadline);
    p.drawText("Battery", Rect{tx, card.y + pad, card.right() - pad - tx, 26}, title, ink);
    p.drawText(!has ? "No battery"
                    : b.full ? "Charged"
                    : b.charging ? "Charging"
                                 : "On battery",
               Rect{tx, card.y + pad + 28, card.right() - pad - tx, 22}, sub,
               Color::white(0.75f));

    const float pillW = std::min(120.0f, card.right() - pad - tx);
    const float pillH = 22;
    if (pillW > 30) {
        const float py = card.bottom() - pad - pillH;
        p.fillRoundedRect(Rect{tx, py, pillW, pillH}, 7, Color::white(0.22f));
        if (has && value > 0) {
            const float fw = (pillW - 6) * value / 100.0f;
            if (fw > 0) p.fillRoundedRect(Rect{tx + 3, py + 3, fw, pillH - 6}, 5, ink);
        }
        p.fillRoundedRect(Rect{tx + pillW + 3, py + pillH * 0.5f - 5, 4, 10}, 2,
                          Color::white(0.35f));
    }
}

void drawCalendar(Painter& p, const Rect& card) {
    drawCardShell(p, card, 26, Color::hex(0xFFFFFF), Color::hex(0xF2F2F7));
    const Color ink = Color::hex(0x1C1C1E);
    const Color muted = Color::hex(0x8E8E93);
    const Color red = Color::hex(0xFF3B30);

    std::time_t now = std::time(nullptr);
    std::tm lt{};
    localtime_r(&now, &lt);
    static const char* kMonths[] = {"January",   "February", "March",    "April",
                                    "May",       "June",     "July",     "August",
                                    "September", "October",  "November", "December"};

    const float pad = 18;
    const float gx = card.x + pad;
    const float gw = card.width - 2 * pad;
    const Font month = theme().font(TextStyle::Subheadline).withWeight(FontWeight::Medium);
    p.drawText(std::string(kMonths[lt.tm_mon]) + " " + std::to_string(lt.tm_year + 1900),
               Rect{gx, card.y + pad - 2, gw, 22}, month, ink, TextAlign::Center);

    static const char* kWeek[] = {"S", "M", "T", "W", "T", "F", "S"};
    const float cellW = gw / 7.0f;
    const float weekY = card.y + pad + 24;
    const Font week = theme().font(TextStyle::Caption);
    for (int c = 0; c < 7; ++c)
        p.drawText(kWeek[c], Rect{gx + c * cellW, weekY, cellW, 16}, week, muted,
                   TextAlign::Center);
    p.fillRect(Rect{gx, weekY + 19, gw, 1}, alpha(muted, 0.35f));

    std::tm first{};
    first.tm_year = lt.tm_year;
    first.tm_mon = lt.tm_mon;
    first.tm_mday = 1;
    std::mktime(&first);
    const int lead = first.tm_wday;
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int dim = kDays[lt.tm_mon];
    if (lt.tm_mon == 1 && ((lt.tm_year + 1900) % 4 == 0))
        dim = 29;

    const float gridY = weekY + 26;
    const float rowH = std::max(12.0f, (card.bottom() - pad - gridY) / 6.0f);
    const Font day = theme().font(TextStyle::Caption);
    for (int i = 0; i < 42; ++i) {
        const int col = i % 7;
        const int row = i / 7;
        const int dayNo = i - lead + 1;
        if (dayNo < 1 || dayNo > dim) continue;
        const float cx = gx + col * cellW + cellW * 0.5f;
        const float cy = gridY + row * rowH + rowH * 0.5f;
        const bool today = dayNo == lt.tm_mday;
        const float r = std::min(cellW, rowH) * 0.5f - 2;
        if (today) p.fillCircle({cx, cy}, std::max(6.0f, r), red);
        p.drawText(std::to_string(dayNo),
                   Rect{cx - cellW * 0.5f, cy - rowH * 0.5f, cellW, rowH},
                   today ? day.withWeight(FontWeight::Medium) : day,
                   today ? Color::white() : ink, TextAlign::Center);
    }
}

void drawWeather(Painter& p, const Rect& card) {
    const WeatherReading w = readWeather();
    Color top, bottom;
    weatherColors(w.condition, top, bottom);
    drawCardShell(p, card, 26, top, bottom);
    const float pad = 18;
    const Color ink = Color::white();

    const Font city = theme().font(TextStyle::Subheadline).withWeight(FontWeight::Medium);
    p.drawText(w.city, Rect{card.x + pad, card.y + pad - 2, card.width - 2 * pad, 22}, city,
               ink);

    const Font temp = theme().font(TextStyle::LargeTitle).withWeight(FontWeight::Medium);
    p.drawText(std::to_string(w.temp) + "\u00b0",
               Rect{card.x + pad - 2, card.y + pad + 24, card.width * 0.55f, 52}, temp, ink);

    const Font sub = theme().font(TextStyle::Subheadline);
    p.drawText(w.condition, Rect{card.x + pad, card.y + pad + 76, card.width - 2 * pad, 22},
               sub, alpha(ink, 0.9f));
    p.drawText("H:" + std::to_string(w.high) + "\u00b0  L:" + std::to_string(w.low) + "\u00b0",
               Rect{card.x + pad, card.y + pad + 98, card.width - 2 * pad, 20},
               theme().font(TextStyle::Caption), alpha(ink, 0.7f));

    // A soft sun behind cloud, drawn from circles so it stays crisp at any size.
    const Point sc{card.right() - pad - 34, card.y + pad + 44};
    p.fillCircle({sc.x + 10, sc.y - 8}, 16, Color::hex(0xFFD25F));
    p.fillCircle({sc.x - 8, sc.y + 4}, 13, alpha(Color::white(), 0.92f));
    p.fillCircle({sc.x + 6, sc.y}, 17, alpha(Color::white(), 0.92f));
    p.fillRoundedRect(Rect{sc.x - 18, sc.y + 6, 36, 12}, 6, alpha(Color::white(), 0.92f));

    const float stripY = card.bottom() - 54;
    static const char* kHours[] = {"Now", "1PM", "2PM", "3PM", "4PM"};
    static const int kTemps[] = {0, 2, 4, 5, 4};
    const float cellW = (card.width - 2 * pad) / 5.0f;
    for (int i = 0; i < 5; ++i) {
        const float cx = card.x + pad + i * cellW + cellW * 0.5f;
        p.drawText(kHours[i], Rect{cx - cellW * 0.5f, stripY, cellW, 16},
                   theme().font(TextStyle::Caption), alpha(ink, 0.7f), TextAlign::Center);
        p.drawText(std::to_string(w.temp + kTemps[i]) + "\u00b0",
                   Rect{cx - cellW * 0.5f, stripY + 18, cellW, 20},
                   theme().font(TextStyle::Caption).withWeight(FontWeight::Medium), ink,
                   TextAlign::Center);
    }
}

void drawDigitalClock(Painter& p, const Rect& card) {
    std::time_t now = std::time(nullptr);
    std::tm lt{};
    localtime_r(&now, &lt);
    char hhmm[16];
    std::snprintf(hhmm, sizeof hhmm, "%02d:%02d", lt.tm_hour, lt.tm_min);
    char date[64];
    std::strftime(date, sizeof date, "%A, %d %B", &lt);

    // Bare type on the wallpaper: no panel, exactly like the shell's card.
    const Font time = theme().font(TextStyle::LargeTitle)
                          .withSize(std::min(card.height * 0.62f, card.width * 0.30f))
                          .withWeight(FontWeight::Bold);
    p.drawText(hhmm, Rect{card.x, card.y + card.height * 0.18f, card.width, card.height * 0.44f},
               time, theme().colors.label, TextAlign::Center);
    p.drawText(date,
               Rect{card.x, card.y + card.height * 0.62f, card.width, 26},
               theme().font(TextStyle::Subheadline), theme().colors.secondaryLabel,
               TextAlign::Center);
}

void drawSmartApps(Painter& p, const Rect& card) {
    drawCardShell(p, card, 30, Color::hex(0x2C2C33), Color::hex(0x131316));
    p.drawText("Smart Apps", Rect{card.x + 18, card.y + 14, card.width - 36, 24},
               theme().font(TextStyle::Subheadline).withWeight(FontWeight::Medium),
               Color::white(0.92f));

    struct Tile {
        const char* label;
        Color color;
    };
    const Tile tiles[] = {{"P", Color::hex(0xE5533D)}, {"M", Color::hex(0xBF5AF2)},
                          {"T", Color::hex(0x0A84FF)}, {"S", Color::hex(0x30D158)}};
    const float pad = 16;
    const float top = card.y + 48;
    const float gap = 10;
    const float cell = std::max(24.0f, (card.width - 2 * pad - gap) * 0.5f);
    for (int i = 0; i < 4; ++i) {
        const float x = card.x + pad + (i % 2) * (cell + gap);
        const float y = top + (i / 2) * (cell + gap);
        if (y + cell > card.bottom() - pad) continue;
        p.fillRoundedRect(Rect{x, y, cell, cell}, cell * 0.24f, tiles[i].color);
        p.drawText(tiles[i].label, Rect{x, y, cell, cell},
                   theme().font(TextStyle::Title2).withWeight(FontWeight::Semibold),
                   Color::white(), TextAlign::Center);
    }
}

void drawCard(Painter& p, const Rect& card, Kind kind) {
    switch (kind) {
        case Kind::Clock: drawAnalogClock(p, card); break;
        case Kind::Battery: drawBattery(p, card); break;
        case Kind::Calendar: drawCalendar(p, card); break;
        case Kind::Weather: drawWeather(p, card); break;
        case Kind::DigitalClock: drawDigitalClock(p, card); break;
        case Kind::SmartApps: drawSmartApps(p, card); break;
    }
}

// --- widgets ---------------------------------------------------------------

// A tiny SF Symbols-ish mark per widget, drawn in the sidebar tile.
void drawKindGlyph(Painter& p, Kind kind, const Rect& box, const Color& c) {
    const float u = box.width;
    const float stroke = std::max(1.0f, u * 0.07f);
    auto at = [&](float x, float y, float w, float h) {
        return Rect{box.x + x * u, box.y + y * u, w * u, h * u};
    };
    switch (kind) {
        case Kind::Clock: {
            const Point ctr{box.x + u * 0.5f, box.y + u * 0.5f};
            p.strokeCircle(ctr, u * 0.30f, c, stroke);
            p.drawLine(ctr, {ctr.x, ctr.y - u * 0.18f}, c, stroke);
            p.drawLine(ctr, {ctr.x + u * 0.14f, ctr.y + u * 0.03f}, c, stroke);
            break;
        }
        case Kind::Battery:
            p.strokeRoundedRect(at(0.16f, 0.34f, 0.58f, 0.32f), u * 0.09f, c, stroke);
            p.fillRoundedRect(at(0.78f, 0.44f, 0.07f, 0.12f), u * 0.03f, c);
            p.fillRoundedRect(at(0.23f, 0.41f, 0.30f, 0.18f), u * 0.04f, c);
            break;
        case Kind::Calendar:
            p.strokeRoundedRect(at(0.18f, 0.24f, 0.64f, 0.54f), u * 0.10f, c, stroke);
            p.fillRect(at(0.18f, 0.39f, 0.64f, 0.07f), c);
            p.fillCircle({box.x + u * 0.34f, box.y + u * 0.60f}, u * 0.045f, c);
            p.fillCircle({box.x + u * 0.52f, box.y + u * 0.60f}, u * 0.045f, c);
            break;
        case Kind::Weather:
            p.fillCircle({box.x + u * 0.40f, box.y + u * 0.50f}, u * 0.16f, c);
            p.fillCircle({box.x + u * 0.60f, box.y + u * 0.46f}, u * 0.20f, c);
            p.fillRoundedRect(at(0.24f, 0.50f, 0.56f, 0.20f), u * 0.10f, c);
            break;
        case Kind::DigitalClock:
            p.drawText("12", at(0.08f, 0.12f, 0.84f, 0.76f),
                       theme().font(TextStyle::Body).withSize(u * 0.48f).withWeight(
                           FontWeight::Bold),
                       c, TextAlign::Center);
            break;
        case Kind::SmartApps: {
            const float s = u * 0.24f, g = u * 0.08f;
            const float x0 = box.x + (u - 2 * s - g) * 0.5f;
            const float y0 = box.y + (u - 2 * s - g) * 0.5f;
            for (int i = 0; i < 4; ++i)
                p.fillRoundedRect(Rect{x0 + (i % 2) * (s + g), y0 + (i / 2) * (s + g), s, s},
                                  u * 0.06f, c);
            break;
        }
    }
}

/// One row in the gallery's sidebar, macOS style: a tinted glyph tile and the
/// widget's name in a bold label, with the selection painted by the accent.
class KindRowView : public Widget {
public:
    KindRowView(const KindInfo& info, std::function<void()> select)
        : m_info(info), m_onSelect(std::move(select)) {}

    [[nodiscard]] bool isInteractive() const override { return true; }
    Size measureContent(Size available) override { return {available.width, 50}; }

    void setSelected(bool on) {
        if (m_selected == on) return;
        m_selected = on;
        invalidate();
    }

    void draw(Painter& p) override {
        const Theme& t = theme();
        const Rect r = frame();
        const float radius = 12;
        if (m_selected) {
            p.fillRoundedRect(r, radius, t.colors.accent);
        } else if (isHovered()) {
            p.fillRoundedRect(r, radius, t.colors.hover);
        }
        const float tile = 34;
        const Rect icon{r.x + 12, r.y + (r.height - tile) * 0.5f, tile, tile};
        const Color fg = m_selected ? Color::white() : t.colors.accent;
        p.fillRoundedRect(icon, tile * 0.28f,
                          m_selected ? Color::white(0.18f) : alpha(t.colors.accent, 0.13f));
        drawKindGlyph(p, m_info.kind, icon, fg);

        const Font name = t.font(TextStyle::Body).withSize(16).withWeight(
            m_selected ? FontWeight::Bold : FontWeight::Semibold);
        p.drawText(m_info.name, Rect{icon.right() + 14, r.y, r.width - tile - 40, r.height},
                   name, m_selected ? Color::white() : t.colors.label);
    }

    bool onPointerDown(const PointerEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        if (m_onSelect) m_onSelect();
        return true;
    }

    void onHoverChanged(bool) override { invalidate(); }

private:
    KindInfo m_info;
    std::function<void()> m_onSelect;
    bool m_selected = false;
};

/// The sheet's Cancel control: a self-contained hit target, so dismissing the
/// gallery never depends on the composed header's event routing.
class CancelView : public Widget {
public:
    std::function<void()> onActivate;

    [[nodiscard]] bool isInteractive() const override { return true; }
    Size measureContent(Size) override { return {92, 36}; }

    void draw(Painter& p) override {
        const Theme& t = theme();
        const Rect r = frame();
        const float radius = r.height * 0.5f;
        p.fillRoundedRect(r, radius,
                          isHovered() ? t.colors.hover : alpha(t.colors.label, 0.08f));
        p.strokeRoundedRect(r, radius, alpha(t.colors.label, 0.12f), 1);
        p.drawText("Cancel", r,
                   t.font(TextStyle::Body).withWeight(FontWeight::Medium), t.colors.label,
                   TextAlign::Center);
    }

    bool onPointerDown(const PointerEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        if (onActivate) onActivate();
        return true;
    }

    void onHoverChanged(bool) override { invalidate(); }
};

/// The large preview of the selected widget. Pressing it starts a drag; letting
/// go outside the window hands the drop to the shell.
class PreviewView : public Widget {
public:
    std::function<Point()> windowPosition;
    std::function<void(Kind, Point)> onDrop;
    std::function<void(bool)> onDragChanged;
    /// Runs `fn` shortly after the next frame; the drag poll leans on it.
    std::function<void(std::function<void()>)> schedule;
    /// The window's screen rectangle, for deciding whether a drop left it.
    std::function<Rect()> windowRect;
    /// The global pointer read is only dependable on X11; elsewhere the drag
    /// is resolved from the pointer events the compositor delivers.
    bool useGlobalPoll = false;
    /// Wayland: the compositor runs the drag once the pointer leaves the sheet.
    bool useShellDrag = false;

    [[nodiscard]] bool expandsContent(Axis) const override { return true; }
    Size measureContent(Size available) override { return available; }

    void setKind(Kind kind) {
        if (m_kind == kind) return;
        m_kind = kind;
        invalidate();
    }

    [[nodiscard]] bool isInteractive() const override { return true; }

    void draw(Painter& p) override {
        const Rect area = contentRect();
        if (area.width < 40 || area.height < 40) return;
        const float aspect = infoFor(m_kind).aspect;
        float w = std::min(area.width - 24, 470.0f);
        float h = w / aspect;
        if (h > area.height - 24) {
            h = area.height - 24;
            w = h * aspect;
        }
        Rect card{area.x + (area.width - w) * 0.5f, area.y + (area.height - h) * 0.5f, w, h};
        if (m_dragging) {
            const float cx = area.center().x;
            const float cy = area.center().y;
            const float scale = 0.94f;
            const Rect shrunk{cx - w * scale * 0.5f, cy - h * scale * 0.5f, w * scale,
                              h * scale};
            card = shrunk;
        }
        drawCard(p, card, m_kind);

        if (m_dragging) {
            // A lifted ghost under the pointer, so the drag is unmistakable even
            // before the pointer leaves the sheet.
            const float gw = w * 0.62f;
            const float gh = h * 0.62f;
            Point at = m_pointer;
            at.x = std::clamp(at.x, area.x + gw * 0.5f + 6, area.right() - gw * 0.5f - 6);
            at.y = std::clamp(at.y, area.y + gh * 0.5f + 6, area.bottom() - gh * 0.5f - 6);
            const Rect ghost{at.x - gw * 0.5f, at.y - gh * 0.5f, gw, gh};
            p.pushOpacity(0.82f);
            drawCard(p, ghost, m_kind);
            p.popOpacity();

            const Font hint = theme().font(TextStyle::Subheadline).withWeight(
                FontWeight::Medium);
            p.drawText(m_outside ? "Release to place it on the desktop"
                                 : "Drag out of this window to place it",
                       Rect{area.x, area.bottom() - 30, area.width, 24}, hint,
                       m_outside ? theme().colors.accent : theme().colors.secondaryLabel,
                       TextAlign::Center);
        }
    }

    bool onPointerDown(const PointerEvent& e) override {
        if (e.button != MouseButton::Left) return false;
        m_dragging = true;
        m_outside = false;
        m_dropped = false;
        m_pointer = e.position;
        if (useShellDrag) writeDragStart(m_kind);
        // Keep receiving the gesture once the pointer leaves the sheet, and on
        // X11 read the button state directly: a drag that ends on the desktop
        // never comes back as a release event for this window.
        SDL_CaptureMouse(true);
        if (useGlobalPoll) startPoll();
        if (onDragChanged) onDragChanged(true);
        invalidate();
        return true;
    }

    void onPointerMove(const PointerEvent& e) override {
        if (!m_dragging) return;
        m_pointer = e.position;
        invalidate();
        bool outside = false;
        if (WidgetHost* h = host()) {
            const Size s = h->windowSize();
            outside = e.position.x < 0 || e.position.y < 0 || e.position.x > s.width ||
                      e.position.y > s.height;
        }
        if (outside != m_outside) {
            m_outside = outside;
            invalidate();
        }
    }

    void onPointerUp(const PointerEvent& e) override {
        if (!m_dragging) return;
        // Trust the release position as well as the last motion event: some
        // toolkits report the release without a preceding move outside.
        bool outside = m_outside;
        if (WidgetHost* h = host()) {
            const Size s = h->windowSize();
            outside = outside || e.position.x < 0 || e.position.y < 0 ||
                      e.position.x > s.width || e.position.y > s.height;
        }
        const Point origin = windowPosition ? windowPosition() : Point{0, 0};
        const Point screen{origin.x + e.position.x, origin.y + e.position.y};
        completeDrag(outside, screen);
    }

    void onHoverChanged(bool) override { invalidate(); }

private:
    [[nodiscard]] bool insideWindow(Point screen) const {
        if (!windowRect) return true;
        const Rect w = windowRect();
        return screen.x >= w.x && screen.y >= w.y && screen.x <= w.right() &&
               screen.y <= w.bottom();
    }

    void startPoll() {
        if (!schedule) return;
        std::weak_ptr<PreviewView> weak =
            std::static_pointer_cast<PreviewView>(shared_from_this());
        schedule([weak] {
            if (std::shared_ptr<PreviewView> self = weak.lock()) self->pollDrag();
        });
    }

    // On X11 the button release that ends a drag over the desktop is delivered
    // to the desktop, not to this window, so the gesture is finished from the
    // global button state instead of waiting for an event that never comes.
    void pollDrag() {
        if (!m_dragging) return;
        float gx = 0, gy = 0;
        const SDL_MouseButtonFlags buttons = SDL_GetGlobalMouseState(&gx, &gy);
        const bool outside = !insideWindow(Point{gx, gy});
        if (outside != m_outside) {
            m_outside = outside;
            invalidate();
        }
        if (buttons & SDL_BUTTON_LMASK) {
            startPoll();
            return;
        }
        completeDrag(outside, Point{gx, gy});
    }

    void completeDrag(bool outside, Point screen) {
        if (!m_dragging) return;
        m_dragging = false;
        m_outside = false;
        SDL_CaptureMouse(false);
        if (onDragChanged) onDragChanged(false);
        invalidate();
        if (outside && !m_dropped && onDrop) {
            m_dropped = true;
            onDrop(m_kind, screen);
        }
    }

    Kind m_kind = Kind::Clock;
    Point m_pointer;
    bool m_dragging = false;
    bool m_outside = false;
    bool m_dropped = false;
};

/// The sheet's own layout: a header across the top, the sidebar on the left and
/// the preview filling the rest. Laid out by hand so the preview is as large as
/// the window allows.
class GalleryPage : public Widget {
public:
    std::shared_ptr<Widget> header, sidebar, preview, hint;

    [[nodiscard]] bool expandsContent(Axis) const override { return true; }
    Size measureContent(Size available) override { return available; }

    void arrangeContent(const Rect& c) override {
        auto place = [](const std::shared_ptr<Widget>& w, const Rect& r) {
            if (!w) return;
            w->measure(r.size());
            w->arrange(r);
        };
        place(header, {c.x, c.y, c.width, kHeaderHeight});
        const float bodyY = c.y + kHeaderHeight;
        const float bodyH = std::max(0.0f, c.height - kHeaderHeight);
        // The sidebar keeps a readable width while the preview takes whatever is
        // left, so the sheet works anywhere from its minimum size to a wide
        // monitor instead of leaving a fixed column on one side.
        const float sidebarW = std::clamp(c.width * 0.32f, kSidebarMin, kSidebarMax);
        const float gap = std::clamp(c.width * 0.045f, 26.0f, 48.0f);
        place(sidebar, {c.x + 18, bodyY + 10, sidebarW, bodyH - 28});
        const float px = c.x + 14 + sidebarW + gap;
        place(preview, {px, bodyY + 8, std::max(0.0f, c.right() - px - 22), bodyH - 46});
        place(hint, {px, c.bottom() - 32, std::max(0.0f, c.right() - px - 22), 22});
    }

    void draw(Painter& p) override {
        const Theme& t = theme();
        // A soft sidebar well, echoing the floating sidebar of the shell.
        const Rect side = sidebar ? sidebar->frame() : Rect{};
        if (side.width > 0) {
            // The iPadOS sidebar well: wide, softly rounded, with a hairline
            // edge rather than a heavy panel border.
            p.fillRoundedRect(side, 20, alpha(t.colors.fill, t.isDark() ? 0.30f : 0.60f));
            p.strokeRoundedRect(side, 20, alpha(t.colors.label, 0.07f), 1);
        }
        paintChildren(p);
    }
};

}  // namespace

int main(int /*argc*/, char** /*argv*/) {
    // In a nested session libwayland can fall back to the host display; a plain
    // DISPLAY with no WAYLAND_DISPLAY is the shell's X11 desktop.
    if (!std::getenv("WAYLAND_DISPLAY") && std::getenv("DISPLAY"))
        setenv("SDL_VIDEODRIVER", "x11", 0);
    // An explicit WM_CLASS so the shell can recognise the gallery and leave the
    // caption (and its window controls) off this sheet.
    setenv("SDL_APP_NAME", "widget-gallery", 1);

    gLiquidGlass = readLiquidGlass();

    App app("widget-gallery", "widget-gallery");
    // A sheet has one size: it is not a document to reopen where it was left,
    // and a restored 900x600 minimum used to make the sidebar and the preview
    // read cramped. The sheet is deliberately wide and short so the preview
    // card keeps its shape instead of looking squeezed between the sidebar and
    // the edge.
    auto& window = app.createWindow({.title = "Widgets",
                                     .width = 1200,
                                     .height = 640,
                                     .minWidth = 1000,
                                     .minHeight = 640});
    // The gallery is a sheet, not a document window: no title, no traffic lights.
    window.setTitleVisible(false);
    window.setTrafficLightsVisible(false);

    auto page = std::make_shared<GalleryPage>();
    auto preview = std::make_shared<PreviewView>();
    preview->windowPosition = [&window] { return window.position(); };
    preview->windowRect = [&window] {
        const Point p = window.position();
        const Size s = window.size();
        return Rect{p.x, p.y, s.width, s.height};
    };
    preview->schedule = [&app](std::function<void()> fn) { app.after(0.016, std::move(fn)); };
    const char* driver = SDL_GetCurrentVideoDriver();
    preview->useGlobalPoll = driver && std::string(driver) == "x11";
    const bool shellHandlesDrag = driver && std::string(driver) == "wayland";
    preview->useShellDrag = shellHandlesDrag;

    auto hint = Label("").font(TextStyle::Subheadline).secondary().textAlign(TextAlign::Center);

    auto title = Label("Widgets").font(TextStyle::Title1).weight(FontWeight::Semibold);
    auto subtitle = Label("Pick a widget, then drag it onto the desktop.")
                        .font(TextStyle::Subheadline)
                        .secondary();
    auto cancel = std::make_shared<CancelView>();
    cancel->onActivate = [&window, &app] {
        window.close();
        app.quit();
    };

    auto header = HStack({VStack({Element(title), Element(subtitle)}).spacing(2), Spacer(),
                          Element(cancel)})
                      .padding(Insets(2, 24));

    auto sidebar = std::make_shared<StackView>(Axis::Vertical);
    sidebar->setSpacing(4);

    std::vector<std::shared_ptr<KindRowView>> rows;
    auto selectKind = std::make_shared<std::function<void(Kind)>>();
    for (const KindInfo& k : kKinds) {
        auto row = std::make_shared<KindRowView>(k, [selectKind, kind = k.kind] {
            if (*selectKind) (*selectKind)(kind);
        });
        rows.push_back(row);
        sidebar->addChild(row);
    }
    *selectKind = [&](Kind kind) {
        for (size_t i = 0; i < rows.size(); ++i)
            rows[i]->setSelected(kKinds[i].kind == kind);
        preview->setKind(kind);
        hint.setText("Drag the " + std::string(infoFor(kind).name) +
                     " onto your desktop to add it.");
    };

    preview->onDrop = [&window, shellHandlesDrag](Kind kind, Point at) {
        // On Wayland the compositor already placed the card from the mailbox.
        if (!shellHandlesDrag)
            writeDropRequest(kind, int(std::lround(at.x)), int(std::lround(at.y)));
        window.close();
    };

    page->header = header.node();
    page->sidebar = sidebar;
    page->preview = preview;
    page->hint = hint.node();
    for (auto& w : {page->header, page->sidebar, page->preview, page->hint})
        page->addChild(w);
    window.setContent(Element(page));

    (*selectKind)(Kind::Clock);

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
