// libretro entry points for NESpire.
//
// Runs the console and hands each frame to the frontend: drawn on the GPU
// from the PPU's frame log when the frontend gives a Vulkan context (or by
// the reference PPU, per the Renderer option), as an XRGB8888 software
// frame from the reference PPU otherwise. Sound is the APU's
// mono output, duplicated to both channels, plus an HD pack's music and
// sound effects (src/hd/hd_audio.h) in stereo.
//
// HD packs (Mesen's format, src/hd/hd_pack.h) are looked for at load time
// in <system>/HdPacks/<ROM name>/, or at NESPIRE_HD_PACK. With one, the
// output is the pack's scale times 256x240. Without Vulkan only the pack's
// audio is used. Effect manifests (drop shadows,
// src/hd/effect_manifest.h) are looked for in <system>/NESpire/<ROM
// name>.toml, or at NESPIRE_MANIFEST.
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/cartridge.h"
#include "core/console.h"
#include "core/palette.h"
#include "hd/effect_manifest.h"
#include "hd/hd_audio.h"
#include "hd/hd_pack.h"
#include "hd/rom_patch.h"
#include "libretro/libretro.h"
#include "libretro/libretro_vulkan.h"
#include "render/vulkan_presenter.h"

namespace {

constexpr unsigned kWidth = 256;
constexpr unsigned kHeight = 240;
constexpr double kFps = 60.0988;        // NTSC
constexpr double kSampleRate = 44100.0;

retro_environment_t environ_cb;
retro_video_refresh_t video_cb;
retro_audio_sample_batch_t audio_batch_cb;
retro_input_poll_t input_poll_cb;
retro_input_state_t input_state_cb;
retro_log_printf_t log_cb;

retro_hw_render_callback hw_render{};
bool use_vulkan = false;
nespire::VulkanPresenter presenter;
nespire::Cartridge cartridge;
nespire::Console console;
bool loaded = false;
std::vector<uint32_t> frame(kWidth * kHeight, 0);
// Color index -> pixel, for each output: RGBA bytes for Vulkan,
// XRGB8888 for the software path.
uint32_t rgba_lut[64];
uint32_t xrgb_lut[64];
uint32_t vt_rgba_lut[4096];   // VT03 12-bit colors (framebuffer bit 15)
uint32_t vt_xrgb_lut[4096];
// 9-bit pixel value -> RGBA, for the GPU compose pass. Emphasis isn't
// applied yet, as on the CPU paths.
uint32_t gpu_lut[512];

// Console model (core option): Nintendo's, or a NES-on-a-chip famiclone,
// which swaps two pulse duty settings and draws with its own colors, from
// <system>/NESpire/noac.pal (or NESPIRE_NOAC_PALETTE).
nespire::ConsoleModel want_model = nespire::ConsoleModel::Nes;
nespire::ConsoleModel applied_model = nespire::ConsoleModel::Nes;
bool model_applied = false;

// Video options (core options, see retro_set_environment).
bool want_gpu = true;     // draw with the GPU compose pass when Vulkan allows
bool gpu_check = false;   // also draw on the CPU and compare (debugging)
bool sprite_limit = true;   // false: draw every sprite on a line, not just 8
uint64_t check_reported = 0;   // mismatches already logged
uint64_t check_logged = 0;     // frame count at the last summary
// HD pack, chosen at load time (the output size can't change after that).
bool want_hd = true;
// Largest output scale for HD packs (0 = the pack's own). "auto" is 2 on
// ARM (Raspberry Pi 5: a 4x pack with a full-screen background takes about
// 30 ms a frame there, 2x about a quarter of that) and native elsewhere.
#if defined(__aarch64__) || defined(__arm__)
constexpr int kAutoHdScale = 2;
#else
constexpr int kAutoHdScale = 0;
#endif
int hd_max_scale = kAutoHdScale;
bool hd_loaded = false;   // the pack's art is drawn (it has some, and Vulkan)
bool hd_audio_on = false; // the pack's music and effects are on the bus
nespire::HdAudio hd_audio;
// With a pack loaded, L shows the original art and R the pack's (player 1).
// The output stays at the pack's scale either way.
bool show_hd = true;
nespire::HdPack hd_pack;
nespire::HdMatcher hd_matcher;
nespire::HdFrame hd_frame;
uint64_t hd_logged = 0;
// Effects (drop shadows), chosen at load time: from the game's manifest,
// for every sprite, or off.
enum class Shadows { Manifest, AllSprites, Off };
Shadows want_shadows = Shadows::Manifest;
bool effects_loaded = false;
nespire::EffectManifest effects;
// memoryCheck conditions: CPU memory, or PPU memory (bit 31) from the
// frame's end-of-frame snapshots.
nespire::HdMatcher::Peek hd_peek;
std::vector<int16_t> audio_mono;
std::vector<int16_t> audio_stereo;
uint64_t frame_count = 0;

void log(retro_log_level level, const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (log_cb) log_cb(level, "[NESpire] %s\n", buf);
    else std::fprintf(stderr, "[NESpire] %s\n", buf);
}

void context_reset() {
    const retro_hw_render_interface* iface = nullptr;
    if (!environ_cb(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, &iface) || !iface ||
        iface->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN) {
        log(RETRO_LOG_ERROR, "frontend gave no Vulkan interface");
        return;
    }
    auto* vk = reinterpret_cast<const retro_hw_render_interface_vulkan*>(iface);
    if (!presenter.init(vk, hd_loaded ? uint32_t(hd_pack.scale()) : 1u,
                        hd_loaded ? &hd_pack : nullptr, effects_loaded)) {
        log(RETRO_LOG_ERROR, "could not set up the Vulkan presenter");
        return;
    }
    presenter.set_lut(gpu_lut);
    check_reported = check_logged = 0;   // the presenter's counts start again
    log(RETRO_LOG_INFO, "Vulkan presenter ready; GPU compose pass %s",
        presenter.gpu_ready() ? "ready" : "unavailable, using the reference PPU");
}

void context_destroy() { presenter.shutdown(); }

bool request_vulkan() {
    hw_render = retro_hw_render_callback{};
    hw_render.context_type = RETRO_HW_CONTEXT_VULKAN;
    hw_render.version_major = VK_MAKE_VERSION(1, 1, 0);
    hw_render.context_reset = context_reset;
    hw_render.context_destroy = context_destroy;
    return environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render);
}

