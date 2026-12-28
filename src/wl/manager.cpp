// The Wayland compositor core: backend, outputs, xdg-shell policy and the frame
// loop. The shell drawing itself is the shared draw.cpp/tablet.cpp/widgets.cpp
// code, unchanged; this file supplies the platform it runs on.
#include "manager.h"

#include "wlr.h"
#include "host_output.h"
#include <xkbcommon/xkbcommon.h>

#include <linux/input-event-codes.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "apps.h"
#include "png.h"

namespace wm {
namespace {

bool traceCommit() {
    static const bool on = std::getenv("WIN11WM_COMMIT_TRACE") != nullptr;
    return on;
}

Window nextWindowId = 1;

// One listener pair per client wl_surface, so a commit of a subsurface or a
// popup -- not just of the toplevel -- schedules a repaint. Clients that paint
// video or their own decorations into child surfaces commit those surfaces on
// their own, and without this the shell only picked the new content up on its
// next idle tick.
struct SurfaceCommitTracker {
    Manager* manager = nullptr;
    struct wlr_surface* surface = nullptr;
    struct wl_listener commit{};
    struct wl_listener destroy{};
};

// X11 modifier bits, so the shared shortcut table keeps its spelling.
constexpr unsigned kShiftMask = 1u << 0;
constexpr unsigned kLockMask = 1u << 1;
constexpr unsigned kControlMask = 1u << 2;
constexpr unsigned kMod1Mask = 1u << 3;
constexpr unsigned kMod4Mask = 1u << 6;

unsigned xModifiers(uint32_t wlrMods) {
    unsigned mods = 0;
    if (wlrMods & WLR_MODIFIER_SHIFT) mods |= kShiftMask;
    if (wlrMods & WLR_MODIFIER_CAPS) mods |= kLockMask;
    if (wlrMods & WLR_MODIFIER_CTRL) mods |= kControlMask;
    if (wlrMods & WLR_MODIFIER_ALT) mods |= kMod1Mask;
    if (wlrMods & WLR_MODIFIER_LOGO) mods |= kMod4Mask;
    return mods;
}

}  // namespace

Manager::~Manager() { shutdown(); }

Client::Client() {
    // wl_list_remove() needs a real list: an all-zero wl_listener would make it
    // dereference NULL. Starting every link as a self loop makes detaching a
    // listener that was never added (or was already detached) a no-op.
    for (struct wl_listener* l : {&surfaceCommit, &surfaceDestroy, &surfaceMap,
                                  &surfaceUnmap, &toplevelDestroy, &toplevelRequestMove,
                                  &toplevelRequestResize, &toplevelRequestMaximize,
                                  &toplevelRequestFullscreen, &toplevelRequestMinimize,
                                  &toplevelTitle, &toplevelAppId, &toplevelClose,
                                  &toplevelShowMenu, &decorationDestroy})
        wl_list_init(&l->link);
}

Client::~Client() {
    detachListeners(firing);
}

void Client::detachListeners(struct wl_listener* skip) {
    for (struct wl_listener* l : {&surfaceCommit, &surfaceDestroy, &surfaceMap,
                                  &surfaceUnmap, &toplevelDestroy, &toplevelRequestMove,
                                  &toplevelRequestResize, &toplevelRequestMaximize,
                                  &toplevelRequestFullscreen, &toplevelRequestMinimize,
                                  &toplevelTitle, &toplevelAppId, &toplevelClose,
                                  &toplevelShowMenu, &decorationDestroy}) {
        // The listener that is dispatching this destruction has already been
        // unlinked by wl_signal_emit_mutable; its link now points at neighbours
        // that may be freed, so leave it alone and make the rest self loops
        // (removing those twice is then harmless).
        if (l != skip) wl_list_remove(&l->link);
        wl_list_init(&l->link);
    }
}

void Manager::removeClient(Client* c) {
    if (!c) return;
    size_t index = clients.size();
    for (size_t i = 0; i < clients.size(); ++i) {
        if (clients[i].get() == c) {
            index = i;
            break;
        }
    }
    if (index == clients.size()) return;
    if (focused == c) focused = nullptr;
    if (dragClient == c) {
        dragClient = nullptr;
        dragIsMove = false;
        dragEdge = 0;
    }
    if (settingsClient == c) settingsClient = nullptr;
    if (contextClient == c) contextClient = nullptr;
    destroyPixmap(c);
    clients.erase(clients.begin() + static_cast<ptrdiff_t>(index));
    altTabOrder.erase(std::remove(altTabOrder.begin(), altTabOrder.end(), c),
                      altTabOrder.end());
    tabletSwitchOrder.erase(std::remove(tabletSwitchOrder.begin(), tabletSwitchOrder.end(), c),
                            tabletSwitchOrder.end());
    dirty = true;
    if (!focused) focusNext(true);
}

Client* Manager::addInternalWindow(const std::string& title, int x, int y, int frameW,
                                   int frameH) {
    auto holder = std::make_unique<Client>();
    Client* c = holder.get();
    c->manager = this;
    c->id = nextWindowId++;
    c->alive = true;
    c->managed = true;
    c->mapped = true;
    c->internalSettings = true;
    c->title = title;
    c->appName = "win11wm-settings";
    c->captionH = metrics::kCaptionH;
    c->frame = Rect{x, y, frameW, frameH};
    c->restore = c->frame;
    c->drawFrame = c->frame;
    c->appear = 1.0;
    c->animMs = 0;
    clients.push_back(std::move(holder));
    settleGeometry(c);
    raiseClient(c);
    return c;
}

void Manager::stop() {
    running = false;
    if (wlDisplay) wl_display_terminate(wlDisplay);
}

void Manager::requestFrame() {
    dirty = true;
    if (!output || !output->enabled) return;
    // While the swapchain is starved there is no point asking for a frame: the
    // render pass would fail again. The tick timer retries once the backoff has
    // expired, so nothing is lost.
    if (nowMs() < frameBackoffUntil) return;
    wlr_output_schedule_frame(output);
}

void Manager::shutdown() {
    // Give the notification name back before the event loop goes away, so the
    // freedesktop daemon (or the next shell) can take over cleanly.
    notifications.stop();
    session.stop();
    // The --perf run summary, before the GL context goes away.
    comp.reportBench();
    if (tickTimer) {
        wl_event_source_remove(tickTimer);
        tickTimer = nullptr;
    }
    if (reloadSignal) {
        wl_event_source_remove(reloadSignal);
        reloadSignal = nullptr;
    }
    if (wlDisplay) {
        wl_display_destroy_clients(wlDisplay);
        wl_display_destroy(wlDisplay);
        wlDisplay = nullptr;
    }
    running = false;
}

// --------------------------------------------------------------- client table
Client* Manager::find(Window id) {
    if (!id) return nullptr;
    for (auto& c : clients) {
        if (c->id == id) return c.get();
    }
    return nullptr;
}

void Manager::updateClientList() {}
void Manager::updateWorkArea() {}
void Manager::scanExistingWindows() {}

void Manager::setCursor(int which) {
    if (!cursor || !cursorManager) return;
    static const char* const names[7] = {"left_ptr", "text", "sb_h_double_arrow",
                                         "sb_v_double_arrow", "fd_diagonal",
                                         "bd_diagonal", "hand2"};
    if (which < 0 || which > 6) which = 0;
    if (cursorShown == which) return;
    cursorShown = which;
    wlr_cursor_set_xcursor(cursor, cursorManager, names[which]);
}

void Manager::setupKeyboard(struct wlr_keyboard* kb) {
    if (!kb) return;
    struct xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names rules = {};
    struct xkb_keymap* km =
        xkb_keymap_new_from_names(ctx, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (km) {
        wlr_keyboard_set_keymap(kb, km);
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    wlr_keyboard_set_repeat_info(kb, 25, 600);
    keyboard = kb;
    keyboardKey.notify = [](struct wl_listener* kl, void* kdata) {
        Manager* m = wl_container_of(kl, m, keyboardKey);
        auto* ke = static_cast<struct wlr_keyboard_key_event*>(kdata);
        if (!m->keyboard) return;
        m->keyMods = xModifiers(wlr_keyboard_get_modifiers(m->keyboard));
        m->onKey(ke->keycode, m->keyMods, ke->state == WL_KEYBOARD_KEY_STATE_PRESSED);
    };
    wl_signal_add(&kb->events.key, &keyboardKey);
    keyboardMods.notify = [](struct wl_listener* kl, void*) {
        Manager* m = wl_container_of(kl, m, keyboardMods);
        if (m->keyboard)
            m->onKeyboardModifiers(xModifiers(wlr_keyboard_get_modifiers(m->keyboard)));
    };
    wl_signal_add(&kb->events.modifiers, &keyboardMods);
    wlr_seat_set_keyboard(seat, kb);
    refreshSeatCapabilities();
}

void Manager::refreshSeatCapabilities() {
    if (!seat) return;
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (keyboard) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    if (hasTouch) caps |= WL_SEAT_CAPABILITY_TOUCH;
    wlr_seat_set_capabilities(seat, caps);
}

void Manager::grabShellKeyboard() {
    if (shellKeyboardGrabbed || !seat) return;
    shellKeyboardGrabbed = true;
    // A client popup's grab keeps keyboard focus on the popup; clearing focus
    // here is a no-op through that grab, which is what we want.
    wlr_seat_keyboard_clear_focus(seat);
}

void Manager::ungrabShellKeyboard() {
    if (!shellKeyboardGrabbed) return;
    shellKeyboardGrabbed = false;
    if (seat && focused && focused->mapped && focused->surface)
        wlr_seat_keyboard_notify_enter(seat, focused->surface, nullptr, 0,
                                       keyboard ? &keyboard->modifiers : nullptr);
}

void Manager::grabPointer() {}
void Manager::ungrabPointer() {}
void Manager::updateFullscreenRedirection() {}

void Manager::updateStateAtoms(Client* c) {
    (void)c;
}

// --------------------------------------------------------------- geometry
Rect Manager::clientRect(const Client* c) const {
    const int capH = c->captionH > 0 ? c->captionH : 0;
    return Rect{c->frame.x + metrics::kBorder, c->frame.y + capH,
                c->frame.w - 2 * metrics::kBorder, c->frame.h - capH - metrics::kBorder};
}

void Manager::syncClientGeometry(Client* c) {
    if (!c || !c->alive || !c->toplevel) return;
    if ((c->mapped || c->configured) && c->xdg && c->xdg->initialized) {
        const Rect r = clientRect(c);
        const int cw = std::max(1, r.w);
        const int ch = std::max(1, r.h);
        if (cw != c->pendingW || ch != c->pendingH) {
            c->pendingW = cw;
            c->pendingH = ch;
            wlr_xdg_toplevel_set_size(c->toplevel, cw, ch);
        }
    }
    if (!c->mapped) return;
    c->needsRepaint = true;
    c->pixW = 0;
    c->pixH = 0;
}

void Manager::ensurePixmap(Client* c) {
    if (!c || !c->surface) return;
    if (c->tex.valid() && c->pixW == c->tex.w && c->pixH == c->tex.h) return;
    if (!c->surface->buffer) {
        if (traceCommit()) log("ensurePixmap %u: no surface buffer", c->id);
        return;
    }
    struct wlr_buffer* buffer = &c->surface->buffer->base;
    if (!comp.importBuffer(buffer, &c->tex)) {
        if (traceCommit()) log("ensurePixmap %u: import failed", c->id);
        c->pixW = c->pixH = 0;
        return;
    }
    if (traceCommit())
        log("ensurePixmap %u: ok %dx%d tex=%u buffer=%p", c->id, c->tex.w, c->tex.h,
            c->tex.tex, (void*)c->tex.buffer);
    c->pixW = c->tex.w;
    c->pixH = c->tex.h;
    c->bufferW = c->tex.w;
    c->bufferH = c->tex.h;
    c->hasAlpha = c->tex.alpha;
    c->needsRepaint = false;
}

void Manager::destroyPixmap(Client* c) {
    if (!c) return;
    comp.releaseWindowTex(&c->tex);
    c->pixW = c->pixH = 0;
}

// --------------------------------------------------------------- policy
void Manager::mapClient(Client* c) {
    if (!c || !c->managed || c->mapped) return;
    if (c->appName == "lockscreen-sidebar") placeLockscreenSidebar(c);
    // A client that asked for client-side decorations brings its own chrome
    // (Mayonnaise draws macOS traffic lights); take back the caption this shell
    // handed out when the decoration object appeared, before the window shows.
    if (c->serverDecorated && c->decoration &&
        c->decoration->requested_mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE) {
        c->serverDecorated = false;
        if (c->captionH > 0) {
            c->frame.h = std::max(1, c->frame.h - c->captionH);
            c->restore.h = std::max(1, c->restore.h - c->captionH);
        }
        c->captionH = 0;
        c->frameless = true;
        c->drawFrame = c->frame;
    }
    c->mapped = true;
    c->alive = true;
    c->closing = false;
    c->vanish = 0.0;
    c->appear = std::max(c->appear, 0.0);
    c->animFrom = c->frame;
    c->animStart = nowMs();
    c->animMs = metrics::kZoomMs;
    // The gallery pops out of the menu item that opened it: start from a small
    // rect at that point and grow into the sheet's frame while it fades in.
    if (galleryAnchor.x >= 0 && c->appName.find("widget") != std::string::npos &&
        c->appName.find("gallery") != std::string::npos) {
        const int ax = galleryAnchor.x, ay = galleryAnchor.y;
        c->animFrom = Rect{ax - 12, ay - 10, 24, 20};
        c->appear = 0.0;
        galleryAnchor = Point{-1, -1};
        dirty = true;
    }
    // A client needs wl_surface.enter to know which output it is on; browsers in
    // particular use it to pick their scale and refresh rate.
    if (output && c->surface) wlr_surface_send_enter(c->surface, output);
    syncClientGeometry(c);
    raiseClient(c);
    // The Wayland client has finally mapped: hand it the launch tile so it
    // grows out of the desktop icon and the placeholder cross-fades away. The
    // X11 path does this from mapRequest; without it the placeholder lingers
    // until its 8s timeout and the real window just pops in.
    claimLaunch(c);
    // Any Linux app that opens while tablet mode is up becomes a tablet app:
    // full screen between the status bar and the navigation bar, no caption.
    if (tabletMode && !c->tabletApp) makeTabletApp(c);
    focusClient(c, false);
    dirty = true;
    requestFrame();
}

void Manager::unmapClient(Client* c) {
    if (!c) return;
    // An app that closes itself unmaps before the shell can animate the close:
    // snapshot the last frame so it fades out like a shell-initiated close.
    if (c->tex.valid() && !c->minimized) {
        ClosingGhost g;
        g.tex = c->tex;
        g.frame = c->drawFrame.empty() ? c->frame : c->drawFrame;
        g.start = nowMs();
        g.ms = metrics::kAnimMs;
        g.from = c->closing ? float(clamp01(1.0 - c->vanish)) : 1.0f;
        g.sheet = c->appName.find("widget") != std::string::npos &&
                  c->appName.find("gallery") != std::string::npos;
        g.ownChrome = c->frameless || c->captionH <= 0;
        if (g.sheet) g.ms = 240;
        closingGhosts.push_back(g);
        c->tex = WindowTex{};
    }
    c->mapped = false;
    destroyPixmap(c);
    if (focused == c) {
        c->focused = false;
        focused = nullptr;
        focusNext(true);
    }
    dirty = true;
    requestFrame();
}

void Manager::raiseClient(Client* c) {
    if (!c) return;
    if (!clients.empty() && clients.back().get() == c) return;
    for (size_t i = 0; i < clients.size(); ++i) {
        if (clients[i].get() != c) continue;
        auto holder = std::move(clients[i]);
        clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
        clients.push_back(std::move(holder));
        break;
    }
    restack();
    dirty = true;
}

void Manager::restack() {
    // Wayland stacking is simply the order of the client list: painting walks it
    // bottom to top and hit testing walks it top to bottom, so there is nothing
    // else to push to the server.
    dirty = true;
}

void Manager::focusClient(Client* c, bool raise) {
    if (!c || !c->mapped) return;
    if (raise) raiseClient(c);
    if (focused == c) return;
    if (focused) focused->focused = false;
    focused = c;
    c->focused = true;
    if (c->toplevel) wlr_xdg_toplevel_set_activated(c->toplevel, true);
    // While a shell flyout owns the keyboard the client stays keyboard-focused
    // logically but does not get the seat's enter until ungrabShellKeyboard().
    if (seat && c->surface && !shellKeyboardGrabbed) {
        // Pass the live modifier state: enter with a null modifier pointer tells
        // the client all modifiers are released, so a focus change while Alt or
        // Ctrl is held left the client acting on the wrong modifier state until
        // the next modifier event.
        wlr_seat_keyboard_notify_enter(seat, c->surface, nullptr, 0,
                                       keyboard ? &keyboard->modifiers : nullptr);
    }
    dirty = true;
    requestFrame();
}

void Manager::focusNext(bool forward) {
    if (clients.empty()) {
        if (seat) wlr_seat_keyboard_clear_focus(seat);
        focused = nullptr;
        return;
    }
    std::vector<Client*> order;
    for (auto& c : clients) {
        if (c->mapped && !c->minimized && c->managed) order.push_back(c.get());
    }
    if (order.empty()) {
        focused = nullptr;
        return;
    }
    int idx = -1;
    for (size_t i = 0; i < order.size(); ++i) {
        if (order[i] == focused) idx = int(i);
    }
    if (idx < 0) idx = int(order.size()) - 1;
    const int n = int(order.size());
    idx = forward ? (idx + 1) % n : (idx - 1 + n) % n;
    focusClient(order[size_t(idx)], true);
}

Client* Manager::activeClient() const { return focused; }

int Manager::openWindows() const {
    int n = 0;
    for (auto& c : clients) {
        if (c->mapped && !c->minimized && c->managed) ++n;
    }
    return n;
}

void Manager::closeClient(Client* c) {
    if (!c || !c->alive || c->closing) return;
    if (c->internalSettings) {
        closeSettingsWindow();
        return;
    }
    if (c->toplevel) wlr_xdg_toplevel_send_close(c->toplevel);
    c->closing = true;
    c->animFrom = c->drawFrame;
    c->animStart = nowMs();
    c->animMs = c->tabletApp ? metrics::kTabletCloseMs : metrics::kAnimMs;
    c->closeDeadline = nowMs() + 2500.0;
    dirty = true;
}

void Manager::applyFrame(Client* c, bool animate) {
    if (!c) return;
    if (!animate) settleGeometry(c);
    else if (!c->geoLive) {
        settleGeometry(c);
        c->geoSpring = true;
    } else {
        c->geoSpring = true;
    }
    c->animFrom = c->drawFrame;
    c->animStart = nowMs();
    c->animMs = metrics::kZoomMs;
    syncClientGeometry(c);
    dirty = true;
}

void Manager::restoreClient(Client* c) {
    if (!c || !c->minimized) return;
    c->minimized = false;
    c->pixW = c->pixH = 0;
    c->mapped = true;
    ensurePixmap(c);
    dirty = true;
}

// --------------------------------------------------------------- xdg shell
void Manager::onNewToplevel(struct wlr_xdg_toplevel* toplevel) {
    struct wlr_xdg_surface* xs = toplevel->base;
    if (!xs || !xs->surface) return;
    if (find(Window(reinterpret_cast<uintptr_t>(xs)))) return;

    auto holder = std::make_unique<Client>();
    Client* c = holder.get();
    c->id = nextWindowId++;
    c->alive = true;
    c->managed = true;
    c->xdg = xs;
    c->toplevel = toplevel;
    c->surface = xs->surface;
    c->appId = toplevel->app_id ? toplevel->app_id : "";
    c->title = toplevel->title && toplevel->title[0] ? toplevel->title : "Window";
    c->appName = c->appId;
    std::transform(c->appName.begin(), c->appName.end(), c->appName.begin(),
                   [](unsigned char ch) { return char(std::tolower(ch)); });
    // The caption is only ours when the client asks us to decorate it (see the
    // xdg-decoration handler): a CSD client brings its own title bar. The
    // widget gallery is a sheet regardless: it carries its own Cancel button.
    c->frameless = (c->appName.find("widget") != std::string::npos &&
                    c->appName.find("gallery") != std::string::npos) ||
                   c->appName == "lockscreen-sidebar";
    if (c->appName == "lockscreen-sidebar") {
        c->skipTaskbar = true;
        c->skipPager = true;
    }
    c->captionH = (c->serverDecorated && !c->frameless) ? metrics::kCaptionH : 0;
    c->minW = 1;
    c->minH = 1;
    c->pendingW = 800;
    c->pendingH = 600;
    c->restore = Rect{0, 0, 800 + 2 * metrics::kBorder,
                     600 + c->captionH + metrics::kBorder};
    c->frame = c->restore;
    c->drawFrame = c->restore;
    c->hasAlpha = true;
    clients.push_back(std::move(holder));

    // Listen to the surface and toplevel for the lifetime of the client. The
    // listeners recover the Client with wl_container_of and then reach the
    // compositor through Client::manager.
    c->manager = this;
    c->surfaceCommit.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, surfaceCommit);
        if (cl && cl->manager) cl->manager->onSurfaceCommit(cl);
    };
    wl_signal_add(&xs->surface->events.commit, &c->surfaceCommit);

    c->surfaceDestroy.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, surfaceDestroy);
        // This listener is already unlinked from the signal; the client's
        // destructor must not try again.
        if (cl) cl->firing = l;
        if (cl && cl->manager) cl->manager->onToplevelDestroy(cl);
    };
    wl_signal_add(&xs->surface->events.destroy, &c->surfaceDestroy);

    c->surfaceMap.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, surfaceMap);
        if (cl && cl->manager) cl->manager->mapClient(cl);
    };
    wl_signal_add(&xs->surface->events.map, &c->surfaceMap);

    c->surfaceUnmap.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, surfaceUnmap);
        if (cl && cl->manager) cl->manager->unmapClient(cl);
    };
    wl_signal_add(&xs->surface->events.unmap, &c->surfaceUnmap);

    c->toplevelDestroy.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelDestroy);
        if (cl) cl->firing = l;
        if (cl && cl->manager) cl->manager->onToplevelDestroy(cl);
    };
    wl_signal_add(&toplevel->events.destroy, &c->toplevelDestroy);

    c->toplevelTitle.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelTitle);
        if (cl && cl->toplevel && cl->toplevel->title) cl->title = cl->toplevel->title;
        if (cl && cl->manager) {
            cl->manager->dirty = true;
            cl->manager->requestFrame();
        }
    };
    wl_signal_add(&toplevel->events.set_title, &c->toplevelTitle);

    c->toplevelAppId.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelAppId);
        if (cl && cl->toplevel && cl->toplevel->app_id) {
            cl->appId = cl->toplevel->app_id;
            cl->appName = cl->appId;
            std::transform(cl->appName.begin(), cl->appName.end(), cl->appName.begin(),
                           [](unsigned char ch) { return char(std::tolower(ch)); });
        }
        if (cl && cl->manager) {
            if (cl->appName == "lockscreen-sidebar") {
                cl->manager->placeLockscreenSidebar(cl);
            }
            cl->manager->dirty = true;
            cl->manager->requestFrame();
        }
    };
    wl_signal_add(&toplevel->events.set_app_id, &c->toplevelAppId);

    // xdg-shell has no window-type property: a toplevel with a parent is the
    // closest equivalent of an X11 transient/dialog. Mark it so the shell's
    // shared policy can treat it like one.
    c->toplevelSetParent.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelSetParent);
        if (cl && cl->toplevel) cl->isDialog = cl->toplevel->parent != nullptr;
    };
    wl_signal_add(&toplevel->events.set_parent, &c->toplevelSetParent);
    c->isDialog = toplevel->parent != nullptr;

    c->toplevelRequestMove.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelRequestMove);
        if (cl && cl->manager) cl->manager->beginInteractiveMove(cl);
    };
    wl_signal_add(&toplevel->events.request_move, &c->toplevelRequestMove);

    c->toplevelRequestResize.notify = [](struct wl_listener* l, void* data) {
        Client* cl = wl_container_of(l, cl, toplevelRequestResize);
        auto* ev = static_cast<struct wlr_xdg_toplevel_resize_event*>(data);
        if (!cl || !cl->manager) return;
        int edge = 0;
        if (ev->edges & WLR_EDGE_LEFT) edge |= 1;
        if (ev->edges & WLR_EDGE_RIGHT) edge |= 2;
        if (ev->edges & WLR_EDGE_TOP) edge |= 4;
        if (ev->edges & WLR_EDGE_BOTTOM) edge |= 8;
        if (edge) cl->manager->beginResize(cl, edge, int(cl->manager->pointerX),
                                           int(cl->manager->pointerY));
    };
    wl_signal_add(&toplevel->events.request_resize, &c->toplevelRequestResize);

    c->toplevelRequestMaximize.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelRequestMaximize);
        if (cl && cl->manager && cl->toplevel)
            cl->manager->setMaximized(cl, cl->toplevel->requested.maximized,
                                      cl->toplevel->requested.maximized);
    };
    wl_signal_add(&toplevel->events.request_maximize, &c->toplevelRequestMaximize);

    c->toplevelRequestFullscreen.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelRequestFullscreen);
        if (cl && cl->manager && cl->toplevel)
            cl->manager->setFullscreen(cl, cl->toplevel->requested.fullscreen);
    };
    wl_signal_add(&toplevel->events.request_fullscreen, &c->toplevelRequestFullscreen);

    c->toplevelRequestMinimize.notify = [](struct wl_listener* l, void*) {
        Client* cl = wl_container_of(l, cl, toplevelRequestMinimize);
        if (cl && cl->manager) cl->manager->minimizeClient(cl, true);
    };
    wl_signal_add(&toplevel->events.request_minimize, &c->toplevelRequestMinimize);

    c->toplevelShowMenu.notify = [](struct wl_listener* l, void* data) {
        Client* cl = wl_container_of(l, cl, toplevelShowMenu);
        auto* ev = static_cast<struct wlr_xdg_toplevel_show_window_menu_event*>(data);
        if (cl && cl->manager) cl->manager->showContextMenu(cl, ev->x, ev->y);
    };
    wl_signal_add(&toplevel->events.request_show_window_menu, &c->toplevelShowMenu);
    c->listenersAdded = true;

    // The first configure has to wait for the client's initial commit: xdg-shell
    // only accepts one once the surface is initialized, and a configure before
    // that leaves some clients waiting forever for a size they can use.
    placeNewClient(c);
    dirty = true;
}

