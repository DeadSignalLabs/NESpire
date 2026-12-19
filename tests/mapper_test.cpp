// Checks mapper boards that no ROM in tests/run_test_roms.sh covers, on
// small synthetic ROMs built here. Exit 0 when every check passes.
//
//   mapper_test
//
// AxROM (mapper 7): 32 KB PRG banking and its wrap, the one-screen
// nametable page, open bus below $8000, CHR RAM, bus conflicts only on
// NES 2.0 submapper 2 (AMROM), and a save-state round trip.
//
// OneBus (mapper 256, VT02/VT03): PRG banking through $4107-$410B and the
// MMC3-style $8000 registers, CHR banking through $2012-$2017 and $201A,
// mirroring, the line IRQ on A12 and on HSYNC, register readback, a save
// state, the $2010 video modes' pattern addressing, and the console sending
// $2010-$201F (and mirrors) to the board.
//
// MMC2 (mapper 9) and MMC4 (mapper 10): PRG banking and the fixed banks,
// the four CHR registers chosen by the two latches, which PPU reads flip
// each latch (MMC2's latch 0 only at $0FD8/$0FE8, MMC4's on the whole row),
// the trigger read and chr_physical() still on the old bank until the next
// PPU access, mirroring, MMC4's PRG RAM, and a save state.
//
// MMC5 (mapper 5): the four PRG modes with RAM/ROM windows and ignored
// bank bits, the PRG RAM chip layouts and write protect, CHR modes and the
// sprite/background register sets, ExRAM's CPU modes, nametable mapping
// and fill, the multiplier, the IRQ status read and a save state. Its
// sound: a pulse's length and envelope on the 7424-cycle clock, $5015, the
// PCM DAC in write and read mode and its IRQ on $00. Then on
// the console, a program that turns on extended attributes, a left split
// and a scanline IRQ: the frame log shows each tile's CHR bank and palette
// and the split's own fine Y, and the framebuffer where the IRQ handler
// switched on emphasis.
//
// A cartridge slot on a VT console (MMC3, NES 2.0 console type VT03): the
// $2010 registers held by the board, and 16-colour tiles of 32 bytes with
// tile number bit 7 lost, through the MMC3's CHR banks.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "core/apu.h"
#include "core/cartridge.h"
#include "core/console.h"
#include "core/frame_log.h"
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

// A 256 KB OneBus image (NES 2.0, VT03). Every byte is the number of its
// 1 KB page, so a read names the page it came from. The last bank holds
// `code` at $E000 and the reset vector pointing there.
std::vector<uint8_t> onebus_image(const std::vector<uint8_t>& code) {
    const size_t size = 256 * 1024;
    std::vector<uint8_t> rom(16 + size, 0);
    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = 16;     // PRG in 16 KB units
    rom[7] = 0x0B;   // NES 2.0, extended console type
    rom[8] = 0x01;   // mapper 256
    rom[13] = 0x07;  // VT03
    for (size_t i = 0; i < size; ++i) rom[16 + i] = uint8_t(i >> 10);
    uint8_t* last = &rom[16 + size - 0x2000];
    for (size_t i = 0; i < code.size(); ++i) last[i] = code[i];
    last[0x1FFC] = 0x00;
    last[0x1FFD] = 0xE0;
    return rom;
}

std::unique_ptr<Mapper> make_onebus(const std::vector<uint8_t>& code = {}) {
    const std::vector<uint8_t> rom = onebus_image(code);
    Cartridge cart;
    std::string error;
    if (!load_cartridge(rom.data(), rom.size(), cart, error)) {
        std::printf("FAIL load: %s\n", error.c_str());
        ++failures;
        return nullptr;
    }
    auto m = create_mapper(cart, error);
    if (!m) {
        std::printf("FAIL create: %s\n", error.c_str());
        ++failures;
    }
    return m;
}

// One A12 rise after it has been low long enough for the filter.
void a12_rise(Mapper& m, uint64_t& dot) {
    m.ppu_address(0x0000, dot);
    dot += 20;
    m.ppu_address(0x1000, dot);
    dot += 20;
}

