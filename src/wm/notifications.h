// iOS-style notification banners, fed by the freedesktop notification service.
//
// The shell owns org.freedesktop.Notifications on the session bus while it is
// running, so notify-send, browsers, chat clients and the test app all reach the
// same banner surface. The DBus connection is serviced from the shell's own
// event loop (non-blocking reads), never from a helper thread: every banner is
// just state the shared draw.cpp paints, exactly like a widget.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "util.h"

// The libdbus connection type, forward declared so the banner header stays free
// of dbus headers (the implementation includes them).
struct DBusConnection;

namespace wm {

/// One banner, from Notify() until it has finished sliding away.
struct NotificationItem {
    std::uint32_t id = 0;
    std::string appName;
    std::string appIcon;
    std::string summary;
    std::string body;
    double shownAt = 0.0;
    double expiresAt = 0.0;
    float appear = 0.0f;   ///< 0 -> 1 while the banner drops in
    float vanish = 0.0f;   ///< 0 -> 1 while it lifts away
    float slot = 0.0f;     ///< eased stack position, 0 = the front card
    std::uint32_t closeReason = 1;
    bool closing = false;
};

class NotificationCenter {
public:
    NotificationCenter();
    ~NotificationCenter();
    NotificationCenter(const NotificationCenter&) = delete;
    NotificationCenter& operator=(const NotificationCenter&) = delete;

    /// Claims org.freedesktop.Notifications on the session bus. Safe to call when
    /// there is no bus or another daemon owns the name: the centre simply stays
    /// quiet and the freedesktop daemon keeps working.
    void start();
    void stop();
    [[nodiscard]] bool active() const { return conn_ != nullptr; }

    /// Dispatches pending DBus calls and advances the banner animations. Returns
    /// true when something changed and the shell should repaint.
    bool poll(double now);
    /// Non-blocking wake descriptor for the X11 poll loop, or -1.
    [[nodiscard]] int fd() const;

    /// When set, incoming notifications are acknowledged but not shown.
    bool quiet = false;

    [[nodiscard]] const std::vector<NotificationItem>& items() const { return items_; }
    [[nodiscard]] bool empty() const { return items_.empty(); }
    /// True while at least one banner is on screen or on its way in.
    [[nodiscard]] bool visible() const;
    /// Banner rectangles and ids from the last paint, newest first.
    [[nodiscard]] const std::vector<Rect>& hitRects() const { return hitRects_; }
    void setHitRects(std::vector<Rect> rects, std::vector<std::uint32_t> ids) {
        hitRects_ = std::move(rects);
        hitIds_ = std::move(ids);
    }
    /// True when a banner sits under a screen point (uses the last paint).
    [[nodiscard]] bool contains(int x, int y) const;
    /// Dismisses the banner under a screen point. Returns true when one was hit.
    bool dismissAt(int x, int y, std::uint32_t reason = 2);
    void dismiss(std::uint32_t id, std::uint32_t reason);
    /// Adds or replaces a banner. Used by the DBus Notify handler.
    std::uint32_t add(const std::string& appName, const std::string& appIcon,
                      const std::string& summary, const std::string& body,
                      std::uint32_t replacesId, int timeoutMs, double now);

private:
    struct DBusConnection* conn_ = nullptr;
    std::vector<NotificationItem> items_;
    std::vector<Rect> hitRects_;
    std::vector<std::uint32_t> hitIds_;
    std::uint32_t nextId_ = 1;
    double lastTick_ = 0.0;
    bool dirty_ = false;

    bool tick(double now);
    void sendClosed(std::uint32_t id, std::uint32_t reason);
};

}  // namespace wm
