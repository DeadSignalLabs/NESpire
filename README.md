# NESpire

A NES emulator, built as a libretro core, whose PPU renders on the GPU
through Vulkan, so that it can do HD tile packs and shader effects such as
sprites casting drop shadows. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Status: runs NROM (mapper 0) and CNROM (mapper 3) games, drawn by the
cycle-accurate reference PPU on the CPU and uploaded into the frontend's
Vulkan image (or handed over as a software frame), with sound from the
APU (all five channels, 44100 Hz). The GPU
renderer is the next milestone.

## Build

Needs CMake 3.20+, a C++17 compiler and the Vulkan headers.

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