// Fills the 64-color tables (and the GPU's) from `pal`.
void build_nes_luts(const std::array<nespire::Rgb, 64>& pal) {
    for (int i = 0; i < 64; ++i) {
        const nespire::Rgb c = pal[i];
        rgba_lut[i] = 0xFF000000u | uint32_t(c.b) << 16 | uint32_t(c.g) << 8 | c.r;
        xrgb_lut[i] = uint32_t(c.r) << 16 | uint32_t(c.g) << 8 | c.b;
    }
    for (int i = 0; i < 512; ++i) gpu_lut[i] = rgba_lut[i & 0x3F];
}

void build_luts() {
    build_nes_luts(nespire::ntsc_palette());
    const auto& vt = nespire::vt03_palette();
    for (int i = 0; i < 4096; ++i) {
        const nespire::Rgb c = vt[i];
        vt_rgba_lut[i] = 0xFF000000u | uint32_t(c.b) << 16 | uint32_t(c.g) << 8 | c.r;
        vt_xrgb_lut[i] = uint32_t(c.r) << 16 | uint32_t(c.g) << 8 | c.b;
    }
}

void read_options() {
    retro_variable var{"nespire_renderer", nullptr};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        want_gpu = std::strcmp(var.value, "Reference (CPU)") != 0;
    var = {"nespire_hd_packs", nullptr};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        want_hd = std::strcmp(var.value, "disabled") != 0;
    var = {"nespire_hd_scale", nullptr};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        hd_max_scale = std::strcmp(var.value, "auto") == 0     ? kAutoHdScale
                       : std::strcmp(var.value, "native") == 0 ? 0
                                                               : std::atoi(var.value);
    var = {"nespire_shadows", nullptr};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        want_shadows = std::strcmp(var.value, "off") == 0           ? Shadows::Off
                       : std::strcmp(var.value, "all sprites") == 0 ? Shadows::AllSprites
                                                                    : Shadows::Manifest;
    var = {"nespire_console", nullptr};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        want_model = std::strcmp(var.value, "NES-on-a-Chip") == 0 ? nespire::ConsoleModel::Noac
                                                                  : nespire::ConsoleModel::Nes;
    var = {"nespire_sprite_limit", nullptr};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        sprite_limit = std::strcmp(var.value, "disabled") != 0;
    var = {"nespire_gpu_check", nullptr};
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        gpu_check = std::strcmp(var.value, "enabled") == 0;
    // For frontends without an options menu, and scripted tests:
    // NESPIRE_RENDERER=gpu|reference, NESPIRE_GPU_CHECK=0|1, NESPIRE_SPRITE_LIMIT=0|1.
    if (const char* env = std::getenv("NESPIRE_CONSOLE"))   // nes|noac
        want_model = std::strcmp(env, "noac") == 0 ? nespire::ConsoleModel::Noac : nespire::ConsoleModel::Nes;
    if (const char* env = std::getenv("NESPIRE_GPU_CHECK")) gpu_check = env[0] == '1';
    if (const char* env = std::getenv("NESPIRE_SPRITE_LIMIT")) sprite_limit = env[0] != '0';
    if (const char* env = std::getenv("NESPIRE_RENDERER")) want_gpu = std::strcmp(env, "reference") != 0;
    if (const char* env = std::getenv("NESPIRE_HD")) want_hd = env[0] != '0';
    if (const char* env = std::getenv("NESPIRE_HD_MAX_SCALE")) hd_max_scale = std::atoi(env);   // 0 = native
    if (const char* env = std::getenv("NESPIRE_SHADOWS"))
        want_shadows = std::strcmp(env, "off") == 0       ? Shadows::Off
                       : std::strcmp(env, "sprites") == 0 ? Shadows::AllSprites
                                                          : Shadows::Manifest;
}

