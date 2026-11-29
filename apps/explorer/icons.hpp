// File and place artwork: icons from the desktop icon theme (Reversal by default), with painted
// fallbacks for themes that ship nothing for a name, plus picture thumbnails.
#pragma once

#include <mayonnaise/mayonnaise.hpp>

#include <string>

#include "file_icons.hpp"
#include "file_model.hpp"
#include "icon_theme.hpp"

namespace explorer {

/// The theme the views draw with (set once at startup, cleared on exit).
void setIconTheme(IconTheme* theme);
[[nodiscard]] IconTheme* activeIconTheme();

/// Artwork for the navigation pane only (the Windows 11 icon theme); file types keep the main theme.
void setPlaceIconTheme(IconTheme* theme);
[[nodiscard]] IconTheme* activePlaceIconTheme();

/// Freedesktop icon name for a file or folder ("folder", "image-x-generic", ...).
std::string iconNameFor(const finder::FileEntry& e);

/// Draws `e` into `r` from the icon theme, or its picture thumbnail. False when neither exists, so the
/// caller can fall back to Finder's painted artwork.
bool drawThemedEntry(mayo::Painter& p, const mayo::Rect& r, const finder::FileEntry& e,
                     const finder::Preview* preview, bool dimmed);

/// Draws a navigation-pane icon (theme art, else the built-in glyph).
void drawPlaceIcon(mayo::Painter& p, const mayo::Rect& r, const std::string& themeName, mayo::Icon fallback,
                   const mayo::Color& tint);

}  // namespace explorer
