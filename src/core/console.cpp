#include "core/console.h"

namespace nespire {

bool Console::load(const Cartridge& cart, std::string& error) {
    mapper_ = create_mapper(cart, error);
    if (!mapper_) return false;
    state_tag_ = uint32_t(cart.mapper) | uint32_t(cart.submapper) << 12 |
                 uint32_t(cart.prg.size() / 0x4000) << 16;
    vt_ = mapper_->has_vt_registers();
    board_audio_ = mapper_->has_audio();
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
    pad_read_[0] = pad_read_[1] = pad_pending_ = false;
    strobe_ = false;
    dma_halt_ = dmc_dummy_ = dmc_dma_ = oam_dma_ = false;
    cycles_ = 0;
}

void Console::reset() {
    cpu_.reset();
    ppu_.reset();
    apu_.reset();
    dma_halt_ = dmc_dummy_ = dmc_dma_ = oam_dma_ = false;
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

// The rest of a CPU cycle after its bus access.
inline void Console::end_cycle() {
    if (board_audio_) apu_.add_board_delta(mapper_->take_audio_delta());
    apu_.clock();
    ++cycles_;
    if (!dmc_dma_ && apu_.dmc_dma_request()) {
        // The DMC wants a sample byte: halt, a dummy cycle, then a read on
        // the next get cycle.
        dmc_dma_ = true;
        dma_halt_ = true;
        dmc_dummy_ = true;
    }
}

void Console::cycle() {
    const BusAccess acc = cpu_.tick();
    // DMA can only take the bus from a read; a write cycle goes ahead.
    if (acc.read && dma_halt_) run_dma(acc.addr);

    clock_devices(ppu_dots_before_access);
    if (acc.read) cpu_.set_data(read(acc.addr));
    else write(acc.addr, acc.data);
    clock_devices(3 - ppu_dots_before_access);
    mapper_->cpu_cycle();
    // The CPU sees an APU interrupt one cycle after a $4015 read would:
    // take the line from before this cycle's APU clock. (Measured by
    // cpu_interrupts_v2 and apu_test together.)
    const bool apu_irq = apu_.irq();
    end_cycle();

    // The CPU samples these at its next tick.
    cpu_.set_nmi(ppu_.nmi_line());
    cpu_.set_irq(mapper_->irq() || apu_irq);
}

// A DMA read cycle. With `dmc_fetch`, the byte goes to the DMC.
uint8_t Console::dma_cycle(uint16_t addr, bool dmc_fetch) {
    clock_devices(ppu_dots_before_access);
    const uint8_t v = read(addr);
    clock_devices(3 - ppu_dots_before_access);
    mapper_->cpu_cycle();
    if (dmc_fetch) apu_.dmc_dma_load(v);
    end_cycle();
    return v;
}

void Console::dma_write_cycle(uint8_t v) {
    clock_devices(ppu_dots_before_access);
    open_bus_ = v;
    ppu_.write_oam_dma(v);
    clock_devices(3 - ppu_dots_before_access);
    mapper_->cpu_cycle();
    end_cycle();
}

// The 2A03's DMA unit, entered on the CPU read cycle it halts. OAM and
// DMC DMA share it. Reads happen on get cycles (even here), OAM writes on
// put cycles. While waiting (halt, DMC dummy, alignment) the DMA keeps
// repeating the CPU's halted read, which is why a DMC fetch during a
// $2007 or $4016 read disturbs it. Follows Mesen's model and the NESdev
// wiki's "DMA" page.
void Console::run_dma(uint16_t cpu_addr) {
    dma_halt_ = false;
    dma_cycle(cpu_addr);   // the halt cycle
    while (dmc_dma_ || oam_dma_) {
        if (dmc_dma_ && !apu_.dmc_dma_request()) {
            dmc_dma_ = dmc_dummy_ = false;   // canceled by a $4015 write
            continue;
        }
        const bool get = (cycles_ & 1) == 0;
        const bool dmc_ready = dmc_dma_ && !dma_halt_ && !dmc_dummy_;
        // OAM DMA cycles stand in for a DMC halt and dummy cycle.
        if (dma_halt_) dma_halt_ = false;
        else if (dmc_dummy_) dmc_dummy_ = false;
        if (get) {
            if (dmc_ready) {
                dma_cycle(apu_.dmc_dma_address(), true);
                dmc_dma_ = false;
            } else if (oam_dma_) {
                oam_value_ = dma_cycle(uint16_t(dma_page_ << 8 | (oam_count_ >> 1)));
                ++oam_count_;
            } else {
                dma_cycle(cpu_addr);
            }
        } else if (oam_dma_ && (oam_count_ & 1)) {
            dma_write_cycle(oam_value_);
            if (++oam_count_ == 512) oam_dma_ = false;
        } else {
            dma_cycle(cpu_addr);   // alignment
        }
    }
}

// A pad read ends when the next access isn't a read of the same port.
// `addr` is that next access (0 for a write).
void Console::clock_pads(uint16_t addr) {
    for (int port = 0; port < 2; ++port)
        if (pad_read_[port] && addr != 0x4016 + port) {
            pad_read_[port] = false;
            shift_[port] = uint8_t(0x80 | (shift_[port] >> 1));   // then 1s, as official pads
        }
    pad_pending_ = pad_read_[0] || pad_read_[1];
}

uint8_t Console::read(uint16_t addr) {
    if (pad_pending_) clock_pads(addr);
    uint8_t v;
    if (addr < 0x2000) {
        v = ram_[addr & 0x7FF];
    } else if (addr < 0x4000) {
        // VT chips: PPU registers repeat every $20, their own sit at $10-$1F.
        if (!vt_ || (addr & 0x18) == 0) v = ppu_.read_register(addr);
        else if (addr & 0x10) v = mapper_->vt_read(0x2000 | (addr & 0x1F), open_bus_);
        else v = open_bus_;
    } else if (addr == 0x4016 || addr == 0x4017) {
        const int port = addr & 1;
        if (strobe_) shift_[port] = buttons_[port];
        pad_read_[port] = pad_pending_ = true;   // shifts when the read ends
        v = uint8_t((open_bus_ & 0xE0) | (shift_[port] & 1));
    } else if (addr == 0x4015) {
        // Internal to the 2A03: the external data bus (open bus) keeps its value.
        return apu_.read_status(open_bus_);
    } else if (device_ && addr >= 0x4018 && addr < 0x6000 && device_->read(addr, v)) {
    } else if (addr < 0x4020) {
        v = open_bus_;
    } else {
        v = mapper_->cpu_read(addr, open_bus_);
    }
    open_bus_ = v;
    return v;
}

void Console::write(uint16_t addr, uint8_t v) {
    if (pad_pending_) clock_pads(0);
    open_bus_ = v;
    if (addr < 0x2000) {
        ram_[addr & 0x7FF] = v;
    } else if (device_ && (addr < 0x4000 || (addr >= 0x4020 && addr < 0x6000)) && device_->write(addr, v)) {
    } else if (addr < 0x4000) {
        if (!vt_ || (addr & 0x18) == 0) {
            ppu_.write_register(addr, v);
            mapper_->ppu_register_write(addr, v);
        } else if (addr & 0x10) mapper_->vt_write(0x2000 | (addr & 0x1F), v);
    } else if (addr < 0x4014 || addr == 0x4015 || addr == 0x4017) {
        apu_.write(addr, v);
    } else if (addr == 0x4014) {
        dma_page_ = v;
        oam_dma_ = true;
        oam_count_ = 0;
        dma_halt_ = true;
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

// --- Save states ---------------------------------------------------------------

void Console::serialize(State& s) {
    s.header(state_tag_);
    cpu_.serialize(s);
    ppu_.serialize(s);
    apu_.serialize(s);
    mapper_->serialize(s);
    s(ram_)(open_bus_)(buttons_)(shift_)(strobe_)(pad_read_)(pad_pending_);
    s(dma_halt_)(dmc_dummy_)(dmc_dma_)(oam_dma_)(oam_count_)(oam_value_)(dma_page_)(cycles_);
    if (!device_) return;
    // Last and tagged, so states without it still load (the device then
    // starts over) and states with it load into a console without one
    // (frontends may pass padded buffers, so trailing bytes are ignored).
    uint32_t tag = kDeviceTag;
    if (s.loading()) {
        if (s.remaining() >= sizeof tag) s(tag);
        else tag = 0;
        if (tag != kDeviceTag) {
            device_->clear();
            return;
        }
    } else {
        s(tag);
    }
    device_->serialize(s);
}

std::vector<uint8_t> Console::save_state() {
    std::vector<uint8_t> out;
    if (!mapper_) return out;
    State s = State::saver(out);
    serialize(s);
    return out;
}

size_t Console::state_size() {
    if (!mapper_) return 0;
    State s = State::counter();
    serialize(s);
    return s.size();
}

bool Console::load_state(const uint8_t* data, size_t size) {
    if (!mapper_) return false;
    // A load that fails part way has already changed some fields, so keep
    // a copy to put back.
    const std::vector<uint8_t> before = save_state();
    State s = State::loader(data, size);
    serialize(s);
    if (s.ok()) return true;   // frontends may pass a padded buffer
    State undo = State::loader(before.data(), before.size());
    serialize(undo);
    return false;
}

}  // namespace nespire