void onebus() {
    auto m = make_onebus();
    if (!m) return;
    CHECK(m->has_vt_registers());

    // Power-on: $4107=0, $4108=1, $C000 and $E000 the last two banks.
    CHECK(m->cpu_read(0x8100, 0) == 0);
    CHECK(m->cpu_read(0xA100, 0) == 8);
    CHECK(m->cpu_read(0xC100, 0) == 240);
    CHECK(m->cpu_read(0xE100, 0) == 248);
    CHECK(m->cpu_read(0x4108, 0) == 1);
    CHECK(m->cpu_read(0x4109, 0) == 2);
    CHECK(m->cpu_read(0x410C, 0x5A) == 0x5A);   // past the registers: open bus

    m->cpu_write(0x4107, 5);
    CHECK(m->cpu_read(0x8000, 0) == 40);

    // MMC3 registers: select R6 with the PRG swap, then bank 3.
    m->cpu_write(0x8000, 0x46);
    m->cpu_write(0x8001, 3);
    CHECK(m->cpu_read(0x4105, 0) == 0x46);
    CHECK(m->cpu_read(0x8000, 0) == 240);   // fixed second-last
    CHECK(m->cpu_read(0xC000, 0) == 24);
    // $410B bit 6: $4109 banks $8000 even with the swap.
    m->cpu_write(0x410B, 0x40);
    CHECK(m->cpu_read(0x8000, 0) == 16);    // $4109 = 2
    m->cpu_write(0x410B, 0x00);
    m->cpu_write(0x8000, 0x00);

    // $410B mode 3: three bank bits from the register, the rest from $410A.
    m->cpu_write(0x410B, 0x03);
    m->cpu_write(0x410A, 0x10);
    CHECK(m->cpu_read(0xA000, 0) == 136);   // $10 | (1 & 7) = bank 17
    CHECK(m->cpu_read(0xE100, 0) == 184);   // $10 | 7 = bank 23
    m->cpu_write(0x410B, 0x00);
    m->cpu_write(0x410A, 0x00);

    // CHR: $2016 is a 2 KB bank at $0000, $2012 1 KB at $1000.
    m->vt_write(0x2016, 4);
    m->vt_write(0x2012, 9);
    CHECK(m->chr_read(0x0000) == 4);
    CHECK(m->chr_read(0x0400) == 5);
    CHECK(m->chr_read(0x1000) == 9);
    CHECK(m->vt_read(0x2016, 0) == 4);
    // Through the MMC3 registers with the CHR swap: R0 lands at $1000.
    m->cpu_write(0x8000, 0x80);
    m->cpu_write(0x8001, 10);
    CHECK(m->vt_read(0x2016, 0) == 10);
    CHECK(m->chr_read(0x1000) == 10);
    CHECK(m->chr_read(0x1400) == 11);
    CHECK(m->chr_read(0x0000) == 9);
    // $201A mode 2: its top two bits replace VA17-VA16.
    m->vt_write(0x201A, 0x82);
    CHECK(m->chr_read(0x1000) == 0x8A);
    m->vt_write(0x201A, 0x00);
    CHECK(m->vt_read(0x201C, 0x33) == 0x33);   // light gun: open bus

    // Mirroring: $4106 bit 0 and $A000.
    m->cpu_write(0x4106, 0);
    CHECK(m->nt_page(1) == 1 && m->nt_page(2) == 0);   // vertical
    m->cpu_write(0xA000, 1);
    CHECK(m->nt_page(1) == 0 && m->nt_page(2) == 1);   // horizontal
    CHECK(m->cpu_read(0x4106, 0) == 1);

    // IRQ on A12: reload value 2, so the third rise reaches 0.
    uint64_t dot = 0;
    m->cpu_write(0x4101, 2);
    m->cpu_write(0x4102, 0);
    m->cpu_write(0x4104, 0);
    a12_rise(*m, dot);
    a12_rise(*m, dot);
    CHECK(!m->irq());
    a12_rise(*m, dot);
    CHECK(m->irq());
    m->cpu_write(0xE000, 0);   // MMC3-style disable acknowledges
    CHECK(!m->irq());
    // HSYNC clock ($410B bit 7): A12 rises no longer count.
    m->cpu_write(0x410B, 0x80);
    m->cpu_write(0xC001, 0);
    m->cpu_write(0xE001, 0);
    for (int i = 0; i < 5; ++i) a12_rise(*m, dot);
    CHECK(!m->irq());
    m->hblank();
    m->hblank();
    CHECK(!m->irq());
    m->hblank();
    CHECK(m->irq());
    m->cpu_write(0x4103, 0);
    CHECK(!m->irq());

    // Save state round trip.
    m->cpu_write(0x4107, 7);
    std::vector<uint8_t> saved;
    State save = State::saver(saved);
    m->serialize(save);
    m->cpu_write(0x4107, 1);
    m->vt_write(0x2012, 0);
    State load = State::loader(saved.data(), saved.size());
    m->serialize(load);
    CHECK(load.ok());
    CHECK(m->cpu_read(0x8000, 0) == 56);
    CHECK(m->vt_read(0x2012, 0) == 9);

    // Submapper 3 (Hummer): $2012-$2017 reach the registers in another
    // order; the MMC3 path is unchanged.
    std::vector<uint8_t> rom = onebus_image({});
    rom[8] = 0x31;
    Cartridge hummer_cart;
    std::string hummer_error;
    CHECK(load_cartridge(rom.data(), rom.size(), hummer_cart, hummer_error));
    auto h = create_mapper(hummer_cart, hummer_error);
    CHECK(h != nullptr);
    if (h) {
        h->vt_write(0x2016, 4);              // the register plain $2012 is
        CHECK(h->chr_read(0x1000) == 4);     // slot 4: 1 KB bank from it
        h->vt_write(0x2013, 12);             // plain $2016: 2 KB at $0000
        CHECK(h->chr_read(0x0400) == 13);
        CHECK(h->vt_read(0x2013, 0) == 12);
        h->cpu_write(0x8000, 0x01);          // R1: plain $2017, here $2012
        h->cpu_write(0x8001, 20);
        CHECK(h->chr_read(0x0800) == 20);
        CHECK(h->vt_read(0x2012, 0) == 20);
    }

    // Other scrambled-register submappers aren't supported.
    rom[8] = 0x11;
    Cartridge cart;
    std::string error;
    CHECK(load_cartridge(rom.data(), rom.size(), cart, error));
    CHECK(!create_mapper(cart, error));
}

