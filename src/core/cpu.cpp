#define CHIPS_IMPL
#include "core/cpu.h"

namespace nespire {

Cpu::Cpu() {
    m6502_desc_t desc{};
    desc.bcd_disabled = true;  // the 2A03 has no decimal mode
    pins_ = m6502_init(&cpu_, &desc);
}

BusAccess Cpu::tick() {
    pins_ = m6502_tick(&cpu_, pins_);
    BusAccess acc;
    acc.addr = M6502_GET_ADDR(pins_);
    acc.read = (pins_ & M6502_RW) != 0;
    acc.data = M6502_GET_DATA(pins_);
    acc.sync = (pins_ & M6502_SYNC) != 0;
    return acc;
}

void Cpu::set_irq(bool on) {
    if (on) pins_ |= M6502_IRQ; else pins_ &= ~M6502_IRQ;
}

void Cpu::set_nmi(bool on) {
    if (on) pins_ |= M6502_NMI; else pins_ &= ~M6502_NMI;
}

void Cpu::reset() { pins_ |= M6502_RES; }

void Cpu::force_fetch(uint16_t pc, uint8_t opcode) {
    pins_ = M6502_SYNC | M6502_RW;
    M6502_SET_ADDR(pins_, pc);
    M6502_SET_DATA(pins_, opcode);
    m6502_set_pc(&cpu_, pc);
}

void Cpu::set_registers(uint8_t a, uint8_t x, uint8_t y, uint8_t s, uint8_t p) {
    m6502_set_a(&cpu_, a);
    m6502_set_x(&cpu_, x);
    m6502_set_y(&cpu_, y);
    m6502_set_s(&cpu_, s);
    // m6502.h keeps B and the unused bit set in P (PHP and BRK push them as
    // they are), so a P loaded from outside must have them set too.
    m6502_set_p(&cpu_, p | M6502_BF | M6502_XF);
}

}  // namespace nespire
