#include "core/ppu.h"

#include "core/mapper.h"

#include <algorithm>
#include <iterator>

namespace nespire {

namespace {

uint8_t reverse_bits(uint8_t b) {
    b = uint8_t((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = uint8_t((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = uint8_t((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

}  // namespace

void Ppu::attach(Mapper* mapper) {
    mapper_ = mapper;
    vt_ = mapper && mapper->has_vt_registers();
    board_nt_ = mapper && mapper->board_nametables();
}

void Ppu::power() {
    reset();
    vt_palette_.fill(0);
    pt_lo2_ = pt_hi2_ = 0;
    bg_lo2_ = bg_hi2_ = 0;
    std::fill(std::begin(next_lo2_), std::end(next_lo2_), 0);
    std::fill(std::begin(next_hi2_), std::end(next_hi2_), 0);
    std::fill(std::begin(cur_lo2_), std::end(cur_lo2_), 0);
    std::fill(std::begin(cur_hi2_), std::end(cur_hi2_), 0);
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

    logs_[0] = FrameLog{};
    logs_[1] = FrameLog{};
    done_ = 0;
    log_armed_ = draw_armed_ = drawn_ = false;
    line_cpu_from_ = FrameLog::kNoCpuPixels;
    line_first_event_ = 0;
    prefetch_on_ = prefetch_mixed_ = false;
    palette_version_ = logged_palette_version_ = 0;
    chr_seen_.assign(mapper_ ? (mapper_->chr().size() + 1023) / 1024 : 0, 0);
}

void Ppu::set_draw_pixels(bool on) {
    if (!on) draw_armed_ = false;
    draw_pixels_ = on;
}

void Ppu::set_frame_log(bool on) {
    if (on == log_on_) return;
    log_on_ = on;
    log_armed_ = false;
    if (on) {
        // Start clean; this frame is incomplete anyway. The CPU draws the
        // rest of the current line.
        FrameLog& log = building();
        log.events.clear();
        log.palettes.clear();
        log.fallback.clear();
        log.cpu_lines = 0;
        line_first_event_ = 0;
        line_cpu_from_ = 1;
    }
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
    next_extra_.count = cur_extra_.count = 0;
}

// --- PPU bus -----------------------------------------------------------------

namespace {

// $3F10/$3F14/$3F18/$3F1C mirror the backdrop entries below them.
uint16_t fold_palette(uint16_t addr) {
    addr &= 0x1F;
    if ((addr & 0x13) == 0x10) addr &= 0x0F;
    return addr;
}

}  // namespace

uint8_t& Ppu::palette_entry(uint16_t addr) { return palette_[fold_palette(addr)]; }

// --- VT02/VT03 ---------------------------------------------------------------
//
// As MAME's ppu2c0x_vt.cpp. $2010 (kept by the board) picks the modes: bit
// 1/2 16-colour background/sprites (two more bitplanes, fetched from the
// tile's second 16 bytes), bit 0 those sprite planes as 8 more pixels of
// width instead of 2 more bits of colour, bit 4 extended background (the attribute picks
// graphics, not a palette), bit 7 COLCOMP (12-bit colours). Palette RAM
// grows to $3F00-$3FFF: pens are 7 bits (bits 0-1 and 5-6 the pixel's
// planes, 2-3 the palette, 4 sprites), and in COLCOMP mode pen p's colour
// is $3F00+p (low 6 bits) and $3F80+p (high 6 bits).

uint8_t Ppu::vt_modes() const { return vt_ ? mapper_->vt_read(0x2010, 0) : 0; }

uint8_t Ppu::pattern_read(uint16_t addr, bool sprite, bool high, unsigned ext) {
    if (!vt_) return bus_read(addr);
    if (!high) mapper_->ppu_address(addr & 0x1FFF, dots_);
    return mapper_->vt_pattern_read(addr & 0x1FFF, sprite, high, ext);
}

uint8_t Ppu::vt_pen_byte(unsigned i) {
    i &= 0xFF;
    return i < 0x20 ? palette_entry(uint16_t(i)) : vt_palette_[i - 0x20];
}

uint16_t Ppu::output(uint8_t pen) {
    if (vt_ && (vt_modes() & 0x80)) {
        // Greyscale and emphasis: unknown in this mode, MAME leaves them out.
        const unsigned c = (vt_pen_byte(pen & 0x7Fu) & 0x3Fu) |
                           (vt_pen_byte((pen & 0x7Fu) + 0x80u) & 0x3Fu) << 6;
        return uint16_t(kVtColour | c);
    }
    uint8_t colour = vt_pen_byte(pen) & 0x3F;
    if (mask_ & 0x01) colour &= 0x30;   // greyscale
    return uint16_t(colour | ((mask_ & 0xE0) << 1));
}

uint8_t Ppu::bus_read(uint16_t addr) {
    addr &= 0x3FFF;
    mapper_->ppu_address(addr, dots_);
    if (addr < 0x2000) return mapper_->chr_read(addr);
    const unsigned page = mapper_->nt_page((addr >> 10) & 3);
    if (!board_nt_) return vram_[page * 0x400 + (addr & 0x3FF)];
    const uint8_t ciram = page < Mapper::kBoardNametable ? vram_[page * 0x400 + (addr & 0x3FF)] : 0;
    return mapper_->nt_read(addr, ciram);
}

void Ppu::bus_write(uint16_t addr, uint8_t v) {
    addr &= 0x3FFF;
    mapper_->ppu_address(addr, dots_);
    if (addr < 0x2000) {
        mapper_->chr_write(addr, v);
    } else if (addr < 0x3F00) {
        const unsigned page = mapper_->nt_page((addr >> 10) & 3);
        if (page < Mapper::kBoardNametable) vram_[page * 0x400 + (addr & 0x3FF)] = v;
        else mapper_->nt_write(addr, v);
    } else if (vt_ && (addr & 0xFF) >= 0x20) {
        vt_palette_[(addr & 0xFF) - 0x20] = v;
    } else {
        const uint16_t entry = fold_palette(addr);
        palette_[entry] = v & 0x3F;
        ++palette_version_;
        log_event(FrameLog::kEventPalette, uint32_t(entry) << 8 | (v & 0x3F));
    }
}

// Outside rendering the PPU leaves v on its address bus, so moving v (a
// $2006 write, a $2007 increment) is a bus access mappers see: MMC3 games
// clock its counter by toggling A12 this way.
void Ppu::idle_bus() {
    const bool fetching = rendering() && (scanline_ < 240 || scanline_ == 261);
    if (!fetching) mapper_->ppu_address(v_ & 0x3FFF, dots_);
}

void Ppu::serialize(State& s) {
    s(ctrl_)(mask_)(vblank_)(sprite0_hit_)(overflow_)(overflow_dot_)(oam_addr_)(v_)(t_)(fine_x_)
     (w_)(read_buffer_)(open_bus_)(latch_frame_);
    s(scanline_)(dot_)(frame_)(dots_)(odd_frame_)(skip_dot_)(suppress_vblank_)(frame_ready_);
    s(nt_byte_)(at_bits_)(pt_lo_)(pt_hi_)(bg_lo_)(bg_hi_)(at_lo_)(at_hi_);
    s(next_)(cur_);
    s(oam_)(palette_)(vram_);
    s(draw_armed_)(log_armed_)(line_cpu_from_)(line_rendering_)(prefetch_on_)(prefetch_mixed_);
    if (vt_) s(vt_palette_)(pt_lo2_)(pt_hi2_)(bg_lo2_)(bg_hi2_)(next_lo2_)(next_hi2_)(cur_lo2_)(cur_hi2_);
    // The log tracks palette changes by version; a loaded palette is one.
    if (s.loading()) ++palette_version_;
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
        if ((oam_addr_ & 3) == 2 && !vt_) r &= 0xE3;   // bits 2-4 exist only on VT chips
        refresh_latch(r, 0xFF);
        return r;
    }
    case 7: {
        uint8_t r;
        if ((v_ & 0x3FFF) >= 0x3F00) {
            if (vt_ && (v_ & 0xFF) >= 0x20)
                r = vt_palette_[(v_ & 0xFF) - 0x20];
            else
                r = uint8_t((palette_entry(v_) & ((mask_ & 0x01) ? 0x30 : 0x3F)) |
                            (latch() & 0xC0));
            read_buffer_ = bus_read(v_ - 0x1000);   // the nametable byte underneath
        } else {
            r = read_buffer_;
            read_buffer_ = bus_read(v_);
        }
        const bool palette = (v_ & 0x3FFF) >= 0x3F00;
        v_ = uint16_t((v_ + ((ctrl_ & 0x04) ? 32 : 1)) & 0x7FFF);
        log_v_change();
        idle_bus();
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
        mask_ = v;
        log_event(FrameLog::kEventMask, v);
        break;
    case 3: oam_addr_ = v; break;
    case 4: oam_[oam_addr_++] = v; break;
    case 5:
        if (!w_) {
            t_ = uint16_t((t_ & ~0x001F) | (v >> 3));
            fine_x_ = v & 7;
            log_event(FrameLog::kEventFineX, fine_x_);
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
            log_v_change();
            idle_bus();
        }
        w_ = !w_;
        break;
    case 7:
        bus_write(v_, v);
        v_ = uint16_t((v_ + ((ctrl_ & 0x04) ? 32 : 1)) & 0x7FFF);
        log_v_change();
        idle_bus();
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
    bg_lo2_ = uint16_t((bg_lo2_ & 0xFF00) | pt_lo2_);
    bg_hi2_ = uint16_t((bg_hi2_ & 0xFF00) | pt_hi2_);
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
    case 4: {
        const uint16_t addr = uint16_t(((ctrl_ & 0x10) << 8) + nt_byte_ * 16 + ((v_ >> 12) & 7));
        pt_lo_ = pattern_read(addr, false, false, at_bits_);
        pt_lo2_ = (vt_modes() & 0x02) ? pattern_read(addr, false, true, at_bits_) : 0;
        break;
    }
    case 6: {
        const uint16_t addr = uint16_t(((ctrl_ & 0x10) << 8) + nt_byte_ * 16 + ((v_ >> 12) & 7) + 8);
        pt_hi_ = pattern_read(addr, false, false, at_bits_);
        pt_hi2_ = (vt_modes() & 0x02) ? pattern_read(addr, false, true, at_bits_) : 0;
        if (log_on_) {
            // Slots 0-1 are prefetched on the line before; 2-32 come from
            // this line (the tile fetched at dots 249-256 is never shown).
            if (dot_ >= 321) {
                const int line = scanline_ == 261 ? 0 : scanline_ + 1;
                if (line < 240) log_tile(line, (dot_ - 321) >> 3);
            } else if (scanline_ < 240 && dot_ <= 248) {
                log_tile(scanline_, 2 + ((dot_ - 1) >> 3));
            }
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
        next_.index[i] = uint8_t(n);
        next_.y[i] = s[0];
        next_.tile[i] = s[1];
        next_.attr[i] = s[2];
        next_.x[i] = s[3];
        if (n == 0) next_.has_zero = true;
    }
    // Past the hardware's 8: the rest in range, in OAM order.
    next_extra_.count = 0;
    if (sprite_limit_ || (vt_modes() & 0x0C)) return;
    for (; n < 64; ++n) {
        const uint8_t* s = &oam_[n * 4];
        if (!in_range(s[0])) continue;
        const int i = next_extra_.count++;
        next_extra_.index[i] = uint8_t(n);
        next_extra_.y[i] = s[0];
        next_extra_.tile[i] = s[1];
        next_extra_.attr[i] = s[2];
        next_extra_.x[i] = s[3];
    }
}

// When this line's sprite evaluation sets the overflow flag, or -1.
//
// Evaluation runs over dots 65-256, reading OAM on odd dots and writing
// secondary OAM on even ones: a sprite out of range costs one read (2
// dots), one in range four (8 dots). With 8 found, the hardware keeps
// scanning but steps the byte index along with the sprite index (a bug), so
// it compares tile, attribute and X bytes as if they were Y. Games that
// read the flag depend on these false positives and negatives, and on when
// in the line the flag goes up.
int Ppu::overflow_scan_dot() const {
    const int height = (ctrl_ & 0x20) ? 16 : 8;
    auto in_range = [&](uint8_t y) {
        const int row = scanline_ - y;
        return row >= 0 && row < height;
    };
    int reads = 0, found = 0, n = 0;
    for (; n < 64 && found < 8; ++n) {
        ++reads;
        if (in_range(oam_[n * 4])) {
            ++found;
            reads += 3;
        }
    }
    int m = 0;
    for (; n < 64; ++n, m = (m + 1) & 3) {
        const int dot = 65 + 2 * reads++;
        if (dot > 256) return -1;
        if (in_range(oam_[n * 4 + m])) return dot;
    }
    return -1;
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
    const unsigned ext = slot < next_.count ? (next_.attr[slot] >> 2) & 7 : 0;
    uint8_t lo = pattern_read(addr, true, false, ext);
    uint8_t hi = pattern_read(uint16_t(addr + 8), true, false, ext);
    uint8_t lo2 = 0, hi2 = 0;
    if (vt_modes() & 0x04) {
        lo2 = pattern_read(addr, true, true, ext);
        hi2 = pattern_read(uint16_t(addr + 8), true, true, ext);
    }
    if (slot >= next_.count) lo = hi = lo2 = hi2 = 0;
    else if (log_on_) {
        next_.chr[slot] = mapper_->chr_physical(addr);
        mark_chr(next_.chr[slot]);
    }
    if (flip_h) {
        lo = reverse_bits(lo);
        hi = reverse_bits(hi);
        lo2 = reverse_bits(lo2);
        hi2 = reverse_bits(hi2);
    }
    next_.lo[slot] = lo;
    next_.hi[slot] = hi;
    next_lo2_[slot] = lo2;
    next_hi2_[slot] = hi2;
    if (slot == 7 && next_extra_.count) fetch_extra_sprites();
}

// Pattern rows for the sprites past 8, read straight from CHR with the
// banking as the eighth real fetch left it (MMC2/MMC4 latches, MMC5's
// sprite set), so the bus and the board see nothing.
void Ppu::fetch_extra_sprites() {
    const bool tall = (ctrl_ & 0x20) != 0;
    const std::vector<uint8_t>& chr = mapper_->chr();
    if (chr.empty()) {
        next_extra_.count = 0;
        return;
    }
    for (int i = 0; i < next_extra_.count; ++i) {
        const uint8_t tile = next_extra_.tile[i];
        const uint8_t attr = next_extra_.attr[i];
        int row = scanline_ - next_extra_.y[i];
        if (attr & 0x80) row = (tall ? 15 : 7) - row;
        uint16_t addr;
        if (tall) {
            const uint16_t table = (tile & 1) ? 0x1000 : 0x0000;
            const uint8_t index = uint8_t((tile & 0xFE) + (row >= 8 ? 1 : 0));
            addr = uint16_t(table + index * 16 + (row & 7));
        } else {
            addr = uint16_t(((ctrl_ & 0x08) << 9) + tile * 16 + row);
        }
        const uint32_t at = mapper_->chr_physical(addr);
        uint8_t lo = chr[at % chr.size()];
        uint8_t hi = chr[mapper_->chr_physical(uint16_t(addr + 8)) % chr.size()];
        if (attr & 0x40) {
            lo = reverse_bits(lo);
            hi = reverse_bits(hi);
        }
        next_extra_.lo[i] = lo;
        next_extra_.hi[i] = hi;
        if (log_on_) {
            next_extra_.chr[i] = at;
            mark_chr(at);
        }
    }
}

// --- Output --------------------------------------------------------------------

// The pixel of current-line sprite `i` at column `off`, 0 if transparent or
// outside the sprite. In VT 16-colour mode ($2010 bit 2) the two extra
// planes are either two more bits a pixel or, with bit 0 set too, the right
// half of a 16-pixel-wide 4-colour sprite. Horizontal flip mirrors all 16.
uint8_t Ppu::sprite_pixel(int i, int off, uint8_t modes) const {
    const bool extra = modes & 0x04;
    const bool wide = (modes & 0x05) == 0x05;
    if (off < 0 || off > (wide ? 15 : 7)) return 0;
    const int bit = 7 - (off & 7);
    const auto two = [bit](uint8_t lo, uint8_t hi) {
        return uint8_t(((hi >> bit) & 1) << 1 | ((lo >> bit) & 1));
    };
    if (wide) {
        const bool flip_h = cur_.attr[i] & 0x40;
        return ((off >= 8) != flip_h) ? two(cur_lo2_[i], cur_hi2_[i]) : two(cur_.lo[i], cur_.hi[i]);
    }
    uint8_t p = two(cur_.lo[i], cur_.hi[i]);
    if (extra) p |= uint8_t(two(cur_lo2_[i], cur_hi2_[i]) << 5);
    return p;
}

void Ppu::draw_pixel() {
    const int x = dot_ - 1;
    uint8_t pen = 0;

    if (rendering()) {
        const uint8_t modes = vt_modes();
        uint8_t bg = 0, bg_pal = 0;
        if ((mask_ & 0x08) && (x >= 8 || (mask_ & 0x02))) {
            const int bit = 15 - fine_x_;
            bg = uint8_t((((bg_hi_ >> bit) & 1) << 1) | ((bg_lo_ >> bit) & 1));
            if (modes & 0x02) bg |= uint8_t((((bg_lo2_ >> bit) & 1) << 5) | (((bg_hi2_ >> bit) & 1) << 6));
            bg_pal = uint8_t((((at_hi_ >> bit) & 1) << 1) | ((at_lo_ >> bit) & 1));
        }
        uint8_t sp = 0, sp_pal = 0;
        bool sp_behind = false;
        if ((mask_ & 0x10) && (x >= 8 || (mask_ & 0x04))) {
            for (int i = 0; i < cur_.count; ++i) {
                const uint8_t p = sprite_pixel(i, x - cur_.x[i], modes);
                if (!p) continue;
                if (i == 0 && cur_.has_zero && bg && x != 255) sprite0_hit_ = true;
                sp = p;
                sp_pal = cur_.attr[i] & 3;
                sp_behind = (cur_.attr[i] & 0x20) != 0;
                break;
            }
            for (int i = 0; !sp && i < cur_extra_.count; ++i) {
                const int off = x - cur_extra_.x[i];
                if (off < 0 || off > 7) continue;
                const int bit = 7 - off;
                const uint8_t p = uint8_t(((cur_extra_.hi[i] >> bit) & 1) << 1 | ((cur_extra_.lo[i] >> bit) & 1));
                if (!p) continue;
                sp = p;
                sp_pal = cur_extra_.attr[i] & 3;
                sp_behind = (cur_extra_.attr[i] & 0x20) != 0;
            }
        }
        // Pens: sprite 0x10 + palette * 4 + pixel; background palette * 4 +
        // pixel, except a 16-colour extended background (VT), whose
        // attribute chose graphics instead.
        if (sp && (!bg || !sp_behind)) pen = uint8_t(0x10 + (sp_pal << 2) + sp);
        else if (bg) pen = (modes & 0x12) == 0x12 ? bg : uint8_t((bg_pal << 2) + bg);
    } else if ((v_ & 0x3F00) == 0x3F00) {
        // With rendering off the PPU outputs the palette entry v points at.
        pen = v_ & 0x1F;
    }

    fb_[scanline_ * kWidth + x] = output(pen);
}

// With drawing off, sprite 0 hit still needs the two pixels it compares.
// Same rules as draw_pixel().
void Ppu::check_sprite0() {
    if (sprite0_hit_ || !cur_.has_zero || !rendering()) return;
    const int x = dot_ - 1;
    if (x == 255) return;
    if (!(mask_ & 0x10) || (x < 8 && !(mask_ & 0x04))) return;
    if (!(mask_ & 0x08) || (x < 8 && !(mask_ & 0x02))) return;
    const uint8_t modes = vt_modes();
    if (!sprite_pixel(0, x - cur_.x[0], modes)) return;
    const int bit = 15 - fine_x_;
    uint16_t bg_bits = bg_hi_ | bg_lo_;
    if (modes & 0x02) bg_bits |= bg_lo2_ | bg_hi2_;
    if (!((bg_bits >> bit) & 1)) return;
    sprite0_hit_ = true;
}

// --- Frame log -------------------------------------------------------------------

void Ppu::log_event(FrameLog::EventKind kind, uint32_t value) {
    if (!log_on_ || scanline_ >= 240 || dot_ < 1 || dot_ > 256) return;
    FrameLog& log = building();
    if (log.events.size() >= size_t(FrameLog::kMaxEvents)) {
        // Out of room: the CPU draws the rest of this line.
        if (line_cpu_from_ > uint32_t(dot_)) line_cpu_from_ = uint32_t(dot_);
        return;
    }
    log.events.push_back(FrameLog::event(uint32_t(dot_), kind, value));
}

// v only shows while rendering is off, and then only through the palette
// entry it selects, so only changes to that are logged (uploads to VRAM
// with rendering off would otherwise log every byte).
uint32_t Ppu::shown_entry(uint16_t v) { return (v & 0x3F00) == 0x3F00 ? (v & 0x1F) : 0x100; }

void Ppu::log_v_change() {
    if (!log_on_ || rendering()) return;
    const uint32_t shown = shown_entry(v_);
    if (shown == line_shown_entry_) return;
    line_shown_entry_ = shown;
    log_event(FrameLog::kEventV, v_ & 0x7FFF);
}

void Ppu::mark_chr(uint32_t physical) {
    const uint32_t page = physical >> 10;
    if (page < chr_seen_.size()) chr_seen_[page] = 1;
}

void Ppu::log_tile(int line, int slot) {
    uint32_t* rec = building().line(line) + FrameLog::kTileWords + slot * 2;
    rec[0] = uint32_t(pt_lo_) | uint32_t(pt_hi_) << 8 | uint32_t(at_bits_) << 16;
    const uint16_t addr = uint16_t(((ctrl_ & 0x10) << 8) + nt_byte_ * 16 + ((v_ >> 12) & 7));
    rec[1] = mapper_->chr_physical(addr);
    mark_chr(rec[1]);
}

void Ppu::log_line_start() {
    FrameLog& log = building();
    if (log.palettes.empty() || palette_version_ != logged_palette_version_) {
        for (int i = 0; i < 32; i += 4)
            log.palettes.push_back(uint32_t(palette_[i]) | uint32_t(palette_[i + 1]) << 8 |
                                   uint32_t(palette_[i + 2]) << 16 | uint32_t(palette_[i + 3]) << 24);
        logged_palette_version_ = palette_version_;
    }
    const uint32_t palette = uint32_t(log.palettes.size() / FrameLog::kPaletteWords - 1);
    line_cpu_from_ = FrameLog::kNoCpuPixels;
    line_first_event_ = uint32_t(log.events.size());
    line_shown_entry_ = shown_entry(v_);

    uint32_t* h = log.line(scanline_);
    // Rendering, CPU pixels and the event count are filled in at dot 256.
    h[0] = uint32_t(mask_) | uint32_t(fine_x_) << 8 | (cur_.has_zero ? 1u << 31 : 0u);
    h[1] = uint32_t(v_ & 0x7FFF) | palette << 16;
    uint32_t* s = h + FrameLog::kSpriteWords;
    for (int i = 0; i < 8; ++i, s += 2) {
        if (i < cur_.count) {
            s[0] = uint32_t(cur_.lo[i]) | uint32_t(cur_.hi[i]) << 8 | uint32_t(cur_.attr[i]) << 16 |
                   uint32_t(cur_.x[i]) << 24;
            s[1] = (cur_.chr[i] & 0xFFFFFF) | uint32_t(cur_.index[i] & 63) << 24;
        } else {
            s[0] = s[1] = 0;
        }
    }
    // Extra sprites follow the 8 only when all 8 slots are filled, which
    // evaluation guarantees.
    for (int i = 0; i < cur_extra_.count; ++i, s += 2) {
        s[0] = uint32_t(cur_extra_.lo[i]) | uint32_t(cur_extra_.hi[i]) << 8 |
               uint32_t(cur_extra_.attr[i]) << 16 | uint32_t(cur_extra_.x[i]) << 24;
        s[1] = (cur_extra_.chr[i] & 0xFFFFFF) | uint32_t(cur_extra_.index[i] & 63) << 24;
    }
}

void Ppu::log_line_end() {
    FrameLog& log = building();
    uint32_t* h = log.line(scanline_);
    h[0] |= (line_rendering_ ? 1u << 11 : 0u) | line_cpu_from_ << 16;
    h[2] = line_first_event_ | uint32_t(log.events.size() - line_first_event_) << 16;
    h[3] = FrameLog::kNoFallback;
    if (line_cpu_from_ <= 256) {
        h[3] = uint32_t(log.fallback.size() / FrameLog::kFallbackWords);
        const uint16_t* row = &fb_[size_t(scanline_) * kWidth];
        for (int x = 0; x < kWidth; x += 2)
            log.fallback.push_back(uint32_t(row[x]) | uint32_t(row[x + 1]) << 16);
        ++log.cpu_lines;
    }
    FrameLog::set_sprite_count(h, cur_.count + cur_extra_.count);
}

void Ppu::log_frame_end() {
    FrameLog& log = building();
    log.nametables = vram_;
    log.palette = palette_;
    log.oam = oam_;
    log.chr_pages.clear();
    log.chr.clear();
    const std::vector<uint8_t>& chr = mapper_->chr();
    for (size_t page = 0; page < chr_seen_.size(); ++page) {
        if (!chr_seen_[page]) continue;
        chr_seen_[page] = 0;
        log.chr_pages.push_back(uint32_t(page));
        const size_t begin = page * 1024, end = std::min(begin + 1024, chr.size());
        log.chr.insert(log.chr.end(), chr.begin() + long(begin), chr.begin() + long(end));
        log.chr.resize(log.chr_pages.size() * 1024, 0);
    }
    log.frame = frame_;
    log.complete = log_armed_;

    done_ ^= 1;
    FrameLog& next = building();
    next.events.clear();
    next.palettes.clear();
    next.fallback.clear();
    next.cpu_lines = 0;
    next.complete = false;
    log_armed_ = false;   // set again at the prefetch for the next line 0
}

// --- Timing --------------------------------------------------------------------

void Ppu::step() {
    ++dots_;
    const bool visible = scanline_ < 240;
    const bool prerender = scanline_ == 261;

    if (visible && scanline_ == 0 && dot_ == 0) draw_armed_ = draw_pixels_;
    if (log_on_) {
        // Track where rendering is switched on or off: the log describes a
        // line only if rendering stays the same through its prefetch (dots
        // 321-337 of the line before) and its dots 1-256.
        if (visible && dot_ == 0) log_line_start();
        if (visible && dot_ >= 1 && dot_ <= 256) {
            if (dot_ == 1) {
                line_rendering_ = rendering();
                if (line_rendering_ && (prefetch_mixed_ || !prefetch_on_)) line_cpu_from_ = 1;
            } else if (rendering() != line_rendering_ && line_cpu_from_ > uint32_t(dot_)) {
                line_cpu_from_ = uint32_t(dot_);
            }
        }
        if (dot_ >= 321 && dot_ <= 337) {
            if (dot_ == 321) {
                prefetch_on_ = rendering();
                prefetch_mixed_ = false;
                if (prerender) log_armed_ = true;
            } else if (rendering() != prefetch_on_) {
                prefetch_mixed_ = true;
            }
        }
    }

    if (visible || prerender) {
        if (rendering()) {
            const bool fetch_range = (dot_ >= 1 && dot_ <= 256) || (dot_ >= 321 && dot_ <= 336);
            if ((dot_ >= 2 && dot_ <= 257) || (dot_ >= 322 && dot_ <= 337)) {
                bg_lo_ <<= 1;
                bg_hi_ <<= 1;
                bg_lo2_ <<= 1;
                bg_hi2_ <<= 1;
                at_lo_ <<= 1;
                at_hi_ <<= 1;
            }
            if (fetch_range) fetch_background();
            if (visible && dot_ == 65) overflow_dot_ = overflow_scan_dot();
            if (dot_ == overflow_dot_) overflow_ = true;
            if (dot_ == 256) overflow_dot_ = -1;
            if (dot_ == 256) increment_y();
            if (dot_ == 256) mapper_->hblank();
            if (dot_ == 257) {
                load_background_shifters();
                v_ = uint16_t((v_ & ~0x041F) | (t_ & 0x041F));   // copy horizontal bits
                if (visible) evaluate_sprites();
                else next_.count = next_extra_.count = 0, next_.has_zero = false;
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
        if (visible && dot_ >= 1 && dot_ <= 256) {
            if (draw_pixels_ || (log_on_ && uint32_t(dot_) >= line_cpu_from_)) draw_pixel();
            else check_sprite0();
            if (log_on_ && dot_ == 256) log_line_end();
        }
        if (dot_ == 340) {
            cur_ = next_;
            cur_extra_ = next_extra_;
            std::copy(std::begin(next_lo2_), std::end(next_lo2_), cur_lo2_);
            std::copy(std::begin(next_hi2_), std::end(next_hi2_), cur_hi2_);
        }
    }

    if (scanline_ == 241 && dot_ == 1) {
        if (!suppress_vblank_) vblank_ = true;
        suppress_vblank_ = false;
        frame_ready_ = true;
        drawn_ = draw_armed_ && draw_pixels_;
        if (log_on_) log_frame_end();
    }
    if (prerender && dot_ == 1) {
        vblank_ = sprite0_hit_ = overflow_ = false;
        overflow_dot_ = -1;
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
        cur_extra_ = next_extra_;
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
