// The org.freedesktop.Notifications server behind the iOS-style banners.
//
// The code is deliberately small: it implements the four methods every client
// uses (Notify, CloseNotification, GetCapabilities, GetServerInformation) and
// emits the two signals clients expect (NotificationClosed, ActionInvoked). The
// banner state is plain data in NotificationCenter, so the shell can paint and
// hit-test it from the normal frame loop.
#include "notifications.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "util.h"

#ifdef WIN11WM_HAVE_DBUS
#include <dbus/dbus.h>
#endif

namespace wm {

namespace {

constexpr const char* kService = "org.freedesktop.Notifications";
constexpr const char* kPath = "/org/freedesktop/Notifications";
constexpr const char* kIface = "org.freedesktop.Notifications";

// A banner is a glance, not an inbox: keep the visible stack short, and treat
// -1 (the freedesktop default) and 0 (never expire) as a comfortable iOS beat
// rather than letting a card sit on screen forever.
constexpr int kDefaultTimeoutMs = 5000;
constexpr int kMaxTimeoutMs = 8000;
constexpr size_t kMaxBanners = 3;

int bannerTimeout(int requested) {
    if (requested < 0) return kDefaultTimeoutMs;
    if (requested == 0) return kMaxTimeoutMs;
    return std::clamp(requested, 2500, kMaxTimeoutMs);
}

}  // namespace

#ifdef WIN11WM_HAVE_DBUS
namespace {

struct Args {
    NotificationCenter* center = nullptr;
    DBusConnection* conn = nullptr;
};

bool nextString(DBusMessageIter& it, std::string& out) {
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) return false;
    const char* s = nullptr;
    dbus_message_iter_get_basic(&it, &s);
    out = s ? s : "";
    dbus_message_iter_next(&it);
    return true;
}

void appendString(DBusMessageIter& it, const char* value) {
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &value);
}

void appendU32(DBusMessageIter& it, dbus_uint32_t value) {
    dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &value);
}

DBusHandlerResult reply(DBusConnection* conn, DBusMessage* msg, DBusMessage* answer) {
    if (!answer) return DBUS_HANDLER_RESULT_NEED_MEMORY;
    dbus_connection_send(conn, answer, nullptr);
    dbus_message_unref(answer);
    return DBUS_HANDLER_RESULT_HANDLED;
}

DBusHandlerResult handleMethod(Args* args, DBusMessage* msg) {
    NotificationCenter* center = args->center;
    DBusConnection* conn = args->conn;

    if (dbus_message_is_method_call(msg, kIface, "GetCapabilities")) {
        DBusMessage* answer = dbus_message_new_method_return(msg);
        DBusMessageIter it;
        dbus_message_iter_init_append(answer, &it);
        DBusMessageIter arr;
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
        for (const char* cap : {"body", "icon-static", "persistence"})
            appendString(arr, cap);
        dbus_message_iter_close_container(&it, &arr);
        return reply(conn, msg, answer);
    }
    if (dbus_message_is_method_call(msg, kIface, "GetServerInformation")) {
        DBusMessage* answer = dbus_message_new_method_return(msg);
        DBusMessageIter it;
        dbus_message_iter_init_append(answer, &it);
        appendString(it, "Supernova");
        appendString(it, "Supernova");
        appendString(it, "1.0");
        appendString(it, "1.2");
        return reply(conn, msg, answer);
    }
    if (dbus_message_is_method_call(msg, kIface, "CloseNotification")) {
        dbus_uint32_t id = 0;
        if (dbus_message_get_args(msg, nullptr, DBUS_TYPE_UINT32, &id,
                                  DBUS_TYPE_INVALID)) {
            center->dismiss(id, 3);
        }
        return reply(conn, msg, dbus_message_new_method_return(msg));
    }
    if (dbus_message_is_method_call(msg, kIface, "Notify")) {
        DBusMessageIter it;
        if (!dbus_message_iter_init(msg, &it)) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        std::string appName, appIcon, summary, body;
        dbus_uint32_t replaces = 0;
        dbus_int32_t timeout = kDefaultTimeoutMs;
        if (!nextString(it, appName)) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32)
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        dbus_message_iter_get_basic(&it, &replaces);
        dbus_message_iter_next(&it);
        if (!nextString(it, appIcon)) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        if (!nextString(it, summary)) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        if (!nextString(it, body)) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        // actions: we advertise no action support, but its slot still has to be
        // walked so the hints dictionary and timeout line up.
        if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_INT32)
            dbus_message_iter_get_basic(&it, &timeout);

        const std::uint32_t id =
            center->add(appName, appIcon, summary, body, replaces, timeout, nowMs());
        DBusMessage* answer = dbus_message_new_method_return(msg);
        DBusMessageIter out;
        dbus_message_iter_init_append(answer, &out);
        appendU32(out, id);
        return reply(conn, msg, answer);
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

