// Wayland input: the pointer and keyboard events from the wlr_seat, translated
// into the same shell hit testing the X11 build uses. Clicks on a client's
// content are forwarded to the client; clicks on our chrome, the taskbar or a
// flyout stay here.
#include "manager.h"

#include "wlr.h"

#include <X11/keysym.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <unistd.h>

namespace wm {
namespace {

bool traceInput() {
    static const bool on = std::getenv("WIN11WM_INPUT_TRACE") != nullptr;
    return on;
}

// wl_pointer requires a frame event to close every enter/motion/button/axis
// group. Without it clients receive the events but only process them when the
// next unrelated event happens, which reads as input lag (especially during a
// drag). The guard closes the group on every return path, including the ones
// that hand focus back to the shell.
struct PointerFrame {
    struct wlr_seat* seat;
    ~PointerFrame() {
        if (seat) wlr_seat_pointer_notify_frame(seat);
    }
};

// How the screen edge gives way under a window gesture. A mouse never leaves the
// screen, so the give has to start *before* the border: within kEdgeKnee pixels
// of it the frame trails the pointer by up to kEdgeGive. Past the border the
// iOS overscroll curve takes over, so however far the pointer is pushed the
// frame never leaves by more than ~half a knee.
constexpr double kEdgeKnee = 140.0;
constexpr double kEdgeGive = 26.0;

uint32_t nowMs32() { return uint32_t(nowMs()); }

}  // namespace

// The top-most managed client whose *content* is under the point: that press
// belongs to the client, everything else is the shell's.
Client* Manager::contentAt(int x, int y) const {
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->mapped || c->minimized || !c->alive) continue;
        if (clientRect(c).contains(x, y)) return c;
    }
    return nullptr;
}

// The leaf surface of a client's window at a screen point, plus the point in
// that surface's own coordinates. The client buffer's origin is not the same as
// its window geometry: a client-drawn title bar comes with a shadow-padded
// buffer and names the real window with xdg_surface.set_window_geometry, so the
// geometry offset has to be added before hit testing (exactly what the window
// shader subtracts when it maps the content rect onto the texture).
struct wlr_surface* Manager::contentSurfaceAt(Client* c, int x, int y, double* sx,
                                              double* sy) const {
    if (!c || !c->xdg) return nullptr;
    const Rect r = clientRect(c);
    const struct wlr_box g = c->xdg->current.geometry;
    return wlr_xdg_surface_surface_at(c->xdg, double(x - r.x + g.x),
                                      double(y - r.y + g.y), sx, sy);
}

Client* Manager::popupAt(int x, int y, struct wlr_surface** surface, double* sx,
                         double* sy) const {
    if (surface) *surface = nullptr;
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->mapped || c->minimized || !c->alive || !c->xdg) continue;
        const Rect r = clientRect(c);
        const struct wlr_box g = c->xdg->current.geometry;
        const double lx = double(x - r.x + g.x);
        const double ly = double(y - r.y + g.y);
        double px = 0.0, py = 0.0;
        struct wlr_surface* sub =
            wlr_xdg_surface_popup_surface_at(c->xdg, lx, ly, &px, &py);
        if (!sub) continue;
        if (surface) *surface = sub;
        if (sx) *sx = px;
        if (sy) *sy = py;
        return c;
    }
    return nullptr;
}

void Manager::setPointerFocus(struct wlr_surface* surface, double sx, double sy) {
    if (pointerSurface == surface) return;
    if (pointerSurface) wl_list_remove(&pointerSurfaceDestroy.link);
    pointerSurface = surface;
    if (!surface) {
        if (seat) wlr_seat_pointer_notify_clear_focus(seat);
        return;
    }
    pointerSurfaceDestroy.notify = [](struct wl_listener* l, void*) {
        Manager* m = wl_container_of(l, m, pointerSurfaceDestroy);
        m->pointerSurface = nullptr;
        m->pointerSentPress = false;
        wl_list_init(&l->link);
    };
    wl_signal_add(&surface->events.destroy, &pointerSurfaceDestroy);
    if (seat) wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
}

bool Manager::shellHasKeyboard() const {
    if (wallpaperSwitcher.captured()) return true;
    if (settingsOpen || startOpen || ccOpen || altTabOpen || taskViewOpen || contextOpen) return true;
    if (confirmDeleteOpen || desktopRenameItem >= 0 || smartRenameWidget >= 0) return true;
    if (settingsClient && settingsClient->internalSettings) return true;
    if (tabletMode) return true;
    return false;
}

void Manager::onPointerMotion(double dx, double dy) {
    (void)dx;
    (void)dy;
    PointerFrame pointerFrame{seat};
    const int x = int(cursor ? cursor->x : 0);
    const int y = int(cursor ? cursor->y : 0);
    pointerX = x;
    pointerY = y;

    if (wallpaperSwitcher.captured()) {
        if (wallpaperSwitcher.motion(x, y)) dirty = true;
        setPointerFocus(nullptr, 0.0, 0.0);
        dirty = true;
        requestFrame();
        return;
    }

    if (lockScreen && lockScreen->active()) {
        // The Mayonnaise lockscreen sidebar sits as a real client above the lock
        // while customizing, so the pointer over it belongs to that client.
        if (Client* sidebar = lockScreen->studioActive() ? lockscreenSidebar() : nullptr;
            sidebar && sidebar->frame.contains(x, y)) {
            struct wlr_surface* leaf = nullptr;
            double sx = 0.0, sy = 0.0;
            leaf = contentSurfaceAt(sidebar, x, y, &sx, &sy);
            if (!leaf) {
                leaf = sidebar->surface;
                sx = double(x - sidebar->frame.x);
                sy = double(y - sidebar->frame.y);
            }
            if (leaf) {
                setPointerFocus(leaf, sx, sy);
                wlr_seat_pointer_notify_motion(seat, nowMs32(), sx, sy);
            }
            dirty = true;
            requestFrame();
            return;
        }
        // Control Centre floats above the lock surface (iOS keeps it reachable
        // while locked), so its tiles keep their hover while the panel is up.
        if (ccOpen) updateCcHover(x, y);
        else lockScreen->pointerMove(x, y);
        dirty = true;
        requestFrame();
        return;
    }

    onShellMotion(x, y);

    // Carrying a widget out of the gallery: once the pointer leaves the sheet
    // the shell owns the gesture and places the card itself on release.
    updateGalleryDrag(x, y);
    if (galleryDragActive) {
        setPointerFocus(nullptr, 0.0, 0.0);
        return;
    }

    // The shell owns the pointer while one of its surfaces is open or a drag is
    // running; otherwise the window under the pointer gets the motion.
    const bool shellOwns = overlayOpen() || dragClient || taskbarResizeY >= 0 ||
                           pinDrag >= 0 || dragWidget >= 0 || dragDesktopIcon >= 0 ||
                           desktopSelectArmed || desktopSelecting ||
                           ccDrag >= 0 || tabletPageSwipe || launchSwipe ||
                           launchDragMoving ||
                           tabletDragIcon >= 0 || tabletDragFromDock || tabletDragFromFolder;
    if (shellOwns) {
        setPointerFocus(nullptr, 0.0, 0.0);
        return;
    }
    struct wlr_surface* popupSurface = nullptr;
    double popupX = 0.0, popupY = 0.0;
    Client* popupClient = popupAt(x, y, &popupSurface, &popupX, &popupY);
    if (popupClient && popupSurface) {
        setPointerFocus(popupSurface, popupX, popupY);
        wlr_seat_pointer_notify_motion(seat, nowMs32(), popupX, popupY);
    } else {
        Client* c = contentAt(x, y);
        struct wlr_surface* leaf = nullptr;
        double sx = 0.0, sy = 0.0;
        if (c) leaf = contentSurfaceAt(c, x, y, &sx, &sy);
        if (!leaf && c && c->surface) {
            // A point in the window that is outside its xdg input region still
            // belongs to it as far as focus goes; deliver to the toplevel at the
            // right buffer-local position.
            const Rect r = clientRect(c);
            const struct wlr_box g = c->xdg ? c->xdg->current.geometry : wlr_box{0, 0, 0, 0};
            leaf = c->surface;
            sx = double(x - r.x + g.x);
            sy = double(y - r.y + g.y);
        }
        if (leaf) {
            setPointerFocus(leaf, sx, sy);
            wlr_seat_pointer_notify_motion(seat, nowMs32(), sx, sy);
        } else {
            setPointerFocus(nullptr, 0.0, 0.0);
        }
    }

    // Resize edges get the matching system cursor, the way the X11 build's
    // cursor font did: horizontal, vertical, forward diagonal (top-left /
    // bottom-right) and backward diagonal (top-right / bottom-left).
    Client* edgeClient = nullptr;
    const int edge = hitEdge(x, y, &edgeClient);
    if (edge == 1 || edge == 2) setCursor(2);
    else if (edge == 4 || edge == 8) setCursor(3);
    else if (edge == 5 || edge == 10) setCursor(4);
    else if (edge == 6 || edge == 9) setCursor(5);
    else setCursor(0);

    // A motion that changed shell state (a drag, a hover, a resize) should be
    // on screen at the next possible frame instead of waiting for the 16ms
    // animation tick; wlroots coalesces the requests.
    if (dirty) requestFrame();
}

void Manager::onPointerButton(unsigned button, bool pressed, uint32_t time) {
    PointerFrame pointerFrame{seat};
    const int x = pointerX;
    const int y = pointerY;

    // wlroots hands over Linux input codes (BTN_LEFT and friends), while every
    // shell handler was written against X11's button numbers. Translate for the
    // shell and keep the original for the client, which expects the Linux code.
    const unsigned evdevButton = button;
    switch (evdevButton) {
        case BTN_LEFT: button = Button1; break;
        case BTN_MIDDLE: button = Button2; break;
        case BTN_RIGHT: button = Button3; break;
        case BTN_SIDE: button = 8; break;
        case BTN_EXTRA: button = 9; break;
        default: break;
    }

    if (wallpaperSwitcher.captured()) {
        if (pressed) wallpaperSwitcher.press(x, y, button);
        else wallpaperSwitcher.release(x, y);
        dirty = true;
        requestFrame();
        return;
    }

    if (lockScreen && lockScreen->active()) {
        // The Mayonnaise lockscreen sidebar is a client above the lock surface.
        Client* sidebar = lockScreen->studioActive() ? lockscreenSidebar() : nullptr;
        if (sidebar && (sidebar->frame.contains(x, y) || (!pressed && pointerSentPress))) {
            focusClient(sidebar, false);
            struct wlr_surface* leaf = nullptr;
            double sx = 0.0, sy = 0.0;
            leaf = contentSurfaceAt(sidebar, x, y, &sx, &sy);
            if (!leaf) {
                leaf = sidebar->surface;
                sx = double(x - sidebar->frame.x);
                sy = double(y - sidebar->frame.y);
            }
            if (leaf) {
                if (pressed) setPointerFocus(leaf, sx, sy);
                pointerSentPress = pressed;
                wlr_seat_pointer_notify_button(
                    seat, time, evdevButton,
                    pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                            : WL_POINTER_BUTTON_STATE_RELEASED);
            }
            if (pressed && leaf) handleClientPress(sidebar, x, y, button);
            dirty = true;
            requestFrame();
            return;
        }
        // Control Centre is the one shell surface above the lock screen; while
        // its panel is open it owns the pointer instead.
        if (ccOpen) {
            if (pressed) {
                handleOverlayPress(x, y, button, time);
            } else if (ccDrag >= 0) {
                updateCcDrag(x, y);
                endCcDrag();
            }
            dirty = true;
            requestFrame();
            return;
        }
        lockScreen->pointerButton(x, y, button, pressed);
        if (pressed && lockScreen->takeControlCentreRequest()) toggleControlCenter();
        // Long press to change the wallpaper is a home-screen gesture only;
        // the lock screen never arms it.
        dirty = true;
        requestFrame();
        return;
    }

    // A seat grab (an xdg popup menu, a drag-and-drop session) owns the pointer
    // until it ends itself. Route the button through the seat so wlroots serves
    // it to the grab: that is what dismisses a client's context menu when the
    // user clicks outside it. Without this the click was consumed by the shell
    // (or dropped on the desktop) and the menu stayed open.
    if (seat && seat->pointer_state.grab &&
        seat->pointer_state.grab != seat->pointer_state.default_grab) {
        pointerSentPress = pressed;
        wlr_seat_pointer_notify_button(seat, time, evdevButton,
                                       pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                               : WL_POINTER_BUTTON_STATE_RELEASED);
        requestFrame();
        return;
    }

    if (!pressed) {
        if (pointerSentPress) {
            pointerSentPress = false;
            if (pointerSurface)
                wlr_seat_pointer_notify_button(seat, time, evdevButton,
                                               WL_POINTER_BUTTON_STATE_RELEASED);
            if (galleryDragArmed) finishGalleryDrag(x, y);
            // A client starts its own move/resize from xdg_toplevel.move/resize
            // *after* receiving this press. Nothing else ends that drag: the
            // release is consumed by the press-forwarding branch, so without
            // this the compositor stayed in drag mode forever and every later
            // motion kept moving the window instead of reaching the client.
            if (dragClient) endDrag(x, y);
            requestFrame();
            return;
        }
        onShellButtonRelease(x, y, button, time);
        requestFrame();
        return;
    }

    const bool modDrag = (keyMods & Mod1Mask) != 0;
    const bool overTaskbar = y >= screenH - metrics::taskbarH;
    Client* edgeClient = nullptr;
    const int edge = hitEdge(x, y, &edgeClient);
    Client* chromeClient = chromeAt(x, y);
    const bool shell = overlayOpen() || settingsOpen || modeSwitching || modDrag ||
                       overTaskbar || chromeClient || edge != 0 ||
                       notifications.contains(x, y);
    if (traceInput()) {
        log("press b%u at (%d,%d) screen=%dx%d taskbar=%d overlay=%d chrome=%p edge=%d "
            "shell=%d",
            button, x, y, screenW, screenH, metrics::taskbarH, int(overlayOpen()),
            (void*)chromeClient, edge, int(shell));
    }

    if (!shell) {
        struct wlr_surface* popupSurface = nullptr;
        double popupX = 0.0, popupY = 0.0;
        Client* popupClient = popupAt(x, y, &popupSurface, &popupX, &popupY);
        if (popupClient && popupSurface) {
            focusClient(popupClient, true);
            setPointerFocus(popupSurface, popupX, popupY);
            pointerSentPress = true;
            wlr_seat_pointer_notify_button(seat, time, evdevButton,
                                           WL_POINTER_BUTTON_STATE_PRESSED);
            requestFrame();
            return;
        }
    }

    Client* c = contentAt(x, y);
    if (c && !shell) {
        double sx = 0.0, sy = 0.0;
        struct wlr_surface* leaf = contentSurfaceAt(c, x, y, &sx, &sy);
        if (!leaf && c->surface) {
            const Rect r = clientRect(c);
            const struct wlr_box g = c->xdg ? c->xdg->current.geometry : wlr_box{0, 0, 0, 0};
            leaf = c->surface;
            sx = double(x - r.x + g.x);
            sy = double(y - r.y + g.y);
        }
        focusClient(c, true);
        setPointerFocus(leaf, sx, sy);
        pointerSentPress = true;
        if (button == Button1 && isGalleryClient(c)) armGalleryDrag(c, x, y);
        wlr_seat_pointer_notify_button(seat, time, evdevButton,
                                       WL_POINTER_BUTTON_STATE_PRESSED);
        handleClientPress(c, x, y, button);
        requestFrame();
        return;
    }
    setPointerFocus(nullptr, 0.0, 0.0);
    onShellButtonPress(x, y, button, time, keyMods);
    requestFrame();
}

