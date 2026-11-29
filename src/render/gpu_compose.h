// The GPU compose pass (docs/ARCHITECTURE.md, "GPU side", pass 1): turns a
// frame log into the 256x240 output image with a compute shader
// (shaders/compose.comp).
//
// It records into a command buffer the caller owns and writes a storage
// image the caller owns, so it works both inside the libretro presenter and
// in the headless comparison test. Vulkan 1.1 core only; every function is
// loaded through the get-proc-addr pointers it is given.
#pragma once

#include <cstdint>
#include <vector>

#include <vulkan/vulkan.h>

#include "core/frame_log.h"

namespace nespire { class HdPack; }

namespace nespire {

class GpuCompose {
public:
    struct Device {
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice gpu = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        PFN_vkGetInstanceProcAddr get_instance_proc_addr = nullptr;
        PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
    };

    // One slot per output image. Each slot has its own log buffer, so a
    // slot may be recorded again once the GPU is done with its last use.
    // The images must be R8G8B8A8_UNORM with STORAGE usage, 256*scale by
    // 240*scale. With `hd`, its art is copied to the GPU once, here, and
    // `scale` must be the pack's.
    bool init(const Device& dev, const std::vector<VkImageView>& targets, uint32_t scale = 1,
              const HdPack* hd = nullptr);
    void shutdown();
    bool ready() const { return pipeline_ != VK_NULL_HANDLE; }

    // 512 entries: the 9-bit pixel value (colour index | emphasis << 6) to an
    // RGBA8 word (R in the low byte). Takes effect from the next record().
    void set_lut(const uint32_t* lut512);

    // Copies `log` into the slot's buffer and records the dispatch. The
    // target image must be in VK_IMAGE_LAYOUT_GENERAL; the caller adds the
    // barriers around it. `hd_refs` (HdMatcher::build) draws tiles with the
    // HD pack given to init(); null draws them all as NES pixels.
    void record(VkCommandBuffer cmd, uint32_t slot, const FrameLog& log,
                const std::vector<uint32_t>* hd_refs = nullptr);
    uint32_t scale() const { return scale_; }

    // Bytes copied into the slot buffer by the last record(), for tuning.
    size_t last_upload_bytes() const { return last_upload_; }

private:
    struct Slot {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint32_t* map = nullptr;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };

    bool load_functions();
    uint32_t find_memory_type(uint32_t bits, VkMemoryPropertyFlags flags) const;

    Device dev_{};
    std::vector<Slot> slots_;
    VkShaderModule shader_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::vector<uint32_t> lut_;
    size_t last_upload_ = 0;
    uint32_t scale_ = 1;
    // The HD pack's entries and atlas (a 1-word placeholder without one).
    VkBuffer hd_buffer_ = VK_NULL_HANDLE;
    VkDeviceMemory hd_memory_ = VK_NULL_HANDLE;
    uint32_t hd_atlas_ = 0;
    bool hd_ = false;

    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    // Device-level functions.
#define NESPIRE_VK_FUNCTIONS(X)                                                    \
    X(CreateBuffer) X(DestroyBuffer)                                               \
    X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory)                 \
    X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CreateShaderModule) X(DestroyShaderModule)  \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout)                     \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateComputePipelines)     \
    X(DestroyPipeline) X(CreateDescriptorPool) X(DestroyDescriptorPool)            \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CmdBindPipeline)           \
    X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch)
#define NESPIRE_VK_MEMBER(fn) PFN_vk##fn fn = nullptr;
    NESPIRE_VK_FUNCTIONS(NESPIRE_VK_MEMBER)
#undef NESPIRE_VK_MEMBER
};

}  // namespace nespire
