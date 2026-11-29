// Icons straight out of the desktop icon theme (Reversal by default).
//
// Reversal ships SVG art only, so icons are rasterised once on a worker thread with librsvg (when the
// build has it) or decoded from PNG sizes in other themes. Views ask for an icon while drawing; a miss
// schedules the work and asks for another frame when the picture lands, so drawing never blocks.
#pragma once

#include <mayonnaise/mayonnaise.hpp>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace explorer {

class IconTheme {
public:
    /// `preferred` is a theme name such as "Reversal"; `onReady` runs on the UI thread whenever new art
    /// becomes available (repaint the views). "Dark" variants (Reversal-dark) are used automatically.
    IconTheme(mayo::App& app, std::string preferred, std::function<void()> onReady);
    ~IconTheme();
    IconTheme(const IconTheme&) = delete;
    IconTheme& operator=(const IconTheme&) = delete;

    [[nodiscard]] const std::string& theme() const { return m_theme; }
    [[nodiscard]] const std::string& directory() const { return m_dir; }

    /// Icon `name` (a freedesktop icon name) rasterised for about `pixels` device pixels, so SVG art
    /// stays crisp at any view size or display scale. nullptr until it has been decoded.
    [[nodiscard]] std::shared_ptr<mayo::ImageData> get(const std::string& name, int pixels = 48);
    /// Schedules the load without waiting for it (startup, nav pane).
    void prefetch(const std::string& name, int pixels = 48);
    /// Re-resolves the theme when the appearance changed (light/dark variants differ).
    void syncAppearance();
    /// Rasterises the names the app uses up front.
    void prefetchStandard();

    static const std::vector<std::string>& standardNames();
    /// Path of `name` in the current theme, or "" when the theme does not ship it.
    [[nodiscard]] std::string locate(const std::string& name) const;

private:
    struct Entry {
        std::shared_ptr<mayo::ImageData> image;
        bool pending = false;
        bool failed = false;
    };
    struct Job {
        std::string name;
        std::string path;
        bool svg = false;
        int pixels = 48;
        int generation = 0;
    };

    void worker();
    void insert(const std::string& name, std::shared_ptr<mayo::ImageData> image, int generation);
    void openTheme();
    [[nodiscard]] bool desiredDark() const;

    mayo::App& m_app;
    std::function<void()> m_onReady;
    std::string m_preferred;
    std::string m_theme;
    std::string m_dir;
    bool m_dark = false;
    int m_generation = 0;
    std::unordered_map<std::string, Entry> m_entries;  // UI thread only, keyed "name@pixels"
    std::unordered_map<std::string, bool> m_missing;   // names this theme does not ship

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Job> m_queue;
    bool m_stop = false;
    std::thread m_thread;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
};

}  // namespace explorer
