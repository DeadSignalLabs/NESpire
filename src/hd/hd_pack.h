// HD packs: higher-resolution art for tiles, chosen by the tile's pattern
// data and palette (docs/ARCHITECTURE.md, "Tile identity" and "Rules").
//
// The first format read is Mesen's `hires.txt`, so existing packs work:
//   <ver>106
//   <scale>4
//   <img>tiles0.png
//   <tile>0,1234,0F161A30,64,32,1,N
// A <tile> line says: image 0, at (64, 32), holds the scale*8 square to
// draw for CHR tile 1234 (an index into CHR ROM; for CHR RAM games, 32 hex
// digits of the tile's 16 bytes) when drawn with palette 0F 16 1A 30
// (the backdrop colour, then the sub-palette's colours 1-3). Then
// brightness (1 = as drawn) and whether this is the tile's default art,
// used when no line matches its palette.
//
// Only unconditional <tile> lines are used for now. Lines with
// [conditions], <background>, <condition>, <options>, sound and the rest
// are counted and skipped.
//
// HdMatcher turns a frame log into one reference per drawn tile (0 = none,
// else entry + 1), which the compose pass reads to sample the art.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/frame_log.h"

namespace nespire {

class HdPack {
public:
    // Loads `path`: a hires.txt, or a folder holding one. Returns false and
    // sets `error` if nothing usable is there.
    bool load(const std::string& path, std::string& error);

    int scale() const { return scale_; }
    // Edge of one HD tile, in pixels.
    int tile_size() const { return 8 * scale_; }

    // What the compose pass reads, as 32-bit words: `entries()` first (one
    // per entry: atlas tile | brightness << 24, brightness 128 = 1.0), then
    // the atlas, tile after tile, tile_size()^2 RGBA8 words each (R in the
    // low byte), rows top to bottom.
    const std::vector<uint32_t>& gpu_words() const { return gpu_; }
    uint32_t entry_count() const { return entry_count_; }
    uint32_t atlas_tiles() const { return atlas_tiles_; }

    // Entry for a tile (`key`: CHR ROM tile index, or a hash of the 16
    // bytes for CHR RAM) drawn with `palette` (c0 << 24 | c1 << 16 | c2 << 8
    // | c3), or -1.
    int find(uint64_t key, uint32_t palette) const;
    bool keyed_by_data() const { return by_data_; }
    static uint64_t data_key(const uint8_t* tile16);

    struct Stats {
        int tiles = 0;           // <tile> lines used
        int skipped = 0;         // lines skipped (conditions, unsupported tags)
        int images = 0;
        int bad_lines = 0;
    };
    const Stats& stats() const { return stats_; }
    const std::string& folder() const { return folder_; }

private:
    static uint64_t pair_key(uint64_t key, uint32_t palette) {
        return key * 0x9E3779B97F4A7C15ull ^ palette;
    }

    int scale_ = 1;
    bool by_data_ = false;
    std::string folder_;
    std::vector<uint32_t> gpu_;
    uint32_t entry_count_ = 0, atlas_tiles_ = 0;
    // (key, palette) -> entries for exact matches; key -> default entry.
    struct Match { uint64_t key; uint32_t palette; int entry; };
    std::unordered_multimap<uint64_t, Match> exact_;
    std::unordered_map<uint64_t, int> defaults_;
    Stats stats_;
};

class HdMatcher {
public:
    // Words per line in `refs`: one per background tile, then one per
    // sprite, in the frame log's order.
    static constexpr int kLineRefs = FrameLog::kTiles + FrameLog::kSprites;   // 41

    // Fills `refs` (kLines * kLineRefs words) for `log`. `chr` is the
    // cartridge's CHR memory, as the log's physical addresses index it.
    void build(const HdPack& pack, const FrameLog& log, const std::vector<uint8_t>& chr,
               std::vector<uint32_t>& refs);

    // Tiles drawn with HD art in the last build(), and tiles drawn at all.
    int matched() const { return matched_; }
    int looked_up() const { return looked_up_; }

private:
    // (tile, palette) -> ref for this frame: a fixed open-addressing table,
    // emptied by bumping the generation, so build() doesn't allocate once
    // warmed up (it runs every frame).
    struct Slot {
        uint64_t key = 0;
        uint32_t ref = 0;
        uint32_t gen = 0;
    };
    static constexpr size_t kCacheSlots = 8192;   // a frame draws at most 9840 tiles, mostly repeats
    std::vector<Slot> cache_;
    uint32_t gen_ = 0;
    int matched_ = 0, looked_up_ = 0;
};

}  // namespace nespire
