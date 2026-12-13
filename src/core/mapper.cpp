#include "core/mapper.h"

namespace nespire {

Mapper::Mapper(const Cartridge& cart)
    : prg_(cart.prg), chr_(cart.chr), battery_(cart.battery), mirroring_(cart.mirroring),
      vt_slot_(cart.nes2 && is_vt(cart.console) && cart.mapper != 256) {
    if (chr_.empty()) {
        chr_is_ram_ = true;
        chr_.assign(cart.chr_ram_size ? cart.chr_ram_size : 8192, 0);
    }
    prg_ram_.assign(cart.prg_ram_size, 0);
}

void Mapper::serialize(State& s) {
    s(prg_ram_)(mirroring_);
    if (chr_is_ram_) s(chr_);
    if (vt_slot_) s(slot_vt_);
}

// A board in a VT console's cartridge slot. The slot has only PPU A0-A12,
// and a 16-colour row's 32-byte tile takes the 2-colour address with its
// bits 4-8 (tile number bits 0-4) moved up one: bit 4 then picks planes
// 0-1 or 2-3, A10-A12 stay as they were, and tile number bit 5 is lost.
// So tile n is at table + (n & $C0) * 16 + (n & $1F) * 32, and tiles n and
// n ^ $20 are the same. That is what a VT03 console showed from its slot
// (CarrierPAC, docs/vt03-feasibility.md section 19.9, background tiles;
// sprites assumed alike). The board's own banking then applies, as for
// any fetch. The extended modes ($2010 bits 3-4) are not known from the
// slot and are left out.
uint8_t Mapper::vt_pattern_read(uint16_t addr, bool sprite, bool high, unsigned /*ext*/) {
    if (!vt_slot_ || !(slot_vt_[0] & (sprite ? 0x04 : 0x02))) return chr_read(addr);
    return chr_read(uint16_t((addr & 0x1C00) | (addr & 0x1F0) << 1 | (high ? 0x10 : 0) | (addr & 0xF)));
}

unsigned Mapper::nt_page(unsigned quadrant) const {
    switch (mirroring_) {
    case Mirroring::Horizontal: return quadrant >> 1;   // $2000=$2400, $2800=$2C00
    case Mirroring::Vertical: return quadrant & 1;      // $2000=$2800, $2400=$2C00
    case Mirroring::FourScreen: return quadrant;
    }
    return 0;
}

namespace {

// Mapper 0. 16 or 32 KB PRG ROM at $8000 (16 KB is mirrored), 8 KB CHR,
// fixed mirroring. PRG RAM at $6000 as on Family BASIC; test ROMs use it to
// report results.
class Nrom final : public Mapper {
public:
    explicit Nrom(const Cartridge& cart) : Mapper(cart) {
        if (prg_ram_.empty()) prg_ram_.assign(8192, 0);
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x8000) return prg_[(addr - 0x8000) % prg_.size()];
        if (addr >= 0x6000) return prg_ram_[(addr - 0x6000) % prg_ram_.size()];
        return open_bus;
    }

    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr >= 0x6000 && addr < 0x8000) prg_ram_[(addr - 0x6000) % prg_ram_.size()] = v;
    }
};

// Mapper 3. NROM with 8 KB CHR banks chosen by writing to $8000-$FFFF.
class Cnrom final : public Mapper {
public:
    explicit Cnrom(const Cartridge& cart) : Mapper(cart) {}

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x8000) return prg_[(addr - 0x8000) % prg_.size()];
        return open_bus;
    }
    void cpu_write(uint16_t addr, uint8_t v) override {
        // Bus conflicts: the ROM drives the bus too, so the written value is
        // ANDed with the byte at that address.
        if (addr >= 0x8000) bank_ = v & prg_[(addr - 0x8000) % prg_.size()];
    }
    uint8_t chr_read(uint16_t addr) override { return chr_[chr_physical(addr)]; }
    uint32_t chr_physical(uint16_t addr) const override {
        return uint32_t((size_t(bank_) * 0x2000 + (addr & 0x1FFF)) % chr_.size());
    }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(bank_);
    }

private:
    uint8_t bank_ = 0;
};

