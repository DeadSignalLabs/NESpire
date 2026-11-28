// libretro entry points for NESpire.
//
// Skeleton: loads and validates a ROM, asks the frontend for a Vulkan
// context, and presents a cleared frame each run. Falls back to a black
// software frame when the frontend has no Vulkan. Emulation is not wired up
// yet.
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/cartridge.h"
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
std::vector<uint32_t> soft_frame(kWidth * kHeight, 0xFF000000u);
std::vector<int16_t> silence;
double audio_carry = 0.0;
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
        log(RETRO_LOG_INFO, "Vulkan presenter ready");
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

RETRO_API void retro_init(void) {}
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

RETRO_API void retro_reset(void) { frame_count = 0; }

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

RETRO_API void retro_unload_game(void) { cartridge = nespire::Cartridge{}; }

RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

RETRO_API void retro_run(void) {
    input_poll_cb();
    ++frame_count;

    if (use_vulkan && presenter.ready()) {
        // Slow pulse so it is obvious the core is alive.
        const float t = float(frame_count % 120) / 120.0f;
        const float level = t < 0.5f ? t : 1.0f - t;
        presenter.present(0.05f, 0.05f + level * 0.3f, 0.15f);
        video_cb(RETRO_HW_FRAME_BUFFER_VALID, kWidth, kHeight, 0);
    } else {
        video_cb(soft_frame.data(), kWidth, kHeight, kWidth * sizeof(uint32_t));
    }

    // Silence, at the right rate so the frontend's audio sync stays happy.
    audio_carry += kSampleRate / kFps;
    const size_t frames = size_t(audio_carry);
    audio_carry -= double(frames);
    silence.assign(frames * 2, 0);
    if (audio_batch_cb && frames) audio_batch_cb(silence.data(), frames);
}

RETRO_API size_t retro_serialize_size(void) { return 0; }
RETRO_API bool retro_serialize(void*, size_t) { return false; }
RETRO_API bool retro_unserialize(const void*, size_t) { return false; }
RETRO_API void retro_cheat_reset(void) {}
RETRO_API void retro_cheat_set(unsigned, bool, const char*) {}
RETRO_API void* retro_get_memory_data(unsigned) { return nullptr; }
RETRO_API size_t retro_get_memory_size(unsigned) { return 0; }

}  // extern "C"
