#include "icon_theme.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#ifdef EXPLORER_HAVE_RSVG
#include <cairo.h>
#include <librsvg/rsvg.h>
#endif

namespace explorer {

namespace {

/// Bitmap sizes are bucketed so a resize doesn't queue a decode per pixel of drag: small icons move
/// in 16 px steps, larger ones in 32 px steps, up to 256 px (plenty for a 256 pt icon on 1x, and the
/// 128-160 pt range on a 2x display).
int bucketFor(int pixels) {
    if (pixels <= 16) return 16;
    if (pixels >= 256) return 256;
    const int step = pixels <= 64 ? 16 : 32;
    return std::min(256, ((pixels + step - 1) / step) * step);
}

std::string entryKey(const std::string& name, int pixels) { return name + '@' + std::to_string(pixels); }

bool isDir(const std::string& p) {
    struct stat st;
    return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool isFile(const std::string& p) {
    struct stat st;
    return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::vector<std::string> splitColon(const char* value) {
    std::vector<std::string> out;
    if (!value) return out;
    std::stringstream ss(value);
    std::string part;
    while (std::getline(ss, part, ':')) {
        if (!part.empty()) out.push_back(part);
    }
    return out;
}

/// Every icon root the freedesktop spec names, most specific first.
std::vector<std::string> iconRoots() {
    std::vector<std::string> roots;
    auto add = [&roots](std::string p) {
        if (p.empty() || p.back() != '/') p += '/';
        if (std::find(roots.begin(), roots.end(), p) == roots.end()) roots.push_back(std::move(p));
    };
    const char* dataHome = std::getenv("XDG_DATA_HOME");
    if (dataHome && *dataHome == '/') add(std::string(dataHome) + "/icons");
    if (const char* home = std::getenv("HOME")) add(std::string(home) + "/.local/share/icons");
    for (const auto& dir : splitColon(std::getenv("XDG_DATA_DIRS"))) add(dir + "/icons");
    add("/usr/local/share/icons");
    add("/usr/share/icons");
    if (const char* home = std::getenv("HOME")) add(std::string(home) + "/.icons");
    return roots;
}

/// Candidate file names for a requested icon, best first. Themes rename a few of the well-known ones
/// (Reversal calls its places art default-user-home, default-folder-download, ...).
std::vector<std::string> aliasesFor(const std::string& name) {
    struct Alias {
        const char* name;
        const char* candidates[5];
    };
    static const Alias kAliases[] = {
        {"user-home", {"user-home", "default-user-home", "go-home", "folder-home", nullptr}},
        {"user-desktop", {"user-desktop", "default-user-desktop", "folder-desktop", nullptr, nullptr}},
        {"user-trash", {"user-trash", "user-trash-full", "edittrash", "trash-empty", nullptr}},
        {"folder", {"folder", "default-folder", "folder_color_default", "inode-directory", nullptr}},
        {"folder-download", {"folder-download", "default-folder-download", "folder_color_default_downloads", "download", nullptr}},
        {"folder-documents", {"folder-documents", "default-folder-documents", "folder_color_default_documents", nullptr, nullptr}},
        {"folder-pictures", {"folder-pictures", "default-folder-pictures", "folder_color_default_pictures", nullptr, nullptr}},
        {"folder-music", {"folder-music", "default-folder-music", "folder_color_default_music", nullptr, nullptr}},
        {"folder-videos", {"folder-videos", "default-folder-video", "folder_color_default_videos", nullptr, nullptr}},
        {"folder-publicshare", {"folder-publicshare", "default-folder-publicshare", nullptr, nullptr, nullptr}},
        {"drive-harddisk", {"drive-harddisk", "drive-hard-drive", "drive-harddisk-system", "harddisk", nullptr}},
        {"network-workgroup", {"network-workgroup", "network-server", "folder-remote", nullptr, nullptr}},
        {"text-x-generic", {"text-x-generic", "text-plain", "text-x-generic-template", nullptr, nullptr}},
        {"image-x-generic", {"image-x-generic", "image-x-generic-template", "image", nullptr, nullptr}},
        {"video-x-generic", {"video-x-generic", "video", nullptr, nullptr, nullptr}},
        {"audio-x-generic", {"audio-x-generic", "audio", nullptr, nullptr, nullptr}},
        {"package-x-generic", {"package-x-generic", "application-x-compressed-tar", "application-x-archive", nullptr, nullptr}},
        {"application-pdf", {"application-pdf", "gnome-mime-application-pdf", nullptr, nullptr, nullptr}},
        {"application-x-executable", {"application-x-executable", "application-x-executable-script", "application-x-shellscript", nullptr, nullptr}},
        {"application-x-addon", {"application-x-addon", "application-x-extension", nullptr, nullptr, nullptr}},
        {"text-x-script", {"text-x-script", "text-x-python", "application-x-executable-script", nullptr, nullptr}},
        {"text-html", {"text-html", "gnome-mime-text-html", "text-x-html", nullptr, nullptr}},
        {"font-x-generic", {"font-x-generic", "font", nullptr, nullptr, nullptr}},
        {"x-office-document", {"x-office-document", "x-office-document-template", nullptr, nullptr, nullptr}},
        {"x-office-spreadsheet", {"x-office-spreadsheet", "x-office-spreadsheet-template", nullptr, nullptr, nullptr}},
        {"x-office-presentation", {"x-office-presentation", "x-office-presentation-template", nullptr, nullptr, nullptr}},
    };
    for (const auto& a : kAliases) {
        if (name == a.name) {
            std::vector<std::string> out;
            for (const char* c : a.candidates) {
                if (c) out.emplace_back(c);
            }
            return out;
        }
    }
    return {name};
}

/// Directories to look in, relative to a theme root. They cover the freedesktop categories a file
/// manager needs and both spellings of the MIME category (modern themes say "mimes").
const char* const kCategories[] = {"places", "mimes", "mimetypes", "apps", "devices",
                                   "categories", "status", "emblems", "preferences"};

struct IconFile {
    std::string path;
    bool svg = false;
};

bool findInTheme(const std::string& themeDir, const std::string& stem, IconFile* out) {
#ifdef EXPLORER_HAVE_RSVG
    static const char* const sizes[] = {"scalable", "48", "32", "64", "24", "22", "16", "128", "256"};
#else
    static const char* const sizes[] = {"48", "32", "64", "24", "22", "16", "128", "256", "scalable"};
#endif
    for (const char* size : sizes) {
        for (const char* cat : kCategories) {
            std::string base = themeDir + "/" + cat + "/" + size + "/" + stem;
            if (isFile(base + ".svg")) {
                *out = {base + ".svg", true};
                return true;
            }
            if (isFile(base + ".png")) {
                *out = {base + ".png", false};
                return true;
            }
        }
    }
    return false;
}

#ifdef EXPLORER_HAVE_RSVG
/// Renders an SVG into straight RGBA (cairo hands back premultiplied BGRA).
bool renderSvg(const std::string& path, int px, std::vector<std::uint8_t>* rgba) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.empty()) return false;

    GError* err = nullptr;
    RsvgHandle* handle = rsvg_handle_new_from_data(reinterpret_cast<const guint8*>(data.data()),
                                                   gsize(data.size()), &err);
    if (!handle) {
        if (err) g_error_free(err);
        return false;
    }
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    cairo_t* cr = cairo_create(surf);
    const RsvgRectangle viewport{0.0, 0.0, double(px), double(px)};
    const bool ok = rsvg_handle_render_document(handle, cr, &viewport, &err) != FALSE;
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    if (!ok) {
        if (err) g_error_free(err);
        cairo_surface_destroy(surf);
        g_object_unref(handle);
        return false;
    }
    const unsigned char* src = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    rgba->assign(static_cast<size_t>(px) * static_cast<size_t>(px) * 4u, 0);
    for (int y = 0; y < px; ++y) {
        const unsigned char* line = src + static_cast<size_t>(y) * static_cast<size_t>(stride);
        unsigned char* dst = rgba->data() + static_cast<size_t>(y) * static_cast<size_t>(px) * 4u;
        for (int x = 0; x < px; ++x) {
            const unsigned char b = line[x * 4 + 0];
            const unsigned char g = line[x * 4 + 1];
            const unsigned char r = line[x * 4 + 2];
            const unsigned char a = line[x * 4 + 3];
            if (a == 0) continue;
            dst[x * 4 + 0] = a == 255 ? r : static_cast<unsigned char>(std::min(255, int(r) * 255 / a));
            dst[x * 4 + 1] = a == 255 ? g : static_cast<unsigned char>(std::min(255, int(g) * 255 / a));
            dst[x * 4 + 2] = a == 255 ? b : static_cast<unsigned char>(std::min(255, int(b) * 255 / a));
            dst[x * 4 + 3] = a;
        }
    }
    cairo_surface_destroy(surf);
    g_object_unref(handle);
    return true;
}
#endif

}  // namespace

const std::vector<std::string>& IconTheme::standardNames() {
    static const std::vector<std::string> kNames = {
        // Places (nav pane and folder artwork).
        "user-home", "user-desktop", "user-trash", "folder", "folder-download", "folder-documents",
        "folder-pictures", "folder-music", "folder-videos", "folder-publicshare", "drive-harddisk",
        "network-workgroup",
        // File kinds.
        "image-x-generic", "video-x-generic", "audio-x-generic", "text-x-generic", "text-x-script",
        "text-html", "application-pdf", "application-x-executable", "application-x-addon",
        "package-x-generic", "font-x-generic", "x-office-document", "x-office-spreadsheet",
        "x-office-presentation",
    };
    return kNames;
}

IconTheme::IconTheme(mayo::App& app, std::string preferred, std::function<void()> onReady)
    : m_app(app), m_onReady(std::move(onReady)), m_preferred(std::move(preferred)) {
    m_dark = desiredDark();
    openTheme();
    m_thread = std::thread([this] { worker(); });
}

IconTheme::~IconTheme() {
    *m_alive = false;
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        m_queue.clear();
    }
    m_cv.notify_all();
    if (m_thread.joinable()) m_thread.join();
}

