// Everything the shell paints. All of it is expressed in screen pixels and
// handed to the compositor's shader as rects, so the same code produces the
// rounded corners, the Mica captions and the acrylic surfaces.
#include <manager.h>

#include <ctime>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "i18n.h"
#include "theme.h"
#include "watchmotion.h"

#ifdef WIN11WM_WAYLAND
// The window geometry a client declares lives on its xdg_surface; only the
// Wayland build has one.
#include "wlr.h"
#endif

namespace wm {

namespace metrics {
// The one piece of shell geometry the user sets; Manager::updateTaskbarResize
// moves it while the bar's edge is being dragged.
int taskbarH = kTaskbarDefaultH;
}  // namespace metrics

// Layers render() can skip, for WIN11WM_LAYERS profiling. Each bit masks one
// stage of the paint order so a headless run can attribute frame cost.
enum : unsigned {
    kLayWallpaper = 1u << 0,  // wallpaper, desktop icons, widgets
    kLayClients = 1u << 1,    // managed client windows + launch placeholders
    kLaySnap = 1u << 2,       // snap preview
    kLayTaskbar = 1u << 3,    // taskbar
    kLayStart = 1u << 4,      // Start menu
    kLayTaskView = 1u << 5,   // task view
    kLayAltTab = 1u << 6,     // Alt-Tab switcher
    kLayContext = 1u << 7,    // context menu
    kLayTablet = 1u << 8,     // tablet chrome / switcher / splash
    kLayCC = 1u << 9,         // Control Centre
    kLayDialogs = 1u << 10,   // rename + confirm dialogs
    kLayAll = 0x7FFu,
};

namespace {

// Trim `s` with an ellipsis so it fits in `maxW` pixels.
std::string ellipsize(Text& text, const std::string& s, int px, int maxW) {
    if (maxW <= 0) return std::string();
    if (text.measure(s, px) <= maxW) return s;
    std::string out = s;
    while (!out.empty() && text.measure(out + "\u2026", px) > maxW) {
        out.resize(out.size() - 1);
        // Never split a multi-byte sequence.
        while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) {
            out.resize(out.size() - 1);
        }
    }
    return out + "\u2026";
}

// Desktop labels wrap to two lines like Windows 11 instead of chopping a long
// app or folder name after the first few characters. If a single word is wider
// than the cell, only that line is ellipsized.
std::vector<std::string> wrapTwoLines(Text& text, const std::string& s, int px, int maxW) {
    if (s.empty() || maxW <= 0) return {};
    if (text.measure(s, px) <= maxW) return {s};

    size_t best = std::string::npos;
    int bestBalance = 0x7fffffff;
    for (size_t i = 1; i < s.size(); ++i) {
        if (s[i] != ' ' && s[i] != '-' && s[i] != '_') continue;
        std::string a = s.substr(0, i);
        std::string b = s.substr(i + 1);
        while (!b.empty() && b.front() == ' ') b.erase(b.begin());
        if (a.empty() || b.empty()) continue;
        const int wa = text.measure(a, px);
        const int wb = text.measure(b, px);
        if (wa > maxW || wb > maxW) continue;
        const int balance = std::abs(wa - wb);
        if (balance < bestBalance) {
            bestBalance = balance;
            best = i;
        }
    }
    if (best != std::string::npos) {
        std::string b = s.substr(best + 1);
        while (!b.empty() && b.front() == ' ') b.erase(b.begin());
        return {s.substr(0, best), b};
    }

    std::string first;
    size_t cut = 0;
    for (size_t i = 0; i < s.size();) {
        size_t j = i + size_t(std::max(1, utf8Len(static_cast<unsigned char>(s[i]))));
        if (j > s.size()) j = s.size();
        const std::string candidate = s.substr(0, j);
        if (text.measure(candidate, px) > maxW) break;
        first = candidate;
        cut = j;
        i = j;
    }
    if (first.empty()) return {ellipsize(text, s, px, maxW)};
    std::string rest = s.substr(cut);
    while (!rest.empty() && rest.front() == ' ') rest.erase(rest.begin());
    if (rest.empty()) return {first};
    return {first, ellipsize(text, rest, px, maxW)};
}

Color tileTint(const std::string& name) {
    size_t h = 5381;
    for (unsigned char ch : name) h = h * 33 + ch;
    return theme::kTileTints[h % 6];
}

}  // namespace

// --preload-assets: decode the launcher art now instead of letting the first
// surface that shows each icon pay for it. The sizes are the ones this screen's
// layouts will actually ask for, mapped to the surface that asks:
//
//   Launchpad / Start    every launcher, the biggest first-paint bill
//   desktop + tablet grid  every launcher again, at the cell size
//   taskbar              pinned, recent and already-running apps
//   ring menu            recents, plus the small file rows
//
// IconStore rounds each size up to its own bucket and ignores duplicates, so
// layouts that land on the same rung cost one decode, not one per surface.
void Manager::preloadAssets() {
    const double startMs = nowMs();
    icons.warmIndexes();

    // The Launchpad's icon edge, computed exactly as layoutStartMenu() does.
    const int cellW = std::max(1, screenW * 90 / 100 / metrics::kLaunchCols);
    const int launchPx = std::clamp(std::min(cellW - 32, screenH / 8),
                                    metrics::kLaunchIconMin, metrics::kLaunchIcon);
    const int gridPx = metrics::homeIconEdge(screenW, screenH);
    const int taskPx = metrics::taskIconSize();
    // The dock's peak growth (Plank's 0.28), so a magnified bar icon is warm too.
    const int taskZoomPx = int(std::lround(double(taskPx) * 1.28));

    std::vector<IconStore::IconRequest> launchers;
    launchers.reserve(apps.size());
    for (const AppEntry& a : apps) launchers.push_back({a.icon, a.wmClass});
    size_t decoded = icons.preload(launchers, {launchPx, gridPx}, IconTheme::Hatter);

    std::vector<IconStore::IconRequest> bar;
    for (const AppEntry& a : pinned) bar.push_back({a.icon, a.wmClass});
    for (const AppEntry& a : recents) bar.push_back({a.icon, a.wmClass});
    for (auto& cp : clients) bar.push_back({cp->appName, cp->appName});
    decoded += icons.preload(bar, {taskPx, taskZoomPx, metrics::kRingIcon, 16},
                             IconTheme::Hatter);

    std::vector<IconStore::IconRequest> files;
    for (const RecentFile& f : recentFiles) files.push_back({f.icon, std::string()});
    for (const DesktopItem& d : desktopItems) files.push_back({d.icon, std::string()});
    // The drawn fallback for an entry with no Icon= (or one that resolves to
    // nothing), so the first cold desktop still lands on a warm texture.
    files.push_back({"folder", std::string()});
    files.push_back({"text-plain", std::string()});
    decoded += icons.preload(files, {gridPx, 22}, IconTheme::Hatter);

    log("preload: %zu launcher, %zu taskbar and %zu file icon source(s), %zu texture(s) "
        "(%zu from the icon cache, %zu written) in %.0f ms",
        launchers.size(), bar.size(), files.size(), decoded, icons.diskHits(),
        icons.diskWrites(), nowMs() - startMs);
}

void Manager::render() {
    layoutTaskbar();
    if (startOpen) layoutStartMenu();

    comp.beginFrame();
    // The first frame is the one point in both builds where the GL context is
    // guaranteed to be current before anything is drawn, so the opt-in asset
    // preload is serviced here.
    if (preloadPending) {
        preloadPending = false;
        preloadAssets();
    }
    if (!ccPreloaded) {
        ccPreloaded = true;
        preloadControlCenter(comp, text);
    }
    // Benchmark hook (WIN11WM_LAYERS): a bitmask that skips whole layers, so a
    // headless run can attribute GPU time to a specific part of the shell.
    // Unset in normal use, where every layer is drawn.
    unsigned layers = ~0u;
    if (const char* v = std::getenv("WIN11WM_LAYERS")) layers = std::strtoul(v, nullptr, 0);
    const auto on = [&](unsigned bit) { return (layers & bit) != 0; };

    if (on(kLayWallpaper)) drawDesktop();

    // Bottom to top, exactly like the X stacking order, so the focused window
    // is painted last (and therefore on top).
    for (auto& cp : clients) {
        if (!on(kLayClients)) break;
        Client* c = cp.get();
        if (!c->mapped || c->unredirected) continue;
        // The preloaded lockscreen sidebar is only ever painted above the lock
        // surface while the studio is open.
        if (c == lockscreenSidebar()) continue;
        // A minimising window stays on screen (warping into its taskbar icon)
        // until the magic-lamp animation has fully played, then it is unmapped
        // and skipped from here on.
        if (c->minimized && c->minFade >= 1.0) continue;
        // Re-binding the pixmap here (rather than per motion event) keeps a
        // resize down to one pixmap per frame.
        if (c->pixW <= 0 || !c->tex.valid()) ensurePixmap(c);
        drawClientSprite(c);
    }

    // Windows that closed themselves: the snapshot fades out over the same
    // Fluent timeline the shell's own closes use.
    if (on(kLayClients)) {
        for (const ClosingGhost& g : closingGhosts) {
            const double p = clamp01((nowMs() - g.start) / double(std::max(1, g.ms)));
            if (p >= 1.0) continue;
            // Ease-out cubic and a shrink toward the centre, the way macOS
            // dismisses a window; the fade rides the same curve. The widget
            // gallery is a sheet, so it instead drops away from the desktop
            // with an accelerating slide -- no centre shrink, its full width
            // held to the end -- which is a different gesture from an app
            // window closing.
            const double e = easeOutCubic(p);
            WindowSprite s;
            s.tex = g.tex;
            if (g.sheet) {
                const double drop = g.frame.h * 0.14 * p * p;
                s.frame = Rect{g.frame.x, int(std::lround(g.frame.y + drop)),
                               g.frame.w, g.frame.h};
                s.radius = g.ownChrome ? 0.f : float(metrics::kRadius);
                s.opacity = g.from * float(1.0 - p * p);
                s.shadowScale = g.ownChrome ? 0.f : 0.35f;
                s.borderScale = g.ownChrome ? 0.f : 1.f;
            } else {
                const double sw = g.frame.w * (1.0 - 0.10 * e);
                const double sh = g.frame.h * (1.0 - 0.10 * e);
                s.frame = Rect{int(std::lround(g.frame.x + (g.frame.w - sw) / 2)),
                               int(std::lround(g.frame.y + (g.frame.h - sh) / 2)),
                               int(std::lround(sw)), int(std::lround(sh))};
                s.radius = g.ownChrome ? 0.f : float(metrics::kRadius);
                s.opacity = g.from * float(1.0 - e);
                s.shadowScale = g.ownChrome ? 0.f : 0.5f;
                s.borderScale = g.ownChrome ? 0.f : 1.f;
            }
            comp.drawWindow(s);
        }
    }

    if (on(kLayClients)) drawLaunches();

#ifdef WIN11WM_WAYLAND
    // Menus and tooltips hang off a client but paint outside its frame and
    // above every other normal window. Only the Wayland build tracks them as
    // child surfaces; on X11 a menu is an override-redirect window and is
    // composited as a client of its own.
    if (on(kLayClients)) {
        for (auto& cp : clients) drawClientPopups(cp.get());
    }
    // A client drag-and-drop image follows the cursor above the windows.
    if (on(kLayClients)) drawDragIcon();
#endif

    if (on(kLaySnap)) drawSnapPreview();
    if (on(kLayTaskbar) && tabletAnim < 0.999) drawTaskbar();
    if (on(kLayStart) && (startOpen || startAnim > 0.0)) drawStartMenu();
    // A tile carried out of the closed Launchpad stays on top of the desktop as
    // a floating ghost until it is dropped on the taskbar or the desktop.
    if (on(kLayStart) && launchDragMoving && !startOpen) drawLaunchDragGhost();
    if (on(kLayTaskView) && (taskViewOpen || taskViewAnim > 0.0)) drawTaskView();
    if (on(kLayAltTab) && (altTabOpen || altTabAnim > 0.0)) drawAltTab();
    if (on(kLayContext) && (contextOpen || contextAnim > 0.0)) drawContextMenu();
    // The iOS app switcher (swipe up and hold on the home bar) sits under the
    // status bar and the home indicator.
    if (on(kLayTablet) && (tabletSwitcher || tabletSwitcherAnim > 0.0))
        drawTabletSwitcher();
    // The tablet status bar and home indicator float above an open app, the way
    // iOS keeps them over the app that is running.
    if (on(kLayTablet) && tabletAnim > 0.001) drawTabletChrome();
    const bool locked = lockScreen && lockScreen->active();
    // While the lock surface is up it is painted last and owns the screen, so
    // Control Centre is drawn after it instead of here (see below). Either way
    // it is the real panel; only the stacking changes.
    if (on(kLayCC) && (ccOpen || ccAnim > 0.0) && !locked) drawControlCenter();
    // Settings is a shell-owned modal: above Control Centre, below the desktop's
    // delete/rename dialogs and the mode-transition splash.
    if (on(kLayCC) && (settingsOpen || settingsAnim > 0.0)) drawSettings();
    // The desktop's own dialogs are the last word on the screen while they are up,
    // so nothing behind them reads as actionable.
    if (on(kLayDialogs)) {
        drawDesktopRename();
        drawConfirmDelete();
    }
    // The mode transition splash owns the whole screen, so it is painted last.
    if (on(kLayTablet) && modeSwitching) drawTabletSplash();
    // iOS banners float over every shell surface; the lock screen is the one
    // thing that still outranks them.
    drawNotifications();
    // The login/lock surface is the final authority: nothing behind it is
    // actionable, and the same layout serves desktop and tablet.
    if (locked) {
        lockScreen->draw(comp, text, icons, screenW, screenH, tabletAnim > 0.5,
                         liquidGlass, glass);
        // iOS keeps Control Centre reachable from the lock screen, so its panel
        // is the one shell surface allowed to sit above the lock layout.
        if (on(kLayCC) && (ccOpen || ccAnim > 0.0)) drawControlCenter();
        // The Mayonnaise lockscreen sidebar is the one client window allowed
        // above the lock surface while the user is customizing it. It slides in
        // from the right on the same spring as the preview card.
        if (Client* sidebar = lockscreenSidebar()) {
            if (sidebar->mapped && !sidebar->minimized && lockScreen &&
                lockScreen->studioVisible()) {
                const Rect saved = sidebar->drawFrame;
                const float slide = watchPanelSlide(lockScreen->studioSidebarProgress(),
                                                    float(saved.w));
                sidebar->drawFrame.x += int(std::lround(slide));
                drawClientSprite(sidebar);
                sidebar->drawFrame = saved;
            }
        }
    }
    // The Apple Watch-style wallpaper switcher sits above both the desktop and
    // the lock surface when it was opened from the clock layer.
    if (wallpaperSwitcher.active())
        wallpaperSwitcher.draw(comp, text, screenW, screenH, liquidGlass, glass);
    if (opts->stats) drawStats();
}

