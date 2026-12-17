// NES colours. The PPU outputs a 6-bit colour index (plus emphasis bits);
// this turns indices into RGB by decoding the NTSC signal the PPU would
// produce, using the voltage levels measured on the NESdev wiki.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace nespire {

struct Rgb {
    uint8_t r, g, b;
};

// 64 colours, emphasis not applied.
const std::array<Rgb, 64>& ntsc_palette();

// The VT03's own 12-bit colours (its "COLCOMP" mode, $2010 bit 7): bits
// 0-3 phase, 4-7 luma, 8-11 chroma, decoded as NewRisingSun's formula in
// MAME (ppu2c0x_vt.cpp) does, wrap-around of out-of-range colours included.
const std::array<Rgb, 4096>& vt03_palette();

// A .pal file: 64 RGB triples (192 bytes). Longer files (512 colours,
// with emphasis) are accepted and only their first 64 colours used, as
// emphasis isn't applied yet. Returns false, with `error` set, if `size`
// is under 192 bytes or not a whole number of colours.
bool parse_pal(const uint8_t* data, size_t size, std::array<Rgb, 64>& out, std::string& error);

}  // namespace nespire
