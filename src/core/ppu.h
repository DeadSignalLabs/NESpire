// The 2C02 PPU, stepped one dot at a time.
//
// This is the cycle-accurate CPU-side PPU: it does the registers, timing,
// sprite 0 hit and overflow, and drives the PPU address bus as the real
// chip does, so mappers see the same fetches. Two outputs, each switchable:
// - it draws every pixel (the reference renderer from docs/ARCHITECTURE.md,
//   the test oracle and the software fallback);
// - it records a frame log (core/frame_log.h) that the GPU compose pass
//   draws the frame from.
// With drawing off it only works out sprite 0 hit, plus the pixels of the
// odd line the log cannot describe.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "core/frame_log.h"
#include "core/state.h"

namespace nespire {

class Mapper;

class Ppu {
public:
    static constexpr int kWidth = 256;
    static constexpr int kHeight = 240;

    // Also picks the VT02/VT03 extensions when the board has VT registers.
    void attach(Mapper* mapper);
    void power();
    void reset();

    // Advance one dot.
    void step();

    // CPU access to $2000-$2007 (callers pass the address; it is mirrored).
    uint8_t read_register(uint16_t addr);
    void write_register(uint16_t addr, uint8_t v);
    // One byte of OAM DMA ($4014).
    void write_oam_dma(uint8_t v) { oam_[oam_addr_++] = v; }

    // Level of the /NMI output (active high here): vblank flag and NMI enable.
    bool nmi_line() const { return (ctrl_ & 0x80) && vblank_; }
    // True once per frame, when vblank starts. Reading it clears it.
    bool take_frame_ready() {
        const bool r = frame_ready_;
        frame_ready_ = false;
        return r;
    }

    // 256x240 pixels: bits 0-5 colour index, bits 6-8 emphasis (R, G, B);
    // or, with bit 15 set (VT03 COLCOMP mode), bits 0-11 a VT03 colour
    // (vt03_palette() in core/palette.h).
    static constexpr uint16_t kVtColour = 0x8000;
    // Only complete when drawing was on for the whole frame (frame_drawn()).
    const uint16_t* framebuffer() const { return fb_.data(); }

    // Outputs. Drawing is on and logging off after power-on. Changes take
    // effect at once; the frame in progress is then incomplete.
    void set_draw_pixels(bool on);
    void set_frame_log(bool on);
    bool draw_pixels() const { return draw_pixels_; }
    bool frame_log_on() const { return log_on_; }

    // With the limit off, every sprite in range on a line is drawn, not
    // just the first 8 the hardware fetches. Display only: evaluation, the
    // overflow flag, sprite 0 hit and the fetches mappers see stay as on
    // hardware, and the extra sprites' patterns are read without bus side
    // effects, so emulation state (and save states) are unaffected. Not on
    // VT boards in their 16-colour or extended sprite modes.
    void set_sprite_limit(bool on) { sprite_limit_ = on; }
    bool sprite_limit() const { return sprite_limit_; }
    // The last finished frame's log (finished when vblank starts).
    const FrameLog& frame_log() const { return logs_[done_]; }
    // True if the last finished frame was drawn in full into framebuffer().
    bool frame_drawn() const { return drawn_; }

    // Emulation state only: not the outputs' settings, the framebuffer or
    // finished logs. States are taken between frames, where a log in
    // progress has nothing in it yet.
    void serialize(State& s);

    int scanline() const { return scanline_; }
    int dot() const { return dot_; }
    uint64_t frame() const { return frame_; }

private:
    uint8_t bus_read(uint16_t addr);
    void bus_write(uint16_t addr, uint8_t v);
    void idle_bus();
    uint8_t& palette_entry(uint16_t addr);
    // VT: pattern fetches go through the mapper's VT addressing.
    uint8_t pattern_read(uint16_t addr, bool sprite, bool high, unsigned ext);
    uint8_t vt_modes() const;                // $2010, 0 off VT boards
    uint8_t vt_pen_byte(unsigned i);         // palette RAM byte i ($3F00 + i)
    uint16_t output(uint8_t pen);            // framebuffer value for a pen
    uint8_t latch() const;
    void refresh_latch(uint8_t v, uint8_t bits);
    bool rendering() const { return (mask_ & 0x18) != 0; }

    void fetch_background();
    void load_background_shifters();
    void increment_x();
    void increment_y();
    void evaluate_sprites();
    int overflow_scan_dot() const;
    void fetch_sprite(int slot);
    void fetch_extra_sprites();
    void draw_pixel();
    uint8_t sprite_pixel(int i, int off, uint8_t modes) const;
    void check_sprite0();