// Mapper 2: UxROM. A switchable 16 KB PRG bank at $8000, the last bank
// fixed at $C000, 8 KB of CHR (usually RAM). UNROM boards have bus
// conflicts, but only NES 2.0 submapper 2 says so; others (UOROM, and most
// emulators for iNES 1.0) don't AND the write.
class Uxrom final : public Mapper {
public:
    explicit Uxrom(const Cartridge& cart)
        : Mapper(cart), bus_conflicts_(cart.nes2 && cart.submapper == 2) {
        banks_ = unsigned(prg_.size() / 0x4000);
        if (!banks_) banks_ = 1;
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0xC000) return prg_[size_t(banks_ - 1) * 0x4000 + (addr & 0x3FFF)];
        if (addr >= 0x8000) return prg_[size_t(bank_ % banks_) * 0x4000 + (addr & 0x3FFF)];
        return open_bus;
    }
    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr < 0x8000) return;
        if (bus_conflicts_) v &= cpu_read(addr, 0);
        bank_ = v;
    }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(bank_);
    }

private:
    const bool bus_conflicts_;
    unsigned banks_ = 1;
    uint8_t bank_ = 0;
};

// Mapper 7: AxROM (ANROM, AN1ROM, AMROM, AOROM). Writes to $8000-$FFFF
// pick a 32 KB PRG bank (bits 0-2, bit 3 on AOROM's 256 KB; masked by the
// ROM size) and, with bit 4, which 1 KB CIRAM page all four nametables
// share. 8 KB of CHR RAM. AMROM has bus conflicts, ANROM and AOROM don't;
// NES 2.0 submapper 2 says so, submapper 1 and iNES 1.0 don't AND the
// write (some AOROM games, such as Battletoads, rely on that).
class Axrom final : public Mapper {
public:
    explicit Axrom(const Cartridge& cart)
        : Mapper(cart), bus_conflicts_(cart.nes2 && cart.submapper == 2) {
        banks_ = unsigned(prg_.size() / 0x8000);
        if (!banks_) banks_ = 1;
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr < 0x8000) return open_bus;
        return prg_[(size_t((reg_ & 0x0F) % banks_) * 0x8000 + (addr & 0x7FFF)) % prg_.size()];
    }
    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr < 0x8000) return;
        if (bus_conflicts_) v &= cpu_read(addr, 0);
        reg_ = v;
    }

    unsigned nt_page(unsigned /*quadrant*/) const override { return (reg_ >> 4) & 1; }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(reg_);
    }

private:
    const bool bus_conflicts_;
    unsigned banks_ = 1;
    uint8_t reg_ = 0;
};

