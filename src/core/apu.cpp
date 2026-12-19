#include "core/apu.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nespire {

namespace {

constexpr uint8_t kLengthTable[32] = {
    10, 254, 20, 2,  40, 4,  80, 6,  160, 8,  60, 10, 14, 12, 26, 14,
    12, 16,  24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30,
};

constexpr uint8_t kDuty[4][8] = {
    {0, 1, 0, 0, 0, 0, 0, 0},
    {0, 1, 1, 0, 0, 0, 0, 0},
    {0, 1, 1, 1, 1, 0, 0, 0},
    {1, 0, 0, 1, 1, 1, 1, 1},
};

constexpr uint8_t kTriangle[32] = {
    15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
    0,  1,  2,  3,  4,  5,  6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
};

// NTSC, in CPU cycles.
constexpr uint16_t kNoisePeriod[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068,
};
constexpr uint16_t kDmcPeriod[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54,
};

constexpr double kCpuHz = 236.25e6 / 11.0 / 12.0;   // 1789772.7 Hz

// Band-limited step kernel: a Blackman-windowed sinc low-pass, kTaps output
// samples long, at kPhases sub-sample positions. The 15 kHz cutoff stands
// in for the low-pass on the console's own audio output (about 14 kHz).
constexpr int kTaps = 32;
constexpr int kPhaseBits = 6;
constexpr int kPhases = 1 << kPhaseBits;
constexpr double kCutoffHz = 15000.0;
// First-order high-pass (DC blocker), close to the console's 90 Hz one.
constexpr double kHighPassHz = 90.0;
// Mixer output 1.0 (every channel at full level) is this many int16 steps.
constexpr float kGain = 30000.0f;

struct Tables {
    float pulse[31];
    float tnd[203];
    float kernel[kPhases][kTaps];
    float hp_r;

    Tables() {
        // NESdev wiki, "APU Mixer": the nonlinear DAC formulas.
        pulse[0] = 0.0f;
        for (int i = 1; i < 31; ++i) pulse[i] = float(95.52 / (8128.0 / i + 100.0));
        tnd[0] = 0.0f;
        for (int i = 1; i < 203; ++i) tnd[i] = float(163.67 / (24329.0 / i + 100.0));

        const double pi = 3.14159265358979323846;
        const double fc = kCutoffHz / Apu::kSampleRate;
        for (int p = 0; p < kPhases; ++p) {
            const double frac = double(p) / kPhases;
            double sum = 0.0;
            double taps[kTaps];
            for (int k = 0; k < kTaps; ++k) {
                const double x = k - frac - kTaps / 2.0;
                const double sinc = x == 0.0 ? 2.0 * fc : std::sin(2.0 * pi * fc * x) / (pi * x);
                const double w = 0.42 + 0.5 * std::cos(2.0 * pi * x / kTaps) +
                                 0.08 * std::cos(4.0 * pi * x / kTaps);
                taps[k] = sinc * w;
                sum += taps[k];
            }
            for (int k = 0; k < kTaps; ++k) kernel[p][k] = float(taps[k] / sum);
        }
        hp_r = float(std::exp(-2.0 * pi * kHighPassHz / Apu::kSampleRate));
    }
};

const Tables& tables() {
    static const Tables t;
    return t;
}

}  // namespace

float Apu::pulse_mix(unsigned sum) { return tables().pulse[std::min(sum, 30u)]; }
float Apu::tnd_mix(unsigned sum) { return tables().tnd[std::min(sum, 202u)]; }

// --- Channel pieces -----------------------------------------------------------

void Apu::Length::load(uint8_t index) {
    if (!enabled) return;
    reload = kLengthTable[index & 31];
    before_reload = counter;
}

void Apu::Length::settle() {
    if (reload) {
        // Ignored if the frame counter clocked a nonzero counter this cycle.
        if (counter == before_reload) counter = reload;
        reload = 0;
    }
    halt = new_halt;
}

void Apu::Envelope::clock() {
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
}

uint16_t Apu::Pulse::target() const {
    const int change = period >> sweep_shift;
    int t = sweep_negate ? period - change - (ones_complement ? 1 : 0) : period + change;
    return uint16_t(std::max(t, 0));
}