void Manager::onSurfaceCommit(Client* c) {
    if (!c || !c->surface || !c->xdg || !c->xdg->initialized) return;

    // xdg-decoration is bound before the surface's initial commit, but a
    // configure cannot be scheduled until that commit has initialized the
    // xdg_surface. Apply the mode we chose for the client here instead of in
    // the new_decoration handler.
    if (c->decoration && !c->decorationModeSet) {
        wlr_xdg_toplevel_decoration_v1_set_mode(
            c->decoration, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        c->decorationModeSet = true;
    }

    if (c->toplevel) {
        // xdg_toplevel carries the size hints in its committed state, the
        // Wayland equivalent of WM_NORMAL_HINTS. Keep the shared resize policy
        // working against the client's own content size.
        c->minW = std::max(1, c->toplevel->current.min_width);
        c->minH = std::max(1, c->toplevel->current.min_height);
        c->maxW = c->toplevel->current.max_width;
        c->maxH = c->toplevel->current.max_height;
    }

    if (!c->configured) {
        // The surface is initialized now, so it can take its first configure:
        // the size the Fluent frame leaves for the client's content.
        c->configured = true;
        const Rect r = clientRect(c);
        c->pendingW = std::max(1, r.w);
        c->pendingH = std::max(1, r.h);
        wlr_xdg_toplevel_set_size(c->toplevel, c->pendingW, c->pendingH);
        dirty = true;
        requestFrame();
        return;
    }

    // Re-import on every commit: the surface points at a new buffer, and the
    // one we were sampling is the client's to recycle.
    if (traceCommit())
        log("commit %u: mapped=%d buffer=%p tex.valid=%d tex.buffer=%p", c->id,
            int(c->mapped),
            c->surface->buffer ? (void*)&c->surface->buffer->base : nullptr,
            int(c->tex.valid()),
            (void*)c->tex.buffer);
    c->pixW = c->pixH = 0;
    ensurePixmap(c);
    if (!c->mapped) mapClient(c);
    dirty = true;
    requestFrame();
}

// wlr_surface_for_each_surface reports each surface of a tree (the toplevel
// itself first, then its subsurfaces and popups) with its offset from the root,
// in surface-local pixels. The toplevel is already on screen through the window
// shader, so only the children are blitted here.
struct SurfacePass {
    Manager* mgr = nullptr;
    struct wlr_surface* root = nullptr;
    Rect frame{};
    Rect content{};
    float radius = 0.f;
    float opacity = 1.f;
    bool maximized = false;
    // Window geometry origin inside the client's buffer: child surface offsets
    // are in buffer space, the content rect starts at the window geometry.
    int geoX = 0, geoY = 0;
};

void Manager::surfaceDrawIterator(struct wlr_surface* surface, int sx, int sy, void* data) {
    auto* pass = static_cast<SurfacePass*>(data);
    if (!surface || surface == pass->root || !surface->buffer) return;
    if (surface->current.width <= 0 || surface->current.height <= 0) return;
    WindowTex t;
    if (!pass->mgr->comp.importBuffer(&surface->buffer->base, &t)) return;
    const Rect dst{pass->content.x + sx - pass->geoX, pass->content.y + sy - pass->geoY,
                   surface->current.width, surface->current.height};
    pass->mgr->comp.drawWindowContent(t, dst, pass->frame, pass->content, pass->radius,
                                      pass->maximized, pass->opacity);
    pass->mgr->comp.releaseWindowTex(&t);
}

void Manager::drawClientSubsurfaces(Client* c, const Rect& frame, const Rect& content,
                                   float radius, bool maximized, float opacity) {
    if (!c || !c->surface || !c->mapped || opacity <= 0.01f) return;
    if (content.w <= 0 || content.h <= 0) return;
    SurfacePass pass;
    pass.mgr = this;
    pass.root = c->surface;
    pass.frame = frame;
    pass.content = content;
    pass.radius = radius;
    pass.opacity = opacity;
    pass.maximized = maximized;
    if (c->xdg) {
        pass.geoX = c->xdg->current.geometry.x;
        pass.geoY = c->xdg->current.geometry.y;
    }
    wlr_surface_for_each_surface(c->surface, surfaceDrawIterator, &pass);
}

void Manager::popupDrawIterator(struct wlr_surface* surface, int sx, int sy, void* data) {
    auto* pass = static_cast<SurfacePass*>(data);
    if (!surface || !surface->buffer) return;
    if (surface->current.width <= 0 || surface->current.height <= 0) return;
    WindowTex t;
    if (!pass->mgr->comp.importBuffer(&surface->buffer->base, &t)) return;
    const Rect dst{pass->content.x + sx - pass->geoX, pass->content.y + sy - pass->geoY,
                   surface->current.width, surface->current.height};
    // Popups bring their own shadow and rounded corners in the buffer, and may
    // extend past the parent window, so this is an unclipped blit rather than
    // the window-content path used for subsurfaces.
    pass->mgr->comp.drawTex(t.tex, dst, 0.f, Color{1.f, 1.f, 1.f, 1.f}, pass->opacity,
                            true, t.alpha);
    pass->mgr->comp.releaseWindowTex(&t);
}

void Manager::drawClientPopups(Client* c) {
    if (!c || !c->xdg || !c->mapped || c->minimized || !c->alive || c->closing)
        return;
    if (c->internalSettings) return;
    float opacity = float(std::clamp(c->appear, 0.0, 1.0));
    if (c->vanish > 0.0) opacity *= float(1.0 - c->vanish);
    if (opacity <= 0.01f) return;
    const Rect f = c->drawFrame;
    const int capH = c->captionH > 0 ? c->captionH : 0;
    const Rect content{f.x + metrics::kBorder, f.y + capH,
                       f.w - 2 * metrics::kBorder, f.h - capH - metrics::kBorder};
    if (content.w <= 0 || content.h <= 0) return;
    SurfacePass pass;
    pass.mgr = this;
    pass.content = content;
    pass.opacity = opacity;
    if (c->xdg) {
        pass.geoX = c->xdg->current.geometry.x;
        pass.geoY = c->xdg->current.geometry.y;
    }
    wlr_xdg_surface_for_each_popup_surface(c->xdg, popupDrawIterator, &pass);
}

void Manager::drawDragIcon() {
    if (!seat || !seat->drag || !seat->drag->icon) return;
    struct wlr_surface* surface = seat->drag->icon->surface;
    if (!surface || !surface->buffer) return;
    if (surface->current.width <= 0 || surface->current.height <= 0) return;
    WindowTex t;
    if (!comp.importBuffer(&surface->buffer->base, &t)) return;
    const Rect dst{int(cursor ? cursor->x : pointerX), int(cursor ? cursor->y : pointerY),
                   surface->current.width, surface->current.height};
    comp.drawTex(t.tex, dst, 0.f, Color{1.f, 1.f, 1.f, 1.f}, 1.0f, true, t.alpha);
    comp.releaseWindowTex(&t);
}

void Manager::onToplevelDestroy(Client* c) {
    if (!c) return;
    c->alive = false;
    removeClient(c);
    dirty = true;
    requestFrame();
}

void Manager::unconstrainPopup(struct wlr_xdg_popup* popup) {
    if (!popup || !popup->parent || !popup->base || !popup->base->initialized)
        return;

    // Find the toplevel at the root of this popup tree and the client that owns
    // it. Nested popups (a submenu of a context menu) walk up through their
    // parent popups until they reach the toplevel.
    struct wlr_xdg_surface* root =
        wlr_xdg_surface_try_from_wlr_surface(popup->parent);
    while (root && root->role == WLR_XDG_SURFACE_ROLE_POPUP && root->popup) {
        if (!root->popup->parent) break;
        root = wlr_xdg_surface_try_from_wlr_surface(root->popup->parent);
    }
    if (!root || root->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) return;
    Client* c = nullptr;
    for (auto& cl : clients) {
        if (cl->xdg == root) {
            c = cl.get();
            break;
        }
    }
    if (!c) return;

    // Keep the popup inside the usable area. The constraint box is in the root
    // toplevel surface's coordinate space, whose origin is the buffer origin,
    // not the window geometry origin.
    const Rect r = clientRect(c);
    const struct wlr_box g = root->current.geometry;
    const Rect wa = workArea();
    const struct wlr_box box{wa.x - r.x + g.x, wa.y - r.y + g.y, wa.w, wa.h};
    wlr_xdg_popup_unconstrain_from_box(popup, &box);
}

void Manager::onNewPopup(struct wlr_xdg_popup* popup) {
    if (!popup || !popup->parent) return;
    popup->base->data = this;

    // A configure cannot be scheduled before the popup's xdg_surface has seen
    // its initial commit, and new_popup is emitted before that commit. Apply
    // the constraint on the first commit instead.
    if (popup->base->initialized) {
        unconstrainPopup(popup);
        return;
    }

    struct PendingPopup {
        Manager* manager;
        struct wlr_xdg_popup* popup;
        struct wl_listener commit;
        struct wl_listener destroy;
        bool done = false;
    };
    auto* pending = new PendingPopup{this, popup, {}, {}, false};
    pending->commit.notify = [](struct wl_listener* l, void*) {
        PendingPopup* p = wl_container_of(l, p, commit);
        // Do not free the listener from inside wl_signal_emit_mutable(): the
        // emitter walks the list after the callback returns. Keep it attached
        // and only constrain once; popup destruction unlinks it.
        if (p->done || !p->popup || !p->popup->base || !p->popup->base->initialized)
            return;
        p->done = true;
        p->manager->unconstrainPopup(p->popup);
    };
    wl_signal_add(&popup->base->surface->events.commit, &pending->commit);
    pending->destroy.notify = [](struct wl_listener* l, void*) {
        PendingPopup* p = wl_container_of(l, p, destroy);
        wl_list_remove(&p->commit.link);
        delete p;
    };
    wl_signal_add(&popup->events.destroy, &pending->destroy);
}

Client* Manager::clientForSurface(struct wlr_surface* surface) const {
    if (!surface) return nullptr;
    struct wlr_surface* root = wlr_surface_get_root_surface(surface);
    for (auto& c : clients) {
        if (c->surface == root) return c.get();
    }
    return nullptr;
}

void Manager::beginInteractiveMove(Client* c) {
    if (!c) return;
    beginMove(c, pointerX, pointerY);
}

void Manager::onRequestMove(Client*, struct wlr_seat_pointer_request_set_cursor_event*) {}

// --------------------------------------------------------------- output
namespace {
// Reads the output framebuffer back into a binary PPM. The GL framebuffer's
// first row is the top of the screen (that is the orientation the output pass
// renders in), so no flip is needed.
void dumpFrameToFile(const std::string& path, int w, int h) {
    std::vector<unsigned char> rgba(size_t(w) * size_t(h) * 4u);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (size_t i = 0; i < rgba.size(); i += 4) {
        std::fputc(rgba[i], f);
        std::fputc(rgba[i + 1], f);
        std::fputc(rgba[i + 2], f);
    }
    std::fclose(f);
    log("wrote %s (%dx%d)", path.c_str(), w, h);
}
void sendSurfaceFrameDone(struct wlr_surface* surface, int, int, void* data) {
    if (surface)
        wlr_surface_send_frame_done(surface, static_cast<struct timespec*>(data));
}
}  // namespace

void Manager::syncOutputSize() {
    if (!output) return;
    const int w = output->width;
    const int h = output->height;
    if (w <= 1 || h <= 1 || (w == screenW && h == screenH)) return;
    screenW = w;
    screenH = h;
    comp.resize(w, h);
    // Hit testing and the paint order both depend on these rectangles, so they
    // are rebuilt before the next event, not lazily inside render().
    layoutTaskbar();
    layoutDesktopIcons();
    dirty = true;
}

void Manager::renderFrameOnOutput() {
    if (!output || !output->enabled) return;
    syncOutputSize();
    // The output's frame event is the display link: step the shell's motion by
    // exactly one refresh interval here, at the moment before its pixels are
    // produced, and only then decide whether there is anything to present. This
    // is what makes an animation's position and its presentation agree -- the
    // old order (step on a 16 ms timer, draw whenever the timer was late) is
    // what made motion look uneven.
    const double frameNow = nowMs();
    const bool moved = tickAnimations(frameNow);
    // Ask for the next frame from *inside* the frame callback, not after the
    // present: the request then names the very next vblank, so consecutive
    // frames are one refresh period apart instead of one period plus however
    // long this one took to draw. A backend that schedules relative to the
    // request (headless) shows the difference directly; a vblank-locked one
    // (DRM, nested Wayland) targets the same scanout either way.
    // A nested Wayland output already gets a frame event from the host at the
    // next vblank after every commit. Scheduling another frame from inside that
    // callback makes wlroots send one immediately, so we render ahead of the
    // host and eventually starve the swapchain ("No free output buffer slot"),
    // which shows up as dropped frames and sluggish animation. Headless and DRM
    // outputs have no host callback to pace them, so they still need the request.
    if (moved && !nested) wlr_output_schedule_frame(output);
    // A commit asks the backend for another frame event once the buffer has been
    // presented. Rendering unconditionally here therefore never goes idle: the
    // compositor would rebuild and present the whole shell at the monitor's
    // refresh rate even with nothing on screen changing. Only draw when an event
    // or the step above marked the shell dirty (or a --frames self test asks for
    // every frame).
    if (!dirty && !(opts && opts->frames > 0)) return;

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    struct wlr_render_pass* pass = wlr_output_begin_render_pass(output, &state, nullptr, nullptr);
    if (!pass) {
        wlr_output_state_finish(&state);
        // The host compositor has not released an output buffer yet (it is
        // still compositing the previous one, or our window is not visible).
        // Back off for a frame, exponentially, so a starved swapchain costs a
        // handful of attempts instead of a flood of failed render passes.
        ++frameStarveCount;
        const int shift = std::min(frameStarveCount, 4);
        frameBackoffUntil = nowMs() + double(16 << shift);
        return;
    }
    frameStarveCount = 0;
    render();
    comp.present();
    static bool loggedRenderer = false;
    if (!loggedRenderer) {
        loggedRenderer = true;
        log("renderer: %s | %s | %s", comp.vendorName().c_str(),
            comp.rendererName().c_str(), comp.glVersion().c_str());
    }
    if (!opts->dumpPath.empty() && opts->frames > 0 && framesRendered + 1 >= opts->frames)
        dumpFrameToFile(opts->dumpPath, screenW, screenH);
    wlr_render_pass_submit(pass);
    if (presentation) {
        for (auto& cp : clients) {
            if (cp->mapped && cp->surface)
                wlr_presentation_surface_textured_on_output(cp->surface, output);
        }
    }
    if (!wlr_output_commit_state(output, &state)) {
        // Nothing was presented, so do not count it as a frame and let the
        // backoff throttle the retry.
        wlr_output_state_finish(&state);
        frameBackoffUntil = nowMs() + 16.0;
        return;
    }
    wlr_output_state_finish(&state);

    // A client only draws again once its frame callback has fired, so every
    // surface that was on screen this frame has to be told the frame is done.
    // The whole tree matters: a subsurface or popup that only ever sees its
    // parent's callbacks never draws again (video, tooltips, client-drawn
    // decorations). wlr_xdg_surface_for_each_surface walks the toplevel, its
    // subsurfaces and its popup tree.
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    for (auto& cp : clients) {
        if (!cp->mapped) continue;
        if (cp->xdg)
            wlr_xdg_surface_for_each_surface(cp->xdg, sendSurfaceFrameDone, &now);
        else if (cp->surface)
            wlr_surface_send_frame_done(cp->surface, &now);
    }
    // A drag-and-drop image is a client surface too; it animates while it is
    // carried around, not only when it is first attached.
    if (seat && seat->drag && seat->drag->icon && seat->drag->icon->surface)
        wlr_surface_send_frame_done(seat->drag->icon->surface, &now);

    ++framesRendered;
    dirty = false;

    if (!pendingLaunches.empty()) {
        for (const std::string& cmd : pendingLaunches) launchApp(cmd);
        pendingLaunches.clear();
    }
    if (opts && opts->frames > 0 && framesRendered >= opts->frames) stop();
}

// --------------------------------------------------------------- run
int Manager::run(const Options& options) {
    opts = &options;
    nested = !options.headless && !options.drm;
    wlr_log_init(std::getenv("WIN11WM_DEBUG") ? WLR_DEBUG : WLR_ERROR, nullptr);

    wlDisplay = wl_display_create();
    if (!wlDisplay) {
        log("cannot create the Wayland display");
        return 1;
    }
    struct wl_event_loop* evloop = wl_display_get_event_loop(wlDisplay);

    // Backend: nested inside the host Wayland server by default (that is what a
    // development run uses), headless for scripted frame dumps, and the
    // session/DRM autodetection otherwise.
    if (options.headless) {
        backend = wlr_headless_backend_create(evloop);
        nested = false;
    } else if (options.drm) {
        backend = wlr_backend_autocreate(evloop, nullptr);
        nested = false;
    } else if (std::getenv("WAYLAND_DISPLAY")) {
        backend = wlr_wl_backend_create(evloop, nullptr);
        nested = true;
    } else {
        backend = wlr_backend_autocreate(evloop, nullptr);
        nested = false;
    }
    if (!backend) {
        log("cannot create a wlroots backend");
        return 1;
    }

    renderer = wlr_renderer_autocreate(backend);
    if (!renderer) {
        log("cannot create a renderer (no GPU and no software renderer allowed)");
        return 1;
    }
    allocator = wlr_allocator_autocreate(backend, renderer);
    if (!allocator) {
        log("cannot create an allocator");
        return 1;
    }
    wlr_renderer_init_wl_display(renderer, wlDisplay);

    struct wlr_compositor* compositor = wlr_compositor_create(wlDisplay, 6, renderer);
    wlr_subcompositor_create(wlDisplay);
    wlr_data_device_manager_create(wlDisplay);
    wlr_primary_selection_v1_device_manager_create(wlDisplay);
    wlr_viewporter_create(wlDisplay);
    wlr_fractional_scale_manager_v1_create(wlDisplay, 1);
    presentation = wlr_presentation_create(wlDisplay, backend);
    outputLayout = wlr_output_layout_create(wlDisplay);
    wlr_xdg_output_manager_v1_create(wlDisplay, outputLayout);
    seat = wlr_seat_create(wlDisplay, "seat0");
    // The shell always has a cursor (a pointer, a touch translated to one, or a
    // virtual pointer), so advertise a pointer even before a device arrives.
    // Without this a client that connects before the first input device -- or on
    // a backend that has none, such as headless -- never binds wl_pointer and so
    // never receives any click we forward to it.
    wlr_seat_set_capabilities(seat, WL_SEAT_CAPABILITY_POINTER);
    xdgShell = wlr_xdg_shell_create(wlDisplay, 3);

    // Any committed client surface changes what is on screen: the toplevel is
    // re-imported by onSurfaceCommit(), child surfaces are imported while the
    // window is drawn. Mark the frame dirty for all of them.
    if (compositor) {
        newSurface.notify = [](struct wl_listener* l, void* data) {
            Manager* m = wl_container_of(l, m, newSurface);
            auto* surface = static_cast<struct wlr_surface*>(data);
            if (!surface) return;
            auto* tracker = new SurfaceCommitTracker{m, surface, {}, {}};
            tracker->commit.notify = [](struct wl_listener* cl, void*) {
                SurfaceCommitTracker* t = wl_container_of(cl, t, commit);
                if (!t->manager) return;
                t->manager->dirty = true;
                t->manager->requestFrame();
            };
            wl_signal_add(&surface->events.commit, &tracker->commit);
            tracker->destroy.notify = [](struct wl_listener* dl, void*) {
                SurfaceCommitTracker* t = wl_container_of(dl, t, destroy);
                wl_list_remove(&t->commit.link);
                wl_list_init(&t->commit.link);
                wl_list_init(&t->destroy.link);
                delete t;
            };
            wl_signal_add(&surface->events.destroy, &tracker->destroy);
        };
        wl_signal_add(&compositor->events.new_surface, &newSurface);
    }

    if (struct wlr_xdg_activation_v1* activation = wlr_xdg_activation_v1_create(wlDisplay)) {
        requestActivate.notify = [](struct wl_listener* l, void* data) {
            Manager* m = wl_container_of(l, m, requestActivate);
            auto* ev = static_cast<struct wlr_xdg_activation_v1_request_activate_event*>(data);
            Client* c = m->clientForSurface(ev->surface);
            if (!c) return;
            if (c->minimized) m->restoreClient(c);
            m->focusClient(c, true);
        };
        wl_signal_add(&activation->events.request_activate, &requestActivate);
    }

    // Clipboard and primary selection: the data-device manager only forwards
    // the client's request; the compositor owns the actual selection.
    requestSetSelection.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, requestSetSelection);
        auto* ev = static_cast<struct wlr_seat_request_set_selection_event*>(data);
        wlr_seat_set_selection(m->seat, ev->source, ev->serial);
    };
    wl_signal_add(&seat->events.request_set_selection, &requestSetSelection);

    requestSetPrimarySelection.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, requestSetPrimarySelection);
        auto* ev = static_cast<struct wlr_seat_request_set_primary_selection_event*>(data);
        wlr_seat_set_primary_selection(m->seat, ev->source, ev->serial);
    };
    wl_signal_add(&seat->events.request_set_primary_selection, &requestSetPrimarySelection);

    requestStartDrag.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, requestStartDrag);
        auto* ev = static_cast<struct wlr_seat_request_start_drag_event*>(data);
        if (ev->drag->grab_type == WLR_DRAG_GRAB_KEYBOARD_POINTER) {
            wlr_seat_start_pointer_drag(m->seat, ev->drag, ev->serial);
        } else {
            wlr_seat_start_drag(m->seat, ev->drag, ev->serial);
        }
    };
    wl_signal_add(&seat->events.request_start_drag, &requestStartDrag);

    struct wlr_xdg_decoration_manager_v1* deco =
        wlr_xdg_decoration_manager_v1_create(wlDisplay);
    if (deco) {
        decorationNew.notify = [](struct wl_listener* l, void* data) {
            Manager* m = wl_container_of(l, m, decorationNew);
            auto* d = static_cast<struct wlr_xdg_toplevel_decoration_v1*>(data);
            if (!d || !d->toplevel) return;
            Client* decoC = nullptr;
            for (auto& cl : m->clients) {
                if (cl->toplevel == d->toplevel) {
                    decoC = cl.get();
                    break;
                }
            }
            if (!decoC) return;

            // A client may replace its decoration object. Detach the listener
            // from the old one before reusing the link.
            if (decoC->decoration && decoC->decoration != d) {
                wl_list_remove(&decoC->decorationDestroy.link);
                wl_list_init(&decoC->decorationDestroy.link);
            }
            decoC->decoration = d;
            decoC->decorationModeSet = false;
            decoC->decorationDestroy.notify = [](struct wl_listener* dl, void*) {
                Client* cl = wl_container_of(dl, cl, decorationDestroy);
                cl->decoration = nullptr;
                cl->decorationModeSet = false;
                wl_list_init(&dl->link);
            };
            wl_signal_add(&d->events.destroy, &decoC->decorationDestroy);

            // Only clients that actually bind xdg-decoration get our Fluent
            // caption; a CSD client keeps its own title bar and must not get a
            // second one from us.
            if (!decoC->serverDecorated) {
                decoC->serverDecorated = true;
                if (decoC->appName.find("widget") != std::string::npos &&
                    decoC->appName.find("gallery") != std::string::npos)
                    decoC->frameless = true;
                if (!decoC->fullscreen && !decoC->frameless) {
                    // The frame now has a caption bar the client never asked
                    // for: grow it downward so the window keeps the position it
                    // already has (a new client is placed by placeNewClient).
                    const int capH = metrics::kCaptionH;
                    decoC->captionH = capH;
                    for (Rect* r : {&decoC->frame, &decoC->restore}) r->h += capH;
                    decoC->drawFrame = decoC->frame;
                    m->dirty = true;
                }
            }

            // The initial commit may already have happened (a client can bind
            // decorations late), in which case the mode can be applied now.
            if (decoC->xdg && decoC->xdg->initialized) {
                wlr_xdg_toplevel_decoration_v1_set_mode(
                    d, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
                decoC->decorationModeSet = true;
            }
        };
        wl_signal_add(&deco->events.new_toplevel_decoration, &decorationNew);
    }

    cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(cursor, outputLayout);
    cursorManager = wlr_xcursor_manager_create(nullptr, 24);
    wlr_xcursor_manager_load(cursorManager, 1);
    setCursor(0);

    // A focused client can supply its own cursor image (an I-beam, a resize
    // arrow). Only honour it while it owns pointer focus; over the shell the
    // shell's cursor wins again.
    requestSetCursor.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, requestSetCursor);
        auto* ev = static_cast<struct wlr_seat_pointer_request_set_cursor_event*>(data);
        if (ev->seat_client != m->seat->pointer_state.focused_client) return;
        wlr_cursor_set_surface(m->cursor, ev->surface, ev->hotspot_x, ev->hotspot_y);
        m->cursorShown = -1;
    };
    wl_signal_add(&seat->events.request_set_cursor, &requestSetCursor);

    if (struct wlr_cursor_shape_manager_v1* shapes =
            wlr_cursor_shape_manager_v1_create(wlDisplay, 1)) {
        requestSetShape.notify = [](struct wl_listener* l, void* data) {
            Manager* m = wl_container_of(l, m, requestSetShape);
            auto* ev =
                static_cast<struct wlr_cursor_shape_manager_v1_request_set_shape_event*>(data);
            if (ev->device_type != WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER) return;
            const char* name = wlr_cursor_shape_v1_name(ev->shape);
            if (!name || !m->cursorManager) return;
            wlr_cursor_set_xcursor(m->cursor, m->cursorManager, name);
            m->cursorShown = -1;
        };
        wl_signal_add(&shapes->events.request_set_shape, &requestSetShape);
    }

    newOutput.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, newOutput);
        auto* o = static_cast<struct wlr_output*>(data);
        if (!m->output) {
            m->output = o;
            m->screenW = o->width;
            m->screenH = o->height;
        }
        if (!wlr_output_init_render(o, m->allocator, m->renderer)) return;
        if (m->opts && m->opts->width > 0 && m->opts->height > 0 &&
            wlr_output_is_wl(o) &&
            !wm_wl_output_set_size(o, m->opts->width, m->opts->height))
            log("cannot request nested output size %dx%d", m->opts->width,
                m->opts->height);
        struct wlr_output_state st;
        wlr_output_state_init(&st);
        wlr_output_state_set_enabled(&st, true);
        if (o->current_mode) wlr_output_state_set_mode(&st, o->current_mode);
        else if (o->width <= 0 || o->height <= 0)
            wlr_output_state_set_custom_mode(&st, 1280, 800, 60000);
        if (!wlr_output_commit_state(o, &st)) {
            wlr_log(WLR_ERROR, "output commit failed");
        }
        wlr_output_state_finish(&st);
        wlr_output_create_global(o, m->wlDisplay);
        wlr_output_layout_add_auto(m->outputLayout, o);
        if (m->opts && m->opts->fullscreen && wlr_output_is_wl(o) &&
            !wm_wl_output_set_fullscreen(o))
            log("cannot fullscreen the nested output");
        m->outputFrame.notify = [](struct wl_listener* l, void*) {
            Manager* mm = wl_container_of(l, mm, outputFrame);
            mm->renderFrameOnOutput();
        };
        wl_signal_add(&o->events.frame, &m->outputFrame);
        // The backend asks the compositor to apply a state when the host window
        // is resized (nested) or the mode is changed. Without committing it the
        // output keeps its old swapchain size and every later frame is stretched
        // into, or clipped by, a buffer of the wrong dimensions.
        m->outputRequestState.notify = [](struct wl_listener* l, void* data) {
            Manager* mm = wl_container_of(l, mm, outputRequestState);
            auto* ev = static_cast<struct wlr_output_event_request_state*>(data);
            if (!ev || !ev->output || !ev->state) return;
            if (!wlr_output_commit_state(ev->output, ev->state)) {
                wlr_log(WLR_ERROR, "output request_state commit failed");
                return;
            }
            // The new buffer has a new size; draw and present one frame at that
            // size so the resize is visible immediately instead of on the next
            // unrelated event.
            mm->requestFrame();
        };
        wl_signal_add(&o->events.request_state, &m->outputRequestState);
        m->outputDestroy.notify = [](struct wl_listener* l, void*) {
            Manager* mm = wl_container_of(l, mm, outputDestroy);
            mm->output = nullptr;
        };
        wl_signal_add(&o->events.destroy, &m->outputDestroy);
        log("output %s: %dx%d", o->name, o->width, o->height);
    };
    wl_signal_add(&backend->events.new_output, &newOutput);

    newInput.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, newInput);
        auto* dev = static_cast<struct wlr_input_device*>(data);
        if (dev->type == WLR_INPUT_DEVICE_KEYBOARD) {
            m->setupKeyboard(wlr_keyboard_from_input_device(dev));
        }
        // Pointer, touch and tablet devices only reach the cursor once they are
        // attached to it; without this the shell never sees a motion or a button.
        if (dev->type == WLR_INPUT_DEVICE_POINTER || dev->type == WLR_INPUT_DEVICE_TOUCH ||
            dev->type == WLR_INPUT_DEVICE_TABLET) {
            wlr_cursor_attach_input_device(m->cursor, dev);
        }
        if (dev->type == WLR_INPUT_DEVICE_TOUCH) m->hasTouch = true;
        m->refreshSeatCapabilities();
    };
    wl_signal_add(&backend->events.new_input, &newInput);

    // wlroots 0.18 announces a surface before its role is known, so
    // `new_surface` cannot tell a toplevel from a popup. `new_toplevel` is the
    // event that carries the xdg_toplevel, and is what a window is built from.
    newXdgSurface.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, newXdgSurface);
        m->onNewToplevel(static_cast<struct wlr_xdg_toplevel*>(data));
    };
    wl_signal_add(&xdgShell->events.new_toplevel, &newXdgSurface);

    newPopup.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, newPopup);
        m->onNewPopup(static_cast<struct wlr_xdg_popup*>(data));
    };
    wl_signal_add(&xdgShell->events.new_popup, &newPopup);

    cursorMotion.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, cursorMotion);
        auto* ev = static_cast<struct wlr_pointer_motion_event*>(data);
        wlr_cursor_move(m->cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
        m->onPointerMotion(m->cursor->x, m->cursor->y);
    };
    wl_signal_add(&cursor->events.motion, &cursorMotion);

    // The nested Wayland backend reports the host pointer as a position in
    // 0..1 output coordinates instead of deltas, so it has to be warped.
    cursorMotionAbsolute.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, cursorMotionAbsolute);
        auto* ev = static_cast<struct wlr_pointer_motion_absolute_event*>(data);
        wlr_cursor_warp_absolute(m->cursor, &ev->pointer->base, ev->x, ev->y);
        m->onPointerMotion(m->cursor->x, m->cursor->y);
    };
    wl_signal_add(&cursor->events.motion_absolute, &cursorMotionAbsolute);

    cursorButton.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, cursorButton);
        auto* ev = static_cast<struct wlr_pointer_button_event*>(data);
        m->onPointerButton(ev->button, ev->state == WL_POINTER_BUTTON_STATE_PRESSED,
                           ev->time_msec);
    };
    wl_signal_add(&cursor->events.button, &cursorButton);

    cursorAxis.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, cursorAxis);
        auto* ev = static_cast<struct wlr_pointer_axis_event*>(data);
        m->onPointerAxis(ev->delta);
    };
    wl_signal_add(&cursor->events.axis, &cursorAxis);

    // Touch has no pointer of its own, so the shell and its clients see a
    // single-finger drag as the left mouse button. That is enough for the
    // tablet home screen and for every app that expects a pointer; multi-touch
    // gestures are not translated.
    cursorTouchDown.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, cursorTouchDown);
        auto* ev = static_cast<struct wlr_touch_down_event*>(data);
        if (!m->cursor || m->touchDown) return;
        m->touchDown = true;
        m->touchId = ev->touch_id;
        wlr_cursor_warp_absolute(m->cursor, nullptr, ev->x, ev->y);
        m->onPointerMotion(0.0, 0.0);
        m->onPointerButton(BTN_LEFT, true, ev->time_msec);
    };
    wl_signal_add(&cursor->events.touch_down, &cursorTouchDown);

    cursorTouchMotion.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, cursorTouchMotion);
        auto* ev = static_cast<struct wlr_touch_motion_event*>(data);
        if (!m->cursor || !m->touchDown || ev->touch_id != m->touchId) return;
        wlr_cursor_warp_absolute(m->cursor, nullptr, ev->x, ev->y);
        m->onPointerMotion(0.0, 0.0);
    };
    wl_signal_add(&cursor->events.touch_motion, &cursorTouchMotion);

    cursorTouchUp.notify = [](struct wl_listener* l, void* data) {
        Manager* m = wl_container_of(l, m, cursorTouchUp);
        auto* ev = static_cast<struct wlr_touch_up_event*>(data);
        if (!m->touchDown || ev->touch_id != m->touchId) return;
        m->touchDown = false;
        m->touchId = -1;
        m->onPointerButton(BTN_LEFT, false, ev->time_msec);
    };
    wl_signal_add(&cursor->events.touch_up, &cursorTouchUp);

    cursorTouchCancel.notify = [](struct wl_listener* l, void*) {
        Manager* m = wl_container_of(l, m, cursorTouchCancel);
        if (!m->touchDown) return;
        m->touchDown = false;
        m->touchId = -1;
        m->onPointerButton(BTN_LEFT, false, uint32_t(nowMs()));
    };
    wl_signal_add(&cursor->events.touch_cancel, &cursorTouchCancel);

    // Virtual input devices (zwlr-virtual-pointer / zwp-virtual-keyboard) are the
    // compositor's own synthetic devices: they let tests and remote-control
    // helpers drive the exact same cursor, seat and keymap paths as real ones.
    virtualPointerManager = wlr_virtual_pointer_manager_v1_create(wlDisplay);
    if (virtualPointerManager) {
        newVirtualPointer.notify = [](struct wl_listener* l, void* data) {
            Manager* m = wl_container_of(l, m, newVirtualPointer);
            auto* ev = static_cast<struct wlr_virtual_pointer_v1_new_pointer_event*>(data);
            if (!ev || !ev->new_pointer) return;
            wlr_cursor_attach_input_device(m->cursor, &ev->new_pointer->pointer.base);
            m->refreshSeatCapabilities();
        };
        wl_signal_add(&virtualPointerManager->events.new_virtual_pointer, &newVirtualPointer);
    }
    virtualKeyboardManager = wlr_virtual_keyboard_manager_v1_create(wlDisplay);
    if (virtualKeyboardManager) {
        newVirtualKeyboard.notify = [](struct wl_listener* l, void* data) {
            Manager* m = wl_container_of(l, m, newVirtualKeyboard);
            auto* vk = static_cast<struct wlr_virtual_keyboard_v1*>(data);
            if (!vk) return;
            m->setupKeyboard(&vk->keyboard);
        };
        wl_signal_add(&virtualKeyboardManager->events.new_virtual_keyboard,
                      &newVirtualKeyboard);
    }

    if (!wlr_backend_start(backend)) {
        log("the wlroots backend failed to start");
        return 1;
    }

    if (options.headless) {
        const int hw = options.width > 0 ? options.width : 1280;
        const int hh = options.height > 0 ? options.height : 800;
        struct wlr_output* o = wlr_headless_add_output(backend, hw, hh);
        if (!o) log("cannot add a headless output");
    } else if (nested) {
        struct wlr_output* o = wlr_wl_output_create(backend);
        if (!o) log("cannot create a nested Wayland output");
    }

    // Now that an output exists, size the shell from it.
    if (!output) {
    }
    if (output) {
        screenW = output->width;
        screenH = output->height;
    }
    if (screenW <= 0) screenW = 1280;
    if (screenH <= 0) screenH = 800;

    assetDir = defaultAssetDir();
    log("assets: %s", assetDir.c_str());
    icons.init(assetDir + "/icons", assetDir + "/icons-hatter");
    text.init(assetDir + "/fonts");
    clockText.initFromFile(assetDir + "/fonts/Inter.ttf");

    lockScreen = std::make_unique<LockScreen>();
    lockScreen->init(assetDir, options.noAuth);
    if (options.noAuth) log("WARNING: --no-auth bypasses PAM");
    if (options.login) lockScreen->start(LockScreen::Mode::Login);
    else if (options.lock) lockScreen->start(LockScreen::Mode::Lock);

    std::string error;
    if (!comp.init(renderer, screenW, screenH,
                   assetDir + "/wallpaper/wallpaper.png", &error)) {
        log("compositor: %s", error.c_str());
    }
    comp.setVerbosePerf(options.perfLog);

    metrics::taskbarH = loadTaskbarHeight();
    theme::applyMode(loadThemeMode());
    theme::applyAccent(loadThemeAccent());
    // Resolve the UI language before launcher names are built so the Start
    // menu and the shell's own entries start translated.
    i18n::setCurrent(i18n::loadFromDisk());
    log("language: %s (%s)", i18n::name(i18n::current()), i18n::code(i18n::current()));
    updateWorkArea();
    apps = scanApps();
    pinned = loadPinned();
    recents = loadRecents();
    recentFiles = loadRecentFiles();
    launchpadOrder = loadLaunchpadOrder();
    desktopItems = scanDesktop();
    desktopIconPlacement = loadDesktopIconPlacement();
    desktopNoOverlap = loadDesktopNoOverlap();
    liquidGlass = loadLiquidGlass();
    lockKeypad = loadLockKeypad();
    if (lockScreen) lockScreen->setKeypadEnabled(lockKeypad);
    glass = loadGlassSettings();
    wallpaperSwitcher.init(assetDir);
    wallpaperSwitcher.preload(comp);
    layoutDesktopIcons();
    initWidgets();
    // Widgets occupy desktop cells, so the grid must be laid out again once
    // their saved positions exist; otherwise icons are placed underneath the
    // clock, weather and calendar cards on the first frame.
    layoutDesktopIcons();
    updateClientList();
    sysctl.init();

    if (options.tablet || (std::getenv("WIN11WM_TABLET") &&
                           std::getenv("WIN11WM_TABLET")[0] == '1')) {
        tabletMode = true;
        tabletAnim = 1.0;
        applyTabletMode();
    }
    if (std::getenv("WIN11WM_OPEN_SETTINGS") &&
        std::getenv("WIN11WM_OPEN_SETTINGS")[0] == '1') {
        // Prefer the Mayonnaise Settings app; fall back to the internal panel.
        const std::string app = settingsAppPath();
        if (!app.empty()) {
            std::string quoted = "'";
            for (char ch : app) {
                if (ch == '\'') quoted += "'\\''";
                else quoted += ch;
            }
            quoted += "'";
            pendingLaunches.push_back(quoted);
        } else {
            openSettings();
        }
    }

    for (const std::string& cmd : options.launch) {
        if (!cmd.empty()) pendingLaunches.push_back(cmd);
    }

    // `--socket NAME` pins the name so a launcher script can point clients at a
    // known display; without it libwayland picks the first free wayland-N.
    const char* socket = nullptr;
    if (!options.socket.empty()) {
        if (wl_display_add_socket(wlDisplay, options.socket.c_str()) == 0)
            socket = options.socket.c_str();
        else
            log("socket \"%s\" is taken, falling back to an automatic name",
                options.socket.c_str());
    }
    if (!socket) socket = wl_display_add_socket_auto(wlDisplay);
    if (!socket) {
        log("cannot open a Wayland socket");
        return 1;
    }
    setenv("WAYLAND_DISPLAY", socket, 1);
    log("Wayland socket: %s (%s)", socket, nested ? "nested" : "headless");

    // TEMPORARY input harness: WIN11WM_TEST_SCRIPT names a file whose lines are
    // fed one per tick (move X Y / press / release / wheel N). Used to drive the
    // headless backend while tracking down input routing bugs.
    static std::vector<std::string> testScript;
    if (const char* path = std::getenv("WIN11WM_TEST_SCRIPT")) {
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) testScript.push_back(line);
    }
    static size_t testScriptPos = 0;

    // The event-loop timer no longer drives motion: animations are stepped by the
    // output's frame event (see renderFrameOnOutput), one step per presented
    // frame. What is left is the polling clock -- long-press and gesture dwell,
    // close deadlines, the battery/clock/sysctl probes -- which has to tick even
    // when the shell is idle and no frames are being produced.
    tickTimer = wl_event_loop_add_timer(
        evloop,
        [](void* data) -> int {
            Manager* m = static_cast<Manager*>(data);
            const double now = nowMs();
            m->pollTimers(now);
            // The frame-driven animation path cannot watch logind while the
            // shell is idle, so the polling timer does it and asks for the
            // first lock frame.
            if (m->lockScreen && !m->lockScreen->active() && m->lockScreen->tick(now))
                m->requestFrame();
            if (m->cursor && testScriptPos < testScript.size()) {
                const std::string& step = testScript[testScriptPos++];
                int a = 0, b = 0, c = 0;
                if (std::sscanf(step.c_str(), "move %d %d", &a, &b) == 2) {
                    wlr_cursor_warp(m->cursor, nullptr, double(a), double(b));
                    m->onPointerMotion(0.0, 0.0);
                    for (auto& cp : m->clients)
                        log("test: client %u \"%s\" mapped=%d frame=%d,%d %dx%d content=%d,%d "
                            "%dx%d pix=%dx%d tex=%u",
                            cp->id, cp->title.c_str(), int(cp->mapped), cp->frame.x, cp->frame.y,
                            cp->frame.w, cp->frame.h, m->clientRect(cp.get()).x,
                            m->clientRect(cp.get()).y, m->clientRect(cp.get()).w,
                            m->clientRect(cp.get()).h, cp->pixW, cp->pixH, cp->tex.tex);
                } else if (step == "press") {
                    m->onPointerButton(BTN_LEFT, true, uint32_t(now));
                } else if (step == "release") {
                    m->onPointerButton(BTN_LEFT, false, uint32_t(now));
                } else if (step == "right") {
                    m->onPointerButton(BTN_RIGHT, true, uint32_t(now));
                } else if (step == "rightrelease") {
                    m->onPointerButton(BTN_RIGHT, false, uint32_t(now));
                } else if (std::sscanf(step.c_str(), "wheel %d", &a) == 1) {
                    m->onPointerAxis(double(a));
                } else if (m->keyboard && std::sscanf(step.c_str(), "key %d %d", &a, &b) == 2) {
                    xkb_state_update_key(m->keyboard->xkb_state,
                                         xkb_keycode_t(a + 8),
                                         b ? XKB_KEY_DOWN : XKB_KEY_UP);
                    m->onKey(uint32_t(a), 0, b != 0);
                }
                m->requestFrame();
            }
            // A reading that changed while idle still needs a frame; motion is
            // not started from here, so an idle shell stays idle.
            if (m->dirty || (m->opts && m->opts->frames > 0)) m->requestFrame();
            // libwayland does not re-arm a timer from the callback's return
            // value: without this explicit update the tick fires once at start
            // up and never again, so hover, drags, animations and every other
            // timer-driven piece of input stops working.
            if (m->tickTimer) wl_event_source_timer_update(m->tickTimer, 16);
            return 16;
        },
        this);
    wl_event_source_timer_update(tickTimer, 16);

    lastTick = nowMs();
    dirty = true;
    // Claim org.freedesktop.Notifications while the shell is up: clients such as
    // notify-send then drive the iOS banners directly.
    notifications.start();
    // A lid close or a suspend request locks the surface before the machine
    // sleeps, instead of waiting for a resume to notice.
    session.start([this] { lockNow(); });
    // The Mayonnaise Settings app writes ~/.config/win11wm and pokes us with
    // SIGUSR1. The event loop signal source runs in the main thread (unlike a
    // raw signal handler), so it can reload the shell state directly.
    reloadSignal = wl_event_loop_add_signal(
        evloop, SIGUSR1,
        [](int, void* data) -> int {
            Manager* m = static_cast<Manager*>(data);
            m->reloadSettingsFromDisk();
            m->requestFrame();
            return 0;
        },
        this);
    // --preload-assets is serviced by render() on the first frame, once the GL
    // context, icons and launcher lists are all in place.
    preloadPending = options.preload;
    requestFrame();
    if (const char* path = std::getenv("WIN11WM_TEST_SCRIPT"))
        log("test script %s: %zu steps", path, testScript.size());

    log("canvas %dx%d", screenW, screenH);

    loop();

    saveDesktopLayout();
    shutdown();
    return 0;
}