    // Frame log.
    FrameLog& building() { return logs_[done_ ^ 1]; }
    void log_event(FrameLog::EventKind kind, uint32_t value);
    void log_v_change();
    static uint32_t shown_entry(uint16_t v);
    void log_line_start();
    void log_line_end();
    void log_tile(int line, int slot);
    void log_frame_end();
    void mark_chr(uint32_t physical);

    Mapper* mapper_ = nullptr;
    bool board_nt_ = false;   // mapper_->board_nametables()

    // Registers.
    uint8_t ctrl_ = 0, mask_ = 0;
    bool vblank_ = false, sprite0_hit_ = false, overflow_ = false;
    int overflow_dot_ = -1;   // dot this line's evaluation sets overflow, or -1
    uint8_t oam_addr_ = 0;
    uint16_t v_ = 0, t_ = 0;
    uint8_t fine_x_ = 0;
    bool w_ = false;
    uint8_t read_buffer_ = 0;
    uint8_t open_bus_ = 0;
    uint64_t latch_frame_[8]{};   // frame each latch bit was last driven
    static constexpr uint64_t kLatchDecayFrames = 36;

    // Timing.
    int scanline_ = 0, dot_ = 0;
    uint64_t frame_ = 0;
    uint64_t dots_ = 0;   // every dot stepped, never reset (mappers time A12 with it)
    bool odd_frame_ = false;
    bool skip_dot_ = false;
    bool suppress_vblank_ = false;
    bool frame_ready_ = false;

    // Background pipeline.
    uint8_t nt_byte_ = 0, at_bits_ = 0, pt_lo_ = 0, pt_hi_ = 0;
    uint16_t bg_lo_ = 0, bg_hi_ = 0, at_lo_ = 0, at_hi_ = 0;

    // Sprites: the next line's (being fetched) and the current line's.
    struct LineSprites {
        int count = 0;
        bool has_zero = false;
        uint8_t y[8]{}, tile[8]{}, attr[8]{}, x[8]{};
        uint8_t lo[8]{}, hi[8]{};   // pattern row, already flipped horizontally
        uint8_t index[8]{};         // OAM slot (frame log only)
        uint32_t chr[8]{};          // physical CHR address of the row (frame log only)
    };
    LineSprites next_, cur_;

    // Sprites past the hardware's 8, with the sprite limit off. Kept out of
    // LineSprites and save states: they only change pixels, and states are
    // taken between frames, before the pre-render line clears them.
    static constexpr int kExtraSprites = 64 - 8;
    struct ExtraSprites {
        int count = 0;
        uint8_t y[kExtraSprites]{}, tile[kExtraSprites]{}, attr[kExtraSprites]{}, x[kExtraSprites]{};
        uint8_t lo[kExtraSprites]{}, hi[kExtraSprites]{};   // already flipped horizontally
        uint8_t index[kExtraSprites]{};
        uint32_t chr[kExtraSprites]{};
    };
    ExtraSprites next_extra_, cur_extra_;
    bool sprite_limit_ = true;

    // Memory.
    std::array<uint8_t, 256> oam_{};
    std::array<uint8_t, 32> palette_{};
    std::array<uint8_t, 4096> vram_{};   // 2 KB CIRAM + 2 KB for four-screen boards

    std::array<uint16_t, kWidth * kHeight> fb_{};

    // Outputs.
    bool draw_pixels_ = true;
    bool draw_armed_ = false;   // drawing has been on since this frame began
    bool drawn_ = false;
    bool log_on_ = false;
    bool log_armed_ = false;    // logging has been on since the prefetch for line 0
    FrameLog logs_[2];
    int done_ = 0;              // logs_[done_] is finished, the other is being built

    // Frame log state for the line being drawn.
    uint32_t line_cpu_from_ = FrameLog::kNoCpuPixels;
    bool line_rendering_ = false;
    uint32_t line_first_event_ = 0;
    uint32_t line_shown_entry_ = 0;   // palette entry v selects, as last logged
    // Rendering during the prefetch (dots 321-337) for the next line.
    bool prefetch_on_ = false, prefetch_mixed_ = false;
    uint32_t palette_version_ = 0;       // bumped on every palette write
    uint32_t logged_palette_version_ = 0;
    std::vector<uint8_t> chr_seen_;      // per physical 1 KB CHR page, this frame

    // VT02/VT03 extensions (vt_ only). Kept out of LineSprites and saved
    // only for VT boards, so other games' save states keep their layout.
    bool vt_ = false;
    std::array<uint8_t, 224> vt_palette_{};   // $3F20-$3FFF, 8 bits, no mirroring
    uint8_t pt_lo2_ = 0, pt_hi2_ = 0;         // planes 2-3 of the fetched tile
    uint16_t bg_lo2_ = 0, bg_hi2_ = 0;
    uint8_t next_lo2_[8]{}, next_hi2_[8]{}, cur_lo2_[8]{}, cur_hi2_[8]{};
};

}  // namespace nespire
