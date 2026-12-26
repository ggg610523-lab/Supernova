// The Apple Watch-style wallpaper picker.
//
// Long-pressing bare desktop (or Ctrl+Alt+W) zooms the desktop back and opens a
// full-screen, horizontally swiped carousel of wallpapers: the current one large
// in the centre with its neighbours peeking in from both sides, exactly the
// gesture watchOS uses for watch faces. A tap applies straight away and the
// sheet fades out onto the new wallpaper.
//
// The class owns only presentation and gesture state. Writing the config file
// and re-baking the compositor texture is applyWallpaper() below, so both the
// X11 and the Wayland manager use one implementation.
#pragma once

#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "liquidglass.h"
#include "motion.h"
#include "theme.h"
#include "util.h"
#include "watchmotion.h"

namespace wm {

class Compositor;
class Text;

class WallpaperSwitcher {
public:
    enum class Press {
        Ignored,       // not this surface
        Handled,       // consumed (button, drag, close)
        OpenedPicker,  // the Add button closed the sheet and spawned the picker
    };

    void init(const std::string& assetDir);
    // Builds the library and decodes/uploads every wallpaper preview at start up,
    // so opening and swiping the switcher never waits on a thumbnail.
    void preload(Compositor& comp);

    // True while the sheet is open OR still animating away. The manager draws it
    // for this whole span and must not treat the desktop as interactive.
    bool active() const { return open_ || openAnim_ > 0.001; }
    // True only while it should own the pointer and keyboard. During the closing
    // animation and while the file picker is up, input belongs elsewhere.
    bool captured() const { return open_ && !closing_; }
    bool waitingForPicker() const { return addPending_; }

    // Builds the library, snaps to the current wallpaper and starts the reveal.
    // `focusPath`, when non-empty and present after the rescan, is selected
    // instead (the file the picker just returned).
    bool open(int screenW, int screenH, const std::string& focusPath = std::string());
    void close();

    // The theme a click/Enter chose (wallpaper, palette mode and accent),
    // handed to the manager exactly once.
    bool takeApply(std::string* path, theme::Mode* mode = nullptr,
                   uint32_t* accent = nullptr);
    // The Add picker wrote a selection; the manager reopens the sheet for it.
    bool takeReopen();

    Press press(int x, int y, unsigned button);
    bool motion(int x, int y);
    bool release(int x, int y);
    bool axis(double delta);
    bool key(int sym);

    // Steps every animation and loads at most one thumbnail. Returns true when
    // something changed and a frame is owed. Safe to call while closed: that is
    // how a picker result is noticed.
    bool tick(double nowMs, Compositor& comp, int screenW, int screenH);

    void draw(Compositor& comp, Text& text, int screenW, int screenH, bool liquidGlass,
              const GlassSettings& glass);

    // ------------------------------------------------------------- testing
    int count() const { return int(shown_.size()); }
    int selected() const { return index_; }

private:
    struct Entry {
        std::string path;
        std::string name;      // theme name, human readable
        bool bundled = false;
        theme::Mode mode = theme::Mode::Dark;
        uint32_t accent = 0x4CC2FF;
        uint32_t palette[3] = {0x0A84FF, 0x5E5CE6, 0x32D74B};
    };
    struct Thumb {
        unsigned int tex = 0;
        int w = 0, h = 0;          // uploaded size
        int fullW = 0, fullH = 0;  // source resolution
        bool loaded = false;
        bool failed = false;
    };
    struct Metrics {
        int cardW = 0, cardH = 0, stride = 0, centerX = 0, centerY = 0;
        float aspect = 1.6f;
    };

    Metrics metricsFor(int screenW, int screenH) const;
    // The rounded, scaled rect for item `i` at the current scroll position.
    Rect cardRect(int i, const Metrics& m) const;
    // Inclusive index range that intersects the screen, with a margin.
    void visibleRange(int screenW, int* first, int* last) const;
    int cardAt(int x, int y, int screenW, int screenH) const;

    void refresh();
    bool addToLibrary(const std::string& path);
    void removeSelected();
    void editSelected();
    void applyIndex(int i);
    void showToast(const std::string& msg, double nowMs);
    bool processPicker();
    void openGallery();
    void loadThumb(Compositor& comp, const std::string& path);
    const Thumb* thumbFor(const std::string& path) const;
    void drawCircleButton(Compositor& comp, const Rect& r, bool hot, bool liquidGlass,
                          const GlassSettings& glass, float alpha);
    void drawPill(Compositor& comp, const Rect& r, bool hot, bool liquidGlass,
                  const GlassSettings& glass, float alpha);
    void drawCloseGlyph(Compositor& comp, const Rect& r, const Color& c, float alpha);
    void drawPlusGlyph(Compositor& comp, const Rect& r, const Color& c, float alpha);
    void drawEditGlyph(Compositor& comp, const Rect& r, const Color& c, float alpha);
    void drawTrash(Compositor& comp, const Rect& r, const Color& c, float alpha);
    void drawCheck(Compositor& comp, const Rect& r, const Color& c, float alpha);

    std::string assetDir_;
    std::string bundledPath_;
    std::string currentPath_;

    std::vector<Entry> entries_;      // deduped library order
    std::vector<int> shown_;          // indices into entries_
    std::unordered_map<std::string, Thumb> thumbs_;

    int index_ = 0;
    double scroll_ = 0.0;
    motion::Spring scrollSpring_;

    bool open_ = false;
    bool closing_ = false;
    double openAnim_ = 0.0;
    WatchMotion openMotion_;

    // Pointer gesture.
    bool dragArmed_ = false;
    bool dragging_ = false;
    int dragStartX_ = 0, dragStartY_ = 0;
    int dragIndex_ = -1;
    double dragStartScroll_ = 0.0;
    double dragVel_ = 0.0;       // items per second, positive = next
    int lastDragX_ = 0;
    double lastDragMs_ = 0.0;
    int pressButton_ = -1;
    int hoverButton_ = -1;       // 0 close, 1 add, 2 edit, 3 trash, 4 set
    int hoverCard_ = -1;

    std::string pendingApply_;
    theme::Mode pendingMode_ = theme::Mode::Dark;
    uint32_t pendingAccent_ = 0x4CC2FF;
    std::string selectPath_;
    bool reopen_ = false;
    bool addPending_ = false;

    // In-sheet gallery opened by Add: thumbnails of wallpapers found in the
    // library, the bundled wallpaper folder and the usual picture folders.
    bool gallery_ = false;
    double galleryAnim_ = 0.0;
    motion::Spring gallerySpring_;
    int galleryScroll_ = 0;
    int galleryMaxScroll_ = 0;
    int hoverGallery_ = -1;
    std::vector<std::string> galleryPaths_;
    std::vector<Rect> galleryRects_;  // draw-time hit rects, indexed like gallery_

    std::string toast_;
    double toastUntil_ = 0.0;
    double lastTick_ = 0.0;

    // Draw-time hit geometry, reused by press so the two can never disagree.
    Rect closeRect_, addRect_, editRect_, trashRect_, setRect_;
    int screenW_ = 1280, screenH_ = 800;
};

// Writes the chosen wallpaper to the shell's config and re-bakes the compositor
// in place. Non-PNG images are cached as PNG first, because the compositor's
// wallpaper path only inflates PNG.
bool applyWallpaper(Compositor& comp, const std::string& path, std::string* error);

}  // namespace wm