// Mapper 1: MMC1 (SxROM boards). Registers are loaded through a 5-bit
// serial port: five writes to $8000-$FFFF, bit 0 each, and the fifth's
// address picks the register. A write with bit 7 set resets the port and
// sets PRG mode 3. Follows the NESdev wiki's "MMC1" page.
//
//   control $8000: mirroring (bits 0-1: one-screen low/high, vertical,
//                  horizontal), PRG mode (2-3), CHR mode (4: 4 KB banks)
//   CHR 0   $A000, CHR 1 $C000: 4 KB banks (8 KB mode uses CHR 0, bit 0
//                  ignored). On SUROM/SOROM/SXROM boards the upper bits of
//                  CHR 0 also pick the 256 KB PRG half and the PRG RAM bank.
//   PRG     $E000: bank (bits 0-3, 32 KB mode ignores bit 0), bit 4
//                  disables PRG RAM (MMC1B and later).
//
// The serial port ignores a write on the cycle right after another: the
// double write of read-modify-write instructions only counts once (Bill &
// Ted's Excellent Adventure resets the port with INC and relies on it).
class Mmc1 final : public Mapper {
public:
    explicit Mmc1(const Cartridge& cart) : Mapper(cart) {
        if (prg_ram_.empty()) prg_ram_.assign(8192, 0);
        prg_banks_ = unsigned(prg_.size() / 0x4000);
        if (!prg_banks_) prg_banks_ = 1;
        chr_banks_ = unsigned(chr_.size() / 0x1000);
        if (!chr_banks_) chr_banks_ = 1;
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x8000) return prg_[prg_physical(addr)];
        if (addr >= 0x6000) {
            if (prg_reg_ & 0x10) return open_bus;   // RAM disabled
            return prg_ram_[ram_offset(addr)];
        }
        return open_bus;
    }
    uint8_t cpu_peek(uint16_t addr) override {
        if (addr >= 0x8000) return prg_[prg_physical(addr)];
        if (addr >= 0x6000) return prg_ram_[ram_offset(addr)];
        return 0;
    }

    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr < 0x6000) return;
        if (addr < 0x8000) {
            if (!(prg_reg_ & 0x10)) prg_ram_[ram_offset(addr)] = v;
            return;
        }
        const bool back_to_back = cycles_ == last_write_ + 1;
        last_write_ = cycles_;
        if (back_to_back) return;
        if (v & 0x80) {
            shift_ = 0;
            shift_count_ = 0;
            control_ |= 0x0C;
            return;
        }
        shift_ |= uint8_t((v & 1) << shift_count_);
        if (++shift_count_ < 5) return;
        switch (addr & 0xE000) {
        case 0x8000: control_ = shift_; break;
        case 0xA000: chr0_ = shift_; break;
        case 0xC000: chr1_ = shift_; break;
        default: prg_reg_ = shift_; break;
        }
        shift_ = 0;
        shift_count_ = 0;
    }
    void cpu_cycle() override { ++cycles_; }

    uint8_t chr_read(uint16_t addr) override { return chr_[chr_physical(addr)]; }
    void chr_write(uint16_t addr, uint8_t v) override {
        if (chr_is_ram_) chr_[chr_physical(addr)] = v;
    }
    uint32_t chr_physical(uint16_t addr) const override {
        addr &= 0x1FFF;
        unsigned bank;
        if (control_ & 0x10) bank = (addr & 0x1000) ? chr1_ : chr0_;
        else bank = (chr0_ & 0x1E) | (addr >> 12);
        return uint32_t((bank % chr_banks_) * 0x1000 + (addr & 0x0FFF));
    }

    unsigned nt_page(unsigned quadrant) const override {
        switch (control_ & 3) {
        case 0: return 0;
        case 1: return 1;
        case 2: return quadrant & 1;   // vertical
        default: return quadrant >> 1; // horizontal
        }
    }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(shift_)(shift_count_)(control_)(chr0_)(chr1_)(prg_reg_)(cycles_)(last_write_);
    }

private:
    uint32_t prg_physical(uint16_t addr) const {
        // SUROM/SXROM (512 KB): bit 4 of CHR 0 picks the 256 KB half, for
        // the fixed bank too.
        const unsigned outer = prg_banks_ > 16 ? (chr0_ & 0x10) : 0;
        const unsigned last = (prg_banks_ > 16 ? 15 : prg_banks_ - 1) | outer;
        const unsigned reg = (prg_reg_ & 0x0F) | outer;
        unsigned bank;
        switch ((control_ >> 2) & 3) {
        case 0:
        case 1: bank = (reg & ~1u) | ((addr >> 14) & 1); break;   // 32 KB
        case 2: bank = addr < 0xC000 ? outer : reg; break;       // $8000 fixed to first
        default: bank = addr < 0xC000 ? reg : last; break;       // $C000 fixed to last
        }
        return uint32_t((bank % prg_banks_) * 0x4000 + (addr & 0x3FFF));
    }

    // 16 KB (SOROM) and 32 KB (SXROM) PRG RAM is banked by CHR 0 bits 3
    // and 2-3.
    size_t ram_offset(uint16_t addr) const {
        const size_t pages = prg_ram_.size() / 0x2000;
        size_t page = 0;
        if (pages >= 4) page = (chr0_ >> 2) & 3;
        else if (pages == 2) page = (chr0_ >> 3) & 1;
        return (page * 0x2000 + (addr & 0x1FFF)) % prg_ram_.size();
    }

    unsigned prg_banks_ = 1, chr_banks_ = 1;
    uint8_t shift_ = 0, shift_count_ = 0;
    uint8_t control_ = 0x0C;   // PRG mode 3 at power-on
    uint8_t chr0_ = 0, chr1_ = 0, prg_reg_ = 0;
    uint64_t cycles_ = 0, last_write_ = ~uint64_t(0) - 1;
};

