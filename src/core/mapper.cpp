#include "core/mapper.h"

#include <cstdint>

#include "core/apu.h"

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

// Mapper 9: MMC2 (PxROM, Punch-Out!!) and mapper 10: MMC4 (FxROM). Follows
// the NESdev wiki's "MMC2" and "MMC4" pages. Registers, one per 4 KB of
// $A000-$FFFF:
//
//   $A000 PRG bank: MMC2 8 KB at $8000, the last three fixed at $A000-
//         $FFFF; MMC4 16 KB at $8000, the last fixed at $C000 (bits 0-3)
//   $B000 CHR $0000 4 KB bank while latch 0 is $FD; $C000 while it is $FE
//   $D000 CHR $1000 4 KB bank while latch 1 is $FD; $E000 while it is $FE
//   $F000 mirroring: bit 0 clear vertical, set horizontal
//
// The latches follow the PPU's reads: $0FD8 sets latch 0 to $FD, $0FE8 to
// $FE, $1FD8-$1FDF latch 1 to $FD, $1FE8-$1FEF to $FE (MMC4: latch 0 takes
// the ranges $0FD8-$0FDF and $0FE8-$0FEF too). The byte read at the
// trigger address still comes from the old bank; the switch shows from the
// next access on, so it is applied in ppu_address(), ahead of that access.
// That also keeps chr_physical() on the old bank while the PPU logs the
// tile it has just fetched, which is the bank the tile was drawn from.
//
// MMC4 boards have 8 KB of PRG RAM at $6000 (battery-backed in Fire Emblem
// and Famicom Wars). PxROM boards have none, so MMC2 gets RAM only when an
// NES 2.0 header asks for it, not from iNES 1.0's default 8 KB.
class Mmc2 final : public Mapper {
public:
    Mmc2(const Cartridge& cart, bool mmc4) : Mapper(cart), mmc4_(mmc4) {
        if (mmc4_ && prg_ram_.empty()) prg_ram_.assign(8192, 0);
        if (!mmc4_ && !cart.nes2) prg_ram_.clear();
        prg_banks_ = unsigned(prg_.size() / prg_bank_size());
        if (!prg_banks_) prg_banks_ = 1;
        chr_banks_ = unsigned(chr_.size() / 0x1000);
        if (!chr_banks_) chr_banks_ = 1;
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x8000) return prg_[prg_physical(addr)];
        if (addr >= 0x6000 && !prg_ram_.empty()) return prg_ram_[(addr - 0x6000) % prg_ram_.size()];
        return open_bus;
    }

    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr < 0x6000) return;
        if (addr < 0x8000) {
            if (!prg_ram_.empty()) prg_ram_[(addr - 0x6000) % prg_ram_.size()] = v;
            return;
        }
        switch (addr & 0xF000) {
        case 0xA000: prg_reg_ = v & 0x0F; break;
        case 0xB000: chr_regs_[0] = v & 0x1F; break;
        case 0xC000: chr_regs_[1] = v & 0x1F; break;
        case 0xD000: chr_regs_[2] = v & 0x1F; break;
        case 0xE000: chr_regs_[3] = v & 0x1F; break;
        case 0xF000: mirroring_ = (v & 1) ? Mirroring::Horizontal : Mirroring::Vertical; break;
        default: break;   // $8000-$9FFF: nothing
        }
    }

    uint8_t chr_read(uint16_t addr) override {
        const uint8_t v = chr_[chr_physical(addr)];
        watch_latches(addr & 0x1FFF);
        return v;
    }
    void chr_write(uint16_t addr, uint8_t v) override {
        if (chr_is_ram_) chr_[chr_physical(addr)] = v;
    }
    uint32_t chr_physical(uint16_t addr) const override {
        addr &= 0x1FFF;
        const unsigned half = addr >> 12;
        const unsigned bank = chr_regs_[half * 2 + (latch_fe_[half] ? 1 : 0)];
        return uint32_t((bank % chr_banks_) * 0x1000 + (addr & 0x0FFF));
    }

    void ppu_address(uint16_t /*addr*/, uint64_t /*dot*/) override {
        if (pending_ < 0) return;
        latch_fe_[pending_ >> 1] = pending_ & 1;
        pending_ = -1;
    }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(prg_reg_)(chr_regs_)(latch_fe_)(pending_);
    }