bool Apu::Pulse::clock_timer() {
    timer = period;
    step = uint8_t((step - 1) & 7);
    return len.counter && period >= 8;
}

void Apu::Pulse::clock_sweep() {
    if (sweep_divider == 0 && sweep_enabled && sweep_shift && !muted()) period = target();
    if (sweep_divider == 0 || sweep_reload) {
        sweep_divider = sweep_period;
        sweep_reload = false;
    } else {
        --sweep_divider;
    }
}

uint8_t Apu::Pulse::output(bool swapped_duty) const {
    // Duty 1 <-> 2 (bits 6 and 7 crossed); 0 and 3 read the same either way.
    const uint8_t d = swapped_duty && (duty == 1 || duty == 2) ? uint8_t(duty ^ 3) : duty;
    if (!len.counter || !kDuty[d][step] || muted()) return 0;
    return env.output();
}

bool Apu::Triangle::clock_timer() {
    timer = period;
    // Periods below 2 are ultrasonic; games use them to silence the
    // channel, so hold the sequencer instead of producing a buzz.
    if (!len.counter || !linear || period < 2) return false;
    step = uint8_t((step + 1) & 31);
    return true;
}

void Apu::Triangle::clock_linear() {
    if (linear_reload_flag) linear = linear_reload;
    else if (linear) --linear;
    if (!control) linear_reload_flag = false;
}

uint8_t Apu::Triangle::output() const { return kTriangle[step]; }

bool Apu::Noise::clock_timer() {
    timer = period;
    const uint16_t fb = (lfsr ^ (lfsr >> (mode ? 6 : 1))) & 1;
    lfsr = uint16_t((lfsr >> 1) | (fb << 14));
    return len.counter && env.output();
}

bool Apu::Dmc::clock_timer() {
    timer = uint16_t(period / 2 - 1);   // period is in CPU cycles
    const uint8_t before = level;
    if (!silent) {
        if (shift & 1) {
            if (level <= 125) level = uint8_t(level + 2);
        } else if (level >= 2) {
            level = uint8_t(level - 2);
        }
    }
    shift >>= 1;
    if (--bits == 0) {
        bits = 8;
        if (buffer_full) {
            silent = false;
            shift = buffer;
            buffer_full = false;
        } else {
            silent = true;
        }
    }
    return level != before;
}

// --- APU ----------------------------------------------------------------------

Apu::Apu() {
    const double ratio = Apu::kSampleRate / kCpuHz;
    step_ = uint64_t(ratio * 4294967296.0 + 0.5);
    buf_.assign(4096 + kTaps, 0.0f);
    power();
}

void Apu::power() {
    pulse_[0] = Pulse{};
    pulse_[1] = Pulse{};
    pulse_[0].ones_complement = true;
    triangle_ = Triangle{};
    noise_ = Noise{};
    noise_.period = kNoisePeriod[0] / 2 - 1;
    dmc_ = Dmc{};
    dmc_.period = kDmcPeriod[0];
    dmc_.timer = uint16_t(dmc_.period / 2 - 1);
    time_base_ = sample_time();   // the output timeline carries on
    cycle_ = cycle_base_ = 0;
    mode5_ = false;
    irq_inhibit_ = false;
    frame_irq_ = false;
    frame_cycle_ = 0;
    fc_next_ = 7457;
    fc_write_delay_ = 0;
    fc_pending_ = 0;
    dirty_ = true;
    settle_ = false;
    // Output state (mixer, resampler) carries on, so there's no click.
}

void Apu::reset() {
    write(0x4015, 0);
    dmc_.level &= 1;
    frame_irq_ = false;
    // $4017 is rewritten with its last value.
    fc_pending_ = uint8_t((mode5_ ? 0x80 : 0) | (irq_inhibit_ ? 0x40 : 0));
    fc_write_delay_ = 3;
}