// Mapper 4: MMC3 (TxROM boards). 8 KB PRG banks, 1-2 KB CHR banks, switchable
// mirroring, 8 KB PRG RAM, and a scanline counter clocked by rising edges of
// PPU A12. Follows the NESdev wiki's "MMC3" page.
//
// The counter: on a clock, if it is 0 or a reload is pending it is set from
// the latch, else it counts down; then if it is 0 and IRQs are enabled, the
// IRQ line goes low. The MMC3A ("alternate", NES 2.0 submapper 4) fires
// only when it counts down to 0, or reloads to 0 from a $C001 write.
//
// A12 is filtered: a rise counts only after A12 has been low for a while
// (the chip counts M2 edges), so the short drops between pattern fetches
// don't clock it: the garbage nametable reads between sprite fetches, and,
// with the background at $1000, dots 337-4 between a line's prefetch and
// its first tile. mmc3_test_2/4-scanline_timing checks the latter.
//
// MMC6 (HKROM, StarTropics and its sequel; NES 2.0 submapper 1) is an MMC3
// with the MMC3A's IRQ and 1 KB of RAM inside the chip instead of 8 KB on
// the board: two 512-byte halves at $7000-$73FF, mirrored to $7FFF, with
// $6000-$6FFF open bus. Bit 5 of $8000 enables the RAM; $A001, writable
// only while it's enabled, lets each half be read (bits 5 low, 7 high) and
// written (4, 6). A half can be written only while it's readable too. With
// neither half readable the area is open bus; with one, the other reads 0.
class Mmc3 final : public Mapper {
public:
    Mmc3(const Cartridge& cart, bool mmc6)
        : Mapper(cart),
          mmc6_(mmc6),
          alt_irq_(mmc6 || (cart.nes2 && cart.submapper == 4)),
          // iNES 1.0 headers can't tell MMC3 from MMC6 unless we know the
          // game; leave RAM open there, as most emulators do. NES 2.0
          // submapper 0 gets real $A001 behaviour.
          ram_protect_(cart.nes2 && cart.submapper == 0) {
        if (mmc6_) prg_ram_.assign(1024, 0);
        else if (prg_ram_.empty()) prg_ram_.assign(8192, 0);
        prg_banks_ = unsigned(prg_.size() / 0x2000);
        chr_banks_ = unsigned(chr_.size() / 0x400);
        if (!prg_banks_) prg_banks_ = 1;
        if (!chr_banks_) chr_banks_ = 1;
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x8000) return prg_[prg_physical(addr)];
        if (mmc6_) {
            if (addr < 0x7000 || !mmc6_ram_on_) return open_bus;
            const bool high = addr & 0x200;
            const bool lo_read = mmc6_perm_ & 0x20, hi_read = mmc6_perm_ & 0x80;
            if (!lo_read && !hi_read) return open_bus;
            if (!(high ? hi_read : lo_read)) return 0;
            return prg_ram_[addr & 0x3FF];
        }
        if (addr >= 0x6000) {
            if (ram_protect_ && !ram_enabled_) return open_bus;
            return prg_ram_[(addr - 0x6000) % prg_ram_.size()];
        }
        return open_bus;
    }
    uint8_t cpu_peek(uint16_t addr) override {
        if (addr >= 0x8000) return prg_[prg_physical(addr)];
        if (mmc6_) return addr >= 0x7000 ? prg_ram_[addr & 0x3FF] : 0;
        if (addr >= 0x6000) return prg_ram_[(addr - 0x6000) % prg_ram_.size()];
        return 0;
    }

    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr < 0x6000) return;
        if (addr < 0x8000) {
            if (mmc6_) {
                if (addr < 0x7000 || !mmc6_ram_on_) return;
                // Read and write enable of the half: bits 5+4 or 7+6.
                const uint8_t need = (addr & 0x200) ? 0xC0 : 0x30;
                if ((mmc6_perm_ & need) == need) prg_ram_[addr & 0x3FF] = v;
                return;
            }
            if (!ram_protect_ || (ram_enabled_ && !ram_write_protect_))
                prg_ram_[(addr - 0x6000) % prg_ram_.size()] = v;
            return;
        }
        const bool odd = addr & 1;
        switch (addr & 0xE000) {
        case 0x8000:
            if (odd) {
                regs_[select_ & 7] = v;
            } else {
                select_ = v;
                if (mmc6_) {
                    mmc6_ram_on_ = v & 0x20;
                    if (!mmc6_ram_on_) mmc6_perm_ = 0;
                }
            }
            break;
        case 0xA000:
            if (odd && mmc6_) {
                if (mmc6_ram_on_) mmc6_perm_ = v & 0xF0;
            } else if (odd) {
                ram_enabled_ = v & 0x80;
                ram_write_protect_ = v & 0x40;
            } else if (mirroring_ != Mirroring::FourScreen) {
                mirroring_ = (v & 1) ? Mirroring::Horizontal : Mirroring::Vertical;
            }
            break;
        case 0xC000:
            if (odd) {
                counter_ = 0;
                reload_ = true;
            } else {
                latch_ = v;
            }
            break;
        case 0xE000:
            if (odd) {
                irq_enabled_ = true;
            } else {
                irq_enabled_ = false;
                irq_ = false;   // acknowledge
            }
            break;
        }
    }

    uint8_t chr_read(uint16_t addr) override { return chr_[chr_physical(addr)]; }
    void chr_write(uint16_t addr, uint8_t v) override {
        if (chr_is_ram_) chr_[chr_physical(addr)] = v;
    }
    uint32_t chr_physical(uint16_t addr) const override {
        addr &= 0x1FFF;
        // Bit 7 of $8000 swaps the 2 KB half ($0000) with the 1 KB half.
        const unsigned a = (select_ & 0x80) ? addr ^ 0x1000 : addr;
        const unsigned slot = a >> 10;   // 1 KB slot, 0-7
        unsigned bank;
        if (slot < 4) bank = (regs_[slot >> 1] & 0xFE) | (slot & 1);   // R0, R1: 2 KB
        else bank = regs_[2 + (slot - 4)];                            // R2-R5: 1 KB
        return uint32_t((bank % chr_banks_) * 0x400 + (addr & 0x3FF));
    }

    void ppu_address(uint16_t addr, uint64_t dot) override {
        const bool a12 = addr & 0x1000;
        if (a12 && !a12_) {
            if (dot - a12_low_since_ > kA12Filter) clock_counter();
        } else if (!a12 && a12_) {
            a12_low_since_ = dot;
        }
        a12_ = a12;
    }
    bool irq() const override { return irq_; }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(select_)(regs_)(ram_enabled_)(ram_write_protect_)(mmc6_ram_on_)(mmc6_perm_)(latch_)
         (counter_)(reload_)(irq_enabled_)(irq_)(a12_)(a12_low_since_);
    }

