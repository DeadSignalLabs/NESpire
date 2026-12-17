#include "core/palette.h"

#include <algorithm>
#include <cmath>

namespace nespire {

namespace {

// Signal voltages for luma levels 0-3, from the NESdev wiki's "NTSC video".
constexpr double kLow[4] = {0.350, 0.518, 0.962, 1.550};
constexpr double kHigh[4] = {1.094, 1.506, 1.962, 1.962};
constexpr double kBlack = 0.518;
constexpr double kWhite = 1.962;
// Rotates decoded hues so colour $x6 lands on red, as a TV's tint control
// would.
constexpr double kHuePhase = 4.0;

std::array<Rgb, 64> build() {
    const double pi = std::acos(-1.0);
    std::array<Rgb, 64> out{};
    for (int c = 0; c < 64; ++c) {
        const int hue = c & 0x0F;
        const int level = c >> 4;
        if (hue >= 0x0E) {  // $xE and $xF output black
            out[c] = {0, 0, 0};
            continue;
        }
        double y = 0, i = 0, q = 0;
        for (int p = 0; p < 12; ++p) {
            bool high;
            if (hue == 0) high = true;
            else if (hue == 0x0D) high = false;
            else high = (hue + p) % 12 < 6;
            const double v = ((high ? kHigh[level] : kLow[level]) - kBlack) / (kWhite - kBlack);
            const double angle = pi * (p + kHuePhase) / 6.0;
            y += v;
            i += v * std::cos(angle);
            q += v * std::sin(angle);
        }
        y /= 12.0;
        // Averaging v*cos gives half the chroma amplitude; demodulation gain 2.
        i = i / 6.0;
        q = q / 6.0;
        auto clamp = [](double v) {
            return uint8_t(std::lround(std::clamp(v, 0.0, 1.0) * 255.0));
        };
        out[c] = {clamp(y + 0.956 * i + 0.621 * q), clamp(y - 0.272 * i - 0.647 * q),
                  clamp(y - 1.106 * i + 1.703 * q)};
    }
    return out;
}

}  // namespace

const std::array<Rgb, 64>& ntsc_palette() {
    static const std::array<Rgb, 64> palette = build();
    return palette;
}

namespace {

std::array<Rgb, 4096> build_vt03() {
    const double pi = std::acos(-1.0);
    std::array<Rgb, 4096> out{};
    for (int c = 0; c < 4096; ++c) {
        int phase = c & 0xF;
        int luma = (c >> 4) & 0xF;
        int chroma = (c >> 8) & 0xF;
        double phase_offset = -11.0;
        if (luma < (chroma + 1) >> 1 || luma > 15 - (chroma >> 1)) {
            // Colours outside the range the data sheet allows wrap around
            // (seen on hardware, matched to EmuVT).
            static constexpr int kAltPhase[16] = {13, 7, 8, 9, 10, 11, 12, 1, 2, 3, 4, 5, 6, 0, 14, 15};
            static constexpr double kAltOffset[16] = {-5, -5, -5, -5, -5, -5, -5, -5,
                                                      -5, -5, -5, -5, 0,  -5, -5, -5};
            phase_offset += kAltOffset[phase];
            phase = kAltPhase[phase];
            chroma = 16 - chroma;
            luma = (luma - 8) & 0xF;
        }
        const double f_luma = (luma - 4) / 9.625;
        const double f_chroma = chroma / 18.975;
        const double angle = ((phase - 2) * 30.0 + phase_offset) * pi / 180.0;
        double y = f_luma, sat = f_chroma;
        if (phase == 0 || phase > 12) sat = 0.0;   // greys
        if (phase == 0) y += f_chroma;              // top of the waveform
        if (phase == 13) y -= f_chroma;             // bottom of the waveform
        if (phase >= 14) y = 0.0;                   // always black
        const double v = std::sin(angle) * sat * 1.05;
        const double u = std::cos(angle) * sat * 1.05;
        auto level = [](double x) { return uint8_t(std::clamp(x, 0.0, 1.0) * 255.0); };
        out[c] = {level(y + 1.1400 * v), level(y - 0.5807 * v - 0.3940 * u), level(y + 2.0290 * u)};
    }
    return out;
}

}  // namespace

const std::array<Rgb, 4096>& vt03_palette() {
    static const std::array<Rgb, 4096> table = build_vt03();
    return table;
}

bool parse_pal(const uint8_t* data, size_t size, std::array<Rgb, 64>& out, std::string& error) {
    if (size < 64 * 3 || size % 3 != 0) {
        error = "a .pal file holds 64 or more RGB triples (192 bytes); this one is " +
                std::to_string(size) + " bytes";
        return false;
    }
    for (size_t i = 0; i < 64; ++i) out[i] = {data[3 * i], data[3 * i + 1], data[3 * i + 2]};
    return true;
}

}  // namespace nespire
