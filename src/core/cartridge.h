// Cartridge image loading: iNES and NES 2.0 headers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nespire {

enum class Mirroring { Horizontal, Vertical, FourScreen };

struct Cartridge {
    bool nes2 = false;
    uint16_t mapper = 0;
    uint8_t submapper = 0;
    Mirroring mirroring = Mirroring::Horizontal;
    bool battery = false;
    std::vector<uint8_t> prg;      // PRG ROM
    std::vector<uint8_t> chr;      // CHR ROM; empty means the board has CHR RAM
    size_t prg_ram_size = 0;       // volatile + battery-backed PRG RAM
    size_t chr_ram_size = 0;
};

// Parse a ROM image. On failure returns false and sets `error`.
bool load_cartridge(const uint8_t* data, size_t size, Cartridge& out, std::string& error);

}  // namespace nespire
