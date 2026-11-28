#include "core/console.h"

namespace nespire {

bool Console::load(const Cartridge& cart, std::string& error) {
    mapper_ = create_mapper(cart, error);
    if (!mapper_) return false;
    ppu_.attach(mapper_.get());
    power();
    return true;
}

void Console::power() {
    cpu_ = Cpu();   // starts in its reset sequence
    ppu_.power();
    apu_.power();
    ram_.fill(0);
    open_bus_ = 0;
    shift_[0] = shift_[1] = 0;
    strobe_ = false;
    dma_pending_ = false;
    cycles_ = 0;
}

void Console::reset() {
    cpu_.reset();
    ppu_.reset();
    apu_.reset();
    dma_pending_ = false;
}

void Console::run_frame() {
    if (!mapper_) return;
    while (!ppu_.take_frame_ready()) cycle();
}

uint8_t Console::peek(uint16_t addr) {
    if (addr < 0x2000) return ram_[addr & 0x7FF];
    if (addr >= 0x4020) return mapper_->cpu_peek(addr);
    return 0;
}

void Console::clock_devices(int dots) {
    for (int i = 0; i < dots; ++i) ppu_.step();
}

void Console::cycle() {
    if (apu_.dmc_dma_request()) {
        // Approximate: the real DMA waits for a CPU read cycle and takes
        // 3-4 cycles depending on alignment (and repeats the halted read).
        idle_cycle();
        idle_cycle();
        idle_cycle();
        dmc_dma();
    }
    if (dma_pending_) oam_dma();

    const BusAccess acc = cpu_.tick();
    clock_devices(ppu_dots_before_access);
    if (acc.read) cpu_.set_data(read(acc.addr));
    else write(acc.addr, acc.data);
    clock_devices(3 - ppu_dots_before_access);
    mapper_->cpu_cycle();
    // The CPU sees an APU interrupt one cycle after a $4015 read would:
    // take the line from before this cycle's APU clock. (Measured by
    // cpu_interrupts_v2 and apu_test together.)
    const bool apu_irq = apu_.irq();
    apu_.clock();
    ++cycles_;

    // The CPU samples these at its next tick.
    cpu_.set_nmi(ppu_.nmi_line());
    cpu_.set_irq(mapper_->irq() || apu_irq);
}

void Console::idle_cycle() {
    clock_devices(3);
    mapper_->cpu_cycle();
    apu_.clock();
    ++cycles_;
}

// One cycle that reads the DMC's next sample byte over the bus.
void Console::dmc_dma() {
    clock_devices(ppu_dots_before_access);
    const uint8_t v = read(apu_.dmc_dma_address());
    clock_devices(3 - ppu_dots_before_access);
    mapper_->cpu_cycle();
    apu_.dmc_dma_load(v);
    apu_.clock();
    ++cycles_;
}

// $4014: the CPU halts while 256 bytes are copied to OAM, one read and one
// write per byte, after one halt cycle and one more to align to a read
// cycle when the DMA starts on an odd cycle.
void Console::oam_dma() {
    dma_pending_ = false;
    idle_cycle();
    if (cycles_ & 1) idle_cycle();
    for (int i = 0; i < 256; ++i) {
        // A DMC fetch during OAM DMA costs about 2 cycles (approximate).
        if (apu_.dmc_dma_request()) {
            idle_cycle();
            dmc_dma();
        }
        clock_devices(ppu_dots_before_access);
        const uint8_t v = read(uint16_t(dma_page_ << 8 | i));
        clock_devices(3 - ppu_dots_before_access);
        mapper_->cpu_cycle();
        apu_.clock();
        ++cycles_;
        clock_devices(ppu_dots_before_access);
        ppu_.write_oam_dma(v);
        clock_devices(3 - ppu_dots_before_access);
        mapper_->cpu_cycle();
        apu_.clock();
        ++cycles_;
    }
    cpu_.set_nmi(ppu_.nmi_line());
}

uint8_t Console::read(uint16_t addr) {
    uint8_t v;
    if (addr < 0x2000) {
        v = ram_[addr & 0x7FF];
    } else if (addr < 0x4000) {
        v = ppu_.read_register(addr);
    } else if (addr == 0x4016 || addr == 0x4017) {
        const int port = addr & 1;
        if (strobe_) shift_[port] = buttons_[port];
        const uint8_t bit = shift_[port] & 1;
        shift_[port] = uint8_t(0x80 | (shift_[port] >> 1));   // then 1s, as official pads
        v = uint8_t((open_bus_ & 0xE0) | bit);
    } else if (addr == 0x4015) {
        // Internal to the 2A03: the external data bus (open bus) keeps its value.
        return apu_.read_status(open_bus_);
    } else if (addr < 0x4020) {
        v = open_bus_;
    } else {
        v = mapper_->cpu_read(addr, open_bus_);
    }
    open_bus_ = v;
    return v;
}

void Console::write(uint16_t addr, uint8_t v) {
    open_bus_ = v;
    if (addr < 0x2000) {
        ram_[addr & 0x7FF] = v;
    } else if (addr < 0x4000) {
        ppu_.write_register(addr, v);
    } else if (addr < 0x4014 || addr == 0x4015 || addr == 0x4017) {
        apu_.write(addr, v);
    } else if (addr == 0x4014) {
        dma_page_ = v;
        dma_pending_ = true;
    } else if (addr == 0x4016) {
        strobe_ = (v & 1) != 0;
        if (strobe_) {
            shift_[0] = buttons_[0];
            shift_[1] = buttons_[1];
        }
    } else if (addr >= 0x4020) {
        mapper_->cpu_write(addr, v);
    }
}

}  // namespace nespire
