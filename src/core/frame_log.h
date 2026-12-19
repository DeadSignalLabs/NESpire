// The frame log: what the timing PPU records during a frame so that the GPU
// can draw it afterwards (docs/ARCHITECTURE.md, "Frame log").
//
// Everything the compose pass reads is 32-bit words, laid out exactly as
// the GPU sees them (src/render/shaders/compose.comp repeats these
// constants; keep the two in step).
//
// Per visible line, one fixed-size record:
//   header word 0  bits 0-7 $2001 mask, 8-10 fine x, 11 rendering on at
//                  dot 1, 16-24 first dot drawn by the CPU (257 = none),
//                  31 slot 0 is sprite 0
//   header word 1  bits 0-14 v, 16-31 index into `palettes`
//   header word 2  bits 0-15 first event, 16-31 event count
//   header word 3  bits 0-15 row in `fallback` (0xFFFF = none), 16-22
//                  sprite count (0-64)
//   33 background tiles, 2 words each, in the order the shifters load them
//   (0-1 prefetched on the line before, 2-32 fetched on this line):
//     word 0  pattern low | pattern high << 8 | palette << 16
//     word 1  CHR address of the pattern row, physical (tile id = addr >> 4)
//   64 sprite slots, 2 words each, in OAM order: the 8 the PPU fetched
//   for this line, then with the sprite limit off (Ppu::set_sprite_limit)
//   the rest in range. Slots past the count hold stale data:
//     word 0  pattern low | pattern high << 8 | attributes << 16 | x << 24
//             (pattern bytes already flipped horizontally)
//     word 1  bits 0-23 physical CHR address of the row, 24-29 OAM index
//
// Events: one word each, bits 0-8 dot, 9-11 kind, 16-31 value. An event at
// dot d was a register access made between dots d-1 and d, so it applies
// to pixels from x = d-1 on.
//
// The background is stored as fetched rather than rebuilt from scroll
// registers: the timing PPU has to make those fetches anyway (mappers watch
// the PPU address bus), and storing the result makes mid-line scroll
// writes, CHR bank switches and VRAM writes exact for free.
//
// Lines the log cannot describe exactly (rendering switched on or off
// mid-line, or too many events) are drawn by the CPU from the dot where
// that happens, and those pixels go in `fallback`.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nespire {

struct FrameLog {
    static constexpr int kWidth = 256;
    static constexpr int kLines = 240;
    static constexpr int kTiles = 33;
    static constexpr int kSprites = 64;
    static constexpr int kHeaderWords = 4;
    static constexpr int kTileWords = kHeaderWords;
    static constexpr int kSpriteWords = kTileWords + kTiles * 2;
    static constexpr int kLineWords = kSpriteWords + kSprites * 2;   // 198
    static constexpr int kMaxEvents = 4096;
    static constexpr int kPaletteWords = 8;     // 32 bytes
    static constexpr int kFallbackWords = 128;  // 256 pixels, 16 bits each
    static constexpr uint32_t kNoCpuPixels = 257;
    static constexpr uint32_t kNoFallback = 0xFFFF;

    enum EventKind : uint32_t {
        kEventMask = 0,      // value: $2001
        kEventFineX = 1,     // value: fine x
        kEventPalette = 2,   // value: palette address (folded) << 8 | colour
        kEventV = 3,         // value: v (only matters while rendering is off)
    };

    static uint32_t event(uint32_t dot, EventKind kind, uint32_t value) {
        return dot | uint32_t(kind) << 9 | value << 16;
    }

    FrameLog() : lines(size_t(kLines) * kLineWords, 0) {}

    uint32_t* line(int y) { return &lines[size_t(y) * kLineWords]; }
    const uint32_t* line(int y) const { return &lines[size_t(y) * kLineWords]; }
    static int sprite_count(const uint32_t* line) { return int((line[3] >> 16) & 0x7F); }
    static void set_sprite_count(uint32_t* line, int n) {
        line[3] = (line[3] & 0xFFFFu) | uint32_t(n) << 16;
    }

    // Read by the compose pass.
    std::vector<uint32_t> lines;
    std::vector<uint32_t> events;
    std::vector<uint32_t> palettes;   // kPaletteWords per palette
    std::vector<uint32_t> fallback;   // kFallbackWords per row

    // Snapshots at the end of the frame (vblank start), for the passes that
    // come after compose (tile rules, HD packs). The compose pass does not
    // read them.
    std::array<uint8_t, 4096> nametables{};
    std::array<uint8_t, 32> palette{};
    std::array<uint8_t, 256> oam{};
    std::vector<uint32_t> chr_pages;  // physical 1 KB CHR pages fetched this frame
    std::vector<uint8_t> chr;         // their contents, 1 KB each, same order

    uint64_t frame = 0;
    // False when logging was not on for the whole frame (the first frame
    // after turning it on); such a log must not be drawn.
    bool complete = false;
    int cpu_lines = 0;   // lines with any CPU-drawn pixels
};

}  // namespace nespire
