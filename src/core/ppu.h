// The 2C02 PPU, stepped one dot at a time.
//
// This is the cycle-accurate CPU-side PPU: it does the registers, timing,
// sprite 0 hit and overflow, and drives the PPU address bus as the real
// chip does, so mappers see the same fetches. It also draws every pixel,
// which makes it the reference renderer from docs/ARCHITECTURE.md (the test
// oracle and the software fallback). The GPU renderer will later draw from
// a frame log instead; this class then gains a mode that skips pixels.
#pragma once

#include <array>
#include <cstdint>

#include "core/frame_log.h"

namespace nespire {

class Mapper;

class Ppu {
public:
    static constexpr int kWidth = 256;
    static constexpr int kHeight = 240;

    void attach(Mapper* mapper) { mapper_ = mapper; }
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

    // 256x240 pixels: bits 0-5 colour index, bits 6-8 emphasis (R, G, B).
    const uint16_t* framebuffer() const { return fb_.data(); }
    // What the GPU needs to redraw the frame; complete when a frame is ready.
    const FrameLog& frame_log() const { return log_; }

    int scanline() const { return scanline_; }
    int dot() const { return dot_; }
    uint64_t frame() const { return frame_; }

private:
    uint8_t bus_read(uint16_t addr);
    void bus_write(uint16_t addr, uint8_t v);
    uint8_t& palette_entry(uint16_t addr);
    uint8_t latch() const;
    void refresh_latch(uint8_t v, uint8_t bits);
    bool rendering() const { return (mask_ & 0x18) != 0; }

    void fetch_background();
    void load_background_shifters();
    void increment_x();
    void increment_y();
    void evaluate_sprites();
    void fetch_sprite(int slot);
    void draw_pixel();
    void start_log_line();
    void mark_midline_change();

    Mapper* mapper_ = nullptr;

    // Registers.
    uint8_t ctrl_ = 0, mask_ = 0;
    bool vblank_ = false, sprite0_hit_ = false, overflow_ = false;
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
    };
    LineSprites next_, cur_;

    // Memory.
    std::array<uint8_t, 256> oam_{};
    std::array<uint8_t, 32> palette_{};
    std::array<uint8_t, 4096> vram_{};   // 2 KB CIRAM + 2 KB for four-screen boards

    std::array<uint16_t, kWidth * kHeight> fb_{};
    FrameLog log_;
    uint32_t prefetched_tiles_[2]{};   // fetched at dots 321-336 for the next line
};

}  // namespace nespire
