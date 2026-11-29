// Explorer's navigation pane: flat rows with icon-theme artwork, section headers, a rounded selection
// highlight and its own wheel/scroll physics. Unlike mayo::Sidebar it is not a glass panel, matching
// Windows 11's file manager.
#pragma once

#include <mayonnaise/mayonnaise.hpp>

#include <functional>
#include <string>
#include <vector>

#include "browser.hpp"
#include "icon_theme.hpp"

namespace explorer {

struct NavEntry {
    std::string path;                 ///< empty for a header
    std::string title;
    std::string icon;                 ///< freedesktop icon name in the theme
    mayo::Icon glyph = mayo::Icon::None;  ///< fallback when the theme has no art
    bool header = false;
    bool divider = false;             ///< extra gap above, for "This PC"
};

class NavPaneView : public mayo::Widget, public finder::DropTarget {
public:
    explicit NavPaneView(IconTheme& icons);

    void setItems(std::vector<NavEntry> items);
    void setSelection(const std::string& path);
    [[nodiscard]] const std::string& selection() const { return m_selection; }
    std::function<void(const std::string& path)> onSelect;
    /// Path highlighted while a drag hovers it (the browser's dropHover).
    std::function<std::string()> dropHighlight;
    std::string dropFolderAt(mayo::Point p) override;

    mayo::Size measureContent(mayo::Size available) override { return available; }
    [[nodiscard]] bool expandsContent(mayo::Axis /*axis*/) const override { return true; }
    [[nodiscard]] bool isInteractive() const override { return true; }
    void draw(mayo::Painter& painter) override;
    bool onPointerDown(const mayo::PointerEvent& e) override;
    void onPointerMove(const mayo::PointerEvent& e) override;
    void onPointerLeave() override;
    bool onScroll(const mayo::ScrollEvent& e) override;

private:
    [[nodiscard]] float listTop() const { return frame().y + 8; }
    [[nodiscard]] float contentHeight() const;
    [[nodiscard]] mayo::Rect rowRect(int index) const;
    [[nodiscard]] int rowAt(mayo::Point p) const;
    void clampScroll();
    void stepScroll();

    IconTheme& m_icons;
    std::vector<NavEntry> m_items;
    std::string m_selection;
    int m_hover = -1;
    int m_pressed = -1;
    float m_scroll = 0;
    mayo::ScrollPhysics m_physics;
};

}  // namespace explorer
