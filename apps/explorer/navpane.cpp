#include "navpane.hpp"

#include <algorithm>
#include <cmath>

#include "icons.hpp"
#include "palette.hpp"

using namespace mayo;

namespace explorer {

namespace {
constexpr float kRowHeight = 34;
constexpr float kHeaderHeight = 30;
constexpr float kGap = 6;
constexpr float kInset = 8;
}  // namespace

NavPaneView::NavPaneView(IconTheme& icons) : m_icons(icons) {
    m_physics.setBouncesWhenFitting(false, true);
}

void NavPaneView::setItems(std::vector<NavEntry> items) {
    m_items = std::move(items);
    m_hover = -1;
    invalidateLayout();
}

void NavPaneView::setSelection(const std::string& path) {
    if (path == m_selection) return;
    m_selection = path;
    invalidate();
}

float NavPaneView::contentHeight() const {
    float h = 0;
    for (const auto& item : m_items) {
        if (item.header) h += kHeaderHeight + (item.divider ? kGap : 0);
        else h += kRowHeight;
    }
    return h + 12;
}

Rect NavPaneView::rowRect(int index) const {
    float y = listTop() - m_scroll;
    for (int i = 0; i < static_cast<int>(m_items.size()); ++i) {
        const auto& item = m_items[static_cast<size_t>(i)];
        if (item.divider) y += kGap;
        const float h = item.header ? kHeaderHeight : kRowHeight;
        if (i == index) return {frame().x + kInset, y, frame().width - kInset * 2, h};
        y += h;
    }
    return {};
}

int NavPaneView::rowAt(Point p) const {
    for (int i = 0; i < static_cast<int>(m_items.size()); ++i) {
        if (m_items[static_cast<size_t>(i)].header) continue;
        if (rowRect(i).contains(p)) return i;
    }
    return -1;
}

void NavPaneView::clampScroll() {
    const float visible = std::max(0.0f, frame().bottom() - listTop());
    m_physics.setLimits({0, std::max(0.0f, contentHeight() - visible)}, {frame().width, visible});
    m_scroll = m_physics.offset().y;
}

void NavPaneView::stepScroll() {
    if (!m_physics.isAnimating()) return;
    if (m_physics.step(now())) requestAnimationFrame();
    else if (auto* h = host(); h && m_physics.deadline() >= 0) h->scheduleFrame(m_physics.deadline());
    m_scroll = m_physics.offset().y;
}

void NavPaneView::draw(Painter& p) {
    stepScroll();
    clampScroll();
    const Theme& t = theme();
    const auto& c = t.colors;
    const Font font = t.font(TextStyle::Body);
    const Font headerFont = t.font(TextStyle::Subheadline).withWeight(FontWeight::Semibold);
    const auto& pal = palette();

    // Dark mode keeps Explorer's charcoal pane; light mode leaves the page background showing, as it
    // did before the palette, so the sidebar isn't tinted grey there.
    if (t.isDark()) p.fillRect(frame(), pal.navPane);
    p.pushClip({frame().x, listTop(), frame().width, std::max(0.0f, frame().bottom() - listTop())});
    for (int i = 0; i < static_cast<int>(m_items.size()); ++i) {
        const NavEntry& item = m_items[static_cast<size_t>(i)];
        const Rect row = rowRect(i);
        if (row.bottom() < listTop() || row.y > frame().bottom()) continue;
        if (item.header) {
            p.drawText(item.title, {row.x + 10, row.y + 8, row.width - 12, row.height - 8}, headerFont,
                       pal.secondaryText);
            continue;
        }
        const bool selected = !m_selection.empty() && item.path == m_selection;
        const bool dropping = !item.path.empty() && dropHighlight && dropHighlight() == item.path;
        if (dropping) {
            p.fillRoundedRect(row, t.metrics.rowRadius * 0.6f, c.accent.withAlpha(t.isDark() ? 0.26f : 0.13f),
                              c.accent, 1.2f);
        } else if (selected) {
            p.fillRoundedRect(row, t.metrics.rowRadius * 0.6f, pal.selection);
            p.fillRoundedRect({row.x + 1, row.center().y - 8, 3, 16}, 1.5f, c.accent);
        } else if (i == m_hover) {
            p.fillRoundedRect(row, t.metrics.rowRadius * 0.6f, pal.hover);
        }
        const Color text = pal.text;
        const Rect iconRect{row.x + 14, row.center().y - 9, 18, 18};
        drawPlaceIcon(p, iconRect, item.icon, item.glyph, selected ? c.accent : c.secondaryLabel);
        p.pushClip({iconRect.right() + 10, row.y, std::max(0.0f, row.right() - iconRect.right() - 16), row.height});
        p.drawText(item.title, {iconRect.right() + 10, row.y, row.width, row.height}, font, text);
        p.popClip();
    }
    p.popClip();
}

std::string NavPaneView::dropFolderAt(Point p) {
    const int i = rowAt(p);
    if (i < 0) return {};
    return m_items[static_cast<size_t>(i)].path;
}

bool NavPaneView::onPointerDown(const PointerEvent& e) {
    if (e.button != MouseButton::Left) return false;
    m_pressed = rowAt(e.position);
    if (m_pressed < 0) return false;
    const NavEntry& item = m_items[static_cast<size_t>(m_pressed)];
    setSelection(item.path);
    if (onSelect) onSelect(item.path);
    invalidate();
    return true;
}

void NavPaneView::onPointerMove(const PointerEvent& e) {
    const int hovered = rowAt(e.position);
    if (hovered != m_hover) {
        m_hover = hovered;
        invalidate();
    }
}

void NavPaneView::onPointerLeave() {
    m_hover = -1;
    invalidate();
}

bool NavPaneView::onScroll(const ScrollEvent& e) {
    clampScroll();
    if (!m_physics.handle(e, now())) return false;
    m_scroll = m_physics.offset().y;
    if (m_physics.isAnimating()) requestAnimationFrame();
    if (auto* h = host(); h && m_physics.deadline() >= 0) h->scheduleFrame(m_physics.deadline());
    invalidate();
    return true;
}

}  // namespace explorer