void Manager::onPointerAxis(double delta) {
    PointerFrame pointerFrame{seat};
    if (wallpaperSwitcher.active()) {
        if (wallpaperSwitcher.axis(delta > 0.0 ? 1.0 : -1.0)) dirty = true;
        requestFrame();
        return;
    }
    if (lockScreen && lockScreen->active()) {
        if (Client* sidebar = lockScreen->studioActive() ? lockscreenSidebar() : nullptr;
            sidebar && sidebar->frame.contains(pointerX, pointerY)) {
            if (pointerSurface)
                wlr_seat_pointer_notify_axis(seat, nowMs32(), WL_POINTER_AXIS_VERTICAL_SCROLL,
                                             delta, 0, WL_POINTER_AXIS_SOURCE_WHEEL,
                                             WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
            requestFrame();
            return;
        }
        lockScreen->pointerButton(pointerX, pointerY, delta > 0.0 ? 4 : 5, true);
        dirty = true;
        requestFrame();
        return;
    }
    // Menus and drag sessions grabs own the pointer; send the scroll through the
    // seat so the grab (a popup's scrollable menu, a drag source) receives it.
    if (seat && seat->pointer_state.grab &&
        seat->pointer_state.grab != seat->pointer_state.default_grab) {
        wlr_seat_pointer_notify_axis(seat, nowMs32(), WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     delta, 0, WL_POINTER_AXIS_SOURCE_WHEEL,
                                     WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
        return;
    }
    if (pointerY >= screenH - metrics::taskbarH || overlayOpen()) {
        if (pointerY >= screenH - metrics::taskbarH) cycleTaskbar(delta > 0);
        if (dirty) requestFrame();
        return;
    }
    if (pointerSurface) {
        wlr_seat_pointer_notify_axis(seat, nowMs32(), WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     delta, 0, WL_POINTER_AXIS_SOURCE_WHEEL,
                                     WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
    }
}

void Manager::onKey(uint32_t keycode, uint32_t modifiers, bool pressed) {
    if (!keyboard) return;
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(keyboard->xkb_state, keycode + 8);
    char buf[64] = {0};
    const int n = xkb_state_key_get_utf8(keyboard->xkb_state, keycode + 8, buf,
                                         sizeof buf - 1);
    std::string typed;
    if (n > 0) typed.assign(buf, size_t(n));

    if (wallpaperSwitcher.captured()) {
        if (pressed && wallpaperSwitcher.key(sym)) dirty = true;
        requestFrame();
        return;
    }
    if (pressed && (modifiers & (ControlMask | Mod1Mask)) == (ControlMask | Mod1Mask) &&
        (sym == XK_w || sym == XK_W)) {
        // Wallpaper switching belongs to the home screen, not the lock screen.
        if (!(lockScreen && lockScreen->active())) openWallpaperSwitcher();
        return;
    }

    if (lockScreen && lockScreen->active() && lockScreen->studioActive() &&
        lockscreenSidebar()) {
        Client* sidebar = lockscreenSidebar();
        focusClient(sidebar, false);
        if (focused && focused->surface) {
            wlr_seat_set_keyboard(seat, keyboard);
            wlr_seat_keyboard_notify_key(seat, nowMs32(), keycode,
                                         pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                                 : WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        return;
    }
    if (lockScreen && lockScreen->active()) {
        // Control Centre over the lock screen answers Escape and swallows the
        // rest, so typing cannot raise the passcode sheet behind the panel.
        if (ccOpen) {
            if (pressed && sym == XK_Escape) closeOverlays();
            requestFrame();
            return;
        }
        if (pressed && lockScreen->handleKey(uint32_t(sym), typed, true)) dirty = true;
        requestFrame();
        return;
    }
    if (pressed && (modifiers & Mod4Mask) && (sym == XK_l || sym == XK_L)) {
        lockNow();
        requestFrame();
        return;
    }

    // Releasing Alt commits the Alt-Tab choice, exactly like the X11 build
    // (which watches Alt's KeyRelease): the switcher is a hold-to-cycle UI, not
    // something that waits for Return or a click.
    if (!pressed && altTabOpen && (sym == XK_Alt_L || sym == XK_Alt_R)) {
        if (altTabIndex >= 0 && altTabIndex < int(altTabOrder.size())) {
            Client* target = altTabOrder[size_t(altTabIndex)];
            focusClient(target, true);
            restoreClient(target);
        }
        closeOverlays();
        requestFrame();
        return;
    }

    // The shell keeps the keyboard while a flyout, search field, rename field or
    // the tablet home screen is up. The Win/Alt shortcuts work anywhere.
    const bool shell = shellHasKeyboard() || (modifiers & (Mod1Mask | Mod4Mask));
    if (pressed) onKeyPressWithText(sym, modifiers, typed);

    if (!shell && focused && focused->surface) {
        wlr_seat_set_keyboard(seat, keyboard);
        wlr_seat_keyboard_notify_key(seat, nowMs32(), keycode,
                                     pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                             : WL_KEYBOARD_KEY_STATE_RELEASED);
    }
    // A keystroke typed into a client changes nothing the shell paints. Asking
    // for a full-shell frame here made every key wait behind a redraw of the
    // desktop, taskbar and every window shadow, which is the other half of the
    // typing lag. Shell shortcuts still need their frame.
    if (shell) requestFrame();
}

void Manager::onKeyboardModifiers(uint32_t modifiers) {
    (void)modifiers;
    if (keyboard && focused && focused->surface)
        wlr_seat_keyboard_notify_modifiers(seat, &keyboard->modifiers);
}

void Manager::beginInteractiveResize(Client* c, uint32_t edges) {
    int edge = 0;
    if (edges & WLR_EDGE_LEFT) edge |= 1;
    if (edges & WLR_EDGE_RIGHT) edge |= 2;
    if (edges & WLR_EDGE_TOP) edge |= 4;
    if (edges & WLR_EDGE_BOTTOM) edge |= 8;
    if (c && edge) beginResize(c, edge, pointerX, pointerY);
}

// === PORTED INPUT ===
void Manager::onShellButtonPress(int x, int y, unsigned button, Time time, unsigned state) {
    if (traceInput()) log("shell press b%u at (%d,%d)", button, x, y);

    // The mode transition splash swallows input while it plays so a stray click
    // cannot land on a shell that is about to be replaced.
    if (modeSwitching) return;
    // A click on a banner dismisses it, exactly like tapping an iOS notification.
    if (button == Button1 && notifications.dismissAt(x, y, 2)) {
        dirty = true;
        return;
    }
    // Settings is modal in both shells, and it owns the pointer while it is up.
    if (settingsOpen) {
        handleSettingsPress(x, y, button);
        return;
    }
    if (tabletMode) {
        // The app switcher holds the pointer while it is up, so everything is
        // a card interaction, whatever window the event names.
        if (tabletSwitcher) {
            handleTabletSwitcherPress(x, y, button);
            return;
        }
        // A press on an open tablet app is the app's: we only observe it for
        // focus and raise. Clicks on the home screen, the status bar or the home
        // indicator reach the overlay (the app is deliberately inset from both)
        // and are ours.
        handleTabletPress(x, y, button, time);
        return;
    }

    // The desktop's folder dialogs are modal and outrank everything below: they
    // hold the pointer and the keyboard, so not even an Alt+drag can move a window
    // out from under the question the user is being asked.
    if (confirmDeleteOpen || desktopRenameItem >= 0 || smartRenameWidget >= 0) {
        handleOverlayPress(x, y, button, time);
        return;
    }

    // Alt+drag: the passive grab on the root delivers this even when the press
    // landed on a client window, which is what makes "Alt+drag to move" work
    // for every client, client side decorations included.
    if (state & Mod1Mask) {
        Client* c = contentAt(x, y);
        if (!c) c = clientAt(x, y);
        if (c && c->managed) {
            if (button == Button1) beginMove(c, x, y);
            else if (button == Button3) beginResize(c, 2 | 8, x, y);
            return;
        }
    }

    // While one of our overlays owns the pointer, everything is ours.
    if (overlayOpen()) {
        handleOverlayPress(x, y, button, time);
        return;
    }
    // Wheel over the shell: the taskbar cycles its buttons. Clients still get
    // their own copy of Button4/5, we simply never selected wheel events on
    // them, so scrolling inside a window keeps working untouched.
    if (button == Button4 || button == Button5) {
        if (y >= screenH - metrics::taskbarH) cycleTaskbar(button == Button5);
        return;
    }

    // Our overlay is the bottom-most window, so a click that lands on chrome we
    // draw (a caption that another window happens to overlap, a resize band
    // under a neighbour) is delivered to the window above it. Claim it back
    // before the client swallows it.
    if (handleChromePress(x, y, button, time)) return;

    // A long press on bare desktop opens the wallpaper switcher; the hold is
    // judged on a tick so motion cancels it before it fires.
    if (button == Button1 && y < screenH - metrics::taskbarH &&
        contentAt(x, y) == nullptr && desktopItemAt(x, y) < 0 && widgetAt(x, y) < 0) {
        desktopLongPressArmed = true;
        desktopLongPressFired = false;
        desktopLongPressAt = nowMs();
        desktopLongPressPos = Point{x, y};
        pointerX = x;
        pointerY = y;
    }
    handleOverlayPress(x, y, button, time);
}

void Manager::onShellButtonRelease(int x, int y, unsigned button, Time time) {
    desktopLongPressArmed = false;
    // Settings acts on the press; its release must not fall through to the home
    // screen or a window underneath. Ending a slider drag here commits the
    // tuned glass values.
    if (settingsSliderRow >= 0) {
        endSettingsSliderDrag();
        return;
    }
    if (settingsOpen) return;
    if (tabletGesture) {
        endTabletGesture();
        return;
    }
    if (tabletSwitchDrag >= 0) {
        endTabletSwitchDrag();
        return;
    }
    if (tabletMode) {
        // A card drag and a Control Centre slider drag are grabbed on this same
        // overlay window, so their release lands here rather than further down.
        // They have to be ended here as well: miss one and the grab is never
        // released, so the card or the slider follows the pointer forever and the
        // home screen stops responding to anything else.
        if (dragWidget >= 0) {
            endWidgetDrag();
            return;
        }
        if (ccDrag >= 0) {
            updateCcDrag(x, y);
            endCcDrag();
            return;
        }
        // Any of the three lift sources ends the same way, and a release that did
        // not start a lift is a tap on the home screen.
        if (tabletDragIcon >= 0 || tabletDragFromDock || tabletDragFromFolder) {
            endTabletIconDrag();
            return;
        }
        handleTabletRelease(x, y, button, time);
        return;
    }
    // A tile carried out of the Launchpad after the launcher closed for the drag:
    // the drop on the taskbar or the desktop is resolved here, and the carried
    // tile stops following the pointer.
    if (launchDragMoving && !startOpen) {
        launchPressArmed = false;
        endLaunchTileDrag(x, y);
        return;
    }
    // A Launchpad page turn: the release commits whichever page the field was let
    // go nearest, and the offset is left where the finger dropped it so the settle
    // ease in tickFluidMotion slides it the rest of the way. A press that never
    // became a swipe was a click on the backdrop, which dismisses.
    if (startOpen && launchPressArmed) {
        launchPressArmed = false;
        // A tile reorder ends here: the carried tile is released into the slot
        // the grid moved it to, and the arrangement is saved. The launchpad stays
        // open, so the freshly arranged page is what the user looks at.
        if (launchDragMoving) {
            endLaunchTileDrag(x, y);
            return;
        }
        if (launchSwipe) {
            launchSwipe = false;
            // Where the flick is heading decides the page, and the finger's
            // velocity is handed to the spring, so a short fast swipe turns the
            // page while a long slow one can still settle back where it started.
            const double vel = launchPageDrag.velocity(nowMs());
            const int page = motion::flickTarget(launchPageOffset, vel, startPageCount);
            launchPageSpring.value = launchPageOffset;
            launchPageSpring.velocity = vel;
            launchPageSpring.configureIOS(0.40, 0.90);
            if (page != startPage) {
                startPage = page;
                layoutStartMenu();
            }
            hoverApp = -1;
            startHoverDot = -1;
            dirty = true;
            return;
        }
        // Never became a swipe, so this was a click -- and a click only counts
        // if the press stayed put: a drag across a tile (while a search narrows
        // the list, say, so no swipe is on offer) must not launch the app under
        // a finger that is already somewhere else.
        const int pressed = launchPressTile;
        launchPressTile = -1;
        if (pressed >= 0) {
            const int dx = x - launchSwipeStartX, dy = y - launchSwipeStartY;
            if (std::abs(dx) > metrics::kLaunchSwipeSlop ||
                std::abs(dy) > metrics::kLaunchSwipeSlop)
                return;
            const size_t gi = startPageBase + size_t(pressed);
            if (gi < appFiltered.size() && appFiltered[gi] < apps.size()) {
                const size_t ai = appFiltered[gi];
                if (apps[ai].exec == kSettingsExec) {
                    launchShellApp(kSettingsExec);
                    return;
                }
                noteRecent(apps[ai].name, apps[ai].exec, apps[ai].icon, apps[ai].wmClass);
                launchApp(apps[ai].exec);
            }
            // The Launchpad gives way to what comes next, as it always did.
            closeOverlays();
            return;
        }
        closeOverlays();
        return;
    }
    if (taskbarResizeY >= 0) {
        endTaskbarResize();
        return;
    }
    if (dragClient) {
        endDrag(x, y);
        return;
    }
    if (dragWidget >= 0) {
        endWidgetDrag();
        return;
    }
    // A desktop icon that was picked up: a drag leaves it where it was dropped,
    // a press that never moved opens it.
    if (desktopSelectArmed || desktopSelecting) {
        endDesktopSelectionDrag(x, y, button);
        return;
    }
    if (dragDesktopIcon >= 0) {
        endDesktopIconDrag(x, y, button);
        return;
    }
    // Dropping a pin: the reorder is committed, unless the press never became a
    // drag, in which case this release is the click the press stood for.
    if (pinDrag >= 0) {
        if (button == Button1) endPinDrag(true);
        return;
    }
    // A Control Centre slider keeps tracking until the button comes up, so the
    // release does not have to land on the pill.
    if (ccDrag >= 0) {
        updateCcDrag(x, y);
        endCcDrag();
        return;
    }
    // A caption button only fires if the release lands on the same button.
    for (auto& cp : clients) {
        Client* c = cp.get();
        if (c->pressBtn < 0) continue;
        const int btn = c->pressBtn;
        c->pressBtn = -1;
        if (hitCaptionButton(c, x, y) == btn) {
            if (btn == 0) minimizeClient(c, true);
            else if (btn == 1) toggleMaximize(c);
            else if (btn == 2) closeClient(c);
        }
        dirty = true;
        break;
    }
}

void Manager::onShellMotion(int x, int y) {
    // Kept for the long press, which is decided on a tick rather than by an event
    // and so has to know where the pointer has got to.
    pointerX = x;
    pointerY = y;
    if (desktopLongPressArmed) {
        const int dx = x - desktopLongPressPos.x, dy = y - desktopLongPressPos.y;
        if (dx * dx + dy * dy > 10 * 10) desktopLongPressArmed = false;
    }
    if (settingsOpen) {
        updateSettingsHover(x, y);
        return;
    }
    if (settingsClient && settingsClient->internalSettings) {
        updateSettingsHover(x, y);
        return;
    }
    if (tabletMode) {
        // The app drawer owns the pointer while it is up: a sideways drag turns
        // its pages, a downward drag (resolved on release) puts it away.
        if (tabletDrawer) {
            updateTabletDrawerMotion(x, y);
            return;
        }
        if (tabletWidgetPicker) {
            updateTabletWidgetPickerHover(x, y);
            return;
        }
        // Turning a page: a sideways drag that started on bare wallpaper. It only
        // counts as a page turn once it has passed the same slop any other press
        // has to pass, so brushing the wallpaper does not flick the grid.
        if (!tabletPageSwipe && tabletPressAt != 0 && tabletPressItem < 0 &&
            tabletPressDock < 0 && tabletFolderPressCell < 0 && tabletRenameItem < 0) {
            const int dx = x - tabletSwipeStartX;
            const int dy = y - tabletPressPos.y;
            if (std::abs(dx) > metrics::kTabletSwipeSlop && std::abs(dx) > std::abs(dy)) {
                tabletPageSwipe = true;
                tabletPageSwipeFrom = tabletHomePage;
                tabletPageDrag.reset();
                tabletPageDrag.push(double(tabletHomePage), nowMs());
            }
        }
        if (tabletPageSwipe) {
            // The page follows the finger one for one inside its range. Past the
            // first or the last page it is *rubber-banded* instead of clamped: the
            // grid keeps giving, less and less, so the edge reads as elastic rather
            // than as a wall, and it springs back on release.
            const double stride = double(std::max(1, tabletGridStride));
            const double dx = double(x - tabletSwipeStartX);
            double page = double(tabletPageSwipeFrom) - dx / stride;
            const double last = double(std::max(0, tabletHomePageCount - 1));
            if (page < 0.0) page = -motion::rubberBand(-page, 1.0);
            else if (page > last) page = last + motion::rubberBand(page - last, 1.0);
            tabletPageOffset = page;
            tabletPageDrag.push(page, nowMs());
            dirty = true;
        }

        // A press that lands on an icon does not have to be held before it can be
        // moved: the moment the finger travels past the slop the icon is picked up
        // and carried, which is how a one-finger rearrange is meant to feel. A
        // still press still becomes a long press above -- the two are told apart by
        // whether the finger moved, not by waiting for a timer.
        if (!tabletEdit && tabletPressAt != 0 && !tabletLongPressFired && !tabletPageSwipe &&
            tabletDragIcon < 0 && !tabletDragFromDock && !tabletDragFromFolder &&
            tabletFolderOpen < 0) {
            const int mdx = x - tabletPressPos.x;
            const int mdy = y - tabletPressPos.y;
            if (mdx * mdx + mdy * mdy > 8 * 8) {
                if (tabletPressDock >= 0)
                    beginTabletDockDrag(tabletPressDock, tabletPressPos.x, tabletPressPos.y);
                else if (tabletPressItem >= 0)
                    beginTabletIconDrag(tabletPressItem, tabletPressPos.x, tabletPressPos.y);
                if (tabletDragIcon >= 0 || tabletDragFromDock) {
                    tabletLongPressFired = true;  // a drag is never a long press
                    updateTabletIconDrag(x, y);
                    return;
                }
            }
        }

        // An in-flight drag -- a bottom-edge gesture, a switcher card, a home
        // icon, a widget, a Control Centre slider -- keeps tracking; everything
        // else is tablet hover.
        if (tabletGesture) {
            updateTabletGesture(x, y);
            return;
        }
        if (tabletSwitchDrag >= 0) {
            updateTabletSwitchDrag(x, y);
            return;
        }
        // Any of the three lift sources -- a grid cell, the dock, or a page of an
        // open folder -- is one drag, and only a grid icon has an index of its own.
        if (tabletDragIcon >= 0 || tabletDragFromDock || tabletDragFromFolder) {
            updateTabletIconDrag(x, y);
            return;
        }
        if (dragWidget >= 0) {
            updateWidgetDrag(x, y);
            return;
        }
        if (ccDrag >= 0) {
            updateCcDrag(x, y);
            return;
        }
        updateHoverStates(x, y);
        return;
    }
    // The carried tile keeps tracking the pointer after the Launchpad closed
    // for the drag, all the way to the taskbar or the desktop.
    if (launchDragMoving && !startOpen) {
        updateLaunchTileDrag(x, y);
        return;
    }
    // A Launchpad page turn: a sideways drag, wherever the press came down --
    // an app tile included. Once it has passed the slop the grid follows the
    // pointer, one page of travel per cell-column of drag. Swiping is off while
    // a search narrows the list, so the list cannot be slid out from under the
    // query.
    if (startOpen && launchPressArmed) {
        if (!launchSwipe && !launchDragMoving) {
            const int dx = x - launchSwipeStartX;
            const int dy = y - launchSwipeStartY;
            if (std::abs(dx) > metrics::kLaunchSwipeSlop && std::abs(dx) > std::abs(dy) &&
                searchText.empty() && startPageCount > 1) {
                // A sideways drag turns the page, wherever the press came down --
                // an app tile included -- so a tile can never trap the gesture and
                // the page always slides out from under a swipe. The tile the
                // press started on is no longer a click waiting to happen.
                launchSwipe = true;
                launchSwipeFrom = startPage;
                launchPageOffset = double(startPage);
                launchPageDrag.reset();
                launchPageDrag.push(launchPageOffset, nowMs());
                launchPressTile = -1;
            } else if (dx * dx + dy * dy >= double(metrics::kLaunchSwipeSlop) *
                                              double(metrics::kLaunchSwipeSlop)) {
                // Past the slop without turning into a page turn: the tile the
                // press came down on lifts out and starts a reorder, exactly as
                // the desktop icons lift out of the grid.
                if (launchPressTile >= 0) beginLaunchTileDrag(launchPressTile, x, y);
            }
        }
        if (launchSwipe) {
            const int stride = std::max(1, launchCellW * launchCols);
            const double dx = double(x - launchSwipeStartX);
            double page = double(launchSwipeFrom) - dx / stride;
            const double last = double(std::max(0, startPageCount - 1));
            if (page < 0.0) page = -motion::rubberBand(-page, 1.0);
            else if (page > last) page = last + motion::rubberBand(page - last, 1.0);
            launchPageOffset = page;
            launchPageDrag.push(page, nowMs());
            dirty = true;
            return;
        }
        if (launchDragMoving) {
            updateLaunchTileDrag(x, y);
            return;
        }
    }
    if (taskbarResizeY >= 0) {
        // The bar's edge tracks the pointer anywhere on screen, up or down, the way
        // a dragged window edge does: the pointer does not have to stay on the bar.
        updateTaskbarResize(y);
        return;
    }
    if (dragClient) {
        updateDrag(x, y);
        return;
    }
    // A pin being carried keeps tracking wherever the pointer goes: the reorder
    // is horizontal, so wandering off the taskbar must not drop it.
    if (pinDrag >= 0) {
        updatePinDrag(x);
        updateHoverStates(x, y);
        return;
    }
    if (dragWidget >= 0) {
        updateWidgetDrag(x, y);
        return;
    }
    if (desktopSelectArmed || desktopSelecting) {
        updateDesktopSelectionDrag(x, y);
        return;
    }
    if (dragDesktopIcon >= 0) {
        updateDesktopIconDrag(x, y);
        return;
    }
    if (ccDrag >= 0) {
        updateCcDrag(x, y);
        return;
    }
    if (overlayOpen() || contentAt(x, y) == nullptr) updateHoverStates(x, y);
}

void Manager::onKeyPressWithText(uint32_t sym, unsigned mods, const std::string& typed) {

    // Settings is a shell modal and keeps the keyboard while it is up. Escape
    // dismisses it; Left/Right walk the three category tabs.
    if (settingsOpen) {
        if (sym == XK_Escape) {
            if (languagePicker) closeLanguagePicker();
            else closeOverlays();
        } else if (sym == XK_Left || sym == XK_Right) {
            setSettingsSection(settingsSection + (sym == XK_Right ? 1 : -1));
        }
        return;
    }
    if (settingsClient && settingsClient->internalSettings) {
        if (sym == XK_Escape) {
            if (languagePicker) closeLanguagePicker();
            else closeSettingsWindow();
        }
        else if (sym == XK_Left || sym == XK_Right)
            setSettingsSection(settingsSection + (sym == XK_Right ? 1 : -1));
        return;
    }

    // The tablet home screen has no keyboard shortcuts; Escape still leaves
    // rearrange mode or dismisses Control Centre when it is open.
    if (tabletMode) {
        // A folder rename is modal and needs the keyboard: type a name, Return to
        // save, Escape to abandon it. Captured the same way as the Start menu's
        // search box, so no on-screen keyboard is required.
        if (tabletRenameItem >= 0 && tabletRenameItem < int(tabletHome.size())) {
            if (sym == XK_Escape) {
                tabletRenameItem = -1;
                tabletRenameText.clear();
                closeTabletFolder();
                dirty = true;
                return;
            }
            if (sym == XK_Return || sym == XK_KP_Enter) {
                TabletItem& slot = tabletHome[size_t(tabletRenameItem)];
                if (slot.isFolder) {
                    // An emptied name falls back to the suggestion rather than
                    // leaving the folder blank.
                    slot.folder.name =
                        tabletRenameText.empty() ? suggestFolderName(slot.folder.apps)
                                                 : tabletRenameText;
                }
                tabletRenameItem = -1;
                tabletRenameText.clear();
                closeTabletFolder();
                saveTabletLayout();
                dirty = true;
                return;
            }
            if (sym == XK_BackSpace) {
                if (!tabletRenameText.empty()) {
                    tabletRenameText.pop_back();
                    dirty = true;
                }
                return;
            }
            const char* buf = typed.c_str();
            const int n = int(typed.size());
            bool printable = n > 0;
            for (int i = 0; i < n && printable; ++i) {
                const unsigned char ch = static_cast<unsigned char>(buf[i]);
                if (ch < 0x20 || ch == 0x7F) printable = false;
            }
            if (printable) {
                // Bounded, so a held-down key cannot grow the name without limit.
                if (tabletRenameText.size() < 40) tabletRenameText.append(buf, size_t(n));
                dirty = true;
            }
            return;
        }
        // The app drawer's search field owns the keyboard while the drawer is up.
        // Escape clears a live query before it dismisses the drawer, so one key
        // undoes one thing at a time.
        if (tabletDrawer) {
            if (sym == XK_Escape) {
                if (!tabletDrawerSearchText.empty()) clearTabletDrawerSearch();
                else closeTabletDrawer();
                dirty = true;
                return;
            }
            if (sym == XK_Left || sym == XK_Right) {
                setTabletDrawerPage(tabletDrawerPage + (sym == XK_Right ? 1 : -1));
                return;
            }
            if (sym == XK_Return || sym == XK_KP_Enter) {
                if (!tabletDrawerMatches.empty()) {
                    const TabletEntry e =
                        tabletDrawerApps[size_t(tabletDrawerMatches.front())];
                    closeTabletDrawer();
                    openTabletEntry(e);
                }
                return;
            }
            if (sym == XK_BackSpace) {
                if (!tabletDrawerSearchText.empty()) {
                    std::string next = tabletDrawerSearchText;
                    // Remove a whole UTF-8 character, not one byte of it.
                    size_t cut = next.size();
                    do {
                        --cut;
                    } while (cut > 0 &&
                             (static_cast<unsigned char>(next[cut]) & 0xC0) == 0x80);
                    next.resize(cut);
                    setTabletDrawerSearch(next);
                }
                return;
            }
            const char* buf = typed.c_str();
            const int n = int(typed.size());
            bool printable = n > 0;
            for (int i = 0; i < n && printable; ++i) {
                const unsigned char ch = static_cast<unsigned char>(buf[i]);
                if (ch < 0x20 || ch == 0x7F) printable = false;
            }
            if (printable && tabletDrawerSearchText.size() < 64)
                setTabletDrawerSearch(tabletDrawerSearchText + std::string(buf, size_t(n)));
            return;
        }
        // The widget sheet is modal: Escape puts it away and nothing else reaches
        // the home screen behind it.
        if (tabletWidgetPicker) {
            if (sym == XK_Escape) closeTabletWidgetPicker();
            return;
        }
        // The quick actions sheet is modal: Escape puts it away, the arrows walk its
        // rows and Return picks one, so the sheet is reachable without a touchscreen.
        if (tabletMenu) {
            const int rows = int(tabletMenuRows.size());
            if (sym == XK_Escape) {
                closeTabletMenu();
            } else if (rows > 0 && (sym == XK_Down || sym == XK_Up)) {
                const int step = (sym == XK_Down) ? 1 : -1;
                tabletMenuItem =
                    tabletMenuItem < 0 ? 0 : (tabletMenuItem + step + rows) % rows;
            } else if (sym == XK_Return || sym == XK_KP_Enter) {
                if (tabletMenuItem >= 0) runTabletMenuAction(tabletMenuItem);
            }
            dirty = true;
            return;
        }
        // Left and right turn the pages of the grid, which is also the only way to
        // reach one without a touchscreen. A rename is modal and keeps them.
        if ((sym == XK_Left || sym == XK_Right) && tabletRenameItem < 0) {
            if (tabletDrawer)
                setTabletDrawerPage(tabletDrawerPage + (sym == XK_Right ? 1 : -1));
            else
                setTabletHomePage(tabletHomePage + (sym == XK_Right ? 1 : -1));
            return;
        }
        if (sym == XK_Escape) {
            if (tabletDrawer) {
                closeTabletDrawer();
            } else if (tabletMenu) {
                closeTabletMenu();
            } else if (tabletDockPickerOpen) {
                closeTabletDockPicker();
            } else if (tabletWidgetPicker) {
                closeTabletWidgetPicker();
            } else if (tabletFolderOpen >= 0) {
                closeTabletFolder();
            } else if (tabletSwitcher) {
                closeTabletSwitcher();
                tabletGoHome();
            } else if (tabletEdit) {
                tabletEdit = false;
                layoutTabletHome();
            } else {
                closeOverlays();
            }
            dirty = true;
        }
        return;
    }

    // The desktop's own dialogs are modal and need the keyboard: a delete is
    // answered with Return or Escape, and a rename takes a name the same way the
    // tablet renames a folder. Both are checked before every other overlay so
    // nothing behind them can be driven while they are up.
    if (confirmDeleteOpen) {
        if (sym == XK_Escape) closeConfirmDelete();
        else if (sym == XK_Return || sym == XK_KP_Enter) commitConfirmDelete();
        dirty = true;
        return;
    }
    if (desktopRenameItem >= 0) {
        if (sym == XK_Escape) {
            cancelDesktopRename();
            return;
        }
        if (sym == XK_Return || sym == XK_KP_Enter) {
            commitDesktopRename();
            return;
        }
        if (sym == XK_BackSpace) {
            if (!desktopRenameText.empty()) {
                desktopRenameText.pop_back();
                dirty = true;
            }
            return;
        }
        const char* field = typed.c_str();
        const int n = int(typed.size());
        bool printable = n > 0;
        for (int i = 0; i < n && printable; ++i) {
            const unsigned char ch = static_cast<unsigned char>(field[i]);
            if (ch < 0x20 || ch == 0x7F) printable = false;
        }
        if (printable) {
            // Bounded, so a held-down key cannot grow the name without limit. The
            // cap leaves room for the suffix createDesktopFolder() adds.
            if (desktopRenameText.size() < 60) desktopRenameText.append(field, size_t(n));
            dirty = true;
        }
        return;
    }
    // Naming a Smart Apps folder: the same in-place field, over the card's own
    // title band rather than an icon label.
    if (smartRenameWidget >= 0) {
        if (sym == XK_Escape) {
            cancelSmartRename();
            return;
        }
        if (sym == XK_Return || sym == XK_KP_Enter) {
            commitSmartRename();
            return;
        }
        if (sym == XK_BackSpace) {
            if (!smartRenameText.empty()) {
                smartRenameText.pop_back();
                dirty = true;
            }
            return;
        }
        const char* field = typed.c_str();
        const int n = int(typed.size());
        bool printable = n > 0;
        for (int i = 0; i < n && printable; ++i) {
            const unsigned char ch = static_cast<unsigned char>(field[i]);
            if (ch < 0x20 || ch == 0x7F) printable = false;
        }
        if (printable && smartRenameText.size() < 40)
            smartRenameText.append(field, size_t(n));
        dirty = true;
        return;
    }
    // Escape closes a folder's edit mode; nothing behind it needs the key.
    if (smartEdit >= 0 && sym == XK_Escape) {
        smartEdit = -1;
        dirty = true;
        return;
    }

    // Escape abandons a launcher reorder and puts the pins back as they were,
    // which is also what a lost button release leaves behind.
    if (pinDrag >= 0 && sym == XK_Escape) {
        endPinDrag(false);
        return;
    }

    if (ccOpen) {
        // Any key press that is not a Control Centre interaction dismisses it.
        if (sym == XK_Escape) {
            closeOverlays();
            return;
        }
    }
    if (startOpen) {
        if (sym == XK_Escape) {
            closeOverlays();
            return;
        }
        if (sym == XK_Return || sym == XK_KP_Enter) {
            if (!appFiltered.empty() && appFiltered.front() < apps.size()) {
                const AppEntry& a = apps[appFiltered.front()];
                if (a.exec == kSettingsExec) {
                    launchShellApp(kSettingsExec);
                    return;
                }
                noteRecent(a.name, a.exec, a.icon, a.wmClass);
                launchApp(a.exec);
            }
            closeOverlays();
            return;
        }
        // Super+<key> closes the menu and runs the shortcut, like Windows.
        if (mods & Mod4Mask) {
            runShortcut(sym, mods);
            return;
        }
        // Left/Right flip Launchpad pages.
        if (sym == XK_Left || sym == XK_Right) {
            const int next = startPage + (sym == XK_Right ? 1 : -1);
            if (next >= 0 && next < startPageCount) {
                startPage = next;
                launchPageOffset = double(startPage);
                layoutStartMenu();
                dirty = true;
            }
            return;
        }
        if (sym == XK_BackSpace) {
            if (!searchText.empty()) {
                searchText.pop_back();
                startPage = 0;
                launchPageOffset = 0.0;
                layoutStartMenu();
                dirty = true;
            }
            return;
        }
        const char* buf = typed.c_str();
        const int n = int(typed.size());
        bool printable = n > 0;
        for (int i = 0; i < n && printable; ++i) {
            const unsigned char ch = static_cast<unsigned char>(buf[i]);
            if (ch < 0x20 || ch == 0x7F) printable = false;
        }
        if (printable) {
            searchText.append(buf, size_t(n));
            startPage = 0;
            launchPageOffset = 0.0;
            layoutStartMenu();
            dirty = true;
        }
        return;
    }
    if (altTabOpen) {
        if (sym == XK_Tab && !altTabOrder.empty()) {
            const int step = (mods & ShiftMask) ? -1 : 1;
            altTabIndex = (altTabIndex + step + int(altTabOrder.size())) % int(altTabOrder.size());
            dirty = true;
            return;
        }
        if (sym == XK_Escape) {
            closeOverlays();
            return;
        }
        if (sym == XK_Return || sym == XK_KP_Enter) {
            if (altTabIndex >= 0 && altTabIndex < int(altTabOrder.size())) {
                Client* target = altTabOrder[size_t(altTabIndex)];
                focusClient(target, true);
                restoreClient(target);
            }
            closeOverlays();
            return;
        }
        return;
    }
    if (taskViewOpen) {
        if (sym == XK_Escape) {
            closeOverlays();
            return;
        }
        if (mods & Mod4Mask) runShortcut(sym, mods);
        return;
    }
    if (contextOpen) {
        if (sym == XK_Escape) {
            if (contextSubmenu) {
                contextSubmenu = false;
                contextSubHover = -1;
                contextSubRows.clear();
                dirty = true;
            } else {
                closeOverlays();
            }
        }
        return;
    }
    // Delete on a desktop selection asks before removing the selected folders
    // and apps. The confirmation keeps this from being a one-key mistake.
    if (!ccOpen && sym == XK_Delete && selectedDesktopDeleteCount() > 0) {
        openConfirmDeleteSelected();
        return;
    }
    runShortcut(sym, mods);
}

// The desktop menu's Widgets submenu: the six cards plus the gallery, opening
// beside the row that asked for it.
void Manager::openContextSubmenu() {
    if (!contextOpen || contextSubmenuRow < 0) return;
    constexpr int kItemH = 32;
    constexpr int kPad = 6;
    constexpr int kRows = 7;
    const int width = 214;
    const int height = kRows * kItemH + 2 * kPad;
    int x = contextRect.right() + 4;
    if (x + width > screenW - 4) x = contextRect.x - width - 4;
    x = std::max(4, x);
    int y = contextRect.y + kPad + contextSubmenuRow * kItemH;
    const int bottom = screenH - metrics::taskbarH;
    if (y + height > bottom) y = std::max(4, bottom - height);
    contextSubRect = Rect{x, y, width, height};
    contextSubRows.clear();
    for (int i = 0; i < kRows; ++i)
        contextSubRows.push_back(
            Rect{x + kPad, y + kPad + i * kItemH, width - 2 * kPad, kItemH});
    contextSubmenu = true;
    contextSubHover = -1;
    dirty = true;
}

int Manager::contextSubRowAt(int x, int y) const {
    if (!contextSubmenu || !contextSubRect.contains(x, y)) return -1;
    for (size_t i = 0; i < contextSubRows.size(); ++i)
        if (contextSubRows[i].contains(x, y)) return int(i);
    return -1;
}

void Manager::applyContextSubAction(int index) {
    switch (index) {
        case 0: addWidget(WidgetKind::Clock); break;
        case 1: addWidget(WidgetKind::Battery); break;
        case 2: addWidget(WidgetKind::Calendar); break;
        case 3: addWidget(WidgetKind::Weather); break;
        case 4: addWidget(WidgetKind::DigitalClock); break;
        case 5: addWidget(WidgetKind::SmartApps); break;
        case 6:
            openWidgetGallery();
            return;
        default: return;
    }
    saveDesktopLayout();
}

void Manager::applyContextAction(int index) {
    // The ring menu: the rows are the recent apps, then the recent files, then
    // the power actions. A press on an app or file launches it (and bumps it back
    // to the top of its list); the empty-list placeholder has nothing behind it
    // and does nothing.
    if (contextRing) {
        const int n = int(contextRecents.size());
        if (index >= 0 && index < n) {
            const AppEntry app = contextRecents[size_t(index)];
            if (app.exec == kSettingsExec) {
                launchShellApp(kSettingsExec);
                return;
            }
            noteRecent(app.name, app.exec, app.icon, app.wmClass);
            launchApp(app.exec);
            return;
        }
        const int m = ringFilesShown;
        if (index >= n && index < n + m) {
            // A recent file opens the same way the desktop opens one: through
            // openPathCommand, so folders use the bundled File Explorer and
            // files go to the session's default handler. Reopening bumps it to
            // the top of the list rather than leaving it where it was.
            const RecentFile& file = contextFiles[size_t(index - n)];
            noteRecentFile(file.name, file.path, file.icon, file.isDir);
            launchApp(openPathCommand(file.path));
            return;
        }
        const int p = n + m;
        if (index >= p && index < p + int(ringPowerRects.size())) runRingPower(index - p);
        return;
    }
    // The pin menu, opened either on a pinned taskbar button or on a Launchpad
    // tile: a single item that pins or unpins what was clicked.
    if (contextPin >= 0 || contextApp >= 0) {
        AppEntry app;
        if (contextPin >= 0 && contextPin < int(pinned.size())) app = pinned[size_t(contextPin)];
        else if (contextApp >= 0 && contextApp < int(apps.size())) app = apps[size_t(contextApp)];
        else return;
        if (index != 0) return;
        if (isPinned(app)) unpinApp(app.exec);
        else pinApp(app);
        return;
    }
    // The desktop menu. Its shape depends on what it was opened on, so the rows
    // are walked in exactly the order openDesktopMenu() pushed them.
    if (!contextClient) {
        int row = 0;
        if (contextWidget >= 0) {
            // A Smart Apps folder can offer to take the app it was opened on out
            // of the grid, and a name of its own, before the remove row.
            if (contextWidget < int(widgets.size()) &&
                widgets[size_t(contextWidget)].kind == WidgetKind::SmartApps) {
                if (contextSmartApp >= 0 && index == row++) {
                    smartAppsRemove(contextWidget, contextSmartApp);
                    return;
                }
                if (index == row++) {
                    beginSmartRename(contextWidget);
                    return;
                }
            }
            if (index == row++) {
                removeWidget(contextWidget);
                saveDesktopLayout();
                return;
            }
        }
        if (contextDesktop >= 0 && contextDesktop < int(desktopItems.size()) &&
            desktopItems[size_t(contextDesktop)].isDir) {
            if (index == row++) {
                beginDesktopRename(contextDesktop);
                return;
            }
        }
        const bool desktopUnderPointer =
            contextDesktop >= 0 && contextDesktop < int(desktopItems.size()) &&
            (desktopItems[size_t(contextDesktop)].isDir ||
             desktopItems[size_t(contextDesktop)].isDesktopEntry);
        if (contextWidget < 0 && (desktopUnderPointer || selectedDesktopDeleteCount() > 0)) {
            if (index == row++) {
                if (selectedDesktopDeleteCount() > 1 || !desktopUnderPointer) {
                    openConfirmDeleteSelected();
                } else {
                    const DesktopItem& item = desktopItems[size_t(contextDesktop)];
                    openConfirmDelete(item.path, item.name, item.isDir);
                }
                return;
            }
        }
        if (index == row++) {
            // A folder created from here is real and empty, so it is worth having
            // on screen straight away rather than only after the next restart.
            std::string made;
            if (createDesktopFolder(i18n::tr("New Folder"), &made)) {
                const std::string dir = desktopDir();
                refreshDesktop(dir.empty() ? std::string() : dir + "/" + made);
            }
            return;
        }
        if (index == row++) {
            sortDesktop();
            saveDesktopLayout();
            return;
        }
        if (index == row++) {
            openContextSubmenu();
            return;
        }
        if (index == row++) {
            openLockscreenStudio();
            return;
        }
        if (index == row++) toggleDesktopNoOverlap();
        saveDesktopLayout();
        return;
    }
    Client* c = contextClient;
    switch (index) {
        case 0: toggleMaximize(c); break;
        case 1: minimizeClient(c, true); break;
        case 2: toggleFullscreen(c); break;
        case 3: snapClient(c, kSnapLeft); break;
        case 4: snapClient(c, kSnapRight); break;
        case 5: closeClient(c); break;
        default: break;
    }
}

void Manager::openAltTab(bool backward) {
    altTabOrder.clear();
    if (focused) altTabOrder.push_back(focused);
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->alive || c->isDock || c->isDesktop || c->skipTaskbar) continue;
        if (c == focused) continue;
        altTabOrder.push_back(c);
    }
    if (altTabOrder.size() < 2) {
        altTabOrder.clear();
        return;
    }
    altTabOpen = true;
    altTabIndex = backward ? int(altTabOrder.size()) - 1 : 1;
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

void Manager::runShortcut(KeySym sym, unsigned mods) {
    Client* c = focused;
    const bool super = (mods & Mod4Mask) != 0;
    const bool alt = (mods & Mod1Mask) != 0;
    const bool shift = (mods & ShiftMask) != 0;

    if (alt && sym == XK_Tab) {
        openAltTab(shift);
        return;
    }
    if (alt && sym == XK_F4) {
        if (c) closeClient(c);
        return;
    }
    if (alt && sym == XK_space) {
        if (c) showContextMenu(c, c->frame.x + 12, c->frame.y + c->captionH + 12);
        return;
    }
    if (!super) return;

    if (sym == XK_Tab) {
        toggleTaskView();
        return;
    }
    if (sym == XK_d || sym == XK_m) {
        toggleShowDesktop();
        return;
    }
    if (sym == XK_r) {
        openStartMenu();
        return;
    }
    if (sym == XK_space) {
        if (c) showContextMenu(c, c->frame.x + 12, c->frame.y + c->captionH + 12);
        return;
    }
    // Win+1..9 address the taskbar buttons, so they work with nothing focused at
    // all -- which is exactly when a pinned launcher still has to be launchable.
    if (sym >= XK_1 && sym <= XK_9) {
        activateTaskItem(int(sym - XK_1));
        return;
    }
    if (!c) return;
    switch (sym) {
        case XK_Left:
            // Snap to the left half; pressing it again restores the window.
            if (shift) snapClient(c, kSnapLeft);
            else snapClient(c, c->snapZone == kSnapLeft ? kSnapNone : kSnapLeft);
            break;
        case XK_Right:
            if (shift) snapClient(c, kSnapRight);
            else snapClient(c, c->snapZone == kSnapRight ? kSnapNone : kSnapRight);
            break;
        case XK_Up:
            setMaximized(c, true, true);
            break;
        case XK_Down:
            if (c->maximizedH || c->maximizedV || c->snapZone != kSnapNone) snapClient(c, kSnapNone);
            else minimizeClient(c, true);
            break;
    }
}

bool Manager::isGalleryClient(Client* c) const {
    return c && c->appName.find("widget") != std::string::npos &&
           c->appName.find("gallery") != std::string::npos;
}

void Manager::armGalleryDrag(Client* c, int x, int y) {
    (void)x;
    (void)y;
    galleryDragClient = c;
    galleryDragRect = clientRect(c);
    galleryDragArmed = true;
    galleryDragActive = false;
}

void Manager::updateGalleryDrag(int x, int y) {
    if (!galleryDragArmed || galleryDragActive) return;
    if (galleryDragRect.contains(x, y)) return;
    // Only a press that started on the preview left a marker; a plain click, a
    // Cancel press or an edge resize must keep the pointer with the client.
    std::ifstream marker(configPath("widget-drag"));
    if (!marker) return;
    galleryDragActive = true;
    dirty = true;
}

// Let go over the wallpaper: read the kind the gallery last selected, place the
// card centred on the pointer and close the sheet. A release anywhere else is a
// cancelled drag and leaves the gallery open.
void Manager::finishGalleryDrag(int x, int y) {
    const bool placed = galleryDragActive;
    Client* c = galleryDragClient;
    galleryDragArmed = false;
    galleryDragActive = false;
    galleryDragClient = nullptr;
    // The marker belongs to this press and is consumed either way, so a click on
    // the preview can never leave one behind for a later Cancel drag.
    const std::string path = configPath("widget-drag");
    WidgetKind kind;
    std::string name;
    {
        std::ifstream in(path);
        if (in) in >> name;
    }
    if (!path.empty()) ::unlink(path.c_str());
    if (!placed) return;
    const bool overDesktop = y < screenH - metrics::taskbarH && !contentAt(x, y);
    if (overDesktop && widgetKindFromName(name, kind)) {
        addWidgetAt(kind, x, y);
        saveDesktopLayout();
    }
    // Letting go outside the sheet finishes the gesture, the way dropping a
    // palette item does, whether or not the card had somewhere to land.
    if (c && c->alive) closeClient(c);
    dirty = true;
}

void Manager::handleClientPress(Client* c, int x, int y, unsigned button) {
    if (!c || !c->managed) return;
    if (overlayOpen()) {
        closeOverlays();
        return;
    }
    if (c->internalSettings) {
        focusClient(c, false);
        const Rect content{c->frame.x + metrics::kBorder, c->frame.y + c->captionH,
                           c->frame.w - 2 * metrics::kBorder,
                           c->frame.h - c->captionH - metrics::kBorder};
        if (content.contains(x, y)) handleSettingsContentPress(x, y, button);
        return;
    }
    if (button == Button1 || button == Button3) {
        // Click to focus and raise. Mid-drag we are not told about clicks that
        // land on the client, so this is the whole focus story for clients.
        focusClient(c, true);
    }
}

void Manager::handleTaskbarPress(int x, int y, unsigned button) {
    // A pin is being carried, so the button that started it is still down: ignore
    // anything else that lands on the bar until that one is let go.
    if (pinDrag >= 0) return;
    if (circleButtonRect.w > 0 && circleButtonRect.contains(x, y)) {
        if (contextOpen && contextRing) closeOverlays();
        else openRingMenu();
        return;
    }
    if (startButtonRect.contains(x, y)) {
        if (startOpen) closeOverlays();
        else openStartMenu();
        return;
    }
    if (showDesktopRect.contains(x, y)) {
        toggleShowDesktop();
        return;
    }
    if (clockRect.contains(x, y)) {
        toggleControlCenter();
        return;
    }
    for (size_t i = 0; i < taskItems.size(); ++i) {
        if (!taskHitRect(i).contains(x, y)) continue;
        // A pinned button right clicks into its own pin/unpin menu, so its
        // button is never the same target as its window button.
        if (taskItems[i].pin >= 0) {
            if (button == Button3) openPinMenu(-1, taskItems[i].pin, x, y - 8);
            // A left press on a pin arms a reorder drag; the launch (or the focus)
            // happens on the release, and only if the pointer never travelled.
            else {
                if (i < taskPress.size()) taskPress[i] = 1.0;  // press pop
                beginPinDrag(taskItems[i].pin, x);
            }
            dirty = true;
            return;
        }
        Client* c = taskItems[i].client;
        if (button == Button3 && c) {
            focusClient(c, true);
            showContextMenu(c, x, y - 8);
            return;
        }
        if (button == Button1 && i < taskPress.size()) taskPress[i] = 1.0;  // press pop
        activateTaskbarItem(c);
        dirty = true;
        return;
    }
}

Client* Manager::clientAt(int x, int y) const {
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->mapped || c->minimized || c->unredirected) continue;
        if (c->frame.contains(x, y)) return c;
    }
    return nullptr;
}

Client* Manager::lockscreenSidebar() const {
    for (const auto& cp : clients) {
        Client* c = cp.get();
        if (c->managed && c->mapped && !c->minimized && c->appName == "lockscreen-sidebar")
            return c;
    }
    return nullptr;
}

int Manager::hitCaptionButton(const Client* c, int x, int y) const {
    if (!c || !c->managed || c->captionH <= 0 || !c->mapped || c->minimized) return -1;
    const Rect caption{c->frame.x, c->frame.y, c->frame.w, c->captionH};
    if (!caption.contains(x, y)) return -1;
    // Cells are counted from the right edge, exactly like the shader does.
    const int fromRight = c->frame.right() - x;
    if (fromRight <= metrics::kBtnW) return 2;                  // close
    if (fromRight <= 2 * metrics::kBtnW) return 1;              // maximise
    if (fromRight <= 3 * metrics::kBtnW) return 0;              // minimise
    return -1;
}

int Manager::hitTitleBar(Client* c, int x, int y) const {
    if (!c || !c->managed || c->captionH <= 0 || !c->mapped || c->minimized) return 0;
    const Rect caption{c->frame.x, c->frame.y, c->frame.w, c->captionH};
    return caption.contains(x, y) ? 1 : 0;
}

// The invisible resize band around a frame. Maximised windows are not
// resizable, and a snapped window unsnaps as soon as you drag its edge.
int Manager::hitEdge(int x, int y, Client** out) const {
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->mapped || c->minimized || c->fullscreen) continue;
        if (c->maximizedH && c->maximizedV) continue;
        const Rect band = c->frame.inflated(metrics::kResizeEdge);
        if (!band.contains(x, y)) continue;
        if (c->frame.contains(x, y)) continue;  // inside the frame is not an edge
        int edge = 0;
        if (x < c->frame.x) edge |= 1;
        if (x >= c->frame.right()) edge |= 2;
        if (y < c->frame.y) edge |= 4;
        if (y >= c->frame.bottom()) edge |= 8;
        if (!edge) continue;
        if (out) *out = c;
        return edge;
    }
    return 0;
}

