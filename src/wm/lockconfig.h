// HyperOS-inspired lock screen configuration, shared by the X11 and Wayland
// shells. Everything the customization studio edits lives in this struct and is
// stored as a simple key=value file in the shell's config directory
// ($XDG_CONFIG_HOME/win11wm/lockscreen, else ~/.config/win11wm/lockscreen).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wm {

enum class LockClockStyle { Hyper, Minimal, Vertical, Editorial, Classic };
enum class LockFontFace { Sans, Serif, Mono };
enum class LockGradientStyle { Off, Vignette, Sunset, Ocean, Aurora };
enum class LockWidgetKind { Weather, Battery, Date, Calendar, Music, System, Text };

struct LockWidget {
    LockWidgetKind kind = LockWidgetKind::Weather;
    float x = 0.08f, y = 0.55f;  // top-left, fraction of the screen
    float w = 0.26f, h = 0.11f;  // size, fraction of the screen
};

struct LockConfig {
    // ---- wallpaper ----
    std::string wallpaper;       // empty: follow the session wallpaper
    float blur = 0.0f;           // 0..1
    float dim = 0.12f;           // 0..1
    int gradient = int(LockGradientStyle::Vignette);
    float gradientStrength = 0.32f;  // 0..1
    float zoom = 1.0f;           // 1..2
    float panX = 0.0f, panY = 0.0f;  // -1..1
    bool slideshow = false;
    int slideshowSeconds = 60;

    // ---- clock ----
    int clockStyle = int(LockClockStyle::Hyper);
    float clockSize = 1.0f;      // 0.6..1.6
    int clockWeight = 2;         // 0 Regular, 1 Medium, 2 Bold
    uint32_t clockColor = 0xFFFFFF;
    float clockX = 0.5f, clockY = 0.26f;  // centre anchor, fraction of the screen
    bool use24h = true;
    int dateFormat = 0;
    int fontFace = int(LockFontFace::Sans);

    // ---- depth effect ----
    bool depthEffect = false;
    float depthIntensity = 0.55f;
    float parallax = 0.45f;
    bool foregroundMask = true;

    // ---- effects / motion ----
    bool glass = true;
    float glassOpacity = 0.32f;
    bool entranceAnim = true;
    bool autoColor = true;
    uint32_t accentColor = 0x4CC2FF;  // used when autoColor is off, else extracted
    std::string extractedAccent;
    uint32_t extracted = 0x4CC2FF;

    // ---- widgets ----
    std::vector<LockWidget> widgets;
    std::string customText = "Stay curious.";
};

LockConfig defaultLockConfig();

// Load/save. A missing or broken file returns the defaults; save is atomic and
// failure is never fatal (the session simply does not remember the settings).
LockConfig loadLockConfig();
bool saveLockConfig(const LockConfig& cfg);

// Wallpapers available to the lock screen: the session wallpaper, the bundled
// photo, the lock wallpaper library and anything in the wallpaper directory.
// Paths are absolute and deduplicated; the first entry is the bundled image when
// it exists.
std::vector<std::string> lockWallpaperLibrary(const std::string& assetDir);

// The image the lock screen should draw for `cfg`: cfg.wallpaper when set and
// readable, else the session wallpaper, else the bundled wallpaper.
std::string resolveLockWallpaper(const LockConfig& cfg, const std::string& assetDir);

// Dominant, slightly saturated colour of an image (0xRRGGBB). Falls back to the
// shell accent when the image cannot be decoded.
// Dominant, slightly saturated colour of an image (0xRRGGBB). Falls back to the
// shell accent when the image cannot be decoded.
uint32_t extractAccentColor(const std::string& path);
// The same extraction over already-decoded, tightly packed RGBA8 pixels.
uint32_t extractAccentColorPixels(const unsigned char* rgba, int w, int h);

const char* lockClockStyleName(int style);
const char* lockFontFaceName(int face);
const char* lockGradientName(int style);
const char* lockWidgetKindName(LockWidgetKind kind);

}  // namespace wm