void Manager::openWallpaperSwitcher(const std::string& focusPath) {
    if (tabletMode) return;
    if (lockScreen && lockScreen->active()) lockScreen->cancelPointerPress();
    // A long press wins over the desktop selection box that started on the same press.
    desktopSelectArmed = false;
    desktopSelecting = false;
    closeOverlays();
    desktopLongPressArmed = false;
    desktopLongPressFired = false;
    wallpaperSwitcher.open(screenW, screenH, focusPath);
    setPointerFocus(nullptr, 0.0, 0.0);
    dirty = true;
    requestFrame();
}

void Manager::updateDesktopLongPress() {
    if (!desktopLongPressArmed || desktopLongPressFired || tabletMode) return;
    if (wallpaperSwitcher.active()) {
        desktopLongPressArmed = false;
        return;
    }
    if (nowMs() - desktopLongPressAt < 520.0) return;
    const int dx = pointerX - desktopLongPressPos.x;
    const int dy = pointerY - desktopLongPressPos.y;
    if (dx * dx + dy * dy > 10 * 10) {
        desktopLongPressArmed = false;
        return;
    }
    desktopLongPressFired = true;
    desktopLongPressArmed = false;
    openWallpaperSwitcher();
}

void Manager::reloadSettingsFromDisk() {
    theme::applyMode(loadThemeMode());
    theme::applyAccent(loadThemeAccent());
    const i18n::Lang lang = i18n::loadFromDisk();
    if (lang != i18n::current()) {
        i18n::setCurrent(lang);
        refreshShellLanguage();
    }
    const int h = loadTaskbarHeight();
    if (h != metrics::taskbarH) {
        metrics::taskbarH = h;
        updateWorkArea();
    }
    desktopNoOverlap = loadDesktopNoOverlap();
    liquidGlass = loadLiquidGlass();
    lockKeypad = loadLockKeypad();
    if (lockScreen) lockScreen->setKeypadEnabled(lockKeypad);
    glass = loadGlassSettings();
    const bool wantTablet = loadTabletMode();
    if (wantTablet != tabletMode && !modeSwitching) setTabletMode(wantTablet);
    layoutDesktopIcons();
    if (settingsOpen || (settingsClient && settingsClient->internalSettings))
        layoutSettings();
    dirty = true;
}