private:
    // PPU dots A12 must stay low before a rise clocks the counter (as
    // Mesen). The drops between fetches last at most 9; the shortest real
    // one, sprites to prefetch with the background at $1000, about 68.
    static constexpr uint64_t kA12Filter = 10;

    uint32_t prg_physical(uint16_t addr) const {
        const unsigned slot = (addr >> 13) & 3;   // $8000, $A000, $C000, $E000
        const unsigned last = prg_banks_ - 1;
        unsigned bank;
        // Bit 6 of $8000 swaps $8000 and $C000; $C000-ward is second-last.
        const bool swap = select_ & 0x40;
        switch (slot) {
        case 0: bank = swap ? last - 1 : regs_[6]; break;
        case 1: bank = regs_[7]; break;
        case 2: bank = swap ? regs_[6] : last - 1; break;
        default: bank = last; break;
        }
        return uint32_t((bank % prg_banks_) * 0x2000 + (addr & 0x1FFF));
    }

    void clock_counter() {
        const uint8_t before = counter_;
        if (counter_ == 0 || reload_) counter_ = latch_;
        else --counter_;
        if (counter_ == 0 && irq_enabled_ && (!alt_irq_ || before != 0 || reload_))
            irq_ = true;
        reload_ = false;
    }

    const bool mmc6_;
    const bool alt_irq_;
    const bool ram_protect_;
    unsigned prg_banks_ = 1, chr_banks_ = 1;

    uint8_t select_ = 0;
    uint8_t regs_[8] = {0, 2, 4, 5, 6, 7, 0, 1};
    bool ram_enabled_ = true, ram_write_protect_ = false;
    bool mmc6_ram_on_ = false;
    uint8_t mmc6_perm_ = 0;

    uint8_t latch_ = 0, counter_ = 0;
    bool reload_ = false, irq_enabled_ = false, irq_ = false;
    bool a12_ = false;
    uint64_t a12_low_since_ = 0;
};