int Manager::snapZoneFor(int x, int y) const {
    const int zone = metrics::kSnapZonePx;
    const bool left = x <= zone;
    const bool right = x >= screenW - zone - 1;
    const bool top = y <= zone;
    const bool bottom = y >= screenH - metrics::taskbarH - zone - 1;
    if (left && top) return kSnapTopLeft;
    if (right && top) return kSnapTopRight;
    if (left && bottom) return kSnapBottomLeft;
    if (right && bottom) return kSnapBottomRight;
    if (left) return kSnapLeft;
    if (right) return kSnapRight;
    if (top) return kSnapTop;
    if (bottom) return kSnapBottom;
    return kSnapNone;
}

Client* Manager::chromeAt(int x, int y) const {
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->mapped || c->minimized || c->unredirected) continue;
        if (c->captionH <= 0) continue;
        if (!c->frame.contains(x, y)) continue;
        // Content belongs to the client; only the caption strip is ours.
        if (clientRect(c).contains(x, y)) return nullptr;
        return c;
    }
    return nullptr;
}

// All the interactive chrome of the shell, in one place: the taskbar strip, the
// invisible resize bands, and the captions we draw in the overlay. Both the
// "the click reached the overlay" path and the "the click reached a client that
// was sitting on top of our chrome" path funnel through here.
bool Manager::handleChromePress(int x, int y, unsigned button, Time time) {
    if (traceInput()) log("chrome press b%u at (%d,%d)", button, x, y);
    // The taskbar's edge is grabbed before anything else on the bar, because the
    // grip reaches above the bar as well as into it. It is checked ahead of the
    // taskbar strip below for the same reason.
    if (button == Button1 && taskbarGripAt(x, y)) {
        beginTaskbarResize(y);
        return true;
    }
    if (y >= screenH - metrics::taskbarH) {
        handleTaskbarPress(x, y, button);
        return true;
    }

    // The resize bands live just outside the frame, in the overlay.
    Client* edgeClient = nullptr;
    const int edge = hitEdge(x, y, &edgeClient);
    if (edge && edgeClient) {
        focusClient(edgeClient, true);
        if (button == Button1) beginResize(edgeClient, edge, x, y);
        return true;
    }

    Client* c = chromeAt(x, y);
    if (!c) {
        if (traceInput()) log("  chromeAt(%d,%d) -> none", x, y);
        return false;
    }
    const int btn = hitCaptionButton(c, x, y);
    if (traceInput()) {
        log("  chromeAt(%d,%d) -> 0x%lx frame=(%d,%d %dx%d) capH=%d button=%d edge=%d",
            x, y, static_cast<unsigned long>(c->id), c->frame.x, c->frame.y, c->frame.w,
            c->frame.h, c->captionH, btn, edge);
    }
    focusClient(c, true);
    if (button == Button3) {
        showContextMenu(c, x, y);
        return true;
    }
    if (button != Button1) return true;

    if (btn >= 0) {
        c->pressBtn = btn;
        c->hoverBtn = btn;
        dirty = true;
        return true;
    }
    if (hitTitleBar(c, x, y)) {
        const bool doubleClick =
            lastClickClient == c && time >= lastClickTime && time - lastClickTime < 400;
        lastClickClient = c;
        lastClickTime = time;
        if (doubleClick) {
            lastClickClient = nullptr;
            toggleMaximize(c);
            return true;
        }
        beginMove(c, x, y);
    }
    return true;
}

