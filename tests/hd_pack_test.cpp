// Makes and checks HD packs (src/hd/hd_pack.h).
//
//   hd_pack_test make <rom.nes> <out folder> [--scale N] [--style nearest|epx] [--frames N]
//     Plays the ROM (pseudo-random input from frame 120, as gpu_compare)
//     and writes a Mesen-format pack with art for every tile and palette it
//     drew: hires.txt and tiles<N>.png. `nearest` repeats each pixel, so
//     the pack must draw exactly what the reference PPU draws, scaled up;
//     `epx` smooths edges (EPX/Scale2x, run twice for 4x), to see the art.
//
//   hd_pack_test check <rom.nes> <pack folder> [--frames N] [--png out.png] [--device TEXT]
//     Plays the ROM with the pack on the GPU compose pass and compares every
//     frame with the reference PPU's frame, each pixel repeated `scale`
//     times. With a `nearest` pack every frame must match, except where the
//     game changes the palette mid-line or uses greyscale or emphasis (HD
//     art doesn't follow those yet). --png saves the last frame;
//     --time-only skips the readback and the comparison, to time compose;
//     --manifest adds a game's effects (drop shadows), so frames won't match;
//     --max-scale N draws the pack at most N times 256x240 (as the core's
//     scale limit option).
//
// Exit status: 0 on success (check: every frame matched), 1 on mismatches,
// 2 on errors.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include <png.h>

#include "core/cartridge.h"
#include "core/console.h"
#include "core/palette.h"
#include "hd/effect_manifest.h"
#include "hd/hd_pack.h"
#include "headless_gpu.h"

using namespace nespire;

namespace {

uint8_t pad(uint32_t& seed) {
    seed = seed * 1103515245u + 12345u;
    uint8_t b = uint8_t(seed >> 16);
    if ((b & 0x30) == 0x30) b &= ~0x20;
    if ((b & 0xC0) == 0xC0) b &= ~0x40;
    return b;
}

bool load_rom(const std::string& path, Cartridge& cart, Console& console) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8_t> image((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string error;
    if (image.empty() || !load_cartridge(image.data(), image.size(), cart, error) || !console.load(cart, error)) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), error.empty() ? "cannot read" : error.c_str());
        return false;
    }
    return true;
}

bool write_png(const std::string& path, uint32_t w, uint32_t h, const uint32_t* rgba) {
    png_image png;
    std::memset(&png, 0, sizeof(png));
    png.version = PNG_IMAGE_VERSION;
    png.width = w;
    png.height = h;
    png.format = PNG_FORMAT_RGBA;
    return png_image_write_to_file(&png, path.c_str(), 0, rgba, 0, nullptr) != 0;
}

uint32_t rgba(int colour) {
    const Rgb c = ntsc_palette()[colour & 0x3F];
    return 0xFF000000u | uint32_t(c.b) << 16 | uint32_t(c.g) << 8 | c.r;
}

// One pass of EPX (Scale2x) over a grid of colour indices.
std::vector<uint8_t> epx(const std::vector<uint8_t>& in, int n) {
    std::vector<uint8_t> out(size_t(4) * n * n);
    auto at = [&](int x, int y) { return in[size_t(std::clamp(y, 0, n - 1)) * n + std::clamp(x, 0, n - 1)]; };
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const uint8_t p = at(x, y), a = at(x, y - 1), b = at(x + 1, y), c = at(x - 1, y), d = at(x, y + 1);
            uint8_t o1 = p, o2 = p, o3 = p, o4 = p;
            if (c == a && c != d && a != b) o1 = a;
            if (a == b && a != c && b != d) o2 = b;
            if (d == c && d != b && c != a) o3 = c;
            if (b == d && b != a && d != c) o4 = d;
            const size_t w = size_t(2) * n;
            out[(2 * y) * w + 2 * x] = o1;
            out[(2 * y) * w + 2 * x + 1] = o2;
            out[(2 * y + 1) * w + 2 * x] = o3;
            out[(2 * y + 1) * w + 2 * x + 1] = o4;
        }
    return out;
}

