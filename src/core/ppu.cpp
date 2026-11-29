#include "core/ppu.h"

#include "core/mapper.h"

namespace nespire {

namespace {

uint8_t reverse_bits(uint8_t b) {
    b = uint8_t((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = uint8_t((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = uint8_t((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

}  // namespace

void Ppu::power() {
    reset();
    vblank_ = sprite0_hit_ = overflow_ = false;
    oam_addr_ = 0;
    v_ = 0;
    oam_.fill(0);
    palette_.fill(0);
    vram_.fill(0);
    fb_.fill(0);
    scanline_ = 0;
    dot_ = 0;
    frame_ = 0;
}

void Ppu::reset() {
    ctrl_ = mask_ = 0;
    t_ = 0;
    fine_x_ = 0;
    w_ = false;
    read_buffer_ = 0;
    odd_frame_ = false;
    suppress_vblank_ = false;
    next_ = cur_ = LineSprites{};
}

// --- PPU bus -----------------------------------------------------------------

uint8_t& Ppu::palette_entry(uint16_t addr) {
    addr &= 0x1F;
    // $3F10/$3F14/$3F18/$3F1C mirror the backdrop entries below them.
    if ((addr & 0x13) == 0x10) addr &= 0x0F;
    return palette_[addr];
}

uint8_t Ppu::bus_read(uint16_t addr) {
    addr &= 0x3FFF;
    mapper_->ppu_address(addr);
    if (addr < 0x2000) return mapper_->chr_read(addr);
    const unsigned page = mapper_->nt_page((addr >> 10) & 3);
    return vram_[page * 0x400 + (addr & 0x3FF)];
}

void Ppu::bus_write(uint16_t addr, uint8_t v) {
    addr &= 0x3FFF;
    mapper_->ppu_address(addr);
    if (addr < 0x2000) {
        mapper_->chr_write(addr, v);
    } else if (addr < 0x3F00) {
        const unsigned page = mapper_->nt_page((addr >> 10) & 3);
        vram_[page * 0x400 + (addr & 0x3FF)] = v;
    } else {
        mark_midline_change();
        palette_entry(addr) = v & 0x3F;
    }
}

// --- CPU registers -----------------------------------------------------------

uint8_t Ppu::read_register(uint16_t addr) {
    switch (addr & 7) {
    case 2: {
        uint8_t r = uint8_t((latch() & 0x1F) | (sprite0_hit_ ? 0x40 : 0) |
                            (overflow_ ? 0x20 : 0));
        // Reading just before vblank starts returns it clear and stops it
        // being set (and so the NMI) this frame.
        if (scanline_ == 241 && dot_ == 1) suppress_vblank_ = true;
        else if (vblank_) r |= 0x80;
        vblank_ = false;
        w_ = false;
        refresh_latch(r, 0xE0);
        return r;
    }
    case 4: {
        uint8_t r = oam_[oam_addr_];
        if ((oam_addr_ & 3) == 2) r &= 0xE3;   // attribute bits 2-4 don't exist
        refresh_latch(r, 0xFF);
        return r;
    }
    case 7: {
        uint8_t r;
        if ((v_ & 0x3FFF) >= 0x3F00) {
            r = uint8_t((palette_entry(v_) & ((mask_ & 0x01) ? 0x30 : 0x3F)) |
                        (latch() & 0xC0));
            read_buffer_ = bus_read(v_ - 0x1000);   // the nametable byte underneath
        } else {
            r = read_buffer_;
            read_buffer_ = bus_read(v_);
        }
        const bool palette = (v_ & 0x3FFF) >= 0x3F00;
        v_ = uint16_t((v_ + ((ctrl_ & 0x04) ? 32 : 1)) & 0x7FFF);
        refresh_latch(r, palette ? 0x3F : 0xFF);
        return r;
    }
    default:
        return latch();   // write-only registers read back the latch
    }
}

// The I/O latch holds the last value on the PPU's data pins. Each bit
// fades to 0 if nothing drives it for a while (about 600 ms on hardware).
uint8_t Ppu::latch() const {
    uint8_t v = open_bus_;
    for (int b = 0; b < 8; ++b)
        if (frame_ - latch_frame_[b] > kLatchDecayFrames) v &= uint8_t(~(1u << b));
    return v;
}

void Ppu::refresh_latch(uint8_t v, uint8_t bits) {
    open_bus_ = uint8_t((latch() & ~bits) | (v & bits));
    for (int b = 0; b < 8; ++b)
        if (bits & (1u << b)) latch_frame_[b] = frame_;
}

void Ppu::write_register(uint16_t addr, uint8_t v) {
    refresh_latch(v, 0xFF);
    switch (addr & 7) {
    case 0:
        ctrl_ = v;
        t_ = uint16_t((t_ & ~0x0C00) | ((v & 0x03) << 10));
        break;
    case 1:
        mark_midline_change();
        mask_ = v;
        break;
    case 3: oam_addr_ = v; break;
    case 4: oam_[oam_addr_++] = v; break;
    case 5:
        if (!w_) {
            t_ = uint16_t((t_ & ~0x001F) | (v >> 3));
            if ((v & 7) != fine_x_) mark_midline_change();
            fine_x_ = v & 7;
        } else {
            t_ = uint16_t((t_ & ~0x73E0) | ((v & 0x07) << 12) | ((v & 0xF8) << 2));
        }
        w_ = !w_;
        break;
    case 6:
        if (!w_) {
            t_ = uint16_t((t_ & 0x00FF) | ((v & 0x3F) << 8));
        } else {
            t_ = uint16_t((t_ & 0xFF00) | v);
            v_ = t_;
        }
        w_ = !w_;
        break;
    case 7:
        bus_write(v_, v);
        v_ = uint16_t((v_ + ((ctrl_ & 0x04) ? 32 : 1)) & 0x7FFF);
        break;
    default: break;
    }
}

// --- Background --------------------------------------------------------------

void Ppu::increment_x() {
    if ((v_ & 0x001F) == 31) {
        v_ &= ~0x001F;
        v_ ^= 0x0400;
    } else {
        ++v_;
    }
}

void Ppu::increment_y() {
    if ((v_ & 0x7000) != 0x7000) {
        v_ += 0x1000;
        return;
    }
    v_ &= ~0x7000;
    int y = (v_ & 0x03E0) >> 5;
    if (y == 29) {
        y = 0;
        v_ ^= 0x0800;
    } else if (y == 31) {
        y = 0;
    } else {
        ++y;
    }
    v_ = uint16_t((v_ & ~0x03E0) | (y << 5));
}

void Ppu::load_background_shifters() {
    bg_lo_ = uint16_t((bg_lo_ & 0xFF00) | pt_lo_);
    bg_hi_ = uint16_t((bg_hi_ & 0xFF00) | pt_hi_);
    at_lo_ = uint16_t((at_lo_ & 0xFF00) | ((at_bits_ & 1) ? 0xFF : 0x00));
    at_hi_ = uint16_t((at_hi_ & 0xFF00) | ((at_bits_ & 2) ? 0xFF : 0x00));
}

void Ppu::fetch_background() {
    switch ((dot_ - 1) & 7) {
    case 0:
        load_background_shifters();
        nt_byte_ = bus_read(0x2000 | (v_ & 0x0FFF));
        break;
    case 2: {
        const uint8_t at = bus_read(0x23C0 | (v_ & 0x0C00) | ((v_ >> 4) & 0x38) | ((v_ >> 2) & 0x07));
        const int shift = ((v_ >> 4) & 0x04) | (v_ & 0x02);
        at_bits_ = (at >> shift) & 3;
        break;
    }
    case 4:
        pt_lo_ = bus_read(uint16_t(((ctrl_ & 0x10) << 8) + nt_byte_ * 16 + ((v_ >> 12) & 7)));
        break;
    case 6: {
        pt_hi_ = bus_read(uint16_t(((ctrl_ & 0x10) << 8) + nt_byte_ * 16 + ((v_ >> 12) & 7) + 8));
        // The tile is complete: log it for the GPU.
        const uint32_t word = uint32_t(pt_lo_) | uint32_t(pt_hi_) << 8 | uint32_t(at_bits_) << 16;
        if (dot_ <= 256) {
            if (scanline_ < 240)
                log_.line(scanline_)[FrameLog::kWordTiles + 2 + (dot_ - 7) / 8] = word;
        } else {
            prefetched_tiles_[(dot_ - 327) / 8] = word;
        }
        break;
    }
    case 7:
        increment_x();
        break;
    default: break;
    }
}

// --- Sprites -------------------------------------------------------------------

void Ppu::evaluate_sprites() {
    const int height = (ctrl_ & 0x20) ? 16 : 8;
    next_.count = 0;
    next_.has_zero = false;
    auto in_range = [&](uint8_t y) {
        const int row = scanline_ - y;
        return row >= 0 && row < height;
    };
    int n = 0;
    for (; n < 64 && next_.count < 8; ++n) {
        const uint8_t* s = &oam_[n * 4];
        if (!in_range(s[0])) continue;
        const int i = next_.count++;
        next_.y[i] = s[0];
        next_.tile[i] = s[1];
        next_.attr[i] = s[2];
        next_.x[i] = s[3];
        if (n == 0) next_.has_zero = true;
    }
    // With 8 found, the hardware keeps scanning for an overflow but steps the
    // byte index along with the sprite index (a bug), so it compares tile,
    // attribute and X bytes as if they were Y. Games that read the flag
    // depend on these false positives and negatives.
    int m = 0;
    while (n < 64) {
        if (in_range(oam_[n * 4 + m])) {
            overflow_ = true;
            break;
        }
        ++n;
        m = (m + 1) & 3;
    }
}

void Ppu::fetch_sprite(int slot) {
    const bool tall = (ctrl_ & 0x20) != 0;
    uint16_t addr;
    bool flip_h = false;
    if (slot < next_.count) {
        const uint8_t tile = next_.tile[slot];
        const uint8_t attr = next_.attr[slot];
        int row = scanline_ - next_.y[slot];
        if (attr & 0x80) row = (tall ? 15 : 7) - row;
        flip_h = (attr & 0x40) != 0;
        if (tall) {
            const uint16_t table = (tile & 1) ? 0x1000 : 0x0000;
            const uint8_t index = uint8_t((tile & 0xFE) + (row >= 8 ? 1 : 0));
            addr = uint16_t(table + index * 16 + (row & 7));
        } else {
            addr = uint16_t(((ctrl_ & 0x08) << 9) + tile * 16 + row);
        }
    } else {
        // Empty slots still fetch (tile $FF), which mappers see on the bus.
        addr = uint16_t((tall ? 0x1000 : ((ctrl_ & 0x08) << 9)) + 0xFF * 16);
    }
    uint8_t lo = bus_read(addr);
    uint8_t hi = bus_read(uint16_t(addr + 8));
    if (slot >= next_.count) lo = hi = 0;
    if (flip_h) {
        lo = reverse_bits(lo);
        hi = reverse_bits(hi);
    }
    next_.lo[slot] = lo;
    next_.hi[slot] = hi;
}

// --- Output --------------------------------------------------------------------

void Ppu::draw_pixel() {
    const int x = dot_ - 1;
    uint8_t colour_addr = 0;

    if (rendering()) {
        uint8_t bg = 0, bg_pal = 0;
        if ((mask_ & 0x08) && (x >= 8 || (mask_ & 0x02))) {
            const int bit = 15 - fine_x_;
            bg = uint8_t((((bg_hi_ >> bit) & 1) << 1) | ((bg_lo_ >> bit) & 1));
            bg_pal = uint8_t((((at_hi_ >> bit) & 1) << 1) | ((at_lo_ >> bit) & 1));
        }
        uint8_t sp = 0, sp_pal = 0;
        bool sp_behind = false;
        if ((mask_ & 0x10) && (x >= 8 || (mask_ & 0x04))) {
            for (int i = 0; i < cur_.count; ++i) {
                const int off = x - cur_.x[i];
                if (off < 0 || off > 7) continue;
                const uint8_t p = uint8_t((((cur_.hi[i] >> (7 - off)) & 1) << 1) |
                                          ((cur_.lo[i] >> (7 - off)) & 1));
                if (!p) continue;
                if (i == 0 && cur_.has_zero && bg && x != 255) sprite0_hit_ = true;
                sp = p;
                sp_pal = cur_.attr[i] & 3;
                sp_behind = (cur_.attr[i] & 0x20) != 0;
                break;
            }
        }
        if (sp && (!bg || !sp_behind)) colour_addr = uint8_t(0x10 | (sp_pal << 2) | sp);
        else if (bg) colour_addr = uint8_t((bg_pal << 2) | bg);
    } else if ((v_ & 0x3F00) == 0x3F00) {
        // With rendering off the PPU outputs the palette entry v points at.
        colour_addr = v_ & 0x1F;
    }

    uint8_t colour = palette_entry(colour_addr);
    if (mask_ & 0x01) colour &= 0x30;   // greyscale
    fb_[scanline_ * kWidth + x] = uint16_t(colour | ((mask_ & 0xE0) << 1));
}

// --- Frame log ---------------------------------------------------------------

// Called at a visible line's first pixel: everything that holds for the
// whole line unless something changes mid-line.
void Ppu::start_log_line() {
    uint32_t* line = log_.line(scanline_);
    const uint32_t flags = rendering() ? 0 : FrameLog::kFlagIrregular;
    line[FrameLog::kWordHeader] = uint32_t(mask_) | uint32_t(fine_x_) << 8 | flags << 16 |
                                  uint32_t(cur_.count) << 24;
    for (int i = 0; i < 8; ++i) {
        uint32_t w = 0;
        for (int b = 0; b < 4; ++b) w |= uint32_t(palette_entry(uint16_t(i * 4 + b))) << (8 * b);
        line[FrameLog::kWordPalette + i] = w;
    }
    line[FrameLog::kWordTiles + 0] = prefetched_tiles_[0];
    line[FrameLog::kWordTiles + 1] = prefetched_tiles_[1];
    for (int i = 0; i < 8; ++i) {
        line[FrameLog::kWordSprites + i] =
            i < cur_.count ? uint32_t(cur_.x[i]) | uint32_t(cur_.attr[i]) << 8 |
                                 uint32_t(cur_.lo[i]) << 16 | uint32_t(cur_.hi[i]) << 24
                           : 0;
    }
}

// A write that changes how the rest of the line looks in a way the fetched
// tiles don't capture. Pixels from dot_ on are affected.
void Ppu::mark_midline_change() {
    if (scanline_ < 240 && dot_ >= 2 && dot_ <= 256)
        log_.line(scanline_)[FrameLog::kWordHeader] |= FrameLog::kFlagIrregular << 16;
}

// --- Timing --------------------------------------------------------------------

void Ppu::step() {
    const bool visible = scanline_ < 240;
    const bool prerender = scanline_ == 261;

    if (visible || prerender) {
        if (rendering()) {
            const bool fetch_range = (dot_ >= 1 && dot_ <= 256) || (dot_ >= 321 && dot_ <= 336);
            if ((dot_ >= 2 && dot_ <= 257) || (dot_ >= 322 && dot_ <= 337)) {
                bg_lo_ <<= 1;
                bg_hi_ <<= 1;
                at_lo_ <<= 1;
                at_hi_ <<= 1;
            }
            if (fetch_range) fetch_background();
            if (dot_ == 256) increment_y();
            if (dot_ == 257) {
                load_background_shifters();
                v_ = uint16_t((v_ & ~0x041F) | (t_ & 0x041F));   // copy horizontal bits
                if (visible) evaluate_sprites();
                else next_.count = 0, next_.has_zero = false;
            }
            if (prerender && dot_ >= 280 && dot_ <= 304)
                v_ = uint16_t((v_ & ~0x7BE0) | (t_ & 0x7BE0));   // copy vertical bits
            if (dot_ >= 257 && dot_ <= 320) {
                oam_addr_ = 0;
                const int phase = (dot_ - 257) & 7;
                if (phase == 0 || phase == 2) bus_read(0x2000 | (v_ & 0x0FFF));   // garbage NT
                if (phase == 4) fetch_sprite((dot_ - 257) >> 3);
            }
            if (dot_ == 337 || dot_ == 339) bus_read(0x2000 | (v_ & 0x0FFF));
        }
        if (visible && dot_ == 1) start_log_line();
        if (visible && dot_ >= 1 && dot_ <= 256) draw_pixel();
        if (dot_ == 340) cur_ = next_;
    }

    if (scanline_ == 241 && dot_ == 1) {
        if (!suppress_vblank_) vblank_ = true;
        suppress_vblank_ = false;
        frame_ready_ = true;
    }
    if (prerender && dot_ == 1) {
        vblank_ = sprite0_hit_ = overflow_ = false;
    }

    // Odd frames skip the last dot of the pre-render line while rendering.
    // Whether rendering is on is sampled a dot before the skip.
    if (prerender && dot_ == 338) skip_dot_ = odd_frame_ && rendering();
    if (prerender && dot_ == 339 && skip_dot_) {
        dot_ = 0;
        scanline_ = 0;
        odd_frame_ = !odd_frame_;
        ++frame_;
        cur_ = next_;
        return;
    }
    if (++dot_ > 340) {
        dot_ = 0;
        if (++scanline_ > 261) {
            scanline_ = 0;
            odd_frame_ = !odd_frame_;
            ++frame_;
        }
    }
}

}  // namespace nespire
