# NESpire architecture

NESpire is a NES emulator, built as a libretro core, in which the PPU's
pixel work runs on the GPU. The point is not speed (a CPU-only NES core
already runs hundreds of times faster than real time). The point is that a
GPU renderer knows, for every output pixel, which layer, tile and sprite it
came from. That makes enhancements possible: HD tile replacement, higher
internal resolution, and user-written shader effects such as sprites
casting drop shadows on the background.

Status: design draft, partly built. Sections marked **Open** are not
decided yet. Built so far: CPU, bus, timing/reference PPU, NROM, MMC1, UxROM, CNROM, MMC3, MMC5, AxROM, MMC2, MMC4
and OneBus (VT02/VT03, drawn by the reference PPU only),
the frame log and the GPU compose pass (pass 1 below), which matches the
reference PPU pixel for pixel. Passes 2-4 (rules, HD tiles, effects) and
the G-buffer metadata are not built yet: compose writes color only.

## Goals, in priority order

1. **Accuracy first.** With all enhancements off, the GPU frame must match
   a cycle-accurate CPU PPU pixel for pixel. Every enhancement is an
   opt-in layer on top of a correct frame, never a replacement for it.
2. **HD packs.** Replace tiles and sprites with higher-resolution art,
   chosen by rules that match on tile graphics data.
3. **Shader effects.** Per-layer effects (drop shadows, outlines, lighting,
   parallax) written as shaders and turned on per game by the same rules.
4. **Sprite limit and widescreen.** Draw more than 8 sprites per line, and
   draw past the 256-pixel edge.

Non-goals for now: netplay, NSF playback, Famicom Disk System, VS System.

## Big picture

```
            ┌──────────────── CPU thread (emulation, deterministic) ────────────────┐
 ROM ──▶    │  2A03 CPU (m6502.h, cycle-stepped)                                    │
            │     │ bus, one access per CPU cycle                                   │
            │     ▼                                                                 │
            │  Bus ──▶ RAM, APU, controllers, mapper (PRG/CHR banking, IRQs)        │
            │     │                                                                 │
            │     ▼                                                                 │
            │  Timing PPU: registers, v/t/x/w, vblank/NMI, sprite 0 hit,            │
            │  sprite overflow, A12 edges for mappers, $2007 buffer                 │
            │     │ appends to                                                      │
            │     ▼                                                                 │
            │  Frame log: per-scanline state + timestamped mid-line writes          │
            └─────┼─────────────────────────────────────────────────────────────────┘
                  │ end of frame: upload log, VRAM, OAM, palette, CHR pages
                  ▼
            ┌──────────────── GPU (Vulkan, via libretro hw render) ─────────────────┐
            │  1. Compose pass  → G-buffer (color + per-pixel metadata)            │
            │  2. Rule pass     → HD tile substitution                              │
            │  3. Effect passes → user shaders (shadows, lighting, …)               │
            │  4. Resolve       → output image at internal resolution               │
            └───────────────────────────────────────────────────────────────────────┘
```

A second renderer, the **reference PPU**, is a full cycle-accurate CPU
renderer. It is the test oracle and the software fallback for frontends
without Vulkan. Both renderers consume the same frame log, so the timing
PPU is written once.

## CPU side

### CPU core

The 2A03 is a 6502 with decimal mode disabled. We use floooh's `m6502.h`
(zlib license, vendored in `third_party/chips/`) with `bcd_disabled = true`.
It is cycle-stepped with a pin-mask interface: each `m6502_tick()` is one
CPU cycle and exposes one bus access. That gives us dummy reads and writes
for free, which `$2007`, `$4016` and several mappers depend on.

Validation: Tom Harte's `nes6502` SingleStepTests (per-instruction, with
the bus activity of every cycle), then `nestest.nes`, then blargg's
`instr_test-v5` and `cpu_timing_test`.

### Master clock and scheduling

NTSC: the master clock is 21.477272 MHz; the CPU runs at master/12 and the
PPU at master/4, so 3 PPU dots per CPU cycle. PAL is master/16 and
master/5 (3.2 dots per cycle) and is handled with a fractional
accumulator. Dendy is out of scope until later.

The main loop is CPU-driven: tick the CPU one cycle, perform its bus
access, advance the timing PPU 3 dots, clock the APU, then let the mapper
see the cycle (for CPU-cycle IRQ counters). This is "catch-up every
cycle", the simplest design that is correct. If profiling shows it is too
slow (unlikely at NES speeds), the timing PPU can be made lazy and caught
up only on register access and at scheduled events.

