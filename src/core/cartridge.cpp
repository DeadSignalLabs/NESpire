#include "core/cartridge.h"

namespace nespire {
namespace {

// NES 2.0 ROM size: either a plain count of units, or, when the high nibble
// is 0xF, an exponent-multiplier form: 2^E * (M*2+1) bytes.
bool nes2_rom_size(uint8_t lsb, uint8_t msb_nibble, size_t unit, size_t& out) {
    if (msb_nibble == 0xF) {
        const unsigned exponent = lsb >> 2;
        const unsigned multiplier = (lsb & 3) * 2 + 1;
        if (exponent > 40) return false;
        out = (size_t(1) << exponent) * multiplier;
        return true;
    }
    out = ((size_t(msb_nibble) << 8) | lsb) * unit;
    return true;
}

size_t nes2_ram_size(uint8_t shift) { return shift ? (size_t(64) << shift) : 0; }

}  // namespace

const char* console_type_name(ConsoleType c) {
    switch (c) {
    case ConsoleType::Nes: return "NES";
    case ConsoleType::VsSystem: return "Vs. System";
    case ConsoleType::Playchoice10: return "PlayChoice-10";
    case ConsoleType::DecimalFamiclone: return "famiclone with decimal mode";
    case ConsoleType::EpsmNes: return "NES with EPSM";
    case ConsoleType::Vt01: return "VT01";
    case ConsoleType::Vt02: return "VT02";
    case ConsoleType::Vt03: return "VT03";
    case ConsoleType::Vt09: return "VT09";
    case ConsoleType::Vt32: return "VT32";
    case ConsoleType::Vt369: return "VT369";
    case ConsoleType::Um6578: return "UM6578";
    case ConsoleType::FamicomNetwork: return "Famicom Network System";
    case ConsoleType::Unknown: break;
    }
    return "unknown console";
}

bool load_cartridge(const uint8_t* data, size_t size, Cartridge& out, std::string& error) {
    if (size < 16 || data[0] != 'N' || data[1] != 'E' || data[2] != 'S' || data[3] != 0x1A) {
        error = "not an iNES or NES 2.0 image";
        return false;
    }
    const uint8_t* h = data;
    Cartridge cart;
    cart.nes2 = (h[7] & 0x0C) == 0x08;
    cart.battery = (h[6] & 0x02) != 0;
    cart.mirroring = (h[6] & 0x08) ? Mirroring::FourScreen
                   : (h[6] & 0x01) ? Mirroring::Vertical
                                   : Mirroring::Horizontal;
    const bool trainer = (h[6] & 0x04) != 0;

    size_t prg_size = 0, chr_size = 0;
    if (cart.nes2) {
        cart.mapper = uint16_t((h[6] >> 4) | (h[7] & 0xF0) | ((h[8] & 0x0F) << 8));
        cart.submapper = h[8] >> 4;
        const unsigned type = h[7] & 0x03;
        const unsigned extended = h[13] & 0x0F;
        cart.console = type < 3 ? ConsoleType(type)
                     : extended <= unsigned(ConsoleType::FamicomNetwork) ? ConsoleType(extended)
                                                                         : ConsoleType::Unknown;
        if (!nes2_rom_size(h[4], h[9] & 0x0F, 16384, prg_size) ||
            !nes2_rom_size(h[5], h[9] >> 4, 8192, chr_size)) {
            error = "bad NES 2.0 ROM size";
            return false;
        }
        cart.prg_ram_size = nes2_ram_size(h[10] & 0x0F) + nes2_ram_size(h[10] >> 4);
        cart.chr_ram_size = nes2_ram_size(h[11] & 0x0F) + nes2_ram_size(h[11] >> 4);
    } else {
        // Old dumping tools wrote junk into bytes 7-15 ("DiskDude!"); if the
        // tail isn't zero, trust only the low mapper nibble.
        const bool dirty = h[12] || h[13] || h[14] || h[15];
        cart.mapper = uint16_t((h[6] >> 4) | (dirty ? 0 : (h[7] & 0xF0)));
        prg_size = size_t(h[4]) * 16384;
        chr_size = size_t(h[5]) * 8192;
        cart.prg_ram_size = 8192;
        cart.chr_ram_size = chr_size ? 0 : 8192;
    }

    size_t offset = 16 + (trainer ? 512 : 0);
    if (prg_size == 0) {
        error = "image has no PRG ROM";
        return false;
    }
    if (offset + prg_size + chr_size > size) {
        error = "image is shorter than its header says";
        return false;
    }
    cart.prg.assign(data + offset, data + offset + prg_size);
    offset += prg_size;
    cart.chr.assign(data + offset, data + offset + chr_size);

    out = std::move(cart);
    return true;
}

}  // namespace nespire