// VT pattern addressing ($2010): 16-colour rows take 32 bytes, extended
// sprites put OAM attribute bits into the address.
void onebus_video_modes() {
    auto m = make_onebus();
    if (!m) return;
    m->vt_write(0x2012, 4);                                // 1 KB at $1000: page 4
    CHECK(m->vt_pattern_read(0x1200, false, false, 0) == 4);
    m->vt_write(0x2010, 0x02);                             // 16-colour background
    CHECK(m->vt_pattern_read(0x1200, false, false, 0) == 9);   // $1200 -> $2400
    CHECK(m->vt_pattern_read(0x1200, false, true, 0) == 9);    // planes 2-3: $2410
    CHECK(m->vt_pattern_read(0x1200, true, false, 0) == 4);    // sprites unaffected
    m->vt_write(0x2010, 0x08);                             // extended sprites
    // VA17-VA10 (4) << 13 | EVA (5) << 10 | $200 = $9600: page 37.
    CHECK(m->vt_pattern_read(0x1200, true, false, 5) == 37);
    CHECK(m->vt_pattern_read(0x1200, false, false, 5) == 4);   // background unaffected
}

void onebus_console() {
    // LDA #$07, STA $2036 ($2016 through a $20 mirror), LDA #$80,
    // STA $3FF0 ($2010's last mirror), STA $2008 (nothing there), JMP *.
    const std::vector<uint8_t> code = {0xA9, 0x07, 0x8D, 0x36, 0x20, 0xA9, 0x80, 0x8D,
                                       0xF0, 0x3F, 0x8D, 0x08, 0x20, 0x4C, 0x0D, 0xE0};
    const std::vector<uint8_t> rom = onebus_image(code);
    Cartridge cart;
    std::string error;
    Console console;
    if (!load_cartridge(rom.data(), rom.size(), cart, error) || !console.load(cart, error)) {
        std::printf("FAIL console load: %s\n", error.c_str());
        ++failures;
        return;
    }
    console.run_frame();
    CHECK(console.mapper()->vt_read(0x2016, 0) == 7);
    CHECK(console.mapper()->vt_read(0x2010, 0) == 0x80);
    CHECK(console.mapper()->vt_read(0x2018, 0) == 0);
}

// An MMC3 image, 32 KB PRG and 8 KB CHR, for a VT03 console's slot when
// `vt` (else a plain NES). CHR byte i is i >> 4 (the 16-byte row it is
// in), with bit 7 set in the $1000 half.
std::unique_ptr<Mapper> make_slot_mmc3(bool vt) {
    std::vector<uint8_t> rom(16 + 32 * 1024 + 8 * 1024, 0);
    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = 2;                    // PRG in 16 KB units
    rom[5] = 1;                    // CHR in 8 KB units
    rom[6] = 0x40;                 // mapper 4
    rom[7] = vt ? 0x0B : 0x08;     // NES 2.0; extended console type
    if (vt) rom[13] = 0x07;        // VT03
    uint8_t* chr = &rom[16 + 32 * 1024];
    for (unsigned i = 0; i < 8 * 1024; ++i) chr[i] = uint8_t((i >> 4) | (i & 0x1000 ? 0x80 : 0));
    Cartridge cart;
    std::string error;
    if (!load_cartridge(rom.data(), rom.size(), cart, error)) {
        std::printf("FAIL load: %s\n", error.c_str());
        ++failures;
        return nullptr;
    }
    auto m = create_mapper(cart, error);
    if (!m) {
        std::printf("FAIL create: %s\n", error.c_str());
        ++failures;
        return nullptr;
    }
    // CHR banks R0-R5 as the identity: 2 KB pages 0 and 2, 1 KB pages 4-7.
    const uint8_t banks[6] = {0, 2, 4, 5, 6, 7};
    for (uint8_t r = 0; r < 6; ++r) {
        m->cpu_write(0x8000, r);
        m->cpu_write(0x8001, banks[r]);
    }
    return m;
}

void vt_slot() {
    auto nes = make_slot_mmc3(false);
    if (nes) CHECK(!nes->has_vt_registers());
    auto m = make_slot_mmc3(true);
    if (!m) return;
    CHECK(m->has_vt_registers());
    // 4-colour: as on an NES. Tile $12 row 3 is $0123.
    CHECK(m->vt_pattern_read(0x0123, false, false, 0) == 0x12);
    m->vt_write(0x2010, 0x82);                             // COLCOMP, 16-colour background
    CHECK(m->vt_read(0x2010, 0) == 0x82);
    CHECK(m->vt_pattern_read(0x0123, false, false, 0) == 0x24);    // $0243
    CHECK(m->vt_pattern_read(0x0123, false, true, 0) == 0x25);     // planes 2-3: $0253
    CHECK(m->vt_pattern_read(0x0323, false, false, 0) == 0x24);    // tile $32 is tile $12
    CHECK(m->vt_pattern_read(0x0923, false, false, 0) == 0xA4);    // tile $92: $0A43
    CHECK(m->vt_pattern_read(0x1123, false, false, 0) == 0xA4);    // $1243: the table bit stays
    CHECK(m->vt_pattern_read(0x0123, true, false, 0) == 0x12);     // sprites unaffected
    m->vt_write(0x2010, 0x84);                             // 16-colour sprites
    CHECK(m->vt_pattern_read(0x1123, true, true, 0) == 0xA5);      // $1253
    CHECK(m->vt_pattern_read(0x0123, false, false, 0) == 0x12);    // background unaffected
    // Through the MMC3's banks: R0 = page 2 puts $0800-$0FFF of CHR at $0000.
    m->cpu_write(0x8000, 0);
    m->cpu_write(0x8001, 2);
    m->vt_write(0x2010, 0x02);
    CHECK(m->vt_pattern_read(0x0123, false, false, 0) == 0xA4);    // $0A43
}