// The desktop grid lays out top-to-bottom and then starts a new column to the
// right, which is the order Windows fills its desktop in.
void Manager::layoutDesktopIcons() {
    if (std::getenv("WIN11WM_DEBUG_GRID"))
        log("grid: %zu item(s), %zu widget(s)", desktopItems.size(), widgets.size());
    desktopIconRects.assign(desktopItems.size(), Rect{});
    // Match the tablet home screen's icon edge and cell proportions, so an app
    // does not change size when the same desktop is shown in tablet mode. The
    // cell is only as wide as the icon plus its label: an oversized cell is what
    // left a wide dead gutter between columns while the rows sat close together.
    const int edge = metrics::homeIconEdge(screenW, screenH);
    const int cellW = edge + 48, cellH = edge + 32;
    const int gapX = 10, gapY = 10;
    const int marginX = 12, marginY = 8;
    const int usableH = screenH - metrics::taskbarH - marginY;
    const int rows = std::max(1, (usableH + gapY) / (cellH + gapY));
    const auto cellAt = [&](int n) {
        const int col = n / rows, row = n % rows;
        return Rect{marginX + col * (cellW + gapX), marginY + row * (cellH + gapY), cellW, cellH};
    };
    // Icons the user dragged by hand keep the cell they were dropped in. They are
    // resolved first so the automatic grid below can step over them, the same way
    // it already steps over the widgets.
    const int maxX = std::max(0, screenW - cellW);
    const int maxY = std::max(0, screenH - metrics::taskbarH - cellH);
    std::vector<Rect> placed;
    std::vector<bool> isPlaced(desktopItems.size(), false);
    // A cell is in the way when a widget sits on it or another hand-placed icon
    // already claimed it. The same test the automatic grid below makes, split out
    // so a hand-placed icon that lands on top of one can look for a free cell.
    const auto cellBlocked = [&](const Rect& cell, bool ignoreWidgets) {
        if (!ignoreWidgets)
            for (const Widget& w : widgets)
                if (cell.inflated(8).intersects(w.rect)) return true;
        for (const Rect& p : placed)
            if (cell.inflated(4).intersects(p)) return true;
        return false;
    };
    // The grid slot nearest a point, so a nudged icon starts its search where the
    // user dropped it rather than back in the top-left corner.
    const int maxCol = std::max(0, (std::max(0, screenW - marginX) - cellW + gapX) / (cellW + gapX));
    const int totalCells = std::max(1, (maxCol + 1) * rows);
    const auto cellIndexNear = [&](int px, int py) {
        const int col = std::clamp((px - marginX + (cellW + gapX) / 2) / (cellW + gapX), 0, maxCol);
        const int row = std::clamp((py - marginY + (cellH + gapY) / 2) / (cellH + gapY), 0, rows - 1);
        return col * rows + row;
    };
    for (size_t i = 0; i < desktopItems.size(); ++i) {
        const auto it = desktopIconPlacement.find(desktopItems[i].path);
        if (it == desktopIconPlacement.end()) continue;
        // Clamp, so a spot saved for a different screen or taskbar height still
        // lands on screen rather than off in the margin.
        const int px = std::clamp(it->second.x, 0, maxX);
        const int py = std::clamp(it->second.y, 0, maxY);
        // Snap every hand-placed icon to the grid cell nearest its saved spot,
        // so all desktop items live on the same organized grid instead of
        // floating at arbitrary pixel offsets.
        Rect cell = cellAt(cellIndexNear(px, py));
        // The icon being dragged right now ignores widgets in its own cell: the
        // widgets move aside for it instead (see updateDesktopIconDrag()).
        const bool draggingThis = desktopIconDragging && int(i) == dragDesktopIcon;
        // With no-overlap on, a hand-placed icon that a widget (or another
        // hand-placed icon) has since moved over is nudged to the nearest free
        // slot instead of sitting under it. The saved spot is untouched, so
        // clearing the obstruction later brings the icon straight back.
        if (desktopNoOverlap && cellBlocked(cell, draggingThis)) {
            const int base = cellIndexNear(px, py);
            int chosen = -1;
            for (int d = 0; d < 4096 && chosen < 0; ++d) {
                for (const int sign : {1, -1}) {
                    const int n = base + sign * d;
                    if (n < 0) continue;
                    const Rect cand = cellAt(n);
                    if (cand.x > maxX || cand.y > maxY) continue;
                    if (!cellBlocked(cand, draggingThis)) {
                        chosen = n;
                        break;
                    }
                }
            }
            if (chosen >= 0) cell = cellAt(chosen);
        }
        desktopIconRects[i] = cell;
        placed.push_back(cell);
        isPlaced[i] = true;
    }
    // Walk the same top-to-bottom, left-to-right order, but step over any cell a
    // widget or a hand-placed icon occupies so the two never stack. Each icon
    // starts the scan at its own slot rather than after the previous icon's, which
    // is what keeps the rest of the grid still: dragging one icon away frees its
    // slot without tugging every icon behind it across the desktop.
    std::vector<bool> cellUsed(size_t(totalCells), false);
    for (size_t i = 0; i < desktopItems.size(); ++i) {
        if (isPlaced[i]) continue;
        const int start = int(i) % totalCells;
        int chosen = -1;
        for (int step = 0; step < totalCells; ++step) {
            const int n = (start + step) % totalCells;
            const Rect cell = cellAt(n);
            bool blocked = cellUsed[size_t(n)];
            if (!blocked)
                for (const Widget& w : widgets)
                    if (cell.inflated(8).intersects(w.rect)) {
                        blocked = true;
                        break;
                    }
            if (!blocked)
                for (const Rect& p : placed)
                    if (cell.inflated(4).intersects(p)) {
                        blocked = true;
                        break;
                    }
            if (!blocked) {
                chosen = n;
                cellUsed[size_t(n)] = true;
                break;
            }
        }
        desktopIconRects[i] = cellAt(chosen >= 0 ? chosen : start);
    }
    // Keep the *shown* cells in step with the targets we just computed. Icons
    // that already existed keep their current on-screen position (they are eased
    // across by animateDesktopIconReflow()); a brand new entry -- only possible
    // when the Desktop directory changes -- starts at its target so it does not
    // fly in from the origin.
    if (desktopIconDraw.size() != desktopIconRects.size()) {
        const size_t keep = std::min(desktopIconDraw.size(), desktopIconRects.size());
        desktopIconDraw.resize(desktopIconRects.size());
        for (size_t i = keep; i < desktopIconDraw.size(); ++i)
            desktopIconDraw[i] = desktopIconRects[i];
    }
    // Ellipsizing is a binary-search-ish sequence of FreeType measurements, so
    // do it only when the names or the cell width change -- not on every layout
    // pass while a widget is being dragged.
    std::string labelKey = std::to_string(cellW);
    for (const DesktopItem& item : desktopItems) {
        labelKey.push_back('\x1f');
        labelKey += item.name;
    }
    if (labelKey != desktopIconLabelKey) {
        desktopIconLabelKey = std::move(labelKey);
        desktopIconLabels.resize(desktopIconRects.size());
        for (size_t i = 0; i < desktopIconRects.size() && i < desktopItems.size(); ++i)
            desktopIconLabels[i] = ellipsize(text, desktopItems[i].name, 12,
                                             desktopIconRects[i].w - 8);
    } else {
        desktopIconLabels.resize(desktopIconRects.size());
    }
}

// Every frame, spring each icon's shown cell toward the cell the grid wants it
// in. A spring rather than an exponential ease: icons settle with a hint of
// overshoot, retargeting mid-flight keeps the velocity they already had (so
// fast drags and widget reflows never stutter), and the grabbed icon is pinned
// exactly under the pointer. The whole system is critically-ish damped (~0.3 s)
// so it reads as motion without ever staying in the way.
void Manager::animateDesktopIconReflow(double dtMs) {
    if (desktopIconDraw.size() != desktopIconRects.size()) layoutDesktopIcons();
    const size_t n = desktopItems.size();

    // Keep the springs the same length as the item list -- matching either way,
    // so an entry appearing does not fly in from the origin and one disappearing
    // does not leave a stale spring to inherit later.
    if (desktopIconPos.size() != n) {
        const size_t keep = std::min(desktopIconPos.size(), n);
        desktopIconPos.resize(n);
        for (size_t i = keep; i < n; ++i) {
            const Rect& c = i < desktopIconDraw.size() ? desktopIconDraw[i] : desktopIconRects[i];
            desktopIconPos[i].reset(motion::Vec2{double(c.x), double(c.y)});
        }
    }

    const double dt = std::clamp(dtMs, 0.0, 100.0) / 1000.0;
    // A touch under critical (zeta < 1) is what gives the settle its life; the
    // frequency is close to the window geometry springs so the whole shell moves
    // to one rhythm.
    for (size_t i = 0; i < n && i < desktopIconRects.size(); ++i) {
        motion::Spring2& sp = desktopIconPos[i];
        // A playful profile: the dragged icon's neighbours part with a small
        // overshoot and every icon keeps its momentum when the target moves.
        sp.configure(3.0, motion::kPlayful.zeta);
        const Rect target = desktopIconRects[i];
        const motion::Vec2 tgt{double(target.x), double(target.y)};
        if (int(i) == dragDesktopIcon && desktopIconDragging) {
            // Held against the pointer: no lag, no spring, no velocity.
            sp.setValue(tgt);
            sp.setVelocity(motion::Vec2{});
        } else {
            sp.step(tgt, dt);
            // A spring settles asymptotically; snap the last fraction of a pixel
            // so the glide always terminates and never repaints forever.
            if (sp.settled(tgt, 0.4)) {
                sp.setValue(tgt);
                sp.setVelocity(motion::Vec2{});
            }
        }
        if (i >= desktopIconDraw.size()) continue;
        const motion::Vec2 v = sp.value();
        const Rect next{int(std::lround(v.x)), int(std::lround(v.y)), target.w, target.h};
        Rect& cur = desktopIconDraw[i];
        if (cur != next) {
            cur = next;
            dirty = true;
        }
    }

    // The lift: the carried icon rises quickly and sinks back a touch slower, so
    // grabbing and dropping both read on screen.
    desktopIconLift.setFrequency(4.2);
    desktopIconLift.zeta = 0.72;
    const double want = (dragDesktopIcon >= 0 && desktopIconDragging) ? 1.0 : 0.0;
    const bool moving = !desktopIconLift.settled(want, 1e-3);
    desktopIconLift.step(want, dt);
    if (moving) dirty = true;
}

// The same spring system the desktop icons use, applied to the Launchpad's page.
// Each tile eases from where it visibly is to the slot the grid wants it in
// (configure: same 3.0 Hz, playful overshoot), so a reorder drag makes the rest
// of the page part around the carried tile exactly as the desktop parts around a
// dragged icon, and release settles it back with that same springy life. The
// springs are per appRects slot of the current page: when the page or the
// filtered list changes under them -- a page turn, a typed search -- they are
// re-synced straight to their targets so nothing coasts in from an old page.
void Manager::animateLaunchTileReflow(double dtMs) {
    const size_t n = appRects.size();
    if (launchTilePage != startPage || launchTileTotal != appFiltered.size()) {
        launchTilePage = startPage;
        launchTileTotal = appFiltered.size();
        launchTilePos.resize(n);
        launchTileDraw.resize(n);
        for (size_t i = 0; i < n; ++i) {
            const Rect& c = appRects[i];
            launchTilePos[i].reset(motion::Vec2{double(c.x), double(c.y)});
            launchTileDraw[i] = c;
        }
    } else if (launchTilePos.size() != n || launchTileDraw.size() != n) {
        // A slot list change within the same page keeps the existing springs,
        // matching either way, so an entry appearing does not fly in from the
        // origin and one disappearing does not leave a stale spring to inherit.
        const size_t keep = std::min(std::min(launchTilePos.size(), launchTileDraw.size()), n);
        launchTilePos.resize(n);
        launchTileDraw.resize(n);
        for (size_t i = keep; i < n; ++i) {
            const Rect& c = appRects[i];
            launchTilePos[i].reset(motion::Vec2{double(c.x), double(c.y)});
            launchTileDraw[i] = c;
        }
    }

    const double dt = std::clamp(dtMs, 0.0, 100.0) / 1000.0;
    for (size_t i = 0; i < n; ++i) {
        motion::Spring2& sp = launchTilePos[i];
        sp.configure(3.0, motion::kPlayful.zeta);
        const Rect target = appRects[i];
        const motion::Vec2 tgt{double(target.x), double(target.y)};
        // The carried tile is pinned exactly under the pointer, like the desktop
        // icon in hand: no lag, no spring, no velocity.
        if (launchDragMoving && int(i) == launchDragTile) {
            sp.setValue(motion::Vec2{double(launchDragPosX), double(launchDragPosY)});
            sp.setVelocity(motion::Vec2{});
        } else {
            sp.step(tgt, dt);
            if (sp.settled(tgt, 0.4)) {
                sp.setValue(tgt);
                sp.setVelocity(motion::Vec2{});
            }
        }
        const motion::Vec2 v = sp.value();
        const Rect next{int(std::lround(v.x)), int(std::lround(v.y)), target.w, target.h};
        Rect& cur = launchTileDraw[i];
        if (cur != next) {
            cur = next;
            dirty = true;
        }
    }

    // The lift: the carried tile rises quickly and sinks back a touch slower, so
    // grabbing and dropping both read on screen -- the desktop icon's lift.
    launchTileLift.setFrequency(4.2);
    launchTileLift.zeta = 0.72;
    const double want = launchDragMoving ? 1.0 : 0.0;
    const bool liftMoving = !launchTileLift.settled(want, 1e-3);
    launchTileLift.step(want, dt);
    if (liftMoving) dirty = true;
}


// a .desktop launcher. A click selects, a double click opens (input.cpp).
// Everything sitting on the user's Desktop folder: a folder, a dropped file or
void Manager::drawDesktopIcons() {
    if (desktopIconRects.size() != desktopItems.size() ||
        desktopIconDraw.size() != desktopItems.size())
        layoutDesktopIcons();
    const double lift = std::clamp(desktopIconLift.value, 0.0, 1.4);
    const bool drawImages = std::getenv("WIN11WM_NO_ICON_IMAGES") == nullptr;
    const bool drawLabels = std::getenv("WIN11WM_NO_ICON_LABELS") == nullptr;
    int labelLimit = -1;
    if (const char* v = std::getenv("WIN11WM_ICON_LABELS_N")) labelLimit = std::atoi(v);
    int labelsDrawn = 0;

    // All desktop labels share one atlas texture. Without this each label costs
    // two texture binds (shadow + text), and on the GLES2 Wayland renderer those
    // per-texture flushes were the largest single frame-time cost. The strings
    // themselves are cached by layoutDesktopIcons(), not measured here.
    const TextAtlas* labelAtlas =
        drawLabels ? &text.getAtlas(desktopIconLabels, 12, Weight::Regular) : nullptr;

    const auto drawOne = [&](size_t i, bool lifted) {
        const DesktopItem& item = desktopItems[i];
        // Draw the eased cell, not the target: this is what makes the icons
        // glide while a widget or a carried icon reflows the grid.
        const Rect cell = desktopIconDraw[i];
        const bool selected = std::find(selectedDesktopIcons.begin(), selectedDesktopIcons.end(),
                                        int(i)) != selectedDesktopIcons.end();
        const bool hovered = int(i) == hoverDesktopIcon;
        // The lift only applies to the icon in hand.
        const double lg = lifted ? lift : 0.0;
        // Hover and selection share one eased amount, so the highlight fades in
        // and, when the selection moves on, cross-fades to the next icon.
        const double hl = i < desktopIconHover.size() ? desktopIconHover[i] : 0.0;
        // A grabbed icon swells slightly and casts a soft shadow, so it reads as
        // being held above the desktop rather than painted on it. A handful of
        // rounded layers with a quadratic falloff stands in for a real blur, the
        // same trick the taskbar uses for its soft top edge.
        const int edge = metrics::homeIconEdge(screenW, screenH);
        const int grow = int(std::lround(double(edge) * 0.10 * lg));
        const Rect icon{cell.x + (cell.w - (edge + grow)) / 2, cell.y - grow / 2,
                        edge + grow, edge + grow};
        if (lg > 0.001) {
            constexpr int kLayers = 5;
            for (int s = kLayers; s >= 1; --s) {
                const float t = float(s) / float(kLayers);
                const float a = float(0.34 * lg) * (1.0f - t) * (1.0f - t);
                const int spread = int(std::lround(2.0 + 8.0 * t));
                comp.drawRect(Rect{icon.x - spread, icon.y - spread + int(std::lround(4.0 * lg)),
                                   icon.w + 2 * spread, icon.h + 2 * spread},
                              10.f + float(spread), theme::kShadow, a);
            }
        }
        if (hl > 0.001) {
            const Color fill =
                selected ? Color{theme::kAccent.r, theme::kAccent.g, theme::kAccent.b, 0.30f}
                         : theme::kItemHover;
            comp.drawRect(Rect{cell.x + 2, cell.y + 2, cell.w - 4, cell.h - 4}, 6.f, fill,
                          float(hl));
        }
        // The item's own icon first, then a generic one, then a letter tile.
        const float iconRadius = float(edge) * metrics::kTabletIconRadius;
        if (drawImages) {
            const char* fallback = item.isDir ? "folder" : "text-plain";
            if (!drawAppIcon(icon, item.icon, std::string(), iconRadius, 1.0f) &&
                !drawAppIcon(icon, fallback, std::string(), iconRadius, 1.0f)) {
                drawAppTile(icon, item.name, iconRadius, tileTint(item.name), hovered);
            }
        }
    };

    const auto drawLabel = [&](size_t i, bool lifted) {
        if (!drawLabels || !labelAtlas || !labelAtlas->tex.tex) return;
        if (labelLimit >= 0 && labelsDrawn >= labelLimit) return;
        ++labelsDrawn;
        if (i >= labelAtlas->entries.size()) return;
        const TextAtlasEntry& e = labelAtlas->entries[i];
        if (e.w <= 0 || e.h <= 0) return;
        const Rect cell = desktopIconDraw[i];
        const double lg = lifted ? lift : 0.0;
        const int edge = metrics::homeIconEdge(screenW, screenH);
        const int grow = int(std::lround(double(edge) * 0.10 * lg));
        const int iconBottom = cell.y - grow / 2 + edge + grow;
        const int lx = cell.x + (cell.w - e.w) / 2;
        const int ly = iconBottom + 6;
        // The same 12px label and one-pixel shadow the tablet home screen uses,
        // so labels read at the same weight in both modes.
        comp.drawTexUV(labelAtlas->tex.tex, Rect{lx, ly + 1, e.w, e.h}, e.u0, e.v0, e.u1,
                       e.v1, 0.f, Color{0.f, 0.f, 0.f, 0.72f}, 1.0f, false, true);
        comp.drawTexUV(labelAtlas->tex.tex, Rect{lx, ly, e.w, e.h}, e.u0, e.v0, e.u1, e.v1,
                       0.f, theme::kDesktopLabel, 1.0f, false, true);
    };

    // Draw everything but the carried icon first, then all labels, then the
    // carried icon on top of the stack. Grouping the labels lets every one of
    // them share the atlas texture and collapse into a single batched draw.
    for (size_t i = 0; i < desktopItems.size() && i < desktopIconDraw.size(); ++i) {
        if (int(i) == dragDesktopIcon) continue;
        drawOne(i, false);
    }
    for (size_t i = 0; i < desktopItems.size() && i < desktopIconDraw.size(); ++i) {
        if (int(i) == dragDesktopIcon) continue;
        drawLabel(i, false);
    }
    if (dragDesktopIcon >= 0 && size_t(dragDesktopIcon) < desktopIconDraw.size() &&
        size_t(dragDesktopIcon) < desktopItems.size()) {
        drawLabel(size_t(dragDesktopIcon), true);
        drawOne(size_t(dragDesktopIcon), true);
    }

    // Rubber-band selection over the desktop icons. The box stays above the
    // taskbar edge so a drag that runs down past the icons never paints over it.
    if (desktopSelecting) {
        const int bottom = screenH - metrics::taskbarH;
        const int x0 = std::clamp(std::min(desktopSelectStart.x, desktopSelectCur.x), 0, screenW);
        const int x1 = std::clamp(std::max(desktopSelectStart.x, desktopSelectCur.x), 0, screenW);
        const int y0 = std::clamp(std::min(desktopSelectStart.y, desktopSelectCur.y), 0, bottom);
        const int y1 = std::clamp(std::max(desktopSelectStart.y, desktopSelectCur.y), 0, bottom);
        if (x1 > x0 && y1 > y0) {
            const Rect box{x0, y0, x1 - x0, y1 - y0};
            comp.drawRect(box, 4.f,
                          Color{theme::kAccent.r, theme::kAccent.g, theme::kAccent.b, 0.16f}, 1.0f);
            const Color line{theme::kAccent.r, theme::kAccent.g, theme::kAccent.b, 0.92f};
            comp.drawRect(Rect{box.x, box.y, box.w, 1}, 0.f, line, 1.0f);
            comp.drawRect(Rect{box.x, box.bottom() - 1, box.w, 1}, 0.f, line, 1.0f);
            comp.drawRect(Rect{box.x, box.y, 1, box.h}, 0.f, line, 1.0f);
            comp.drawRect(Rect{box.right() - 1, box.y, 1, box.h}, 0.f, line, 1.0f);
        }
    }
}

