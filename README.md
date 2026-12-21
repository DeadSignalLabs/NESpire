# NESpire

A NES emulator, built as a libretro core, whose PPU renders on the GPU
through Vulkan, so that it can do HD tile packs and shader effects such as
sprites casting drop shadows. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Status: runs NROM (0), MMC1 (1), UxROM (2), CNROM (3), MMC3 (4), MMC5 (5, with its expansion audio), AxROM (7), MMC2 (9) and MMC4 (10) games, with sound from
the APU (all five channels, 44100 Hz). With a Vulkan frontend, frames are
drawn on the GPU by a compute shader from a log the PPU records, matching
the cycle-accurate reference PPU pixel for pixel; without one, the
reference PPU draws them on the CPU. HD packs in Mesen's format load (tile
replacement, Mesen's conditions, background images, music and sound effects,
and the ROM patches that go with them), and shader effects come next.

Core options: **Renderer** (GPU, or Reference (CPU)) and **Check GPU
frames against the reference PPU** (debugging: draws both, logs any
difference). For frontends without an options menu the environment
variables `NESPIRE_RENDERER=gpu|reference` and `NESPIRE_GPU_CHECK=0|1` do
the same.

Core option **Console** (or `NESPIRE_CONSOLE=nes|noac`) can play a game
as a cheap NES-on-a-chip famiclone would. On a NOAC the pulse channels'
25% and 50% duty settings are swapped, and the colors come from
`<system folder>/NESpire/noac.pal` (any 192-byte `.pal`, or point
`NESPIRE_NOAC_PALETTE` at one). Without that file the NES colors stay.
The switch takes effect at once, mid-game too, and isn't saved in save
states. VT02/VT03 games don't need it: their cartridge header picks the
VT hardware.

Core option **Sprite limit** (or `NESPIRE_SPRITE_LIMIT=0|1`), when
disabled, draws every sprite on a line instead of the hardware's first 8,
so games that flicker past the limit stop flickering. It changes only what
is drawn: the sprite overflow flag, sprite 0 hit and the pattern fetches
mappers see stay as on hardware, so games run the same and save states
are unaffected. Games that rely on the limit to hide sprites (behind a
wall of 8 blank sprites, for example) show them. It takes effect at once.
Not available in VT02/VT03 16-color or extended sprite modes.

HD packs: put a Mesen-format pack (`hires.txt` and its PNG images) in
`<frontend system folder>/HdPacks/<ROM file name without .nes>/`, or point
`NESPIRE_HD_PACK` at its folder. In Arcadia 20XX the system folder is
`savedata` in its user data folder (`--userdata`; by default
`~/.local/share/DeadSignalLabs/Arcadia20XX/`), so a pack for `mario1.nes`
goes in `<user data>/savedata/HdPacks/mario1/hires.txt`; in RetroArch it
is the System/BIOS folder. Conditions and background images work as in
Mesen. The output becomes the pack's scale times 256x240, at most 2x on
ARM unless the core option **HD pack scale limit** (or
`NESPIRE_HD_MAX_SCALE`, 0 = the pack's own) says otherwise. Core option
**HD packs** (or `NESPIRE_HD=0`) turns them off. These apply when a game is
loaded, and need the Vulkan renderer. While playing, player 1's L button
shows the original art and R the pack's again.

HD pack audio: `<bgm>` and `<sfx>` lines play Ogg Vorbis music and sound
effects when the game writes Mesen's HD audio registers ($4100-$4106),
mixed in stereo over the APU (src/hd/hd_audio.h). Games need patching to
write them, so a pack's IPS patch is applied to the ROM as it loads: the
`<patch>file.ips,SHA-1` line whose SHA-1 matches the whole ROM file, as in
Mesen, or, if hires.txt has no `<patch>` lines, the one `.ips` file in the
pack's folder (src/hd/rom_patch.h). Without Vulkan the pack's audio and
patch are still used. The **HD packs** option turns these off too.

Turbo: X presses A and Y presses B 15 times a second, on both pads.

Drop shadows: a game's effect manifest, `<system folder>/NESpire/<ROM
name>.toml` (or `NESPIRE_MANIFEST`), says which tiles cast them; see
`manifests/` and docs/ARCHITECTURE.md, "Effect passes". Core option **Drop
shadows** (or `NESPIRE_SHADOWS=manifest|sprites|off`) can also put them on
every sprite, or turn them off.

## Build

Needs CMake 3.20+, a C++17 compiler, the Vulkan headers and libpng
(`apt install libpng-dev`). A shader
compiler (glslc or glslangValidator; `apt install glslc`) is used if found,
or set with `-DNESPIRE_GLSLC=/path/to/glslc`; without one the build uses
the committed SPIR-V (`tools/compile_shaders.sh` regenerates it after a
shader change).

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

GPU renderer against the reference PPU, frame by frame (any ROMs or
folders; `--no-gpu` checks the frame log on the CPU only, `--device`
picks a Vulkan device by name):

```bash
build/gpu_compare --frames 600 --dir tests/data/nes-test-roms
```

HD packs: `hd_pack_test make` plays a ROM and writes a pack with art for
every tile and palette it drew (`--style nearest` repeats pixels, `epx`
smooths edges); `hd_pack_test check` draws the ROM with a pack and compares
each frame with the reference PPU scaled up, which a `nearest` pack must
match exactly (`--png` saves the last frame, `--time-only` times compose,
`--manifest game.toml` adds drop shadows, `--max-scale N` draws smaller):

```bash
build/hd_pack_test make game.nes /tmp/pack --scale 4 --style nearest
build/hd_pack_test check game.nes /tmp/pack --frames 1800
```

## License

MIT; see `LICENSE`. Vendored code in `third_party/` keeps its own license
(zlib, MIT, or public domain); see `third_party/README.md`.