// The tile's 8x8 pixels as 2-bit values, scaled to 8*scale.
std::vector<uint8_t> tile_pixels(const uint8_t* t16, int scale, bool smooth) {
    std::vector<uint8_t> px(64);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            const int bit = 7 - x;
            px[size_t(y) * 8 + x] = uint8_t(((t16[y] >> bit) & 1) | (((t16[y + 8] >> bit) & 1) << 1));
        }
    int n = 8;
    if (smooth && (scale == 2 || scale == 4)) {
        for (int s = scale; s > 1; s /= 2, n *= 2) px = epx(px, n);
        return px;
    }
    std::vector<uint8_t> out(size_t(64) * scale * scale);
    const int size = 8 * scale;
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) out[size_t(y) * size + x] = px[size_t(y / scale) * 8 + x / scale];
    return out;
}

int make(int argc, char** argv) {
    if (argc < 4) return 2;
    const std::string rom = argv[2], out = argv[3];
    int scale = 4;
    long frames = 1800;
    bool smooth = true;
    bool sprite_limit = true;
    for (int i = 4; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--scale" && i + 1 < argc) scale = std::atoi(argv[++i]);
        else if (a == "--frames" && i + 1 < argc) frames = std::atol(argv[++i]);
        else if (a == "--style" && i + 1 < argc) smooth = std::strcmp(argv[++i], "nearest") != 0;
        else if (a == "--no-sprite-limit") sprite_limit = false;
    }
    Cartridge cart;
    Console console;
    if (!load_rom(rom, cart, console)) return 2;
    const bool by_data = cart.chr.empty();
    console.ppu().set_draw_pixels(false);
    console.ppu().set_frame_log(true);
    console.ppu().set_sprite_limit(sprite_limit);

    // (tile key, palette) -> the tile's bytes, in the order first seen.
    struct Seen { std::string key; uint32_t palette; uint8_t data[16]; };
    std::vector<Seen> seen;
    std::map<std::pair<std::string, uint32_t>, size_t> index;
    uint32_t seed = 1;
    uint8_t buttons = 0;
    for (long f = 0; f < frames; ++f) {
        if (f >= 120 && f % 20 == 0) buttons = pad(seed);
        console.set_buttons(0, buttons);
        console.run_frame();
        const FrameLog& log = console.ppu().frame_log();
        if (!log.complete) continue;
        const auto& chr = console.mapper()->chr();
        for (int y = 0; y < FrameLog::kLines; ++y) {
            const uint32_t* line = log.line(y);
            const uint32_t pal_index = line[1] >> 16;
            if ((size_t(pal_index) + 1) * FrameLog::kPaletteWords > log.palettes.size()) continue;
            const uint32_t* pw = &log.palettes[size_t(pal_index) * FrameLog::kPaletteWords];
            auto pb = [&](uint32_t a) { return (pw[a >> 2] >> ((a & 3) * 8)) & 0x3F; };
            auto add = [&](uint32_t physical, uint32_t base) {
                const uint32_t tile = physical & 0xFFFFF0u;
                if (tile + 16 > chr.size()) return;
                const uint32_t palette = (base >= 0x10 ? 0xFFu : pb(0)) << 24 | pb(base + 1) << 16 | pb(base + 2) << 8 | pb(base + 3);
                std::string key;
                if (by_data) {
                    char hex[33];
                    for (int i = 0; i < 16; ++i) std::snprintf(hex + 2 * i, 3, "%02X", chr[tile + i]);
                    key = hex;
                } else {
                    char num[16];   // hex, as format 104 and later write it
                    std::snprintf(num, sizeof num, "%X", tile >> 4);
                    key = num;
                }
                if (index.count({key, palette})) return;
                index[{key, palette}] = seen.size();
                Seen s{key, palette, {}};
                std::memcpy(s.data, &chr[tile], 16);
                seen.push_back(s);
            };
            for (int t = 0; t < FrameLog::kTiles; ++t)
                add(line[FrameLog::kTileWords + t * 2 + 1] & 0xFFFFFF,
                    ((line[FrameLog::kTileWords + t * 2] >> 16) & 3) * 4);
            const int sprites = FrameLog::sprite_count(line);
            for (int s = 0; s < sprites; ++s)
                add(line[FrameLog::kSpriteWords + s * 2 + 1] & 0xFFFFFF,
                    0x10 + ((line[FrameLog::kSpriteWords + s * 2] >> 16) & 3) * 4);
        }
    }

    std::filesystem::create_directories(out);
    const int size = 8 * scale;
    const int per_row = std::max(1, 2048 / size);
    const int rows_per_image = std::max(1, 2048 / size);
    const size_t per_image = size_t(per_row) * rows_per_image;
    std::ofstream txt(out + "/hires.txt");
    txt << "<ver>106\n<scale>" << scale << "\n";
    const size_t images = (seen.size() + per_image - 1) / per_image;
    for (size_t img = 0; img < images; ++img) txt << "<img>tiles" << img << ".png\n";
    for (size_t img = 0; img < images; ++img) {
        const size_t first = img * per_image, count = std::min(per_image, seen.size() - first);
        const uint32_t w = uint32_t(per_row * size);
        const uint32_t h = uint32_t(((count + per_row - 1) / per_row) * size);
        std::vector<uint32_t> pixels(size_t(w) * h, 0);
        for (size_t k = 0; k < count; ++k) {
            const Seen& s = seen[first + k];
            const int tx = int(k % per_row) * size, ty = int(k / per_row) * size;
            const auto px = tile_pixels(s.data, scale, smooth);
            const int colours[4] = {0, int((s.palette >> 16) & 0x3F), int((s.palette >> 8) & 0x3F),
                                    int(s.palette & 0x3F)};
            for (int y = 0; y < size; ++y)
                for (int x = 0; x < size; ++x) {
                    const uint8_t v = px[size_t(y) * size + x];
                    pixels[size_t(ty + y) * w + size_t(tx + x)] = v ? rgba(colours[v]) : 0;
                }
            char pal[9];
            std::snprintf(pal, sizeof pal, "%08X", s.palette);   // sprite palettes start FF
            txt << "<tile>" << img << "," << s.key << "," << pal << "," << tx << "," << ty << ",1,N\n";
        }
        if (!write_png(out + "/tiles" + std::to_string(img) + ".png", w, h, pixels.data())) {
            std::fprintf(stderr, "cannot write %s/tiles%zu.png\n", out.c_str(), img);
            return 2;
        }
    }
    std::printf("%s: %zu tiles (%s), scale %d, %s, %zu image(s)\n", out.c_str(), seen.size(),
                by_data ? "CHR RAM, keyed by data" : "CHR ROM, keyed by index", scale,
                smooth ? "EPX" : "nearest", images);
    return 0;
}

