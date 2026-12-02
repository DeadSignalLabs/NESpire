// Hands finished frames to the libretro frontend through its Vulkan
// interface, in one of two ways:
// - present_log(): the GPU compose pass draws the frame from the frame log
//   into the output image (the GPU renderer);
// - present(): the reference PPU's finished frame (RGBA pixels) is uploaded.
// The rule and effect passes from docs/ARCHITECTURE.md will record into the
// same command buffer after compose.
//
// The output image is R8G8B8A8_UNORM with TRANSFER_SRC usage (Arcadia 20XX
// copies it out with vkCmdCopyImage) and is handed over in
// SHADER_READ_ONLY_OPTIMAL layout.
#pragma once

#include <cstdint>
#include <vector>

#include <vulkan/vulkan.h>

#include "core/frame_log.h"
#include "libretro/libretro.h"
#include "libretro/libretro_vulkan.h"
#include "render/gpu_compose.h"

namespace nespire {

class VulkanPresenter {
public:
    // Called from context_reset. Returns false if the interface is unusable.
    // The output is 256*scale by 240*scale; `hd` (whose scale it must be)
    // is the HD pack the compose pass draws with, if any.
    bool init(const retro_hw_render_interface_vulkan* vk, uint32_t scale = 1,
              const HdPack* hd = nullptr, bool effects = false);
    // Called from context_destroy.
    void shutdown();
    bool ready() const { return vk_ != nullptr; }
    // True if the compose pass could be set up (present_log() works).
    bool gpu_ready() const { return compose_.ready(); }

    // 9-bit pixel value (colour index | emphasis << 6) -> RGBA word, for
    // the compose pass.
    void set_lut(const uint32_t* lut512) { compose_.set_lut(lut512); }

    // Record and hand over one frame. Call from retro_run, then call the
    // video callback with RETRO_HW_FRAME_BUFFER_VALID.
    // `rgba` is 256x240 pixels, bytes R, G, B, A, repeated to fill the
    // output at larger scales.
    void present(const uint32_t* rgba);

    // Draw the frame from `log` on the GPU and hand it over. With
    // `expected` (the reference PPU's frame, as for present()), the result
    // is also read back and compared with it once the GPU is done, which
    // costs a copy and a readback per frame: a debugging aid.
    // `expected` is width() x height(). `hd_refs` (HdMatcher::build) draws
    // tiles with the HD pack given to init().
    void present_log(const FrameLog& log, const uint32_t* expected,
                     const HdFrame* hd = nullptr);

    struct CheckStats {
        uint64_t frames = 0;       // frames compared
        uint64_t mismatched = 0;   // frames with any pixel different
        // The most recent mismatch.
        uint64_t frame = 0;
        uint32_t x = 0, y = 0, got = 0, want = 0, pixels = 0;
    };
    const CheckStats& check_stats() const { return stats_; }

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

private:
    struct Frame {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory staging_memory = VK_NULL_HANDLE;
        void* staging_map = nullptr;
        // GPU check: the compose result is copied here and compared with
        // `expected` once this slot comes round again.
        VkBuffer readback = VK_NULL_HANDLE;
        VkDeviceMemory readback_memory = VK_NULL_HANDLE;
        const uint32_t* readback_map = nullptr;
        std::vector<uint32_t> expected;
        bool check_pending = false;
        uint64_t check_frame = 0;
        retro_vulkan_image retro_image{};
        bool initialized = false;   // false until its first layout transition
    };

    bool load_functions();
    bool create_frame(Frame& f);
    void destroy_frame(Frame& f);
    uint32_t find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags flags) const;
    Frame* begin_frame();
    void end_frame(Frame& f);
    void finish_check(Frame& f);
    bool create_readback(Frame& f);

    const retro_hw_render_interface_vulkan* vk_ = nullptr;
    uint32_t width_ = 0, height_ = 0, scale_ = 1;
    std::vector<Frame> frames_;
    GpuCompose compose_;
    CheckStats stats_;
    uint64_t frame_count_ = 0;

    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateImage CreateImage = nullptr;
    PFN_vkDestroyImage DestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
    PFN_vkAllocateMemory AllocateMemory = nullptr;
    PFN_vkFreeMemory FreeMemory = nullptr;
    PFN_vkBindImageMemory BindImageMemory = nullptr;
    PFN_vkCreateImageView CreateImageView = nullptr;
    PFN_vkDestroyImageView DestroyImageView = nullptr;
    PFN_vkCreateCommandPool CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool DestroyCommandPool = nullptr;
    PFN_vkResetCommandPool ResetCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
    PFN_vkCreateBuffer CreateBuffer = nullptr;
    PFN_vkDestroyBuffer DestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory BindBufferMemory = nullptr;
    PFN_vkMapMemory MapMemory = nullptr;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer = nullptr;
};

}  // namespace nespire