// An MMC2 or MMC4 image: 128 KB PRG, 128 KB CHR. Every byte of PRG bank b
// (8 KB for MMC2, 16 KB for MMC4) is $80 | b; every byte of 4 KB CHR bank
// c is c.
std::unique_ptr<Mapper> make_mmc2(bool mmc4) {
    const size_t prg = 128 * 1024, chr = 128 * 1024;
    std::vector<uint8_t> rom(16 + prg + chr, 0);
    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = uint8_t(prg / 0x4000);
    rom[5] = uint8_t(chr / 0x2000);
    rom[6] = mmc4 ? 0xA0 : 0x90;   // mapper 10 or 9, low nibble; vertical
    const size_t bank = mmc4 ? 0x4000 : 0x2000;
    for (size_t i = 0; i < prg; ++i) rom[16 + i] = uint8_t(0x80 | (i / bank));
    for (size_t i = 0; i < chr; ++i) rom[16 + prg + i] = uint8_t(i / 0x1000);

    Cartridge cart;
    std::string error;
    if (!load_cartridge(rom.data(), rom.size(), cart, error)) {
        std::printf("FAIL load: %s\n", error.c_str());
        ++failures;
        return nullptr;
    }
    CHECK(cart.mapper == (mmc4 ? 10u : 9u));
    auto m = create_mapper(cart, error);
    if (!m) {
        std::printf("FAIL create: %s\n", error.c_str());
        ++failures;
    }
    return m;
}

// A PPU read as the PPU makes it: the address on the bus, then the data.
uint8_t ppu_read(Mapper& m, uint16_t addr) {
    m.ppu_address(addr, 0);
    return m.chr_read(addr);
}

void mmc2() {
    auto m = make_mmc2(false);
    if (!m) return;
    // 16 banks of 8 KB: $8000 switchable, $A000-$FFFF the last three.
    CHECK(m->cpu_read(0x8000, 0) == 0x80);
    CHECK(m->cpu_read(0xA000, 0) == 0x8D);
    CHECK(m->cpu_read(0xC000, 0) == 0x8E);
    CHECK(m->cpu_read(0xFFFF, 0) == 0x8F);
    m->cpu_write(0xA000, 0x05);
    CHECK(m->cpu_read(0x9FFF, 0) == 0x85);
    CHECK(m->cpu_read(0xA000, 0) == 0x8D);
    m->cpu_write(0xAFFF, 0x13);   // bits 0-3 only
    CHECK(m->cpu_read(0x8000, 0) == 0x83);
    CHECK(m->cpu_read(0x6000, 0x55) == 0x55);   // no PRG RAM

    // CHR: $FD/$FE banks for each half. Both latches start at $FE.
    m->cpu_write(0xB000, 0x01);   // $0000, $FD
    m->cpu_write(0xC000, 0x02);   // $0000, $FE
    m->cpu_write(0xD000, 0x03);   // $1000, $FD
    m->cpu_write(0xE000, 0x24);   // $1000, $FE; bits 0-4 only
    CHECK(ppu_read(*m, 0x0000) == 0x02);
    CHECK(ppu_read(*m, 0x1000) == 0x04);

    // $0FD8 flips latch 0 to $FD, but that read is still from the old bank,
    // and so is chr_physical() until the next access.
    CHECK(ppu_read(*m, 0x0FD8) == 0x02);
    CHECK(m->chr_physical(0x0FD0) == 0x2FD0);
    CHECK(ppu_read(*m, 0x0000) == 0x01);
    CHECK(m->chr_physical(0x0FD0) == 0x1FD0);
    CHECK(ppu_read(*m, 0x1000) == 0x04);   // latch 1 untouched
    // Only $0FD8/$0FE8 exactly on MMC2's latch 0.
    ppu_read(*m, 0x0FE9);
    CHECK(ppu_read(*m, 0x0000) == 0x01);
    ppu_read(*m, 0x0FE8);
    CHECK(ppu_read(*m, 0x0000) == 0x02);
    // Latch 1 takes the whole row, $1FD8-$1FDF; the low plane doesn't.
    ppu_read(*m, 0x1FD0);
    CHECK(ppu_read(*m, 0x1000) == 0x04);
    ppu_read(*m, 0x1FDF);
    CHECK(ppu_read(*m, 0x1000) == 0x03);
    CHECK(ppu_read(*m, 0x0000) == 0x02);   // latch 0 untouched
    ppu_read(*m, 0x1FEA);
    CHECK(ppu_read(*m, 0x1000) == 0x04);
    // An address alone (a $2006 write) doesn't flip a latch.
    m->ppu_address(0x1FD8, 0);
    CHECK(ppu_read(*m, 0x1000) == 0x04);

    // Mirroring: bit 0 of $F000.
    m->cpu_write(0xF000, 0x01);
    CHECK(m->nt_page(0) == 0 && m->nt_page(1) == 0 && m->nt_page(2) == 1);
    m->cpu_write(0xF000, 0x00);
    CHECK(m->nt_page(0) == 0 && m->nt_page(1) == 1 && m->nt_page(2) == 0);

    // Save state, with a latch change pending: it survives the round trip.
    ppu_read(*m, 0x0FD8);
    std::vector<uint8_t> saved;
    State save = State::saver(saved);
    m->serialize(save);
    m->cpu_write(0xA000, 0x00);
    m->cpu_write(0xF000, 0x01);
    ppu_read(*m, 0x0FE8);
    ppu_read(*m, 0x0000);
    State load = State::loader(saved.data(), saved.size());
    m->serialize(load);
    CHECK(load.ok());
    CHECK(m->cpu_read(0x8000, 0) == 0x83);
    CHECK(m->nt_page(1) == 1);
    CHECK(m->chr_physical(0x0000) == 0x2000);
    CHECK(ppu_read(*m, 0x0000) == 0x01);
}

