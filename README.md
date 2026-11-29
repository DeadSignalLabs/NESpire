# NESpire

A NES emulator, built as a libretro core, whose PPU renders on the GPU
through Vulkan, so that it can do HD tile packs and shader effects such as
sprites casting drop shadows. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Status: runs NROM (mapper 0) and CNROM (mapper 3) games, with sound from
the APU (all five channels, 44100 Hz). Under Vulkan, frames are drawn by a
compute shader from a log of what the PPU fetched, matching the
cycle-accurate reference PPU pixel for pixel; without Vulkan the reference
PPU's frame is sent as a software frame. No enhancements (HD packs,
effects) yet.

## Build

Needs CMake 3.20+, a C++17 compiler and the Vulkan headers. If `glslc`
is installed (Debian/Ubuntu: `apt install glslc`), shaders are compiled at
build time; otherwise the committed SPIR-V is used. Point CMake at another
glslc with `-DNESPIRE_GLSLC=/path/to/glslc`. After changing a shader, run
`tools/compile_shaders.sh` to update the committed copy.

```bash
cmake -S . -B build -G Ninja
cmake --build build
```

This produces `build/nespire_libretro.so`. To try it in RetroArch, set the
video driver to `vulkan`, then:

```bash
retroarch -L build/nespire_libretro.so path/to/game.nes
```

## Tests

CPU, against Tom Harte's nes6502 tests:

```bash
tests/fetch_harte.sh          # about 1.3 GB; or list opcodes, e.g. a9 69
build/cpu_harte tests/data/nes6502/v1
```

Whole system, against blargg's and others' test ROMs (from
christopherpow/nes-test-roms):

```bash
tests/fetch_test_roms.sh
tests/run_test_roms.sh build/rom_test tests/data/nes-test-roms
```

ROMs that report at `$6000` pass or fail by themselves; older ones show the
result on screen and are saved as `.ppm` next to the ROM. `rom_test` can
also run any game headless and save a frame:
`build/rom_test game.nes --frames 300 --ppm out.ppm --buttons 08@200`
(hold Start from frame 200).
`--wav out.wav` saves the audio of those frames (mono, 16-bit, 44100 Hz).

GPU renderer against the reference PPU, pixel for pixel, on any ROM (needs
a Vulkan driver; takes the same `--frames` and `--buttons` options):

```bash
build/gpu_compare game.nes --frames 1800 --buttons 08@60 --buttons 00@70
```