### Timing PPU

As built (`src/core/ppu.cpp`), the timing PPU and the reference PPU are
one class that steps every dot. It has two outputs, switched separately:
drawing every pixel (the reference renderer) and recording the frame log.
In the GPU renderer's mode drawing is off; the PPU still runs the fetch
pipeline and shifters every dot, and works out sprite 0 hit from sprite
0's pixels and the background bit under them only. That saves little CPU
today (about 10%: 1.73 to 1.59 ms per frame for Super Mario Bros. on the
x86 test machine), because the per-dot stepping, not the pixel drawing, is
the main cost. A lazy timing PPU (catch up on register access and at
scheduled events) is the larger saving, if the Pi 5 needs it.

The timing PPU emulates everything about the PPU that the CPU or the
mapper can observe, and nothing that only affects pixels:

- Registers `$2000–$2007`, the internal `v`, `t`, `x`, `w` registers, the
  `$2007` read buffer, open-bus decay.
- Dot and scanline counters, odd-frame skip, vblank flag, NMI timing
  (including the race when `$2002` is read near vblank start).
- **Sprite 0 hit.** This needs pixel data: it fires on the first dot where
  an opaque sprite 0 pixel overlaps an opaque background pixel. The timing
  PPU computes it cheaply by fetching only sprite 0's row and the background
  pattern under it, not by rendering the line.
- **Sprite overflow**, including the hardware's buggy diagonal evaluation
  and the dot in 65–256 at which it sets the flag,
  because a few games read it.
- **PPU address bus.** The real fetch pattern (nametable, attribute,
  pattern low, pattern high for each tile; sprite fetches at dots 257–320)
  drives the A12 line that MMC3-style mappers count, and the address
  sequence that MMC2/MMC4 latch on. Fetches go through the mapper so its
  CHR banking and latches are always current.

### Frame log

The GPU builds the frame later from a log, so the log must hold everything
that affects pixels, with timing.

- **Per scanline**, captured at dot 0: scroll registers (`v`, `x`), `$2000`
  and `$2001` bits, the CHR bank mapping (8 × 1 KB page indices), the
  nametable mapping (4 × 1 KB page indices), and the 8 sprites selected by
  evaluation (or all of them, for the no-limit mode).
- **Mid-line events**, as (dot, kind, value): writes to `$2001`, `$2005`,
  `$2006`, `$2007` and palette, and CHR bank switches, that land while the
  line is being drawn. Most games have none. Games with raster effects
  (split scrolling mid-line, palette changes) have a handful.
- **Memory snapshots** taken at the end of the frame: CHR pages that were
  referenced, nametable RAM, palette RAM, OAM. If VRAM is changed while
  rendering is on (rare, and usually a game bug), the change is logged as
  an event instead.

The pixel color of dot *d* on line *y* is then a pure function of the
line record plus the events before *d*. That is what lets the GPU draw
pixels in parallel.

**Decided (2026-11-29): the encoding.** All 32-bit words, in one storage
buffer; `src/core/frame_log.h` has the exact layout, and
`src/render/shaders/compose.comp` repeats its constants.