void mmc4() {
    auto m = make_mmc2(true);
    if (!m) return;
    // 8 banks of 16 KB: $8000 switchable, $C000 the last.
    CHECK(m->cpu_read(0x8000, 0) == 0x80);
    CHECK(m->cpu_read(0xC000, 0) == 0x87);
    m->cpu_write(0xA000, 0x03);
    CHECK(m->cpu_read(0xBFFF, 0) == 0x83);
    CHECK(m->cpu_read(0xFFFF, 0) == 0x87);
    m->cpu_write(0xA000, 0x0A);   // wraps to 2
    CHECK(m->cpu_read(0x8000, 0) == 0x82);

    // 8 KB PRG RAM at $6000.
    m->cpu_write(0x6123, 0x5A);
    CHECK(m->cpu_read(0x6123, 0) == 0x5A);
    CHECK(m->prg_ram().size() == 8192);

    // Latch 0 takes the row too on MMC4.
    m->cpu_write(0xB000, 0x05);
    m->cpu_write(0xC000, 0x06);
    CHECK(ppu_read(*m, 0x0000) == 0x06);
    ppu_read(*m, 0x0FDC);
    CHECK(ppu_read(*m, 0x0000) == 0x05);
    ppu_read(*m, 0x0FEF);
    CHECK(ppu_read(*m, 0x0000) == 0x06);
}

// An MMC5 image: `prg_kb` KB of PRG where every byte of 8 KB bank b is b,
// except that `code` sits at the start of the last bank ($E000 at power-on)
// with the vectors after it; 128 KB of CHR where every byte of 4 KB bank c
// is c. NES 2.0 when `ram_kb` is given, else iNES 1.0.
std::vector<uint8_t> mmc5_image(unsigned prg_kb, const std::vector<uint8_t>& code = {},
                                int ram_kb = -1) {
    const size_t prg = size_t(prg_kb) * 1024, chr = 128 * 1024;
    std::vector<uint8_t> rom(16 + prg + chr, 0);
    rom[0] = 'N'; rom[1] = 'E'; rom[2] = 'S'; rom[3] = 0x1A;
    rom[4] = uint8_t(prg / 0x4000);
    rom[5] = uint8_t(chr / 0x2000);
    rom[6] = 0x50;   // mapper 5
    if (ram_kb >= 0) {
        rom[7] = 0x08;
        unsigned shift = 0;   // NES 2.0 RAM size: 64 << shift bytes
        while (ram_kb && (64u << shift) < unsigned(ram_kb) * 1024) ++shift;
        rom[10] = uint8_t(ram_kb ? shift : 0);
    }
    for (size_t i = 0; i < prg; ++i) rom[16 + i] = uint8_t(i / 0x2000);
    for (size_t i = 0; i < chr; ++i) rom[16 + prg + i] = uint8_t(i / 0x1000);
    if (!code.empty()) {
        uint8_t* last = &rom[16 + prg - 0x2000];
        for (size_t i = 0; i < code.size(); ++i) last[i] = code[i];
    }
    return rom;
}

std::unique_ptr<Mapper> make_mmc5(unsigned prg_kb, int ram_kb = -1) {
    const std::vector<uint8_t> rom = mmc5_image(prg_kb, {}, ram_kb);
    Cartridge cart;
    std::string error;
    if (!load_cartridge(rom.data(), rom.size(), cart, error)) {
        std::printf("FAIL load: %s\n", error.c_str());
        ++failures;
        return nullptr;
    }
    CHECK(cart.mapper == 5);
    auto m = create_mapper(cart, error);
    if (!m) {
        std::printf("FAIL create: %s\n", error.c_str());
        ++failures;
    }
    return m;
}

