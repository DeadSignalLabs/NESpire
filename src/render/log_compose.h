// Draws a frame from a frame log on the CPU, by the same rules as the GPU
// compose pass (shaders/compose.comp). It exists to check the log: if this
// matches the reference PPU, a GPU mismatch is the shader's fault.
#pragma once

#include <cstdint>

#include "core/frame_log.h"

namespace nespire {

// One output pixel, as the reference PPU's framebuffer stores it: bits 0-5
// colour index, 6-8 emphasis.
uint16_t compose_pixel(const FrameLog& log, int x, int y);

// The whole 256x240 frame into `out`.
void compose_frame(const FrameLog& log, uint16_t* out);

}  // namespace nespire