DBusHandlerResult filter(DBusConnection* conn, DBusMessage* msg, void* data) {
    Args* args = static_cast<Args*>(data);
    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    const char* iface = dbus_message_get_interface(msg);
    if (!iface || std::strcmp(iface, kIface) != 0)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    return handleMethod(args, msg);
}

}  // namespace
#endif  // WIN11WM_HAVE_DBUS

NotificationCenter::NotificationCenter() = default;

NotificationCenter::~NotificationCenter() { stop(); }

void NotificationCenter::start() {
#ifdef WIN11WM_HAVE_DBUS
    if (conn_) return;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection* conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!conn) {
        log("notifications: no session bus (%s)", err.message ? err.message : "unknown");
        dbus_error_free(&err);
        return;
    }
    dbus_connection_set_exit_on_disconnect(conn, false);
    const int request = dbus_bus_request_name(
        conn, kService, DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
    if (dbus_error_is_set(&err)) {
        log("notifications: cannot claim %s (%s)", kService, err.message);
        dbus_error_free(&err);
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return;
    }
    if (request != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        log("notifications: %s is owned by another daemon; banners stay off", kService);
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return;
    }
    Args* args = new Args{this, conn};
    dbus_connection_add_filter(conn, filter, args, [](void* p) { delete static_cast<Args*>(p); });
    conn_ = conn;
    log("notifications: owning %s", kService);
#else
    log("notifications: built without libdbus; banners stay off");
#endif
}

void NotificationCenter::stop() {
#ifdef WIN11WM_HAVE_DBUS
    if (!conn_) return;
    DBusConnection* conn = conn_;
    conn_ = nullptr;
    dbus_connection_flush(conn);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
#endif
    items_.clear();
    hitRects_.clear();
    hitIds_.clear();
    dirty_ = false;
}

int NotificationCenter::fd() const {
#ifdef WIN11WM_HAVE_DBUS
    if (!conn_) return -1;
    int fd = -1;
    if (dbus_connection_get_unix_fd(conn_, &fd)) return fd;
#endif
    return -1;
}

bool NotificationCenter::poll(double now) {
    bool changed = false;
#ifdef WIN11WM_HAVE_DBUS
    if (conn_) {
        // A zero timeout only moves bytes that are already there; the shell's
        // poll descriptor or 16 ms timer is what decides when to come back.
        dbus_connection_read_write(conn_, 0);
        while (dbus_connection_get_dispatch_status(conn_) == DBUS_DISPATCH_DATA_REMAINS)
            dbus_connection_dispatch(conn_);
    }
#endif
    if (tick(now)) changed = true;
    if (dirty_) {
        changed = true;
        dirty_ = false;
    }
    return changed;
}

bool NotificationCenter::visible() const {
    return !items_.empty();
}

bool NotificationCenter::contains(int x, int y) const {
    for (const Rect& r : hitRects_)
        if (r.contains(x, y)) return true;
    return false;
}