void report_check() {
    const auto& stats = presenter.check_stats();
    log(RETRO_LOG_INFO, "GPU check: %llu frames compared with the reference PPU, %llu differ",
        (unsigned long long)stats.frames, (unsigned long long)stats.mismatched);
    check_logged = stats.frames;
}

// Draws the frame just emulated and hands it to the frontend.
void present_frame() {
    nespire::Ppu& ppu = console.ppu();
    const uint16_t* fb = ppu.framebuffer();
    const bool vulkan = use_vulkan && presenter.ready();
    const nespire::FrameLog& frame_log = ppu.frame_log();

    if (vulkan && ppu.frame_log_on() && frame_log.complete) {
        const uint32_t* expected = nullptr;
        if (hd_loaded || effects_loaded) {
            hd_matcher.build(hd_loaded && show_hd ? &hd_pack : nullptr, effects_loaded ? &effects : nullptr, frame_log,
                             console.mapper()->chr(), frame_count, hd_peek, hd_frame);
            if (hd_loaded && show_hd && (frame_count - hd_logged >= 600 || hd_logged == 0)) {
                log(RETRO_LOG_DEBUG, "HD pack: %d of %d tiles drawn with HD art this frame",
                    hd_matcher.matched(), hd_matcher.looked_up());
                hd_logged = frame_count;
            }
            presenter.present_log(frame_log, nullptr, &hd_frame);
            video_cb(RETRO_HW_FRAME_BUFFER_VALID, presenter.width(), presenter.height(), 0);
            return;
        }
        if (gpu_check && ppu.frame_drawn()) {
            for (size_t i = 0; i < frame.size(); ++i) frame[i] = rgba_lut[fb[i] & 0x3F];
            expected = frame.data();
        }
        presenter.present_log(frame_log, expected);
        video_cb(RETRO_HW_FRAME_BUFFER_VALID, kWidth, kHeight, 0);

        const auto& stats = presenter.check_stats();
        if (stats.mismatched > check_reported) {
            log(RETRO_LOG_WARN,
                "GPU check: frame %llu differs from the reference PPU in %u pixels, first at "
                "(%u, %u): %08x, want %08x (%llu of %llu frames differ)",
                (unsigned long long)stats.frame, stats.pixels, stats.x, stats.y, stats.got,
                stats.want, (unsigned long long)stats.mismatched, (unsigned long long)stats.frames);
            check_reported = stats.mismatched;
        } else if (expected && stats.frames != check_logged &&
                   (stats.frames == 1 || stats.frames == 60 || stats.frames % 600 == 0)) {
            report_check();
        }
        return;
    }

    // Reference PPU. Emphasis bits (6-8) aren't applied yet.
    const uint32_t* lut = vulkan ? rgba_lut : xrgb_lut;
    const uint32_t* vt_lut = vulkan ? vt_rgba_lut : vt_xrgb_lut;
    for (size_t i = 0; i < frame.size(); ++i)
        frame[i] = (fb[i] & nespire::Ppu::kVtColor) ? vt_lut[fb[i] & 0xFFF] : lut[fb[i] & 0x3F];
    if (vulkan) {
        presenter.present(frame.data());
        video_cb(RETRO_HW_FRAME_BUFFER_VALID, presenter.width(), presenter.height(), 0);
    } else {
        video_cb(frame.data(), kWidth, kHeight, kWidth * sizeof(uint32_t));
    }
}