// ---------------------------------------------------------------------------
// Desktop folders: the rename field and the delete confirmation
// ---------------------------------------------------------------------------

// The name is typed into the icon's own label, so the entry never moves and the
// grid around it stays where it was. The field is deliberately plain -- a lit
// outline and a caret -- so it reads as "this text is editable" rather than as
// another window.
void Manager::drawDesktopRename() {
    const Rect field = desktopRenameRect();
    if (field.w <= 0 || field.h <= 0) return;
    comp.drawRect(field, 5.f, theme::kFieldFill, 0.95f);
    comp.drawRect(field, 5.f, theme::kAccentRing, 1.0f);
    const TextTex t = text.get(desktopRenameText, 11, Weight::Regular);
    if (t.tex) {
        const int tx = field.x + (field.w - t.w) / 2;
        const int ty = field.y + (field.h - t.h) / 2;
        comp.drawText(t, Rect{tx, ty, t.w, t.h}, theme::kText, 1.0f);
        // The caret blinks on the second, which is enough to read as a text field.
        if (std::fmod(nowMs(), 1000.0) < 500.0)
            comp.drawRect(Rect{tx + t.w + 1, field.y + 4, 1, field.h - 8}, 0.f, theme::kText,
                          1.0f);
    }
}

// Deleting a folder takes whatever was in it and cannot be undone, so the dialog
// says which folder, says what it costs, and makes backing out the obvious
// choice: Cancel sits first, on the left, under the pointer that got here.
void Manager::drawConfirmDelete() {
    if (!confirmDeleteOpen) return;
    const int panelW = std::min(420, screenW - 48);
    const int panelH = 196;
    const Rect panel{(screenW - panelW) / 2, (screenH - panelH) / 2, panelW, panelH};

    comp.drawRect(Rect{0, 0, screenW, screenH}, 0.f, theme::kScrim, 0.55f);
    comp.drawAcrylic(panel, float(metrics::kFlyoutRadius), theme::kFlyoutTint, 0.95f,
                     theme::kShellBorder, 1.0f);

    const bool multiple = confirmDeletePaths.size() > 1;
    const char* title = multiple ? "Delete selected items?"
                                 : (confirmDeleteIsDir ? "Delete this folder?"
                                                       : "Delete this app?");
    drawTextCentered(i18n::tr(title), 17, Weight::Bold, theme::kText,
                     Rect{panel.x, panel.y + 26, panel.w, 24});
    drawTextCentered(ellipsize(text, confirmDeleteName, 14, panel.w - 48), 14, Weight::Regular,
                     theme::kTextMuted, Rect{panel.x, panel.y + 56, panel.w, 20});
    const char* warning =
        multiple ? "Folders lose everything inside them. This cannot be undone."
                 : (confirmDeleteIsDir
                        ? "Everything inside it goes too, and this cannot be undone."
                        : "This app will be removed. This cannot be undone.");
    drawTextCentered(i18n::tr(warning), 12, Weight::Regular, theme::kTextMuted,
                     Rect{panel.x, panel.y + 82, panel.w, 20});

    struct Btn {
        Rect r;
        const char* label;
        bool danger;
    };
    const Btn btns[2] = {{confirmDeleteCancel, i18n::tr("Cancel"), false},
                         {confirmDeleteOk, i18n::tr("Delete"), true}};
    for (const Btn& b : btns) {
        comp.drawRect(b.r, 6.f, theme::kFieldFill, 0.92f);
        comp.drawRect(b.r, 6.f, b.danger ? theme::kAccent : theme::kShellBorder,
                      b.danger ? 0.70f : 1.0f);
        drawTextCentered(b.label, 13, Weight::Medium, theme::kText,
                         Rect{b.r.x, b.r.y + (b.r.h - 18) / 2, b.r.w, 18});
    }
}

// ---------------------------------------------------------------------------
// App launch animation (iOS style)
// ---------------------------------------------------------------------------
// iOS opens an app by growing the tapped icon into the app's window with a
// short, decelerating zoom while the icon cross-fades into the app. We do the
// same on the desktop: the icon's tile expands into the window the app will
// occupy, showing the app's own icon, so a double-click is answered instantly
// even when the process takes a moment to map its first window.
namespace {
constexpr double kLaunchMs = 380.0;          // icon -> placeholder grow
constexpr double kLaunchSettleMs = 240.0;    // retarget onto the real frame
constexpr double kLaunchFadeMs = 240.0;      // placeholder cross-fade once claimed
constexpr double kLaunchTimeoutMs = 8000.0;  // give up if nothing ever maps
}  // namespace

void Manager::beginLaunchAnim(const DesktopItem& item, const Rect& fromIcon) {
    LaunchAnim a;
    a.from = fromIcon;
    a.rect = fromIcon;
    a.icon = item.icon;
    a.name = item.name;
    a.start = nowMs();
    a.ms = kLaunchMs;
    // A generous, centred window the tile can grow into. placeNewClient centres
    // new windows too, so the real frame usually lands close by and the morph in
    // claimLaunch smooths out whatever difference remains.
    const int bottom = screenH - metrics::taskbarH;
    const int w = std::clamp(int(screenW * 0.60), metrics::kMinW,
                             std::max(metrics::kMinW, screenW - 120));
    const int h = std::clamp(int(bottom * 0.60), metrics::kMinH,
                             std::max(metrics::kMinH, bottom - 120));
    a.to = Rect{(screenW - w) / 2, (bottom - h) / 2, w, h};
    launches.push_back(std::move(a));
    dirty = true;
}

// The window the launch spawned has finally mapped: hand it the tile so it can
// grow out of the placeholder instead of appearing on top of it.
void Manager::claimLaunch(Client* c) {
    if (!c || launches.empty()) return;
    const double now = nowMs();
    for (LaunchAnim& a : launches) {
        if (a.client || now - a.start > kLaunchTimeoutMs) continue;
        a.client = c;
        a.claimStart = now;
        c->fromLaunch = true;  // no scale-in: match the placeholder exactly
        // The placeholder could only *guess* at the window's size before the app
        // answered. Now the real frame is known, retarget the tile onto it and
        // put both the tile and the window on the very same timeline: they ease
        // from the same point to the same rect over the same 240ms, so the two
        // are exactly the same size throughout the cross-fade and there is no
        // jump when one hands over to the other.
        a.from = a.rect;
        a.to = c->frame;
        a.start = now;
        a.ms = kLaunchSettleMs;
        c->animFrom = a.rect;
        c->animStart = now;
        c->animMs = kLaunchSettleMs;
        dirty = true;
        return;
    }
}

void Manager::tickLaunches(double now, double dtMs) {
    if (launches.empty()) return;
    (void)dtMs;
    for (size_t i = launches.size(); i-- > 0;) {
        LaunchAnim& a = launches[i];
        // The tile keeps easing toward `to` even after a claim -- that is how it
        // arrives at exactly the window's rect while the two cross-fade.
        const double p = clamp01((now - a.start) / a.ms);
        // Same curve as the window's frame morph (fluentEase), so tile and window
        // are the same size at every instant, not just at the end.
        a.rect = lerpRect(a.from, a.to, fluentEase(p));
        if (a.client) {
            // The real window is on screen now: fade the placeholder away.
            if (now - a.claimStart >= kLaunchFadeMs) launches.erase(launches.begin() + i);
            else dirty = true;
            continue;
        }
        // A launch that never maps a window must not linger for ever. A tile that
        // has finished growing just waits quietly -- no repaint until the app
        // answers (claimLaunch restarts it) or it times out.
        if (now - a.start > kLaunchTimeoutMs) launches.erase(launches.begin() + i);
        else if (p < 1.0) dirty = true;
    }
}

// The placeholder reads as a freshly opened blank window: a real frame with a
// Mica caption and the three Windows 11 controls, so the launch feels answered
// before the app has mapped its first pixel. The app's own icon and name sit
// centred in the body, exactly where a brand new window lands on the desktop.
void Manager::drawLaunches() {
    if (launches.empty()) return;
    const double now = nowMs();
    for (const LaunchAnim& a : launches) {
        double opacity = 1.0;
        if (a.client) opacity = clamp01(1.0 - (now - a.claimStart) / kLaunchFadeMs);
        if (opacity <= 0.01) continue;
        const Rect r = a.rect;
        if (r.w < 8 || r.h < 8) continue;

        const int capH =
            std::max(0, int(std::min(double(metrics::kCaptionH), r.h * 0.20)));
        WindowSprite s;
        s.frame = r;
        s.captionH = capH;
        s.radius = float(std::min(metrics::kRadius, std::min(r.w, r.h) / 5));
        s.focused = true;
        s.opacity = float(opacity);
        comp.drawWindow(s);

        const Rect body{r.x, r.y + capH, r.w, r.h - capH};
        if (body.w < 16 || body.h < 16) continue;
        const float rad = float(std::min(metrics::kRadius, std::min(body.w, body.h) / 5));
        const int side = std::max(24, int(std::min(body.w, body.h) * 0.42));
        const Rect box{body.x + (body.w - side) / 2,
                       body.y + std::max(0, (body.h - side) / 2 - side / 8), side, side};
        if (!drawAppIcon(box, a.icon, std::string(), rad * 0.6f, float(opacity)) &&
            !drawAppIcon(box, a.name, std::string(), rad * 0.6f, float(opacity))) {
            drawAppTile(box, a.name, rad * 0.6f, tileTint(a.name), false);
        }
        const std::string label = ellipsize(text, a.name, 15, std::max(40, body.w - 48));
        drawTextCentered(label, 15, Weight::Medium, theme::kText,
                         Rect{body.x, box.bottom() + 14, body.w, 24});
    }
}

void Manager::drawDesktop() {
    // Benchmark hook (WIN11WM_DLAYERS): splits the wallpaper layer so a run can
    // attribute its cost to the photo, the desktop grid or the widget cards.
    unsigned layers = ~0u;
    if (const char* v = std::getenv("WIN11WM_DLAYERS")) layers = std::strtoul(v, nullptr, 0);
    const auto on = [&](unsigned bit) { return (layers & bit) != 0; };

    const bool glTiming = std::getenv("WIN11WM_GLTIMING") != nullptr;
    const auto mark = [&](const char* what, double& t) {
        if (!glTiming) return;
#ifdef WIN11WM_WAYLAND
        glFinish();
#endif
        const double now = nowMs();
        std::fprintf(stderr, "[win11wm] %s %.2fms\n", what, now - t);
        t = now;
    };
    double t0 = glTiming ? nowMs() : 0.0;
    if (on(1u << 0)) comp.drawWallpaper();
    mark("wallpaper", t0);
    // Tablet mode replaces the desktop grid with the iOS home screen. The widget
    // cards stay on the screen in both modes now: on the tablet home they sit
    // behind the icons, so a card never swallows a tap meant for one.
    if (on(1u << 1) && tabletAnim < 0.999) drawDesktopIcons();
    mark("icons", t0);
    if (tabletAnim > 0.001) {
        // A full-screen tablet app hides the home screen completely; painting the
        // grid, cards and dock underneath it is wasted work every frame.
        const bool homeVisible = !tabletHomeHiddenByApp();
        if (homeVisible && on(1u << 2)) drawWidgets();
        if (homeVisible && on(1u << 3)) drawTabletHome();
    } else if (on(1u << 2)) {
        drawWidgets();
    }
    mark("widgets", t0);
    // The dock picker is modal, so it goes over the home screen rather than under
    // it.
    if (tabletDockPickerOpen) drawTabletDockPickerView();
    if (tabletWidgetPicker) drawTabletWidgetPickerView();
    if (tabletMenu) drawTabletMenuView();
}

void Manager::drawTextAt(const std::string& s, int px, Weight w, const Color& c, int x, int y) {
    if (s.empty()) return;
    const TextTex t = text.get(s, px, w);
    if (!t.tex) return;
    comp.drawText(t, Rect{x, y, t.w, t.h}, c, 1.0f);
}

void Manager::drawTextCentered(const std::string& s, int px, Weight w, const Color& c,
                               const Rect& area) {
    if (s.empty()) return;
    const TextTex t = text.get(s, px, w);
    if (!t.tex) return;
    comp.drawText(t, Rect{area.x + (area.w - t.w) / 2, area.y + (area.h - t.h) / 2, t.w, t.h}, c,
                  1.0f);
}

void Manager::drawTextRight(const std::string& s, int px, Weight w, const Color& c, int right,
                            int y) {
    if (s.empty()) return;
    const TextTex t = text.get(s, px, w);
    if (!t.tex) return;
    comp.drawText(t, Rect{right - t.w, y, t.w, t.h}, c, 1.0f);
}

// drawTextCentered() against a chosen Text instance, for content that is set in
// a face other than the UI font (the digital clock's display characters).
void Manager::drawTextCenteredIn(Text& t, const std::string& s, int px, Weight w, const Color& c,
                                 const Rect& area) {
    if (s.empty()) return;
    const TextTex tx = t.get(s, px, w);
    if (!tx.tex) return;
    comp.drawText(tx, Rect{area.x + (area.w - tx.w) / 2, area.y + (area.h - tx.h) / 2, tx.w, tx.h},
                  c, 1.0f);
}