void Manager::handleOverlayPress(int x, int y, unsigned button, Time time) {
    // The desktop's own dialogs sit above everything else and take the whole
    // pointer while they are up, so nothing behind them can be reached by accident.
    if (confirmDeleteOpen) {
        if (button != Button1) return;
        if (confirmDeleteOk.contains(x, y)) commitConfirmDelete();
        else if (confirmDeleteCancel.contains(x, y)) closeConfirmDelete();
        // Anywhere else is deliberately inert. This is the one dialog where a
        // stray click must not be able to destroy anything.
        return;
    }
    if (desktopRenameItem >= 0) {
        if (button != Button1) return;
        // A press on the field keeps the caret where it is; a press anywhere else
        // is how the rename is abandoned without reaching for Escape.
        if (!desktopRenameRect().contains(x, y)) cancelDesktopRename();
        return;
    }
    if (smartRenameWidget >= 0) {
        if (button != Button1) return;
        // The same rule the desktop's own folder field follows: typing, or away.
        if (!smartRenameRect().contains(x, y)) cancelSmartRename();
        return;
    }
    // Control Centre stays open when a control is used, exactly as iOS does;
    // only a press outside the panel dismisses it.
    if (ccOpen) {
        handleControlCenterPress(x, y, button);
        return;
    }
    if (contextOpen) {
        // The Widgets row opens its submenu in place instead of dismissing.
        if (button == Button1 && contextSubmenuRow >= 0 &&
            contextRowAt(x, y) == contextSubmenuRow) {
            openContextSubmenu();
            return;
        }
        if (contextSubmenu) {
            const int sub = (button == Button1) ? contextSubRowAt(x, y) : -1;
            if (sub >= 0) {
                closeOverlays();
                applyContextSubAction(sub);
                return;
            }
            if (contextSubRect.contains(x, y)) return;
        }
        // Dismiss first, then act. An action that opens a dialog of its own -- the
        // folder rename field, the delete confirmation -- would otherwise be torn
        // down by the menu that launched it closing.
        const int idx = (button == Button1) ? contextRowAt(x, y) : -1;
        closeOverlays();
        if (idx >= 0) applyContextAction(idx);
        return;
    }
    if (startOpen) {
        // The wheel flips Launchpad pages.
        if (button == Button4 || button == Button5) {
            const int next = startPage + (button == Button5 ? 1 : -1);
            if (next >= 0 && next < startPageCount) {
                startPage = next;
                launchPageOffset = double(startPage);
                layoutStartMenu();
                dirty = true;
            }
            return;
        }
        if (button == Button1 || button == Button3) {
            // Tiles answer both buttons: left starts the app, right offers to
            // pin it. A right press still acts straight away, but a left press
            // is armed rather than fired so that dragging it sideways turns the
            // page -- the swipe can begin on an icon, not only on the bare
            // backdrop -- and only a release that never moved launches.
            launchPressTile = -1;
            for (size_t i = 0; i < appRects.size(); ++i) {
                if (!appRects[i].contains(x, y)) continue;
                const size_t gi = startPageBase + i;
                const bool usable = gi < appFiltered.size() && appFiltered[gi] < apps.size();
                if (button == Button3) {
                    if (usable) openPinMenu(int(appFiltered[gi]), -1, x, y);
                    else closeOverlays();
                    return;
                }
                // An empty cell is a backdrop press as far as the gesture cares.
                if (usable) launchPressTile = int(i);
                break;
            }
            if (button != Button1) {
                closeOverlays();
                return;
            }
            for (size_t p = 0; p < appDotRects.size(); ++p) {
                if (!appDotRects[p].contains(x, y)) continue;
                startPage = int(p);
                launchPageOffset = double(startPage);
                layoutStartMenu();
                dirty = true;
                return;
            }
            if (searchRect.contains(x, y)) return;  // focus stays in the field
            // Everything else -- a tile and the bare backdrop alike -- arms a page
            // swipe, and whether this ends as a flick, a page turn or a click is
            // settled on motion and release. Without that, a swipe across an icon
            // would launch it the instant the finger came down.
            launchPressArmed = true;
            launchSwipeStartX = x;
            launchSwipeStartY = y;
            return;
        }
        // A right press on the empty backdrop dismisses, like macOS.
        closeOverlays();
        return;
    }
    if (altTabOpen) {
        if (button == Button1 && altTabIndex >= 0 && altTabIndex < int(altTabOrder.size())) {
            Client* target = altTabOrder[size_t(altTabIndex)];
            focusClient(target, true);
            restoreClient(target);
        }
        closeOverlays();
        return;
    }
    if (taskViewOpen) {
        if (button == Button1) {
            for (size_t i = 0; i < taskViewRects.size(); ++i) {
                if (!taskViewRects[i].contains(x, y)) continue;
                if (i < altTabOrder.size()) {
                    Client* target = altTabOrder[i];
                    restoreClient(target);
                    focusClient(target, true);
                }
                break;
            }
        }
        closeOverlays();
        return;
    }

    // Desktop widgets sit above the wallpaper icons: a left press grabs one to
    // move or resize, a right press opens the add/remove menu anywhere on the
    // desktop (above the taskbar).
    if (button == Button1 && handleWidgetPress(x, y, time)) return;
    if (button == Button3 && y < screenH - metrics::taskbarH) {
        openDesktopMenu(x, y);
        return;
    }

    // The desktop icons are painted on the wallpaper, below every window and
    // below our own chrome, so this is the only path that reaches them.
    if (button == Button1 && handleDesktopPress(x, y, time)) return;
    handleChromePress(x, y, button, time);
}