// Chooses what the PPU produces for the next frame. The GPU path needs the
// frame log; the CPU draws pixels for the reference path, for the GPU check,
// and for the one frame it takes a newly started log to become complete.
void choose_ppu_outputs() {
    nespire::Ppu& ppu = console.ppu();
    // VT02/VT03 (OneBus) games are drawn by the reference PPU only: the frame
    // log doesn't describe their video modes.
    const bool vt = console.mapper() && console.mapper()->has_vt_registers();
    const bool gpu = want_gpu && !vt && use_vulkan && presenter.ready() && presenter.gpu_ready();
    const bool was_logging = ppu.frame_log_on();
    ppu.set_frame_log(gpu);
    ppu.set_draw_pixels(!gpu || gpu_check || !was_logging);
    ppu.set_sprite_limit(sprite_limit);
}

// <system folder>/<sub>/<ROM file name without extension><suffix>, or ""
// if the frontend gives no system folder or no name. Frontends that hand
// over the ROM's bytes (need_fullpath is false) may give no path, as
// Arcadia does; GET_GAME_INFO_EXT still names the game there.
std::string game_file(const char* rom_path, const char* sub, const char* suffix) {
    const char* system = nullptr;
    if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) || !system) return "";
    std::string name;
    const retro_game_info_ext* ext = nullptr;
    if (environ_cb(RETRO_ENVIRONMENT_GET_GAME_INFO_EXT, &ext) && ext && ext->name && *ext->name) {
        name = ext->name;
    } else if (rom_path && *rom_path) {
        name = rom_path;
        const size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos) name = name.substr(slash + 1);
        const size_t dot = name.find_last_of('.');
        if (dot != std::string::npos) name = name.substr(0, dot);
    } else {
        return "";
    }
    return std::string(system) + "/" + sub + "/" + name + suffix;
}

// The NES-on-a-chip palette: NESPIRE_NOAC_PALETTE, or <system>/NESpire/noac.pal.
bool load_noac_palette(std::array<nespire::Rgb, 64>& pal) {
    std::string path;
    if (const char* env = std::getenv("NESPIRE_NOAC_PALETTE")) {
        path = env;
    } else {
        const char* system = nullptr;
        if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) || !system) return false;
        path = std::string(system) + "/NESpire/noac.pal";
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        log(RETRO_LOG_WARN, "NES-on-a-Chip palette %s not found; using the NES colors", path.c_str());
        return false;
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string error;
    if (!nespire::parse_pal(bytes.data(), bytes.size(), pal, error)) {
        log(RETRO_LOG_WARN, "NES-on-a-Chip palette %s not used: %s", path.c_str(), error.c_str());
        return false;
    }
    log(RETRO_LOG_INFO, "NES-on-a-Chip palette from %s", path.c_str());
    return true;
}

