// The 2A03 CPU: a 6502 without decimal mode, stepped one cycle at a time.
//
// Thin wrapper over floooh's m6502.h. Each tick() runs one CPU cycle and
// returns the bus access that cycle makes; the caller performs it (reads by
// calling set_data()). That keeps dummy reads and writes visible to the bus,
// which the PPU and mappers depend on.
#pragma once

#include <cstdint>

#include "chips/m6502.h"
#include "core/state.h"

namespace nespire {

struct BusAccess {
    uint16_t addr;
    bool read;      // false = write
    uint8_t data;   // value to write; for reads, fill in with set_data()
    bool sync;      // this read is an opcode fetch
};

class Cpu {
public:
    Cpu();

    // Run one CPU cycle and return the bus access it makes.
    BusAccess tick();
    // Provide the value read by the access tick() just returned.
    void set_data(uint8_t v) { M6502_SET_DATA(pins_, v); }

    void set_irq(bool on);
    void set_nmi(bool on);
    void reset();

    // Jump to `pc` as if an opcode fetch from there had just happened.
    // `opcode` must be the byte at `pc`. Used by tests and by debuggers.
    void force_fetch(uint16_t pc, uint8_t opcode);

    uint16_t pc() { return m6502_pc(&cpu_); }
    uint8_t a() { return m6502_a(&cpu_); }
    uint8_t x() { return m6502_x(&cpu_); }
    uint8_t y() { return m6502_y(&cpu_); }
    uint8_t s() { return m6502_s(&cpu_); }
    uint8_t p() { return m6502_p(&cpu_); }
    void set_registers(uint8_t a, uint8_t x, uint8_t y, uint8_t s, uint8_t p);

    void serialize(State& s);

private:
    m6502_t cpu_{};
    uint64_t pins_ = 0;
};

}  // namespace nespire
