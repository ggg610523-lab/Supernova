#include "palette.hpp"

using namespace mayo;

namespace explorer {

const Palette& palette() {
    static const Palette light{
        Color::hex(0xFFFFFF),  // window
        Color::hex(0xF3F3F3),  // nav pane
        Color::hex(0xF3F3F3),  // toolbar
        Color::hex(0x1A1A1A),  // text
        Color::hex(0x606060),  // secondary text
        Color::hex(0xDCEBFA),  // selection
        Color::hex(0xE5E5E5),  // border
        Color::hex(0xF0F0F0),  // hover
    };
    static const Palette dark{
        Color::hex(0x202020),  // window
        Color::hex(0x202020),  // nav pane
        Color::hex(0x2D2D2D),  // toolbar
        Color::hex(0xFFFFFF),  // text
        Color::hex(0xC5C5C5),  // secondary text
        Color::hex(0x394B59),  // selection
        Color::hex(0x3D3D3D),  // border
        Color::hex(0x2C2C2C),  // hover
    };
    return theme().isDark() ? dark : light;
}

}  // namespace explorer