int Manager::measureIn(Text& t, const std::string& s, int px, Weight w, int* outH) {
    if (s.empty()) {
        if (outH) *outH = 0;
        return 0;
    }
    return t.measure(s, px, w, outH);
}

Text& Manager::displayText() { return clockText.ready() ? clockText : text; }

// The Windows 11 Start logo. The bundled PNG (assets/icons/2048.png) is asked
// for by name so it wins over the vector source (2048.svg), which librsvg would
// otherwise prefer: the raster is the artwork that should show. The "2048"
// fallback keeps the SVG working when the PNG is absent, and four squares in a
// 2x2 grid are the last resort.
void Manager::drawStartGlyph(const Rect& box, const Color& c) {
    const Rect icon{box.x, box.y + (box.h - box.w) / 2, box.w, box.w};
    if (icon.w >= 8 &&
        drawAppIcon(icon, assetDir + "/icons/2048.png", "2048", 0.f, c.a))
        return;
    const int s = 8, gap = 2;
    const int x0 = box.x + (box.w - (2 * s + gap)) / 2;
    const int y0 = box.y + (box.h - (2 * s + gap)) / 2;
    comp.drawRect(Rect{x0, y0, s, s}, 1.5f, c);
    comp.drawRect(Rect{x0 + s + gap, y0, s, s}, 1.5f, c);
    comp.drawRect(Rect{x0, y0 + s + gap, s, s}, 1.5f, c);
    comp.drawRect(Rect{x0 + s + gap, y0 + s + gap, s, s}, 1.5f, c);
}

// A magnifier built from a ring of pixels plus a handle: no icon font needed
// and it stays crisp at 14px. Reversal's own `edit-find` glyph is preferred
// when the theme has been fetched.
void Manager::drawSearchGlyph(const Rect& box, const Color& c) {
    if (drawAppIcon(box, "edit-find", "edit-find", 2.f, c.a)) return;
    const double cx = box.x + box.w * 0.5 - 2.0;
    const double cy = box.y + box.h * 0.5 - 2.0;
    const double r = box.w * 0.30;
    for (int i = 0; i < 16; ++i) {
        const double a = i * (2.0 * M_PI / 16.0);
        comp.drawRect(Rect{int(cx + std::cos(a) * r), int(cy + std::sin(a) * r), 1, 1}, 0.f, c);
    }
    for (int i = 0; i < 4; ++i) {
        comp.drawRect(Rect{int(cx + r * 0.75) + i, int(cy + r * 0.75) + i, 1, 1}, 0.f, c);
    }
}

// A stand-in app icon: a coloured tile with the first letter, the same trick
// Windows uses for apps that ship without a usable icon.
void Manager::drawAppTile(const Rect& r, const std::string& name, float radius, const Color& tint,
                          bool hovered) {
    comp.drawRect(r, radius, tint, hovered ? 1.0f : 0.92f);
    const std::string letter = name.empty() ? "?" : name.substr(0, 1);
    const TextTex t = text.get(letter, int(r.h * 0.55), Weight::Bold);
    if (t.tex) {
        comp.drawText(t, Rect{r.x + (r.w - t.w) / 2, r.y + (r.h - t.h) / 2, t.w, t.h},
                      Color{1.f, 1.f, 1.f, 0.95f}, 1.0f);
    }
}

// Themed icon for a launcher, sized into `r`. Hatter's colourful app art is the
// default; the Control Centre asks for Shell (Reversal) so its monochrome glyphs
// stay put. Returns false when the theme has nothing for this entry so the caller
// can draw the letter tile instead.
bool Manager::drawAppIcon(const Rect& r, const std::string& iconName,
                          const std::string& wmClass, float radius, float opacity,
                          IconTheme theme) {
    // Rasterise at the size the icon is actually drawn, so an SVG source is
    // sampled 1:1 rather than downscaled from a fixed resolution.
    const IconTex t = icons.forApp(iconName, wmClass, std::max(r.w, r.h), theme);
    if (!t.valid()) return false;
    // Icons are square in every icon theme worth the name; keep the aspect
    // ratio anyway so a non-square icon is never stretched.
    int w = r.w, h = r.h;
    if (t.w > 0 && t.h > 0 && t.w != t.h) {
        if (t.w > t.h) {
            w = r.h * t.w / t.h;
            if (w > r.w) {
                h = r.w * t.h / t.w;
                w = r.w;
            }
        } else {
            h = r.w * t.h / t.w;
            if (h > r.h) {
                w = r.h * t.w / t.h;
                h = r.h;
            }
        }
    }
    const Rect dst{r.x + (r.w - w) / 2, r.y + (r.h - h) / 2, w, h};
    comp.drawTex(t.tex, dst, radius, Color{1.f, 1.f, 1.f, 1.f}, opacity, true, true);
    return true;
}

// The window's own icon if it published one, otherwise a letter tile.
void Manager::drawWindowThumb(const WindowTex& tex, const Rect& dst, float radius, bool focused) {
    if (tex.valid()) {
        comp.drawTex(tex.tex, dst, radius, Color{1.f, 1.f, 1.f, 1.f}, 1.0f, true, tex.alpha);
        return;
    }
    comp.drawRect(dst, radius, focused ? theme::kItemActive : theme::kItemHover);
}

// One managed window: the Fluent frame plus the caption contents we draw
// ourselves (icon and centred title). All animation state is applied here so
// the X geometry stays a single source of truth.
void Manager::drawClientSprite(Client* c) {
    Rect f = c->drawFrame;
    if (f.empty()) return;

    double opacity = 1.0;
    double scale = 1.0;
    double genie = 0.0;
    Rect genieIcon{};
    // Corner radius override for the tablet zoom, or <0 to use the usual one.
    float radiusOverride = -1.f;

    // One UI app-open -- tablet mode only. The app morphs out of the home-screen
    // icon it was launched from: the frame slides and grows from the icon rect to
    // the full app frame (the launcher's container translate + content grow), and
    // the corners stay near the icon's squircle until the shape has grown, then
    // square off. Decelerates out of the icon with power3.out -- the same ease the
    // Samsung launcher uses -- and the home screen is dimmed behind the whole
    // thing (see drawTabletHome()). Closing and the swipe-up home gesture run the
    // same path back into the icon. Desktop mode never takes this path.
    const bool tabletZoom = c->tabletApp && c->tabletFromValid &&
                            (c->appear < 1.0 || c->vanish > 0.0 || c->minFade > 0.0);
    if (tabletZoom) {
        const bool opening = c->appear < 1.0;
        double p;
        if (opening) p = clamp01(c->appear);
        else if (c->closing && c->vanish > 0.0) p = clamp01(c->vanish);
        else p = clamp01(c->minFade);
        // 0 = collapsed into the icon, 1 = settled into the app frame. Opening
        // decelerates hard out of the icon (power3.out) and settles softly at the
        // frame; closing and minimise run back in as p cubed, accelerating into
        // the icon.
        const double t = opening ? easeOutCubic(p) : 1.0 - p * p * p;
        f = lerpRect(c->tabletFrom, f, t);
        const float iconR = float(c->tabletFrom.w) * metrics::kTabletIconRadius;
        // Smoothstep rather than a straight line: under half way this sits *below*
        // t, so the corners are still closer to the icon than to the window, and
        // it squares off over the back half only.
        const double rt = t * t * (3.0 - 2.0 * t);
        radiusOverride = iconR + (float(metrics::kRadius) - iconR) * float(clamp01(rt));
    } else {
        if (c->appear < 1.0) {
            // Open: grow the last few percent while fading in (Fluent motion). A
            // window born from a launch placeholder keeps its size so it is exactly
            // the same size as the tile it is cross-fading with -- only the opacity
            // does the transition.
            const double t = fluentEase(c->appear);
            opacity *= 0.25 + 0.75 * t;
            scale = c->fromLaunch ? 1.0 : 0.93 + 0.07 * t;
        }
        // Magic lamp: while minimising (or restoring) the GPU warps the content
        // into its taskbar icon, so the frame geometry is left alone and only the
        // opacity fades -- late, so the funnel stays visible on the way in.
        if (c->minFade > 0.0) {
            const double m = c->minFade;
            genie = m;
            // The funnel lands on the taskbar button's icon, whatever size that is.
            const int icon = metrics::taskIconSize();
            genieIcon = Rect{screenW / 2 - icon / 2, screenH - metrics::taskbarH, icon, icon};
            for (const TaskItem& it : taskItems) {
                // The button may be a window's own, or a pinned launcher that
                // stands for it.
                Client* owner = it.client;
                if (!owner && it.pin >= 0 && it.pin < int(pinned.size()))
                    owner = clientForPinned(pinned[size_t(it.pin)]);
                if (owner != c) continue;
                genieIcon = Rect{it.rect.x + (it.rect.w - icon) / 2,
                                 it.rect.y + (it.rect.h - icon) / 2, icon, icon};
                break;
            }
            opacity *= 1.0 - m * m;
        }
        if (c->vanish > 0.0) {
            // Apple's close: the whole window shrinks toward its centre while it
            // fades, rather than just dissolving in place.
            opacity *= 1.0 - c->vanish;
            scale *= 1.0 - 0.10 * c->vanish;
        }
    }
    if (opacity <= 0.01) return;
    if (scale < 1.0) {
        const int dw = int(std::lround(f.w * (1.0 - scale)));
        const int dh = int(std::lround(f.h * (1.0 - scale)));
        f = Rect{f.x + dw / 2, f.y + dh / 2, f.w - dw, f.h - dh};
    }
    if (f.w < 8 || f.h < 8) return;

    WindowSprite s;
    s.tex = c->tex;
#ifdef WIN11WM_WAYLAND
    // A client that draws its own title bar attaches a buffer padded with its drop
    // shadow and names the window itself with xdg_surface window geometry. Show
    // exactly that part, so the app sits flush in the frame instead of floating
    // inside it with a transparent margin all around.
    if (c->xdg && c->surface && s.tex.valid()) {
        const int sw = c->surface->current.width;
        const int sh = c->surface->current.height;
        const struct wlr_box g = c->xdg->current.geometry;
        if (sw > 0 && sh > 0 && g.width > 0 && g.height > 0 &&
            (g.x || g.y || g.width != sw || g.height != sh)) {
            s.uvX = float(g.x) / float(sw);
            s.uvY = float(g.y) / float(sh);
            s.uvW = float(g.width) / float(sw);
            s.uvH = float(g.height) / float(sh);
        }
    }
#endif
    s.frame = f;
    s.captionH = c->captionH;
    s.maximized = c->maximizedH && c->maximizedV;
    s.glass = c->blurBehind;
    // Client-drawn windows (Mayonnaise CSD apps, the widget gallery) already
    // paint their own background, rounded corners and border. Adding a shell
    // hairline, corner clip or drop shadow on top reads as a double border and
    // a stray halo, so leave the whole frame to the client's own pixels.
    const bool ownChrome = c->frameless || c->captionH <= 0;
    // A tablet app is edge to edge: no rounded window shape and no shadow, so
    // the only chrome on screen is the status bar and the navigation bar.
    s.radius = radiusOverride >= 0.f ? radiusOverride
               : ((c->fullscreen || s.maximized || c->tabletApp || ownChrome)
                      ? 0.f
                      : float(metrics::kRadius));
    s.focused = (c == focused) && !c->closing;
    s.opacity = float(opacity);
    const bool gallerySheet = c->appName.find("widget") != std::string::npos &&
                              c->appName.find("gallery") != std::string::npos;
    s.shadowScale = (gallerySheet || c->tabletApp || ownChrome) ? 0.f : 1.f;
    s.borderScale = ownChrome ? 0.f : 1.f;
    s.attention = float(c->attentionPulse) * 0.85f;
    s.minHover = float(c->hoverFade[0]);
    s.maxHover = float(c->hoverFade[1]);
    s.closeHover = float(c->hoverFade[2]);
    s.minPress = c->pressBtn == 0 ? 1.f : 0.f;
    s.maxPress = c->pressBtn == 1 ? 1.f : 0.f;
    s.closePress = c->pressBtn == 2 ? 1.f : 0.f;
    s.genie = float(genie);
    s.genieIcon = genieIcon;
    if (c->internalSettings) {
        s.captionTint = true;
        s.captionColor = theme::isLight() ? rgb(0xF2F2F7) : rgb(0x1C1C1E);
        s.tintAmount = 1.f;
    }
    comp.drawWindow(s);

    // The warp carries the content; the caption chrome would only float in place.
    if (genie > 0.0) return;

#ifdef WIN11WM_WAYLAND
    // The window shader above samples the toplevel's own buffer. Toolkits that
    // paint into child surfaces (Firefox puts the whole window in a subsurface,
    // menus and tooltips are popups) need those blitted over it, inside the
    // same content rect and rounded frame.
    if (!c->internalSettings) {
        const int subsurfCapH = c->captionH > 0 ? c->captionH : 0;
        const Rect subsurfContent =
            ownChrome ? f
                      : Rect{f.x + metrics::kBorder, f.y + subsurfCapH,
                             f.w - 2 * metrics::kBorder,
                             f.h - subsurfCapH - metrics::kBorder};
        const float subsurfRadius =
            radiusOverride >= 0.f
                ? radiusOverride
                : ((c->fullscreen || s.maximized || ownChrome) ? 0.f
                                                              : float(metrics::kRadius));
        drawClientSubsurfaces(c, f, subsurfContent, subsurfRadius, s.maximized,
                              float(opacity));
    }
#endif

    // Settings is a managed client, but its pixels are painted here rather than
    // read back from an X pixmap. The caption is still the standard Fluent one.
    if (c->internalSettings) drawSettingsContent(c);

    if (c->captionH <= 0 || f.w < 160) return;
    const float a = float(opacity);
    int textLeft = f.x + 12;
    if (c->iconTex && c->iconW > 0) {
        const Rect icon{f.x + 12, f.y + (c->captionH - 16) / 2, 16, 16};
        comp.drawTex(c->iconTex, icon, 3.f, Color{1.f, 1.f, 1.f, 1.f}, a, true, true);
        textLeft = icon.right() + 8;
    } else if (drawAppIcon(Rect{f.x + 12, f.y + (c->captionH - 16) / 2, 16, 16}, c->appName,
                           c->appName, 3.f, a)) {
        textLeft = f.x + 12 + 16 + 8;
    }
    // Windows 11 centres the title in the space between the icon and the
    // caption buttons, and ellipsizes rather than running into them.
    const int buttonsLeft = f.right() - 3 * metrics::kBtnW;
    const int avail = buttonsLeft - textLeft - 16;
    if (avail <= 24) return;
    const int px = 13;
    const Color col = s.focused ? theme::kText : theme::kTextIdle;
    const TextTex t = text.get(ellipsize(text, c->title, px, avail), px, Weight::Regular);
    if (!t.tex) return;
    const int centerY = f.y + c->captionH / 2;
    int tx = textLeft;
    if (t.w + 24 < avail) tx = textLeft + (avail - t.w) / 2;
    comp.drawText(t, Rect{tx, centerY - t.h / 2, t.w, t.h}, col, a);
}