// The desktop icon under a point, or -1. Tested against what the user is actually
// looking at: mid-reflow the shown cells are the eased positions, not the settled
// grid targets, so a press lands on the icon it visibly hit.
int Manager::desktopItemAt(int x, int y) const {
    const std::vector<Rect>& hit =
        desktopIconDraw.size() == desktopIconRects.size() ? desktopIconDraw : desktopIconRects;
    for (size_t i = 0; i < hit.size(); ++i)
        if (hit[i].contains(x, y)) return int(i);
    return -1;
}

// A press on an icon selects it and arms a drag; whether it turns out to be a
// click (opens the item) or a drag (moves it) is decided on motion and release,
// so an icon can be picked up and carried without opening it. A press on bare
// wallpaper clears the selection and falls through to the chrome.
bool Manager::handleDesktopPress(int x, int y, Time time) {
    (void)time;
    const int index = desktopItemAt(x, y);
    if (traceInput()) log("desktop press at (%d,%d) item=%d", x, y, index);
    if (index >= 0) {
        selectedDesktopIcons.clear();
        selectedDesktopIcons.push_back(index);
        desktopSelectArmed = false;
        desktopSelecting = false;
        hoverDesktopIcon = index;
        if (index < int(desktopItems.size())) {
            const Rect cell = desktopIconDraw.size() == desktopIconRects.size()
                                  ? desktopIconDraw[size_t(index)]
                                  : desktopIconRects[size_t(index)];
            // Hold the pointer for the whole gesture: the drag has to keep
            // tracking even when it wanders off the icon, and the release has to
            // come back here to tell a click from a drop.
            dragDesktopIcon = index;
            desktopIconDragging = false;
            desktopIconGrab = Point{x - cell.x, y - cell.y};
            desktopIconPressPos = Point{x, y};
            // Fresh speed estimate, so a flick only counts motion since the grab.
            desktopIconVelX = desktopIconVelY = 0.0;
            desktopIconLastMs = nowMs();
            desktopIconLastX = x;
            desktopIconLastY = y;
            grabPointer();
        }
        dirty = true;
        return true;
    }
    if (!selectedDesktopIcons.empty()) {
        selectedDesktopIcons.clear();
        dirty = true;
    }
    // A press on bare wallpaper starts a rubber-band selection. Only folders
    // and apps are selected; ordinary files are skipped.
    if (y < screenH - metrics::taskbarH) {
        desktopSelectArmed = true;
        desktopSelecting = false;
        desktopSelectStart = Point{x, y};
        desktopSelectCur = Point{x, y};
        hoverDesktopIcon = -1;
        dirty = true;
        return true;
    }
    return false;
}

