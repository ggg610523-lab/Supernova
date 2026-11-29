// Windows 11 File Explorer surface colours, light and dark.
//
// The desktop theme's generic surfaces are close but not Explorer's, so the file manager paints its
// panes, rows and text with this palette instead. Everything follows the live appearance, so switching
// the desktop between light and dark picks the matching column.
#pragma once

#include <mayonnaise/mayonnaise.hpp>

namespace explorer {

struct Palette {
    mayo::Color window;         ///< main background, file list and tab strip's active tab
    mayo::Color navPane;        ///< navigation pane
    mayo::Color toolbar;        ///< command bar / toolbar strip
    mayo::Color text;           ///< primary text
    mayo::Color secondaryText;  ///< dates, types, sizes, inactive tabs
    mayo::Color selection;      ///< selected rows and items
    mayo::Color border;         ///< separators and outlines
    mayo::Color hover;          ///< hovered rows, tabs and buttons
};

/// Colours for the appearance currently in effect (follows the desktop's light/dark setting).
[[nodiscard]] const Palette& palette();

}  // namespace explorer