void Apu::write(uint16_t addr, uint8_t v) {
    dirty_ = true;
    settle_ = true;
    switch (addr) {
    case 0x4000:
    case 0x4004: {
        Pulse& p = pulse_[(addr >> 2) & 1];
        p.duty = uint8_t(v >> 6);
        p.len.new_halt = p.env.loop = (v & 0x20) != 0;
        p.env.constant = (v & 0x10) != 0;
        p.env.volume = v & 0x0F;
        break;
    }
    case 0x4001:
    case 0x4005: {
        Pulse& p = pulse_[(addr >> 2) & 1];
        p.sweep_enabled = (v & 0x80) != 0;
        p.sweep_period = (v >> 4) & 7;
        p.sweep_negate = (v & 0x08) != 0;
        p.sweep_shift = v & 7;
        p.sweep_reload = true;
        break;
    }
    case 0x4002:
    case 0x4006: {
        Pulse& p = pulse_[(addr >> 2) & 1];
        p.period = uint16_t((p.period & 0x700) | v);
        break;
    }
    case 0x4003:
    case 0x4007: {
        Pulse& p = pulse_[(addr >> 2) & 1];
        p.period = uint16_t((p.period & 0xFF) | (v & 7) << 8);
        p.len.load(v >> 3);
        p.step = 0;
        p.env.start = true;
        break;
    }
    case 0x4008:
        triangle_.control = triangle_.len.new_halt = (v & 0x80) != 0;
        triangle_.linear_reload = v & 0x7F;
        break;
    case 0x400A:
        triangle_.period = uint16_t((triangle_.period & 0x700) | v);
        break;
    case 0x400B:
        triangle_.period = uint16_t((triangle_.period & 0xFF) | (v & 7) << 8);
        triangle_.len.load(v >> 3);
        triangle_.linear_reload_flag = true;
        break;
    case 0x400C:
        noise_.len.new_halt = noise_.env.loop = (v & 0x20) != 0;
        noise_.env.constant = (v & 0x10) != 0;
        noise_.env.volume = v & 0x0F;
        break;
    case 0x400E:
        noise_.mode = (v & 0x80) != 0;
        noise_.period = uint16_t(kNoisePeriod[v & 15] / 2 - 1);   // in APU cycles
        break;
    case 0x400F:
        noise_.len.load(v >> 3);
        noise_.env.start = true;
        break;
    case 0x4010:
        dmc_.irq_enabled = (v & 0x80) != 0;
        dmc_.loop = (v & 0x40) != 0;
        dmc_.period = kDmcPeriod[v & 15];
        if (!dmc_.irq_enabled) dmc_.irq = false;
        break;
    case 0x4011:
        dmc_.level = v & 0x7F;
        break;
    case 0x4012:
        dmc_.sample_address = uint16_t(0xC000 | v << 6);
        break;
    case 0x4013:
        dmc_.sample_length = uint16_t(v * 16 + 1);
        break;
    case 0x4015: {
        Length* lens[4] = {&pulse_[0].len, &pulse_[1].len, &triangle_.len, &noise_.len};
        for (int i = 0; i < 4; ++i) {
            lens[i]->enabled = (v >> i) & 1;
            if (!lens[i]->enabled) lens[i]->counter = lens[i]->reload = 0;
        }
        dmc_.irq = false;
        if (v & 0x10) {
            if (!dmc_.remaining) {
                dmc_.restart();
                // A "load" DMA halts on a get cycle 3 or 4 cycles after the
                // write (a fetch is requested the cycle before its halt).
                if (!dmc_.buffer_full) dmc_.load_delay = (cycle_ & 1) ? 3 : 4;
            }
        } else {
            dmc_.remaining = 0;
            dmc_.dma_request = false;
            dmc_.load_delay = 0;
        }
        break;
    }
    case 0x4017:
        fc_pending_ = v;
        // Takes effect 3 cycles later if written on an APU cycle, 4 if between.
        fc_write_delay_ = (cycle_ & 1) ? 3 : 4;
        irq_inhibit_ = (v & 0x40) != 0;
        if (irq_inhibit_) frame_irq_ = false;
        break;
    default:
        break;
    }
}

uint8_t Apu::read_status(uint8_t open_bus) {
    uint8_t v = open_bus & 0x20;
    if (pulse_[0].len.counter) v |= 0x01;
    if (pulse_[1].len.counter) v |= 0x02;
    if (triangle_.len.counter) v |= 0x04;
    if (noise_.len.counter) v |= 0x08;
    if (dmc_.remaining) v |= 0x10;
    if (frame_irq_) v |= 0x40;
    if (dmc_.irq) v |= 0x80;
    frame_irq_ = false;
    return v;
}

