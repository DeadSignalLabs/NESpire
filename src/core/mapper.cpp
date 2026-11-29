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

}  // namespace

std::unique_ptr<Mapper> create_mapper(const Cartridge& cart, std::string& error) {
    switch (cart.mapper) {
    case 0: return std::make_unique<Nrom>(cart);
    case 3: return std::make_unique<Cnrom>(cart);
    default:
        error = "mapper " + std::to_string(cart.mapper) + " is not supported yet";
        return nullptr;
    }
}

}  // namespace nespire
