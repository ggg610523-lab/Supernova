// Notification Tester -- a tiny app that sends real freedesktop notifications.
//
//   notify-test [--send "title" "body"]
//
// Everything goes through the standard org.freedesktop.Notifications service, so
// it exercises exactly the same path as notify-send, a browser or a chat client:
// the shell owns the name and paints the iOS banner. The window just makes the
// fields tweakable while tuning the banner's layout.
#include <mayonnaise/mayonnaise.hpp>

#include <dbus/dbus.h>

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace mayo;

namespace {

constexpr const char* kService = "org.freedesktop.Notifications";
constexpr const char* kPath = "/org/freedesktop/Notifications";
constexpr const char* kIface = "org.freedesktop.Notifications";

class Notifier {
public:
    ~Notifier() {
        if (m_conn) {
            dbus_connection_flush(m_conn);
            dbus_connection_close(m_conn);
            dbus_connection_unref(m_conn);
            m_conn = nullptr;
        }
    }

    // Returns the notification id the server assigned, or 0 on failure. The
    // caller shows `error()` in that case.
    std::uint32_t send(const std::string& app, const std::string& icon,
                       const std::string& summary, const std::string& body,
                       int timeoutMs = 5000) {
        m_error.clear();
        if (!ensure()) return 0;

        DBusMessage* msg =
            dbus_message_new_method_call(kService, kPath, kIface, "Notify");
        if (!msg) {
            m_error = "Out of memory";
            return 0;
        }
        DBusMessageIter it;
        dbus_message_iter_init_append(msg, &it);
        const char* appName = app.c_str();
        const char* appIcon = icon.c_str();
        const char* title = summary.c_str();
        const char* text = body.c_str();
        dbus_uint32_t replaces = 0;
        dbus_int32_t timeout = timeoutMs;
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &appName);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &replaces);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &appIcon);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &title);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &text);

        // actions: none. The shell does not advertise action support yet.
        DBusMessageIter actions;
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &actions);
        dbus_message_iter_close_container(&it, &actions);
        // hints: empty dictionary.
        DBusMessageIter hints;
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &hints);
        dbus_message_iter_close_container(&it, &hints);
        dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &timeout);

        DBusError err;
        dbus_error_init(&err);
        DBusMessage* reply =
            dbus_connection_send_with_reply_and_block(m_conn, msg, 4000, &err);
        dbus_message_unref(msg);
        if (!reply) {
            m_error = err.message ? err.message : "No notification service answered";
            dbus_error_free(&err);
            return 0;
        }
        dbus_uint32_t id = 0;
        if (!dbus_message_get_args(reply, nullptr, DBUS_TYPE_UINT32, &id,
                                   DBUS_TYPE_INVALID)) {
            m_error = "The notification service returned no id";
        }
        dbus_message_unref(reply);
        return id;
    }

    [[nodiscard]] const std::string& error() const { return m_error; }

private:
    bool ensure() {
        if (m_conn) return true;
        DBusError err;
        dbus_error_init(&err);
        m_conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
        if (!m_conn) {
            m_error = err.message ? err.message : "No session bus";
            dbus_error_free(&err);
            return false;
        }
        dbus_connection_set_exit_on_disconnect(m_conn, false);
        return true;
    }

    DBusConnection* m_conn = nullptr;
    std::string m_error;
};