- **Line record**, 198 words, one per visible line. A 4-word header: `$2001`,
  fine X, `v`, the palette (an index into a list of 32-byte palettes, one
  added only when the palette changed since the last line), the line's
  event range, and how the line is drawn (below). Then the line's
  **background tiles as fetched**, not the scroll registers: 33 tiles in
  shifter order (2 prefetched on the line before, 31 from this line), each
  the two pattern bytes, the 2-bit palette, and the tile's physical CHR
  address (its identity for the rule pass: `address >> 4`). Then up to
  64 sprite slots, with the count in the header: the 8 sprites as
  fetched for the line and, with the sprite limit off, every other sprite
  in range after them, in OAM order (their patterns read from CHR without
  touching the bus, so mappers see only the hardware's 8 fetches). Each:
  pattern bytes (already flipped), the attribute byte, X, physical CHR
  address and OAM slot.
- **Events**, one word each: dot (9 bits), kind (3 bits), value (16 bits);
  the line is implied by the line record's event range. Kinds: `$2001`
  writes, fine X writes (`$2005`), palette writes (folded address and
  color), and `v` changes. `v` only shows while rendering is off (the PPU
  then outputs the palette entry `v` points at), so a `v` change is logged
  only then, and only when it changes which entry that is. 4096 events per
  frame at most; nametable uploads with rendering off log none.

Why tiles as fetched rather than scroll state plus memory snapshots: the
timing PPU makes these fetches anyway (mappers watch the PPU bus), so
storing their results costs almost nothing, and it makes mid-line `$2006`
and `$2005` scroll splits, CHR bank switches and VRAM written mid-frame
exact without the GPU replaying `v`. It is about 85 KB per frame, about
5 MB/s, less than uploading the finished RGBA frame (245 KB per frame):
each line record goes up only as far as its sprite count, so the 64
slots cost nothing on lines with 8 sprites or fewer.

**What the log cannot describe, the CPU draws.** If rendering is switched
on or off during a line's prefetch (dots 321-337 of the line before) or
its dots 1-256, the shifters no longer follow the fetch order, so from
that dot on the PPU draws that line's pixels itself (with the reference
renderer's code) and stores them in the log's fallback rows; the line
header says from which dot. The same happens if the event list fills.
This keeps the GPU frame exact for any input. It is rare: over 600 frames
of each of 484 games and homebrew ROMs, 284 never needed it and 189 more
needed it on 1-20 lines in total; a few raster-heavy ROMs need it far
more often.

Snapshots taken at the end of the frame (vblank start), for the passes
after compose: nametable RAM, palette RAM, OAM, and the physical 1 KB CHR
pages fetched during the frame with their contents. The compose pass
doesn't read them.

### APU

`src/core/apu.*`: both pulse channels, triangle, noise, DMC and the frame
counter, NTSC only, clocked once per CPU cycle after the bus access. The
mixer uses the NESdev wiki's nonlinear lookup tables. Each change in the
mixed level is added to a buffer as a band-limited step (blip-buffer
style: a 32-tap Blackman-windowed sinc, 15 kHz cutoff, 64 sub-sample
phases), then integrated and passed through a 90 Hz DC blocker to give
44100 Hz int16 mono. Timers only do work when they expire and the mixer
only runs when a channel's output may have changed, so the per-cycle cost
is a handful of compares.

Approximations, to revisit:

- The triangle holds its sequencer at periods below 2 instead of playing
  the ultrasonic tone.
- No 440 Hz high-pass (the console has one); only the 90 Hz one.

The APU's interrupt reaches the CPU one cycle after a `$4015` read would
see the flag; with that, `apu_test` and `cpu_interrupts_v2` both pass.

**DMA** (`Console::run_dma`) models the 2A03's DMA unit as on the NESdev
wiki "DMA" page and in Mesen: OAM and DMC DMA share it; it can only halt
the CPU on a read cycle; reads go on get cycles (even CPU cycles here) and
OAM writes on put cycles; a DMC fetch needs a halt and a dummy cycle,
which OAM DMA cycles can stand in for; and every waiting cycle repeats the
CPU's halted read. A "reload" fetch (the buffer emptied) halts on a put
cycle and takes 4 cycles, a "load" fetch (started by `$4015`) halts on a
get cycle 3-4 cycles after the write and takes 3. Joypads shift once per
run of back-to-back reads (NES-001 behavior), so a DMC fetch during a
`$4016` read loses one bit, as on hardware. Not modeled: the aborted and
unexpected DMC DMAs around an implicit stop, and the bus conflicts when
the DMA and CPU addresses share their low 5 bits (`$4015`-`$4017`).

### Mappers

Interface sketch:

```cpp
struct Mapper {
    virtual uint8_t cpu_read(uint16_t addr) = 0;
    virtual void    cpu_write(uint16_t addr, uint8_t v) = 0;
    virtual void    ppu_address(uint16_t addr);   // every PPU bus access (A12, latches)
    virtual void    cpu_cycle();                  // for cycle-counting IRQs
    virtual ChrMap  chr_map() const = 0;          // current 8 × 1 KB CHR pages
    virtual NtMap   nt_map() const = 0;           // current nametable pages
    virtual bool    irq() const;
    virtual void    serialize(Serializer&);
};
```

First set, roughly 85–90% of the licensed library: NROM (0), MMC1 (1),
UxROM (2), CNROM (3), MMC3 (4), AxROM (7); then MMC2 (9), MMC4 (10)
and MMC5 (5). MMC5 puts its own memory on the nametable bus (ExRAM, fill
mode) and substitutes fetched data (extended attributes, the vertical
split), so the PPU routes nametable reads through boards that ask for it;
since tiles are logged as fetched, the frame log needs nothing more.
Boards with expansion audio (MMC5's) keep their own channel state and
hand the APU each change of their output level once per CPU cycle; the
APU adds it to its band-limited mix, and its save state doesn't change.
Headers: iNES and NES 2.0.
Sources: the NESdev wiki first; ares (ISC) and TetaNES (MIT/Apache-2.0)
as permissively licensed code to read.

## GPU side

### Vulkan and libretro

The core requests `RETRO_HW_CONTEXT_VULKAN` and uses
`retro_hw_render_interface_vulkan` to get the device and queue and to hand
back the finished image. The core owns its own pipelines, buffers and
images; the frontend owns presentation and post-processing shaders.

**Primary frontend: Arcadia 20XX**, on x86 and Raspberry Pi 5. RetroArch
is secondary. Arcadia's Vulkan host sets the limits the core must live
within:

- The instance is Vulkan 1.1 at most, so the core cannot rely on 1.2/1.3
  features (no dynamic rendering, no timeline semaphores, no
  descriptor indexing without checking for the extension).
- Arcadia presents through GL: it copies the core's output image with
  `vkCmdCopyImage`. The output image must be RGBA or BGRA and have
  `TRANSFER_SRC` usage. On a desktop GPU it shares the memory with GL
  through `GL_EXT_memory_object`. The Pi 5's GLES driver (V3D 7.1) lacks
  that extension, so since Arcadia `e966bc4` (2026-11-28) the frame is
  shared as a dma-buf imported as an EGLImage, with sync-file fences.
  That needs SDL to be using EGL (KMSDRM or Wayland, as the cabinets do).
  Under X11 with GLX it falls back to CPU readback, which copies the whole
  output image each frame: about 15 MB/s at 1x (256x240 RGBA, 60 fps) and
  about 235 MB/s at 4x.
- Arcadia lets a core use Vulkan only if it is on an allowlist (Tyrquake, and
  NESpire since Arcadia `2d85522`) or `video.vulkan_cores` is set.
  Otherwise it refuses, and the core must fall back to software rendering, which is why the reference
  PPU doubles as the fallback.
- The Pi 5's GPU (VideoCore VII, Mesa's v3dv driver) is far weaker than a
  desktop GPU, and memory bandwidth is the scarce resource. Keep the
  G-buffer compact, and keep effect passes cheap at 1× and 2× internal
  resolution there.

Internal resolution is a multiple of 256×240 (1×, 2×, 4×, …). For now
it is the loaded HD pack's scale; without a pack the core runs at 1×.

**Decided (2026-11-29): the compose pass is a compute shader**, one
invocation per output pixel (`src/render/shaders/compose.comp`, 8x8
workgroups), writing the output image as an `rgba8` storage image through
a 512-entry lookup table (9-bit pixel value to RGBA). Each pixel reads its
line header, scans the line's events (usually none), one tile and up to 8
sprites. Vulkan 1.1 core only, no optional features. GLSL is compiled to
SPIR-V at build time by glslc or glslangValidator (CMake finds either, or
takes `NESPIRE_GLSLC`); builds without one use the SPIR-V committed next
to the shader, regenerated by `tools/compile_shaders.sh`.

**Decided (2026-11-29): HD packs, effects and scales above 1 use two
compute passes** instead of `compose.comp`, not a raster pass of textured
quads:

1. `compose_layers.comp`, one invocation per NES pixel, works out what is
   drawn there, bottom to top, as Mesen layers an HD pack (backdrop,
   background image layer 0, behind-background sprites, layer 1, the
   background tile, layer 2, front sprites, layer 3), and writes a short
   list: solid NES colors, or places in the pack's texture. An NES pixel
   is opaque, so the list restarts at one.
2. `compose_resolve.comp`, one invocation per NES pixel and output row,
   builds the `scale` output pixels of that row from the list: one
   texture fetch per art layer, the art's alpha deciding what shows (so
   within one NES pixel the winner can change from one output pixel to the
   next), then the drop shadow.