void Manager::layoutTaskbar() {
    taskItems.clear();
    const int y = screenH - metrics::taskbarH;
    const int top = y + (metrics::taskbarH - metrics::taskButtonH()) / 2;
    const int gap = 0;
    const int w = metrics::taskButtonW();
    const int h = metrics::taskButtonH();

    std::vector<Client*> visible;
    for (auto& cp : clients) {
        Client* c = cp.get();
        // Deliberately *not* filtered on c->mapped: a minimised window has been
        // unmapped, but it must keep its taskbar button or there is no way to
        // bring it back.
        if (!c->managed || !c->alive || c->isDock || c->isDesktop || c->skipTaskbar) continue;
        if (c->closing) continue;
        visible.push_back(c);
    }
    // A pinned launcher already stands for the running window of its app: it shows
    // the running indicator and a click focuses that window (activatePinned). That
    // window must therefore not get a button of its own, or a pinned, running app
    // shows up twice in the bar. Only the topmost window of each pinned app is
    // claimed -- extra windows of the same app keep their own buttons so they stay
    // reachable from the bar.
    std::vector<Client*> claimed;
    for (const AppEntry& app : pinned) {
        if (Client* c = clientForPinned(app)) claimed.push_back(c);
    }
    visible.erase(std::remove_if(visible.begin(), visible.end(),
                                 [&](Client* c) {
                                     return std::find(claimed.begin(), claimed.end(), c) !=
                                            claimed.end();
                                 }),
                  visible.end());
    const int count = int(visible.size());
    const int buttons = count + int(pinned.size());
    const int total = buttons * w + (buttons > 1 ? (buttons - 1) * gap : 0);
    // Windows 11 centres the Start button together with the whole app group.
    int x = (screenW - (total + w + gap)) / 2;
    if (x < 8) x = 8;
    startButtonRect = Rect{x, top, w, h};
    x += w + gap;
    // The clock cluster grows with the bar, otherwise a thick taskbar leaves the
    // time and date stranded as tiny 13px text beside 64px icons.
    const int clockScale = std::clamp(metrics::taskbarH / metrics::kTaskbarDefaultH, 1, 2);
    const int clockW = 116 * clockScale;
    const int rightLimit = screenW - clockW - 34 * clockScale;
    // Pinned launchers come first, in the order they were pinned: the buttons
    // the user arranged stay where they put them while the window buttons after
    // them grow and shrink with what is running.
    for (size_t p = 0; p < pinned.size(); ++p) {
        if (x + w > rightLimit) break;
        TaskItem item;
        item.rect = Rect{x, top, w, h};
        item.pin = int(p);
        taskItems.push_back(item);
        x += w + gap;
    }
    for (Client* c : visible) {
        if (x + w > rightLimit) break;
        TaskItem item;
        item.rect = Rect{x, top, w, h};
        item.client = c;
        taskItems.push_back(item);
        x += w + gap;
    }
    // The bold ring button lives at the left of the bar, indented off the edge and
    // clear of the centred app group. It is decorative for now, so it is sized a
    // touch under an app icon and centred in the bar's thickness rather than in a
    // button cell.
    const int d = std::max(8, metrics::taskIconSize() * 4 / 5);
    const int indent = 16;
    circleButtonRect = Rect{indent, y + (metrics::taskbarH - d) / 2, d, d};

    clockRect = Rect{screenW - clockW - 24 * clockScale, y, clockW, metrics::taskbarH};
    showDesktopRect = Rect{screenW - 14, y, 14, metrics::taskbarH};
}

// The on-screen box of a taskbar button's icon: the static cell slid by the dock's
// spread and grown upward by the zoom, unioned with the cell itself so the target
// never slips out from under the pointer while the row swells (Plank unions the
// item's draw region into its hover region for the same reason).
Rect Manager::taskHitRect(size_t index) const {
    if (index >= taskItems.size()) return Rect{};
    const Rect cell = taskItems[index].rect;
    const double scale = index < taskScale.size() ? taskScale[index] : 1.0;
    const int shift = index < taskShift.size() ? taskShift[index] : 0;
    const int side = std::max(4, int(std::lround(metrics::taskIconSize() * scale)));
    const int cx = cell.x + cell.w / 2 + shift;
    const int cy = cell.y + cell.h / 2;
    const Rect glyph{cx - side / 2, cy - side / 2, side, side};
    return cell.unionWith(glyph);
}

void Manager::drawTaskbar() {
    const int y = screenH - metrics::taskbarH;
    const Rect bar{0, y, screenW, metrics::taskbarH};

    // A soft shadow above the bar, so the acrylic reads as a pane floating over
    // the desktop rather than paint stuck to the bottom edge. Stacked one pixel
    // rows with a quadratic falloff are enough to read as a blurred shadow, so the
    // shader stays untouched.
    constexpr int kShadowRows = 14;
    for (int i = 1; i <= kShadowRows; ++i) {
        const float t = float(i) / float(kShadowRows);
        const float a = 0.34f * (1.0f - t) * (1.0f - t);
        comp.drawRect(Rect{0, y - i, screenW, 1}, 0.f, theme::kShadow, a);
    }

    // Liquid glass uses the exact web library pipeline. The fallback path paints
    // the Windows 11 web clone's acrylic: a translucent theme fill over a
    // strongly saturated, blurred backdrop.
    if (liquidGlass) {
        // Literal FS_GLASS from liquidglass/src/shaders.ts. The taskbar already
        // paints its own shadow above, so the shader's drop shadow is off.
        LiquidGlassParams gp;
        gp.blurAmount = glass.blur;
        gp.refraction = glass.refraction;
        gp.chromAberration = glass.chromAberration;
        gp.edgeHighlight = glass.edgeHighlight;
        gp.specular = glass.specular;
        gp.fresnel = glass.fresnel;
        gp.zRadius = glass.zRadius;
        gp.saturation = glass.saturation;
        gp.opacity = 1.0f;
        gp.cornerRadius = 0.0f;
        gp.tintStrength = 0.55f;
        gp.brightness =
            std::clamp((theme::isLight() ? 0.12f : -0.42f) + glass.brightness, -1.0f, 1.0f);
        gp.shadowOpacity = glass.shadowOpacity;
        comp.drawLiquidGlass(bar, gp);
    } else {
        comp.drawAcrylic(bar, 0.f, theme::kTaskbarTint, theme::kTaskbarTintOpacity,
                         theme::kShellLine, 1.0f, theme::kTaskbarSaturate);
    }
    comp.drawRect(Rect{0, y, screenW, 1}, 0.f, theme::kShellBorder);

    // Dragging an app from the Launchpad to the taskbar lights the bar as a
    // drop target. The Launchpad itself is painted above and leaves the bar
    // uncovered, so this wash reads clearly under the carried tile.
    if (launchDragMoving && pointerY >= y && pointerY < screenH) {
        comp.drawRect(bar, 0.f, theme::kAccent, 0.16f);
        comp.drawRect(Rect{0, y, screenW, 2}, 0.f, theme::kAccent, 0.90f);
    }

    // Glass sheen: the first few rows fade from the bright hairline down into the
    // acrylic, so the surface reads as lit from above instead of evenly tinted.
    // Light mode takes a much weaker sheen, or it just washes the pale bar out.
    {
        const float sheen = theme::isLight() ? 0.30f : 1.0f;
        for (int i = 1; i <= 5; ++i) {
            const float a = 0.05f * sheen * (1.0f - float(i) / 6.0f);
            comp.drawRect(Rect{0, y + i, screenW, 1}, 0.f, Color{1.f, 1.f, 1.f, 1.f}, a);
        }
    }

    // The bold ring button at the left end of the bar: white on the dark bar, black
    // on the light one, straight from applyMode(), so it tracks the mode like
    // everything else. It is a true annulus, so the centre stays transparent and
    // the taskbar's liquid glass shows through. It has no action yet; its hover
    // already glows, and a press would live beside Start's.
    if (circleButtonRect.w > 0) {
        const float rad = float(circleButtonRect.w) * 0.5f;
        const int thick = std::max(4, circleButtonRect.w / 5);  // bold stroke
        // Hover: a soft white halo behind the ring, the same stacked rounded
        // rects the app buttons use, so the button reads as lit the moment the
        // pointer reaches it. It eases in and out with circleHoverAnim.
        const Color white{1.f, 1.f, 1.f, 1.f};
        const int ccx = circleButtonRect.x + circleButtonRect.w / 2;
        const int ccy = circleButtonRect.y + circleButtonRect.h / 2;
        if (circleHoverAnim > 0.001) {
            constexpr int kGlowLayers = 5;
            for (int k = kGlowLayers; k >= 1; --k) {
                const float t = float(k) / float(kGlowLayers);
                const float a = 0.14f * float(circleHoverAnim) * (1.0f - t) * (1.0f - t);
                const int spread = int(std::lround(1.0 + 11.0 * t));
                // Clipped to the bar's top edge, so the halo never washes over
                // the desktop above the taskbar.
                comp.drawRect(circleButtonRect.inflated(spread), rad + float(spread), white, a,
                              y);
            }
        }
        // Motes: a ring of tiny white particles that drift outward from the rim
        // and fade as they go, so the glow feels charged rather than painted. No
        // state is stored -- each mote's position comes from the clock and its
        // own index -- and the whole ring is scaled by the hover amount, so it
        // appears with the glow and disappears with it. The golden ratio spreads
        // the phases so the motes never settle into a visible pattern.
        if (circleHoverAnim > 0.001) {
            const double tt = nowMs() / 1000.0;
            constexpr int kMotes = 12;
            constexpr double kGolden = 0.6180339887498949;
            for (int i = 0; i < kMotes; ++i) {
                const double seed = double(i) * kGolden;
                const double period = 1.5 + 1.2 * seed;                 // 1.5 .. 2.7 s
                const double phase = std::fmod(tt / period + seed, 1.0);
                // Distance grows from just outside the rim outward.
                const double orbit = double(rad) + 1.0 + phase * (double(rad) * 1.6 + 9.0);
                const double ang = double(i) * (2.0 * M_PI / double(kMotes)) +
                                   tt * (0.7 + 0.6 * seed);
                const int mx = ccx + int(std::lround(std::cos(ang) * orbit));
                const int my = ccy + int(std::lround(std::sin(ang) * orbit));
                const float fade = float(std::sin(phase * M_PI));        // 0..1..0
                const int size = std::max(2, int(std::lround(double(rad) * 0.24 *
                                                             (1.0 - 0.45 * phase))));
                const float a = 0.9f * fade * float(circleHoverAnim);
                if (a <= 0.01f) continue;
                // `y` is the taskbar's top edge: every mote is clipped to the
                // bar, so a mote never drifts up onto the desktop.
                comp.drawRect(Rect{mx - size / 2, my - size / 2, size, size},
                              float(size) * 0.5f, white, a, y);
                // A fainter, larger copy underneath reads as the mote's own glow.
                comp.drawRect(Rect{mx - size, my - size, size * 2, size * 2},
                              float(size), white, a * 0.25f, y);
            }
        }
        // A true annular ring: the centre stays transparent so the taskbar's
        // liquid glass shows through instead of an acrylic-filled inner disc.
        const float ringR = std::max(0.f, rad - float(thick) * 0.5f);
        comp.drawArc(ccx, ccy, ringR, float(thick), 0.f, 6.2831853f,
                     theme::kCircleRing);
        // The ring itself picks up the white a little as it lights, so the glow
        // is not only a halo around an unchanged circle.
        if (circleHoverAnim > 0.001)
            comp.drawArc(ccx, ccy, ringR, float(thick), 0.f, 6.2831853f, white,
                         float(circleHoverAnim) * 0.30f);
    }

    // Windows 11 lifts and slightly enlarges the icon under the cursor rather than
    // only washing the button, and that motion is most of what makes the bar feel
    // alive. A focused app keeps a little of the lift so it stays findable.
    const auto lifted = [](double hv) { return fluentEase(hv); };

    {
        const double g = lifted(startHoverAnim);
        // Sized like every app icon, not the whole button: a launcher drawn at
        // button width (44px) read as a bigger, louder neighbour than the 32px app
        // icons beside it. The magnification field scales it, so the launcher is
        // simply item 0 of the row.
        const int baseBox = std::max(8, int(std::lround(metrics::taskIconSize())));
        const int box = std::max(8, int(std::lround(baseBox * startScale)));
        const int up = (box - baseBox) / 2;
        const int cx = startButtonRect.x + startButtonRect.w / 2 + startShift;
        const int cy = startButtonRect.y + startButtonRect.h / 2;
        const Rect icon{cx - box / 2, cy - box / 2 - int(std::lround(g)) - up, box, box};
        drawStartGlyph(icon, theme::kGlyph);
    }

    // A running app's WM_CLASS is often its desktop id (Mayonnaise uses the id
    // as the Wayland app_id), while the launcher's icon name and StartupWMClass
    // use the short name. Match the window back to its launcher so the button
    // wears the app's real icon instead of a letter tile.
    const auto sameName = [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return false;
        for (size_t k = 0; k < a.size(); ++k)
            if (std::tolower(static_cast<unsigned char>(a[k])) !=
                std::tolower(static_cast<unsigned char>(b[k])))
                return false;
        return true;
    };
    const auto appForWindow = [&](const Client* w) -> const AppEntry* {
        for (const std::vector<AppEntry>* list : {&apps, &pinned, &recents}) {
            for (const AppEntry& a : *list) {
                if (!a.wmClass.empty() && sameName(a.wmClass, w->appName)) return &a;
                if (!a.name.empty() && sameName(a.name, w->title)) return &a;
            }
        }
        return nullptr;
    };

    for (size_t i = 0; i < taskItems.size(); ++i) {
        const TaskItem& it = taskItems[i];
        Client* w = it.client;
        const double hv = i < taskHover.size() ? taskHover[i] : 0.0;
        const double g = lifted(hv);
        // A button just added eases in; a clicked one pops. Both are read here so
        // the plate, the icon and the pill all animate as one object.
        const double appear = i < taskAppear.size() ? taskAppear[i] : 1.0;
        const double press = i < taskPress.size() ? taskPress[i] : 0.0;
        // A launcher just dropped on the bar is still flying in from the
        // Launchpad, so its button stays empty until the flight lands. The time
        // check keeps the button from blinking empty for one frame between the
        // tick that ends the flight and the frame that draws the next one.
        const bool incoming = pinFlying && it.pin >= 0 && it.pin == pinFly.pin &&
                              nowMs() - pinFly.start < pinFly.ms;
        // The dock's slide for this button, shared by its icon, plate and pill so
        // they move as one object.
        const int shift = i < taskShift.size() ? taskShift[i] : 0;

        // A pin lights up when the window it stands for is the focused one; a
        // window button lights up when it is focused itself.
        bool active = false;
        bool running = false;
        if (it.pin >= 0 && it.pin < int(pinned.size())) {
            const AppEntry& app = pinned[size_t(it.pin)];
            if (Client* win = clientForPinned(app)) {
                running = true;
                active = (win == focused) && !win->minimized;
            }
            // The carried button grows by a couple of pixels and keeps a stronger
            // wash while it is lifted, so the eye can follow it across the bar.
            const bool liftedPin = pinDragMoved && it.pin == pinDrag;
            // The hovered icon grows, and the focused one keeps a fraction of the
            // growth so the active app is readable at a glance.
            const double mag = i < taskScale.size() ? taskScale[i] : 1.0;
            // Hover is only a vertical rise now; the size comes from the
            // magnification field, so the two no longer stack into one big zoom.
            const double restGrow = (active ? 1.05 : 1.0) *
                                    (0.82 + 0.18 * appear) * (1.0 - 0.07 * press);
            const int restSide =
                std::max(4, int(std::lround(metrics::taskIconSize() * restGrow)));
            int side = std::max(4, int(std::lround(restSide * mag)));
            // The dock grows an icon upward out of the bar rather than about its
            // middle, so a magnified glyph reads as rising off the shelf.
            const int up = (side - restSide) / 2;
            Rect area{it.rect.x + (it.rect.w - side) / 2 + shift,
                      it.rect.y + (it.rect.h - side) / 2 - int(std::lround(g)) - up, side, side};
            if (liftedPin) {
                // Carried: eases up out of the bar, so the eye can follow it across.
                side = side + int(std::lround(pinDragLift * (metrics::taskIconDragSize() -
                                                             side)));
                area = Rect{it.rect.x + (it.rect.w - side) / 2 + shift,
                            it.rect.y + (it.rect.h - side) / 2 - int(std::lround(pinDragLift * 2)),
                            side, side};
            }
            // No backplate or glow behind the icon: the pill and dot under the
            // button are the whole focus cue, the way Windows 11 keeps the button
            // itself flat.
            if (!incoming) {
                if (!drawAppIcon(area, app.icon, app.wmClass, 5.f, float(appear))) {
                    drawAppTile(area, app.name, 5.f, tileTint(app.name), false);
                }
            }
        } else {
            if (!w) continue;
            active = (w == focused) && !w->minimized;
            running = true;
            const double mag = i < taskScale.size() ? taskScale[i] : 1.0;
            const double restGrow = (active ? 1.05 : 1.0) *
                                    (0.82 + 0.18 * appear) * (1.0 - 0.07 * press);
            const int restSide =
                std::max(4, int(std::lround(metrics::taskIconSize() * restGrow)));
            const int side = std::max(4, int(std::lround(restSide * mag)));
            const int up = (side - restSide) / 2;
            const Rect iconArea{it.rect.x + (it.rect.w - side) / 2 + shift,
                                it.rect.y + (it.rect.h - side) / 2 - int(std::lround(g)) - up,
                                side, side};
            // No backplate or glow on the focused button: the pill and dot carry the
            // state, and the icon's own lift is the whole hover response.
            const AppEntry* entry = appForWindow(w);
            if (w->iconTex && w->iconW > 0) {
                comp.drawTex(w->iconTex, iconArea, 4.f, Color{1.f, 1.f, 1.f, 1.f},
                             float(appear), true, true);
            } else if (!drawAppIcon(iconArea,
                                    entry && !entry->icon.empty() ? entry->icon : w->appName,
                                    entry && !entry->wmClass.empty() ? entry->wmClass : w->appName,
                                    5.f, float(appear))) {
                drawAppTile(iconArea, w->title, 5.f, tileTint(w->title), false);
            }
        }

        // The running indicator on the bottom edge of the button. The focused app
        // gets a wide, accent pill; every other running window -- including a
        // minimized one -- gets a small dot. A pinned launcher that is not running
        // shows nothing at all, the way Windows 11 does.
        const double pw = i < taskPill.size() ? taskPill[i] : 0.0;
        if (pw > 0.01 && appear > 0.01) {
            const int cxx = it.rect.x + it.rect.w / 2 + shift;
            const int by = bar.bottom() - 6 - int(std::lround(press * 1.5));
            if (active) {
                const int iw = 16, ph = 4;
                const Rect pill{cxx - iw / 2, by, iw, ph};
                const Color ic = theme::kAccent;
                // A short, faint copy underneath is enough to read as a glow, which is
                // what makes the focused app's indicator look lit rather than painted.
                comp.drawRect(pill.inflated(2), float(ph) * 0.5f + 2.f, ic, 0.22f);
                comp.drawRect(pill, float(ph) * 0.5f, ic, float(appear));
            } else {
                const int ds = 6;
                const Rect dot{cxx - ds / 2, by + 1, ds, ds};
                const Color ic = mixColor(theme::kTextDim, theme::kTextMuted, float(g));
                comp.drawRect(dot, float(ds) * 0.5f, ic, float(appear));
            }
        }
        (void)running;
    }

    time_t now = time(nullptr);
    struct tm lt {};
    localtime_r(&now, &lt);
    char hhmm[16] = {0};
    char dateStr[24] = {0};
    strftime(hhmm, sizeof hhmm, "%H:%M", &lt);
    strftime(dateStr, sizeof dateStr, "%d/%m/%Y", &lt);
    const int right = clockRect.right();
    // The clock is a two-line stack, centred in the bar rather than hung off fixed
    // offsets, so it stays in the middle when the bar is dragged thicker or thinner.
    // Both lines scale with the bar so a 96px taskbar does not keep 13px text.
    const int clockScale = std::clamp(metrics::taskbarH / metrics::kTaskbarDefaultH, 1, 2);
    const int timePx = 13 * clockScale;
    const int datePx = 11 * clockScale;
    const int gap = 5 * clockScale;
    const int top = y + (metrics::taskbarH - (timePx + gap + datePx)) / 2;
    // The whole cluster takes a hover wash, the way the tray does in Windows 11, so
    // the click target looks like it exists before it is pressed.
    if (clockHoverAnim > 0.001) {
        comp.drawRect(Rect{clockRect.x + 2, y + 4, clockRect.w - 4, metrics::taskbarH - 8},
                      4.f, theme::kItemHover, float(clockHoverAnim));
    }
    drawTextRight(hhmm, timePx, Weight::Regular, theme::kText, right, top);
    drawTextRight(dateStr, datePx, Weight::Regular, theme::kTextMuted, right, top + timePx + gap);

    if (showDesktopHoverAnim > 0.001)
        comp.drawRect(showDesktopRect, 2.f, theme::kItemHover, float(showDesktopHoverAnim));
    comp.drawRect(Rect{screenW - 3, y + 6, 2, metrics::taskbarH - 12}, 1.f, theme::kShellBorder);

    drawPinAccommodation();
}

