// Cartridge image loading: iNES and NES 2.0 headers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nespire {

enum class Mirroring { Horizontal, Vertical, FourScreen };

// The console an image is for: NES 2.0 byte 7 bits 0-1, or, when those are
// 3, the extended console type in byte 13 (values as the NES 2.0 spec
// numbers them). iNES 1.0 images are always Nes. Only Nes and the V.R.
// Technology NES-on-a-chip consoles (VT01-VT369) matter to the core so far.
enum class ConsoleType : uint8_t {
    Nes = 0,
    VsSystem = 1,
    Playchoice10 = 2,
    DecimalFamiclone = 3,   // famiclone CPU with decimal mode
    EpsmNes = 4,            // NES with EPSM module or plug-through cartridge
    Vt01 = 5,               // VT01 with red/cyan STN palette
    Vt02 = 6,
    Vt03 = 7,
    Vt09 = 8,
    Vt32 = 9,
    Vt369 = 10,
    Um6578 = 11,
    FamicomNetwork = 12,
    Unknown = 0xFF,         // an extended type this list doesn't name
};

// True for the V.R. Technology consoles (VT01 to VT369).
inline bool is_vt(ConsoleType c) { return c >= ConsoleType::Vt01 && c <= ConsoleType::Vt369; }
const char* console_type_name(ConsoleType c);

struct Cartridge {
    bool nes2 = false;
    uint16_t mapper = 0;
    uint8_t submapper = 0;
    ConsoleType console = ConsoleType::Nes;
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