// Puts the chosen console model into effect: the APU's duty cycles and the
// colors every output path draws with. Does nothing if it hasn't changed.
void apply_model() {
    if (model_applied && want_model == applied_model) return;
    console.set_model(want_model);
    std::array<nespire::Rgb, 64> pal = nespire::ntsc_palette();
    if (want_model == nespire::ConsoleModel::Noac) load_noac_palette(pal);
    build_nes_luts(pal);
    presenter.set_lut(gpu_lut);
    applied_model = want_model;
    model_applied = true;
    log(RETRO_LOG_INFO, "console: %s",
        want_model == nespire::ConsoleModel::Noac ? "NES-on-a-Chip (25%/50% duty swapped)" : "NES");
}

// Finds and loads the game's effect manifest (or the all-sprites default).
void load_effects(const char* rom_path) {
    effects_loaded = false;
    effects = nespire::EffectManifest{};
    if (!use_vulkan || want_shadows == Shadows::Off) return;
    if (want_shadows == Shadows::AllSprites) {
        effects = nespire::EffectManifest::sprite_shadows();
        effects_loaded = true;
        log(RETRO_LOG_INFO, "drop shadows on every sprite");
        return;
    }
    const char* env = std::getenv("NESPIRE_MANIFEST");
    const std::string path = env ? env : game_file(rom_path, "NESpire", ".toml");
    if (path.empty()) return;
    std::string error;
    if (!effects.load(path, error)) {
        if (env || error.rfind("cannot open", 0) != 0) log(RETRO_LOG_WARN, "effect manifest not loaded: %s", error.c_str());
        effects = nespire::EffectManifest{};
        return;
    }
    effects_loaded = effects.shadow();
    log(RETRO_LOG_INFO, "effect manifest %s: drop shadows %s", path.c_str(), effects_loaded ? "on" : "off");
}

// Where the game's HD pack would be: NESPIRE_HD_PACK, or
// <system>/HdPacks/<ROM name>; "" if the frontend names no ROM.
std::string hd_pack_path(const char* rom_path) {
    if (const char* env = std::getenv("NESPIRE_HD_PACK")) return env;
    const std::string path = game_file(rom_path, "HdPacks", "");
    if (path.empty()) log(RETRO_LOG_DEBUG, "no HD pack: the frontend gave no ROM name");
    return path;
}

// The ROM as the game's HD pack wants it: patched if the pack has an IPS
// patch for it (src/hd/rom_patch.h), as is otherwise.
std::vector<uint8_t> patched_rom(const retro_game_info* game) {
    const auto* data = static_cast<const uint8_t*>(game->data);
    std::vector<uint8_t> rom(data, data + game->size);
    if (!want_hd) return rom;
    const std::string pack = hd_pack_path(game->path);
    if (pack.empty()) return rom;
    std::string note;
    const std::string patch = nespire::find_pack_patch(pack, nespire::sha1_hex(rom.data(), rom.size()), note);
    if (!note.empty()) log(RETRO_LOG_WARN, "HD pack patch not applied: %s", note.c_str());
    if (patch.empty()) return rom;
    std::ifstream in(patch, std::ios::binary);
    std::vector<uint8_t> ips;
    std::string error = in ? "" : "cannot open it";
    if (in) ips.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (error.empty() && nespire::apply_ips(rom, ips, error)) {
        log(RETRO_LOG_INFO, "HD pack patch %s applied", patch.c_str());
    } else {
        log(RETRO_LOG_WARN, "HD pack patch %s not applied: %s", patch.c_str(), error.c_str());
    }
    return rom;
}