private:
    size_t prg_bank_size() const { return mmc4_ ? 0x4000 : 0x2000; }

    uint32_t prg_physical(uint16_t addr) const {
        const size_t size = prg_bank_size();
        const unsigned slot = unsigned((addr - 0x8000) / size);
        // MMC2: slots 1-3 are the last three 8 KB banks; MMC4: slot 1 the
        // last 16 KB bank.
        const unsigned bank = slot == 0 ? prg_reg_ % prg_banks_
                                        : prg_banks_ - (mmc4_ ? 1 : 4 - slot);
        return uint32_t((bank * size + (addr & (size - 1))) % prg_.size());
    }

    // Records a latch change for the read just made at `addr`, as
    // pending_ = latch * 2 + (1 for $FE).
    void watch_latches(uint16_t addr) {
        const unsigned half = addr >> 12;
        // MMC2's latch 0 needs the exact address; the others take the row.
        const uint16_t match = (half == 0 && !mmc4_) ? addr : uint16_t(addr & 0x1FF8);
        const uint16_t base = uint16_t(half << 12);
        if (match == base + 0xFD8) pending_ = int8_t(half * 2);
        else if (match == base + 0xFE8) pending_ = int8_t(half * 2 + 1);
    }

    const bool mmc4_;
    unsigned prg_banks_ = 1, chr_banks_ = 1;
    uint8_t prg_reg_ = 0;
    uint8_t chr_regs_[4] = {};   // $B000, $C000, $D000, $E000
    // Latches 0 and 1, true for $FE. The power-on state isn't documented;
    // they start at $FE here.
    bool latch_fe_[2] = {true, true};
    int8_t pending_ = -1;        // latch change to apply at the next access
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