bool IconTheme::desiredDark() const { return mayo::theme().isDark(); }

void IconTheme::openTheme() {
    m_entries.clear();
    m_missing.clear();
    ++m_generation;
    m_theme.clear();
    m_dir.clear();

    std::vector<std::string> candidates;
    if (const char* env = std::getenv("EXPLORER_ICON_THEME")) {
        if (*env) candidates.emplace_back(env);
    }
    if (!m_preferred.empty()) {
        if (m_dark) candidates.push_back(m_preferred + "-dark");
        candidates.push_back(m_preferred);
    }
    for (const char* fallback : {"Papirus-Dark", "Papirus", "Adwaita", "breeze", "hicolor"}) {
        candidates.emplace_back(fallback);
    }

    const std::vector<std::string> roots = iconRoots();
    for (const auto& name : candidates) {
        for (const auto& root : roots) {
            const std::string dir = root + name;
            if (isDir(dir) && isFile(dir + "/index.theme")) {
                m_theme = name;
                m_dir = dir;
                if (const char* v = std::getenv("MAYO_VERBOSE"); v && *v && *v != '0') {
                    std::fprintf(stderr, "explorer: icons from %s (%s)\n", m_theme.c_str(), m_dir.c_str());
                }
                return;
            }
        }
    }
    if (const char* v = std::getenv("MAYO_VERBOSE"); v && *v && *v != '0') {
        std::fprintf(stderr, "explorer: no icon theme found for '%s'\n", m_preferred.c_str());
    }
}

