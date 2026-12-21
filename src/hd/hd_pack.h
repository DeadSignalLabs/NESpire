// HD packs: higher-resolution art for tiles, chosen by the tile's pattern
// data, palette and conditions (docs/ARCHITECTURE.md, "Tile identity" and
// "Rules").
//
// The format read is Mesen's `hires.txt`, so existing packs work, with
// Mesen's rules (checked against its source, Core/HdPackLoader.cpp,
// HdPackConditions.h and HdNesPack.cpp):
//
//   <ver>104
//   <scale>4
//   <img>tiles0.png
//   <condition>near,tileNearby,8,0,1A3,0f161a30
//   [near&!other]<tile>0,4D2,0F161A30,64,32,1,N
//   <background>sky.png,1,0,0,Y
//
// A <tile> line says: image 0, at (64, 32), holds the scale*8 square to
// draw for CHR tile 4D2 (the tile's number in CHR ROM, hex from version 104
// and decimal before; or 32 hex digits of its 16 bytes, for CHR RAM games)
// drawn with palette 0F 16 1A 30, when every condition in [] holds. The
// palette is the four colors the tile can show, color 0 first: for
// background tiles color 0 is the backdrop, for sprites it is written FF.
// Then brightness (1 = as drawn) and whether this is the tile's default art,
// used for any palette when the tile has no line for its own.
//
// Lookup, as Mesen: the lines for the tile and its exact palette, in file
// order, first one whose conditions hold; only if the tile has no line for
// that palette, its default lines the same way.
//
// Conditions: tileAtPosition, spriteAtPosition (absolute screen pixel),
// tileNearby, spriteNearby (relative to the pixel being drawn; sprites flip
// the offset with the sprite), memoryCheck, memoryCheckConstant,
// frameRange, positionCheckX/Y (the pixel's screen position) and
// originPositionCheckX/Y (the screen position of the tile's top-left
// corner, which can be negative and then compares as a large unsigned
// number, as in Mesen), both from version 108 with a decimal operand. Built
// in, used without a <condition> line: hmirror, vmirror, bgpriority (sprite
// attributes; false for background tiles) and, from version 107,
// sppalette0-3 (the sprite's palette). `!name` negates; `&` joins. Background
// tiles are checked at their first pixel on the line (Mesen caches them per
// 8 pixels the same way), sprites at their left edge, so positionCheckX sees
// one x per tile per line where Mesen sees every pixel.
//
// <background> lines draw a whole image behind or between the layers
// (priority 0-39: 0-9 behind everything, 10-19 behind the background tiles,
// 20-29 behind front sprites, 30-39 in front): per priority, the first
// whose conditions hold this frame, higher priorities drawn on top.
//
// Sound, played by HdAudio (hd/hd_audio.h):
//
//   <bgm>0,3,music/stage1.ogg,88200
//   <sfx>0,7,sfx/coin.ogg
//
// album, track (decimal, 0-255), an Ogg Vorbis file relative to the pack,
// and for music an optional loop point in sample frames (0 or past the end:
// the start). A later line for the same album and track replaces the
// earlier one; a file that isn't there drops its line, as Mesen does. From
// version 109 more fields than these make a bad line; before that the
// extra ones are ignored, as in Mesen2. <options>alternateRegisterRange moves the sound
// registers (HdAudio). Other <options> are skipped.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/frame_log.h"

namespace nespire {

class HdPack {
public:
    // Loads `path`: a hires.txt, or a folder holding one. Returns false and
    // sets `error` if nothing usable is there. With `max_scale`, a pack made
    // for a larger scale is drawn at the largest scale that divides its own
    // and is at most `max_scale`, its art averaged down at load time (for
    // weaker GPUs: 4x costs about four times 2x). With `audio_only`, only
    // the sound lines are read (no images): for frontends without Vulkan.
    bool load(const std::string& path, std::string& error, int max_scale = 0, bool audio_only = false);

    int scale() const { return scale_; }
    int native_scale() const { return native_scale_ ? native_scale_ : scale_; }
    int tile_size() const { return 8 * scale_; }
    bool keyed_by_data() const { return by_data_; }
    static uint64_t data_key(const uint8_t* tile16);