std::string trim(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    // Without a Wayland session SDL should use the X11 backend, which is the
    // shell's desktop. The WM class lets the shell match the window to this
    // app's desktop entry.
    if (!std::getenv("WAYLAND_DISPLAY") && std::getenv("DISPLAY"))
        setenv("SDL_VIDEODRIVER", "x11", 0);
    setenv("SDL_APP_NAME", "notify-test", 1);

    Notifier notifier;
    std::string appName = "Notify Test";
    std::string iconName = "dialog-information";

    // A headless/scripted send: `notify-test --send title body` posts one
    // notification and exits without opening a window. Handy for testing the
    // banner from a terminal or a test script.
    if (argc >= 2 && std::string(argv[1]) == "--send") {
        const std::string title = argc >= 3 ? argv[2] : "Hello from Supernova";
        const std::string body = argc >= 4 ? argv[3] : "This is a test notification.";
        const std::uint32_t id = notifier.send(appName, iconName, title, body);
        if (!id) {
            std::fprintf(stderr, "notify-test: %s\n", notifier.error().c_str());
            return 1;
        }
        std::printf("%u\n", id);
        return 0;
    }

    App app("notify-test", "notify-test");
    auto& window = app.createWindow({.title = "Notification Tester",
                                     .width = 540,
                                     .height = 600,
                                     .minWidth = 460,
                                     .minHeight = 520});

    auto title = Label("Notification Tester").font(TextStyle::Title2).weight(FontWeight::Bold);
    auto subtitle =
        Label("Sends a real desktop notification, so it takes the same route as "
              "notify-send and lands in the shell's banner.")
            .font(TextStyle::Subheadline)
            .secondary()
            .lineLimit(3);

    auto appField = TextField("App name").text(appName).width(400);
    auto titleField = TextField("Notification title")
                          .text("Hello from Supernova")
                          .width(400);
    auto bodyField = TextField("Message")
                         .text("This is a test notification sent from the tester app.")
                         .width(400);
    auto status = Label("Ready").font(TextStyle::Footnote).secondary().lineLimit(2);

    const auto report = [&notifier, &status](const std::string& what, std::uint32_t id) {
        if (id) {
            status.setText("Sent " + what + " (id " + std::to_string(id) + ")");
        } else {
            status.setText("Could not send: " + notifier.error());
        }
    };

    const auto sendCurrent = [&]() {
        const std::string appText = trim(appField.value());
        const std::string titleText = trim(titleField.value());
        const std::string bodyText = trim(bodyField.value());
        const std::uint32_t id = notifier.send(appText.empty() ? appName : appText,
                                               iconName,
                                               titleText.empty() ? "Notification" : titleText,
                                               bodyText);
        report("notification", id);
    };

    auto send = Button("Send Notification").style(ButtonStyle::Prominent).onClick(sendCurrent);

    // Three deliveries a third of a second apart: the banner deck has to reflow
    // and stack each arrival instead of snapping all at once.
    auto stack = Button("Send Three").onClick([&] {
        const std::string appText = trim(appField.value());
        const std::string bodyText = trim(bodyField.value());
        const std::string a = appText.empty() ? appName : appText;
        const std::string b = bodyText.empty() ? std::string("A stacked test notification.")
                                               : bodyText;
        for (int i = 0; i < 3; ++i) {
            app.after(0.34 * i, [&notifier, &report, a, b, i, iconName]() {
                const std::uint32_t id =
                    notifier.send(a, iconName, "Stacked message " + std::to_string(i + 1),
                                  b + "  (" + std::to_string(i + 1) + " of 3)");
                if (i == 2) report("three notifications", id);
            });
        }
        status.setText("Sending three notifications\u2026");
    });

    // The verbose variant shows the body's ellipsis: the banner keeps a single
    // line, unlike the notification centre's full list.
    auto longOne = Button("Send Long Text").onClick([&] {
        const std::uint32_t id = notifier.send(
            trim(appField.value()).empty() ? appName : trim(appField.value()), iconName,
            "A much longer notification title that tests truncation",
            "This message is deliberately long so the banner has to decide where to "
            "put the ellipsis instead of letting the text run off the card and over "
            "the desktop.");
        report("long notification", id);
    });

    auto cancel = Button("Close").onClick([&app] { app.quit(); });

    auto actions = HStack({Element(send), Element(stack), Element(longOne), Spacer(),
                           Element(cancel)})
                       .spacing(10)
                       .padding(0, 0);

    auto form = VStack({Element(title), Element(subtitle), Element(appField),
                        Element(titleField), Element(bodyField), Element(status),
                        Element(actions)})
                    .spacing(12)
                    .padding(24)
                    .width(456)
                    .background(Material::Glass)
                    .cornerRadius(18);

    // A spacer above and below keeps the form centred in the window.
    auto page = VStack({Spacer(), Element(form), Spacer()})
                    .align(Alignment::Center)
                    .spacing(0);
    window.setContent(Element(page));

    window.onKey([&window, &app](const KeyEvent& e) {
        if (e.key == Key::Escape) {
            window.close();
            app.quit();
            return true;
        }
        return false;
    });

    return app.run();
}