void Manager::loop() {
    if (!wlDisplay) return;
    running = true;
    wl_display_run(wlDisplay);
}

// === PORTED SHELL ===
// Display-link step. The shell used to be driven by a self-rescheduling 16 ms
// timer: each tick took 16 ms *plus* however long the work took, so the next
// frame drifted a little further behind the monitor's vblank every time, and an
// animation's position was sampled at the timer's moment rather than at the
// moment its pixels were shown. On a 60 Hz output that is ~52 uneven steps a
// second; on a 120 Hz one the whole shell snaps at half its refresh rate. Now
// the output's frame event calls this, so every presented frame advances the
// animation by exactly one display period and frames are paced by scanout.
bool Manager::tickAnimations(double now) {
    double dt = now - lastTick;
    lastTick = now;
    if (dt <= 0.0 || dt > 0.1) dt = 1.0 / 60.0;  // ignore stalls and the first frame
    const double dtMs = dt * 1000.0;

    // Anything the step moves has to survive the fact that the caller already
    // has a reason to draw (an input event, a client commit): keep that reason
    // and report motion separately, so "moved" really means "still in flight".
    const bool pending = dirty;
    dirty = false;

    // A card dragged out of the gallery arrives through the config mailbox.
    checkWidgetDropRequest();

    if (lockScreen && lockScreen->tick(now)) dirty = true;
    if (lockScreen && lockScreen->active()) {
        const auto& ms = sysctl.state();
        if (lockScreen->syncEnvironment(weatherCity, weatherTemp, weatherCondition,
                                        ms.mediaPresent, ms.mediaTitle, ms.mediaArtist))
            dirty = true;
        if (lockScreen->studioActive())
            lockScreen->setSidebarPresent(lockscreenSidebar() != nullptr, now);
        else if (!lockScreen->studioVisible())
            lockScreen->preloadSidebar(lockscreenSidebar() != nullptr, now);
    } else if (Client* sidebar = lockscreenSidebar(); sidebar && lockScreen)
        closeClient(sidebar);

    // The Smart Apps folder keeps its own clock: the dwell that opens edit mode,
    // the board's jiggle and the springs that glide a resize.
    tickSmartApps(now, dtMs);

    // Wallpaper switcher: apply a chosen face or notice an external picker
    // result, and keep its animation running while it is up.
    {
        std::string picked;
        theme::Mode pickedMode = theme::Mode::Dark;
        uint32_t pickedAccent = 0;
        if (wallpaperSwitcher.takeApply(&picked, &pickedMode, &pickedAccent)) {
            std::string err;
            const bool ok = applyWallpaper(comp, picked, &err);
            if (!ok && !err.empty()) log("wallpaper: %s", err.c_str());
            if (ok) {
                theme::applyMode(pickedMode);
                saveThemeMode(pickedMode);
                theme::applyAccent(pickedAccent);
                saveThemeAccent(pickedAccent);
            }
            dirty = true;
        } else if (wallpaperSwitcher.takeReopen()) {
            wallpaperSwitcher.open(screenW, screenH);
            dirty = true;
        }
        if (wallpaperSwitcher.tick(now, comp, screenW, screenH)) dirty = true;
        if (wallpaperSwitcher.active()) dirty = true;
        updateDesktopLongPress();
    }

    // The open folder eases in and out, and the sheet is laid out as it moves so
    // its cells are always where they are painted.
    if (tabletFolderOpen >= 0) {
        if (approach(tabletFolderAnim, 1.0, dtMs, 220.0)) dirty = true;
    } else if (tabletFolderAnim > 0.0) {
        if (approach(tabletFolderAnim, 0.0, dtMs, 180.0)) dirty = true;
        // The faded-out sheet's geometry goes only once it is invisible, so it is
        // still there to draw on the way down.
        if (tabletFolderAnim <= 0.0) {
            tabletFolderLast = -1;
            tabletFolderRects.clear();
            tabletFolderPanel = Rect{};
            tabletFolderPageCount = 1;
        }
    }

    for (auto& cp : clients) {
        Client* c = cp.get();
        const double p = c->animMs > 0 ? clamp01((now - c->animStart) / double(c->animMs)) : 1.0;
        const double eased = fluentEase(p);

        // Geometry either integrates through the springs (a continuous physical
        // trajectory, used by maximise/snap/restore/reflow and the release of a
        // move) or follows the legacy timed lerp that the launch placeholder and
        // the tablet zoom share. The two never run at the same time.
        if (c->geoSpring) {
            stepGeometry(c, dt);
        } else if (p < 1.0) {
            c->drawFrame = lerpRect(c->animFrom, c->frame, eased);
            dirty = true;
        } else {
            c->drawFrame = c->frame;
        }
        if (c->appear < 1.0) {
            c->appear = p >= 1.0 ? 1.0 : eased;
            dirty = true;
        }
        if (c->closing && c->vanish < 1.0) {
            c->vanish = p >= 1.0 ? 1.0 : eased;
            dirty = true;
        }
        // Minimise/restore runs linearly so it can be reversed mid flight. The
        // magic-lamp warp reads minFade directly, so this is its timeline.
        const double minTarget = c->minimized ? 1.0 : 0.0;
        if (c->minFade != minTarget) {
            // Tablet apps collapse into their home-screen icon (iOS 26) instead
            // of warping into a taskbar button, so they get their own duration.
            const double minMs = c->tabletApp ? double(metrics::kTabletMinMs)
                                              : double(metrics::kMinimizeMs);
            const double step = dtMs / minMs;
            c->minFade = c->minFade < minTarget ? std::min(minTarget, c->minFade + step)
                                                : std::max(minTarget, c->minFade - step);
            dirty = true;
        }
        if (c->attentionPulse > 0.0) {
            c->attentionPulse = std::max(0.0, c->attentionPulse - dtMs / 2000.0);
            dirty = true;
        }
    }

    // Minimised windows leave the screen once the animation has finished.
    for (auto& cp : clients) {
        Client* c = cp.get();
        if (c->minimized && c->mapped && !c->closing && c->minFade >= 1.0) unmapClient(c);
    }

    // Closing snapshots: free each texture once its fade has run out.
    for (size_t i = closingGhosts.size(); i-- > 0;) {
        ClosingGhost& g = closingGhosts[i];
        if (now < g.start + g.ms) {
            dirty = true;
            continue;
        }
        comp.releaseWindowTex(&g.tex);
        closingGhosts.erase(closingGhosts.begin() + static_cast<ptrdiff_t>(i));
        dirty = true;
    }

    // Shell transitions (Start menu, Task View, Alt-Tab).
    const auto step = [&](double& v, double target, double ms) {
        if (v == target) return;
        const double d = dtMs / ms;
        v = target > v ? std::min(target, v + d) : std::max(target, v - d);
        dirty = true;
    };
    // The overlays move on springs, the way an iOS sheet does: a damping
    // fraction and a response (the period of the undamped system, in seconds),
    // both straight from UISpringTimingParameters / .spring(response:dampingFraction:).
    // A spring is not a timed ramp -- it keeps its velocity when the target
    // flips mid-flight, so tapping the clock twice opens and reverses the panel
    // with one continuous motion instead of restarting it from zero.
    const auto spring = [&](motion::Spring& s, double& v, double target, double response,
                            double damping) {
        // A mode switch or a reset writes the value outright; adopt it so the
        // spring starts from what is actually on screen.
        if (s.value != v) s.adopt(v, true);
        if (s.settled(target)) {
            s.value = target;
            s.velocity = 0.0;
            if (v == target) return;
            v = target;
            dirty = true;
            return;
        }
        s.configureIOS(response, damping);
        s.step(target, dt);
        v = s.value;
        dirty = true;
    };
    // The Launchpad is a spring too: it overshoots a touch on the way in and
    // settles decisively on the way out (see stepStartSpring).
    stepStartSpring(dt, now);
    // Task View rises with almost no bounce; Alt-Tab is the snappiest of the
    // four (it is a hold-to-cycle switcher and must feel instant); Control
    // Centre pops out of the clock with the most bounce, which is the iOS feel;
    // Settings is heavier, a full window rather than a panel.
    spring(taskViewSpring, taskViewAnim, taskViewOpen ? 1.0 : 0.0, 0.34, 0.90);
    spring(altTabSpring, altTabAnim, altTabOpen ? 1.0 : 0.0, 0.26, 0.95);
    spring(ccSpring, ccAnim, ccOpen ? 1.0 : 0.0, 0.44, 0.74);
    spring(settingsSpring, settingsAnim, settingsOpen ? 1.0 : 0.0, 0.38, 0.88);
    // Tablet / mobile mode: the splash fades in, the two shells are swapped
    // while it fully covers the screen, and it fades back out onto the new one.
    if (modeSwitching) {
        const double p = clamp01((now - modeSwitchStart) / double(metrics::kTabletSplashMs));
        if (p < 0.40) splashOpacity = p / 0.40;
        else if (p < 0.60) splashOpacity = 1.0;
        else splashOpacity = std::max(0.0, 1.0 - (p - 0.60) / 0.40);
        if (!modeSwapped && p >= 0.5) {
            modeSwapped = true;
            tabletMode = modeSwitchTarget;
            applyTabletMode();
        }
        if (p >= 1.0) {
            modeSwitching = false;
            tabletMode = modeSwitchTarget;
            splashOpacity = 0.0;
        }
        dirty = true;
    }
    // Cross-fades the home screen (and the taskbar out) around the swap point.
    step(tabletAnim, tabletMode ? 1.0 : 0.0, 300.0);
    // The app drawer rises and falls, and its grid settles onto a page once a
    // swipe has let go -- the same page-in-pages offset the home grid uses.
    step(tabletDrawerAnim, tabletDrawer ? 1.0 : 0.0, 300.0);
    if (tabletDrawer && !tabletDrawerSwipe && tabletDrawerPageCount > 0) {
        const double goal = double(tabletDrawerPage);
        if (std::abs(tabletDrawerSpring.value - tabletDrawerOffset) > 1e-9)
            tabletDrawerSpring.adopt(tabletDrawerOffset, true);
        if (!tabletDrawerSpring.settled(goal)) {
            tabletDrawerSpring.step(goal, dtMs / 1000.0);
            tabletDrawerOffset = tabletDrawerSpring.value;
            dirty = true;
        } else if (tabletDrawerOffset != goal) {
            tabletDrawerOffset = goal;
            dirty = true;
        }
    }
    // Rearrange mode jiggles the icons, so it keeps the display link running for
    // as long as it is up.
    if (tabletEdit && tabletMode) dirty = true;
    step(tabletSwitcherAnim, tabletSwitcher ? 1.0 : 0.0, 220.0);
    // The grid follows the panel as it eases open, so its layout is a motion
    // concern; the probe that fills it runs on the timer (pollTimers).
    if (ccOpen) {
        if (!ccControls.empty() && ccAnim < 1.0) layoutControlCenter();
    } else if (ccAnim <= 0.0 && !ccControls.empty()) {
        ccControls.clear();
    }

    // Desktop icons: glide toward the cells the grid wants whenever a widget has
    // reflowed the layout (added, removed, dragged or resized).
    animateDesktopIconReflow(dtMs);
    // Desktop widgets: part around a dragged card and settle back with the same
    // spring profile as the icon grid.
    animateWidgetReflow(dtMs);

    // Tablet home icons: the same reflow, so an icon carried across the grid
    // makes its neighbours part and settle rather than snapping around it.
    if (tabletMode) animateTabletIconReflow(dtMs);

    // Launchpad tiles: the same spring reflow, while a reorder drag (or the
    // settle after one) is on screen.
    if (startOpen) animateLaunchTileReflow(dtMs);

    // App launch placeholders (desktop icon growing into the app's window).
    tickLaunches(now, dtMs);

    // Everything else the shell shows: hover washes, selections, flyouts and the
    // snap preview all ease rather than toggle.
    tickFluidMotion(dtMs);

    const bool moved = dirty;
    dirty = pending || moved;
    return moved;
}