int check(int argc, char** argv) {
    if (argc < 4) return 2;
    const std::string rom = argv[2], pack_path = argv[3];
    long frames = 1800;
    const char* png_out = nullptr;
    const char* device = nullptr;
    bool time_only = false;
    const char* manifest = nullptr;
    int max_scale = 0;
    bool sprite_limit = true;
    for (int i = 4; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--frames" && i + 1 < argc) frames = std::atol(argv[++i]);
        else if (a == "--png" && i + 1 < argc) png_out = argv[++i];
        else if (a == "--device" && i + 1 < argc) device = argv[++i];
        else if (a == "--time-only") time_only = true;
        else if (a == "--manifest" && i + 1 < argc) manifest = argv[++i];
        else if (a == "--max-scale" && i + 1 < argc) max_scale = std::atoi(argv[++i]);
        else if (a == "--no-sprite-limit") sprite_limit = false;
    }
    HdPack pack;
    std::string error;
    if (!pack.load(pack_path, error, max_scale)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    EffectManifest fx;
    if (manifest && !fx.load(manifest, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    Cartridge cart;
    Console console;
    if (!load_rom(rom, cart, console)) return 2;
    // Both outputs: the reference frame to compare with, and the log.
    console.ppu().set_draw_pixels(true);
    console.ppu().set_frame_log(true);
    console.ppu().set_sprite_limit(sprite_limit);

    uint32_t lut[512];
    for (int i = 0; i < 512; ++i) lut[i] = rgba(i & 0x3F);
    Gpu gpu;
    const uint32_t scale = uint32_t(pack.scale());
    if (!gpu.init(device, scale, &pack, lut, manifest != nullptr)) return 2;
    gpu.readback_on = !time_only;
    std::printf("device: %s; pack: scale %d, %d tiles\n", gpu.name.c_str(), pack.scale(), pack.stats().tiles);

    HdMatcher matcher;
    HdFrame hd_frame;
    const uint32_t w = gpu.width, h = gpu.height;
    std::vector<uint32_t> got(size_t(w) * h);
    long compared = 0, bad = 0, matched = 0, looked = 0;
    double match_ms = 0;
    std::string first;
    uint32_t seed = 1;
    uint8_t buttons = 0;
    for (long f = 0; f < frames; ++f) {
        if (f >= 120 && f % 20 == 0) buttons = pad(seed);
        console.set_buttons(0, buttons);
        console.run_frame();
        const FrameLog& log = console.ppu().frame_log();
        if (!log.complete || !console.ppu().frame_drawn()) continue;
        const auto m0 = std::chrono::steady_clock::now();
        matcher.build(&pack, manifest ? &fx : nullptr, log, console.mapper()->chr(), uint64_t(f), {}, hd_frame);
        match_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m0).count();
        matched += matcher.matched();
        looked += matcher.looked_up();
        const uint8_t* drawn = gpu.draw_rgba(log, &hd_frame);
        ++compared;
        if (time_only) continue;
        std::memcpy(got.data(), drawn, got.size() * 4);
        const uint16_t* want = console.ppu().framebuffer();
        for (uint32_t y = 0; y < h; ++y) {
            bool row_bad = false;
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t expect = lut[want[(y / scale) * FrameLog::kWidth + x / scale] & 0x3F];
                if (got[size_t(y) * w + x] == expect) continue;
                if (first.empty()) {
                    char buf[160];
                    std::snprintf(buf, sizeof buf, "frame %ld, x %u y %u (NES %u, %u): %08x, want %08x", f, x,
                                  y, x / scale, y / scale, got[size_t(y) * w + x], expect);
                    first = buf;
                }
                row_bad = true;
                break;
            }
            if (row_bad) {
                ++bad;
                break;
            }
        }
    }
    if (png_out && compared) write_png(png_out, w, h, got.data());
    std::printf("%s: %ld frames, %ld differ; %.1f%% of drawn tiles had HD art%s%s\n",
                std::filesystem::path(rom).filename().string().c_str(), compared, bad,
                looked ? 100.0 * double(matched) / double(looked) : 0.0, first.empty() ? "" : "; first: ",
                first.c_str());
    if (gpu.frames)
        std::printf("GPU: %.3f ms per frame at %ux%u (upload, compose, readback, wait)\n",
                    gpu.total_ms / double(gpu.frames), w, h);
    if (compared) std::printf("CPU tile matching: %.3f ms per frame\n", match_ms / double(compared));
    gpu.shutdown();
    return bad ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "make") == 0) return make(argc, argv);
    if (argc >= 4 && std::strcmp(argv[1], "check") == 0) return check(argc, argv);
    std::fprintf(stderr,
                 "usage: %s make <rom.nes> <out folder> [--scale N] [--style nearest|epx] [--frames N]\n"
                 "              [--no-sprite-limit]\n"
                 "       %s check <rom.nes> <pack folder> [--frames N] [--png out.png] [--device TEXT]\n"
                 "              [--time-only] [--manifest game.toml] [--max-scale N]\n"
                 "              [--no-sprite-limit]\n",
                 argv[0], argv[0]);
    return 2;
}
