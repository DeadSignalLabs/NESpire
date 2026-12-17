// The NES-on-a-chip console model: swapped pulse duty cycles and .pal
// palette files. Needs no data.
#include <array>
#include <cstdio>
#include <string>
#include <vector>

#include "core/apu.h"
#include "core/palette.h"

using namespace nespire;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

// Plays pulse 1 at `duty` (constant volume 15, a slow period) and returns
// the samples.
std::vector<int16_t> play(int duty, bool swapped) {
    Apu apu;
    apu.power();
    apu.set_swapped_duty(swapped);
    apu.write(0x4015, 0x01);
    apu.write(0x4000, uint8_t(duty << 6 | 0x3F));   // halt length, constant volume 15
    apu.write(0x4001, 0x00);                        // sweep off
    apu.write(0x4002, 0xFF);
    apu.write(0x4003, 0x03);                        // period $3FF: about 109 Hz
    for (int i = 0; i < 100000; ++i) apu.clock();
    std::vector<int16_t> out;
    apu.take_samples(out);
    return out;
}

void test_duty() {
    const auto nes1 = play(1, false), nes2 = play(2, false);
    check(!nes1.empty(), "the APU made samples");
    check(nes1 != nes2, "25% and 50% duty sound different");
    check(play(1, true) == nes2, "NOAC duty 1 plays the NES's 50%");
    check(play(2, true) == nes1, "NOAC duty 2 plays the NES's 25%");
    check(play(0, true) == play(0, false), "NOAC duty 0 is the NES's 12.5%");
    check(play(3, true) == play(3, false), "NOAC duty 3 is the NES's 75%");

    Apu apu;
    apu.set_swapped_duty(true);
    apu.power();
    check(apu.swapped_duty(), "power() keeps the swapped-duty setting");
}

void test_pal() {
    std::vector<uint8_t> data(192);
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i);
    std::array<Rgb, 64> pal{};
    std::string error;
    check(parse_pal(data.data(), data.size(), pal, error), "a 192-byte .pal parses");
    check(pal[0].r == 0 && pal[0].g == 1 && pal[0].b == 2, "colour 0 is the first triple");
    check(pal[63].r == 189 && pal[63].g == 190 && pal[63].b == 191, "colour 63 is the last triple");

    data.resize(1536);   // 512 colours, with emphasis
    data[0] = 7;
    check(parse_pal(data.data(), data.size(), pal, error) && pal[0].r == 7, "a 1536-byte .pal parses");

    check(!parse_pal(data.data(), 191, pal, error) && !error.empty(), "a short .pal is refused");
    check(!parse_pal(data.data(), 193, pal, error), "a .pal of part of a colour is refused");
}

}  // namespace

int main() {
    test_duty();
    test_pal();
    if (failures) {
        std::printf("%d failed\n", failures);
        return 1;
    }
    std::printf("noac_test: all passed\n");
    return 0;
}