uint32_t crc32(const std::vector<uint8_t>& data) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint8_t b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

// MMC6 boards: NES 2.0 says so with submapper 1. iNES 1.0 can't, so the
// two MMC6 games are known by their PRG ROM's CRC32. Hacks of them don't
// match and run as MMC3 with open 8 KB RAM, which they get on with too.
bool is_mmc6(const Cartridge& cart) {
    if (cart.nes2) return cart.submapper == 1;
    if (cart.prg.size() != 256 * 1024) return false;
    switch (crc32(cart.prg)) {
    case 0xBEB88304:   // StarTropics (USA)
    case 0xAC74DD5C:   // StarTropics (Europe)
    case 0x80FB117E:   // Zoda's Revenge: StarTropics II (USA)
        return true;
    default:
        return false;
    }
}

// Mapper 256: V.R. Technology OneBus, the VT02/VT03 NES-on-a-chip. One ROM
// holds program and graphics, and the chip banks both: registers $4100-
// $410B for PRG, outer bank and the line IRQ, $2012-$201A for graphics.
// An MMC3-like register set at $8000-$FFFF writes the same registers.
// Follows MAME's nes_vt_soc.cpp. Submappers: 0, registers as documented;
// 3 (Zechess/Hummer Team), $2012-$2017 in another order (MAME's
// nes_vt02_vt03_soc_hummer_device). The other scrambled boards are not done.
// The IRQ counter follows MMC3 rules, clocked by PPU A12 rises or, with
// $410B bit 7, by HSYNC.
//
// Pattern fetches follow the $2010 video modes (vt_pattern_read): 16-colour
// rows take 32 bytes, and the extended modes put palette or OAM bits into
// the address. Not here yet: the VT DMA modes ($4034) and the second APU.
class OneBus final : public Mapper {
public:
    // Submappers this class handles.
    static bool supports(unsigned submapper) { return submapper == 0 || submapper == 3; }

    explicit OneBus(const Cartridge& cart)
        : Mapper(cart), bank_order_(cart.submapper == 3 ? kHummerOrder : kPlainOrder) {
        // The one ROM, PRG then CHR if the image splits them. It lives in
        // chr_ so chr_physical() addresses index chr(), as the PPU expects.
        chr_ = prg_;
        chr_.insert(chr_.end(), cart.chr.begin(), cart.chr.end());
        chr_is_ram_ = false;
        prg_.clear();
        prg_.shrink_to_fit();
        if (prg_ram_.empty()) prg_ram_.assign(8192, 0);
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x8000) return chr_[prg_physical(addr)];
        if (addr >= 0x6000) return prg_ram_[(addr - 0x6000) % prg_ram_.size()];
        if (addr >= 0x4100 && addr <= 0x410B) return r_[addr & 0xF];
        return open_bus;
    }
    uint8_t cpu_peek(uint16_t addr) override { return cpu_read(addr, 0); }

    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr >= 0x8000) {
            if (!(r_[0xB] & 0x08)) mmc3_write(addr, v);   // else a write to ROM
        } else if (addr >= 0x6000) {
            prg_ram_[(addr - 0x6000) % prg_ram_.size()] = v;
        } else if (addr >= 0x4100 && addr <= 0x410B) {
            reg_write(addr & 0xF, v);
        }
    }

    bool has_vt_registers() const override { return true; }
    uint8_t vt_read(uint16_t addr, uint8_t open_bus) override {
        const unsigned i = vt_index(addr);
        return i <= 0xA ? vt_[i] : open_bus;   // $201B-$201F: light gun, none here
    }
    void vt_write(uint16_t addr, uint8_t v) override {
        const unsigned i = vt_index(addr);
        if (i <= 0xA && i != 0x9) vt_[i] = v;   // $2019 resets the light gun
    }

    uint8_t chr_read(uint16_t addr) override { return chr_[chr_physical(addr)]; }
    void chr_write(uint16_t, uint8_t) override {}
    uint32_t chr_physical(uint16_t addr) const override { return uint32_t(chr_linear(addr) % chr_.size()); }

    uint8_t vt_pattern_read(uint16_t addr, bool sprite, bool high, unsigned ext) override {
        // $2010: bit 1/2 16-colour background/sprites, bit 4/3 extended
        // background/sprites, bit 6 the other 16-colour byte order (VT09?).
        const uint8_t modes = vt_[0];
        const bool extended = modes & (sprite ? 0x08 : 0x10);
        const bool wide = modes & (sprite ? 0x04 : 0x02);
        uint32_t a;
        if (!extended) {
            a = chr_linear(addr);
        } else {
            unsigned eva = ext & (sprite ? 7 : 3);
            if (!sprite) {
                // EVA2: $4106 bit 0 with $2011 bit 1, else $2018 bit 3.
                const bool bit2 = (vt_[1] & 0x02) ? (r_[6] & 1) : (vt_[8] & 0x08);
                if (bit2) eva |= 4;
            }
            a = uint32_t(r_[0] & 0x0F) << 21 | uint32_t(video_bank(addr & 0x1FFF)) << 13 |
                uint32_t(eva) << 10 | (addr & 0x3FF);
        }
        if (wide) {
            // 32 bytes a tile: planes 0-1 in the first 16, planes 2-3 after.
            a = (modes & 0x40) ? (a << 1 | (high ? 1u : 0u))
                               : ((a & ~0xFu) << 1 | (high ? 0x10u : 0u) | (a & 0xF));
        }
        return chr_[a % chr_.size()];
    }

