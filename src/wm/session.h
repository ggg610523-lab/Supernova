// Session-level wakeups for the lock screen.
//
// Two independent sources can ask the shell to lock:
//
//   * logind's PrepareForSleep signal, which arrives just before the machine
//     suspends -- that is what a lid close normally triggers, and waiting for
//     the resume instead would leave the desktop unlocked in between;
//   * the hardware lid switch itself, read from /proc/acpi/button/lid, which
//     still works on machines configured to ignore the lid or with no logind
//     policy at all.
//
// A resume is also detected from the jump between CLOCK_BOOTTIME (which counts
// suspended time) and CLOCK_MONOTONIC (which does not), so a lock still happens
// when the sleep signal was missed.
#pragma once

#include <functional>

// See notifications.h: libdbus is only named by the implementation.
struct DBusConnection;

namespace wm {

class SessionMonitor {
public:
    SessionMonitor();
    ~SessionMonitor();
    SessionMonitor(const SessionMonitor&) = delete;
    SessionMonitor& operator=(const SessionMonitor&) = delete;

    /// Connects to logind (one system-bus signal match) and starts watching the
    /// lid switch. `onLock` runs on the shell's thread from poll().
    void start(std::function<void()> onLock);
    void stop();

    /// Services the logind connection and checks the lid / resume state. Returns
    /// true when a lock was requested and the shell should repaint. Safe to call
    /// as often as the shell ticks; the filesystem probe itself is paced.
    bool poll(double nowMs);
    /// System-bus wake descriptor for the platform event loop, or -1.
    [[nodiscard]] int fd() const;
    /// Used by the DBus filter: marks a pending lock for the next poll().
    static void requestLock(SessionMonitor& self, bool sleeping);

private:
    struct DBusConnection* conn_ = nullptr;
    std::function<void()> onLock_;
    bool lockPending_ = false;
    bool resumePending_ = false;
    bool lidKnown_ = false;
    bool lidClosed_ = false;
    double lastLidPoll_ = -1e9;
    double lastSleepMs_ = -1.0;

    void dispatch();
    void checkLid();
};

}  // namespace wm