// Mapper 5: MMC5 (ExROM boards). Follows the NESdev wiki's "MMC5" page.
//
//   $5100 PRG mode: 0 one 32 KB bank ($5117), 1 two 16 KB ($5115, $5117),
//         2 16 KB + 8 KB + 8 KB ($5115-$5117), 3 four 8 KB ($5114-$5117).
//         $5113 is always RAM at $6000; bit 7 of $5114-$5116 picks ROM (set)
//         or RAM; $5117 is always ROM. Bits a bank's size doesn't use are
//         ignored, and CPU A13-A14 fill them.
//   $5102/$5103 PRG RAM writes need $02 and $01 written to them.
//   $5104 ExRAM mode: 0 nametable, 1 extended attributes, 2 CPU RAM,
//         3 CPU ROM. In modes 0-1 the CPU can only write it while the PPU
//         renders (in frame); writes outside are dropped here (the wiki: may
//         be ignored or corrupt the byte), reads are open bus.
//   $5105 nametables, two bits a quadrant: CIRAM 0, CIRAM 1, ExRAM, fill
//         ($5106 tile, $5107 palette). ExRAM in modes 2-3 reads as 0.
//   $5101 CHR mode (8/4/2/1 KB), $5120-$5127 set A, $5128-$512B set B,
//         $5130 the bits above 8 of the next bank written. With 8x16
//         sprites (snooped from $2000, and rendering on in $2001) sprites
//         use set A and the background set B; with 8x8 sprites set A does
//         everything. Outside rendering ($2007) the set last written is used.
//   Extended attributes (mode 1): each background tile's ExRAM byte, at
//         its nametable offset, gives a 4 KB CHR bank (bits 0-5, $5130 the
//         two above) and the palette (bits 6-7).
//   $5200-$5202 vertical split: tiles left (or right) of a threshold come
//         from ExRAM as a nametable, with their own vertical scroll ($5201,
//         stepping a line per scanline, 239 wraps to 0) and a 4 KB CHR
//         bank ($5202), fine Y taken from the split scroll (CL boards).
//   $5203/$5204 scanline IRQ, $5205/$5206 8x8 multiplier.
//
// Scanlines are found as the chip does: three reads of one nametable
// address in a row (the dummy fetches at dots 337 and 339, then the first
// fetch of the next line); the read after is the detection point. The
// first in a frame sets the in-frame flag and zeroes the counter; later
// ones count, and matching $5203 sets the IRQ pending (the wiki's prose
// puts detection on the read after the third, its pseudocode on the
// third; the prose's timing, PPU dot 4, is used). The flag drops when
// the PPU makes no read for 3 CPU cycles, on a $2001 write turning
// rendering off, and on a read of the NMI vector (which also zeroes the
// counter and acknowledges the IRQ). Reads since the line's first fetch
// tell background tiles (4 reads each, 32 of them) from sprites (8 x 4)
// and the two tiles prefetched for the next line, which is how the split
// knows its tile column and the 8x16 banking knows a sprite fetch.
//
// Sound (the NESdev wiki's "MMC5 audio"): two pulse channels at $5000-
// $5007, as the APU's without the sweep ($5001/$5005 do nothing) and not
// silenced by periods under 8, with envelope and length clocked together
// every 7424 CPU cycles (about 241 Hz) instead of by a frame counter;
// $5015 enables them and reads which are still sounding. And an 8-bit PCM
// DAC: $5010 bit 0 picks write mode ($5011 sets it) or read mode (CPU
// reads of $8000-$BFFF set it); a $00 sets the PCM IRQ flag instead,
// which bit 7 of $5010 lets out and reading $5010 clears. The wiki gives
// the levels as equal to the APU's channels with the same input, and the
// polarity inverted; how they mix isn't stated, so the pulses go through
// the APU's pulse curve and the PCM scales linearly from where DMC level
// 127 sits on the APU's curve (255 is twice that).
//
// Not here: the MMC5A extras ($5207-$520A timer, CL3/SL3).
//
// Choices where the wiki says nothing: $5113-$5116 start at $FF (the last
// ROM bank) and the CHR mode at 0; the split's two prefetched tiles use
// the next line's split scroll. The first line's first three tiles are
// fetched before the flag is set, so no split applies there.
class Mmc5 final : public Mapper {
public:
    explicit Mmc5(const Cartridge& cart) : Mapper(cart) {
        // 64 KB covers every board's RAM layout (the wiki's advice) when
        // the header can't say how much there is.
        if (!cart.nes2) prg_ram_.assign(64 * 1024, 0);
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x6000) {
            if (addr == 0xFFFA || addr == 0xFFFB) {   // the NMI vector: vblank
                leave_frame();
                line_ = 0;
                irq_pending_ = false;
            }
            const int64_t at = prg_offset(addr);
            if (at == kOpen) return open_bus;
            const uint8_t v = at < 0 ? prg_ram_[size_t(-at - 1)] : prg_[size_t(at)];
            if (pcm_read_mode_ && addr >= 0x8000 && addr < 0xC000) pcm_input(v);
            return v;
        }
        if (addr == 0x5204) {
            const uint8_t r = uint8_t((irq_pending_ ? 0x80 : 0) | (in_frame_ ? 0x40 : 0));
            irq_pending_ = false;
            return r;
        }
        if (addr == 0x5010) {
            // Bit 0 0: a letterless MMC5 (the MMC5A's extras aren't here).
            const uint8_t r = (pcm_irq_ && pcm_irq_enabled_) ? 0x80 : 0x00;
            pcm_irq_ = false;
            return r;
        }
        return peek_registers(addr, open_bus);
    }
    uint8_t cpu_peek(uint16_t addr) override {
        if (addr >= 0x6000) {
            const int64_t at = prg_offset(addr);
            if (at == kOpen) return 0;
            return at < 0 ? prg_ram_[size_t(-at - 1)] : prg_[size_t(at)];
        }
        if (addr == 0x5204) return uint8_t((irq_pending_ ? 0x80 : 0) | (in_frame_ ? 0x40 : 0));
        if (addr == 0x5010) return (pcm_irq_ && pcm_irq_enabled_) ? 0x80 : 0x00;
        return peek_registers(addr, 0);
    }

    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr >= 0x6000) {
            const int64_t at = prg_offset(addr);
            if (at < 0 && at != kOpen && ram_protect_[0] == 2 && ram_protect_[1] == 1)
                prg_ram_[size_t(-at - 1)] = v;
            return;
        }
        if (addr >= 0x5C00) {
            if (exram_mode_ == 2 || (exram_mode_ < 2 && in_frame_)) exram_[addr & 0x3FF] = v;
            return;
        }
        if (addr >= 0x5120 && addr <= 0x512B) {
            chr_regs_[addr - 0x5120] = uint16_t(v | (chr_high_ & 3) << 8);
            last_set_b_ = addr >= 0x5128;
            return;
        }
        if (addr >= 0x5113 && addr <= 0x5117) {
            prg_regs_[addr - 0x5113] = v;
            return;
        }
        if (addr >= 0x5000 && addr <= 0x5007) {
            pulse_[(addr >> 2) & 1].write(addr & 3, v);
            return;
        }
        switch (addr) {
        case 0x5010:
            pcm_irq_enabled_ = v & 0x80;
            pcm_read_mode_ = v & 0x01;
            break;
        case 0x5011:
            if (!pcm_read_mode_) pcm_input(v);
            break;
        case 0x5015:
            for (int i = 0; i < 2; ++i) {
                pulse_[i].enabled = (v >> i) & 1;
                if (!pulse_[i].enabled) pulse_[i].length = 0;
            }
            break;
        case 0x5100: prg_mode_ = v & 3; break;
        case 0x5101: chr_mode_ = v & 3; break;
        case 0x5102: ram_protect_[0] = v & 3; break;
        case 0x5103: ram_protect_[1] = v & 3; break;
        case 0x5104: exram_mode_ = v & 3; break;
        case 0x5105: nt_map_ = v; break;
        case 0x5106: fill_tile_ = v; break;
        case 0x5107: fill_attr_ = v & 3; break;
        case 0x5130: chr_high_ = v & 3; break;
        case 0x5200: split_ = v; break;
        case 0x5201: split_scroll_ = v; break;
        case 0x5202: split_bank_ = v; break;
        case 0x5203: irq_line_ = v; break;
        case 0x5204: irq_enabled_ = v & 0x80; break;
        case 0x5205: mul_[0] = v; break;
        case 0x5206: mul_[1] = v; break;
        default: break;
        }
    }

    void ppu_register_write(uint16_t addr, uint8_t v) override {
        if (addr == 0x2000) {
            tall_sprites_ = v & 0x20;
        } else if (addr == 0x2001) {
            substitute_ = v & 0x18;
            if (!substitute_) leave_frame();
        }
    }

    void cpu_cycle() override {
        if (idle_ && --idle_ == 0) leave_frame();
        // Pulse timers count every other CPU cycle, as the APU's.
        audio_odd_ = !audio_odd_;
        if (audio_odd_) {
            for (AudioPulse& p : pulse_) {
                if (p.timer) {
                    --p.timer;
                } else {
                    p.timer = p.period;
                    p.step = uint8_t((p.step - 1) & 7);
                }
            }
        }
        if (++frame_divider_ == kFrameDivider) {
            frame_divider_ = 0;
            for (AudioPulse& p : pulse_) p.clock_frame();
        }
    }
    bool irq() const override {
        return (irq_enabled_ && irq_pending_) || (pcm_irq_enabled_ && pcm_irq_);
    }

    bool has_audio() const override { return true; }
    float take_audio_delta() override {
        const unsigned pulses = pulse_[0].output() + pulse_[1].output();
        const float level = -(Apu::pulse_mix(pulses) + Apu::tnd_mix(127) * float(pcm_) / 127.0f);
        const float delta = level - audio_level_;
        audio_level_ = level;
        return delta;
    }

    // Nametables.
    unsigned nt_page(unsigned quadrant) const override {
        const unsigned m = (nt_map_ >> (quadrant * 2)) & 3;
        return m < 2 ? m : kBoardNametable + (m - 2);
    }
    bool board_nametables() const override { return true; }

    uint8_t nt_read(uint16_t addr, uint8_t ciram) override {
        saw_read(addr);
        const unsigned offset = addr & 0x3FF;
        const bool attribute = offset >= 0x3C0;
        if (!attribute) begin_tile(offset);
        switch (tile_) {
        case Tile::Split: {
            const unsigned col = column_ & 31;
            if (!attribute) return exram_[(tile_y_ >> 3) * 32 + col];
            const uint8_t at = exram_[0x3C0 + (tile_y_ >> 5) * 8 + (col >> 2)];
            return palette_byte((at >> (((tile_y_ >> 2) & 4) | (col & 2))) & 3);
        }
        case Tile::Extended:
            if (attribute) return palette_byte(ext_ >> 6);
            break;
        default: break;
        }
        return nt_data(addr, ciram);
    }
    void nt_write(uint16_t addr, uint8_t v) override {
        if (nt_page((addr >> 10) & 3) == kBoardNametable && exram_mode_ < 2) exram_[addr & 0x3FF] = v;
    }
    uint8_t nt_peek(uint16_t addr) const override { return nt_data(addr, 0); }

    // Pattern tables.
    uint8_t chr_read(uint16_t addr) override {
        saw_read(addr);
        return chr_[chr_physical(addr)];
    }
    void chr_write(uint16_t addr, uint8_t v) override {
        if (chr_is_ram_) chr_[chr_physical(addr)] = v;
    }
    uint32_t chr_physical(uint16_t addr) const override {
        addr &= 0x1FFF;
        size_t at;
        switch (tile_) {
        case Tile::Split:
            at = size_t(split_bank_) * 0x1000 + ((addr & 0xFF8) | (tile_y_ & 7));
            break;
        case Tile::Extended:
            at = size_t((chr_high_ & 3) << 6 | (ext_ & 0x3F)) * 0x1000 + (addr & 0xFFF);
            break;
        case Tile::Sprite:
            at = chr_bank_offset(addr, false);
            break;
        default:
            // 8x16 sprites: the background takes set B while in frame, and
            // the set last written outside. (Leaving rendering off drops
            // the frame, so in frame implies $2001 has it on.)
            at = chr_bank_offset(addr, tall_sprites_ && (in_frame_ || last_set_b_));
            break;
        }
        return uint32_t(at % chr_.size());
    }

    void serialize(State& s) override {
        Mapper::serialize(s);
        s(exram_)(prg_mode_)(chr_mode_)(ram_protect_)(exram_mode_)(nt_map_)(fill_tile_)(fill_attr_)
         (prg_regs_)(chr_regs_)(chr_high_)(last_set_b_)(split_)(split_scroll_)(split_bank_)
         (irq_line_)(irq_enabled_)(irq_pending_)(mul_)(tall_sprites_)(substitute_);
        s(in_frame_)(line_)(idle_)(last_addr_)(matches_)(detect_next_)(fetch_)(split_y_)(tile_)
         (column_)(tile_y_)(ext_);
        for (AudioPulse& p : pulse_)
            s(p.duty)(p.step)(p.period)(p.timer)(p.loop)(p.constant)(p.volume)(p.start)(p.divider)
             (p.decay)(p.length)(p.enabled);
        s(audio_odd_)(frame_divider_)(pcm_)(pcm_read_mode_)(pcm_irq_enabled_)(pcm_irq_)(audio_level_);
    }

