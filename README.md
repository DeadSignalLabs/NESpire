# NESpire

A NES emulator, built as a libretro core, whose PPU renders on the GPU
through Vulkan, so that it can do HD tile packs and shader effects such as
sprites casting drop shadows. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Status: skeleton. The core loads and checks a ROM, gets a Vulkan context
from the frontend and presents a placeholder frame. The CPU passes Tom
Harte's nes6502 tests. Nothing is emulated yet.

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

## CPU tests

```bash
tests/fetch_harte.sh          # about 1.3 GB; or list opcodes, e.g. a9 69
build/cpu_harte tests/data/nes6502/v1
```