// Finds and loads the game's HD pack, if HD packs are on and there is one:
// its art with Vulkan, its audio either way. After console.load().
void load_hd_pack(const char* rom_path) {
    hd_loaded = false;
    hd_audio_on = false;
    console.set_bus_device(nullptr);
    hd_pack = nespire::HdPack{};
    if (!want_hd) return;
    const std::string path = hd_pack_path(rom_path);
    if (path.empty()) return;
    std::string error;
    if (!hd_pack.load(path, error, hd_max_scale, !use_vulkan)) {
        // No pack is the normal case; only say why when one was named.
        if (std::getenv("NESPIRE_HD_PACK")) log(RETRO_LOG_WARN, "HD pack not loaded: %s", error.c_str());
        else log(RETRO_LOG_DEBUG, "no HD pack at %s (%s)", path.c_str(), error.c_str());
        hd_pack = nespire::HdPack{};
        return;
    }
    const auto& st = hd_pack.stats();
    log(RETRO_LOG_INFO,
        "HD pack %s: scale %d (pack's own %d), %d tiles (%d with conditions, %u distinct art tiles), %d conditions, "
        "%d backgrounds, %d lines skipped, %d bad, %d unknown condition names",
        hd_pack.folder().c_str(), hd_pack.scale(), hd_pack.native_scale(), st.tiles, st.conditional, hd_pack.atlas_tiles(), st.conditions,
        st.backgrounds, st.skipped, st.bad_lines, st.unknown_conditions);
    for (const std::string& name : st.missing_images) log(RETRO_LOG_WARN, "HD pack: cannot read %s", name.c_str());
    if (hd_pack.has_audio()) {
        log(RETRO_LOG_INFO, "HD pack audio: %d music tracks, %d sound effects, registers at %s%s", st.bgm, st.sfx,
            hd_pack.alternate_registers() ? "$3002-$3062 (write), $4018-$4019 (read)" : "$4100-$4106",
            use_vulkan ? "" : " (no Vulkan: audio only)");
        hd_audio.init(hd_pack);
        console.set_bus_device(&hd_audio);
        hd_audio_on = true;
    }
    for (const std::string& name : st.missing_audio) log(RETRO_LOG_WARN, "HD pack: cannot find %s", name.c_str());
    hd_loaded = use_vulkan && hd_pack.has_graphics();
}

// Turbo (X for A, Y for B) presses for kTurboOn frames of every kTurboPeriod.
// The phase comes from the PPU's frame count, which save states keep, so
// rewind and netplay replay it the same way.
constexpr uint64_t kTurboPeriod = 4;   // 15 presses a second
constexpr uint64_t kTurboOn = 2;

// Player 1's L and R choose the original art or the HD pack's.
void read_hd_toggle() {
    if (!hd_loaded) return;
    bool want = show_hd;
    if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L)) want = false;
    if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R)) want = true;
    if (want == show_hd) return;
    show_hd = want;
    log(RETRO_LOG_INFO, "showing %s", show_hd ? "the HD pack" : "the original art");
}

uint8_t read_pad(unsigned port) {
    static const struct { unsigned id; uint8_t bit; } map[] = {
        {RETRO_DEVICE_ID_JOYPAD_A, nespire::kButtonA},
        {RETRO_DEVICE_ID_JOYPAD_B, nespire::kButtonB},
        {RETRO_DEVICE_ID_JOYPAD_SELECT, nespire::kButtonSelect},
        {RETRO_DEVICE_ID_JOYPAD_START, nespire::kButtonStart},
        {RETRO_DEVICE_ID_JOYPAD_UP, nespire::kButtonUp},
        {RETRO_DEVICE_ID_JOYPAD_DOWN, nespire::kButtonDown},
        {RETRO_DEVICE_ID_JOYPAD_LEFT, nespire::kButtonLeft},
        {RETRO_DEVICE_ID_JOYPAD_RIGHT, nespire::kButtonRight},
    };
    uint8_t buttons = 0;
    for (const auto& m : map)
        if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, m.id)) buttons |= m.bit;
    if (console.ppu().frame() % kTurboPeriod < kTurboOn) {
        if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X)) buttons |= nespire::kButtonA;
        if (input_state_cb(port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y)) buttons |= nespire::kButtonB;
    }
    // A real pad can't press opposite directions; some games crash if it does.
    if ((buttons & 0x30) == 0x30) buttons &= ~0x30;
    if ((buttons & 0xC0) == 0xC0) buttons &= ~0xC0;
    return buttons;
}

}  // namespace

