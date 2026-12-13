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
// A cartridge slot on a VT console (MMC3, NES 2.0 console type VT03): the
// $2010 registers held by the board, and 16-colour tiles of 32 bytes with
// tile number bit 7 lost, through the MMC3's CHR banks.
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "core/cartridge.h"
#include "core/console.h"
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

}  // namespace

int main() {
    axrom();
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