Priority, clipping and the mask bits stay per NES pixel. The art and the
background images are one RGBA8 texture array (`HdPack::texture`),
uploaded in the first frame's command buffer; the scale is a
specialization constant so the resolve loops unroll.

Why this shape, from measurements on the Raspberry Pi 5 (v3dv): a single
shader holding every layer through the per-output-pixel loop spilled
registers (44 spills, 2 threads) and took 60-90 ms a frame with the real
Donkey Kong pack; split, neither pass spills. The plain 1× shader stays
separate because the HD path costs more even with nothing to do.

Costs per frame (GPU, RTX 3060 / Pi 5): plain 1× under 0.2 / 1.9 ms;
Super Mario Bros. with a 2× pack (8 background images, 1,823 conditional
tiles) and drop shadows 0.24 / 12.8 ms; Donkey Kong with a 4× pack and a
full-screen background 0.44 / 29-33 ms at 4×, 13.6 ms drawn at 2×. Tile
matching on the CPU adds 0.55-0.66 ms on the Pi. So the core option
**HD pack scale limit** defaults to 2× on ARM ("auto"): a larger pack's
art is averaged down at load time (color weighted by alpha) and drawn
at 2×. Elsewhere it draws at the pack's own scale.

The presenter (`src/render/vulkan_presenter.cpp`) records compose into the
command buffer it hands the frontend, into the same RGBA image with
`TRANSFER_SRC` usage, handed over in `SHADER_READ_ONLY_OPTIMAL`. Without
a Vulkan context, or if the compose pipeline can't be built, the core
uses the reference PPU.

