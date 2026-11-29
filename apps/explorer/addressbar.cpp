#include "addressbar.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

#include "file_model.hpp"
#include "palette.hpp"

using namespace mayo;

namespace explorer {

namespace {

Font barFont() { return theme().font(TextStyle::Body); }

std::string expandPath(std::string path) {
    while (!path.empty() && (path.back() == ' ' || path.back() == '\n' || path.back() == '\r')) path.pop_back();
    while (!path.empty() && path.front() == ' ') path.erase(0, 1);
    if (path.rfind("file://", 0) == 0) path = path.substr(7);
    if (!path.empty() && path[0] == '~') path = finder::homeDirectory() + path.substr(1);
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}

std::string prettyPath(const std::string& path) {
    const std::string home = finder::homeDirectory();
    if (!home.empty() && path == home) return "Home";
    if (!home.empty() && path.rfind(home + "/", 0) == 0) return "~" + path.substr(home.size());
    return path;
}

std::string segmentTitle(const std::string& path) {
    if (path == "/") return "/";
    if (path == finder::homeDirectory()) return "Home";
    return finder::displayName(path);
}

}  // namespace

// --- AddressField -----------------------------------------------------------------------------------

AddressField::AddressField() : TextFieldView("Type a path") { setStyle(TextFieldStyle::Rounded); }

void AddressField::begin() {
    m_done = false;
    setHidden(false);
}

bool AddressField::onKeyDown(const KeyEvent& e) {
    if (e.key == Key::Escape) {
        finish(false);
        return true;
    }
    if (e.key == Key::Enter) {
        finish(true);
        return true;
    }
    return TextFieldView::onKeyDown(e);
}

void AddressField::onFocusChanged(bool focused) {
    TextFieldView::onFocusChanged(focused);
    if (!focused) finish(false);
}

void AddressField::finish(bool commit) {
    if (m_done) return;
    m_done = true;
    setHidden(true);
    auto end = onEnd;
    onEnd = nullptr;
    if (end) end(commit);
}

// --- AddressBarView ---------------------------------------------------------------------------------

AddressBarView::AddressBarView() = default;

void AddressBarView::setPath(const std::string& path) {
    if (path == m_path) return;
    m_path = path;
    if (!m_editing) invalidate();
}

void AddressBarView::draw(Painter& p) {
    const Theme& t = theme();
    const auto& c = t.colors;
    const Rect r = contentRect();
    const Rect field{r.x, r.center().y - 15, r.width, 30};
    p.fillRoundedRect(field, 7, c.fill, c.controlBorder.multipliedAlpha(0.6f), 0.5f);

    if (m_editing) {
        paintChildren(p);
        return;
    }

    const Font font = barFont();
    const float pad = 7;
    const float chevronW = 14;
    float x = field.x + 6;
    const float limit = field.right() - 6;

    // Build the segment list with measured widths, collapsing from the left when it does not fit.
    std::vector<Segment> full;
    {
        std::vector<std::string> parts;
        std::string cur = m_path;
        while (!cur.empty()) {
            parts.push_back(cur);
            const std::string parent = finder::parentPath(cur);
            if (parent == cur) break;
            cur = parent;
        }
        std::reverse(parts.begin(), parts.end());
        for (const auto& part : parts) full.push_back({part, segmentTitle(part)});
    }
    std::vector<float> widths(full.size(), 0);
    for (size_t i = 0; i < full.size(); ++i) {
        widths[i] = p.measureText(full[i].title, font) + pad * 2;
    }
    float total = 16;
    for (float w : widths) total += w + chevronW;

    std::vector<Segment> shown = full;
    std::vector<float> shownWidths = widths;
    bool ellipsis = false;
    while (shown.size() > 2 && total > limit - x) {
        // Drop the segment just after the root; the ellipsis stands in for everything dropped.
        shown.erase(shown.begin() + 1);
        shownWidths.erase(shownWidths.begin() + 1);
        ellipsis = true;
        total = 16;
        for (float w : shownWidths) total += w + chevronW;
    }

    m_laidOut.clear();
    m_rects.clear();
    int index = 0;
    for (size_t i = 0; i < shown.size(); ++i) {
        if (ellipsis && i == 1) {
            Rect pill{x, field.y + 2, 22, field.height - 4};
            if (m_hover == index) p.fillRoundedRect(pill, 4, palette().hover);
            p.drawText("…", pill, font, palette().secondaryText, TextAlign::Center);
            m_laidOut.push_back({"", "…"});
            m_rects.push_back(pill);
            x += 22 + chevronW;
            ++index;
        }
        const Segment& seg = shown[i];
        Rect pill{x, field.y + 2, std::min(shownWidths[i], limit - x), field.height - 4};
        if (pill.width <= 24) break;
        if (m_hover == index) p.fillRoundedRect(pill, 4, palette().hover);
        p.pushClip(pill);
        p.drawText(seg.title, pill, font,
                   i == 0 && shown.size() > 1 ? palette().secondaryText : palette().text);
        p.popClip();
        m_laidOut.push_back(seg);
        m_rects.push_back(pill);
        x = pill.right() + 2;
        if (i + 1 < shown.size()) {
            p.drawIcon(Icon::ChevronRight, {x, field.center().y - 5, 10, 10}, palette().secondaryText, 1.4f);
            x += chevronW;
        }
        ++index;
    }
    paintChildren(p);
}

void AddressBarView::arrangeContent(const Rect& content) {
    if (!m_field) return;
    if (m_editing) {
        m_field->measure({std::max(0.0f, content.width - 8), 26});
        m_field->arrange({content.x + 4, content.center().y - 13, std::max(0.0f, content.width - 8), 26});
    }
}

void AddressBarView::beginEdit() {
    if (m_editing) return;
    m_editing = true;
    if (!m_field) {
        m_field = std::make_shared<AddressField>();
        addChild(m_field);
        m_field->setOnSubmit([this](const std::string&) {
            if (m_field) m_field->finish(true);
        });
    }
    m_field->onEnd = [this](bool commit) { endEdit(commit); };
    m_field->begin();
    m_field->setText(prettyPath(m_path));
    invalidateLayout();
    if (auto* h = host()) h->setFocus(m_field.get(), true);
    m_field->selectAll();
}

void AddressBarView::endEdit(bool commit) {
    if (!m_editing) return;
    m_editing = false;
    std::string text = m_field ? m_field->text() : std::string();
    if (m_field) {
        m_field->setHidden(true);
        m_field->setText("");
    }
    invalidateLayout();
    if (commit) {
        text = expandPath(std::move(text));
        if (!text.empty() && onNavigate) onNavigate(text);
    }
    if (onEditFinished) onEditFinished();
}

bool AddressBarView::onPointerDown(const PointerEvent& e) {
    if (m_editing || e.button != MouseButton::Left) return false;
    for (size_t i = 0; i < m_rects.size(); ++i) {
        if (!m_rects[i].contains(e.position)) continue;
        if (!m_laidOut[i].path.empty() && onNavigate) onNavigate(m_laidOut[i].path);
        return true;
    }
    if (contentRect().contains(e.position)) {
        beginEdit();
        return true;
    }
    return false;
}

void AddressBarView::onPointerMove(const PointerEvent& e) {
    int hovered = -1;
    for (size_t i = 0; i < m_rects.size(); ++i) {
        if (m_rects[i].contains(e.position)) {
            hovered = static_cast<int>(i);
            break;
        }
    }
    if (hovered != m_hover) {
        m_hover = hovered;
        setCursor(hovered >= 0 ? std::optional<CursorShape>(CursorShape::PointingHand) : std::nullopt);
        invalidate();
    }
}

void AddressBarView::onPointerLeave() {
    if (m_hover == -1) return;
    m_hover = -1;
    invalidate();
}

}  // namespace explorer