void mmc5() {
    auto m = make_mmc5(256);   // 32 banks of 8 KB; iNES 1.0, so 64 KB RAM
    if (!m) return;
    CHECK(m->prg_ram().size() == 64 * 1024);
    // Power-on: mode 3, $5117 = $FF (the last bank) at $E000.
    CHECK(m->cpu_read(0xE000, 0) == 31);
    // Mode 3: four 8 KB windows; bit 7 picks ROM.
    m->cpu_write(0x5114, 0x83);
    m->cpu_write(0x5115, 0x84);
    m->cpu_write(0x5116, 0x85);
    m->cpu_write(0x5117, 0x06);   // always ROM, bit 7 or not
    CHECK(m->cpu_read(0x8000, 0) == 3);
    CHECK(m->cpu_read(0xA000, 0) == 4);
    CHECK(m->cpu_read(0xC000, 0) == 5);
    CHECK(m->cpu_read(0xE000, 0) == 6);
    // Mode 2: 16 KB at $8000 ($5115, bit 0 ignored), 8 KB at $C000, $E000.
    m->cpu_write(0x5100, 2);
    CHECK(m->cpu_read(0x8000, 0) == 4 && m->cpu_read(0xA000, 0) == 5);
    CHECK(m->cpu_read(0xC000, 0) == 5 && m->cpu_read(0xE000, 0) == 6);
    // Mode 1: 16 KB at $8000 and $C000 ($5117 bit 0 ignored).
    m->cpu_write(0x5100, 1);
    CHECK(m->cpu_read(0xC000, 0) == 6 && m->cpu_read(0xE000, 0) == 7);
    // Mode 0: 32 KB from $5117, bits 0-1 ignored.
    m->cpu_write(0x5100, 0);
    m->cpu_write(0x5117, 0x0B);
    CHECK(m->cpu_read(0x8000, 0) == 8 && m->cpu_read(0xE000, 0) == 11);

    // PRG RAM: locked until $5102 = 2 and $5103 = 1.
    m->cpu_write(0x5113, 0x02);
    m->cpu_write(0x6000, 0x11);
    CHECK(m->cpu_read(0x6000, 0) == 0x00);
    m->cpu_write(0x5102, 2);
    m->cpu_write(0x5103, 1);
    m->cpu_write(0x6000, 0x11);
    CHECK(m->cpu_read(0x6000, 0) == 0x11);
    CHECK(m->prg_ram()[2 * 0x2000] == 0x11);
    // RAM in a ROM window (mode 3, bit 7 clear), written through $8000.
    m->cpu_write(0x5100, 3);
    m->cpu_write(0x5114, 0x02);
    CHECK(m->cpu_read(0x8000, 0) == 0x11);
    m->cpu_write(0x8001, 0x22);
    CHECK(m->cpu_read(0x6001, 0) == 0x22);
    m->cpu_write(0x5102, 0);   // locked again
    m->cpu_write(0x8001, 0x33);
    CHECK(m->cpu_read(0x6001, 0) == 0x22);

    // 8 KB of RAM (EKROM): banks 4-7 are the missing second chip.
    auto ek = make_mmc5(128, 8);
    if (ek) {
        CHECK(ek->prg_ram().size() == 8192);
        ek->cpu_write(0x5102, 2);
        ek->cpu_write(0x5103, 1);
        ek->cpu_write(0x5113, 3);
        ek->cpu_write(0x6000, 0x44);
        ek->cpu_write(0x5113, 0);
        CHECK(ek->cpu_read(0x6000, 0) == 0x44);
        ek->cpu_write(0x5113, 4);
        CHECK(ek->cpu_read(0x6000, 0x99) == 0x99);
    }
    // 16 KB (ETROM): two 8 KB chips, bit 2 picks.
    auto et = make_mmc5(128, 16);
    if (et) {
        et->cpu_write(0x5102, 2);
        et->cpu_write(0x5103, 1);
        et->cpu_write(0x5113, 5);
        et->cpu_write(0x6000, 0x55);
        CHECK(et->prg_ram()[0x2000] == 0x55);
    }

    // Multiplier.
    m->cpu_write(0x5205, 200);
    m->cpu_write(0x5206, 123);
    CHECK(m->cpu_read(0x5205, 0) == uint8_t(24600) && m->cpu_read(0x5206, 0) == (24600 >> 8));

    // ExRAM: mode 2 reads and writes, mode 3 only reads, modes 0-1 are
    // open bus and (out of frame) drop writes.
    m->cpu_write(0x5104, 2);
    m->cpu_write(0x5C10, 0x66);
    CHECK(m->cpu_read(0x5C10, 0) == 0x66);
    m->cpu_write(0x5104, 3);
    m->cpu_write(0x5C10, 0x77);
    CHECK(m->cpu_read(0x5C10, 0) == 0x66);
    m->cpu_write(0x5104, 0);
    CHECK(m->cpu_read(0x5C10, 0x12) == 0x12);
    m->cpu_write(0x5C10, 0x77);
    m->cpu_write(0x5104, 2);
    CHECK(m->cpu_read(0x5C10, 0) == 0x66);

    // Nametables: $5105 = CIRAM 0, CIRAM 1, ExRAM, fill.
    m->cpu_write(0x5105, 0xE4);
    CHECK(m->nt_page(0) == 0 && m->nt_page(1) == 1);
    CHECK(m->nt_page(2) >= Mapper::kBoardNametable && m->nt_page(3) >= Mapper::kBoardNametable);
    m->cpu_write(0x5104, 0);
    CHECK(m->nt_read(0x2810, 0xAB) == 0x66);   // ExRAM
    CHECK(m->nt_read(0x2010, 0xAB) == 0xAB);   // CIRAM passes through
    m->nt_write(0x2811, 0x88);
    CHECK(m->nt_peek(0x2811) == 0x88);
    m->cpu_write(0x5104, 2);                   // ExRAM as CPU RAM: reads as 0
    CHECK(m->nt_read(0x2810, 0) == 0x00);
    m->cpu_write(0x5106, 0x42);
    m->cpu_write(0x5107, 0x02);
    CHECK(m->nt_read(0x2C00, 0) == 0x42);
    CHECK(m->nt_read(0x2FC0, 0) == 0xAA);       // palette 2 in every quadrant

    // CHR (outside rendering): 1 KB mode, set A with 8x8 sprites.
    for (unsigned i = 0; i < 12; ++i) m->cpu_write(uint16_t(0x5120 + i), uint8_t(4 * (i + 1)));
    m->cpu_write(0x5101, 3);
    CHECK(m->chr_physical(0x0000) == 4 * 0x400);
    CHECK(m->chr_physical(0x1C05) == 32 * 0x400 + 5);
    // 8x16 sprites with rendering on: out of frame, the set last written
    // (B, $512B last): $512B covers $0C00 and $1C00.
    m->ppu_register_write(0x2000, 0x20);
    m->ppu_register_write(0x2001, 0x18);
    CHECK(m->chr_physical(0x1C05) == 48 * 0x400 + 5);
    CHECK(m->chr_physical(0x0405) == 40 * 0x400 + 5);
    m->cpu_write(0x5127, 0x09);   // set A written last
    CHECK(m->chr_physical(0x1C05) == 9 * 0x400 + 5);
    // 4 KB mode: $5123 and $5127. $5130 adds bits 8-9 to the next write.
    m->cpu_write(0x5101, 1);
    CHECK(m->chr_physical(0x1005) == 9 * 0x1000 + 5);
    m->cpu_write(0x5130, 1);
    m->cpu_write(0x5123, 0x00);   // bank $100: past 128 KB, wraps
    CHECK(m->chr_physical(0x0005) == (0x100 * 0x1000 + 5) % (128 * 1024));
    // 8 KB mode: $5127.
    m->cpu_write(0x5101, 0);
    CHECK(m->chr_physical(0x1005) == (9 * 0x2000 + 0x1005) % (128 * 1024));

    // IRQ status: nothing pending, not in frame.
    CHECK(m->cpu_read(0x5204, 0) == 0x00);
    CHECK(!m->irq());

    // Save state round trip.
    std::vector<uint8_t> saved;
    State save = State::saver(saved);
    m->serialize(save);
    m->cpu_write(0x5100, 0);
    m->cpu_write(0x5104, 2);
    m->cpu_write(0x5C10, 0x00);
    State load = State::loader(saved.data(), saved.size());
    m->serialize(load);
    CHECK(load.ok());
    CHECK(m->cpu_read(0xA000, 0) == 4);
    CHECK(m->cpu_read(0x5C10, 0) == 0x66);
}