private:
    // VA17-VA10 for pattern address `addr`, from the bank registers.
    unsigned video_bank(uint16_t addr) const {
        // 1 KB slot, with $4105 bit 7 swapping the halves as MMC3's $8000
        // bit 7 does. Slots 0-3 take 2 KB banks from $2016/$2017, 4-7 1 KB
        // banks from $2012-$2015.
        const unsigned slot = ((addr >> 10) & 7) ^ ((r_[5] & 0x80) ? 4 : 0);
        const unsigned a10 = (addr >> 10) & 1;
        unsigned va;   // VA17-VA10
        if (slot < 4) va = (vt_[6 + (slot >> 1)] & 0xFE) | a10;
        else va = vt_[2 + (slot - 4)];
        // $201A bits 0-2 let its high bits replace the top of VA17-VA10.
        static constexpr uint8_t kOuterMask[8] = {0x00, 0x80, 0xC0, 0x00, 0xE0, 0xF0, 0xF8, 0x00};
        const uint8_t outer = kOuterMask[vt_[0xA] & 7];
        va = (va & ~outer & 0xFF) | (vt_[0xA] & outer);
        return va;
    }
    // The full pattern address, before wrapping to the ROM size.
    uint32_t chr_linear(uint16_t addr) const {
        addr &= 0x1FFF;
        return uint32_t(r_[0] & 0x0F) << 21          // VA24-VA21: $4100 low
             | uint32_t((vt_[8] >> 4) & 7) << 18     // VA20-VA18: $2018
             | uint32_t(video_bank(addr)) << 10 | (addr & 0x3FF);
    }

public:
    unsigned nt_page(unsigned quadrant) const override {
        return (r_[6] & 1) ? quadrant >> 1 : quadrant & 1;   // 1 horizontal, 0 vertical
    }

    void ppu_address(uint16_t addr, uint64_t dot) override {
        const bool a12 = addr & 0x1000;
        if (a12 && !a12_) {
            if (!(r_[0xB] & 0x80) && dot - a12_low_since_ > kA12Filter) clock_counter();
        } else if (!a12 && a12_) {
            a12_low_since_ = dot;
        }
        a12_ = a12;
    }
    void hblank() override {
        if (r_[0xB] & 0x80) clock_counter();
    }
    bool irq() const override { return irq_; }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(r_)(vt_)(select_)(counter_)(reload_)(irq_enabled_)(irq_)(a12_)(a12_low_since_);
    }