extern "C" {

RETRO_API unsigned retro_api_version(void) { return RETRO_API_VERSION; }

RETRO_API void retro_set_environment(retro_environment_t cb) {
    environ_cb = cb;
    static const retro_variable vars[] = {
        {"nespire_renderer", "Renderer; GPU|Reference (CPU)"},
        {"nespire_hd_packs", "HD packs (applies when a game is loaded); enabled|disabled"},
        {"nespire_hd_scale", "HD pack scale limit (auto: 2x on ARM); auto|native|4|3|2|1"},
        {"nespire_shadows", "Drop shadows (applies when a game is loaded); manifest|all sprites|off"},
        {"nespire_sprite_limit", "Sprite limit (disabled: no flicker past 8 sprites a line; games that hide sprites behind it show them); enabled|disabled"},
        {"nespire_console", "Console (NES-on-a-Chip: famiclone duty cycles and palette); NES|NES-on-a-Chip"},
        {"nespire_gpu_check", "Check GPU frames against the reference PPU (debug, slower); disabled|enabled"},
        {nullptr, nullptr},
    };
    environ_cb(RETRO_ENVIRONMENT_SET_VARIABLES, const_cast<retro_variable*>(vars));
    retro_log_callback logging{};
    if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) log_cb = logging.log;
}
RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_init(void) { build_luts(); }
RETRO_API void retro_deinit(void) {}

RETRO_API void retro_get_system_info(retro_system_info* info) {
    std::memset(info, 0, sizeof(*info));
    info->library_name = "NESpire";
    info->library_version = "0.1.0";
    info->valid_extensions = "nes";
    info->need_fullpath = false;
    info->block_extract = false;
}

RETRO_API void retro_get_system_av_info(retro_system_av_info* info) {
    std::memset(info, 0, sizeof(*info));
    const unsigned scale = hd_loaded ? unsigned(hd_pack.scale()) : 1u;
    info->geometry.base_width = kWidth * scale;
    info->geometry.base_height = kHeight * scale;
    info->geometry.max_width = kWidth * scale;
    info->geometry.max_height = kHeight * scale;
    info->geometry.aspect_ratio = 4.0f / 3.0f;
    info->timing.fps = kFps;
    info->timing.sample_rate = kSampleRate;
}

RETRO_API void retro_set_controller_port_device(unsigned, unsigned) {}

RETRO_API void retro_reset(void) {
    if (loaded) console.reset();
}

RETRO_API bool retro_load_game(const retro_game_info* game) {
    if (!game || !game->data) return false;

    read_options();
    const std::vector<uint8_t> rom = patched_rom(game);
    std::string error;
    if (!nespire::load_cartridge(rom.data(), rom.size(), cartridge, error)) {
        log(RETRO_LOG_ERROR, "cannot load ROM: %s", error.c_str());
        return false;
    }
    log(RETRO_LOG_INFO, "%s, %s, mapper %u.%u, PRG %zu KB, CHR %s %zu KB",
        cartridge.nes2 ? "NES 2.0" : "iNES", nespire::console_type_name(cartridge.console),
        cartridge.mapper, cartridge.submapper,
        cartridge.prg.size() / 1024, cartridge.chr.empty() ? "RAM" : "ROM",
        (cartridge.chr.empty() ? cartridge.chr_ram_size : cartridge.chr.size()) / 1024);

    if (!console.load(cartridge, error)) {
        log(RETRO_LOG_ERROR, "cannot run ROM: %s", error.c_str());
        return false;
    }
    loaded = true;

    retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt)) {
        log(RETRO_LOG_ERROR, "frontend does not support XRGB8888");
        return false;
    }
    use_vulkan = request_vulkan();
    if (!use_vulkan) log(RETRO_LOG_WARN, "no Vulkan context; using the software fallback");
    model_applied = false;   // set the model and palette for this game
    apply_model();
    check_reported = check_logged = 0;
    load_hd_pack(game->path);
    show_hd = true;
    load_effects(game->path);
    hd_peek = [](uint32_t addr) -> uint8_t {
        if (!(addr & 0x80000000u)) return console.peek(uint16_t(addr));
        const nespire::FrameLog& snap = console.ppu().frame_log();
        addr &= 0x3FFF;
        if (addr >= 0x3F00) return snap.palette[addr & 0x1F];
        if (addr >= 0x2000) {
            const unsigned quadrant = (addr >> 10) & 3;
            const unsigned page = console.mapper()->nt_page(quadrant);
            // Board nametables (MMC5 ExRAM, fill) aren't in the snapshot:
            // read the board's as it is now.
            if (page >= nespire::Mapper::kBoardNametable) return console.mapper()->nt_peek(uint16_t(addr));
            return snap.nametables[(page * 0x400 + (addr & 0x3FF)) & 0xFFF];
        }
        const auto& chr = console.mapper()->chr();
        const uint32_t physical = console.mapper()->chr_physical(uint16_t(addr));
        return physical < chr.size() ? chr[physical] : 0;
    };
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info*, size_t) { return false; }