// The board's output after `cycles` CPU cycles, from its deltas.
float run_audio(Mapper& m, int cycles, float& level) {
    for (int i = 0; i < cycles; ++i) {
        m.cpu_cycle();
        level += m.take_audio_delta();
    }
    return level;
}

void mmc5_audio() {
    auto m = make_mmc5(128);
    if (!m) return;
    CHECK(m->has_audio());
    float level = 0.0f;
    CHECK(run_audio(*m, 100, level) == 0.0f);

    // Pulse 1: constant volume 15, 50% duty, length index 1 (254 ticks)
    // with halt clear, period 100. Disabled in $5015, so no length loads.
    m->cpu_write(0x5000, 0x9F);
    m->cpu_write(0x5002, 100);
    m->cpu_write(0x5003, 0x08);
    CHECK((m->cpu_read(0x5015, 0) & 3) == 0);
    m->cpu_write(0x5015, 0x01);
    m->cpu_write(0x5003, 0x08);
    CHECK((m->cpu_read(0x5015, 0) & 3) == 1);
    // It sounds: the output goes below 0 (inverted) at times, and only
    // ever to the APU's level for one pulse at 15.
    float lowest = 0.0f;
    for (int i = 0; i < 2000; ++i) lowest = std::min(lowest, run_audio(*m, 1, level));
    CHECK(std::fabs(lowest + Apu::pulse_mix(15)) < 1e-6f);
    // Length index 3 is 2 ticks of 7424 cycles.
    m->cpu_write(0x5003, 0x18);
    run_audio(*m, 7424 * 3, level);
    CHECK((m->cpu_read(0x5015, 0) & 3) == 0);
    CHECK(std::fabs(level) < 1e-6f);
    // Disabling clears the length at once.
    m->cpu_write(0x5003, 0x08);
    m->cpu_write(0x5015, 0x00);
    CHECK((m->cpu_read(0x5015, 0) & 3) == 0);

    // PCM, write mode: $5011 sets the DAC, linear from DMC 127's level.
    m->cpu_write(0x5011, 0x7F);
    run_audio(*m, 1, level);
    CHECK(std::fabs(level + Apu::tnd_mix(127)) < 1e-6f);
    // $00 leaves the DAC and raises the flag; the IRQ needs $5010 bit 7.
    m->cpu_write(0x5011, 0x00);
    CHECK(!m->irq());
    CHECK(m->cpu_read(0x5010, 0) == 0x00);   // not enabled: reads 0, clears
    m->cpu_write(0x5010, 0x80);
    m->cpu_write(0x5011, 0x00);
    CHECK(m->irq());
    CHECK(m->cpu_read(0x5010, 0) == 0x80);
    CHECK(!m->irq());
    run_audio(*m, 1, level);
    CHECK(std::fabs(level + Apu::tnd_mix(127)) < 1e-6f);   // DAC unchanged

    // Read mode: reads of $8000-$BFFF feed the DAC, $5011 doesn't.
    m->cpu_write(0x5010, 0x81);
    m->cpu_write(0x5114, 0x85);   // bank 5 at $8000: every byte is 5
    m->cpu_write(0x5011, 0x40);
    (void)m->cpu_read(0x8123, 0);
    run_audio(*m, 1, level);
    CHECK(std::fabs(level + Apu::tnd_mix(127) * 5.0f / 127.0f) < 1e-6f);
    (void)m->cpu_peek(0x8000);    // a debugger read doesn't
    m->cpu_write(0x5114, 0x80);   // bank 0: reads $00
    (void)m->cpu_read(0x8000, 0);
    CHECK(m->irq());
    (void)m->cpu_read(0xC000, 0);  // outside $8000-$BFFF: no effect
    CHECK(m->irq());
}