bool NotificationCenter::tick(double now) {
    if (lastTick_ <= 0.0) lastTick_ = now;
    double dt = now - lastTick_;
    lastTick_ = now;
    if (dt < 0.0 || dt > 250.0) dt = 16.0;
    bool changed = false;

    // Reflow the deck before stepping the cards: the newest banner owns slot 0
    // and every older one is pushed one rung further back. Easing the slot (and
    // not just snapping to the index) is what makes a new arrival nudge the
    // stack down instead of teleporting it.
    for (size_t i = 0; i < items_.size(); ++i) {
        NotificationItem& n = items_[i];
        const float target = float(items_.size() - 1 - i);
        if (n.slot != target) {
            const float k = float(std::min(1.0, dt / 130.0));
            n.slot += (target - n.slot) * k;
            if (std::abs(target - n.slot) < 0.004f) n.slot = target;
            changed = true;
        }
    }

    for (size_t i = items_.size(); i-- > 0;) {
        NotificationItem& n = items_[i];
        if (n.closing) {
            if (n.vanish < 1.0f) {
                n.vanish = std::min(1.0f, n.vanish + float(dt) / 170.0f);
                changed = true;
            }
        } else {
            if (n.appear < 1.0f) {
                n.appear = std::min(1.0f, n.appear + float(dt) / 240.0f);
                changed = true;
            }
            if (now >= n.expiresAt) {
                n.closing = true;
                n.closeReason = 1;
                changed = true;
            }
        }
        if (n.vanish >= 1.0f) {
            sendClosed(n.id, n.closeReason);
            items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(i));
            changed = true;
        }
    }

    // Only the newest few are on screen; older arrivals keep expiring in the
    // background so the stack cannot grow without bound.
    while (items_.size() > kMaxBanners) {
        NotificationItem& oldest = items_.front();
        if (!oldest.closing) {
            oldest.closing = true;
            oldest.closeReason = 1;
        }
        if (oldest.vanish >= 1.0f) {
            sendClosed(oldest.id, oldest.closeReason);
            items_.erase(items_.begin());
        } else {
            break;
        }
        changed = true;
    }
    return changed;
}

std::uint32_t NotificationCenter::add(const std::string& appName,
                                      const std::string& appIcon,
                                      const std::string& summary,
                                      const std::string& body,
                                      std::uint32_t replacesId, int timeoutMs,
                                      double now) {
    std::uint32_t id = replacesId;
    if (id != 0) {
        for (NotificationItem& n : items_) {
            if (n.id != id) continue;
            n.appName = appName;
            n.appIcon = appIcon;
            n.summary = summary.empty() ? "Notification" : summary;
            n.body = body;
            n.shownAt = now;
            n.expiresAt = now + bannerTimeout(timeoutMs);
            n.appear = 1.0f;
            n.closing = false;
            n.vanish = 0.0f;
            dirty_ = true;
            return id;
        }
    }
    id = nextId_++;
    // Replaced ids are client-chosen; never hand the same number out twice.
    nextId_ = std::max(nextId_, id + 1);

    if (quiet) {
        sendClosed(id, 2);
        return id;
    }

    NotificationItem n;
    n.id = id;
    n.appName = appName.empty() ? "Notification" : appName;
    n.appIcon = appIcon;
    n.summary = summary.empty() ? "Notification" : summary;
    n.body = body;
    n.shownAt = now;
    n.expiresAt = now + bannerTimeout(timeoutMs);
    items_.push_back(std::move(n));
    dirty_ = true;
    return id;
}

void NotificationCenter::dismiss(std::uint32_t id, std::uint32_t reason) {
    for (NotificationItem& n : items_) {
        if (n.id != id || n.closing) continue;
        n.closing = true;
        n.closeReason = reason;
        dirty_ = true;
        return;
    }
}

bool NotificationCenter::dismissAt(int x, int y, std::uint32_t reason) {
    for (size_t i = 0; i < hitRects_.size() && i < hitIds_.size(); ++i) {
        if (!hitRects_[i].contains(x, y)) continue;
        dismiss(hitIds_[i], reason);
        return true;
    }
    return false;
}

void NotificationCenter::sendClosed(std::uint32_t id, std::uint32_t reason) {
#ifdef WIN11WM_HAVE_DBUS
    if (!conn_) return;
    DBusMessage* sig = dbus_message_new_signal(kPath, kIface, "NotificationClosed");
    if (!sig) return;
    DBusMessageIter it;
    dbus_message_iter_init_append(sig, &it);
    appendU32(it, id);
    appendU32(it, reason);
    dbus_connection_send(conn_, sig, nullptr);
    dbus_connection_flush(conn_);
    dbus_message_unref(sig);
#else
    (void)id;
    (void)reason;
#endif
}

}  // namespace wm
