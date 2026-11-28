// Runs a ROM headless on the reference PPU.
//
//   rom_test <rom.nes>                    blargg protocol: wait for the result
//                                         the ROM writes at $6000, print its
//                                         text, exit 0 on pass
//   rom_test <rom.nes> --frames N --ppm out.ppm [--buttons HEX@FRAME ...]
//                                         run N frames and save the last one
//   rom_test <rom.nes> --frames N --wav out.wav
//                                         run N frames and save the audio
//                                         (mono, 16-bit, 44100 Hz)
//
// blargg's test ROMs write $DE $B0 $61 to $6001-$6003, then a status byte at
// $6000 ($80 running, $81 "press reset", below $80 the result, 0 = pass) and
// a NUL-terminated message from $6004.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/cartridge.h"
#include "core/console.h"
#include "core/palette.h"

using namespace nespire;

namespace {

bool write_ppm(const Console& nes, const char* path) {
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::fprintf(f, "P6\n%d %d\n255\n", Ppu::kWidth, Ppu::kHeight);
    const auto& pal = ntsc_palette();
    const uint16_t* fb = nes.ppu().framebuffer();
    for (int i = 0; i < Ppu::kWidth * Ppu::kHeight; ++i) {
        const Rgb c = pal[fb[i] & 0x3F];
        const uint8_t px[3] = {c.r, c.g, c.b};
        std::fwrite(px, 1, 3, f);
    }
    std::fclose(f);
    return true;
}

std::string message(Console& nes) {
    std::string text;
    for (uint16_t a = 0x6004; a < 0x7000; ++a) {
        const char c = char(nes.peek(a));
        if (!c) break;
        text += c;
    }
    return text;
}

bool write_wav(const std::vector<int16_t>& samples, const char* path) {
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    auto u32 = [&](uint32_t v) {
        const uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
        std::fwrite(b, 1, 4, f);
    };
    auto u16 = [&](uint16_t v) {
        const uint8_t b[2] = {uint8_t(v), uint8_t(v >> 8)};
        std::fwrite(b, 1, 2, f);
    };
    const uint32_t bytes = uint32_t(samples.size() * 2);
    std::fwrite("RIFF", 1, 4, f);
    u32(36 + bytes);
    std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16);
    u16(1);                     // PCM
    u16(1);                     // mono
    u32(Apu::kSampleRate);
    u32(Apu::kSampleRate * 2);  // bytes per second
    u16(2);                     // block align
    u16(16);                    // bits per sample
    std::fwrite("data", 1, 4, f);
    u32(bytes);
    for (int16_t s : samples) u16(uint16_t(s));
    std::fclose(f);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <rom.nes> [--frames N [--ppm out.ppm] [--wav out.wav]] [--align D]\n",
                     argv[0]);
        return 2;
    }
    long frames = -1;
    const char* ppm = nullptr;
    const char* wav = nullptr;
    int align = -1;
    struct Press { long frame; uint8_t buttons; };
    std::vector<Press> presses;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--frames")) frames = std::atol(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--ppm")) ppm = argv[i + 1];
        else if (!std::strcmp(argv[i], "--wav")) wav = argv[i + 1];
        else if (!std::strcmp(argv[i], "--align")) align = std::atoi(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--buttons")) {
            // HEX@FRAME: hold these buttons from that frame on.
            unsigned b = 0;
            long at = 0;
            if (std::sscanf(argv[i + 1], "%x@%ld", &b, &at) == 2)
                presses.push_back({at, uint8_t(b)});
        }
    }

    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<uint8_t> image((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
    Cartridge cart;
    std::string error;
    if (image.empty() || !load_cartridge(image.data(), image.size(), cart, error)) {
        std::fprintf(stderr, "%s: cannot load: %s\n", argv[1], error.c_str());
        return 2;
    }
    Console nes;
    if (!nes.load(cart, error)) {
        std::fprintf(stderr, "%s: %s\n", argv[1], error.c_str());
        return 2;
    }
    if (align >= 0) nes.ppu_dots_before_access = align;

    if (frames >= 0) {
        std::vector<int16_t> audio;
        for (long f = 0; f < frames; ++f) {
            for (const Press& p : presses)
                if (p.frame == f) nes.set_buttons(0, p.buttons);
            nes.run_frame();
            if (wav) nes.take_audio(audio);
        }
        if (wav && !write_wav(audio, wav)) {
            std::fprintf(stderr, "cannot write %s\n", wav);
            return 2;
        }
        if (ppm && !write_ppm(nes, ppm)) {
            std::fprintf(stderr, "cannot write %s\n", ppm);
            return 2;
        }
        return 0;
    }

    long reset_at = -1;
    for (long f = 0; f < 60 * 120; ++f) {
        nes.run_frame();
        if (nes.peek(0x6001) != 0xDE || nes.peek(0x6002) != 0xB0 || nes.peek(0x6003) != 0x61)
            continue;
        const uint8_t status = nes.peek(0x6000);
        if (status == 0x80) continue;
        if (status == 0x81) {
            // The ROM wants the reset button; press it a few frames later.
            if (reset_at < 0) reset_at = f + 6;
            if (f == reset_at) {
                nes.reset();
                reset_at = -1;
            }
            continue;
        }
        std::printf("%s", message(nes).c_str());
        if (ppm) write_ppm(nes, ppm);
        return status == 0 ? 0 : 1;
    }
    std::printf("timed out (no result at $6000)\n");
    if (ppm) write_ppm(nes, ppm);
    return 1;
}