// Everything in the old 16 ms tick that was never motion: the probes, the
// deadlines and the timers that judge a press by how long it is held. These
// have to run whether or not a frame is being drawn -- a long press with the
// shell asleep still has to become a long press -- so they stay on the event
// loop's timer. Nothing here advances an animation; each block that finds a
// new reading marks the shell dirty, and the caller asks for a frame.
void Manager::pollTimers(double now) {
    // A widget dropped from the gallery arrives through the config mailbox;
    // poll it here as well so a drop wakes an otherwise idle shell.
    checkWidgetDropRequest();
    // DBus notifications: dispatch and advance the banner deck between frames so
    // an idle shell still wakes the moment a Notify() lands.
    if (notifications.poll(now)) dirty = true;
    // logind sleep / the lid switch: a lock request repaints the whole screen.
    if (session.poll(now)) dirty = true;
    // A close that never gets an answer is forced: the window is unmapped and
    // the client killed, which is the "end task" behaviour users expect.
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->closing || c->closeDeadline <= 0.0 || now <= c->closeDeadline) continue;
        if (c->toplevel) wlr_xdg_toplevel_send_close(c->toplevel);
        c->closing = false;
        c->alive = false;
        unmapClient(c);
        removeClient(c);
        dirty = true;
    }

    // The home screen's long press is a timer, not an event.
    if (tabletAnim > 0.5) updateTabletLongPress();
    updateDesktopLongPress();

    // iPhone X home bar: a swipe that pauses on the way up opens the app
    // switcher. No motion event reports the pause (the finger is not moving).
    if (tabletGesture && !tabletGestureSwipe && !tabletSwitcher && !tabletDrawer &&
        tabletGestureStartY - tabletGestureCurY > 40 &&
        now - tabletGestureLastMove > 320.0) {
        openTabletSwitcher();
    }

    // Always drain an in-flight probe, even with the panel closed, so a probe
    // that was running when it closed cannot leak its pipe. Only a live panel
    // asks for the periodic refresh.
    const bool lockUp = lockScreen && lockScreen->active();
    if (sysctl.poll() && (ccOpen || lockUp)) dirty = true;
    if (ccOpen || lockUp) {
        // Keep the reading fresh so an external change (a keyboard volume key,
        // NetworkManager) shows up while the panel is visible, and so the lock
        // screen media widget stays live.
        sysctl.requestRefresh(4.0);
    }

    // Widgets: repaint the analog clock when the wall second changes, and
    // re-probe the battery every few seconds. The tablet status bar shows the
    // clock too, so the second tick stays alive even without any widgets.
    if (!widgets.empty() || tabletMode || (lockScreen && lockScreen->active())) {
        const time_t sec = time(nullptr);
        if (sec != lastClockSecond) {
            lastClockSecond = sec;
            dirty = true;
        }
        if (now - lastBatteryProbe > 5000.0) {
            lastBatteryProbe = now;
            refreshBattery(false);
            refreshWeather(false);
        }
    }
    if (opts->stats) dirty = true;
}

// Ambient motion. Everything the shell used to snap between states -- a hover
// wash, a selection highlight, a flyout, the caption buttons, the snap preview
// -- is eased here, so the entire OS moves with one continuous feel. Each value
// is delta-time paced and reversible mid-flight, which is what keeps it fluid
// even when the pointer darts around.
void Manager::tickFluidMotion(double dtMs) {
    if (dtMs <= 0.0) return;
    constexpr double kHoverMs = 120.0;   // per-item hover / selection fade
    // The running pill is the one thing on the bar that springs rather than fades,
    // so it gets its own, slightly slower budget.
    constexpr double kPillMs = 190.0;
    constexpr double kFlyoutMs = 140.0;  // dropdown open / close
    constexpr double kButtonMs = 90.0;   // caption-button hover (a touch snappier)

    // Ease every entry of a per-item fade toward 1 for the hot index and 0 for
    // the rest, growing or shrinking the vector to `n` entries.
    const auto fade = [&](std::vector<double>& v, size_t n, int hot) {
        if (v.size() != n) v.resize(n, 0.0);
        for (size_t i = 0; i < n; ++i) {
            if (approach(v[i], int(i) == hot ? 1.0 : 0.0, dtMs, kHoverMs)) dirty = true;
        }
    };

    // Taskbar: each app button, the Start button and the show-desktop sliver.
    fade(taskHover, taskItems.size(), hoverTaskIndex);
    if (approach(startHoverAnim, hoverStart ? 1.0 : 0.0, dtMs, kHoverMs)) dirty = true;
    if (approach(showDesktopHoverAnim, hoverShowDesktop ? 1.0 : 0.0, dtMs, kHoverMs))
        dirty = true;
    if (approach(clockHoverAnim, hoverClock ? 1.0 : 0.0, dtMs, kHoverMs)) dirty = true;
    if (approach(circleHoverAnim, hoverCircle ? 1.0 : 0.0, dtMs, kHoverMs)) dirty = true;
    // The ring-button motes keep drifting while the pointer is on the button, so
    // hold a repaint open until the hover (and its particles) have faded out.
    if (circleHoverAnim > 0.001) dirty = true;
    // The running pill springs between its three widths instead of snapping. It
    // tracks the same eased hover the icon lift does, so widening on hover and the
    // icon growing arrive together rather than in two separate jumps.
    if (taskPill.size() != taskItems.size()) {
        // Resize, not assign: an existing pill keeps the width it had, so opening
        // or closing a window does not make every other pill blink back to rest.
        taskPill.resize(taskItems.size(), 0.0);
        dirty = true;
    }
    for (size_t i = 0; i < taskItems.size(); ++i) {
        const TaskItem& it = taskItems[i];
        double target = 0.0;
        if (it.pin >= 0 && it.pin < int(pinned.size())) {
            // A pinned launcher with nothing running keeps no pill at all.
            if (Client* win = clientForPinned(pinned[size_t(it.pin)]))
                target = (win == focused && !win->minimized) ? 1.0 : 0.42;
        } else if (Client* c = it.client) {
            target = (c == focused && !c->minimized) ? 1.0 : 0.42;
        }
        if (target > 0.0 && taskHover[i] > target) target = taskHover[i];
        if (approach(taskPill[i], target, dtMs, kPillMs)) dirty = true;
    }
    // A button that has just appeared -- a new window opened, or an app pinned --
    // eases up out of the bar instead of blinking into place. New slots start at 0
    // and the vector grows with the bar, so only the new button animates.
    if (taskAppear.size() != taskItems.size()) {
        // The first layout fills the vector in at rest, so the bar does not pop
        // on start up. Every later growth is a genuinely new button, which
        // starts from 0 and eases in.
        taskAppear.resize(taskItems.size(), taskAppearPrimed ? 0.0 : 1.0);
        taskAppearPrimed = true;
        dirty = true;
    }
    for (size_t i = 0; i < taskAppear.size(); ++i) {
        if (approach(taskAppear[i], 1.0, dtMs, kPillMs)) dirty = true;
    }
    // The press pop: set to 1 when a button is clicked, and it relaxes back to
    // rest on its own. Snappier than a hover so the click reads as instant.
    if (taskPress.size() != taskItems.size()) {
        taskPress.resize(taskItems.size(), 0.0);
        dirty = true;
    }
    for (size_t i = 0; i < taskPress.size(); ++i) {
        if (approach(taskPress[i], 0.0, dtMs, 70.0)) dirty = true;
    }
    // A launcher dropped on the taskbar flies into its new button; once it
    // lands, the button rings with a brief accent pulse so the pin reads as an
    // acceptance rather than as an icon simply appearing.
    {
        const double t = nowMs();
        if (pinFlying) {
            if (t - pinFly.start >= pinFly.ms) {
                pinFlying = false;
                pinAccept = pinFly.pin;
                pinAcceptAt = pinFly.start + pinFly.ms;
            }
            dirty = true;
        }
        if (pinAccept >= 0) {
            if (t - pinAcceptAt >= 440.0) pinAccept = -1;
            else dirty = true;
        }
    }
    // Dock magnification, following Plank (PositionManager::update_draw_values):
    //
    //   radius = iconSize * (1 + peak)            Plank's ZoomIconSize
    //   p      = min(|x - cx|, radius) / radius   normalised distance to the icon
    //   u      = 1 - p^2                          Plank's zoom curve
    //   scale  = 1 + peak * u * gate              gate = Plank's zoom_in_progress
    //   push   = min(|x - cx|, radius) * peak * (1 - p/3) * gate
    //   shift  = pushed *away* from the pointer, so the row opens around it
    //
    // The curve has finite support -- it is exactly 1 at the radius -- so the row
    // truly comes to rest. The earlier Gaussian never reached 1 and left the whole
    // row subtly breathing under the cursor. The icons also *translate* apart,
    // which is the half of Plank's effect that makes the swell read as one smooth
    // wave instead of a lone icon popping out of a static row.
    {
        constexpr double kPeak = 0.28;   // peak growth at the hovered icon
        const double icon = double(metrics::taskIconSize());
        const double radius = std::max(1.0, icon * (1.0 + kPeak));
        const double dtSec = std::min(dtMs, 50.0) / 1000.0;

        // One spring for the whole field, exactly Plank's zoom_in_progress: it
        // eases in when the pointer reaches the bar and back out when it leaves,
        // so entering and leaving swells the row instead of snapping it.
        const double gateTarget = pointerOnTaskbar ? 1.0 : 0.0;
        dockZoomSpring.step(gateTarget, dtSec);
        if (!dockZoomSpring.settled(gateTarget)) dirty = true;
        const double gate = motion::clamp(dockZoomSpring.value, 0.0, 1.0);

        // Lay the field over the row: item 0 is the Start button, then the task
        // buttons. The distance is horizontal -- a dock row only cares how far
        // along it the pointer is, not how high up the bar it sits.
        const size_t n = taskItems.size();
        if (taskScale.size() != n) taskScale.resize(n, 1.0);
        if (taskShift.size() != n) taskShift.resize(n, 0);

        const auto place = [&](double cx, double& scale, int& shift) {
            const double delta = double(pointerX) - cx;
            const double d = std::min(std::abs(delta), radius);
            const double p = d / radius;
            const double u = 1.0 - p * p;               // 1 at the icon, 0 at radius
            const double ns = 1.0 + kPeak * u * gate;
            const double push = d * kPeak * (1.0 - p / 3.0) * gate;
            const int nsh = int(std::lround(
                delta > 0.0 ? -push : (delta < 0.0 ? push : 0.0)));
            if (std::abs(ns - scale) > 1e-4 || nsh != shift) dirty = true;
            scale = ns;
            shift = nsh;
        };

        place(startButtonRect.x + startButtonRect.w / 2.0, startScale, startShift);
        for (size_t i = 0; i < n; ++i) {
            place(taskItems[i].rect.x + taskItems[i].rect.w / 2.0, taskScale[i],
                  taskShift[i]);
        }
    }
    // The button being carried eases up out of the bar and settles back on drop.
    if (approach(pinDragLift, pinDragMoved ? 1.0 : 0.0, dtMs, kHoverMs)) dirty = true;

    // Launchpad tiles (only while the overlay is on screen) and its page dots.
    fade(appHover, startOpen ? appRects.size() : 0, startOpen ? hoverApp : -1);
    {
        const size_t n = startOpen ? appDotRects.size() : 0;
        if (dotHover.size() != n) dotHover.resize(n, 0.0);
        for (size_t i = 0; i < n; ++i) {
            if (approach(dotHover[i], int(i) == startHoverDot ? 1.0 : 0.0, dtMs, kHoverMs))
                dirty = true;
        }
    }

    // Context-menu items (the panel itself eases open/closed just below). The
    // ring menu hovers its grid cells, recent-file rows and power buttons in one
    // index space.
    const size_t hoverCount = contextRing
                                  ? contextRecents.size() + size_t(ringFilesShown) +
                                        ringPowerRects.size()
                                  : contextItems.size();
    fade(ctxHover, hoverCount, contextHover);

    // Desktop icons: the hover and the selection share one fade, so sliding the
    // selection from one icon to the next cross-fades instead of blinking.
    {
        const size_t n = desktopItems.size();
        if (desktopIconHover.size() != n) desktopIconHover.resize(n, 0.0);
        for (size_t i = 0; i < n; ++i) {
            const bool selected = std::find(selectedDesktopIcons.begin(), selectedDesktopIcons.end(),
                                            int(i)) != selectedDesktopIcons.end();
            const bool hot = int(i) == hoverDesktopIcon || selected;
            if (approach(desktopIconHover[i], hot ? 1.0 : 0.0, dtMs, kHoverMs)) dirty = true;
        }
    }

    // Desktop widgets.
    fade(widgetHover, widgets.size(), hoverWidget);

    // Control Centre controls (only while the panel is on screen).
    fade(ccHoverFade, ccOpen ? ccControls.size() : 0, ccOpen ? ccHover : -1);

    // Tablet home / dock icons (only while the home screen is up). The vector spans
    // every icon the grid holds, not just the page on screen, because a hover index
    // is an icon's own index and the icons keep theirs across a page turn.
    fade(tabletIconHover,
         tabletMode ? tabletHome.size() + tabletDockRects.size() : 0,
         tabletMode ? tabletHover : -1);

    // The dock's spring system -- magnification, the rubber-band parting while an
    // icon is carried over the row, and the bounce of a drop or a launch. It is
    // the home screen's own motion, so it only runs while the home screen is up.
    if (tabletMode) updateTabletDockPhysics(dtMs);

    // The grid settling onto a page once a swipe has let go. The offset is in pages
    // rather than pixels so that a page caught halfway can be drawn halfway.
    if (tabletMode && !tabletPageSwipe && tabletHomePageCount > 0) {
        const double goal = double(tabletHomePage);
        // The release handed the flick's velocity to this spring, so the page
        // arrives still moving and settles with the same physics as everything
        // else. A page set programmatically (a keyboard page key, a dot) writes
        // the offset outright; adopting it keeps the spring from dragging the
        // page back to where it was.
        if (std::abs(tabletPageSpring.value - tabletPageOffset) > 1e-9)
            tabletPageSpring.adopt(tabletPageOffset, true);
        if (!tabletPageSpring.settled(goal)) {
            tabletPageSpring.step(goal, dtMs / 1000.0);
            tabletPageOffset = tabletPageSpring.value;
            dirty = true;
        } else if (tabletPageOffset != goal) {
            tabletPageOffset = goal;
            dirty = true;
        }
    }

    // The Launchpad grid settling onto the page a swipe committed to. As with the
    // tablet home screen the offset is in pages, so the page the finger dropped
    // halfway keeps sliding the rest of the way instead of snapping. Programmatic
    // page changes set launchPageOffset to startPage themselves, so this only runs
    // for the tail of a swipe.
    if (startOpen && !launchSwipe) {
        const double goal = double(startPage);
        if (std::abs(launchPageSpring.value - launchPageOffset) > 1e-9)
            launchPageSpring.adopt(launchPageOffset, true);
        if (!launchPageSpring.settled(goal)) {
            launchPageSpring.step(goal, dtMs / 1000.0);
            launchPageOffset = launchPageSpring.value;
            dirty = true;
        } else if (launchPageOffset != goal) {
            launchPageOffset = goal;
            dirty = true;
        }
    }

    // The quick actions sheet is modal too, so its rows light up under the pointer
    // even where a widget card is drawn behind the panel.
    if (tabletMenu) {
        int hot = -1;
        for (size_t i = 0; i < tabletMenuRows.size(); ++i)
            if (tabletMenuRows[i].inflated(2).contains(pointerX, pointerY)) hot = int(i);
        if (tabletMenuItem != hot) {
            tabletMenuItem = hot;
            dirty = true;
        }
    }

    // The dock picker is modal, so it is the thing under the pointer even where a
    // widget card is drawn behind it. -2 is the Done button, which lights up only
    // when there is something to commit.
    if (tabletDockPickerOpen) {
        int hot = -1;
        for (size_t i = 0; i < tabletDockPickerRects.size(); ++i)
            if (tabletDockPickerRects[i].inflated(6).contains(pointerX, pointerY))
                hot = int(i);
        if (tabletDockPickerDone.contains(pointerX, pointerY)) hot = -2;
        if (tabletDockPickerHover != hot) {
            tabletDockPickerHover = hot;
            dirty = true;
        }
    }

    // Caption buttons on every managed window.
    for (auto& cp : clients) {
        Client* c = cp.get();
        for (int b = 0; b < 3; ++b) {
            if (approach(c->hoverFade[b], c->hoverBtn == b ? 1.0 : 0.0, dtMs, kButtonMs))
                dirty = true;
        }
    }

    // The dropdown panel opens and closes with a short fade + slide. Its stale
    // contents are dropped only once the close animation has fully played out.
    // The ring menu is not a dropdown -- it pops out of its button the way Control
    // Centre pops out of the clock, so it runs that surface's 210ms instead of the
    // flyout's 140ms (see step(ccAnim, ...) in the tick). contextRing survives the
    // close animation, so this paces the way out as well as the way in.
    constexpr double kRingMenuMs = 210.0;  // Control Centre's open/close duration
    if (approach(contextAnim, contextOpen ? 1.0 : 0.0, dtMs,
                 contextRing ? kRingMenuMs : kFlyoutMs))
        dirty = true;
    if (!contextOpen && contextAnim <= 0.0 && (!contextItems.empty() || contextRing)) {
        contextItems.clear();
        contextClient = nullptr;
        contextWidget = -1;
        contextDesktop = -1;
        contextHover = -1;
        contextSubmenu = false;
        contextSubmenuRow = -1;
        contextSubHover = -1;
        contextSubRows.clear();
        // The ring menu's cells go the same way, and its mode flag with them, so
        // the next flyout starts from a clean slate.
        contextRing = false;
        contextRecents.clear();
        ringRecentRects.clear();
        ringPowerRects.clear();
        ringGridH = 0;
    }

    // The snap preview catches the eye as it arms, then fades away when released.
    if (approach(snapPreviewAnim, snapZonePreview != kSnapNone ? 1.0 : 0.0, dtMs, kHoverMs))
        dirty = true;
}