// The accommodation for a launcher dropped from the Launchpad onto the taskbar:
// the carried icon flies from the release point into the new taskbar button,
// shrinking and fading into it, and the button then rings with one accent pulse.
void Manager::drawPinAccommodation() {
    const double now = nowMs();
    const int baseSide = std::max(4, int(std::lround(metrics::taskIconSize())));
    if (pinFlying) {
        const double p = clamp01((now - pinFly.start) / pinFly.ms);
        if (p < 1.0) {
            bool have = false;
            Rect to{};
            for (size_t i = 0; i < taskItems.size(); ++i) {
                if (taskItems[i].pin != pinFly.pin) continue;
                const TaskItem& it = taskItems[i];
                const double mag = i < taskScale.size() ? taskScale[i] : 1.0;
                const int glyph = std::max(4, int(std::lround(baseSide * mag)));
                const int shift = i < taskShift.size() ? taskShift[i] : 0;
                to = Rect{it.rect.x + (it.rect.w - glyph) / 2 + shift,
                          it.rect.y + (it.rect.h - glyph) / 2, glyph, glyph};
                have = true;
                break;
            }
            if (have) {
                const Rect box = lerpRect(pinFly.from, to, easeOutCubic(p));
                const float fade = p < 0.72 ? 1.0f : float(1.0 - (p - 0.72) / 0.28);
                for (int k = 3; k >= 1; --k) {
                    const int spread = 2 + 3 * k;
                    comp.drawRect(box.inflated(spread).moved(0, 2 + k),
                                  float(box.w) * 0.26f + float(spread), theme::kShadow,
                                  0.05f * fade);
                }
                const float ir = float(box.w) * 0.235f;
                if (!drawAppIcon(box, pinFly.icon, pinFly.wmClass, ir, fade))
                    drawAppTile(box, pinFly.name, ir, tileTint(pinFly.name), false);
            }
        }
    }
    // The brief ring that says the bar accepted the app, the same settle pulse
    // a Smart Apps folder plays after taking a launcher.
    if (pinAccept >= 0) {
        const double p = clamp01((now - pinAcceptAt) / 420.0);
        if (p < 1.0) {
            for (const TaskItem& it : taskItems) {
                if (it.pin != pinAccept) continue;
                const int grow = int(std::lround(2 + 7 * p));
                comp.drawRect(it.rect.inflated(grow), 10.f + float(grow),
                              theme::kAccentRing,
                              float(0.45 * (1.0 - p) * (1.0 - p)));
                break;
            }
        }
    }
}

void Manager::drawSnapPreview() {
    if (snapZonePreview == kSnapNone || snapPreviewAnim <= 0.001) return;
    const Rect inner = snapGeometry(snapZonePreview).inflated(4);
    if (inner.empty()) return;
    // The preview eases in as the zone arms and fades out once it is released.
    const float a = float(fluentEase(snapPreviewAnim));
    comp.drawRect(inner, 8.f, theme::kSnapFill, a);
    // One pixel accent outline: four thin rects, no ring primitive needed.
    const Color b = theme::kSnapBorder;
    comp.drawRect(Rect{inner.x, inner.y, inner.w, 1}, 1.f, b, a);
    comp.drawRect(Rect{inner.x, inner.bottom() - 1, inner.w, 1}, 1.f, b, a);
    comp.drawRect(Rect{inner.x, inner.y, 1, inner.h}, 1.f, b, a);
    comp.drawRect(Rect{inner.right() - 1, inner.y, 1, inner.h}, 1.f, b, a);
}

void Manager::layoutStartMenu() {
    appFiltered.clear();
    appRects.clear();
    appDotRects.clear();
    startPageBase = 0;
    startPageSize = 0;
    for (size_t i = 0; i < apps.size(); ++i) {
        if (!searchText.empty() && !containsFold(apps[i].searchKey, searchText)) continue;
        appFiltered.push_back(i);
    }
    // The grid honours the user's arrangement: apps the Launchpad has reordered
    // come out in that order, and everything that has never been dragged keeps
    // its scan order behind them (a stable sort, so within each group the scan
    // order -- usually alphabetical -- still holds). The persisted list only
    // ever names what moved, so a fresh install is findable without having to
    // win its way up the grid.
    if (!launchpadOrder.empty()) {
        std::stable_sort(appFiltered.begin(), appFiltered.end(), [&](int a, int b) {
            const auto rank = [&](int ai) -> size_t {
                const std::string& exec = apps[size_t(ai)].exec;
                for (size_t j = 0; j < launchpadOrder.size(); ++j)
                    if (launchpadOrder[j] == exec) return j;
                return size_t(-1);
            };
            return rank(a) < rank(b);
        });
    }

    // The launcher owns everything above the taskbar; the taskbar stays put so
    // its Start button can still toggle it.
    const int taskbarTop = screenH - metrics::taskbarH;
    startRect = Rect{0, 0, screenW, taskbarTop};

    // Top-centred search field, like the macOS Web launchpad: a rounded pill
    // sitting in a ~100px band, with the query centred until the user starts
    // typing.
    const int sw = std::min(260, screenW - 48);
    const int sh = 34;
    const int sy = std::clamp(screenH / 22, 18, 40);
    searchRect = Rect{(screenW - sw) / 2, sy, sw, sh};

    // A plain four-column grid, the way the macOS Web launchpad lays its apps
    // out: 90% of the screen wide, 25% per cell, big icons with a name below.
    const int cols = metrics::kLaunchCols;
    const int cellW = std::max(1, screenW * 90 / 100 / cols);
    const int icon = std::clamp(std::min(cellW - 32, screenH / 8), metrics::kLaunchIconMin,
                                metrics::kLaunchIcon);
    const int cellH = icon + metrics::kLaunchLabelH + metrics::kLaunchRowGap;

    const int gridTop = searchRect.bottom() + 18;
    const int gridBottom = taskbarTop - metrics::kLaunchDotsH;
    // Four rows to a page, the macOS Web grid; a short screen takes fewer.
    const int rows = std::clamp((gridBottom - gridTop) / cellH, 1, 4);
    startPageSize = size_t(cols) * size_t(rows);

    const size_t total = appFiltered.size();
    startPageCount = std::max(1, int((total + startPageSize - 1) / startPageSize));
    if (startPage >= startPageCount) startPage = startPageCount - 1;
    if (startPage < 0) startPage = 0;
    startPageBase = size_t(startPage) * startPageSize;

    // Centre the grid block; a short last page stays top-aligned inside it,
    // exactly like Launchpad.
    const int gridW = cols * cellW;
    const int gridH = rows * cellH;
    const int gx = (screenW - gridW) / 2;
    const int gy = gridTop + ((gridBottom - gridTop) - gridH) / 2;
    // Kept so drawStartMenu can lay out any page while the field slides, not just
    // the page this layout produced rects for.
    launchCols = cols;
    launchCellW = cellW;
    launchCellH = cellH;
    launchGridX = gx;
    launchGridTop = gy;
    const size_t base = startPageBase;
    const size_t onPage = total > base ? std::min(startPageSize, total - base) : 0;
    for (size_t i = 0; i < onPage; ++i) {
        const int cx = int(i) % cols;
        const int cy = int(i) / cols;
        appRects.push_back(Rect{gx + cx * cellW, gy + cy * cellH, cellW, cellH});
    }

    // Page dots, only with more than one page and while not searching (a search
    // is always a single short list).
    if (startPageCount > 1 && searchText.empty()) {
        const int gap = 18;
        const int span = (startPageCount - 1) * gap;
        const int dx = (screenW - span) / 2;
        const int dy = taskbarTop - metrics::kLaunchDotsH / 2 - 2;
        for (int p = 0; p < startPageCount; ++p) {
            appDotRects.push_back(Rect{dx + p * gap - 7, dy - 7, 14, 14});
        }
    }
}

void Manager::drawStartMenu() {
    layoutStartMenu();
    // Master progress, straight from the spring. macOS Web plays the whole
    // launchpad in with a single transition: everything fades from 0 to 1 while
    // scaling from 1.2 down to 1, so every element is drawn scaled about the
    // centre of the field rather than growing out of its own source.
    const double f = clamp01(startAnim);
    if (f <= 0.001) return;
    const float a = float(f);
    const double scale = 1.0 + 0.2 * (1.0 - f);
    const double ccx = screenW * 0.5;
    const double ccy = startRect.h * 0.5;
    const auto sx = [&](int v) { return int(std::lround(ccx + (v - ccx) * scale)); };
    const auto sy = [&](int v) { return int(std::lround(ccy + (v - ccy) * scale)); };
    const auto scaled = [&](const Rect& r) {
        return Rect{sx(r.x), sy(r.y), int(std::lround(r.w * scale)),
                    int(std::lround(r.h * scale))};
    };

    // Backdrop: the macOS Web launchpad effect verbatim -- `backdrop-filter:
    // blur(25px)` over a fully transparent surface. The acrylic runs at zero
    // tint, no border and saturation 1, so all that is left is the wallpaper
    // blurred behind the grid with nothing dimming it down.
    comp.drawAcrylic(startRect, 0.f, theme::kLaunchTint, 0.0f, Color{0.f, 0.f, 0.f, 0.f}, a,
                     1.0f);

    // Search field: a small bordered pill. The placeholder is centred until the
    // user types, then the query is left-aligned after the magnifier, exactly as
    // the CSS `input:focus { text-align: left }` does.
    const Rect search = scaled(searchRect);
    // A fully rounded pill: the hairline is painted as a filled pill and the wash
    // is laid back over it inset by the stroke, so the corners stay perfectly
    // round instead of the four straight edges of the old box.
    const float pillR = search.h * 0.5f;
    const float stroke = std::max(1.f, std::round(search.h * 0.09f));
    comp.drawRect(search, pillR, theme::kLaunchSearchBorder, a);
    comp.drawRect(search.inflated(-int(std::lround(stroke))), pillR - stroke,
                  theme::kLaunchSearch, a);
    const int glyph = 15;
    const int padX = 10;
    drawSearchGlyph(Rect{search.x + padX, search.y + (search.h - glyph) / 2, glyph, glyph},
                    theme::kLaunchSearchText);
    {
        const std::string label =
            searchText.empty() ? std::string(i18n::tr("Search")) : searchText;
        const Color col = searchText.empty() ? theme::kLaunchSearchText : theme::kLaunchLabel;
        const int maxW = search.w - 2 * padX - glyph - 10;
        const TextTex t = text.get(ellipsize(text, label, 13, maxW), 13, Weight::Regular);
        if (t.tex) {
            const int tx = searchText.empty() ? search.x + (search.w - t.w) / 2
                                              : search.x + padX + glyph + 8;
            comp.drawText(t, Rect{tx, search.y + (search.h - t.h) / 2, t.w, t.h}, col, a);
        }
    }

    // The app grid. It is drawn from launchPageOffset rather than straight from
    // startPage so that a swipe drags the field with the pointer and then settles:
    // while a page is moving, the one leaving and the one arriving are both on
    // screen, sliding together, exactly as the tablet home screen turns a page.
    const int stride = std::max(1, launchCellW * launchCols);
    const double off = launchPageOffset;
    const int basePage = int(std::floor(off));
    const double frac = off - double(basePage);
    const int whole = int(std::lround(-frac * stride));
    const auto drawPage = [&](int page, int dx) {
        if (page < 0 || page >= startPageCount) return;
        const size_t base = size_t(page) * startPageSize;
        const size_t total = appFiltered.size();
        const size_t onPage = total > base ? std::min(startPageSize, total - base) : 0;
        // Mid-swipe (or mid-turn) the tiles are drawn straight from the strip;
        // settled on the current page they come from the spring cells instead,
        // so a reorder drag's parting and the settle after a drop are what the
        // eyes follow. Only the current page has springs -- the pages that slide
        // in a turn are the ones filling the strip.
        const bool reflow = onPage == launchTileDraw.size() && startPage == page &&
                            !launchSwipe && std::abs(off - double(page)) < 1e-6;
        for (size_t i = 0; i < onPage; ++i) {
            const int cx = int(i) % launchCols;
            const int cy = int(i) / launchCols;
            const Rect raw{launchGridX + cx * launchCellW, launchGridTop + cy * launchCellH,
                           launchCellW, launchCellH};
            if (startOpen && launchDragMoving && int(i) == launchDragTile) continue;  // drawn last
            const Rect cell = reflow && i < launchTileDraw.size() ? launchTileDraw[i] : raw;
            const AppEntry& e = apps[appFiltered[base + i]];
            const int icon = std::clamp(std::min(cell.w - 32, screenH / 8),
                                        metrics::kLaunchIconMin, metrics::kLaunchIcon);
            const Rect box = scaled(Rect{cell.x + (cell.w - icon) / 2, cell.y, icon, icon});

            const double hav = i < appHover.size() ? appHover[i] : 0.0;
            if (hav > 0.001) {
                const int pad = std::max(4, box.w / 8);
                comp.drawRect(Rect{box.x - pad + dx, box.y - pad, box.w + 2 * pad, box.h + 2 * pad},
                              float(box.w) * 0.30f, theme::kLaunchHover, a * float(hav));
            }
            const Rect ibox{box.x + dx, box.y, box.w, box.h};
            if (!drawAppIcon(ibox, e.icon, e.wmClass, float(ibox.w) * 0.24f, a)) {
                drawAppTile(ibox, e.name, float(ibox.w) * 0.24f, tileTint(e.name), false);
            }
            const TextTex t =
                text.get(ellipsize(text, e.name, 15, cell.w - 12), 15, Weight::Regular);
            if (!t.tex) continue;
            const Rect label = scaled(
                Rect{cell.x + (cell.w - t.w) / 2, cell.y + icon + 6, t.w, t.h});
            // A one pixel shadow keeps the white label legible over a light patch.
            comp.drawText(t, Rect{label.x + dx + 1, label.y + 1, label.w, label.h},
                          theme::kLaunchLabelShadow, a);
            comp.drawText(t, Rect{label.x + dx, label.y, label.w, label.h},
                          theme::kLaunchLabel, a);
        }
    };
    if (launchSwipe || std::abs(frac) > 0.001) {
        // The field is one connected strip: the page under the finger follows
        // it exactly, and the next page always sits one stride further on, so
        // the two sets of icons keep a constant separation while they slide --
        // a rigid turn, which is what makes the release glide into the next
        // page without any re-passing. (An arriving offset of (1-frac)*stride,
        // as here, walks the incoming set through the middle of the field and
        // out the other side of a half-drag, so the two pages crossed.)
        drawPage(basePage, whole);
        drawPage(frac > 0.0 ? basePage + 1 : basePage - 1, whole + stride);
    } else {
        drawPage(basePage, 0);
    }

    // The carried tile is painted above the whole page, like the desktop icon in
    // hand: it swells and casts a soft shadow so it reads as being held over the
    // grid rather than painted into it. It is the tile that reappears from the
    // reflow skips above, at the pointer rather than at any slot.
    if (startOpen && launchDragMoving && launchDragTile >= 0 &&
        size_t(launchDragTile) < appRects.size()) {
        const size_t gi = startPageBase + size_t(launchDragTile);
        if (gi < appFiltered.size()) {
            const AppEntry& e = apps[appFiltered[gi]];
            const double lift = std::clamp(launchTileLift.value, 0.0, 1.4);
            const Rect cell = appRects[size_t(launchDragTile)];
            const int icon0 = std::clamp(std::min(cell.w - 32, screenH / 8),
                                         metrics::kLaunchIconMin, metrics::kLaunchIcon);
            const int grow = int(std::lround(double(icon0) * 0.10 * lift));
            const int icon = std::clamp(icon0 + grow, metrics::kLaunchIconMin,
                                        metrics::kLaunchIcon);
            const Rect box = scaled(Rect{launchDragPosX + (cell.w - icon) / 2, launchDragPosY,
                                         icon, icon});
            if (lift > 0.001) {
                constexpr int kLayers = 5;
                for (int s = kLayers; s >= 1; --s) {
                    const float tt = float(s) / float(kLayers);
                    const float sh = float(0.30 * lift) * (1.0f - tt) * (1.0f - tt);
                    const int spread = int(std::lround(2.0 + 8.0 * tt));
                    comp.drawRect(Rect{box.x - spread, box.y - spread + int(std::lround(4.0 * lift)),
                                       box.w + 2 * spread, box.h + 2 * spread},
                                  10.f + float(spread), theme::kShadow, sh);
                }
            }
            if (!drawAppIcon(box, e.icon, e.wmClass, float(box.w) * 0.24f, a)) {
                drawAppTile(box, e.name, float(box.w) * 0.24f, tileTint(e.name), false);
            }
            const TextTex t = text.get(ellipsize(text, e.name, 15, cell.w - 12), 15,
                                       Weight::Regular);
            if (t.tex) {
                const Rect label = scaled(Rect{launchDragPosX + (cell.w - t.w) / 2,
                                               launchDragPosY + icon + 6, t.w, t.h});
                comp.drawText(t, Rect{label.x + 1, label.y + 1, label.w, label.h},
                              theme::kLaunchLabelShadow, a);
                comp.drawText(t, Rect{label.x, label.y, label.w, label.h}, theme::kLaunchLabel,
                              a);
            }
        }
    }

    if (appFiltered.empty()) {
        drawTextCentered(i18n::tf("No apps match \u201c%s\u201d", searchText.c_str()), 15,
                         Weight::Regular,
                         theme::kLaunchSearchText,
                         Rect{0, searchRect.bottom() + 40, screenW, 40});
    }

    // Page dots: the current dot and any hovered dot grow and brighten smoothly.
    for (size_t p = 0; p < appDotRects.size(); ++p) {
        const bool active = int(p) == startPage;
        const double dv = p < dotHover.size() ? dotHover[p] : 0.0;
        const int r = std::max(1, int(std::lround(active ? 4.0 : lerp(3.0, 4.0, dv))));
        const Rect& d = appDotRects[p];
        const int cx = sx(d.x + d.w / 2), cy = sy(d.y + d.h / 2);
        const Color col =
            mixColor(theme::kLaunchDot, theme::kLaunchDotActive, active ? 1.f : float(dv));
        comp.drawRect(Rect{cx - r, cy - r, 2 * r, 2 * r}, float(r), col, a);
    }
}