void Manager::updateDesktopSelectionDrag(int x, int y) {
    if (!desktopSelectArmed) return;
    desktopSelectCur = Point{x, y};
    if (!desktopSelecting) {
        const int dx = x - desktopSelectStart.x, dy = y - desktopSelectStart.y;
        if (dx * dx + dy * dy < 25) return;  // 5px slop: a click stays a click
        desktopSelecting = true;
        desktopLongPressArmed = false;
    }
    const int bottom = screenH - metrics::taskbarH;
    const int x0 = std::clamp(std::min(desktopSelectStart.x, x), 0, screenW);
    const int x1 = std::clamp(std::max(desktopSelectStart.x, x), 0, screenW);
    const int y0 = std::clamp(std::min(desktopSelectStart.y, y), 0, bottom);
    const int y1 = std::clamp(std::max(desktopSelectStart.y, y), 0, bottom);
    const Rect box{x0, y0, x1 - x0, y1 - y0};
    const std::vector<Rect>& hit =
        desktopIconDraw.size() == desktopIconRects.size() ? desktopIconDraw : desktopIconRects;
    selectedDesktopIcons.clear();
    for (size_t i = 0; i < desktopItems.size() && i < hit.size(); ++i) {
        const DesktopItem& item = desktopItems[i];
        if (!item.isDir && !item.isDesktopEntry) continue;
        if (hit[i].intersects(box)) selectedDesktopIcons.push_back(int(i));
    }
    dirty = true;
}

void Manager::endDesktopSelectionDrag(int x, int y, unsigned button) {
    (void)button;
    if (!desktopSelectArmed && !desktopSelecting) return;
    if (desktopSelecting) updateDesktopSelectionDrag(x, y);
    desktopSelectArmed = false;
    desktopSelecting = false;
    desktopSelectCur = Point{x, y};
    ungrabPointer();
    dirty = true;
}