namespace {
// Edge bitmask (1 left, 2 right, 4 top, 8 bottom) -> cursor kind.
int edgeCursorKind(int edge) {
    if (edge == 0) return 0;
    if (edge == (1 | 2)) return 1;  // horizontal
    if (edge == (4 | 8)) return 2;  // vertical
    if (((edge & 1) && (edge & 4)) || ((edge & 2) && (edge & 8))) return 3;  // diagonal
    return 4;                                                               // anti-diagonal
}
}  // namespace

void Manager::updateHoverStates(int px, int py) {
    bool changed = false;

    // Tablet / mobile mode has its own hover surfaces: the widgets, the home and
    // dock icons and the Control Centre panel. None of the desktop chrome --
    // taskbar, captions, resize edges, desktop icons -- exists here.
    if (tabletMode) {
        pointerOnTaskbar = false;
        const bool blocked = overlayOpen();
        const int newWidget = blocked ? -1 : widgetAt(px, py);
        if (newWidget != hoverWidget) {
            hoverWidget = newWidget;
            changed = true;
        }
        int newIcon = -1;
        if (!blocked) {
            for (size_t i = 0; i < tabletHomeRects.size() && i < tabletHome.size(); ++i) {
                if (tabletHomeRects[i].contains(px, py)) {
                    newIcon = int(i);
                    break;
                }
            }
            if (newIcon < 0) {
                for (size_t i = 0; i < tabletDockRects.size() && i < tabletDock.size(); ++i) {
                    if (tabletDockRects[i].contains(px, py)) {
                        newIcon = int(tabletHome.size() + i);
                        break;
                    }
                }
            }
        }
        if (newIcon != tabletHover) {
            tabletHover = newIcon;
            changed = true;
        }
        if (ccOpen) updateCcHover(px, py);
        const int wanted = (newWidget >= 0 || newIcon >= 0 || (ccOpen && ccHover >= 0)) ? 5 : 0;
        if (wanted != cursorShown) setCursor(wanted);
        if (changed) dirty = true;
        return;
    }

    const int taskbarTop = screenH - metrics::taskbarH;
    // A magnified icon grows up out of the bar, so the field must not collapse the
    // instant the cursor follows it off the top edge. The band reaches a little
    // above the bar; the per-button hover tests below still use the real rects, so
    // the extra band never lights a button the pointer is not actually on.
    const int dockReach = metrics::taskIconSize() / 2 + 8;
    const bool overTaskbar = py >= taskbarTop - dockReach;
    // The magnification field relaxes as soon as this goes false, including on a
    // LeaveNotify, which sends no motion event of its own.
    pointerOnTaskbar = overTaskbar;

    bool newStart = false, newShowDesktop = false, newClock = false, newCircle = false;
    int newTask = -1;
    if (overTaskbar) {
        newStart = startButtonRect.contains(px, py);
        if (!startOpen) {
            newCircle = circleButtonRect.contains(px, py);
            newShowDesktop = showDesktopRect.contains(px, py);
            newClock = clockRect.contains(px, py);
            for (size_t i = 0; i < taskItems.size(); ++i) {
                if (taskHitRect(i).contains(px, py)) {
                    newTask = int(i);
                    break;
                }
            }
        }
    }
    if (newStart != hoverStart || newShowDesktop != hoverShowDesktop ||
        newClock != hoverClock || newCircle != hoverCircle || newTask != hoverTaskIndex) {
        hoverStart = newStart;
        hoverShowDesktop = newShowDesktop;
        hoverClock = newClock;
        hoverCircle = newCircle;
        hoverTaskIndex = newTask;
        changed = true;
    }

    if (startOpen) {
        // While a page is being turned the tiles are sliding, so the rects
        // appRects holds (the page startPage names) are not where anything is
        // drawn: light nothing until the field has settled.
        const bool turning =
            launchSwipe || std::abs(launchPageOffset - double(startPage)) > 0.001;
        int newApp = -1;
        if (!turning) {
            for (size_t i = 0; i < appRects.size(); ++i) {
                if (appRects[i].contains(px, py)) {
                    newApp = int(i);
                    break;
                }
            }
        }
        if (newApp != hoverApp) {
            hoverApp = newApp;
            changed = true;
        }
        int newDot = -1;
        if (newApp < 0 && !turning) {
            for (size_t p = 0; p < appDotRects.size(); ++p) {
                if (appDotRects[p].contains(px, py)) {
                    newDot = int(p);
                    break;
                }
            }
        }
        if (newDot != startHoverDot) {
            startHoverDot = newDot;
            changed = true;
        }
    }

    if (contextOpen) {
        // Context-menu item hover, so the row under the pointer lights up (and,
        // with the eased ctxHover, fades back out as the pointer leaves it).
        const int newCtx = contextRowAt(px, py);
        const int newSub = contextSubmenu ? contextSubRowAt(px, py) : -1;
        if (newCtx != contextHover || newSub != contextSubHover) {
            contextHover = newCtx;
            contextSubHover = newSub;
            changed = true;
        }
    }

    if (ccOpen) {
        const int before = ccHover;
        updateCcHover(px, py);
        if (ccHover != before) changed = true;
    }

    int edge = 0;
    Client* edgeClient = nullptr;
    if (!overlayOpen()) edge = hitEdge(px, py, &edgeClient);
    if (edge != hoverEdge || edgeClient != hoverResizeClient) {
        hoverEdge = edge;
        hoverResizeClient = edgeClient;
        changed = true;
    }
    int wantedCursor = edge ? edgeCursorKind(edge) : (overTaskbar ? 5 : 0);
    // A launcher being carried is a horizontal drag, so it shows the horizontal
    // resize arrow wherever the pointer wanders to.
    if (pinDragMoved) wantedCursor = 1;
    // A Control Centre control is a button, so it gets the hand cursor.
    if (ccOpen && ccHover >= 0 && size_t(ccHover) < ccControls.size()) wantedCursor = 5;
    // Launchpad tiles and page dots are clickable too.
    if (startOpen && (hoverApp >= 0 || startHoverDot >= 0)) wantedCursor = 5;
    // The taskbar's edge resizes the bar, so it gets the up/down arrow. Last, because
    // it has to hold even with an overlay open, and because a drag in flight has to
    // keep its arrow once the pointer has wandered off the edge.
    if (taskbarResizeY >= 0 || taskbarGripAt(px, py)) wantedCursor = 2;
    if (wantedCursor != cursorShown) setCursor(wantedCursor);

    // Caption buttons: the top-most window whose frame covers the point wins.
    Client* owner = nullptr;
    int button = -1;
    if (!overlayOpen()) {
        for (size_t i = clients.size(); i-- > 0;) {
            Client* c = clients[i].get();
            if (!c->mapped || !c->managed || c->minimized || c->fullscreen) continue;
            if (!c->frame.contains(px, py)) continue;
            owner = c;
            button = hitCaptionButton(c, px, py);
            break;
        }
    }
    for (auto& cp : clients) {
        Client* c = cp.get();
        const int value = (c == owner) ? button : -1;
        if (c->hoverBtn != value) {
            c->hoverBtn = value;
            changed = true;
        }
    }

    // Desktop icons highlight only over bare wallpaper: an icon covered by a
    // window, the taskbar or an open flyout must never light up.
    int newDesktop = -1;
    if (!overlayOpen() && !overTaskbar && !dragClient && !clientAt(px, py)) {
        // Hit test the *shown* cells so a hover follows an icon mid-glide.
        const std::vector<Rect>& hit =
            desktopIconDraw.size() == desktopIconRects.size() ? desktopIconDraw : desktopIconRects;
        for (size_t i = 0; i < hit.size(); ++i) {
            if (hit[i].contains(px, py)) {
                newDesktop = int(i);
                break;
            }
        }
    }
    if (newDesktop != hoverDesktopIcon) {
        hoverDesktopIcon = newDesktop;
        changed = true;
    }

    // Widgets: a hand over the card, the diagonal resize arrow over its grip.
    int newWidget = -1;
    bool overGrip = false;
    if (!overlayOpen() && !overTaskbar && !dragClient && !clientAt(px, py)) {
        newWidget = widgetAt(px, py);
        if (newWidget >= 0) overGrip = widgetGripRect(widgets[newWidget]).contains(px, py);
    }
    if (newWidget != hoverWidget) {
        hoverWidget = newWidget;
        changed = true;
    }
    if (dragWidget >= 0)
        wantedCursor = widgetResizing ? 3 : 5;
    else if (newWidget >= 0)
        wantedCursor = overGrip ? 3 : 5;
    // A desktop icon reads as draggable under the pointer, and keeps the hand
    // while it is being carried.
    if (dragDesktopIcon >= 0 || newDesktop >= 0) wantedCursor = 5;
    if (wantedCursor != cursorShown) setCursor(wantedCursor);

    if (changed) dirty = true;
}

bool Manager::overlayOpen() const {
    // The desktop's folder dialogs count: while one is up the desktop underneath
    // must not light up under the pointer or offer resize edges, any more than the
    // wallpaper does behind the Control Centre.
    return startOpen || taskViewOpen || altTabOpen || contextOpen || ccOpen || settingsOpen ||
           tabletSwitcher || confirmDeleteOpen || desktopRenameItem >= 0 ||
           wallpaperSwitcher.captured();
}

bool Manager::pointInOverlaySurface(int x, int y) const {
    if (startOpen && startRect.inflated(12).contains(x, y)) return true;
    if (taskViewOpen) return true;
    if (altTabOpen) return true;
    if (contextOpen && contextRect.contains(x, y)) return true;
    if (ccOpen && ccRect.inflated(12).contains(x, y)) return true;
    if (settingsOpen && settingsPanel.contains(x, y)) return true;
    if (wallpaperSwitcher.active()) return true;
    return false;
}

void Manager::closeOverlays() {
    const bool was = overlayOpen();
    const bool wasCc = ccOpen;
    startOpen = taskViewOpen = altTabOpen = contextOpen = ccOpen = false;
    settingsOpen = false;
    settingsHover = -1;
    settingsNavHover = -1;
    // The desktop's folder dialogs are overlays too and go the same way: anything
    // that would take the desktop away has answered them. They hand back the
    // grabs they took as they close.
    closeConfirmDelete();
    cancelDesktopRename();
    closeTabletSwitcher();
    altTabOrder.clear();
    altTabIndex = 0;
    searchText.clear();
    hoverApp = -1;
    startHoverDot = -1;
    startPage = 0;
    launchPageOffset = 0.0;
    launchSwipe = false;
    launchPressArmed = false;
    launchPressTile = -1;
    // A tile reorder ends with the launchpad: the drag state belongs to the
    // overlay, and the springs are re-synced from scratch the next time it opens.
    launchDragMoving = false;
    launchDragTile = -1;
    launchDragFrom = -1;
    launchDragApp = -1;
    launchDragOutside = false;
    launchTilePage = -1;
    launchTileTotal = 0;
    // The menu's items are kept until its close animation finishes (tickFluid
    // Motion drops them); clearing the hover lets the highlight fade out with it.
    contextHover = -1;
    contextSubmenu = false;
    contextSubmenuRow = -1;
    contextSubHover = -1;
    contextSubRows.clear();
    ccHover = -1;
    if (wasCc) endCcDrag();
    if (was) {
        ungrabPointer();
        ungrabShellKeyboard();
    }
    dirty = true;
}

void Manager::lockNow() {
    if (!lockScreen) return;
    // The lock surface is above every flyout, so the Control Centre (or a menu
    // that asked for the lock) is dismissed first.
    if (overlayOpen()) closeOverlays();
    if (!lockScreen->active()) {
        lockScreen->start(LockScreen::Mode::Lock);
        // Tell logind as well, so other session agents see the LockedHint and
        // a second screen or a remote session agrees that we are locked.
        requestSessionLock();
    }
    dirty = true;
    requestFrame();
}

Rect Manager::workArea() const {
    Rect wa{0, 0, screenW, screenH};
    if (screenH > metrics::taskbarH * 2) wa.h -= metrics::taskbarH;  // our taskbar
    for (const auto& c : clients) {
        if (!c->isDock || !c->mapped) continue;
        if (c->strut[2] > 0) {
            wa.y += int(c->strut[2]);
            wa.h -= int(c->strut[2]);
        }
        if (c->strut[3] > 0) wa.h -= int(c->strut[3]);
        if (c->strut[0] > 0) {
            wa.x += int(c->strut[0]);
            wa.w -= int(c->strut[0]);
        }
        if (c->strut[1] > 0) wa.w -= int(c->strut[1]);
    }
    if (wa.w < 1 || wa.h < 1) return Rect{0, 0, screenW, screenH};
    return wa;
}

Rect Manager::snapGeometry(int zone) const {
    const Rect wa = workArea();
    const int g = metrics::kSnapGap;
    const int halfW = (wa.w - g) / 2;
    const int halfH = (wa.h - g) / 2;
    switch (zone) {
        case kSnapLeft:
            return Rect{wa.x, wa.y, halfW, wa.h};
        case kSnapRight:
            return Rect{wa.right() - halfW, wa.y, halfW, wa.h};
        case kSnapTop:
            return wa;
        case kSnapBottom:
            return Rect{wa.x, wa.y + halfH, wa.w, wa.h - halfH};
        case kSnapTopLeft:
            return Rect{wa.x, wa.y, halfW, halfH};
        case kSnapTopRight:
            return Rect{wa.right() - halfW, wa.y, halfW, halfH};
        case kSnapBottomLeft:
            return Rect{wa.x, wa.bottom() - halfH, halfW, halfH};
        case kSnapBottomRight:
            return Rect{wa.right() - halfW, wa.bottom() - halfH, halfW, halfH};
        default:
            return wa;
    }
}

namespace {
// One shared (omega, zeta) for every window transition, matching the X11 build.
constexpr double kGeometryHz = 3.2;
}  // namespace

void Manager::settleGeometry(Client* c) {
    if (!c) return;
    // (f, zeta) rather than a raw stiffness: the whole geometry system moves at
    // one response frequency so a maximise, a snap and a released drag all read
    // as the same material.
    c->geo.configure(kGeometryHz, 1.0);
    c->geo.reset(motion::Box{double(c->frame.x), double(c->frame.y), double(c->frame.w),
                             double(c->frame.h)});
    c->drawFrame = c->frame;
    c->geoLive = true;
    c->geoSpring = false;
}

// One frame of the geometry system toward the current `frame`.
void Manager::stepGeometry(Client* c, double dtSec) {
    if (!c) return;
    if (!c->geoLive) settleGeometry(c);
    const Rect t = c->frame;
    const motion::Box g = c->geo.step(
        motion::Box{double(t.x), double(t.y), double(t.w), double(t.h)}, dtSec);
    const Rect next{int(std::lround(g.x)), int(std::lround(g.y)), int(std::lround(g.w)),
                    int(std::lround(g.h))};
    if (next != c->drawFrame) {
        c->drawFrame = next;
        dirty = true;
    }
}

// Applies `frame` (already updated). `animate` routes the change through the
// geometry springs, which keep their velocity so a retarget mid-flight bends the
// trajectory; otherwise the springs are snapped onto the new frame, which is
// what a drag under the pointer needs.
void Manager::minimizeClient(Client* c, bool animate) {
    if (!c || !c->managed || !c->mapped || c->minimized) return;
    c->minimized = true;
    if (!animate) {
        c->minFade = 1.0;
        unmapClient(c);
    }
    updateStateAtoms(c);
    if (focused == c) {
        focused->focused = false;
        updateStateAtoms(focused);
        focused = nullptr;
        focusNext(true);
    }
    dirty = true;
}

void Manager::toggleMaximize(Client* c) {
    if (!c || !c->managed) return;
    const bool both = c->maximizedH && c->maximizedV;
    setMaximized(c, !both, !both);
}

void Manager::syncToplevelStates(Client* c) {
    if (!c || !c->toplevel) return;
    wlr_xdg_toplevel_set_maximized(c->toplevel, c->maximizedH && c->maximizedV);
    uint32_t edges = WLR_EDGE_NONE;
    switch (c->snapZone) {
        case kSnapLeft: edges |= WLR_EDGE_LEFT; break;
        case kSnapRight: edges |= WLR_EDGE_RIGHT; break;
        case kSnapTop: edges |= WLR_EDGE_TOP; break;
        case kSnapBottom: edges |= WLR_EDGE_BOTTOM; break;
        case kSnapTopLeft: edges |= WLR_EDGE_LEFT | WLR_EDGE_TOP; break;
        case kSnapTopRight: edges |= WLR_EDGE_RIGHT | WLR_EDGE_TOP; break;
        case kSnapBottomLeft: edges |= WLR_EDGE_LEFT | WLR_EDGE_BOTTOM; break;
        case kSnapBottomRight: edges |= WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM; break;
        default: break;
    }
    wlr_xdg_toplevel_set_tiled(c->toplevel, edges);
}