// The app tile carried out of the Launchpad after the launcher closed for the
// drag. It sits under the pointer over the real desktop, with the same lifted
// shadow the in-launcher carried tile wears, until the release drops it.
void Manager::drawLaunchDragGhost() {
    if (launchDragApp < 0 || launchDragApp >= int(apps.size())) return;
    const AppEntry& e = apps[size_t(launchDragApp)];
    const int cellW = std::max(1, launchCellW);
    const int icon0 = std::clamp(std::min(cellW - 32, screenH / 8), metrics::kLaunchIconMin,
                                 metrics::kLaunchIcon);
    const int grow = int(std::lround(double(icon0) * 0.10));
    const int icon = std::clamp(icon0 + grow, metrics::kLaunchIconMin, metrics::kLaunchIcon);
    const Rect box{launchDragPosX + (cellW - icon) / 2, launchDragPosY, icon, icon};
    constexpr int kLayers = 5;
    for (int s = kLayers; s >= 1; --s) {
        const float tt = float(s) / float(kLayers);
        const float sh = 0.30f * (1.0f - tt) * (1.0f - tt);
        const int spread = int(std::lround(2.0 + 8.0 * tt));
        comp.drawRect(Rect{box.x - spread, box.y - spread + 4, box.w + 2 * spread,
                           box.h + 2 * spread},
                      10.f + float(spread), theme::kShadow, sh);
    }
    if (!drawAppIcon(box, e.icon, e.wmClass, float(box.w) * 0.24f, 1.0f)) {
        drawAppTile(box, e.name, float(box.w) * 0.24f, tileTint(e.name), false);
    }
    const TextTex t = text.get(ellipsize(text, e.name, 15, cellW - 12), 15, Weight::Regular);
    if (t.tex) {
        const Rect label{launchDragPosX + (cellW - t.w) / 2, launchDragPosY + icon + 6, t.w, t.h};
        comp.drawText(t, Rect{label.x + 1, label.y + 1, label.w, label.h},
                      theme::kLaunchLabelShadow, 1.0f);
        comp.drawText(t, label, theme::kLaunchLabel, 1.0f);
    }
}

void Manager::drawContextMenu() {
    // A ring menu with no rows at all (no recents) still shows its greeting.
    if (contextItems.empty() && !contextRing) return;
    const double eased = fluentEase(contextAnim);
    if (eased <= 0.001) return;
    const float a = float(eased);
    const int itemH = 32;
    const int pad = contextRing ? 8 : 6;
    // The ring menu pops out of the ring button exactly the way Control Centre pops
    // out of the clock: a 0.86 -> 1.0 zoom about the button under the pointer, with
    // the whole panel fading in as it grows, reversed cleanly on dismissal. Rects
    // scale and glyphs keep their size, which is what drawControlCenter does too.
    // The plain context flyout keeps its own drop-and-settle, so its zoom is 1.0
    // and grow() is the identity.
    const float zoom = contextRing ? 0.86f + 0.14f * float(eased) : 1.0f;
    const float ax = float(circleButtonRect.x + circleButtonRect.w / 2);
    const float ay = float(circleButtonRect.y + circleButtonRect.h / 2);
    const auto grow = [&](const Rect& r) {
        if (zoom >= 0.999f) return r;
        const float cx = float(r.x + r.w / 2), cy = float(r.y + r.h / 2);
        const float w = float(r.w) * zoom, h = float(r.h) * zoom;
        return Rect{int(std::lround(cx - w / 2 + (ax - cx) * (1.f - zoom))),
                    int(std::lround(cy - h / 2 + (ay - cy) * (1.f - zoom))),
                    int(std::lround(w)), int(std::lround(h))};
    };
    // A hairline must stay one pixel tall however far the panel is zoomed out, so
    // it rides grow() for its position and width only.
    const auto growHairline = [&](const Rect& r) {
        const Rect g = grow(r);
        return Rect{g.x, g.y, g.w, 1};
    };
    // The flyout drops the last few pixels into place as it fades in, the way
    // Windows 11 menus do, and reverses cleanly when it is dismissed. The ring menu
    // zooms instead of sliding, so it takes no dy.
    const int dy = contextRing ? 0 : int(std::lround(-8.0 * (1.0 - eased)));
    // The ring menu's height is already settled by layoutRingMenu (it depends on
    // how many rows the recent grid needs), so the panel reads it back rather
    // than recomputing it from the item list.
    const Rect panel = grow(Rect{contextRect.x, contextRect.y + dy, contextRect.w,
                                 contextRing ? contextRect.h
                                             : int(contextItems.size()) * itemH + 2 * pad});
    if (contextRing) {
        // The ring menu wears the taskbar's frosted surface -- the same tint,
        // tint amount, saturate() and hairline -- so the two read as one
        // material. A soft shadow lifts it off the desktop. The corner rides the
        // zoom, the way drawControlCenter scales its panel radius.
        const float radius = float(metrics::kFlyoutRadius) * zoom;
        for (int i = 8; i >= 1; --i) {
            const float t = float(i) / 8.0f;
            comp.drawRect(panel.inflated(i), radius + float(i), theme::kShadow,
                          0.22f * a * (1.0f - t) * (1.0f - t));
        }
        comp.drawAcrylic(panel, radius, theme::kTaskbarTint, theme::kTaskbarTintOpacity,
                         theme::kShellLine, a, theme::kTaskbarSaturate);
    } else {
        comp.drawAcrylic(panel, float(metrics::kFlyoutRadius), theme::kFlyoutTint, 0.90f,
                         theme::kShellBorder, a);
    }

    int top = panel.y + pad;
    if (contextRing) {
        // The greeting reads the clock at draw time, so it is right for however
        // long the shell has been up, not just for the moment it started. Medium,
        // not Bold: the bundled font has no real bold face and the synthesized
        // one smears at small sizes, which is what made this text look blurred.
        time_t now = time(nullptr);
        struct tm lt {};
        localtime_r(&now, &lt);
        const int hour = lt.tm_hour;
        const char* greet = hour < 5    ? i18n::tr("Good night")
                            : hour < 12 ? i18n::tr("Good morning")
                            : hour < 17 ? i18n::tr("Good afternoon")
                            : hour < 22 ? i18n::tr("Good evening")
                                        : i18n::tr("Good night");
        drawTextAt(ellipsize(text, greet, 18, panel.w - 32), 18, Weight::Medium, theme::kText,
                   panel.x + 16, panel.y + 14);
        char dateStr[48] = {0};
        strftime(dateStr, sizeof dateStr, "%A, %d %B", &lt);
        drawTextAt(ellipsize(text, dateStr, 12, panel.w - 32), 12, Weight::Regular,
                   theme::kTextMuted, panel.x + 16, panel.y + 44);
        // A hairline separates the greeting from the list, so the rows read as a
        // separate group rather than as part of the header.
        comp.drawRect(Rect{panel.x + 10, panel.y + metrics::kRingHeaderH - 1, panel.w - 20, 1},
                      0.f, theme::kShellBorder, a * 0.8f);
        top = panel.y + metrics::kRingHeaderH;
    }

    if (contextRing) {
        // Recent apps are a grid of bare icons -- the same squares the taskbar and
        // Launchpad use -- rather than a list of names, so the menu is scanned at a
        // glance. Every cell was placed by layoutRingMenu. When there are no
        // recents yet the empty grid gets its own short note.
        if (contextRecents.empty()) {
            drawTextCentered(i18n::tr("No recent apps"), 13, Weight::Regular, theme::kTextDim,
                             Rect{panel.x, top, panel.w, ringGridH});
        }
        for (size_t i = 0; i < contextRecents.size() && i < ringRecentRects.size(); ++i) {
            const Rect cell = grow(ringRecentRects[i]);
            const double hv = i < ctxHover.size() ? ctxHover[i] : 0.0;
            if (hv > 0.001)
                comp.drawRect(cell.inflated(-10), 12.f, theme::kItemHover, float(hv) * a);
            const AppEntry& app = contextRecents[i];
            const int icon = metrics::kRingIcon;
            const Rect ibox{cell.x + (cell.w - icon) / 2, cell.y + (cell.h - icon) / 2,
                            icon, icon};
            if (!drawAppIcon(ibox, app.icon, app.wmClass, float(icon) * 0.22f, float(a)))
                drawAppTile(ibox, app.name, float(icon) * 0.22f, tileTint(app.name), false);
        }

        // Recent files sit between the app grid and the power row: a caption over
        // one row per file, each a small icon with the name beside it. Unlike the
        // apps, files cannot be scanned from a bare icon, so the name is the point
        // of the row. layoutRingMenu hides the section entirely when there are
        // none, so the menu reads exactly as it always read before any file was
        // opened.
        if (ringFilesShown > 0 && !ringFileRects.empty()) {
            comp.drawRect(growHairline(Rect{contextRect.x + 10,
                                            ringFilesLabelTop - 5,
                                            contextRect.w - 20, 1}),
                          0.f, theme::kShellBorder, a * 0.8f);
            drawTextAt(i18n::tr("Recent files"), 11, Weight::Medium, theme::kTextMuted,
                       panel.x + 16,
                       panel.y + (ringFilesLabelTop - contextRect.y) + 4);
        }
        for (size_t i = 0; i < ringFileRects.size() && i < size_t(ringFilesShown); ++i) {
            const Rect cell = grow(ringFileRects[i]);
            const size_t idx = contextRecents.size() + i;
            const double hv = idx < ctxHover.size() ? ctxHover[idx] : 0.0;
            if (hv > 0.001) comp.drawRect(cell.inflated(-4), 6.f, theme::kItemHover, float(hv) * a);
            const RecentFile& file = contextFiles[i];
            const int icon = 22;
            const Rect ibox{cell.x + 10, cell.y + (cell.h - icon) / 2, icon, icon};
            if (!drawAppIcon(ibox, file.icon, std::string(), float(icon) * 0.22f, float(a))) {
                const char* fb = file.isDir ? "folder" : "text-plain";
                if (!drawAppIcon(ibox, fb, std::string(), float(icon) * 0.22f, float(a)))
                    drawAppTile(ibox, file.name, float(icon) * 0.22f, tileTint(file.name), false);
            }
            const Color col = mixColor(theme::kTextMuted, theme::kText, float(hv));
            drawTextAt(ellipsize(text, file.name, 13, cell.w - icon - 28), 13, Weight::Regular,
                       col, cell.x + icon + 20, cell.y + (cell.h - 18) / 2);
        }

        // A hairline separates the last section from the power row, so the two
        // read as distinct groups the way the greeting does from the grid.
        if (!ringPowerRects.empty()) {
            // contextRect, not the grown panel: grow() needs the unscaled span, and
            // for the ring the two differ by exactly that zoom.
            comp.drawRect(growHairline(Rect{contextRect.x + 10, ringPowerRects[0].y - 5,
                                            contextRect.w - 20, 1}),
                          0.f, theme::kShellBorder, a * 0.8f);
        }

        // The power row, in the order runRingPower() switches on. The glyphs are
        // Lucide, the same set the Control Centre is drawn against, so the two
        // surfaces agree about what "sleep" and "restart" look like.
        static const char* const kPowerGlyph[metrics::kRingPowerCount] = {
            "lucide-moon", "lucide-log-out", "lucide-rotate-cw", "lucide-power"};
        const char* const kPowerLabel[metrics::kRingPowerCount] = {
            i18n::tr("Sleep"), i18n::tr("Log out"), i18n::tr("Restart"), i18n::tr("Power")};
        for (size_t i = 0; i < ringPowerRects.size() && i < metrics::kRingPowerCount; ++i) {
const Rect cell = grow(ringPowerRects[i]);
            const size_t idx = contextRecents.size() + size_t(ringFilesShown) + i;
            const double hv = idx < ctxHover.size() ? ctxHover[idx] : 0.0;
            const int glyph = std::max(16, metrics::kRingIcon - 22);
            const Rect ibox{cell.x + (cell.w - glyph) / 2, cell.y + 9, glyph, glyph};
            // A disc behind the glyph, sized to sit between the glyph and its
            // label -- the label must never run into the circle. With Liquid
            // Glass on, the disc is a real glass button: it refracts the ring
            // panel under it and brightens on hover, exactly like the Control
            // Centre buttons. The flat wash remains for the non-glass theme.
            const int d = glyph + 4;
            const Rect disc{cell.x + (cell.w - d) / 2, ibox.y + (glyph - d) / 2, d, d};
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
                gp.cornerRadius = float(d) * 0.5f;
                gp.opacity = a;
                gp.shadowOpacity = glass.shadowOpacity * 0.35f;
                gp.button = true;
                gp.hovered = hv > 0.01;
                comp.drawLiquidGlass(disc, gp);
            } else {
                comp.drawRect(disc, float(d) * 0.5f,
                              mixColor(theme::kRingGlyph, theme::kRingGlyphHover, hv), a);
            }
            if (!drawAppIcon(ibox, kPowerGlyph[i], kPowerGlyph[i], float(glyph) * 0.22f,
                             float(a), IconTheme::Shell))
                drawAppTile(ibox, kPowerLabel[i], float(glyph) * 0.22f,
                            tileTint(kPowerLabel[i]), false);
            drawTextCentered(kPowerLabel[i], 12, Weight::Regular,
                             mixColor(theme::kTextMuted, theme::kText, float(hv)),
                             Rect{cell.x, ibox.bottom() + 3, cell.w, 15});
        }
        return;
    }

    for (size_t i = 0; i < contextItems.size(); ++i) {
        const Rect item{panel.x + pad, top + int(i) * itemH, panel.w - 2 * pad, itemH};
        const double hv = i < ctxHover.size() ? ctxHover[i] : 0.0;
        if (hv > 0.001) comp.drawRect(item, 4.f, theme::kItemHover, float(hv) * a);
        const Color col = mixColor(theme::kTextIdle, theme::kText, float(hv));
        drawTextAt(contextItems[i], 13, Weight::Regular, col, item.x + 14,
                   item.y + (item.h - 18) / 2);
        // The Widgets row advertises the submenu it opens.
        if (contextSubmenuRow >= 0 && int(i) == contextSubmenuRow && !contextSubmenu)
            drawTextRight("\u203A", 17, Weight::Regular, theme::kTextMuted, item.right() - 12,
                          item.y + (item.h - 20) / 2);
    }

    // The Widgets submenu, drawn beside the row that opened it. It shares the
    // flyout's material and row geometry, so it reads as the same menu grown a
    // branch rather than a second, unrelated surface.
    if (contextSubmenu && !contextSubRows.empty()) {
        const Rect sub{contextSubRect.x, contextSubRect.y + dy, contextSubRect.w,
                       contextSubRect.h};
        comp.drawAcrylic(sub, float(metrics::kFlyoutRadius), theme::kFlyoutTint, 0.92f,
                         theme::kShellBorder, a);
        static const char* const kKindNames[] = {"Clock", "Battery", "Calendar", "Weather",
                                                 "Digital Clock", "Smart Apps"};
        for (size_t i = 0; i < contextSubRows.size(); ++i) {
            Rect row = contextSubRows[i];
            row.y += dy;
            const bool gallery = i == 6;
            // A hairline keeps the gallery apart from the cards themselves.
            if (gallery)
                comp.drawRect(Rect{row.x + 6, row.y - 1, row.w - 12, 1}, 0.f,
                              theme::kShellBorder, a * 0.8f);
            if (int(i) == contextSubHover)
                comp.drawRect(row, 4.f, theme::kItemHover, a);
            const std::string label =
                gallery ? i18n::tr("Widget Gallery")
                        : i18n::tr(kKindNames[std::min<size_t>(i, 5)]);
            drawTextAt(label, 13, Weight::Regular,
                       int(i) == contextSubHover ? theme::kText : theme::kTextIdle,
                       row.x + 14, row.y + (row.h - 18) / 2);
        }
    }
}