private:
    static constexpr int64_t kOpen = INT64_MIN;
    static constexpr uint16_t kFrameDivider = 7424;   // CPU cycles a 241 Hz tick

    // A pulse channel: the APU's without sweep.
    struct AudioPulse {
        uint8_t duty = 0, step = 0;
        uint16_t period = 0, timer = 0;
        bool loop = false, constant = false;   // loop is also the length halt
        uint8_t volume = 0;
        bool start = false;
        uint8_t divider = 0, decay = 0;
        uint8_t length = 0;
        bool enabled = false;

        void write(unsigned reg, uint8_t v) {
            // As the APU's length table; the MMC5's has bit 0 always 0,
            // which the APU's values already have.
            static constexpr uint8_t kLength[32] = {
                10, 254, 20, 2,  40, 4,  80, 6,  160, 8,  60, 10, 14, 12, 26, 14,
                12, 16,  24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30,
            };
            switch (reg) {
            case 0:
                duty = uint8_t(v >> 6);
                loop = v & 0x20;
                constant = v & 0x10;
                volume = v & 0x0F;
                break;
            case 2: period = uint16_t((period & 0x700) | v); break;
            case 3:
                period = uint16_t((period & 0xFF) | (v & 7) << 8);
                if (enabled) length = kLength[v >> 3];
                step = 0;
                start = true;
                break;
            default: break;   // reg 1: no sweep unit
            }
        }
        void clock_frame() {
            if (start) {
                start = false;
                decay = 15;
                divider = volume;
            } else if (divider == 0) {
                divider = volume;
                if (decay) --decay;
                else if (loop) decay = 15;
            } else {
                --divider;
            }
            if (length && !loop) --length;
        }
        uint8_t output() const {
            static constexpr uint8_t kDuty[4][8] = {   // as the APU's
                {0, 1, 0, 0, 0, 0, 0, 0},
                {0, 1, 1, 0, 0, 0, 0, 0},
                {0, 1, 1, 1, 1, 0, 0, 0},
                {1, 0, 0, 1, 1, 1, 1, 1},
            };
            if (!length || !kDuty[duty][step]) return 0;
            return constant ? volume : decay;
        }
    };
    static constexpr uint16_t kNoAddress = 0xFFFF;   // above the PPU's 14 bits
    enum class Tile : uint8_t { Normal, Sprite, Extended, Split };

    static uint8_t palette_byte(unsigned p) { return uint8_t((p & 3) * 0x55); }
    static uint8_t next_split_y(uint8_t y) { return y == 239 ? 0 : uint8_t(y + 1); }

    // A byte for the PCM DAC; $00 raises the IRQ flag instead.
    void pcm_input(uint8_t v) {
        if (v == 0) {
            pcm_irq_ = true;
        } else {
            pcm_ = v;
            pcm_irq_ = false;
        }
    }

    uint8_t peek_registers(uint16_t addr, uint8_t open_bus) const {
        if (addr == 0x5015)
            return uint8_t((pulse_[0].length ? 1 : 0) | (pulse_[1].length ? 2 : 0) | (open_bus & 0xFC));
        if (addr >= 0x5C00) return exram_mode_ >= 2 ? exram_[addr & 0x3FF] : open_bus;
        if (addr == 0x5205) return uint8_t(mul_[0] * mul_[1]);
        if (addr == 0x5206) return uint8_t((mul_[0] * mul_[1]) >> 8);
        return open_bus;
    }

    // Where CPU `addr` ($6000-$FFFF) lands: a PRG ROM offset (>= 0), a PRG
    // RAM offset o as -(o + 1), or kOpen.
    int64_t prg_offset(uint16_t addr) const {
        unsigned reg;
        unsigned size;   // in 8 KB units
        bool rom;
        if (addr < 0x8000) {
            reg = prg_regs_[0], size = 1, rom = false;
        } else {
            switch (prg_mode_) {
            case 0: reg = prg_regs_[4], size = 4; break;
            case 1: reg = addr < 0xC000 ? prg_regs_[2] : prg_regs_[4], size = 2; break;
            case 2:
                if (addr < 0xC000) reg = prg_regs_[2], size = 2;
                else reg = prg_regs_[addr < 0xE000 ? 3 : 4], size = 1;
                break;
            default: reg = prg_regs_[1 + ((addr - 0x8000) >> 13)], size = 1; break;
            }
            rom = addr >= 0xE000 || (prg_mode_ == 0) || (prg_mode_ == 1 && addr >= 0xC000) ||
                  (reg & 0x80);
        }
        const unsigned bank = (reg & 0x7F & ~(size - 1)) | ((addr >> 13) & (size - 1));
        if (rom) {
            if (prg_.empty()) return kOpen;
            return int64_t((size_t(bank) * 0x2000 + (addr & 0x1FFF)) % prg_.size());
        }
        const int64_t page = ram_page(bank & 7);
        if (page < 0) return kOpen;
        return -(page * 0x2000 + (addr & 0x1FFF)) - 1;
    }

    // The 8 KB page of prg_ram_ for RAM bank 0-7, or -1 for open bus. Bit
    // 2 picks one of two chips, bits 0-1 the page in a 32 KB chip: 8 KB
    // (EKROM) and 32 KB (EWROM) boards have only the first chip, 16 KB
    // (ETROM) two 8 KB chips.
    int64_t ram_page(unsigned bank) const {
        switch (prg_ram_.size()) {
        case 0: return -1;
        case 0x2000: return (bank & 4) ? -1 : 0;
        case 0x4000: return (bank >> 2) & 1;
        case 0x8000: return (bank & 4) ? -1 : bank & 3;
        default: return int64_t(bank % (prg_ram_.size() / 0x2000));
        }
    }

    size_t chr_bank_offset(uint16_t addr, bool set_b) const {
        const uint16_t* r = set_b ? chr_regs_ + 8 : chr_regs_;
        // Set B covers 4 KB, mirrored in both halves.
        switch (chr_mode_) {
        case 0: return size_t(r[set_b ? 3 : 7]) * 0x2000 + addr;
        case 1: return size_t(r[set_b ? 3 : (addr >> 12) * 4 + 3]) * 0x1000 + (addr & 0xFFF);
        case 2: {
            const unsigned i = addr >> 11;
            return size_t(r[set_b ? (i & 1) * 2 + 1 : i * 2 + 1]) * 0x800 + (addr & 0x7FF);
        }
        default: {
            const unsigned i = addr >> 10;
            return size_t(r[set_b ? (i & 3) : i]) * 0x400 + (addr & 0x3FF);
        }
        }
    }

    // A nametable byte by $5105, without split or extended attributes.
    uint8_t nt_data(uint16_t addr, uint8_t ciram) const {
        const unsigned offset = addr & 0x3FF;
        switch ((nt_map_ >> (((addr >> 10) & 3) * 2)) & 3) {
        case 2: return exram_mode_ < 2 ? exram_[offset] : 0;
        case 3: return offset < 0x3C0 ? fill_tile_ : palette_byte(fill_attr_);
        default: return ciram;
        }
    }

    // Every PPU read: scanline detection and the fetch count.
    void saw_read(uint16_t addr) {
        idle_ = 3;
        if (fetch_ < 0xFFFF) ++fetch_;
        if (detect_next_) {
            detect_next_ = false;
            if (!in_frame_) {
                in_frame_ = true;
                line_ = 0;
                irq_pending_ = false;
                split_y_ = split_scroll_;
            } else {
                ++line_;
                if (line_ == irq_line_ && irq_line_ != 0) irq_pending_ = true;
                split_y_ = next_split_y(split_y_);
            }
        }
        if ((addr & 0x3000) == 0x2000 && addr == last_addr_) {
            if (++matches_ == 2) {
                detect_next_ = true;
                fetch_ = 0;   // the line's first tile fetch
            }
        } else {
            matches_ = 0;
        }
        last_addr_ = addr;
    }

    // A nametable (not attribute) fetch: what kind of tile follows.
    void begin_tile(unsigned offset) {
        tile_ = Tile::Normal;
        if (!substitute_) return;
        if (in_frame_) {
            if (fetch_ >= 128 && fetch_ < 160) {
                tile_ = Tile::Sprite;
                return;
            }
            // Fetches 0-127 are this line's tiles 2-33; 160-167 the next
            // line's tiles 0-1. Fetch 0 comes before the line's detection.
            const bool next_line = fetch_ == 0 || (fetch_ >= 160 && fetch_ < 168);
            if (fetch_ < 168) {
                column_ = uint8_t(fetch_ < 128 ? (fetch_ >> 2) + 2 : (fetch_ - 160) >> 2);
                const unsigned threshold = split_ & 0x1F;
                const bool inside = (split_ & 0x40) ? column_ >= threshold : column_ < threshold;
                if ((split_ & 0x80) && exram_mode_ < 2 && inside) {
                    tile_ = Tile::Split;
                    tile_y_ = next_line ? next_split_y(split_y_) : split_y_;
                    return;
                }
            }
        }
        if (exram_mode_ == 1) {
            tile_ = Tile::Extended;
            ext_ = exram_[offset];
        }
    }

    // Also forgets the last address read, so the next run of three
    // matching reads starts afresh (the wiki's pseudocode): a frame can't
    // begin on the pre-render line because v hasn't moved since line 239.
    void leave_frame() {
        in_frame_ = false;
        last_addr_ = kNoAddress;
        tile_ = Tile::Normal;
    }

    uint8_t exram_[1024] = {};
    uint8_t prg_mode_ = 3, chr_mode_ = 0;
    uint8_t ram_protect_[2] = {1, 2};
    uint8_t exram_mode_ = 3;
    uint8_t nt_map_ = 0, fill_tile_ = 0, fill_attr_ = 0;
    uint8_t prg_regs_[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF};   // $5113-$5117
    uint16_t chr_regs_[12] = {};                             // $5120-$512B
    uint8_t chr_high_ = 0;
    bool last_set_b_ = false;
    uint8_t split_ = 0, split_scroll_ = 0, split_bank_ = 0;
    uint8_t irq_line_ = 0;
    bool irq_enabled_ = false, irq_pending_ = false;
    uint8_t mul_[2] = {0xFF, 0xFF};
    bool tall_sprites_ = false, substitute_ = false;   // snooped $2000 bit 5, $2001 bits 3-4

    // PPU tracking.
    bool in_frame_ = false;
    uint8_t line_ = 0;
    uint8_t idle_ = 0;             // CPU cycles left before in-frame drops
    uint16_t last_addr_ = kNoAddress;
    uint8_t matches_ = 0;
    bool detect_next_ = false;
    uint16_t fetch_ = 0xFFFF;      // reads since the line's first tile fetch
    uint8_t split_y_ = 0;          // this line's split scroll
    Tile tile_ = Tile::Normal;     // the tile being fetched
    uint8_t column_ = 0, tile_y_ = 0, ext_ = 0;

    // Sound.
    AudioPulse pulse_[2];
    bool audio_odd_ = false;
    uint16_t frame_divider_ = 0;
    uint8_t pcm_ = 0;   // power-on value is random on hardware
    bool pcm_read_mode_ = false, pcm_irq_enabled_ = false, pcm_irq_ = false;
    float audio_level_ = 0.0f;   // last level handed to the APU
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
    case 5: return std::make_unique<Mmc5>(cart);
    case 7: return std::make_unique<Axrom>(cart);
    case 9: return std::make_unique<Mmc2>(cart, false);
    case 10: return std::make_unique<Mmc2>(cart, true);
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