RETRO_API void retro_unload_game(void) {
    if (gpu_check && presenter.check_stats().frames) report_check();
    loaded = false;
    hd_loaded = false;
    hd_audio_on = false;
    console.set_bus_device(nullptr);
    hd_audio.clear();
    hd_pack = nespire::HdPack{};
    effects_loaded = false;
    effects = nespire::EffectManifest{};
    console = nespire::Console{};
    cartridge = nespire::Cartridge{};
}

RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

RETRO_API void retro_run(void) {
    input_poll_cb();
    ++frame_count;
    console.set_buttons(0, read_pad(0));
    console.set_buttons(1, read_pad(1));
    read_hd_toggle();
    bool options_changed = false;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &options_changed) && options_changed) {
        read_options();
        apply_model();
    }
    choose_ppu_outputs();
    console.run_frame();
    present_frame();

    // The APU makes kSampleRate samples per second of emulated time.
    audio_mono.clear();
    console.take_audio(audio_mono);
    audio_stereo.resize(audio_mono.size() * 2);
    for (size_t i = 0; i < audio_mono.size(); ++i)
        audio_stereo[2 * i] = audio_stereo[2 * i + 1] = audio_mono[i];
    // Always called, even with no samples, so HD audio keeps emulated time.
    if (hd_audio_on) hd_audio.mix(audio_stereo.data(), audio_mono.size());
    if (audio_batch_cb && !audio_mono.empty())
        audio_batch_cb(audio_stereo.data(), audio_mono.size());
}

// Save states: the console's own (core/state.h). The size is fixed for a
// game, which rewind and netplay rely on.
RETRO_API size_t retro_serialize_size(void) { return loaded ? console.state_size() : 0; }
RETRO_API bool retro_serialize(void* data, size_t size) {
    if (!loaded) return false;
    const std::vector<uint8_t> state = console.save_state();
    if (state.size() > size) return false;
    std::memcpy(data, state.data(), state.size());
    std::memset(static_cast<uint8_t*>(data) + state.size(), 0, size - state.size());
    return true;
}
RETRO_API bool retro_unserialize(const void* data, size_t size) {
    if (!loaded) return false;
    if (console.load_state(static_cast<const uint8_t*>(data), size)) return true;
    log(RETRO_LOG_WARN, "save state rejected (damaged, or from another game or version)");
    return false;
}
RETRO_API void retro_cheat_reset(void) {}
RETRO_API void retro_cheat_set(unsigned, bool, const char*) {}
RETRO_API void* retro_get_memory_data(unsigned id) {
    if (!loaded) return nullptr;
    if (id == RETRO_MEMORY_SYSTEM_RAM) return console.ram().data();
    if (id == RETRO_MEMORY_SAVE_RAM && console.mapper()->battery() &&
        !console.mapper()->prg_ram().empty())
        return console.mapper()->prg_ram().data();
    return nullptr;
}
RETRO_API size_t retro_get_memory_size(unsigned id) {
    if (!loaded) return 0;
    if (id == RETRO_MEMORY_SYSTEM_RAM) return console.ram().size();
    if (id == RETRO_MEMORY_SAVE_RAM && console.mapper()->battery()) return console.mapper()->prg_ram().size();
    return 0;
}

}  // extern "C"
