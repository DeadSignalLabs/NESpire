// The 2A03's APU (NTSC): two pulse channels, triangle, noise and DMC, the
// frame counter, and a mixer that turns the channel outputs into 44100 Hz
// mono samples.
//
// Clocked once per CPU cycle, after that cycle's bus access. Register
// writes made during a cycle therefore land before that cycle's clock,
// which is what the length-counter reload quirk and the $4017 write delay
// are measured against.
//
// The DMC fetches sample bytes over the CPU bus. The APU only asks
// (dmc_dma_request()); the console does the read, stalling the CPU, and
// hands the byte back with dmc_dma_load().
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "core/state.h"

namespace nespire {

class Apu {
public:
    static constexpr int kSampleRate = 44100;

    Apu();

    void power();
    void reset();   // the console's reset button

    // $4000-$4013, $4015, $4017.
    void write(uint16_t addr, uint8_t v);
    // $4015. Bit 5 isn't driven, so it comes from `open_bus`. Clears the
    // frame interrupt flag.
    uint8_t read_status(uint8_t open_bus);

    void clock();   // one CPU cycle

    bool irq() const { return frame_irq_ || dmc_.irq; }

    // DMC sample fetch: when this is true, read dmc_dma_address() over the
    // bus and pass the byte to dmc_dma_load().
    bool dmc_dma_request() const { return dmc_.dma_request; }
    uint16_t dmc_dma_address() const { return dmc_.address; }
    void dmc_dma_load(uint8_t v);

    // Appends the samples finished so far (mono, signed 16-bit, 44100 Hz).
    // Call once per frame or so; if nobody calls it, old samples are dropped.
    void take_samples(std::vector<int16_t>& out);

    // Everything, including the resampler, so audio after a load carries
    // on exactly as it would have.
    void serialize(State& s);

    // NES-on-a-chip famiclones (UA6527 and many NOAC revisions) swap the
    // pulse channels' 25% and 50% duty settings, as if bits 6 and 7 of
    // $4000/$4004 were crossed. A setting, not console state: it is kept
    // across power() and left out of save states.
    void set_swapped_duty(bool on) { swapped_duty_ = on; }
    bool swapped_duty() const { return swapped_duty_; }

    // Cartridge sound (expansion audio). The board keeps its own level and
    // hands over each change, in mixer units (the APU at full level is
    // about 1.0), so the APU's state doesn't grow for it.
    void add_board_delta(float delta) {
        if (delta != 0.0f) add_delta(delta);
    }
    // The 2A03's mixer curves (NESdev wiki, "APU Mixer"), for boards whose
    // channels sound like the APU's: pulse_mix(pulse 1 + pulse 2), 0-30;
    // tnd_mix(3 * triangle + 2 * noise + DMC), 0-202.
    static float pulse_mix(unsigned sum);
    static float tnd_mix(unsigned sum);

private:
    struct Length {
        uint8_t counter = 0;
        bool halt = false;
        bool enabled = false;
        // A reload written this cycle, applied after the frame counter has
        // had its chance to clock, and ignored if it did (hardware quirk).
        uint8_t reload = 0;
        uint8_t before_reload = 0;
        bool new_halt = false;

        void load(uint8_t index);
        void clock() { if (counter && !halt) --counter; }
        void settle();
    };
    struct Envelope {
        bool start = false;
        bool loop = false;
        bool constant = false;
        uint8_t volume = 0;   // constant volume, or the divider period
        uint8_t divider = 0;
        uint8_t decay = 0;

        void clock();
        uint8_t output() const { return constant ? volume : decay; }
    };
    struct Pulse {
        bool ones_complement = false;   // pulse 1 negates as -c - 1
        uint8_t duty = 0;
        uint8_t step = 0;
        uint16_t period = 0;
        uint16_t timer = 0;
        bool sweep_enabled = false;
        bool sweep_negate = false;
        bool sweep_reload = false;
        uint8_t sweep_period = 0;
        uint8_t sweep_shift = 0;
        uint8_t sweep_divider = 0;
        Envelope env;
        Length len;

        uint16_t target() const;
        bool muted() const { return period < 8 || target() > 0x7FF; }
        bool clock_timer();   // true if the output may have changed
        void clock_sweep();
        uint8_t output(bool swapped_duty) const;
    };
    struct Triangle {
        uint16_t period = 0;
        uint16_t timer = 0;
        uint8_t step = 0;
        bool control = false;
        bool linear_reload_flag = false;
        uint8_t linear_reload = 0;
        uint8_t linear = 0;
        Length len;

        bool clock_timer();
        void clock_linear();
        uint8_t output() const;
    };
    struct Noise {
        bool mode = false;
        uint16_t period = 0;
        uint16_t timer = 0;
        uint16_t lfsr = 1;
        Envelope env;
        Length len;

        bool clock_timer();
        uint8_t output() const { return (lfsr & 1) || !len.counter ? 0 : env.output(); }
    };
    struct Dmc {
        bool irq_enabled = false;
        bool loop = false;
        uint16_t period = 0;
        uint16_t timer = 0;
        uint8_t level = 0;
        uint16_t sample_address = 0xC000;
        uint16_t sample_length = 1;
        uint16_t address = 0xC000;
        uint16_t remaining = 0;
        uint8_t buffer = 0;
        bool buffer_full = false;
        uint8_t shift = 0;
        uint8_t bits = 8;
        bool silent = true;
        bool irq = false;
        bool dma_request = false;
        uint8_t load_delay = 0;   // cycles until a $4015-started fetch is requested

        void restart() { address = sample_address; remaining = sample_length; }
        bool clock_timer();
    };

    void quarter_frame();
    void half_frame();
    void clock_frame_counter();
    void mix();
    void add_delta(float delta);
    void flush(std::vector<int16_t>* out);

    Pulse pulse_[2];
    Triangle triangle_;
    Noise noise_;
    Dmc dmc_;

    uint64_t cycle_ = 0;        // CPU cycles since power; odd ones are APU cycles
    bool mode5_ = false;        // $4017 bit 7: 5-step sequence
    bool swapped_duty_ = false;  // set_swapped_duty()
    bool irq_inhibit_ = false;  // $4017 bit 6
    bool frame_irq_ = false;
    uint32_t frame_cycle_ = 0;  // CPU cycles into the frame counter sequence
    uint32_t fc_next_ = 7457;   // frame_cycle_ of the next frame counter step
    int fc_write_delay_ = 0;    // cycles until a $4017 write takes effect
    uint8_t fc_pending_ = 0;

    // Work skipped on most cycles: set when a channel's output may have
    // changed (mix), or a length counter write is waiting (settle).
    bool dirty_ = true;
    bool settle_ = false;

    // Mixer and band-limited resampler. Every change in the mixed output is
    // added to buf_ as a band-limited step (blip-buffer style); reading
    // integrates it. Times are in output samples, 32.32 fixed point: cycle
    // c is at time_base_ + (c - cycle_base_) * step_.
    uint64_t sample_time() const { return time_base_ + (cycle_ - cycle_base_) * step_; }
    uint32_t mix_key_ = 0;
    float level_ = 0.0f;
    uint64_t time_base_ = 0;
    uint64_t cycle_base_ = 0;
    uint64_t step_ = 0;
    std::vector<float> buf_;
    double integrator_ = 0.0;
    float hp_prev_in_ = 0.0f;
    float hp_prev_out_ = 0.0f;
};

}  // namespace nespire