// The press has been held and the pointer has moved: past a few pixels it stops
// being a click and becomes a free placement. The icon is pinned to the pointer
// (its shown cell snaps to the target rather than easing, or it would lag the
// cursor) while the rest of the grid reflows around the hole it leaves.
void Manager::updateDesktopIconDrag(int x, int y) {
    if (dragDesktopIcon < 0 || dragDesktopIcon >= int(desktopItems.size())) return;
    if (!desktopIconDragging) {
        const int dx = x - desktopIconPressPos.x, dy = y - desktopIconPressPos.y;
        if (dx * dx + dy * dy < 25) return;  // 5px slop before a click becomes a drag
        desktopIconDragging = true;
        if (!tabletMode) {
            widgetDragBase.clear();
            widgetDragBase.reserve(widgets.size());
            for (const Widget& w : widgets) widgetDragBase.push_back(w.rect);
        }
    }
    const int cellW = 92, cellH = 92;
    const int maxX = std::max(0, screenW - cellW);
    const int maxY = std::max(0, screenH - metrics::taskbarH - cellH);
    const int px = std::clamp(x - desktopIconGrab.x, 0, maxX);
    const int py = std::clamp(y - desktopIconGrab.y, 0, maxY);
    desktopIconPlacement[desktopItems[size_t(dragDesktopIcon)].path] = Point{px, py};
    layoutDesktopIcons();
    // A dragged desktop folder/icon also pushes widgets aside so it can land
    // near them; they glide with the same reflow spring.
    if (!tabletMode && desktopNoOverlap && size_t(dragDesktopIcon) < desktopIconRects.size()) {
        reflowDesktopWidgetsFor(desktopIconRects[size_t(dragDesktopIcon)], -1);
        layoutDesktopIcons();
    }
    // Pin the carried icon exactly under the pointer -- shown cell and spring
    // alike -- so it never lags the cursor; only the icons reflowing around it
    // glide.
    const size_t di = size_t(dragDesktopIcon);
    if (di < desktopIconPos.size()) {
        desktopIconPos[di].setValue(motion::Vec2{double(px), double(py)});
        desktopIconPos[di].setVelocity(motion::Vec2{});
    }
    if (di < desktopIconDraw.size()) desktopIconDraw[di] = Rect{px, py, desktopIconDraw[di].w, desktopIconDraw[di].h};
    // Estimate the pointer's speed so the release can flick the icon on. A short
    // exponential average keeps one jittery motion event from flinging it.
    const double now = nowMs();
    const double dts = (now - desktopIconLastMs) / 1000.0;
    if (dts > 1e-3 && dts < 0.2) {
        desktopIconVelX = 0.65 * desktopIconVelX + 0.35 * double(x - desktopIconLastX) / dts;
        desktopIconVelY = 0.65 * desktopIconVelY + 0.35 * double(y - desktopIconLastY) / dts;
    } else if (dts >= 0.2) {
        desktopIconVelX = desktopIconVelY = 0.0;
    }
    desktopIconLastMs = now;
    desktopIconLastX = x;
    desktopIconLastY = y;
    hoverDesktopIcon = dragDesktopIcon;
    dirty = true;
}

// Release ends the gesture. A press that never became a drag is the click it
// stood for, so the item opens out of the cell it is sitting in; a real drag
// simply leaves the icon where it was dropped.
void Manager::endDesktopIconDrag(int x, int y, unsigned button) {
    const int index = dragDesktopIcon;
    const bool dragged = desktopIconDragging;
    // Dropping a launcher -- or a whole folder -- on a Smart Apps card hands it
    // over: it leaves the desktop and from then on is reachable through that card
    // alone. Its icon flies into the cell it took, which is the animation that
    // marks the hand-over.
    if (dragged && index >= 0 && index < int(desktopItems.size())) {
        const int target = smartAppsDropTarget(x, y);
        if (target >= 0) {
            const DesktopItem taken = desktopItems[size_t(index)];
            const Rect cell = index < int(desktopIconDraw.size())
                                  ? desktopIconDraw[size_t(index)]
                                  : desktopIconRects[size_t(index)];
            const Rect fromIcon{cell.x + (cell.w - 48) / 2, cell.y + 8, 48, 48};
            dragDesktopIcon = -1;
            desktopIconDragging = false;
            ungrabPointer();
            smartAppsTake(target, taken, fromIcon);
            dirty = true;
            return;
        }
    }
    // A real drop carries the pointer's speed into the springs: the icon coasts a
    // little past where it was let go, then the spring reels it back, which is
    // what makes a flick feel weighted rather than dead-stopped.
    if (dragged && index >= 0 && index < int(desktopItems.size())) {
        constexpr double kMaxFlick = 1200.0;   // px/s ceiling on the throw
        constexpr double kCoast = 0.08;        // seconds of projected travel
        const double vx = std::clamp(desktopIconVelX, -kMaxFlick, kMaxFlick);
        const double vy = std::clamp(desktopIconVelY, -kMaxFlick, kMaxFlick);
        const int cellW = 92, cellH = 92;
        const int maxX = std::max(0, screenW - cellW);
        const int maxY = std::max(0, screenH - metrics::taskbarH - cellH);
        if (size_t(index) < desktopIconDraw.size()) {
            const Rect drop = desktopIconDraw[size_t(index)];
            const int tx = std::clamp(
                drop.x + int(std::lround(vx * kCoast)), 0, maxX);
            const int ty = std::clamp(
                drop.y + int(std::lround(vy * kCoast)), 0, maxY);
            desktopIconPlacement[desktopItems[size_t(index)].path] = Point{tx, ty};
            layoutDesktopIcons();
            if (size_t(index) < desktopIconPos.size()) {
                desktopIconPos[size_t(index)].setValue(
                    motion::Vec2{double(drop.x), double(drop.y)});
                desktopIconPos[size_t(index)].setVelocity(motion::Vec2{vx, vy});
            }
        }
    }
    dragDesktopIcon = -1;
    desktopIconDragging = false;
    widgetDragBase.clear();
    ungrabPointer();
    // A real drop is a new arrangement, so it is written as it lands rather than
    // being left for the end of the session -- a crash must not lose the cells.
    if (dragged) saveDesktopLayout();
    if (index >= 0 && index < int(desktopItems.size()) && !dragged && button == Button1) {
        const Rect cell = desktopIconDraw.size() == desktopIconRects.size()
                              ? desktopIconDraw[size_t(index)]
                              : desktopIconRects[size_t(index)];
        // Grow the placeholder out of the icon's own glyph, not its cell, so the
        // animation starts exactly where the icon sits.
        const Rect fromIcon{cell.x + (cell.w - 48) / 2, cell.y + 8, 48, 48};
        openDesktopItem(desktopItems[size_t(index)], fromIcon);
    }
    // A drag may have left the pointer on a different icon.
    (void)x;
    (void)y;
    dirty = true;
}

// --------------------------------------------------------------------------
// Launchpad tile reorder: the tile the press came down on lifts out of the grid
// and the page reflows around it, exactly as the desktop icons part around a
// dragged icon. The two gestures on one press -- turn the page, or move the
// tile -- are told apart by onMotion: a sideways drag across a multi-page field
// is a page turn first, everything else that goes past the slop becomes a drag.

// Arms the drag: remembers which tile, where the press grabbed it, and pins the
// springs so the rest of the page can start parting around the hole it leaves.
void Manager::beginLaunchTileDrag(int slot, int x, int y) {
    if (slot < 0 || slot >= int(appRects.size())) return;
    launchDragTile = slot;
    launchDragFrom = slot;
    const size_t bgi = startPageBase + size_t(slot);
    launchDragApp = (bgi < appFiltered.size() && appFiltered[bgi] < apps.size())
                        ? appFiltered[bgi]
                        : -1;
    launchDragMoving = true;
    launchDragPressX = launchDragLastX = x;
    launchDragPressY = launchDragLastY = y;
    launchDragGrabX = x - appRects[size_t(slot)].x;
    launchDragGrabY = y - appRects[size_t(slot)].y;
    launchDragPosX = appRects[size_t(slot)].x;
    launchDragPosY = appRects[size_t(slot)].y;
    launchDragOutside = false;
    launchDragVelX = launchDragVelY = 0.0;
    launchDragLastMs = nowMs();
    grabPointer();
    dirty = true;
}

// The carried tile tracks the pointer, the slot under its centre is where the
// grid puts it, and the order of the page slides around it slot by slot -- each
// move rewriting launchpadOrder so the final arrangement is what gets saved.
void Manager::updateLaunchTileDrag(int x, int y) {
    if (launchDragTile < 0 || launchDragTile >= int(appRects.size())) return;

    // Pointer-speed estimate for the release's flick, the desktop icon's own.
    const double now = nowMs();
    const double dts = (now - launchDragLastMs) / 1000.0;
    if (dts > 1e-3 && dts < 0.2) {
        launchDragVelX = 0.65 * launchDragVelX + 0.35 * double(x - launchDragLastX) / dts;
        launchDragVelY = 0.65 * launchDragVelY + 0.35 * double(y - launchDragLastY) / dts;
    } else if (dts >= 0.2) {
        launchDragVelX = launchDragVelY = 0.0;
    }
    launchDragLastMs = now;
    launchDragLastX = x;
    launchDragLastY = y;

    // Keep the carried tile inside the grid block so its centre always has a
    // slot to land in. The page can be slightly taller than the tiles it holds
    // (a short last row), so the vertical bound is the used rows only.
    const int rows = launchCols > 0
                         ? std::max(1, (int(appRects.size()) + launchCols - 1) / launchCols)
                         : 1;
    const int maxX = launchGridX + launchCols * launchCellW - launchCellW;
    const int maxY = launchGridTop + rows * launchCellH - launchCellH;
    const int gridRight = launchGridX + launchCols * launchCellW;
    const int gridBottom = launchGridTop + rows * launchCellH;
    const bool outside = x < launchGridX || x >= gridRight ||
                         y < launchGridTop || y >= gridBottom;
    launchDragOutside = outside;
    // Carrying the tile past the grid is the intent to put the app on the
    // taskbar or the desktop, so the Launchpad closes right away and the tile
    // keeps following the pointer over the real desktop. Re-entering the grid
    // does not reopen the launcher: the drag stays a free placement.
    if (outside && startOpen) dismissLaunchpadForDrag();
    const bool free = outside || !startOpen;
    const int px = free
                       ? std::clamp(x - launchDragGrabX, 0,
                                    std::max(0, screenW - launchCellW))
                       : std::clamp(x - launchDragGrabX, launchGridX, maxX);
    const int py = free
                       ? std::clamp(y - launchDragGrabY, 0,
                                    std::max(0, screenH - launchCellH))
                       : std::clamp(y - launchDragGrabY, launchGridTop, maxY);
    launchDragPosX = px;
    launchDragPosY = py;

    if (!outside && startOpen) {
        // The slot the carried tile is over, in the appRects index space of this
        // page (row-major, exactly as layoutStartMenu fills it).
        const int col = std::clamp((px + launchCellW / 2 - launchGridX) / launchCellW, 0,
                                   launchCols - 1);
        const int row = std::clamp((py + launchCellH / 2 - launchGridTop) / launchCellH, 0,
                                   rows - 1);
        int target = row * launchCols + col;
        if (target >= int(appRects.size())) target = int(appRects.size()) - 1;
        if (target >= 0 && target != launchDragFrom) {
            // Slide the carried app to the target slot, shifting the page between
            // the two. launchpadOrder is rewritten from the whole filtered list, so
            // the drag rearranges one settled sequence rather than a moving one.
            // The slots are page-local, so lift them into appFiltered's global space.
            const size_t f = startPageBase + size_t(launchDragFrom), t = startPageBase + size_t(target);
            const int app = appFiltered[f];
            appFiltered.erase(appFiltered.begin() + long(f));
            appFiltered.insert(appFiltered.begin() + long(t), app);
            launchpadOrder.clear();
            launchpadOrder.reserve(appFiltered.size());
            for (int ai : appFiltered) launchpadOrder.push_back(apps[size_t(ai)].exec);
            layoutStartMenu();
            launchDragFrom = target;
            launchDragTile = target;
        }
    }
    // Glue the carried tile to the pointer whether it changed slots or not --
    // the springs pin it here until the release lets it settle into its slot.
    if (size_t(launchDragTile) < launchTilePos.size()) {
        launchTilePos[size_t(launchDragTile)].setValue(
            motion::Vec2{double(px), double(py)});
        launchTilePos[size_t(launchDragTile)].setVelocity(motion::Vec2{});
    }
    if (size_t(launchDragTile) < launchTileDraw.size()) {
        const int w = launchTileDraw[size_t(launchDragTile)].w;
        const int h = launchTileDraw[size_t(launchDragTile)].h;
        launchTileDraw[size_t(launchDragTile)] = Rect{px, py, w, h};
    }
    hoverApp = -1;
    dirty = true;
}

// Release ends the gesture: the carried tile is handed back to its slot carrying
// the pointer's speed, so it coasts a little past where it was let go and the
// spring reels it in with the same weighted overshoot the desktop icons settle
// with. The arrangement is saved once, as it landed, so a crash right after the
// gesture never loses it.
// Closes the Launchpad while an app tile is being carried outside its grid. The
// overlay state goes, the drag state stays, so the tile becomes a floating
// ghost over the desktop and the release resolves the drop. The pointer stays
// owned by the shell until the drop; only the keyboard capture is handed back.
void Manager::dismissLaunchpadForDrag() {
    if (!startOpen) return;
    startOpen = false;
    searchText.clear();
    hoverApp = -1;
    startHoverDot = -1;
    startPage = 0;
    launchPageOffset = 0.0;
    launchSwipe = false;
    launchPressArmed = false;
    launchPressTile = -1;
    launchTilePage = -1;
    launchTileTotal = 0;
    ungrabShellKeyboard();
    dirty = true;
}