void Apu::dmc_dma_load(uint8_t v) {
    dmc_.dma_request = false;
    if (!dmc_.remaining) return;
    dmc_.buffer = v;
    dmc_.buffer_full = true;
    dmc_.address = dmc_.address == 0xFFFF ? 0x8000 : uint16_t(dmc_.address + 1);
    if (--dmc_.remaining == 0) {
        if (dmc_.loop) dmc_.restart();
        else if (dmc_.irq_enabled) dmc_.irq = true;
    }
}

void Apu::quarter_frame() {
    dirty_ = true;
    pulse_[0].env.clock();
    pulse_[1].env.clock();
    noise_.env.clock();
    triangle_.clock_linear();
}

void Apu::half_frame() {
    dirty_ = true;
    pulse_[0].len.clock();
    pulse_[1].len.clock();
    triangle_.len.clock();
    noise_.len.clock();
    pulse_[0].clock_sweep();
    pulse_[1].clock_sweep();
}

void Apu::clock_frame_counter() {
    if (fc_write_delay_ && --fc_write_delay_ == 0) {
        mode5_ = (fc_pending_ & 0x80) != 0;
        frame_cycle_ = 0;
        fc_next_ = 7457;
        if (mode5_) {
            quarter_frame();
            half_frame();
        }
        return;
    }
    ++frame_cycle_;
    if (frame_cycle_ < fc_next_) return;
    const bool irq = !mode5_ && !irq_inhibit_;
    switch (frame_cycle_) {
    case 7457:
    case 22371:
        quarter_frame();
        break;
    case 14913:
        quarter_frame();
        half_frame();
        break;
    case 29828:
        if (irq) frame_irq_ = true;
        break;
    case 29829:
        if (!mode5_) {
            quarter_frame();
            half_frame();
        }
        if (irq) frame_irq_ = true;
        break;
    case 29830:
        if (!mode5_) {
            if (irq) frame_irq_ = true;
            frame_cycle_ = 0;
        }
        break;
    case 37281:
        quarter_frame();
        half_frame();
        break;
    case 37282:
        frame_cycle_ = 0;
        break;
    default:
        break;
    }
    static constexpr uint32_t kSteps[2][6] = {
        {7457, 14913, 22371, 29828, 29829, 29830},
        {7457, 14913, 22371, 29829, 37281, 37282},
    };
    fc_next_ = 7457;
    for (uint32_t c : kSteps[mode5_])
        if (c > frame_cycle_) {
            fc_next_ = c;
            break;
        }
}

// Runs every CPU cycle, so the common case (no timer expires, nothing was
// written) is kept to a few compares.
void Apu::clock() {
    if (fc_write_delay_ || frame_cycle_ + 1 >= fc_next_) clock_frame_counter();
    else ++frame_cycle_;

    // Each timer counts down and does its work on reaching 0.
    if (cycle_ & 1) {
        if (pulse_[0].timer) --pulse_[0].timer;
        else dirty_ |= pulse_[0].clock_timer();
        if (pulse_[1].timer) --pulse_[1].timer;
        else dirty_ |= pulse_[1].clock_timer();
        if (noise_.timer) --noise_.timer;
        else dirty_ |= noise_.clock_timer();
    } else {
        // The DMC also counts APU cycles, but on the other half: which half
        // decides how long its DMA stalls the CPU (usually 4 cycles).
        if (dmc_.timer) --dmc_.timer;
        else dirty_ |= dmc_.clock_timer();
    }
    if (triangle_.timer) --triangle_.timer;
    else dirty_ |= triangle_.clock_timer();
    if (dmc_.load_delay) {
        if (--dmc_.load_delay == 0 && !dmc_.buffer_full && dmc_.remaining) dmc_.dma_request = true;
    } else if (!dmc_.buffer_full && dmc_.remaining) {
        dmc_.dma_request = true;   // a "reload" DMA: halts on the next (put) cycle
    }

    if (settle_) {
        settle_ = false;
        pulse_[0].len.settle();
        pulse_[1].len.settle();
        triangle_.len.settle();
        noise_.len.settle();
    }
    if (dirty_) mix();
    ++cycle_;
}

