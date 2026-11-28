// NES colours. The PPU outputs a 6-bit colour index (plus emphasis bits);
// this turns indices into RGB by decoding the NTSC signal the PPU would
// produce, using the voltage levels measured on the NESdev wiki.
#pragma once

#include <array>
#include <cstdint>

namespace nespire {

struct Rgb {
    uint8_t r, g, b;
};

// 64 colours, emphasis not applied.
const std::array<Rgb, 64>& ntsc_palette();

}  // namespace nespire
