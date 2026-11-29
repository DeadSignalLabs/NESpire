// What the GPU needs to draw a frame, recorded by the PPU as it runs.
//
// For each visible line the log holds the bytes the PPU actually fetched:
// 34 background tiles (2 prefetched on the line before, 32 on the line)
// and the line's 8 sprites, plus the mask, fine X and palette as they were
// at the line's first pixel. Mid-line scroll changes and CHR bank switches
// need no special handling: they change what gets fetched.
//
// A few things can't be rebuilt from fetches: rendering being off, or a
// write to $2001, the palette or fine X while the line is being drawn.
// Such lines are flagged irregular and drawn from the reference PPU's
// pixels instead, so output stays exact. Games do this on a handful of
// lines at most (status-bar splits), or for whole frames while the screen
// is blanked.
//
// The log is packed into 32-bit words in the layout compose.comp reads.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace nespire {

struct FrameLog {
    static constexpr int kLines = 240;
    static constexpr int kTiles = 34;

    // Word layout of one line, shared with src/render/shaders/compose.comp.
    static constexpr int kWordHeader = 0;    // mask | fine_x << 8 | flags << 16 | sprites << 24
    static constexpr int kWordPalette = 1;   // 8 words, 32 palette bytes
    static constexpr int kWordTiles = 9;     // 34 words: lo | hi << 8 | attribute << 16
    static constexpr int kWordSprites = 43;  // 8 words: x | attr << 8 | lo << 16 | hi << 24
    static constexpr int kLineWords = 52;

    static constexpr uint32_t kFlagIrregular = 0x01;

    std::array<uint32_t, kLines * kLineWords> words{};

    uint32_t* line(int y) { return &words[size_t(y) * kLineWords]; }
    const uint32_t* line(int y) const { return &words[size_t(y) * kLineWords]; }
};

}  // namespace nespire