// --- Mixer and resampler ------------------------------------------------------

void Apu::mix() {
    const uint32_t p = uint32_t(pulse_[0].output(swapped_duty_) + pulse_[1].output(swapped_duty_));
    const uint32_t tnd = uint32_t(3 * triangle_.output() + 2 * noise_.output() + dmc_.level);
    const uint32_t key = p << 8 | tnd;
    dirty_ = false;
    if (key != mix_key_) {
        mix_key_ = key;
        const Tables& t = tables();
        const float level = t.pulse[p] + t.tnd[tnd];
        add_delta(level - level_);
        level_ = level;
    }
}

void Apu::add_delta(float delta) {
    uint64_t t = sample_time();
    if ((t >> 32) + kTaps > buf_.size()) {   // nobody is reading: drop old samples
        flush(nullptr);
        t = sample_time();
    }
    const float* k = tables().kernel[(t >> (32 - kPhaseBits)) & (kPhases - 1)];
    float* b = buf_.data() + (t >> 32);
    for (int i = 0; i < kTaps; ++i) b[i] += delta * k[i];
}

void Apu::flush(std::vector<int16_t>* out) {
    const uint64_t t = sample_time();
    const size_t n = size_t(t >> 32);   // samples no later step can reach
    const size_t size = buf_.size();
    const float* b = buf_.data();
    const float r = tables().hp_r;
    if (out) out->reserve(out->size() + n);
    for (size_t i = 0; i < n; ++i) {
        integrator_ += i < size ? b[i] : 0.0f;
        const float x = float(integrator_);
        const float y = x - hp_prev_in_ + r * hp_prev_out_;
        hp_prev_in_ = x;
        hp_prev_out_ = y;
        if (out) {
            const float s = std::clamp(y * kGain, -32768.0f, 32767.0f);
            out->push_back(int16_t(std::lrint(s)));
        }
    }
    if (n + kTaps <= size) {
        std::memmove(buf_.data(), buf_.data() + n, kTaps * sizeof(float));
        std::fill(buf_.begin() + kTaps, buf_.begin() + (n + kTaps), 0.0f);
    } else {
        std::fill(buf_.begin(), buf_.end(), 0.0f);   // only reached when nobody reads
    }
    time_base_ = t - (uint64_t(n) << 32);
    cycle_base_ = cycle_;
}

void Apu::take_samples(std::vector<int16_t>& out) { flush(&out); }

void Apu::serialize(State& s) {
    auto length = [&](Length& l) {
        s(l.counter)(l.halt)(l.enabled)(l.reload)(l.before_reload)(l.new_halt);
    };
    auto envelope = [&](Envelope& e) {
        s(e.start)(e.loop)(e.constant)(e.volume)(e.divider)(e.decay);
    };
    for (Pulse& p : pulse_) {
        s(p.ones_complement)(p.duty)(p.step)(p.period)(p.timer)(p.sweep_enabled)
         (p.sweep_negate)(p.sweep_reload)(p.sweep_period)(p.sweep_shift)(p.sweep_divider);
        envelope(p.env);
        length(p.len);
    }
    Triangle& t = triangle_;
    s(t.period)(t.timer)(t.step)(t.control)(t.linear_reload_flag)(t.linear_reload)(t.linear);
    length(t.len);
    Noise& n = noise_;
    s(n.mode)(n.period)(n.timer)(n.lfsr);
    envelope(n.env);
    length(n.len);
    Dmc& d = dmc_;
    s(d.irq_enabled)(d.loop)(d.period)(d.timer)(d.level)(d.sample_address)(d.sample_length)
     (d.address)(d.remaining)(d.buffer)(d.buffer_full)(d.shift)(d.bits)(d.silent)(d.irq)
     (d.dma_request)(d.load_delay);

    s(cycle_)(mode5_)(irq_inhibit_)(frame_irq_)(frame_cycle_)(fc_next_)(fc_write_delay_)
     (fc_pending_)(dirty_)(settle_);
    s(mix_key_)(level_)(time_base_)(cycle_base_)(buf_)(integrator_)(hp_prev_in_)(hp_prev_out_);
}

}  // namespace nespire
