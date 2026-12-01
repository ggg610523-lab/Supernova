#include "session.h"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

#include "util.h"

#ifdef WIN11WM_HAVE_DBUS
#include <dbus/dbus.h>
#endif

namespace wm {

namespace {

#ifdef WIN11WM_HAVE_DBUS
constexpr const char* kLoginService = "org.freedesktop.login1";
constexpr const char* kLoginPath = "/org/freedesktop/login1";
constexpr const char* kLoginIface = "org.freedesktop.login1.Manager";

DBusHandlerResult loginFilter(DBusConnection*, DBusMessage* msg, void* data) {
    auto* self = static_cast<SessionMonitor*>(data);
    if (!self) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    if (!dbus_message_is_signal(msg, kLoginIface, "PrepareForSleep"))
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    dbus_bool_t sleeping = FALSE;
    if (dbus_message_get_args(msg, nullptr, DBUS_TYPE_BOOLEAN, &sleeping,
                              DBUS_TYPE_INVALID)) {
        // Reached only through SessionMonitor::poll(), so this stays on the
        // shell thread. The request itself is consumed after dispatch.
        SessionMonitor::requestLock(*self, sleeping != FALSE);
    }
    return DBUS_HANDLER_RESULT_HANDLED;
}
#endif

// The ACPI lid switch has been in the same place for two decades. Reading it
// directly keeps the lock working under compositors and sessions that do not
// run a logind policy.
bool readLidClosed(bool* closed) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir("/proc/acpi/button/lid");
    if (!fs::is_directory(dir, ec)) return false;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::ifstream in(entry.path() / "state");
        std::string line;
        if (!std::getline(in, line)) continue;
        *closed = line.find("closed") != std::string::npos;
        return true;
    }
    return false;
}

double clockMs(clockid_t id) {
    struct timespec ts {};
    if (clock_gettime(id, &ts) != 0) return 0.0;
    return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1.0e6;
}

}  // namespace

SessionMonitor::SessionMonitor() = default;

SessionMonitor::~SessionMonitor() { stop(); }

void SessionMonitor::start(std::function<void()> onLock) {
    onLock_ = std::move(onLock);
#ifdef WIN11WM_HAVE_DBUS
    if (conn_) return;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection* conn = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
    if (!conn) {
        log("session: no system bus (%s); lid polling only", err.message ? err.message : "?");
        dbus_error_free(&err);
        return;
    }
    dbus_connection_set_exit_on_disconnect(conn, false);
    dbus_bus_add_match(conn,
                       "type='signal',sender='org.freedesktop.login1',"
                       "interface='org.freedesktop.login1.Manager',"
                       "member='PrepareForSleep'",
                       &err);
    if (dbus_error_is_set(&err)) {
        log("session: cannot watch logind sleep (%s)", err.message);
        dbus_error_free(&err);
    }
    dbus_connection_add_filter(conn, loginFilter, this, nullptr);
    dbus_connection_flush(conn);
    conn_ = conn;
    log("session: watching logind sleep and the lid switch");
#else
    log("session: built without libdbus; lid polling only");
#endif
}

void SessionMonitor::stop() {
#ifdef WIN11WM_HAVE_DBUS
    if (!conn_) return;
    DBusConnection* conn = conn_;
    conn_ = nullptr;
    dbus_connection_flush(conn);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
#endif
    onLock_ = nullptr;
    lockPending_ = false;
    resumePending_ = false;
}

int SessionMonitor::fd() const {
#ifdef WIN11WM_HAVE_DBUS
    if (!conn_) return -1;
    int fd = -1;
    if (dbus_connection_get_unix_fd(conn_, &fd)) return fd;
#endif
    return -1;
}

bool SessionMonitor::poll(double now) {
    dispatch();
    if (lastLidPoll_ < 0.0 || now - lastLidPoll_ >= 750.0) {
        lastLidPoll_ = now;
        checkLid();
    }

    // CLOCK_BOOTTIME keeps counting while the machine is suspended;
    // CLOCK_MONOTONIC does not. A jump means we just resumed from sleep.
    const double sleepMs = clockMs(CLOCK_BOOTTIME) - clockMs(CLOCK_MONOTONIC);
    if (lastSleepMs_ >= 0.0 && sleepMs - lastSleepMs_ > 1500.0) resumePending_ = true;
    lastSleepMs_ = sleepMs;

    if (!lockPending_ && !resumePending_) return false;
    lockPending_ = false;
    resumePending_ = false;
    if (onLock_) onLock_();
    return true;
}

void SessionMonitor::dispatch() {
#ifdef WIN11WM_HAVE_DBUS
    if (!conn_) return;
    dbus_connection_read_write(conn_, 0);
    while (dbus_connection_get_dispatch_status(conn_) == DBUS_DISPATCH_DATA_REMAINS)
        dbus_connection_dispatch(conn_);
#endif
}

void SessionMonitor::checkLid() {
    bool closed = false;
    if (!readLidClosed(&closed)) return;
    // A machine that boots with the lid already shut should come up locked.
    if ((!lidKnown_ && closed) || (lidKnown_ && closed && !lidClosed_)) lockPending_ = true;
    lidKnown_ = true;
    lidClosed_ = closed;
}

#ifdef WIN11WM_HAVE_DBUS
void SessionMonitor::requestLock(SessionMonitor& self, bool sleeping) {
    if (sleeping) self.lockPending_ = true;
    else self.resumePending_ = true;  // lock on wake if the pre-sleep one was missed
}
#endif

}  // namespace wm