void mmc5_console() {
    // Silences the APU frame IRQ, waits two vblanks, fills ExRAM with $C5 (palette 3, CHR bank 5) in
    // mode 2, then: extended attributes ($5104 = 1), a left split of 4
    // tiles with scroll 3 and CHR bank 7, the IRQ at line 100, NMI on,
    // background on. NMI turns emphasis off; the IRQ handler stores $5204
    // at $00 and turns red emphasis on.
    const std::vector<uint8_t> code = {
        0x78, 0xA2, 0xFF, 0x9A,                    // $E000 SEI; LDX #$FF; TXS
        0xA9, 0x40, 0x8D, 0x17, 0x40,              // $E004 LDA #$40; STA $4017
        0x2C, 0x02, 0x20, 0x10, 0xFB,              // $E009 BIT $2002; BPL
        0x2C, 0x02, 0x20, 0x10, 0xFB,              // $E00E BIT $2002; BPL
        0xA9, 0x02, 0x8D, 0x04, 0x51,              // $E013 LDA #2; STA $5104
        0xA2, 0x00, 0xA9, 0xC5,                    // $E018 LDX #0; LDA #$C5
        0x9D, 0x00, 0x5C, 0x9D, 0x00, 0x5D,        // $E01C STA $5C00,X; STA $5D00,X
        0x9D, 0x00, 0x5E, 0x9D, 0x00, 0x5F,        // $E022 STA $5E00,X; STA $5F00,X
        0xE8, 0xD0, 0xF1,                          // $E028 INX; BNE $E01C
        0xA9, 0x01, 0x8D, 0x04, 0x51,              // $E02B LDA #1; STA $5104
        0xA9, 0x84, 0x8D, 0x00, 0x52,              // $E030 LDA #$84; STA $5200
        0xA9, 0x03, 0x8D, 0x01, 0x52,              // $E035 LDA #3; STA $5201
        0xA9, 0x07, 0x8D, 0x02, 0x52,              // $E03A LDA #7; STA $5202
        0xA9, 0x64, 0x8D, 0x03, 0x52,              // $E03F LDA #100; STA $5203
        0xA9, 0x80, 0x8D, 0x04, 0x52,              // $E044 LDA #$80; STA $5204
        0x8D, 0x00, 0x20,                          // $E049 STA $2000
        0xA9, 0x0A, 0x8D, 0x01, 0x20,              // $E04C LDA #$0A; STA $2001
        0x58, 0x4C, 0x52, 0xE0,                    // $E051 CLI; JMP $E052
        0xA9, 0x0A, 0x8D, 0x01, 0x20, 0x40,        // $E055 NMI: LDA #$0A; STA $2001; RTI
        0xAD, 0x04, 0x52, 0x85, 0x00,              // $E05B IRQ: LDA $5204; STA $00
        0xA9, 0x2A, 0x8D, 0x01, 0x20, 0x40,        // $E060 LDA #$2A; STA $2001; RTI
    };
    std::vector<uint8_t> rom = mmc5_image(32, code);
    uint8_t* vectors = &rom[16 + 32 * 1024 - 6];
    const uint8_t v[6] = {0x55, 0xE0, 0x00, 0xE0, 0x5B, 0xE0};
    for (int i = 0; i < 6; ++i) vectors[i] = v[i];

    Cartridge cart;
    std::string error;
    Console console;
    if (!load_cartridge(rom.data(), rom.size(), cart, error) || !console.load(cart, error)) {
        std::printf("FAIL console load: %s\n", error.c_str());
        ++failures;
        return;
    }
    console.ppu().set_frame_log(true);
    for (int i = 0; i < 6; ++i) console.run_frame();

    // The IRQ: pending and in frame when read, emphasis from line 100.
    CHECK(console.ram()[0] == 0xC0);
    const uint16_t* fb = console.ppu().framebuffer();
    auto emphasis = [&](int x, int y) { return (fb[y * 256 + x] & 0x1C0) != 0; };
    CHECK(!emphasis(0, 99) && !emphasis(255, 99));
    CHECK(!emphasis(0, 100) && emphasis(255, 100));
    CHECK(emphasis(0, 101));

    // Line 10 of the log: tiles 0-3 from the split, the rest extended.
    const FrameLog& log = console.ppu().frame_log();
    CHECK(log.complete);
    const uint32_t* line = log.line(10) + FrameLog::kTileWords;
    for (int slot = 0; slot < 33; ++slot) {
        const uint32_t pattern = line[slot * 2], chr = line[slot * 2 + 1];
        if (slot < 4) {
            // Bank 7, tile $C5, fine Y from the split scroll: 10 + 3.
            CHECK(chr >> 12 == 7);
            CHECK((chr & 0xFF0) == 0xC50);
            CHECK((chr & 7) == ((10 + 3) & 7));
            CHECK((pattern & 0xFF) == 7);
            CHECK(((pattern >> 16) & 3) == 1);   // $C5's bits 0-1 (and 2-3)
        } else {
            CHECK(chr >> 12 == 5);
            CHECK((pattern & 0xFF) == 5);
            CHECK(((pattern >> 16) & 3) == 3);
        }
    }
}

}  // namespace

int main() {
    axrom();
    mmc2();
    mmc4();
    mmc5();
    mmc5_audio();
    mmc5_console();
    onebus();
    onebus_video_modes();
    onebus_console();
    vt_slot();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all mapper checks pass\n");
    return 0;
}