    // What the compose pass reads. A storage buffer of 32-bit words:
    //   [0, entry_count)       one per <tile> line: atlas tile | brightness << 24
    //                          (brightness 128 = 1.0)
    //   [bg_table_at, ...)     kBgWords per background: x, y, layer in the
    //                          texture, width, height, left, top, brightness
    //                          (0-255, 255 = as drawn), H and V scroll ratio
    //                          (float bits); width 0 = not placed
    // and a texture array, RGBA8 (R in the low byte), texture_width() x
    // texture_height() x texture_layers(): the atlas tiles in a grid,
    // atlas_cols() x atlas_rows() tiles per layer (tile t is at column t %
    // cols, row (t / cols) % rows, layer t / (cols * rows)), then the
    // background images. A texture rather than a buffer because the Pi 5's
    // GPU reads 2D-local data far faster from its tiled texture layout.
    static constexpr uint32_t kBgWords = 10;
    static constexpr uint32_t kMaxTexture = 4096;   // Vulkan's guaranteed minimum
    const std::vector<uint32_t>& gpu_words() const { return gpu_; }
    // Any <tile> or <background> lines (an audio-only pack has none).
    bool has_graphics() const { return !entries_.empty() || !backgrounds_.empty(); }
    uint32_t entry_count() const { return uint32_t(entries_.size()); }
    uint32_t atlas_tiles() const { return atlas_tiles_; }
    uint32_t bg_table_at() const { return bg_table_at_; }
    size_t background_count() const { return backgrounds_.size(); }
    const std::vector<uint32_t>& texture() const { return tex_; }
    uint32_t texture_width() const { return tex_width_; }
    uint32_t texture_height() const { return tex_height_; }
    uint32_t texture_layers() const { return tex_layers_; }
    uint32_t atlas_cols() const { return atlas_cols_; }
    uint32_t atlas_rows() const { return atlas_rows_; }

    struct Stats {
        int tiles = 0;            // <tile> lines used
        int conditional = 0;      // of which with conditions
        int conditions = 0;       // <condition> lines
        int backgrounds = 0;
        int images = 0;
        int bgm = 0, sfx = 0;     // sound lines used
        int skipped = 0;          // tags not supported (options, ...)
        int bad_lines = 0;
        int unknown_conditions = 0;   // names used but never defined (ignored, as Mesen does)
        std::vector<std::string> missing_images;   // listed but unreadable: their lines are skipped
        std::vector<std::string> missing_audio;    // the same for <bgm> and <sfx> files
    };
    const Stats& stats() const { return stats_; }
    const std::string& folder() const { return folder_; }

    struct AudioTrack {
        std::string path;     // the folder's path joined with the line's
        uint32_t loop = 0;    // <bgm>: sample frame to loop back to
    };
    // Keyed by album * 256 + track.
    const std::map<uint16_t, AudioTrack>& bgm() const { return bgm_; }
    const std::map<uint16_t, AudioTrack>& sfx() const { return sfx_; }
    bool has_audio() const { return !bgm_.empty() || !sfx_.empty(); }
    bool alternate_registers() const { return alternate_registers_; }

private:
    friend class HdMatcher;

    enum class Cond : uint8_t {
        TileAtPosition, SpriteAtPosition, TileNearby, SpriteNearby, MemoryCheck,
        MemoryCheckConstant, FrameRange, HMirror, VMirror, BgPriority, PositionCheckX, PositionCheckY,
        OriginPositionCheckX, OriginPositionCheckY, SpritePalette,
    };
    struct Condition {
        std::string name;
        Cond type = Cond::FrameRange;
        int x = 0, y = 0;
        uint64_t key = 0;
        uint32_t palette = 0;
        uint32_t a = 0, b = 0;   // memory: addresses (bit 31 = PPU) or constant; frameRange: operands;
                                 // position checks: operand in a; sppalette: palette in a
        uint8_t op = 0;          // == != > < <= >= (memory and position checks)
        uint8_t mask = 0xFF;
    };
    struct Use {
        uint32_t index;
        bool negate;
    };
    struct Entry {
        uint32_t uses_at = 0, uses = 0;   // range in uses_
    };
    struct Bucket {
        std::vector<uint32_t> entries;    // file order
    };
    struct Background {
        uint32_t uses_at = 0, uses = 0;
        int priority = 10;
    };
    struct KeyHash {
        size_t operator()(const std::pair<uint64_t, uint32_t>& k) const {
            return size_t(k.first * 0x9E3779B97F4A7C15ull ^ k.second);
        }
    };

    const Bucket* bucket(uint64_t key, uint32_t palette) const;

