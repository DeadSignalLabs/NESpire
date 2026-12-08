// Checks iNES / NES 2.0 header parsing on synthetic images. Exit 0 when
// every check passes.
//
//   cartridge_test
//
// Console types: iNES 1.0 is always NES; NES 2.0 types 0-2 come from byte
// 7, type 3 from byte 13 (the V.R. Technology VT chips among them), and an
// extended type past the known list is Unknown. Also mapper 256 (OneBus),
// which needs the NES 2.0 mapper high nibble.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "core/cartridge.h"

using namespace nespire;

namespace {

int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

// A 32 KB PRG, CHR RAM image with header bytes 6-15 given.
bool load(uint8_t b6, uint8_t b7, uint8_t b8, uint8_t b13, Cartridge& cart) {
    std::vector<uint8_t> rom(16 + 32 * 1024, 0);
    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = 2;
    rom[6] = b6;
    rom[7] = b7;
    rom[8] = b8;
    rom[13] = b13;
    std::string error;
    if (!load_cartridge(rom.data(), rom.size(), cart, error)) {
        std::printf("FAIL load: %s\n", error.c_str());
        ++failures;
        return false;
    }
    return true;
}

void console_types() {
    Cartridge c;
    // iNES 1.0: the Vs. bit is not read, and byte 13 is ignored.
    if (load(0x00, 0x01, 0, 0x07, c)) CHECK(c.console == ConsoleType::Nes);
    // NES 2.0, types from byte 7.
    if (load(0x00, 0x08, 0, 0x07, c)) CHECK(c.console == ConsoleType::Nes);
    if (load(0x00, 0x09, 0, 0x00, c)) CHECK(c.console == ConsoleType::VsSystem);
    if (load(0x00, 0x0A, 0, 0x00, c)) CHECK(c.console == ConsoleType::Playchoice10);
    // NES 2.0 extended type, byte 13 low nibble (high nibble ignored).
    if (load(0x00, 0x0B, 0, 0x07, c)) {
        CHECK(c.console == ConsoleType::Vt03);
        CHECK(is_vt(c.console));
    }
    if (load(0x00, 0x0B, 0, 0xF6, c)) CHECK(c.console == ConsoleType::Vt02);
    if (load(0x00, 0x0B, 0, 0x05, c)) CHECK(is_vt(c.console));
    if (load(0x00, 0x0B, 0, 0x0A, c)) CHECK(c.console == ConsoleType::Vt369);
    if (load(0x00, 0x0B, 0, 0x0B, c)) {
        CHECK(c.console == ConsoleType::Um6578);
        CHECK(!is_vt(c.console));
    }
    if (load(0x00, 0x0B, 0, 0x04, c)) CHECK(!is_vt(c.console));
    if (load(0x00, 0x0B, 0, 0x0E, c)) CHECK(c.console == ConsoleType::Unknown);
}

void onebus() {
    // Mapper 256 = $100: low nibbles 0, high nibble 1 in byte 8; submapper 1.
    Cartridge c;
    if (load(0x00, 0x0B, 0x11, 0x07, c)) {
        CHECK(c.mapper == 256);
        CHECK(c.submapper == 1);
        CHECK(c.console == ConsoleType::Vt03);
    }
}

}  // namespace

int main() {
    console_types();
    onebus();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("cartridge_test: all checks passed\n");
    return 0;
}
