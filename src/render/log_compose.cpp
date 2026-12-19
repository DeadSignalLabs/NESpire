#include "render/log_compose.h"

namespace nespire {

uint16_t compose_pixel(const FrameLog& log, int x, int y) {
    const uint32_t* line = log.line(y);
    const uint32_t h0 = line[0], h1 = line[1], h2 = line[2], h3 = line[3];
    const uint32_t dot = uint32_t(x) + 1;

    if (dot >= ((h0 >> 16) & 0x1FF)) {
        const uint32_t word = log.fallback[(h3 & 0xFFFF) * FrameLog::kFallbackWords + (x >> 1)];
        return uint16_t(word >> ((x & 1) * 16));
    }

    uint32_t mask = h0 & 0xFF, fine_x = (h0 >> 8) & 7, v = h1 & 0x7FFF;
    const uint32_t first = h2 & 0xFFFF, count = h2 >> 16;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t e = log.events[first + i];
        if ((e & 0x1FF) > dot) break;
        const uint32_t kind = (e >> 9) & 7, value = e >> 16;
        if (kind == FrameLog::kEventMask) mask = value;
        else if (kind == FrameLog::kEventFineX) fine_x = value;
        else if (kind == FrameLog::kEventV) v = value;
    }

    uint32_t addr = 0;
    if (mask & 0x18) {
        uint32_t bg = 0, bg_pal = 0;
        if ((mask & 0x08) && (x >= 8 || (mask & 0x02))) {
            const uint32_t pos = uint32_t(x) + fine_x;
            const uint32_t tile = line[FrameLog::kTileWords + (pos >> 3) * 2];
            const uint32_t bit = 7 - (pos & 7);
            bg = ((tile >> bit) & 1) | (((tile >> (8 + bit)) & 1) << 1);
            bg_pal = (tile >> 16) & 3;
        }
        uint32_t sp = 0, sp_pal = 0;
        bool behind = false;
        if ((mask & 0x10) && (x >= 8 || (mask & 0x04))) {
            const uint32_t sprites = uint32_t(FrameLog::sprite_count(line));
            for (uint32_t i = 0; i < sprites; ++i) {
                const uint32_t s = line[FrameLog::kSpriteWords + i * 2];
                const int off = x - int(s >> 24);
                if (off < 0 || off > 7) continue;
                const uint32_t bit = 7 - uint32_t(off);
                const uint32_t p = ((s >> bit) & 1) | (((s >> (8 + bit)) & 1) << 1);
                if (!p) continue;
                sp = p;
                sp_pal = (s >> 16) & 3;
                behind = (s >> 21) & 1;
                break;
            }
        }
        if (sp && (!bg || !behind)) addr = 0x10 | sp_pal << 2 | sp;
        else if (bg) addr = bg_pal << 2 | bg;
    } else if ((v & 0x3F00) == 0x3F00) {
        addr = v & 0x1F;
    }
    if ((addr & 0x13) == 0x10) addr &= 0x0F;

    const uint32_t* palette = &log.palettes[(h1 >> 16) * FrameLog::kPaletteWords];
    uint32_t colour = (palette[addr >> 2] >> ((addr & 3) * 8)) & 0xFF;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t e = log.events[first + i];
        if ((e & 0x1FF) > dot) break;
        if (((e >> 9) & 7) == FrameLog::kEventPalette && ((e >> 24) & 0x1F) == addr)
            colour = (e >> 16) & 0x3F;
    }
    if (mask & 0x01) colour &= 0x30;
    return uint16_t(colour | (mask & 0xE0) << 1);
}

void compose_frame(const FrameLog& log, uint16_t* out) {
    for (int y = 0; y < FrameLog::kLines; ++y)
        for (int x = 0; x < FrameLog::kWidth; ++x) out[y * FrameLog::kWidth + x] = compose_pixel(log, x, y);
}

}  // namespace nespire