### G-buffer

The compose pass writes color plus metadata for each pixel. That
metadata is what every later stage keys on.

| Field | Bits | Meaning |
| --- | --- | --- |
| `layer` | 3 | backdrop, background, sprite in front of BG, sprite behind BG, and so on |
| `palette_index` | 6 | the 6-bit NES color before emphasis |
| `emphasis` | 3 | `$2001` color emphasis bits |
| `tile_id` | 24 | interned id of the tile's 16-byte pattern (see below) |
| `tile_xy` | 6 | pixel position inside the 8×8 tile (needed to sample HD art) |
| `sprite_index` | 6 | OAM slot, or 63 for none |
| `bg_under` | 1 | an opaque background pixel lies under this sprite pixel |
| `flags` | 3 | sprite flip bits, sprite 0 |

Packed as two `R32G32_UINT` attachments, or one `R32G32B32A32_UINT` with
spare bits. **Open:** exact packing, decided once the first effects exist.

Both the background pixel and the top sprite pixel are kept (or the
background is written to a separate layer), because effects such as
shadows need to know what was under the sprite.

### Tile identity

Games bank-switch CHR all the time, so the PPU address a tile was fetched
from means nothing. The frame log records each fetched tile's **physical**
CHR address instead (its offset in the cartridge's CHR ROM or RAM, through
the mapper's banking), and that is the tile's identity:

- **CHR ROM:** the tile number, physical address / 16. Mesen's packs use
  the same numbers, so they match.
- **CHR RAM:** the contents change, so the tile is its 16 bytes, hashed
  (FNV-1a, 64 bits). Mesen's CHR RAM packs list the bytes in hex.

Plus the palette it was drawn with, as Mesen keys it: four bytes, color
0 first. For background tiles color 0 is the backdrop; for sprites it is
written FF. Tile numbers are hex in pack format 104 and later, decimal
before.

**Done (2026-11-29), on the CPU, once per frame** (`src/hd/hd_pack.cpp`,
`HdMatcher`): every tile the log holds (33 background and up to 8 sprite
tiles per line) is looked up in the pack, with Mesen's rules (checked
against its source): the tile's lines for its exact palette, in file
order, the first whose conditions hold; only if it has none for that
palette, its default lines. The result goes to the GPU as one word per
tile next to the log (`refs`, 41 per line: entry + 1, and bit 31 when the
effect manifest makes the tile cast a shadow). Tiles whose first line has
no conditions are cached for the frame; the rest are evaluated where they
are drawn: background tiles at their first pixel on the line (Mesen caches
them per 8 pixels the same way), sprites at their left edge. Conditions
see what each line drew: tileAtPosition, spriteAtPosition, tileNearby,
spriteNearby (offset flipped with the sprite), memoryCheck and
memoryCheckConstant (CPU memory, or PPU memory from the frame's
snapshots), frameRange, positionCheckX/Y and originPositionCheckX/Y
(version 108: the pixel's screen position, or the tile's top-left corner;
positionCheckX sees the one x each tile is checked at, where Mesen sees
every pixel), and the built-ins hmirror, vmirror, bgpriority and
sppalette0-3 (version 107), which need no `<condition>` line; `!` negates,
`&` joins. Conditions are tested on hand-made frame logs by
`hd_conditions_test`. `<background>` lines are picked each frame as Mesen does: for
each priority 0-39 the first in file order whose conditions hold, so up
to ten per layer, drawn in priority order. Grayscale and emphasis tint
HD art and background images with Mesen's formula (RGB average; ×1.1 on
the emphasized channel, ×0.9 on the others), per NES pixel where Mesen
does it per line; NES colors get them from the lookup table as before. A frame is at most 9,840 lookups and the matcher allocates
nothing per frame.

