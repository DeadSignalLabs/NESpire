// The GPU renderer's compose pass: draws a frame from the PPU's frame log
// with a compute shader (shaders/compose.comp) into an RGBA8 storage image.
//
// It takes plain Vulkan handles, not libretro's interface, so the libretro
// presenter and the GPU-vs-reference test (tests/gpu_compare.cpp) share it.
// Inputs are written to one host-visible buffer per slot; slots let several
// frames be in flight (the presenter uses one per frontend sync index).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <vulkan/vulkan.h>

#include "core/frame_log.h"

namespace nespire {

struct VulkanDevice {
    PFN_vkGetInstanceProcAddr get_instance_proc_addr = nullptr;
    PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
};

class GpuCompose {
public:
    // Word offsets in the input buffer; compose.comp has the same constants.
    static constexpr size_t kLutWords = 64;
    static constexpr size_t kLogOffset = kLutWords;
    static constexpr size_t kFallbackOffset =
        kLogOffset + size_t(FrameLog::kLines) * FrameLog::kLineWords;
    static constexpr size_t kInputWords = kFallbackOffset + 256 * 240 / 2;

    bool init(const VulkanDevice& dev, uint32_t slots);
    void shutdown();
    bool ready() const { return pipeline_ != VK_NULL_HANDLE; }

    // Fills a slot's input. `lut` maps colour index to RGBA8 (R low byte);
    // `fallback` is the reference PPU's 256x240 frame, used for irregular
    // lines.
    void upload(uint32_t slot, const FrameLog& log, const uint16_t* fallback,
                const uint32_t lut[64]);

    // Records the dispatch that writes `view` (RGBA8, 256x240, storage
    // usage, in VK_IMAGE_LAYOUT_GENERAL). The caller handles barriers.
    void record(VkCommandBuffer cmd, uint32_t slot, VkImageView view);

private:
    struct Slot {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint32_t* mapped = nullptr;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkImageView bound_view = VK_NULL_HANDLE;
    };

    bool load_functions();
    bool create_pipeline();
    bool create_slot(Slot& s);
    uint32_t find_memory_type(uint32_t bits, VkMemoryPropertyFlags flags) const;

    VulkanDevice dev_{};
    std::vector<Slot> slots_;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;

#define NESPIRE_VK_FUNCS(X)                     \
    X(GetPhysicalDeviceMemoryProperties)        \
    X(CreateBuffer)                             \
    X(DestroyBuffer)                            \
    X(GetBufferMemoryRequirements)              \
    X(AllocateMemory)                           \
    X(FreeMemory)                               \
    X(BindBufferMemory)                         \
    X(MapMemory)                                \
    X(CreateShaderModule)                       \
    X(DestroyShaderModule)                      \
    X(CreateDescriptorSetLayout)                \
    X(DestroyDescriptorSetLayout)               \
    X(CreatePipelineLayout)                     \
    X(DestroyPipelineLayout)                    \
    X(CreateComputePipelines)                   \
    X(DestroyPipeline)                          \
    X(CreateDescriptorPool)                     \
    X(DestroyDescriptorPool)                    \
    X(AllocateDescriptorSets)                   \
    X(UpdateDescriptorSets)                     \
    X(CmdBindPipeline)                          \
    X(CmdBindDescriptorSets)                    \
    X(CmdDispatch)
#define NESPIRE_VK_MEMBER(fn) PFN_vk##fn fn = nullptr;
    NESPIRE_VK_FUNCS(NESPIRE_VK_MEMBER)
#undef NESPIRE_VK_MEMBER
};

}  // namespace nespire
