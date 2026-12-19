// Checks that the frame log draws exactly what the reference PPU draws.
//
//   gpu_compare [options] <rom.nes | --dir folder> ...
//     --frames N      frames per ROM (default 600)
//     --device TEXT   use the first Vulkan device whose name contains TEXT
//     --no-gpu        check only the CPU compose of the log (no Vulkan)
//     --dump DIR      on the first mismatch of a ROM, write ref/got PPMs there
//
// Each ROM runs on two consoles fed the same input: one with the reference
// PPU drawing every pixel, one with drawing off and the frame log on (the
// GPU renderer's mode). Every frame, the log is drawn by the CPU compose
// (render/log_compose) and by the GPU compose pass, and both are compared
// pixel for pixel with the reference frame, as 9-bit values (colour index
// and emphasis): the GPU writes the value itself into the image through an
// identity lookup table, so colour conversion cannot hide a difference.
// The two consoles must also stay in step cycle for cycle, which checks
// that turning drawing off changes no timing (sprite 0 hit).
//
// Input: from frame 120 the pads get a fixed pseudo-random sequence, so
// games leave their title screens.
//
// Exit status: 0 if every frame matched, 1 otherwise, 2 on setup errors.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "core/cartridge.h"
#include "core/console.h"
#include "core/palette.h"
#include "render/log_compose.h"
#include "headless_gpu.h"

using namespace nespire;