private:
    static constexpr uint64_t kA12Filter = 10;   // as Mmc3

    // Which of the six graphics bank registers (kept at vt_[2..7], in
    // documented $2012-$2017 order) each address $2012-$2017 reaches.
    static constexpr uint8_t kPlainOrder[6] = {0, 1, 2, 3, 4, 5};
    static constexpr uint8_t kHummerOrder[6] = {5, 4, 3, 2, 0, 1};

    unsigned vt_index(uint16_t addr) const {
        const unsigned i = addr & 0xF;
        return (i >= 2 && i <= 7) ? 2u + bank_order_[i - 2] : i;
    }

    // 8 KB bank `bank` through $410B's mask, $410A's inner and $4100's
    // outer bits, as an 8 KB bank number.
    unsigned prg_bank(unsigned bank) const {
        const unsigned outer = unsigned(r_[0] & 0xF0) << 4;
        const unsigned mode = r_[0xB] & 7;
        if (mode == 7) return outer + bank;
        const unsigned inner = 0x3Fu >> mode;   // bank bits $410A doesn't replace
        return outer + ((r_[0xA] & ~inner & 0xFF) | (bank & inner));
    }
    uint32_t prg_physical(uint16_t addr) const {
        const bool swap = r_[5] & 0x40;                // $8000 <-> $C000, as MMC3
        const bool four = r_[0xB] & 0x40;              // $4109 banks the other half
        unsigned bank;
        switch ((addr >> 13) & 3) {
        case 0: bank = (four || !swap) ? (swap ? r_[9] : r_[7]) : 0xFE; break;
        case 1: bank = r_[8]; break;
        case 2: bank = (four || swap) ? (swap ? r_[7] : r_[9]) : 0xFE; break;
        default: bank = 0xFF; break;
        }
        return uint32_t((size_t(prg_bank(bank)) * 0x2000 + (addr & 0x1FFF)) % chr_.size());
    }

    void reg_write(unsigned i, uint8_t v) {
        r_[i] = v;
        switch (i) {
        case 0x1: break;                                  // IRQ reload value
        case 0x2: counter_ = 0, reload_ = true; break;    // reload
        case 0x3: irq_enabled_ = false, irq_ = false; break;
        case 0x4: irq_enabled_ = true; break;
        }
    }

    void mmc3_write(uint16_t addr, uint8_t v) {
        const bool odd = addr & 1;
        switch (addr & 0xE000) {
        case 0x8000:
            if (!odd) {
                select_ = v & 7;
                r_[5] = uint8_t(v & ~0x20);
            } else if (select_ < 6) {
                static constexpr uint8_t kChrReg[6] = {4, 5, 0, 1, 2, 3};   // R0-R5 -> $2012+n
                vt_[2 + kChrReg[select_]] = v;
            } else {
                r_[select_ == 6 ? 7 : 8] = v;
            }
            break;
        case 0xA000:
            if (!odd) r_[6] = uint8_t((r_[6] & 0xFE) | (v & 1));
            break;   // odd: PRG RAM protect, which the chip doesn't have
        case 0xC000: reg_write(odd ? 2 : 1, v); break;
        case 0xE000: reg_write(odd ? 4 : 3, v); break;
        }
    }

    void clock_counter() {
        if (counter_ == 0 || reload_) counter_ = r_[1];
        else --counter_;
        if (counter_ == 0 && irq_enabled_) irq_ = true;
        reload_ = false;
    }

    const uint8_t* const bank_order_;
    // $4100-$410B; power-on values as MAME has them.
    uint8_t r_[12] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 0, 0};
    // $2010-$201A.
    uint8_t vt_[11] = {};
    uint8_t select_ = 0;   // $8000 register select
    uint8_t counter_ = 0;
    bool reload_ = false, irq_enabled_ = false, irq_ = false;
    bool a12_ = false;
    uint64_t a12_low_since_ = 0;
};

}  // namespace

std::unique_ptr<Mapper> create_mapper(const Cartridge& cart, std::string& error) {
    switch (cart.mapper) {
    case 0: return std::make_unique<Nrom>(cart);
    case 1: return std::make_unique<Mmc1>(cart);
    case 2: return std::make_unique<Uxrom>(cart);
    case 3: return std::make_unique<Cnrom>(cart);
    case 4: return std::make_unique<Mmc3>(cart, is_mmc6(cart));
    case 7: return std::make_unique<Axrom>(cart);
    case 256:
        if (!OneBus::supports(cart.submapper)) {
            error = "OneBus (mapper 256) submapper " + std::to_string(cart.submapper) +
                    " (scrambled registers) is not supported yet";
            return nullptr;
        }
        return std::make_unique<OneBus>(cart);
    default:
        error = "mapper " + std::to_string(cart.mapper) + " is not supported yet";
        return nullptr;
    }
}

}  // namespace nespire
