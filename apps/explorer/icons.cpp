#include "icons.hpp"

#include <algorithm>
#include <cmath>

using namespace mayo;

namespace explorer {

namespace {

IconTheme* g_theme = nullptr;
IconTheme* g_placeTheme = nullptr;

/// A picture thumbnail with a thin frame, the way Explorer shows image files.
void drawThumbnail(Painter& p, const Rect& r, const ImageData& img, float opacity) {
    const float iw = static_cast<float>(std::max(1, img.width()));
    const float ih = static_cast<float>(std::max(1, img.height()));
    const float box = std::min(r.width, r.height);
    const float k = std::min(box / iw, box / ih);
    const Rect pic{r.center().x - iw * k * 0.5f, r.center().y - ih * k * 0.5f, iw * k, ih * k};
    const bool dark = theme().isDark();
    p.pushOpacity(opacity);
    p.fillRoundedRect(pic.outset(1), 3, dark ? Color::white(0.16f) : Color::black(0.14f));
    p.drawImage(pic, img, 2);
    p.strokeRoundedRect(pic, 2, dark ? Color::white(0.2f) : Color::black(0.12f), 0.5f);
    p.popOpacity();
}

/// Folder artwork for themes that don't supply a folder icon (Windows gold, tab plus body).
void drawFolderFallback(Painter& p, const Rect& r, float opacity) {
    const float s = std::min(r.width, r.height);
    const Rect sq{r.center().x - s * 0.5f, r.center().y - s * 0.5f, s, s};
    const float radius = std::max(1.0f, s * 0.07f);
    p.pushOpacity(opacity);
    const Rect tab{sq.x + s * 0.06f, sq.y + s * 0.16f, s * 0.44f, s * 0.26f};
    p.fillRoundedRect(tab, CornerRadii{radius, radius, 0, 0}, Color::hex(0xE7A93B));
    const Rect body{sq.x + s * 0.03f, sq.y + s * 0.26f, s * 0.94f, s * 0.56f};
    p.fillVerticalGradient(body, radius, Color::hex(0xFFD45E), Color::hex(0xF2B43C));
    p.strokeRoundedRect(body, radius, Color::black(0.12f), 0.5f);
    p.popOpacity();
}

/// Page with a folded corner and a coloured band carrying the extension.
void drawPageFallback(Painter& p, const Rect& r, const finder::FileEntry& e, float opacity) {
    const float s = std::min(r.width, r.height);
    const Rect sq{r.center().x - s * 0.5f, r.center().y - s * 0.5f, s, s};
    const float h = s * 0.9f;
    const float w = h * 0.78f;
    const Rect page{sq.center().x - w * 0.5f, sq.center().y - h * 0.5f, w, h};
    const float fold = w * 0.28f;
    const float radius = std::max(1.0f, w * 0.06f);
    const bool dark = theme().isDark();
    const Color paper = dark ? Color::hex(0x4A4A4E) : Color::white();
    p.pushOpacity(opacity);
    p.fillRoundedRect({page.x, page.y, page.width - fold, page.height}, CornerRadii{radius, 0, 0, radius}, paper);
    p.fillRoundedRect({page.right() - fold, page.y + fold, fold, page.height - fold},
                      CornerRadii{0, 0, radius, 0}, paper);
    p.fillTriangle({page.right() - fold, page.y}, {page.right(), page.y + fold}, {page.right() - fold, page.y + fold},
                   dark ? Color::hex(0x353538) : Color::hex(0xD8D8DE));
    if (!e.ext.empty() && s >= 18) {
        const Color tint = theme().colors.accent;
        const Rect band{page.x, page.bottom() - h * 0.2f, page.width, h * 0.2f};
        p.fillRoundedRect(band, CornerRadii{0, 0, radius, radius}, tint.multipliedAlpha(0.9f));
        if (s >= 32) {
            std::string label = e.ext.substr(0, 3);
            std::transform(label.begin(), label.end(), label.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            Font f{h * 0.12f, FontWeight::Bold, h * 0.14f};
            p.drawText(label, band, f, Color::white(0.95f), TextAlign::Center);
        }
    } else {
        const Color rule = dark ? Color::white(0.35f) : Color::black(0.18f);
        const float lineH = std::max(1.0f, h * 0.05f);
        for (int i = 0; i < 3 && w >= 16; ++i) {
            const float len = w * (i == 2 ? 0.38f : 0.52f);
            p.fillRoundedRect({page.x + w * 0.18f, page.y + h * (0.36f + 0.14f * static_cast<float>(i)), len, lineH},
                              lineH * 0.5f, rule);
        }
    }
    p.popOpacity();
}

}  // namespace

void setIconTheme(IconTheme* theme) { g_theme = theme; }

IconTheme* activeIconTheme() { return g_theme; }

void setPlaceIconTheme(IconTheme* theme) { g_placeTheme = theme; }

IconTheme* activePlaceIconTheme() { return g_placeTheme; }

std::string iconNameFor(const finder::FileEntry& e) {
    if (e.isDir) return "folder";
    switch (e.kind) {
        case finder::FileKind::Image: return "image-x-generic";
        case finder::FileKind::Video: return "video-x-generic";
        case finder::FileKind::Audio: return "audio-x-generic";
        case finder::FileKind::Pdf: return "application-pdf";
        case finder::FileKind::Text: return "text-x-generic";
        case finder::FileKind::Code: return "text-x-script";
        case finder::FileKind::Archive: return "package-x-generic";
        case finder::FileKind::Executable: return "application-x-executable";
        case finder::FileKind::Document: return "x-office-document";
        case finder::FileKind::Spreadsheet: return "x-office-spreadsheet";
        case finder::FileKind::Presentation: return "x-office-presentation";
        case finder::FileKind::DiskImage: return "application-x-addon";
        case finder::FileKind::Font: return "font-x-generic";
        case finder::FileKind::Web: return "text-html";
        default: return "text-x-generic";
    }
}

bool drawThemedEntry(Painter& p, const Rect& r, const finder::FileEntry& e, const finder::Preview* preview,
                     bool dimmed) {
    const float opacity = dimmed ? 0.45f : 1.0f;
    if (!e.isDir && preview && preview->image && preview->image->width() > 0) {
        drawThumbnail(p, r, *preview->image, opacity);
        return true;
    }
    if (g_theme) {
        const int px = static_cast<int>(std::lround(std::max(r.width, r.height) * p.scale()));
        if (auto image = g_theme->get(iconNameFor(e), px)) {
            p.pushOpacity(opacity);
            p.drawImage(r, *image);
            p.popOpacity();
            return true;
        }
    }
    if (e.isDir) {
        drawFolderFallback(p, r, opacity);
        return true;
    }
    if (e.kind == finder::FileKind::Executable || !e.ext.empty()) {
        drawPageFallback(p, r, e, opacity);
        return true;
    }
    return false;
}

void drawPlaceIcon(Painter& p, const Rect& r, const std::string& themeName, Icon fallback, const Color& tint) {
    if (!themeName.empty()) {
        const int px = static_cast<int>(std::lround(std::max(r.width, r.height) * p.scale()));
        if (g_placeTheme) {
            if (auto image = g_placeTheme->get(themeName, px)) {
                p.drawImage(r, *image);
                return;
            }
        }
        if (g_theme) {
            if (auto image = g_theme->get(themeName, px)) {
                p.drawImage(r, *image);
                return;
            }
        }
    }
    p.drawIcon(fallback, r, tint, 1.1f);
}

}  // namespace explorer
