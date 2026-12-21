// The whole NES: CPU, PPU, cartridge, controllers and the CPU bus that
// joins them. Steps one CPU cycle at a time, the PPU three dots per cycle
// (NTSC), and the APU once per cycle.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/apu.h"
#include "core/cartridge.h"
#include "core/cpu.h"
#include "core/mapper.h"
#include "core/ppu.h"

namespace nespire {

// Controller bits, in the order the NES shifts them out.
enum Button : uint8_t {
    kButtonA = 0x01,
    kButtonB = 0x02,
    kButtonSelect = 0x04,
    kButtonStart = 0x08,
    kButtonUp = 0x10,
    kButtonDown = 0x20,
    kButtonLeft = 0x40,
    kButtonRight = 0x80,
};

// Which hardware runs the cartridge: Nintendo's, or a NES-on-a-chip
// famiclone (NOAC). On a NOAC the pulse channels' 25% and 50% duty
// settings are swapped; its colors are the frontend's palette choice.
// VT02/VT03 behavior comes from the cartridge's console type instead.
enum class ConsoleModel : uint8_t { Nes, Noac };

// A device the frontend puts on the CPU bus, outside the console and the
// cartridge: HD pack audio (hd/hd_audio.h). It answers first at the
// addresses it claims among $2000-$3FFF (writes) and $4018-$5FFF (reads;
// writes from $4020), so PRG fetches never reach it, and its state is part
// of save states.
class BusDevice {
public:
    virtual ~BusDevice() = default;
    // Each returns false if the device doesn't answer at `addr`.
    virtual bool read(uint16_t addr, uint8_t& v) = 0;
    virtual bool write(uint16_t addr, uint8_t v) = 0;
    // A fixed size for the game, as the console's own state.
    virtual void serialize(State& s) = 0;
    // A state saved without the device was loaded.
    virtual void clear() = 0;
};

class Console {
public:
    // Takes effect at once, also mid-game; a setting, not saved in states.
    void set_model(ConsoleModel m) {
        model_ = m;
        apu_.set_swapped_duty(m == ConsoleModel::Noac);
    }
    ConsoleModel model() const { return model_; }

    // Fails (with `error` set) if the board isn't supported.
    bool load(const Cartridge& cart, std::string& error);
    void power();
    void reset();   // the console's reset button

    // Run until the PPU starts its next vblank.
    void run_frame();

    void set_buttons(int port, uint8_t buttons) { buttons_[port & 1] = buttons; }

    // Attach after load(); null detaches. Not owned.
    void set_bus_device(BusDevice* device) { device_ = device; }

    const Ppu& ppu() const { return ppu_; }
    // Appends the audio made since the last call (mono, int16, 44100 Hz).
    void take_audio(std::vector<int16_t>& out) { apu_.take_samples(out); }
    Mapper* mapper() { return mapper_.get(); }
    std::array<uint8_t, 2048>& ram() { return ram_; }
    // Read without side effects (no register reads), for tests and debuggers.
    uint8_t peek(uint16_t addr);
    uint64_t cycles() const { return cycles_; }

    // Save states, taken between frames (after run_frame()). load_state()
    // leaves the console as it was if the state is damaged or from another
    // game's board.
    std::vector<uint8_t> save_state();
    size_t state_size();
    bool load_state(const uint8_t* data, size_t size);
    // For choosing the PPU's outputs (drawing, frame log).
    Ppu& ppu() { return ppu_; }

    // How many of each CPU cycle's 3 PPU dots run before its bus access.
    // Decides which side wins races such as reading $2002 as vblank starts.
    int ppu_dots_before_access = 2;

private:
    void cycle();
    void run_dma(uint16_t cpu_addr);
    uint8_t dma_cycle(uint16_t addr, bool dmc_fetch = false);
    void dma_write_cycle(uint8_t v);
    void end_cycle();
    void clock_devices(int dots);
    uint8_t read(uint16_t addr);
    void write(uint16_t addr, uint8_t v);

    Cpu cpu_;
    Ppu ppu_;
    Apu apu_;
    ConsoleModel model_ = ConsoleModel::Nes;
    std::unique_ptr<Mapper> mapper_;
    std::array<uint8_t, 2048> ram_{};
    uint8_t open_bus_ = 0;

    uint8_t buttons_[2]{};
    uint8_t shift_[2]{};
    bool strobe_ = false;
    // A pad shifts when its read ends; reads on back-to-back cycles keep
    // /OE low, so they count as one (DMA's repeated reads rely on this).
    bool pad_read_[2]{};
    bool pad_pending_ = false;   // either of the above
    void clock_pads(uint16_t addr);
    void serialize(State& s);
    uint32_t state_tag_ = 0;   // identifies the board a state belongs to
    static constexpr uint32_t kDeviceTag = 0x56444E53;   // "SNDV": a bus device's state follows
    bool vt_ = false;          // VT02/VT03 register map at $2000-$3FFF
    bool board_audio_ = false; // mapper_->has_audio()
    BusDevice* device_ = nullptr;

    // DMA unit (OAM and DMC). It can only halt the CPU on a read cycle.
    bool dma_halt_ = false;     // a halt cycle is still needed
    bool dmc_dummy_ = false;    // the DMC still needs its dummy cycle
    bool dmc_dma_ = false;      // a DMC fetch is in progress
    bool oam_dma_ = false;
    uint16_t oam_count_ = 0;    // OAM DMA bus cycles done (reads and writes)
    uint8_t oam_value_ = 0;
    uint8_t dma_page_ = 0;
    uint64_t cycles_ = 0;
};

}  // namespace nespire