namespace {

constexpr int kW = FrameLog::kWidth, kH = FrameLog::kLines;

// --- Comparison ------------------------------------------------------------------

void write_ppm(const std::string& path, const uint16_t* px) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", kW, kH);
    const auto& pal = ntsc_palette();
    for (int i = 0; i < kW * kH; ++i) {
        const Rgb c = pal[px[i] & 0x3F];
        const uint8_t rgb[3] = {c.r, c.g, c.b};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
}

struct Result {
    long frames = 0, cpu_bad = 0, gpu_bad = 0, cpu_lines = 0, max_events = 0;
    bool desync = false;
    std::string first;   // first mismatch, described
};

int diff(const uint16_t* a, const uint16_t* b) {
    for (int i = 0; i < kW * kH; ++i)
        if (a[i] != b[i]) return i;
    return -1;
}

uint8_t pad(uint32_t& seed) {
    seed = seed * 1103515245u + 12345u;
    uint8_t b = uint8_t(seed >> 16);
    if ((b & 0x30) == 0x30) b &= ~0x20;   // no up+down
    if ((b & 0xC0) == 0xC0) b &= ~0x40;   // no left+right
    return b;
}

bool run_rom(const std::string& path, long frames, Gpu* gpu, const char* dump, bool sprite_limit, Result& r) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8_t> image((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Cartridge cart;
    std::string error;
    if (image.empty() || !load_cartridge(image.data(), image.size(), cart, error)) return false;
    Console ref, test;
    if (!ref.load(cart, error) || !test.load(cart, error)) return false;
    test.ppu().set_draw_pixels(false);
    test.ppu().set_frame_log(true);
    ref.ppu().set_sprite_limit(sprite_limit);
    test.ppu().set_sprite_limit(sprite_limit);

    std::vector<uint16_t> cpu(kW * kH), got(kW * kH);
    uint32_t seed = 1;
    uint8_t buttons = 0;
    for (long f = 0; f < frames; ++f) {
        if (f >= 120 && f % 20 == 0) buttons = pad(seed);
        ref.set_buttons(0, buttons);
        test.set_buttons(0, buttons);
        ref.run_frame();
        test.run_frame();
        if (ref.cycles() != test.cycles()) {
            r.desync = true;
            if (r.first.empty()) r.first = "consoles out of step at frame " + std::to_string(f);
            return true;
        }
        const FrameLog& log = test.ppu().frame_log();
        if (!log.complete || !ref.ppu().frame_drawn()) continue;
        ++r.frames;
        r.cpu_lines += log.cpu_lines;
        r.max_events = std::max(r.max_events, long(log.events.size()));
        const uint16_t* want = ref.ppu().framebuffer();

        compose_frame(log, cpu.data());
        const int c = diff(cpu.data(), want);
        int g = -1;
        if (gpu) {
            gpu->draw(log, got.data());
            g = diff(got.data(), want);
        }
        if (c >= 0) ++r.cpu_bad;
        if (g >= 0) ++r.gpu_bad;
        if ((c >= 0 || g >= 0) && r.first.empty()) {
            const int i = c >= 0 ? c : g;
            const uint16_t* bad = c >= 0 ? cpu.data() : got.data();
            char buf[160];
            std::snprintf(buf, sizeof buf, "%s compose, frame %ld, x %d y %d: %03x, want %03x",
                          c >= 0 ? "CPU" : "GPU", f, i % kW, i / kW, bad[i], want[i]);
            r.first = buf;
            if (dump) {
                const std::string base = std::string(dump) + "/" + std::filesystem::path(path).stem().string();
                write_ppm(base + ".ref.ppm", want);
                write_ppm(base + ".got.ppm", bad);
            }
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    long frames = 600;
    const char* device = nullptr;
    const char* dump = nullptr;
    bool use_gpu = true;
    bool sprite_limit = true;
    std::vector<std::string> roms;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--frames" && i + 1 < argc) frames = std::atol(argv[++i]);
        else if (a == "--device" && i + 1 < argc) device = argv[++i];
        else if (a == "--dump" && i + 1 < argc) dump = argv[++i];
        else if (a == "--no-gpu") use_gpu = false;
        else if (a == "--no-sprite-limit") sprite_limit = false;
        else if (a == "--dir" && i + 1 < argc) {
            std::error_code ec;
            std::vector<std::string> found;
            for (auto it = std::filesystem::recursive_directory_iterator(argv[++i], ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                std::string ext = it->path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                if (ext == ".nes") found.push_back(it->path().string());
            }
            std::sort(found.begin(), found.end());
            roms.insert(roms.end(), found.begin(), found.end());
        } else {
            roms.push_back(a);
        }
    }
    if (roms.empty()) {
        std::fprintf(stderr, "usage: %s [--frames N] [--device TEXT] [--no-gpu] [--no-sprite-limit] [--dump DIR] "
                             "<rom.nes | --dir folder> ...\n", argv[0]);
        return 2;
    }

    Gpu gpu;
    if (use_gpu) {
        if (!gpu.init(device)) return 2;
        std::printf("device: %s\n", gpu.name.c_str());
    } else {
        std::printf("device: none (CPU compose only)\n");
    }

    int ran = 0, failed = 0, skipped = 0;
    for (const std::string& rom : roms) {
        Result r;
        if (!run_rom(rom, frames, use_gpu ? &gpu : nullptr, dump, sprite_limit, r)) {
            ++skipped;
            continue;
        }
        ++ran;
        const bool ok = !r.desync && !r.cpu_bad && !r.gpu_bad;
        if (!ok) ++failed;
        std::printf("%-4s %s: %ld frames, CPU-drawn lines %ld, max events %ld", ok ? "ok" : "FAIL",
                    std::filesystem::path(rom).filename().string().c_str(), r.frames, r.cpu_lines,
                    r.max_events);
        if (!ok) std::printf(", bad frames: CPU %ld, GPU %ld; first: %s", r.cpu_bad, r.gpu_bad, r.first.c_str());
        std::printf("\n");
        std::fflush(stdout);
    }
    std::printf("%d ROMs compared, %d failed, %d not loadable (unsupported mapper or not a ROM)\n", ran, failed,
                skipped);
    if (use_gpu && gpu.frames)
        std::printf("GPU: %.3f ms per frame (upload, compose, readback, wait)\n", gpu.total_ms / double(gpu.frames));
    gpu.shutdown();
    return failed ? 1 : (ran ? 0 : 2);
}