void Manager::endLaunchTileDrag(int x, int y) {
    const int slot = launchDragTile;
    const int taskbarTop = screenH - metrics::taskbarH;
    const int rows = launchCols > 0
                         ? std::max(1, (int(appRects.size()) + launchCols - 1) / launchCols)
                         : 1;
    const bool outside = x < launchGridX ||
                         x >= launchGridX + launchCols * launchCellW ||
                         y < launchGridTop ||
                         y >= launchGridTop + rows * launchCellH;
    if (launchDragApp >= 0 && launchDragApp < int(apps.size())) {
        const AppEntry app = apps[size_t(launchDragApp)];
        // Dropping on the taskbar pins the app there. Dropping anywhere outside
        // the app grid -- or anywhere above the taskbar once the launcher closed
        // for the drag -- writes a launcher onto the desktop at the pointer.
        // Both hand the pointer back and clear the tile, so nothing keeps
        // following the mouse after the drop.
        if (y >= taskbarTop && y < screenH) {
            const bool alreadyPinned = isPinned(app);
            // The box the ghost tile was released in: the accommodation flies
            // from exactly here into the new taskbar button.
            const int cellW = std::max(1, launchCellW);
            const int icon0 = std::clamp(std::min(cellW - 32, screenH / 8),
                                         metrics::kLaunchIconMin, metrics::kLaunchIcon);
            const int icon = std::clamp(icon0 + int(std::lround(double(icon0) * 0.10)),
                                        metrics::kLaunchIconMin, metrics::kLaunchIcon);
            const Rect from{launchDragPosX + (cellW - icon) / 2, launchDragPosY, icon, icon};
            pinApp(app);
            saveLaunchpadOrder(launchpadOrder);
            launchDragMoving = false;
            launchDragTile = -1;
            launchDragFrom = -1;
            launchDragApp = -1;
            launchDragOutside = false;
            closeOverlays();
            if (!alreadyPinned) beginPinFly(app, from);
            ungrabPointer();
            dirty = true;
            return;
        }
        if ((outside || !startOpen) && y < taskbarTop) {
            const std::string path = createDesktopLauncher(app);
            if (!path.empty()) {
                desktopIconPlacement[path] = Point{
                    std::clamp(x - 24, 0, std::max(0, screenW - 48)),
                    std::clamp(y - 24, 0, std::max(0, taskbarTop - 48))};
                refreshDesktop(path);
                saveDesktopLayout();
            }
            saveLaunchpadOrder(launchpadOrder);
            launchDragMoving = false;
            launchDragTile = -1;
            launchDragFrom = -1;
            launchDragApp = -1;
            launchDragOutside = false;
            closeOverlays();
            ungrabPointer();
            dirty = true;
            return;
        }
    }
    constexpr double kMaxThrow = 1200.0;  // px/s ceiling on the flick
    if (slot >= 0 && size_t(slot) < launchTilePos.size()) {
        const double vx = std::clamp(launchDragVelX, -kMaxThrow, kMaxThrow);
        const double vy = std::clamp(launchDragVelY, -kMaxThrow, kMaxThrow);
        launchTilePos[size_t(slot)].setVelocity(motion::Vec2{vx, vy});
    }
    // Best-effort write, like every other arrangement: a read-only config
    // directory just leaves the arrangement session-only.
    saveLaunchpadOrder(launchpadOrder);
    launchDragMoving = false;
    launchDragTile = -1;
    launchDragFrom = -1;
    launchDragApp = -1;
    launchDragOutside = false;
    // The Launchpad keeps the pointer grab openStartMenu took for as long as it
    // is up, so the drop must not hand it back: releasing it here would let the
    // next click leak through to a window sitting under the blurred field.
    dirty = true;
}

// Opens one desktop item: a launcher runs its Exec, anything else goes through
// openPathCommand, so folders open in the bundled File Explorer and files in
// whatever the desktop is configured to use.
void Manager::openDesktopItem(const DesktopItem& item, const Rect& fromIcon) {
    // iOS-style launch: the icon starts growing into a window tile right away, so
    // the double-click feels answered before the process has even been forked.
    beginLaunchAnim(item, fromIcon);
    if (!item.exec.empty()) {
        noteRecent(item.name, item.exec, item.icon, std::string());
        launchApp(item.exec);
        return;
    }
    if (item.path.empty()) return;
    // Anything outside the session's desktop folder (a launcher, a dropped file)
    // counts as a recently opened thing, so the ring menu can show it again.
    noteRecentFile(item.name, item.path, item.icon, item.isDir);
    launchApp(openPathCommand(item.path));
}

// Drag starts. The pointer grab we take here is what makes the drag stay
// smooth: every motion event comes to us (nothing else can steal it) and we
// only ever push one asynchronous move request per event.
void Manager::beginMove(Client* c, int x, int y) {
    if (!c || !c->managed || c->minimized) return;
    // Dragging a maximised or snapped window restores it first, exactly like
    // Windows 11: the window pops back to its old size under the cursor.
    if (c->maximizedH || c->maximizedV || c->snapZone != kSnapNone) {
        const Rect restore = clampRect(c->restore, Rect{0, 0, screenW, screenH});
        const double frac =
            c->frame.w > 0 ? double(x - c->frame.x) / double(c->frame.w) : 0.5;
        c->maximizedH = false;
        c->maximizedV = false;
        c->snapZone = kSnapNone;
        c->frame = restore;
        c->frame.x = x - int(frac * double(restore.w));
        c->frame.y = y - metrics::kCaptionH / 2;
        settleGeometry(c);
        c->animMs = 0;
        syncClientGeometry(c);
        updateStateAtoms(c);
        updateFullscreenRedirection();
    }
    dragClient = c;
    dragIsMove = true;
    dragEdge = 0;
    dragGrab = Point{x - c->frame.x, y - c->frame.y};
    dragFrameStart = c->frame;
    // Start a fresh velocity estimate: the release speed is read from a window
    // of the pointer's own samples, so it starts with the press itself.
    dragTrackerX.reset();
    dragTrackerY.reset();
    dragTrackerX.push(double(x), nowMs());
    dragTrackerY.push(double(y), nowMs());
    dragVelX = dragVelY = 0.0;
    snapZonePreview = kSnapNone;
    raiseClient(c);
    dirty = true;
}

void Manager::beginResize(Client* c, int edge, int x, int y) {
    if (!c || !c->managed || edge == 0) return;
    if (c->maximizedH && c->maximizedV) return;
    if (c->snapZone != kSnapNone) {
        // Resizing a snapped window first returns it to free floating.
        c->snapZone = kSnapNone;
        updateStateAtoms(c);
    }
    dragClient = c;
    dragIsMove = false;
    dragEdge = edge;
    dragFrameStart = c->frame;
    dragTrackerX.reset();
    dragTrackerY.reset();
    dragTrackerX.push(double(x), nowMs());
    dragTrackerY.push(double(y), nowMs());
    dragVelX = dragVelY = 0.0;
    raiseClient(c);
    dirty = true;
}

// The frame a resize drag produces for the pointer at (x, y). `stretch` (0..1)
// lets the dragged edge fall behind the pointer in the last stretch before a
// screen border -- the elastic a mouse can actually reach, because the pointer
// itself never leaves the screen -- and zero puts the edge back exactly under
// the pointer, which is what the release settles to.
Rect Manager::dragResizeFrame(const Client* c, int edge, int x, int y, double stretch) const {
    const double give = kEdgeGive * stretch;
    const double px = motion::elasticEdge(double(x), 0.0, double(screenW), kEdgeKnee, give);
    const double py = motion::elasticEdge(double(y), 0.0, double(screenH), kEdgeKnee, give);
    int x1 = dragFrameStart.x, y1 = dragFrameStart.y;
    int x2 = dragFrameStart.right(), y2 = dragFrameStart.bottom();
    if (edge & 1) x1 = int(std::lround(px));
    if (edge & 2) x2 = int(std::lround(px));
    if (edge & 4) y1 = int(std::lround(py));
    if (edge & 8) y2 = int(std::lround(py));
    // Respect the client's own minimum size.
    const int minW = c->minW + 2 * metrics::kBorder;
    const int minH = c->minH + c->captionH + metrics::kBorder;
    if (x2 - x1 < minW) {
        if (edge & 1) x1 = x2 - minW;
        else x2 = x1 + minW;
    }
    if (y2 - y1 < minH) {
        if (edge & 4) y1 = y2 - minH;
        else y2 = y1 + minH;
    }
    return Rect{x1, y1, x2 - x1, y2 - y1};
}

void Manager::updateDrag(int x, int y) {
    Client* c = dragClient;
    if (!c || !c->alive) return;

    // One release-velocity tracker for the gesture, whatever it is doing: the
    // pointer's own samples, which become the inertia handed to the springs.
    const double now = nowMs();
    dragTrackerX.push(double(x), now);
    dragTrackerY.push(double(y), now);

    if (dragIsMove) {
        // Pure translation: the frame moves, the client size never changes, so
        // this costs one XMoveWindow and a re-draw. Nothing else.
        const double rawX = double(x - dragGrab.x);
        const double rawY = double(y - dragGrab.y);
        // The frame's rest span is the screen minus its own size. Within the
        // last stretch before a border it starts to trail the pointer, and past
        // the border it is rubber-banded, so the screen edge is pressed into
        // rather than hit; the release springs all of it away.
        const double w = double(c->frame.w), h = double(c->frame.h);
        double loX, hiX, loY, hiY;
        motion::boxBounds(double(screenW), w, &loX, &hiX);
        motion::boxBounds(double(screenH), h, &loY, &hiY);
        c->frame.x = int(std::lround(
            motion::elasticEdge(rawX, loX, hiX, kEdgeKnee, kEdgeGive)));
        c->frame.y = int(std::lround(
            motion::elasticEdge(rawY, loY, hiY, kEdgeKnee, kEdgeGive)));
        // While the window is held it tracks the pointer exactly: settle the
        // springs rather than integrating them, so there is no lag.
        settleGeometry(c);
        syncClientGeometry(c);
        const int zone = snapZoneFor(x, y);
        if (zone != snapZonePreview) {
            snapZonePreview = zone;
            dirty = true;
        }
    } else {
        // The edge gives ground as it nears a screen border: it keeps following
        // the pointer, but each pixel of remaining travel buys less, so the
        // border is pressed into rather than hit. The release springs the last
        // of that give away.
        c->frame = dragResizeFrame(c, dragEdge, x, y, 1.0);
        // syncClientGeometry sees a size change and invalidates the pixmap; the
        // next frame re-binds it, so a resize costs one pixmap per frame rather
        // than one per motion event.
        settleGeometry(c);
        syncClientGeometry(c);
    }
    dirty = true;
}

void Manager::cancelDrag() {
    if (!dragClient) return;
    dragClient = nullptr;
    dragIsMove = false;
    dragEdge = 0;
    snapZonePreview = kSnapNone;
    setCursor(0);
    dirty = true;
}

void Manager::endDrag(int x, int y) {
    Client* c = dragClient;
    if (!c) return;
    const bool wasMove = dragIsMove;
    const int edge = dragEdge;  // kept: the release needs to know which edges moved
    dragClient = nullptr;
    dragIsMove = false;
    dragEdge = 0;
    setCursor(0);
    dirty = true;
    if (!c->alive) {
        snapZonePreview = kSnapNone;
        return;
    }
    // The gesture's speed at the moment of release, before any of it is used.
    const double now = nowMs();
    dragVelX = dragTrackerX.velocity(now);
    dragVelY = dragTrackerY.velocity(now);
    constexpr double kMaxFlick = 1400.0;  // px/s
    const double flickX = motion::clamp(dragVelX, -kMaxFlick, kMaxFlick);
    const double flickY = motion::clamp(dragVelY, -kMaxFlick, kMaxFlick);

    if (wasMove) {
        const int zone = snapZoneFor(x, y);
        snapZonePreview = kSnapNone;
        if (zone != kSnapNone) {
            snapClient(c, zone);
            return;
        }
        // The drag may have banded the frame past the screen edge and may be
        // trailing the pointer by the edge give. The release hands the springs
        // the *rest* position -- flush inside the screen -- plus the pointer's
        // own speed, so the frame closes the give and settles instead of being
        // placed by a clamp.
        const double rawX = double(x - dragGrab.x);
        const double rawY = double(y - dragGrab.y);
        double loX, hiX, loY, hiY;
        motion::boxBounds(double(screenW), double(c->frame.w), &loX, &hiX);
        motion::boxBounds(double(screenH), double(c->frame.h), &loY, &hiY);
        c->frame.x = int(std::lround(motion::clamp(rawX, loX, hiX)));
        c->frame.y = int(std::lround(motion::clamp(rawY, loY, hiY)));
        // A flick still pushing into the wall is absorbed by it; the rest of the
        // release speed goes into the springs, so the window glides.
        const double vx = motion::releaseVelocity(flickX, rawX, loX, hiX);
        const double vy = motion::releaseVelocity(flickY, rawY, loY, hiY);
        if (!c->geoLive) settleGeometry(c);
        c->geo.setVelocity(vx, vy, 0.0, 0.0);
        applyFrame(c, true);
        syncClientGeometry(c);
        updateStateAtoms(c);
    } else {
        // Where the edge *would* be without the drag's elasticity: the pointer's
        // own position. The frame is left where the drag had it, so the spring
        // closes the stretched last stretch on the way there, carrying the
        // pointer's speed into the size channels -- a dragged left edge moves the
        // origin, a dragged right edge only the width.
        Rect target = dragResizeFrame(c, edge, x, y, 0.0);
        if (target.x < 0) {
            target.w += target.x;
            target.x = 0;
        }
        if (target.y < 0) {
            target.h += target.y;
            target.y = 0;
        }
        if (target.right() > screenW) target.w = screenW - target.x;
        if (target.bottom() > screenH) target.h = screenH - target.y;
        target.w = std::max(target.w, c->minW + 2 * metrics::kBorder);
        target.h = std::max(target.h, c->minH + c->captionH + metrics::kBorder);
        c->frame = target;
        // Same rule at the border: an edge still being pushed into it stops
        // there, and a release away from it carries the speed into the springs.
        const double ax = motion::releaseVelocity(flickX, double(x), 0.0, double(screenW));
        const double ay = motion::releaseVelocity(flickY, double(y), 0.0, double(screenH));
        const double vw = (edge & 2 ? ax : 0.0) - (edge & 1 ? ax : 0.0);
        const double vh = (edge & 8 ? ay : 0.0) - (edge & 4 ? ay : 0.0);
        if (!c->geoLive) settleGeometry(c);
        c->geo.setVelocity(edge & 1 ? ax : 0.0, edge & 4 ? ay : 0.0, vw, vh);
        applyFrame(c, true);
        syncClientGeometry(c);
        // Bind the pixmap for the final size.
        c->pixW = c->pixH = 0;
        ensurePixmap(c);
        updateStateAtoms(c);
    }
}

}  // namespace wm