void Manager::setMaximized(Client* c, bool horizontal, bool vertical) {
    if (!c || !c->managed) return;
    if (c->fullscreen) setFullscreen(c, false);
    if (horizontal == c->maximizedH && vertical == c->maximizedV && c->snapZone == kSnapNone) {
        return;
    }
    const bool wasManaged = c->maximizedH || c->maximizedV || c->snapZone != kSnapNone;
    if (!wasManaged) c->restore = c->frame;
    c->snapZone = kSnapNone;
    c->maximizedH = horizontal;
    c->maximizedV = vertical;
    if (!horizontal && !vertical) {
        c->frame = clampRect(c->restore, Rect{0, 0, screenW, screenH});
    } else {
        const Rect wa = workArea();
        Rect f = c->frame;
        if (horizontal) {
            f.x = wa.x;
            f.w = wa.w;
        }
        if (vertical) {
            f.y = wa.y;
            f.h = wa.h;
        }
        c->frame = f;
    }
    syncToplevelStates(c);
    applyFrame(c, true);
    syncClientGeometry(c);
    updateStateAtoms(c);
    updateFullscreenRedirection();
    dirty = true;
}

void Manager::setFullscreen(Client* c, bool on) {
    if (!c || !c->managed || c->fullscreen == on) return;
    if (on) {
        if (!c->maximizedH && !c->maximizedV && c->snapZone == kSnapNone) c->restore = c->frame;
        c->fullscreen = true;
        c->captionH = 0;
        c->frame = Rect{0, 0, screenW, screenH};
    } else {
        c->fullscreen = false;
        // Only a client that negotiated server-side decorations gets the Fluent
        // caption back. A client-drawn title bar must not suddenly grow a second
        // one when it leaves fullscreen.
        c->captionH = (c->serverDecorated && !c->frameless) ? metrics::kCaptionH : 0;
        c->frame = clampRect(c->restore, Rect{0, 0, screenW, screenH});
    }
    if (c->toplevel) wlr_xdg_toplevel_set_fullscreen(c->toplevel, on);
    applyFrame(c, true);
    syncClientGeometry(c);
    updateStateAtoms(c);
    updateFullscreenRedirection();
    dirty = true;
}

void Manager::toggleFullscreen(Client* c) {
    if (c) setFullscreen(c, !c->fullscreen);
}

void Manager::snapClient(Client* c, int zone) {
    if (!c || !c->managed) return;
    if (c->fullscreen) setFullscreen(c, false);
    if (zone == kSnapNone) {
        if (c->snapZone == kSnapNone && !c->maximizedH && !c->maximizedV) return;
        c->snapZone = kSnapNone;
        c->maximizedH = c->maximizedV = false;
        c->frame = clampRect(c->restore, Rect{0, 0, screenW, screenH});
    } else {
        const bool wasManaged = c->maximizedH || c->maximizedV || c->snapZone != kSnapNone;
        if (!wasManaged) c->restore = c->frame;
        if (zone == kSnapTop) {
            c->maximizedH = c->maximizedV = true;
            c->snapZone = kSnapNone;
        } else {
            c->maximizedH = c->maximizedV = false;
            c->snapZone = zone;
        }
        c->frame = snapGeometry(zone);
    }
    syncToplevelStates(c);
    applyFrame(c, true);
    syncClientGeometry(c);
    updateStateAtoms(c);
    updateFullscreenRedirection();
    dirty = true;
}

// New windows are centred, then cascaded a little so a burst of them does not
// land in exactly the same place. Clients that asked for a position get it.
void Manager::placeLockscreenSidebar(Client* c) {
    if (!c) return;
    c->frameless = true;
    c->skipTaskbar = true;
    c->skipPager = true;
    if (c->captionH > 0) {
        c->frame.h = std::max(1, c->frame.h - c->captionH);
        c->restore.h = std::max(1, c->restore.h - c->captionH);
    }
    c->captionH = 0;
    const int w = std::clamp(int(screenW * 0.44f), 540, 640);
    c->frame = Rect{screenW - w - 12, 12, w, screenH - 24};
    c->restore = c->frame;
    settleGeometry(c);
    syncClientGeometry(c);
}

void Manager::placeNewClient(Client* c) {
    if (!c) return;
    if (c->appName == "lockscreen-sidebar") {
        placeLockscreenSidebar(c);
        return;
    }
    const Rect wa = workArea();
    Rect want = c->restore;
    if (want.w < metrics::kMinW) want.w = metrics::kMinW;
    if (want.h < metrics::kMinH) want.h = metrics::kMinH;
    if (want.w > wa.w) want.w = wa.w;
    if (want.h > wa.h) want.h = wa.h;

    int x = want.x, y = want.y;
    if (!c->userPosition || x <= 0 || y <= 0) {
        static int cascade = 0;
        const int shift = (cascade % 6) * 28;
        x = wa.x + (wa.w - want.w) / 2 + shift - 70;
        y = wa.y + (wa.h - want.h) / 2 + shift - 70;
        ++cascade;
    }
    c->frame = clampRect(Rect{x, y, want.w, want.h}, Rect{0, 0, screenW, screenH});
    settleGeometry(c);
    c->restore = c->frame;
    updateStateAtoms(c);
}

void Manager::toggleShowDesktop() {
    showingDesktop = !showingDesktop;
    const long value = showingDesktop ? 1 : 0;
    for (auto& cp : clients) {
        Client* c = cp.get();
        // Minimised windows stay in the list: unmapping them must not delete
        // their taskbar button, or there is no way left to restore them.
        if (!c->managed || c->isDock || c->isDesktop || c->skipTaskbar) continue;
        if (c->closing || !c->alive) continue;
        if (showingDesktop) minimizeClient(c, true);
        else if (c->minimized) restoreClient(c);
    }
    dirty = true;
}

void Manager::activateTaskbarItem(Client* c) {
    if (!c) return;
    if (c->minimized) {
        restoreClient(c);
        focusClient(c, true);
    } else if (c->focused) {
        minimizeClient(c, true);
    } else {
        focusClient(c, true);
    }
}

// A pinned launcher is matched to its windows the way the tablet home screen
// matches an icon to the app it launched: the WM_CLASS instance against the
// entry's StartupWMClass, then the entry name against the window class or title.
Client* Manager::clientForPinned(const AppEntry& app) const {
    const auto low = [](std::string s) {
        for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    };
    const std::string cls = low(app.wmClass);
    const std::string key = low(app.name);
    if (cls.empty() && key.empty()) return nullptr;
    // Top down: the topmost window of the app is the one a click should raise.
    for (size_t i = clients.size(); i-- > 0;) {
        Client* c = clients[i].get();
        if (!c->managed || !c->alive || c->closing || c->isDock || c->isDesktop) continue;
        if (c->skipTaskbar) continue;
        // appName is already lower-cased when the class was read.
        if (!cls.empty() && c->appName == cls) return c;
        if (!key.empty() && (c->appName == key || low(c->title) == key)) return c;
    }
    return nullptr;
}

bool Manager::isPinned(const AppEntry& app) const {
    return std::any_of(pinned.begin(), pinned.end(),
                       [&](const AppEntry& p) { return p.exec == app.exec; });
}

void Manager::pinApp(const AppEntry& app) {
    if (app.exec.empty() || isPinned(app)) return;
    pinned.push_back(app);
    savePinned(pinned);
    log("pinned \"%s\" to the taskbar", app.name.c_str());
    dirty = true;
}

// Starts the accommodation for an app dropped on the taskbar from the
// Launchpad: pinApp has just appended it, so the flight targets that new pin.
void Manager::beginPinFly(const AppEntry& app, const Rect& from) {
    if (pinned.empty()) return;
    pinFly = PinFly{};
    pinFly.from = from;
    pinFly.icon = app.icon;
    pinFly.wmClass = app.wmClass;
    pinFly.name = app.name.empty() ? app.exec : app.name;
    pinFly.pin = int(pinned.size()) - 1;
    pinFly.start = nowMs();
    pinFly.ms = 300.0;
    pinFlying = true;
    pinAccept = -1;
    dirty = true;
}

void Manager::unpinApp(const std::string& exec) {
    const size_t before = pinned.size();
    pinned.erase(std::remove_if(pinned.begin(), pinned.end(),
                                [&](const AppEntry& p) { return p.exec == exec; }),
                 pinned.end());
    if (pinned.size() == before) return;
    savePinned(pinned);
    log("unpinned \"%s\" (%zu pin(s) left)", exec.c_str(), pinned.size());
    dirty = true;
}

// A pin launches its app only when there is nothing to focus, so a second click
// on a running app keeps the ordinary minimise/restore behaviour of a window
// button rather than starting a second copy. A cold launch grows the launch
// placeholder out of the pin's own button, exactly as a desktop icon does, so
// the app's window seems to open the moment the button is clicked.
void Manager::activatePinned(int index) {
    if (index < 0 || index >= int(pinned.size())) return;
    const AppEntry app = pinned[size_t(index)];
    if (Client* c = clientForPinned(app)) {
        activateTaskbarItem(c);
        return;
    }
    noteRecent(app.name, app.exec, app.icon, app.wmClass);
    Rect from{};
    for (size_t i = 0; i < taskItems.size(); ++i) {
        if (taskItems[i].pin == index) {
            from = taskHitRect(i);
            break;
        }
    }
    if (from.w < 8 || from.h < 8) {
        const int side = metrics::taskIconSize();
        from = Rect{screenW / 2 - side / 2, screenH - metrics::taskbarH, side, side};
    }
    DesktopItem item;
    item.name = app.name.empty() ? app.exec : app.name;
    item.icon = app.icon;
    item.exec = app.exec;
    item.path = app.exec;
    beginLaunchAnim(item, from);
    launchApp(app.exec);
}

// One launch remembered. The newest first and deduplicated, so re-launching an
// app moves it to the top rather than adding a second row. The write is
// best-effort: a read-only config directory just makes the list session-only.
void Manager::noteRecent(const std::string& name, const std::string& exec,
                         const std::string& icon, const std::string& wmClass) {
    if (exec.empty()) return;
    recents.erase(std::remove_if(recents.begin(), recents.end(),
                                 [&](const AppEntry& r) { return r.exec == exec; }),
                  recents.end());
    AppEntry e;
    e.name = name.empty() ? exec : name;
    e.exec = exec;
    e.icon = icon;
    e.wmClass = wmClass;
    e.searchKey = e.name;
    for (char& c : e.searchKey) c = char(std::tolower(static_cast<unsigned char>(c)));
    recents.insert(recents.begin(), std::move(e));
    if (recents.size() > size_t(metrics::kRingMaxRecents)) recents.resize(metrics::kRingMaxRecents);
    saveRecents(recents);
}

// One file or folder the desktop opened, remembered the same way a launch is --
// newest first, deduplicated by path, best-effort write.
void Manager::noteRecentFile(const std::string& name, const std::string& path,
                             const std::string& icon, bool isDir) {
    if (path.empty()) return;
    recentFiles.erase(std::remove_if(recentFiles.begin(), recentFiles.end(),
                                     [&](const RecentFile& r) { return r.path == path; }),
                      recentFiles.end());
    RecentFile r;
    r.name = name.empty() ? path : name;
    r.path = path;
    r.icon = icon;
    r.isDir = isDir;
    recentFiles.insert(recentFiles.begin(), std::move(r));
    if (recentFiles.size() > size_t(metrics::kRingMaxRecents))
        recentFiles.resize(metrics::kRingMaxRecents);
    saveRecentFiles(recentFiles);
}

void Manager::activateTaskItem(int index) {
    if (index < 0 || index >= int(taskItems.size())) return;
    const TaskItem& it = taskItems[size_t(index)];
    if (it.pin >= 0) {
        activatePinned(it.pin);
        return;
    }
    activateTaskbarItem(it.client);
}

