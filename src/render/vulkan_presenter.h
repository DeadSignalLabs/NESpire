// Hands finished frames to the libretro frontend through its Vulkan
// interface. Frames are drawn on the GPU by the compose pass
// (gpu_compose.h) from the PPU's frame log; if that pipeline can't be
// created, the reference PPU's pixels are uploaded instead. The rule and
// effect passes from docs/ARCHITECTURE.md will record into the same command
// buffer.
#pragma once

#include <cstdint>
#include <vector>

#include <vulkan/vulkan.h>

#include "libretro/libretro.h"
#include "libretro/libretro_vulkan.h"
#include "render/gpu_compose.h"

namespace nespire {

class VulkanPresenter {
public:
    // Called from context_reset. Returns false if the interface is unusable.
    bool init(const retro_hw_render_interface_vulkan* vk, uint32_t width, uint32_t height);
    // Called from context_destroy.
    void shutdown();
    bool ready() const { return vk_ != nullptr; }

    // Record and hand over one frame. Call from retro_run, then call the
    // video callback with RETRO_HW_FRAME_BUFFER_VALID.
    // `pixels` is the reference PPU's frame (colour indices), used for the
    // log's irregular lines or for everything without the GPU renderer.
    // `lut` maps colour index to RGBA8 (R in the low byte).
    void present(const FrameLog& log, const uint16_t* pixels, const uint32_t lut[64]);
    // True when frames are drawn by the GPU compose pass.
    bool gpu_rendering() const { return compose_.ready(); }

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
        retro_vulkan_image retro_image{};
        bool initialized = false;   // false until its first layout transition
    };

    bool load_functions();
    bool create_frame(Frame& f);
    void destroy_frame(Frame& f);
    uint32_t find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags flags) const;

    const retro_hw_render_interface_vulkan* vk_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    std::vector<Frame> frames_;
    GpuCompose compose_;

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
};

}  // namespace nespire