void Manager::drawStats() {
    const Rect box{12, 12, 340, 128};
    comp.drawRect(box, 6.f, theme::kFlyoutTint, 0.93f);
    comp.drawRect(box, 6.f, theme::kShellBorder, 1.0f);
    char line[220];
    snprintf(line, sizeof line, "%d fps   frame %.2f ms   vsync %s (interval %d)",
             comp.sampledFps(), comp.lastFrameSeconds() * 1000.0,
             comp.vsyncActive() ? "on" : "off", comp.swapInterval());
    drawTextAt(line, 12, Weight::Regular, theme::kText, box.x + 12, box.y + 10);
    if (comp.hasTimerQuery()) {
        snprintf(line, sizeof line, "cpu %.2f ms   gpu %.2f ms",
                 comp.cpuFrameMs(), comp.gpuFrameMs());
    } else {
        snprintf(line, sizeof line, "cpu %.2f ms   gpu n/a", comp.cpuFrameMs());
    }
    drawTextAt(line, 11, Weight::Regular, theme::kTextMuted, box.x + 12, box.y + 32);
    snprintf(line, sizeof line, "%ld draw call(s)/frame   %s", comp.drawCallsLastFrame(),
             comp.rendererName().c_str());
    drawTextAt(line, 11, Weight::Regular, theme::kTextMuted, box.x + 12, box.y + 52);
    snprintf(line, sizeof line, "prims fill=%ld acrylic=%ld win=%ld tex=%ld grad=%ld arc=%ld",
             comp.drawsByMode()[0], comp.drawsByMode()[1], comp.drawsByMode()[2],
             comp.drawsByMode()[3], comp.drawsByMode()[4], comp.drawsByMode()[5]);
    drawTextAt(line, 11, Weight::Regular, theme::kTextMuted, box.x + 12, box.y + 72);
    snprintf(line, sizeof line, "%zu window(s) | texture_from_pixmap %s | font %s",
             clients.size(), comp.hasTextureFromPixmap() ? "yes" : "MISSING", text.family().c_str());
    drawTextAt(line, 11, Weight::Regular, theme::kTextMuted, box.x + 12, box.y + 92);
    snprintf(line, sizeof line, "drag: %s   focus: %s", dragClient ? (dragIsMove ? "move" : "resize") : "idle",
             focused ? focused->title.c_str() : "none");
    drawTextAt(line, 11, Weight::Regular, theme::kTextMuted, box.x + 12, box.y + 112);
}

// The Alt-Tab switcher: a row of live window thumbnails with the selection
// centred, exactly like Windows 11.
void Manager::drawAltTab() {
    const double eased = fluentEase(altTabAnim);
    if (eased <= 0.001) return;
    const float a = float(eased);

    // The list can change while the switcher is open (a window may die).
    altTabOrder.erase(std::remove_if(altTabOrder.begin(), altTabOrder.end(),
                                     [this](Client* c) { return find(c->id) != c; }),
                      altTabOrder.end());
    const int n = int(altTabOrder.size());
    if (n <= 0) return;
    if (altTabIndex >= n) altTabIndex = n - 1;
    if (altTabIndex < 0) altTabIndex = 0;

    const int shown = std::min(n, 5);
    const int cardW = 200, cardH = 148, gap = 10;
    const int totalW = shown * cardW + (shown - 1) * gap;
    const int x0 = (screenW - totalW) / 2;
    const int y0 = (screenH - cardH) / 2 - 24;

    comp.drawRect(Rect{0, 0, screenW, screenH}, 0.f, theme::kDesktopBlur, 0.55f * a);

    int start = clampi(altTabIndex - shown / 2, 0, n - shown);
    for (int i = 0; i < shown; ++i) {
        const int idx = start + i;
        Client* c = altTabOrder[size_t(idx)];
        const Rect card{x0 + i * (cardW + gap), y0, cardW, cardH};
        const bool selected = idx == altTabIndex;
        comp.drawAcrylic(card, 8.f, theme::kCardTint, 0.86f,
                         selected ? theme::kAccentRing : theme::kShellBorder, a);
        const Rect thumb{card.x + 8, card.y + 8, cardW - 16, cardH - 44};
        if (c->tex.valid()) {
            comp.drawTex(c->tex.tex, thumb, 4.f, Color{1.f, 1.f, 1.f, 1.f}, a, true, c->tex.alpha);
        } else {
            drawAppTile(thumb, c->title, 4.f, tileTint(c->title), false);
        }
        drawTextCentered(ellipsize(text, c->title, 12, cardW - 24), 12, Weight::Regular,
                         selected ? theme::kText : theme::kTextIdle,
                         Rect{card.x + 10, card.y + cardH - 30, cardW - 20, 22});
    }
    drawTextCentered(i18n::tr("Release Alt to switch"), 12, Weight::Regular, theme::kTextMuted,
                     Rect{0, y0 + cardH + 16, screenW, 20});
}

// Task View (Super+Tab): a grid of live thumbnails of every open window.
void Manager::drawTaskView() {
    const double eased = fluentEase(taskViewAnim);
    if (eased <= 0.001) return;
    const float a = float(eased);
    comp.drawRect(Rect{0, 0, screenW, screenH}, 0.f, theme::kDesktopBlur, 0.62f * a);

    altTabOrder.clear();
    if (focused) altTabOrder.push_back(focused);
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->alive || c->isDock || c->isDesktop || c->skipTaskbar) continue;
        if (c == focused) continue;
        altTabOrder.push_back(c);
    }
    taskViewRects.clear();
    if (altTabOrder.empty()) {
        drawTextCentered(i18n::tr("No open windows"), 16, Weight::Regular, theme::kTextMuted,
                         Rect{0, 0, screenW, screenH});
        return;
    }

    const int n = int(altTabOrder.size());
    const int cols = n <= 1 ? 1 : (n <= 4 ? 2 : 3);
    const int rows = (n + cols - 1) / cols;
    const int gap = 24;
    const int marginX = 56, marginTop = 64, marginBottom = metrics::taskbarH + 44;
    const int availW = screenW - 2 * marginX;
    const int availH = screenH - marginTop - marginBottom;
    const int cellW = std::max(80, (availW - (cols - 1) * gap) / cols);
    const int cellH = std::max(70, (availH - (rows - 1) * gap) / rows);

    for (int i = 0; i < n; ++i) {
        const int cx = i % cols, cy = i / cols;
        const Rect cell{marginX + cx * (cellW + gap), marginTop + cy * (cellH + gap), cellW,
                        cellH};
        Client* c = altTabOrder[size_t(i)];
        taskViewRects.push_back(cell);
        const bool hovered = taskViewHover == i;
        comp.drawAcrylic(cell, 8.f, theme::kCardTint, hovered ? 0.80f : 0.87f,
                         hovered ? theme::kAccentRing : theme::kShellBorder, a);
        const Rect thumb{cell.x + 8, cell.y + 8, cell.w - 16, cell.h - 44};
        if (c->tex.valid()) {
            comp.drawTex(c->tex.tex, thumb, 4.f, Color{1.f, 1.f, 1.f, 1.f}, a, true, c->tex.alpha);
        } else {
            drawAppTile(thumb, c->title, 4.f, tileTint(c->title), false);
        }
        drawTextCentered(ellipsize(text, c->title, 13, cell.w - 28), 13, Weight::Regular,
                         hovered ? theme::kText : theme::kTextIdle,
                         Rect{cell.x + 14, cell.y + cell.h - 34, cell.w - 28, 26});
    }
    drawTextCentered(i18n::tr("Task view"), 20, Weight::Medium, theme::kText,
                     Rect{0, 18, screenW, 34});
}

// iOS-style notification banners.
//
// The newest banner owns the front of the deck and the older arrivals tuck in
// behind it, each one a rung lower and a little narrower. Everything rides the
// same 0..1 progress the notification centre advances: a drop from above the
// screen edge, a slight settle, and a lift away on dismissal. The cards are
// only state, so the same paint runs over the desktop, an app or the tablet
// home screen; the lock screen is painted after them and covers them.
void Manager::drawNotifications() {
    std::vector<Rect> hits;
    std::vector<std::uint32_t> ids;
    // The lock surface owns the screen: banners are not actionable and must not
    // be left floating over the passcode field.
    if ((lockScreen && lockScreen->active()) || notifications.empty()) {
        notifications.setHitRects(std::move(hits), std::move(ids));
        return;
    }

    const auto& items = notifications.items();
    const int cardW = std::min(400, std::max(260, screenW - 28));
    const int margin = 14;
    const int top = tabletMode ? metrics::kTabletStatusH + 10 : 14;
    const float radius = 22.0f;

    // Oldest first so the newest card lands on top of the deck. The animation
    // offsets are applied per card, which keeps the stack coherent while one
    // banner arrives or leaves.
    for (size_t i = 0; i < items.size(); ++i) {
        const NotificationItem& n = items[i];
        const size_t rank = items.size() - 1 - i;  // 0 = newest
        const bool hasBody = !n.body.empty();
        const int cardH = hasBody ? 78 : 60;

        const float appear = float(easeOutCubic(n.appear));
        const float lift = n.vanish * n.vanish;
        const float alpha = appear * (1.0f - lift);
        if (alpha <= 0.004f) continue;

        const float slot = std::max(0.0f, n.slot);
        const int inset = int(std::lround(slot * 7.0f));
        const int y = top + int(std::lround(slot * 10.0f)) -
                      int(std::lround((1.0 - appear) * 46.0)) -
                      int(std::lround(lift * 52.0));
        const Rect card{screenW - margin - cardW + inset, y, cardW - inset * 2, cardH};

        // A soft shadow under the card so it reads as floating over the app
        // instead of being painted onto it.
        for (int s = 1; s <= 15; ++s) {
            const float t = float(s) / 16.0f;
            comp.drawRect(Rect{card.x + 5, card.y + card.h - 4 + s, card.w - 10, 1}, 0.f,
                          Color{0.f, 0.f, 0.f, 1.f}, 0.15f * alpha * (1.f - t) * (1.f - t));
        }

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
            gp.cornerRadius = radius;
            gp.opacity = alpha;
            gp.shadowOpacity = 0.f;
            comp.drawLiquidGlass(card, gp);
            // The glass shows the wallpaper; a light wash keeps a message read-
            // able over a busy one, exactly like an iOS banner's material.
            comp.drawRect(card, radius,
                          theme::isLight() ? Color{1.f, 1.f, 1.f, 0.52f}
                                           : Color{0.f, 0.f, 0.f, 0.42f},
                          alpha);
        } else {
            comp.drawAcrylic(card, radius, theme::kTaskbarTint, theme::kTaskbarTintOpacity,
                             theme::kShellLine, alpha, theme::kTaskbarSaturate);
        }

        const int iconSize = hasBody ? 38 : 34;
        const Rect icon{card.x + 13, card.y + (card.h - iconSize) / 2, iconSize, iconSize};
        if (!drawAppIcon(icon, n.appIcon, n.appName, iconSize * 0.28f, alpha)) {
            comp.drawRect(icon, iconSize * 0.28f, tileTint(n.appName), alpha);
            std::string initial = "?";
            if (!n.appName.empty()) initial.assign(1, n.appName[0]);
            drawTextCentered(initial, int(iconSize * 0.46), Weight::Bold,
                             Color{1.f, 1.f, 1.f, 0.92f}, icon);
        }

        const int tx = icon.right() + 11;
        const int maxW = std::max(40, card.right() - tx - 14);
        const int appPx = 12, titlePx = 14, bodyPx = 13;
        drawTextAt(ellipsize(text, n.appName, appPx, maxW), appPx, Weight::Medium,
                   theme::kTextMuted, tx, card.y + 9);
        drawTextAt(ellipsize(text, n.summary, titlePx, maxW), titlePx, Weight::Bold,
                   theme::kText, tx, card.y + 25);
        if (hasBody)
            drawTextAt(ellipsize(text, n.body, bodyPx, maxW), bodyPx, Weight::Regular,
                       theme::kTextMuted, tx, card.y + 47);

        // Only the front card is a click target; a press on the stack dismisses
        // the newest message and lets the next one step forward.
        if (rank == 0 && !n.closing && n.appear > 0.2f) {
            hits.push_back(card);
            ids.push_back(n.id);
        }
    }
    notifications.setHitRects(std::move(hits), std::move(ids));
}

}  // namespace wm