    int scale_ = 1;
    int native_scale_ = 0;   // the pack's own, when drawn smaller
    int version_ = 0;
    bool by_data_ = false;
    std::string folder_;
    std::vector<uint32_t> gpu_, tex_;
    uint32_t atlas_tiles_ = 0, bg_table_at_ = 0;
    uint32_t tex_width_ = 1, tex_height_ = 1, tex_layers_ = 1, atlas_cols_ = 1, atlas_rows_ = 1;
    std::vector<Condition> conditions_;
    std::vector<Use> uses_;
    std::vector<Entry> entries_;
    std::vector<Background> backgrounds_;
    std::unordered_map<std::pair<uint64_t, uint32_t>, Bucket, KeyHash> buckets_;
    std::map<uint16_t, AudioTrack> bgm_, sfx_;
    bool alternate_registers_ = false;
    Stats stats_;
};

class EffectManifest;

// One frame's HD and effect data for the compose pass.
struct HdFrame {
    // Words per line: one per background tile, then one per sprite, in the
    // frame log's order: bits 0-30 entry + 1 (0 = no art), bit 31 = casts a
    // drop shadow.
    static constexpr int kLineRefs = FrameLog::kTiles + FrameLog::kSprites;   // 97
    static constexpr uint32_t kCaster = 0x80000000u;
    static constexpr uint32_t kNone = 0xFFFFFFFFu;

    std::vector<uint32_t> refs;
    // Background images, as Mesen draws them: for each priority 0-39, the
    // first in file order whose conditions hold. Layer l (priorities
    // 10l-10l+9) uses slots [10l, 10l + bg_count[l]), lowest priority
    // first (drawn underneath).
    static constexpr int kBgPerLayer = 10;
    static constexpr int kBgSlots = 4 * kBgPerLayer;
    std::array<uint32_t, kBgSlots> backgrounds{};
    std::array<uint32_t, 4> bg_count{};
    // Drop shadow: offset in NES pixels, strength 0-255 (0 = off).
    int shadow_x = 0, shadow_y = 0;
    uint32_t shadow_strength = 0;
};

class HdMatcher {
public:
    // Reads CPU memory ($0000-$FFFF) or, with bit 31 set, PPU memory, for
    // memoryCheck conditions. Must have no side effects.
    using Peek = std::function<uint8_t(uint32_t)>;

    // Fills `out` for `log`. `pack` and `fx` may each be null. `chr` is the
    // cartridge's CHR memory, as the log's physical addresses index it.
    void build(const HdPack* pack, const EffectManifest* fx, const FrameLog& log,
               const std::vector<uint8_t>& chr, uint64_t frame, const Peek& peek, HdFrame& out);

    // Tiles drawn with HD art in the last build(), and tiles drawn at all.
    int matched() const { return matched_; }
    int looked_up() const { return looked_up_; }

private:
    // What each line drew, for conditions that look at other pixels.
    struct Screen {
        std::array<uint8_t, FrameLog::kLines> fine_x{};
        std::array<uint8_t, FrameLog::kLines> sprites{};
        std::array<uint64_t, FrameLog::kLines * FrameLog::kTiles> bg_key{};
        std::array<uint32_t, FrameLog::kLines * FrameLog::kTiles> bg_palette{};
        std::array<uint64_t, FrameLog::kLines * FrameLog::kSprites> sp_key{};
        std::array<uint32_t, FrameLog::kLines * FrameLog::kSprites> sp_palette{};
        std::array<int16_t, FrameLog::kLines * FrameLog::kSprites> sp_x{};
        std::array<uint8_t, FrameLog::kLines * FrameLog::kSprites> sp_attr{};
    };
    struct Context {
        const HdPack* pack;
        uint64_t frame;
        const Peek* peek;
    };
    // The tile being matched: the pixel it is checked at, the screen
    // position of its top-left corner, and for sprites the attributes.
    struct Where {
        int x = 0, y = 0;
        int ox = 0, oy = 0;
        int attr = 0;
        bool sprite = false;
    };

    bool holds(const HdPack& pack, const HdPack::Use& use, const Where& w, const Context& ctx);
    bool all_hold(const HdPack& pack, uint32_t at, uint32_t n, const Where& w, const Context& ctx);
    bool bg_at(int index, uint64_t key, uint32_t palette) const;
    bool sprite_at(int index, uint64_t key, uint32_t palette) const;
    uint32_t find(const HdPack& pack, uint64_t key, uint32_t palette, const Where& w, const Context& ctx);

    struct Slot {
        uint64_t key = 0;
        uint32_t ref = 0;
        uint32_t gen = 0;
    };
    static constexpr size_t kCacheSlots = 8192;
    std::vector<Slot> cache_;   // (tile, palette) -> ref, for tiles whose lines have no conditions
    uint32_t gen_ = 0;
    Screen screen_;
    int matched_ = 0, looked_up_ = 0;
};

}  // namespace nespire