// The menu behind a right click on a pinned taskbar button or a Launchpad tile:
// one item that pins or unpins, whichever applies to what was clicked.
void Manager::openPinMenu(int appIndex, int pinIndex, int x, int y) {
    const AppEntry* app = nullptr;
    if (pinIndex >= 0 && pinIndex < int(pinned.size())) app = &pinned[size_t(pinIndex)];
    else if (appIndex >= 0 && appIndex < int(apps.size())) app = &apps[size_t(appIndex)];
    if (!app) return;
    // Reached from the Launchpad as well as from the taskbar, so drop whatever
    // flyout is up first: the pointer and keyboard must end up grabbed once, not
    // stacked, which is the same dance openStartMenu does the other way round.
    if (overlayOpen()) closeOverlays();
    contextClient = nullptr;
    contextWidget = -1;
    contextDesktop = -1;
    contextPin = pinIndex;
    contextApp = appIndex;
    contextItems.clear();
    contextItems.push_back(i18n::tr(isPinned(*app) ? "Unpin from taskbar" : "Pin to taskbar"));

    const int itemH = 32;
    const int width = 200;
    const int height = int(contextItems.size()) * itemH + 12;
    int mx = x, my = y - 6;
    const int bottom = screenH - metrics::taskbarH;
    if (my + height > bottom) my = bottom - height;
    if (mx + width > screenW) mx = screenW - width - 4;
    if (mx < 4) mx = 4;
    if (my < 4) my = 4;
    contextRect = Rect{mx, my, width, height};
    contextOpen = true;
    contextHover = -1;
    startOpen = false;
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

// The circle button's flyout. It reuses the context flyout wholesale -- the same
// open/close animation, pointer grab, hover wipe and Escape/outside dismiss -- but
// rebuilds the contents as a greeting, a grid of the recent apps and a row of
// power actions, so pressing the ring is a quick way back to whatever was opened
// last and a way out of the session.
void Manager::openRingMenu() {
    if (overlayOpen()) closeOverlays();
    contextClient = nullptr;
    contextWidget = -1;
    contextDesktop = -1;
    contextPin = -1;
    contextApp = -1;
    contextRing = true;
    contextRecents = recents;
    contextFiles = recentFiles;
    // The ring drives its own rows/cells, so the plain item list stays empty.
    contextItems.clear();
    layoutRingMenu();
    contextOpen = true;
    contextHover = -1;
    startOpen = false;
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

// Places the panel and every cell in it from the current recents, once, when the
// menu opens. drawContextMenu and contextRowAt both read these rects, so what is
// painted and what is clickable can never drift apart.
void Manager::layoutRingMenu() {
    const int pad = 8;
    const int cols = metrics::kRingCols;
    const int cell = metrics::kRingCell;
    const int width = cols * cell + 2 * pad;

    const int n = int(contextRecents.size());
    const int rows = (n + cols - 1) / cols;              // 0 when there are none
    // With no recents the grid keeps one cell's worth of height for its message,
    // so the panel does not collapse to a header-only strip.
    ringGridH = (rows == 0 ? 1 : rows) * cell;
    const int dividerH = 9;                              // hairline + breathing room

    // The recent files hide entirely when there are none, so a user whose shell
    // has opened nothing yet sees the menu exactly as it always looked. Shown
    // files cap out at a single screenful of rows underneath the app grid.
    ringFilesShown = std::min(int(contextFiles.size()), int(metrics::kRingMaxFiles));
    const bool hasFiles = ringFilesShown > 0;
    // The files' caption plus its rows (one file per row) is a section of its
    // own, kept apart from the app grid by the same hairline that splits the
    // power row off.
    const int ringFilesH =
        hasFiles ? metrics::kRingFilesLabelH + ringFilesShown * metrics::kRingFileRowH : 0;

    const int height = metrics::kRingHeaderH + ringGridH + dividerH + ringFilesH +
                       dividerH + metrics::kRingPowerH + pad;

    // Anchored above the bar at the ring's left edge, so it grows out of the
    // button that opened it and never covers the taskbar.
    const int bottom = screenH - metrics::taskbarH;
    int mx = std::max(6, circleButtonRect.x);
    int my = bottom - height - 10;
    if (my < 6) my = 6;
    if (mx + width > screenW) mx = screenW - width - 6;
    contextRect = Rect{mx, my, width, height};

    const int gx = mx + pad;
    const int gy = my + metrics::kRingHeaderH;
    ringRecentRects.clear();
    for (int i = 0; i < n; ++i) {
        const int c = i % cols, r = i / cols;
        ringRecentRects.push_back(Rect{gx + c * cell, gy + r * cell, cell, cell});
    }

    // Recent files: a caption and one row per file. The label sits on the next
    // hairline and reads as a group with the rows under it, exactly as the
    // greeting does above the app grid.
    ringFileRects.clear();
    if (hasFiles) {
        const int fy = gy + ringGridH + dividerH;
        ringFilesLabelTop = fy;
        const int ry = fy + metrics::kRingFilesLabelH;
        for (int i = 0; i < ringFilesShown; ++i)
            ringFileRects.push_back(Rect{gx, ry + i * metrics::kRingFileRowH, width - 2 * pad,
                                         metrics::kRingFileRowH});
    }

    const int py = gy + ringGridH + dividerH + ringFilesH + dividerH;
    const int pcw = (width - 2 * pad) / metrics::kRingPowerCount;
    ringPowerRects.clear();
    for (int i = 0; i < metrics::kRingPowerCount; ++i) {
        ringPowerRects.push_back(Rect{gx + i * pcw, py, pcw, metrics::kRingPowerH});
    }
}

// The index of the cell under a point: 0..recents-1 for the app grid, then the
// recent-file rows, then the power buttons, or -1. An ordinary flyout keeps its
// single-column rows instead. One definition, so the hover wipe and the press
// handler can never disagree.
int Manager::contextRowAt(int x, int y) const {
    if (!contextOpen || !contextRect.contains(x, y)) return -1;
    if (contextRing) {
        for (size_t i = 0; i < ringRecentRects.size(); ++i) {
            if (ringRecentRects[i].contains(x, y)) return int(i);
        }
        const size_t base = ringRecentRects.size();
        for (size_t i = 0; i < ringFileRects.size(); ++i) {
            if (ringFileRects[i].contains(x, y)) return int(base + i);
        }
        for (size_t i = 0; i < ringPowerRects.size(); ++i) {
            const size_t pb = base + ringFileRects.size();
            if (ringPowerRects[i].contains(x, y)) return int(pb + i);
        }
        return -1;
    }
    const int top = contextRect.y + 6;
    if (y < top) return -1;
    const int idx = (y - top) / 32;
    if (idx < 0 || idx >= int(contextItems.size())) return -1;
    return idx;
}

// The four power actions, in the order layoutRingMenu lays them out and
// drawContextMenu paints them. `$USER` is expanded by the shell launchApp runs.
void Manager::runRingPower(int index) {
    switch (index) {
        case 0: launchApp("loginctl suspend"); break;
        case 1: launchApp("loginctl terminate-user \"$USER\""); break;
        case 2: launchApp("loginctl reboot"); break;
        case 3: launchApp("loginctl poweroff"); break;
        default: break;
    }
}

// ------------------------------------------------------------------ reordering
// A press on a pinned button arms a drag instead of launching straight away: the
// button only lifts once the pointer has travelled far enough, so an ordinary
// click is still an ordinary click. From then on the pointer owns the drag and the
// button under it is the one being carried.
void Manager::beginPinDrag(int index, int x) {
    if (index < 0 || index >= int(pinned.size())) return;
    // The bar's edge owns the pointer while it is being dragged.
    if (taskbarResizeY >= 0) return;
    pinDrag = index;
    pinDragPressX = x;
    pinDragMoved = false;
    pinDragOrder = pinned;
}

void Manager::updatePinDrag(int x) {
    if (pinDrag < 0 || pinDrag >= int(pinned.size())) return;
    if (!pinDragMoved) {
        const int dx = x - pinDragPressX;
        if (dx > -metrics::kPinDragSlop && dx < metrics::kPinDragSlop) return;
        pinDragMoved = true;
        dirty = true;
    }
    // Where the pin wants to land: the slot the pointer is in, counted over the
    // *other* buttons. Skipping the dragged one is what keeps it from shoving
    // itself along by its own centre as it is carried past a neighbour.
    const int current = pinDrag;
    int slot = 0;
    for (const TaskItem& it : taskItems) {
        if (it.pin < 0 || it.pin == current) continue;
        if (x > it.rect.x + it.rect.w / 2) ++slot;
        else break;
    }
    if (slot == current) return;
    const AppEntry carried = pinned[size_t(current)];
    pinned.erase(pinned.begin() + current);
    pinned.insert(pinned.begin() + slot, carried);
    pinDrag = slot;
    dirty = true;
}

void Manager::endPinDrag(bool commit) {
    if (pinDrag < 0) return;
    const int index = pinDrag;
    const bool moved = pinDragMoved;
    // A drag that never travelled, or one Escape called off, leaves the pins
    // exactly as the press found them; a real drag is what gets written out.
    if (!commit || !moved) pinned = pinDragOrder;
    else savePinned(pinned);
    pinDrag = -1;
    pinDragMoved = false;
    pinDragOrder.clear();
    // A press that turned out to be a click is the click the old code did on the
    // press itself, just answered one event later.
    if (commit && !moved) activatePinned(index);
    dirty = true;
}

// The grab strip along the top of the taskbar. It reaches a few pixels above the
// bar as well as into it: the bar's buttons are centred, so the space between the
// top edge and the first button is empty, and the desktop just above the bar is
// empty too because maximised windows stop at the bar.
bool Manager::taskbarGripAt(int x, int y) const {
    if (tabletMode || x < 0 || x >= screenW) return false;
    const int top = screenH - metrics::taskbarH;
    return y >= top - metrics::kTaskbarOuterGrip && y < top + metrics::taskbarInnerGrip();
}

void Manager::beginTaskbarResize(int y) {
    // One pointer drag at a time: a resize in flight keeps the button until it is
    // released, so a second grab cannot restart the bar from a different origin.
    if (taskbarResizeY >= 0 || pinDrag >= 0) return;
    taskbarResizeY = y;
    taskbarResizeH = metrics::taskbarH;
}

void Manager::updateTaskbarResize(int y) {
    if (taskbarResizeY < 0) return;
    // Dragging the edge upwards grows the bar, the same way dragging a window's
    // bottom edge upwards grows its height. Computed from the thickness at the
    // press, so the bar tracks the pointer exactly instead of drifting by the
    // rounding of each step.
    const int want = taskbarResizeH + (taskbarResizeY - y);
    const int next = std::max(metrics::kTaskbarMinH,
                              std::min(metrics::kTaskbarMaxH, want));
    if (next == metrics::taskbarH) return;
    metrics::taskbarH = next;
    layoutTaskbar();
    // Buttons and icon boxes are derived from the thickness, so the whole bar
    // reflows from this one value.
    reflowWorkAreaWindows();
    updateWorkArea();
    dirty = true;
}

void Manager::endTaskbarResize() {
    if (taskbarResizeY < 0) return;
    taskbarResizeY = -1;
    saveTaskbarHeight(metrics::taskbarH);
    dirty = true;
}

// A maximised or snapped window is sized from the work area, which the bar is part
// of, so a bar that changed thickness leaves them floating. setMaximized() cannot
// do this job: it returns early when the flags already match, which is exactly the
// case here.
void Manager::reflowWorkAreaWindows() {
    const Rect wa = workArea();
    for (auto& cp : clients) {
        Client* c = cp.get();
        if (!c->managed || !c->alive || c->fullscreen || c->closing) continue;
        if (c->snapZone != kSnapNone) {
            c->frame = snapGeometry(c->snapZone);
        } else if (c->maximizedH || c->maximizedV) {
            Rect f = c->frame;
            if (c->maximizedH) {
                f.x = wa.x;
                f.w = wa.w;
            }
            if (c->maximizedV) {
                f.y = wa.y;
                f.h = wa.h;
            }
            c->frame = f;
        } else {
            continue;  // an ordinary window keeps the size the user gave it
        }
        applyFrame(c, true);
        syncClientGeometry(c);
        updateStateAtoms(c);
    }
}

// Wheel over the taskbar: move the focus to the next/previous button, which is
// what every other desktop does and what makes a crowded taskbar usable. Pinned
// launchers have no window of their own to focus, so they are skipped.
void Manager::cycleTaskbar(bool backward) {
    std::vector<Client*> buttons;
    for (const TaskItem& it : taskItems) {
        if (it.client) {
            buttons.push_back(it.client);
            continue;
        }
        // A pinned launcher stands in for its running window, which no longer has
        // a button of its own, so it takes part in the wheel walk here.
        if (it.pin >= 0 && it.pin < int(pinned.size())) {
            if (Client* c = clientForPinned(pinned[size_t(it.pin)])) buttons.push_back(c);
        }
    }
    const int n = int(buttons.size());
    if (n == 0) return;
    int idx = -1;
    for (int i = 0; i < n; ++i) {
        if (buttons[size_t(i)] == focused) {
            idx = i;
            break;
        }
    }
    const int next = backward ? (idx <= 0 ? n - 1 : idx - 1) : (idx + 1) % n;
    if (idx >= 0 && next == idx) return;  // a single button stays put
    Client* target = buttons[size_t(next)];
    if (!target) return;
    restoreClient(target);
    focusClient(target, true);
}

// Fullscreen windows that cannot benefit from compositing are handed back to
namespace {
// Launchpad transition presets. Enter is critically damped at a moderate
// frequency, so the field arrives without the overshoot that would push the
// 1.2 -> 1 scale back under 1; exit is faster still, so leaving reads as crisp.
// Because the spring keeps its value and velocity across the retarget, an open
// reversed mid-flight bends its trajectory instead of restarting it.
constexpr double kStartEnterHz = 2.7;     // omega ~= 17 rad/s
constexpr double kStartEnterZeta = 1.0;   // critically damped
constexpr double kStartExitHz = 4.1;      // omega ~= 26 rad/s
constexpr double kStartExitZeta = 0.95;   // no visible overshoot
}  // namespace

// One frame of the Launchpad progress. The whole field is drawn straight from
// this value -- a fade plus a scale about the centre -- so there is no trajectory
// ring to keep any more.
void Manager::stepStartSpring(double dtSec, double now) {
    (void)now;
    const double target = startOpen ? 1.0 : 0.0;
    if (target != startTargetOpen) {
        startTargetOpen = target;
        const bool enter = target > 0.5;
        startSpring.setFrequency(enter ? kStartEnterHz : kStartExitHz);
        startSpring.zeta = enter ? kStartEnterZeta : kStartExitZeta;
    }
    startSpring.step(target, dtSec);
    // Terminate exactly at rest: a spring that never quite arrives keeps the
    // shell repainting forever, which is a battery leak rather than a transition.
    if (startSpring.settled(target)) {
        startSpring.value = target;
        startSpring.velocity = 0.0;
    }
    startAnim = startSpring.value;
    if (startSpring.value != target) dirty = true;
}

void Manager::openStartMenu() {
    if (contextOpen || taskViewOpen) closeOverlays();
    startOpen = true;
    searchText.clear();
    hoverApp = -1;
    startHoverDot = -1;
    startPage = 0;
    launchPageOffset = 0.0;
    launchSwipe = false;
    launchPressArmed = false;
    launchPressTile = -1;
    // A fresh launchpad has no carried tile and its springs are rebuilt for the
    // page it opens on.
    launchDragMoving = false;
    launchDragTile = -1;
    launchDragFrom = -1;
    launchDragApp = -1;
    launchDragOutside = false;
    launchTilePage = -1;
    launchTileTotal = 0;
    layoutStartMenu();
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

void Manager::toggleTaskView() {
    if (taskViewOpen) {
        closeOverlays();
        return;
    }
    if (contextOpen || startOpen) closeOverlays();
    taskViewOpen = true;
    taskViewHover = -1;
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

// The window menu (Win11 reaches it with Alt+Space, or right-clicking the
// caption). Item order is fixed so input.cpp can switch on the index.
void Manager::showContextMenu(Client* c, int x, int y) {
    if (!c) return;
    contextClient = c;
    contextWidget = -1;
    contextDesktop = -1;
    contextPin = -1;
    contextApp = -1;
    contextItems.clear();
    contextItems.push_back(i18n::tr((c->maximizedH && c->maximizedV) ? "Restore" : "Maximize"));
    contextItems.push_back(i18n::tr("Minimize"));
    contextItems.push_back(i18n::tr(c->fullscreen ? "Exit full screen" : "Full screen"));
    contextItems.push_back(i18n::tr("Snap left"));
    contextItems.push_back(i18n::tr("Snap right"));
    contextItems.push_back(i18n::tr("Close"));

    const int itemH = 32;
    const int width = 200;
    const int height = int(contextItems.size()) * itemH + 12;
    int mx = x, my = y - 6;
    const int bottom = screenH - metrics::taskbarH;
    if (my + height > bottom) my = bottom - height;
    if (mx + width > screenW) mx = screenW - width - 4;
    if (mx < 4) mx = 4;
    if (my < 4) my = 4;
    contextRect = Rect{mx, my, width, height};
    contextOpen = true;
    contextHover = -1;
    startOpen = false;
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

// The desktop's own context menu, reusing the client menu plumbing. Its shape
// follows what it was opened on: a card offers to be removed, a folder offers to
// be renamed or deleted, and the create and widget entries are always there.
// applyContextAction() walks the rows in this same order.
void Manager::openDesktopMenu(int x, int y) {
    contextClient = nullptr;
    contextWidget = widgetAt(x, y);
    contextDesktop = desktopItemAt(x, y);
    contextPin = -1;
    contextApp = -1;
    contextSmartApp = -1;
    contextItems.clear();
    contextSubmenu = false;
    contextSubmenuRow = -1;
    contextSubHover = -1;
    contextSubRows.clear();
    if (contextWidget >= 0) {
        // A Smart Apps folder is renamed where it sits; the others have no name.
        if (contextWidget < int(widgets.size()) &&
            widgets[size_t(contextWidget)].kind == WidgetKind::SmartApps) {
            // Opened on an app, the menu can take that one out of the folder.
            contextSmartApp = smartAppsAppAt(contextWidget, x, y);
            if (contextSmartApp >= 0) contextItems.push_back(i18n::tr("Remove App"));
            contextItems.push_back(i18n::tr("Rename Widget"));
        }
        contextItems.push_back(i18n::tr("Remove Widget"));
    }
    // Only a folder can be renamed. A plain file is the user's, and this menu
    // does not manage files.
    if (contextDesktop >= 0 && contextDesktop < int(desktopItems.size()) &&
        desktopItems[size_t(contextDesktop)].isDir) {
        contextItems.push_back(i18n::tr("Rename Folder"));
    }
    // One Delete row covers both cases: the folder or app under the pointer,
    // and a marquee selection of several folders and apps.
    if (contextWidget < 0 &&
        ((contextDesktop >= 0 && contextDesktop < int(desktopItems.size()) &&
          (desktopItems[size_t(contextDesktop)].isDir ||
           desktopItems[size_t(contextDesktop)].isDesktopEntry)) ||
         selectedDesktopDeleteCount() > 0)) {
        contextItems.push_back(i18n::tr("Delete"));
    }
    contextItems.push_back(i18n::tr("New Folder"));
    contextItems.push_back(i18n::tr("Sort Desktop"));
    // One Widgets row opens a submenu with the card kinds and the gallery.
    contextSubmenuRow = int(contextItems.size());
    contextItems.push_back(i18n::tr("Widgets"));
    contextItems.push_back(i18n::tr("Lockscreen Studio"));
    // The desktop no-overlap guard, shown as the state it is in so the row both
    // reports and flips it.
    contextItems.push_back(i18n::tr(desktopNoOverlap ? "Prevent Overlap: On"
                                                      : "Prevent Overlap: Off"));

    const int itemH = 32;
    const int width = 210;
    const int height = int(contextItems.size()) * itemH + 12;
    int mx = x, my = y - 6;
    const int bottom = screenH - metrics::taskbarH;
    if (my + height > bottom) my = bottom - height;
    if (mx + width > screenW) mx = screenW - width - 4;
    if (mx < 4) mx = 4;
    if (my < 4) my = 4;
    contextRect = Rect{mx, my, width, height};
    contextOpen = true;
    contextHover = -1;
    startOpen = false;
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

// Flips the desktop no-overlap option. The desktop is re-laid at once so the
// change is visible while the menu is still open -- turning it off lets a
// hand-placed folder that had been nudged aside return to the cell it was left
// in; turning it on folds the icons that are currently under a widget away.
void Manager::toggleDesktopNoOverlap() {
    desktopNoOverlap = !desktopNoOverlap;
    saveDesktopNoOverlap(desktopNoOverlap);
    layoutDesktopIcons();
    dirty = true;
}

// Alphabetises the desktop and drops hand placements, so the automatic grid
// lays the icons out in name order again. The scan already returns names in
// order; the explicit sort keeps that true if the list was reordered elsewhere.
void Manager::sortDesktop() {
    std::sort(desktopItems.begin(), desktopItems.end(),
              [](const DesktopItem& a, const DesktopItem& b) { return a.name < b.name; });
    desktopIconPlacement.clear();
    saveDesktopIconPlacement(desktopIconPlacement);
    layoutDesktopIcons();
    dirty = true;
}

// ---------------------------------------------------------------------------
// Desktop folders
// ---------------------------------------------------------------------------

namespace {

// What a typed folder name actually is. Leading and trailing spaces are a habit,
// not an intention, and a name that is only spaces would make an entry the user
// could never click on again.
std::string trimmed(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

}  // namespace

// The desktop directory changed under us -- the shell just created, renamed or
// deleted an entry, or something outside the shell did. Rebuilding around what is
// really there is what keeps the icons from claiming a folder that is gone or
// hiding one that just appeared.
void Manager::refreshDesktop(const std::string& selectPath) {
    desktopItems = scanDesktop();
    layoutDesktopIcons();
    selectedDesktopIcons.clear();
    hoverDesktopIcon = -1;
    // The grid is sorted by name, so an entry that survived a rename has a
    // different index than it had. Find it again by what it is, not by where it
    // was.
    if (!selectPath.empty()) {
        for (size_t i = 0; i < desktopItems.size(); ++i) {
            if (desktopItems[i].path != selectPath) continue;
            selectedDesktopIcons.push_back(int(i));
            hoverDesktopIcon = int(i);
            break;
        }
    }
    dirty = true;
}

// Renaming puts a field over the icon's own label instead of opening a dialog, so
// the entry is named where the user is already looking. The keyboard is held for
// the duration -- the same capture the Start menu's search box uses -- so a name
// can be typed without leaving the desktop for anything.
void Manager::beginDesktopRename(int index) {
    if (index < 0 || index >= int(desktopItems.size())) return;
    if (!desktopItems[size_t(index)].isDir) return;
    desktopRenameItem = index;
    desktopRenameText = desktopItems[size_t(index)].name;
    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

void Manager::cancelDesktopRename() {
    if (desktopRenameItem < 0) return;
    desktopRenameItem = -1;
    desktopRenameText.clear();
    ungrabPointer();
    ungrabShellKeyboard();
    dirty = true;
}

// The field sits exactly where the icon's own label is drawn, a little wider and
// tall enough to type into, so naming an entry does not move it.
Rect Manager::desktopRenameRect() const {
    if (desktopRenameItem < 0) return {};
    const size_t i = size_t(desktopRenameItem);
    const std::vector<Rect>& hit =
        desktopIconDraw.size() == desktopIconRects.size() ? desktopIconDraw : desktopIconRects;
    if (i >= hit.size()) return {};
    const Rect cell = hit[i];
    const int w = std::max(88, cell.w + 12);
    return Rect{cell.x + (cell.w - w) / 2, cell.y + 8 + 48 + 3, w, 24};
}

void Manager::commitDesktopRename() {
    const int index = desktopRenameItem;
    const std::string wanted = trimmed(desktopRenameText);
    std::string path;
    if (index >= 0 && index < int(desktopItems.size())) path = desktopItems[size_t(index)].path;
    // Hand the keyboard and pointer back before touching the disk: whatever the
    // rename turns out to be, the desktop is interactive again by the time we
    // find out.
    cancelDesktopRename();
    if (path.empty() || wanted.empty()) return;
    // A name that is unusable or already taken is refused rather than forced, so
    // the entry simply keeps the name it had.
    if (!renameDesktopEntry(path, wanted)) return;
    refreshDesktop(path);
}

// A folder can hold files, so deleting one from the desktop takes whatever was in
// it. That is the only irreversible thing this menu does, which is why it arrives
// through a dialog that names the folder and offers a way out.
void Manager::openConfirmDelete(const std::string& path, const std::string& name,
                                bool isDir) {
    if (path.empty()) return;
    confirmDeletePaths.clear();
    confirmDeletePaths.push_back(path);
    confirmDeleteName = name;
    confirmDeleteIsDir = isDir;
    confirmDeleteOpen = true;

    const int panelW = std::min(420, screenW - 48);
    const int panelH = 196;
    const Rect panel{(screenW - panelW) / 2, (screenH - panelH) / 2, panelW, panelH};
    const int btnW = std::min(112, (panelW - 54) / 2);
    const int btnH = 36;
    const int by = panel.bottom() - 24 - btnH;
    const int left = panel.x + (panelW - (2 * btnW + 12)) / 2;
    confirmDeleteCancel = Rect{left, by, btnW, btnH};
    confirmDeleteOk = Rect{left + btnW + 12, by, btnW, btnH};

    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

int Manager::selectedDesktopDeleteCount() const {
    int count = 0;
    for (int index : selectedDesktopIcons) {
        if (index < 0 || index >= int(desktopItems.size())) continue;
        const DesktopItem& item = desktopItems[size_t(index)];
        if (item.isDir || item.isDesktopEntry) ++count;
    }
    return count;
}

void Manager::openConfirmDeleteSelected() {
    std::vector<std::string> paths;
    std::string names;
    bool singleIsDir = false;
    for (int index : selectedDesktopIcons) {
        if (index < 0 || index >= int(desktopItems.size())) continue;
        const DesktopItem& item = desktopItems[size_t(index)];
        if (!item.isDir && !item.isDesktopEntry) continue;
        if (paths.empty()) singleIsDir = item.isDir;
        paths.push_back(item.path);
        if (!names.empty()) names += ", ";
        names += item.name;
    }
    if (paths.empty()) return;
    if (paths.size() == 1) {
        openConfirmDelete(paths.front(), names, singleIsDir);
        return;
    }
    confirmDeletePaths = std::move(paths);
    confirmDeleteName = names;
    confirmDeleteIsDir = false;
    confirmDeleteOpen = true;

    const int panelW = std::min(420, screenW - 48);
    const int panelH = 196;
    const Rect panel{(screenW - panelW) / 2, (screenH - panelH) / 2, panelW, panelH};
    const int btnW = std::min(112, (panelW - 54) / 2);
    const int btnH = 36;
    const int by = panel.bottom() - 24 - btnH;
    const int left = panel.x + (panelW - (2 * btnW + 12)) / 2;
    confirmDeleteCancel = Rect{left, by, btnW, btnH};
    confirmDeleteOk = Rect{left + btnW + 12, by, btnW, btnH};

    grabPointer();
    grabShellKeyboard();
    dirty = true;
}

void Manager::closeConfirmDelete() {
    if (!confirmDeleteOpen) return;
    confirmDeleteOpen = false;
    confirmDeletePaths.clear();
    confirmDeleteName.clear();
    ungrabPointer();
    ungrabShellKeyboard();
    dirty = true;
}

void Manager::commitConfirmDelete() {
    const std::vector<std::string> paths = confirmDeletePaths;
    // Let go first: the delete can take a moment on a large folder, and the
    // desktop must not be frozen behind a dialog that has already been answered.
    closeConfirmDelete();
    if (paths.empty()) return;
    for (const std::string& path : paths) deleteDesktopEntry(path);
    refreshDesktop();
}



}  // namespace wm
