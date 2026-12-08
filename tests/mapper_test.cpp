// Checks mapper boards that no ROM in tests/run_test_roms.sh covers, on
// small synthetic ROMs built here. Exit 0 when every check passes.
//
//   mapper_test
//
// AxROM (mapper 7): 32 KB PRG banking and its wrap, the one-screen
// nametable page, open bus below $8000, CHR RAM, bus conflicts only on
// NES 2.0 submapper 2 (AMROM), and a save-state round trip.
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "core/cartridge.h"
#include "core/mapper.h"
#include "core/state.h"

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

// An AxROM image: `kb` KB of PRG, CHR RAM. Every byte of 32 KB bank b is
// $A0 | b except the last ($FFFF), which is $00, so a write there sees a
// bus conflict clear every bit.
std::unique_ptr<Mapper> make_axrom(unsigned kb, bool nes2, unsigned submapper) {
    std::vector<uint8_t> rom(16 + size_t(kb) * 1024, 0);
    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = uint8_t(kb / 16);   // PRG in 16 KB units
    rom[5] = 0;                  // CHR RAM
    rom[6] = 0x70;               // mapper 7, low nibble
    rom[7] = nes2 ? 0x08 : 0x00;
    if (nes2) rom[8] = uint8_t(submapper << 4);
    for (size_t b = 0; b < kb / 32; ++b)
        for (size_t i = 0; i < 0x8000; ++i)
            rom[16 + b * 0x8000 + i] = i == 0x7FFF ? 0x00 : uint8_t(0xA0 | b);

    Cartridge cart;
    std::string error;
    if (!load_cartridge(rom.data(), rom.size(), cart, error)) {
        std::printf("FAIL load: %s\n", error.c_str());
        ++failures;
        return nullptr;
    }
    CHECK(cart.mapper == 7);
    auto m = create_mapper(cart, error);
    if (!m) {
        std::printf("FAIL create: %s\n", error.c_str());
        ++failures;
    }
    return m;
}

bool one_screen(Mapper& m, unsigned page) {
    for (unsigned q = 0; q < 4; ++q)
        if (m.nt_page(q) != page) return false;
    return true;
}

void axrom() {
    // AOROM, iNES 1.0: 256 KB, eight banks, no bus conflicts.
    auto m = make_axrom(256, false, 0);
    if (!m) return;
    CHECK(m->cpu_read(0x8000, 0) == 0xA0);
    CHECK(one_screen(*m, 0));
    m->cpu_write(0x8000, 0x05);
    CHECK(m->cpu_read(0x8000, 0) == 0xA5);
    CHECK(m->cpu_read(0xFFFE, 0) == 0xA5);
    m->cpu_write(0xC000, 0x13);   // bank 3, page 1
    CHECK(m->cpu_read(0x9000, 0) == 0xA3);
    CHECK(one_screen(*m, 1));
    m->cpu_write(0x8000, 0x0F);   // bank 15 wraps to 7
    CHECK(m->cpu_read(0x8000, 0) == 0xA7);
    CHECK(one_screen(*m, 0));
    m->cpu_write(0xFFFF, 0x12);   // the ROM's $00 there doesn't AND it
    CHECK(m->cpu_read(0x8000, 0) == 0xA2);
    CHECK(one_screen(*m, 1));
    CHECK(m->cpu_read(0x6000, 0x55) == 0x55);
    m->chr_write(0x1234, 0x77);
    CHECK(m->chr_read(0x1234) == 0x77);

    // Save state: bank 2, page 1, CHR RAM; change all three, load it back.
    std::vector<uint8_t> saved;
    State save = State::saver(saved);
    m->serialize(save);
    m->cpu_write(0x8000, 0x04);
    m->chr_write(0x1234, 0x00);
    State load = State::loader(saved.data(), saved.size());
    m->serialize(load);
    CHECK(load.ok());
    CHECK(m->cpu_read(0x8000, 0) == 0xA2);
    CHECK(one_screen(*m, 1));
    CHECK(m->chr_read(0x1234) == 0x77);

    // AMROM, NES 2.0 submapper 2: the write is ANDed with the ROM byte.
    auto am = make_axrom(128, true, 2);
    if (!am) return;
    am->cpu_write(0x8000, 0x02);   // $02 & $A0 = 0
    CHECK(am->cpu_read(0x8000, 0) == 0xA0);
    am->cpu_write(0x8000, 0x23);   // $23 & $A0 = $20: bank 0, page 0
    CHECK(am->cpu_read(0x8000, 0) == 0xA0);
    CHECK(one_screen(*am, 0));
    am->cpu_write(0xFFFF, 0x13);   // $13 & $00
    CHECK(am->cpu_read(0x8000, 0) == 0xA0);

    // ANROM, NES 2.0 submapper 1: no bus conflicts.
    auto an = make_axrom(128, true, 1);
    if (!an) return;
    an->cpu_write(0x8000, 0x02);
    CHECK(an->cpu_read(0x8000, 0) == 0xA2);
}

}  // namespace

int main() {
    axrom();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all mapper checks pass\n");
    return 0;
}