void IconTheme::syncAppearance() {
    if (desiredDark() == m_dark) return;
    m_dark = desiredDark();
    openTheme();
    prefetchStandard();
}

std::string IconTheme::locate(const std::string& name) const {
    if (m_dir.empty()) return {};
    for (const auto& candidate : aliasesFor(name)) {
        IconFile found;
        if (findInTheme(m_dir, candidate, &found)) return found.path;
    }
    return {};
}

void IconTheme::prefetchStandard() {
    for (const auto& name : standardNames()) prefetch(name);
}

void IconTheme::prefetch(const std::string& name, int pixels) {
    if (m_dir.empty()) return;
    const int px = bucketFor(pixels);
    const std::string key = entryKey(name, px);
    auto it = m_entries.find(key);
    if (it != m_entries.end() && (it->second.image || it->second.pending || it->second.failed)) return;
    if (m_missing.count(name)) return;
    const std::string path = locate(name);
    if (path.empty()) {
        m_missing[name] = true;
        return;
    }
    Entry& entry = m_entries[key];
    entry.pending = true;
    {
        std::lock_guard lock(m_mutex);
        m_queue.push_back({key, path, path.size() > 4 && path.compare(path.size() - 4, 4, ".svg") == 0, px,
                           m_generation});
    }
    m_cv.notify_one();
}

std::shared_ptr<mayo::ImageData> IconTheme::get(const std::string& name, int pixels) {
    if (desiredDark() != m_dark) {
        m_dark = desiredDark();
        openTheme();
        prefetchStandard();
    }
    if (m_dir.empty()) return nullptr;
    const std::string key = entryKey(name, bucketFor(pixels));
    auto it = m_entries.find(key);
    if (it != m_entries.end()) {
        if (it->second.image) return it->second.image;
        if (it->second.pending || it->second.failed) return nullptr;
    }
    prefetch(name, pixels);
    it = m_entries.find(key);
    return it != m_entries.end() ? it->second.image : nullptr;
}

void IconTheme::insert(const std::string& name, std::shared_ptr<mayo::ImageData> image, int generation) {
    if (generation != m_generation) return;  // the theme changed while this was decoding
    Entry& entry = m_entries[name];
    entry.pending = false;
    entry.image = std::move(image);
    entry.failed = !entry.image;
    if (m_onReady) m_onReady();
}

void IconTheme::worker() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&] { return m_stop || !m_queue.empty(); });
            if (m_stop) return;
            job = std::move(m_queue.front());
            m_queue.pop_front();
        }
        std::shared_ptr<mayo::ImageData> image;
        if (job.svg) {
#ifdef EXPLORER_HAVE_RSVG
            std::vector<std::uint8_t> rgba;
            if (renderSvg(job.path, job.pixels, &rgba)) {
                image = mayo::ImageData::fromPixels(job.pixels, job.pixels, rgba);
            }
#endif
        }
        if (!image) image = mayo::ImageData::load(job.path, job.pixels);
        m_app.post([this, alive = m_alive, name = std::move(job.name), generation = job.generation,
                    image = std::move(image)] {
            if (*alive) insert(name, image, generation);
        });
    }
}

}  // namespace explorer