**Done (2026-12-19): HD pack audio** (`src/hd/hd_audio.h`). A pack's
`<bgm>`/`<sfx>` Ogg Vorbis files (decoded by the vendored stb_vorbis, as
Mesen does) play when the game writes Mesen's registers at $4100-$4106.
The device is a `BusDevice` the frontend attaches to the console's CPU
bus; the core knows only that interface. Its status register is visible
to the game, so playback runs on emulated time (mixed once per frame for
the APU's sample count) and its whole state, positions to the sample and
effects in flight, is in save states, at a fixed size (at most 16
effects). The device's block is tagged and last, so states saved without
a pack load with one (the device starts over) and the other way round.
Status bit 2 (error) follows Mesen's documentation rather than its code,
which sets it after a successful music start. A pack's IPS patch, which
makes the game write those registers, is applied before the ROM is parsed
(`src/hd/rom_patch.h`).

**Decided (2026-11-29): no G-buffer yet.** HD packs need only the tile
references above, and the first effect (drop shadows) needs only a caster
bit per tile, carried the same way. The G-buffer waits for effects that
need more per-pixel metadata; its fields and packing above stay the plan.

### Rules: one system for HD packs and effects

A per-game rule file says what to do with matching tiles. Both HD art and
effects are rule actions, so HD packs and shader effects share one matcher.

Sketch (format **Open**, see below):

```toml
[[rule]]
match   = { tiles = ["8f3a…", "1c07…"], palette = 0x12, layer = "sprite" }
hd      = { image = "hero.png", region = [0, 0, 32, 32] }
effects = ["drop_shadow"]

[[rule]]
match   = { tiles = ["status_bar/*"] }
effects = ["no_shadow"]          # HUD sprites must not cast shadows

[effect.drop_shadow]
shader  = "effects/drop_shadow.slang"
params  = { offset = [2, 2], softness = 1.0, strength = 0.5 }
```

Conditions beyond tile match will be needed. Mesen's HD pack format has
proved the need for: screen position ranges, "tile X is present nearby",
and memory checks (RAM address equals a value) to tell game modes apart.
These run on the CPU at frame end and become a per-frame bitmask the GPU
reads.

**Why rules matter for effects.** NES games break the "sprites are
characters, background is scenery" assumption both ways. HUDs and cursors
are often sprites, and big bosses are often background tiles (the Mega Man
games). A drop shadow keyed only on `layer == sprite` would shadow the
score display and miss the boss. The rule file fixes this per game.

### Effect passes

**Done (2026-11-29): drop shadows**, in the HD resolve pass. Tiles the
game's effect manifest marks as casters darken the pixels `offset` NES
pixels down and right of their opaque pixels (HD art's alpha, or a
non-zero NES pixel), by `strength`, except where the top layer is itself a
caster. Settings come from a per-game manifest, `<system folder>/NESpire/<ROM
name>.toml` (`src/hd/effect_manifest.h`), a TOML subset:

```toml
[shadow]
enabled = true
offset = [2, 2]                   # NES pixels, right and down
strength = 0.4
sprites = true                    # sprites cast...
exclude_tiles = [0xFC, 0x30-0x33] # ...except these CHR tiles
exclude_lines = [0-31]            # ...and sprites on these lines (a HUD)
background_tiles = [360-365]      # background tiles that cast (bosses)
```

Tile numbers are CHR tile numbers, as in HD packs. `manifests/` has the
ones for Super Mario Bros. and Donkey Kong; in Donkey Kong, Kong himself
and the barrel stack are background tiles, so they are listed. The core
option **Drop shadows** is "manifest" (the default), "all sprites" (for
games without one) or "off". This is the rule file sketched above, for
one effect; HD packs keep Mesen's format.

Later effects, as first planned, are fragment or compute passes over a
G-buffer: outlines (edges of the sprite mask), normal-mapped lighting on
HD tiles, glow on chosen palettes, and parallax by moving bands of
scanlines independently.

**Open:** effect shader language. Lean: GLSL compiled to SPIR-V with
`glslang` at build time for built-in effects, and at load time for
user effects.

## Save states, rewind and run-ahead

All emulation state lives on the CPU side: CPU, timing PPU, APU, mapper,
RAM, VRAM, OAM, palette. The GPU only consumes data, so serialization never
reads anything back from the GPU. Run-ahead and rewind work unchanged; for
run-ahead, frames that are emulated but not shown skip the GPU passes
entirely.

## Testing

- **CPU:** Tom Harte `nes6502` tests, every cycle's bus access checked.
  Harness: `tests/cpu_harte`.
- **PPU and system:** blargg's and others' test ROMs (`ppu_vbl_nmi`,
  `sprite_hit_tests`, `sprite_overflow_tests`, `apu_test`,
  `cpu_interrupts_v2`, `sprdma_and_dmc_dma`, `dmc_dma_during_read4`,
  `mmc3_test`), run headless
  against the reference PPU by `tests/rom_test` and
  `tests/run_test_roms.sh`. MMC3 tests wait for that mapper. As of
  2026-11-29 every ROM the script runs passes. Two NES-specific fixes are
  patched into the vendored `m6502.h` (see `third_party/README.md`): ATX
  (`$AB`) uses the 2A03's magic constant `$FF`, and SHY/SHX (`$9C`/`$9E`)
  put the stored value into the address's high byte on a page cross.
  Tom Harte's data assumes `$EE` for ATX, so `cpu_harte` still counts
  `$AB` among the unstable opcodes that differ.
  CPU and PPU are aligned so that 2 of each CPU cycle's 3 dots run before
  its bus access; that is the setting that passes all of `ppu_vbl_nmi`.
- **GPU equals reference:** `tests/gpu_compare` runs each ROM on two
  consoles fed the same input, one drawing with the reference PPU and one
  in the GPU renderer's mode (frame log, no drawing). Every frame it draws
  the log with the CPU compose (`src/render/log_compose.cpp`, the shader's
  rules in C++) and with the GPU compose pass, reads the GPU result back,
  and compares both with the reference frame as 9-bit values (an identity
  lookup table makes the GPU write the value, not a color). It also
  checks the two consoles stay in step to the CPU cycle. In a frontend,
  the core option "Check GPU frames against the reference PPU" (or
  `NESPIRE_GPU_CHECK=1`) does the same comparison on the presented RGBA
  frames and logs any difference. As of 2026-11-29: 0 differing frames
  across the test ROMs and 484 NROM/CNROM games and homebrew ROMs (600
  frames each, with pseudo-random input) on an RTX 3060, the test ROMs on
  llvmpipe; on the Pi 5's
  v3dv (V3D 7.1) for the test ROMs and 6 games, at about 1.6-1.9 ms per
  frame for upload, compose, readback and wait; and in Arcadia 20XX on
  x86. Not yet run inside Arcadia on the Pi 5.

## Repository layout

```
docs/            design documents (this file)
src/core/        CPU glue, bus, timing PPU, APU, mappers, cartridge loading
src/render/      Vulkan presenter, GPU compose pass, CPU compose (tests), shaders
src/hd/          HD packs (Mesen hires.txt loader, per-frame tile matcher, HD audio,
                 ROM patches), effect manifests
manifests/       effect manifests for some games
src/libretro/    libretro entry points
tests/           CPU test harness, test ROM runner, GPU-vs-reference comparison,
                 HD pack maker and checker
tools/           shader regeneration
third_party/     vendored code, each with its license
```

## Open questions

- G-buffer packing (with the first effect that needs per-pixel metadata).
- Rule files: effect manifests are our own TOML; HD packs are Mesen's
  `hires.txt`, read directly with its conditions, backgrounds, sound tags,
  `<patch>` (IPS only) and `<options>alternateRegisterRange`. Not yet:
  BPS/UPS patches, other `<options>`, `<supportedRom>`, `<overscan>`,
  Mesen2's background blend modes (add, subtract) and its later tags.
  Mesen2's conditions are all read.
- Effect shader language and how user shaders are sandboxed against bad
  input (they only see the G-buffer, so the risk is GPU hangs, not data
  access).
