// libretro entry points for NESpire.
//
// Runs the console and hands each frame to the frontend: drawn into a
// Vulkan image by the GPU compose pass (from the PPU's frame log) when the
// frontend gives a Vulkan context, as an XRGB8888 software frame from the
// reference PPU otherwise. Sound is the APU's
// mono output, duplicated to both channels.
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/cartridge.h"
#include "core/console.h"
#include "core/palette.h"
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
// Colour index -> pixel, for each output: RGBA bytes for Vulkan,
// XRGB8888 for the software path.
uint32_t rgba_lut[64];
uint32_t xrgb_lut[64];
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
    if (!presenter.init(vk, kWidth, kHeight))
        log(RETRO_LOG_ERROR, "could not set up the Vulkan presenter");
    else
        log(RETRO_LOG_INFO, "Vulkan presenter ready (%s)",
            presenter.gpu_rendering() ? "GPU renderer" : "reference PPU upload");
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

void build_luts() {
    const auto& pal = nespire::ntsc_palette();
    for (int i = 0; i < 64; ++i) {
        const nespire::Rgb c = pal[i];
        rgba_lut[i] = 0xFF000000u | uint32_t(c.b) << 16 | uint32_t(c.g) << 8 | c.r;
        xrgb_lut[i] = uint32_t(c.r) << 16 | uint32_t(c.g) << 8 | c.b;
    }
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
    info->geometry.base_width = kWidth;
    info->geometry.base_height = kHeight;
    info->geometry.max_width = kWidth;   // raised once internal resolution exists
    info->geometry.max_height = kHeight;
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

    std::string error;
    if (!nespire::load_cartridge(static_cast<const uint8_t*>(game->data), game->size, cartridge,
                                 error)) {
        log(RETRO_LOG_ERROR, "cannot load ROM: %s", error.c_str());
        return false;
    }
    log(RETRO_LOG_INFO, "%s, mapper %u.%u, PRG %zu KB, CHR %s %zu KB",
        cartridge.nes2 ? "NES 2.0" : "iNES", cartridge.mapper, cartridge.submapper,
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
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info*, size_t) { return false; }

RETRO_API void retro_unload_game(void) {
    loaded = false;
    console = nespire::Console{};
    cartridge = nespire::Cartridge{};
}

RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

RETRO_API void retro_run(void) {
    input_poll_cb();
    ++frame_count;
    console.set_buttons(0, read_pad(0));
    console.set_buttons(1, read_pad(1));
    console.run_frame();

    // Emphasis bits (6-8) aren't applied yet.
    const uint16_t* fb = console.ppu().framebuffer();
    if (use_vulkan && presenter.ready()) {
        presenter.present(console.ppu().frame_log(), fb, rgba_lut);
        video_cb(RETRO_HW_FRAME_BUFFER_VALID, kWidth, kHeight, 0);
    } else {
        for (size_t i = 0; i < frame.size(); ++i) frame[i] = xrgb_lut[fb[i] & 0x3F];
        video_cb(frame.data(), kWidth, kHeight, kWidth * sizeof(uint32_t));
    }

    // The APU makes kSampleRate samples per second of emulated time.
    audio_mono.clear();
    console.take_audio(audio_mono);
    audio_stereo.resize(audio_mono.size() * 2);
    for (size_t i = 0; i < audio_mono.size(); ++i)
        audio_stereo[2 * i] = audio_stereo[2 * i + 1] = audio_mono[i];
    if (audio_batch_cb && !audio_mono.empty())
        audio_batch_cb(audio_stereo.data(), audio_mono.size());
}

RETRO_API size_t retro_serialize_size(void) { return 0; }
RETRO_API bool retro_serialize(void*, size_t) { return false; }
RETRO_API bool retro_unserialize(const void*, size_t) { return false; }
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
