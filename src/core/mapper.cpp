#include "core/mapper.h"

namespace nespire {

Mapper::Mapper(const Cartridge& cart)
    : prg_(cart.prg), chr_(cart.chr), battery_(cart.battery), mirroring_(cart.mirroring) {
    if (chr_.empty()) {
        chr_is_ram_ = true;
        chr_.assign(cart.chr_ram_size ? cart.chr_ram_size : 8192, 0);
    }
    prg_ram_.assign(cart.prg_ram_size, 0);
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

private:
    uint8_t bank_ = 0;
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
class Mmc3 final : public Mapper {
public:
    explicit Mmc3(const Cartridge& cart)
        : Mapper(cart),
          alt_irq_(cart.nes2 && cart.submapper == 4),
          // iNES 1.0 headers can't tell MMC3 from MMC6 (StarTropics), whose
          // RAM protect bits differ; leave RAM open there, as most
          // emulators do. NES 2.0 submapper 0 gets real $A001 behaviour.
          ram_protect_(cart.nes2 && cart.submapper == 0) {
        if (prg_ram_.empty()) prg_ram_.assign(8192, 0);
        prg_banks_ = unsigned(prg_.size() / 0x2000);
        chr_banks_ = unsigned(chr_.size() / 0x400);
        if (!prg_banks_) prg_banks_ = 1;
        if (!chr_banks_) chr_banks_ = 1;
    }

    uint8_t cpu_read(uint16_t addr, uint8_t open_bus) override {
        if (addr >= 0x8000) return prg_[prg_physical(addr)];
        if (addr >= 0x6000) {
            if (ram_protect_ && !ram_enabled_) return open_bus;
            return prg_ram_[(addr - 0x6000) % prg_ram_.size()];
        }
        return open_bus;
    }
    uint8_t cpu_peek(uint16_t addr) override {
        if (addr >= 0x8000) return prg_[prg_physical(addr)];
        if (addr >= 0x6000) return prg_ram_[(addr - 0x6000) % prg_ram_.size()];
        return 0;
    }

    void cpu_write(uint16_t addr, uint8_t v) override {
        if (addr < 0x6000) return;
        if (addr < 0x8000) {
            if (!ram_protect_ || (ram_enabled_ && !ram_write_protect_))
                prg_ram_[(addr - 0x6000) % prg_ram_.size()] = v;
            return;
        }
        const bool odd = addr & 1;
        switch (addr & 0xE000) {
        case 0x8000:
            if (odd) regs_[select_ & 7] = v;
            else select_ = v;
            break;
        case 0xA000:
            if (odd) {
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

    const bool alt_irq_;
    const bool ram_protect_;
    unsigned prg_banks_ = 1, chr_banks_ = 1;

    uint8_t select_ = 0;
    uint8_t regs_[8] = {0, 2, 4, 5, 6, 7, 0, 1};
    bool ram_enabled_ = true, ram_write_protect_ = false;

    uint8_t latch_ = 0, counter_ = 0;
    bool reload_ = false, irq_enabled_ = false, irq_ = false;
    bool a12_ = false;
    uint64_t a12_low_since_ = 0;
};

}  // namespace

std::unique_ptr<Mapper> create_mapper(const Cartridge& cart, std::string& error) {
    switch (cart.mapper) {
    case 0: return std::make_unique<Nrom>(cart);
    case 3: return std::make_unique<Cnrom>(cart);
    case 4: return std::make_unique<Mmc3>(cart);
    default:
        error = "mapper " + std::to_string(cart.mapper) + " is not supported yet";
        return nullptr;
    }
}

}  // namespace nespire
