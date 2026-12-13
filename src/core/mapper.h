// Cartridge boards. A mapper owns the cartridge's memory (PRG ROM/RAM,
// CHR ROM/RAM) and decides what the CPU and the PPU see where.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/cartridge.h"
#include "core/state.h"

namespace nespire {

class Mapper {
public:
    explicit Mapper(const Cartridge& cart);
    virtual ~Mapper() = default;

    // CPU $4020-$FFFF. `open_bus` is returned where nothing drives the bus.
    virtual uint8_t cpu_read(uint16_t addr, uint8_t open_bus) = 0;
    virtual void cpu_write(uint16_t addr, uint8_t v) = 0;
    // Side-effect-free read, for debuggers and the test runner.
    virtual uint8_t cpu_peek(uint16_t addr) { return cpu_read(addr, 0); }

    // PPU $0000-$1FFF (pattern tables).
    virtual uint8_t chr_read(uint16_t addr) { return chr_[addr & 0x1FFF]; }
    virtual void chr_write(uint16_t addr, uint8_t v) {
        if (chr_is_ram_) chr_[addr & 0x1FFF] = v;
    }
    // Where PPU address `addr` ($0000-$1FFF) lands in chr(), with the
    // current banking. The frame log uses it as a tile's identity.
    virtual uint32_t chr_physical(uint16_t addr) const { return addr & 0x1FFF; }
    const std::vector<uint8_t>& chr() const { return chr_; }
    // Which 1 KB page of nametable memory each quadrant ($2000, $2400,
    // $2800, $2C00) uses: 0-1 are the console's CIRAM, 2-3 the extra RAM of
    // four-screen boards.
    virtual unsigned nt_page(unsigned quadrant) const;

    // Every PPU bus address (MMC3 watches A12; MMC2/MMC4 latch on tiles),
    // with the PPU's running dot count, for boards that time the bus.
    virtual void ppu_address(uint16_t /*addr*/, uint64_t /*dot*/) {}
    // Once per rendered line (visible and pre-render) at dot 256, while
    // rendering is on: the HSYNC clock some boards count lines with.
    virtual void hblank() {}
    // Once per CPU cycle, for boards with cycle-counting IRQs.
    virtual void cpu_cycle() {}
    virtual bool irq() const { return false; }

    // The VT02/VT03 chip's registers at $2010-$201F (mirrored every $20 up
    // to $3FFF); the console sends that range here instead of to the PPU
    // when has_vt_registers() is true. OneBus boards hold them. So does any
    // other board in a VT console's cartridge slot (an NES 2.0 image with a
    // VT console type): the base class keeps them for it (vt_slot_).
    virtual bool has_vt_registers() const { return vt_slot_; }
    virtual uint8_t vt_read(uint16_t addr, uint8_t open_bus) {
        const unsigned i = addr & 0xF;
        return vt_slot_ && i <= 0xA ? slot_vt_[i] : open_bus;
    }
    virtual void vt_write(uint16_t addr, uint8_t v) {
        const unsigned i = addr & 0xF;
        if (vt_slot_ && i <= 0xA) slot_vt_[i] = v;
    }
    // A VT PPU's pattern fetch ($0000-$1FFF), which the chip addresses by
    // its video modes: `sprite` says which unit fetches, `high` asks for
    // planes 2-3 of a 16-colour row, `ext` holds the extra address bits the
    // extended modes use (background: the attribute's palette; sprites: OAM
    // attribute bits 2-4). The PPU has already put `addr` on the bus.
    // The base class gives what a cartridge slot sees (mapper.cpp).
    virtual uint8_t vt_pattern_read(uint16_t addr, bool sprite, bool high, unsigned ext);

    // Board registers and RAM. Overrides call the base first.
    virtual void serialize(State& s);

    std::vector<uint8_t>& prg_ram() { return prg_ram_; }
    bool battery() const { return battery_; }

protected:
    std::vector<uint8_t> prg_;
    std::vector<uint8_t> chr_;
    std::vector<uint8_t> prg_ram_;
    bool chr_is_ram_ = false;
    bool battery_ = false;
    Mirroring mirroring_;
    bool vt_slot_ = false;      // a board other than OneBus in a VT console
    uint8_t slot_vt_[11] = {};  // its $2010-$201A
};

// Returns null and sets `error` for boards that aren't supported.
std::unique_ptr<Mapper> create_mapper(const Cartridge& cart, std::string& error);

}  // namespace nespire
