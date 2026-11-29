#include "render/gpu_compose.h"

#include <algorithm>
#include <cstring>

#include "hd/hd_pack.h"

namespace nespire {

namespace {

// SPIR-V for shaders/compose.comp (plain 1x) and compose_hd.comp (HD packs
// and larger scales), compiled at build time (CMakeLists.txt).
const uint32_t kComposeSpv[] = {
#include "compose.spv.inc"
};
const uint32_t kComposeHdSpv[] = {
#include "compose_hd.spv.inc"
};

// Where each part of the log goes in a slot buffer, in words.
constexpr uint32_t kLutWords = 512;
constexpr uint32_t kLutAt = 0;
constexpr uint32_t kLinesAt = kLutAt + kLutWords;
constexpr uint32_t kEventsAt = kLinesAt + FrameLog::kLines * FrameLog::kLineWords;
constexpr uint32_t kPalettesAt = kEventsAt + FrameLog::kMaxEvents;
constexpr uint32_t kFallbackAt = kPalettesAt + FrameLog::kLines * FrameLog::kPaletteWords;
constexpr uint32_t kHdRefsAt = kFallbackAt + FrameLog::kLines * FrameLog::kFallbackWords;
constexpr uint32_t kBufferWords = kHdRefsAt + FrameLog::kLines * HdMatcher::kLineRefs;
constexpr uint32_t kNone = 0xFFFFFFFFu;

struct Sections {
    uint32_t lut, lines, events, palettes, fallback, hd_refs, scale, hd_atlas;
};
static_assert(HdMatcher::kLineRefs == 41, "update compose.comp");

// compose.comp repeats these.
static_assert(FrameLog::kLineWords == 86, "update compose.comp");
static_assert(FrameLog::kTileWords == 4, "update compose.comp");
static_assert(FrameLog::kSpriteWords == 70, "update compose.comp");
static_assert(FrameLog::kPaletteWords == 8, "update compose.comp");
static_assert(FrameLog::kFallbackWords == 128, "update compose.comp");

}  // namespace

bool GpuCompose::load_functions() {
    GetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        dev_.get_instance_proc_addr(dev_.instance, "vkGetPhysicalDeviceMemoryProperties"));
    if (!GetPhysicalDeviceMemoryProperties) return false;
#define NESPIRE_VK_LOAD(fn)                                                         \
    fn = reinterpret_cast<PFN_vk##fn>(dev_.get_device_proc_addr(dev_.device, "vk" #fn)); \
    if (!fn) return false;
    NESPIRE_VK_FUNCTIONS(NESPIRE_VK_LOAD)
#undef NESPIRE_VK_LOAD
    return true;
}

uint32_t GpuCompose::find_memory_type(uint32_t bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties props;
    GetPhysicalDeviceMemoryProperties(dev_.gpu, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

bool GpuCompose::init(const Device& dev, const std::vector<VkImageView>& targets, uint32_t scale,
                      const HdPack* hd) {
    dev_ = dev;
    scale_ = std::max(1u, scale);
    hd_ = hd != nullptr;
    if (!dev_.get_instance_proc_addr || !dev_.get_device_proc_addr || !load_functions()) return false;
    VkDevice device = dev_.device;
    if (lut_.empty()) lut_.assign(kLutWords, 0xFF000000u);

    VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    const bool hd_shader = hd_ || scale_ > 1;
    module_info.codeSize = hd_shader ? sizeof(kComposeHdSpv) : sizeof(kComposeSpv);
    module_info.pCode = hd_shader ? kComposeHdSpv : kComposeSpv;
    if (CreateShaderModule(device, &module_info, nullptr, &shader_) != VK_SUCCESS) return shutdown(), false;

    const VkDescriptorSetLayoutBinding bindings[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 3;
    set_info.pBindings = bindings;
    if (CreateDescriptorSetLayout(device, &set_info, nullptr, &set_layout_) != VK_SUCCESS)
        return shutdown(), false;

    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Sections)};
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &set_layout_;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push;
    if (CreatePipelineLayout(device, &layout_info, nullptr, &layout_) != VK_SUCCESS)
        return shutdown(), false;

    VkComputePipelineCreateInfo pipe_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipe_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipe_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipe_info.stage.module = shader_;
    pipe_info.stage.pName = "main";
    pipe_info.layout = layout_;
    if (CreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipe_info, nullptr, &pipeline_) != VK_SUCCESS) {
        pipeline_ = VK_NULL_HANDLE;
        return shutdown(), false;
    }

    // The HD pack, written once. Host-visible so it can be filled without
    // a staging copy; device-local too where that exists.
    {
        const std::vector<uint32_t> placeholder(1, 0);
        const std::vector<uint32_t>& words = hd ? hd->gpu_words() : placeholder;
        hd_atlas_ = hd ? hd->entry_count() : 0;
        VkBufferCreateInfo buf_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buf_info.size = VkDeviceSize(words.size()) * 4;
        buf_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (CreateBuffer(device, &buf_info, nullptr, &hd_buffer_) != VK_SUCCESS) return shutdown(), false;
        VkMemoryRequirements req;
        GetBufferMemoryRequirements(device, hd_buffer_, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = find_memory_type(
            req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX || AllocateMemory(device, &alloc, nullptr, &hd_memory_) != VK_SUCCESS) {
            hd_memory_ = VK_NULL_HANDLE;
            alloc.memoryTypeIndex = find_memory_type(
                req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (alloc.memoryTypeIndex == UINT32_MAX) return shutdown(), false;
            if (AllocateMemory(device, &alloc, nullptr, &hd_memory_) != VK_SUCCESS) return shutdown(), false;
        }
        if (BindBufferMemory(device, hd_buffer_, hd_memory_, 0) != VK_SUCCESS) return shutdown(), false;
        void* map = nullptr;
        if (MapMemory(device, hd_memory_, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) return shutdown(), false;
        std::memcpy(map, words.data(), words.size() * 4);
        UnmapMemory(device, hd_memory_);
    }

    const uint32_t n = uint32_t(targets.size());
    const VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * n},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, n},
    };
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = n;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = sizes;
    if (CreateDescriptorPool(device, &pool_info, nullptr, &pool_) != VK_SUCCESS) return shutdown(), false;

    slots_.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        Slot& s = slots_[i];
        VkBufferCreateInfo buf_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buf_info.size = VkDeviceSize(kBufferWords) * 4;
        buf_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (CreateBuffer(device, &buf_info, nullptr, &s.buffer) != VK_SUCCESS) return shutdown(), false;
        VkMemoryRequirements req;
        GetBufferMemoryRequirements(device, s.buffer, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        // The CPU writes it every frame and the GPU reads it once: host
        // memory, coherent so no flushes are needed. Device-local and
        // host-visible together is better where it exists (unified memory,
        // as on the Pi 5, or resizable BAR).
        alloc.memoryTypeIndex = find_memory_type(
            req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX)
            alloc.memoryTypeIndex = find_memory_type(
                req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX) return shutdown(), false;
        if (AllocateMemory(device, &alloc, nullptr, &s.memory) != VK_SUCCESS) return shutdown(), false;
        if (BindBufferMemory(device, s.buffer, s.memory, 0) != VK_SUCCESS) return shutdown(), false;
        void* map = nullptr;
        if (MapMemory(device, s.memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) return shutdown(), false;
        s.map = static_cast<uint32_t*>(map);
        // Unused parts are read for rows nothing points at; keep them defined.
        std::memset(s.map, 0, size_t(kBufferWords) * 4);

        VkDescriptorSetAllocateInfo set_alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        set_alloc.descriptorPool = pool_;
        set_alloc.descriptorSetCount = 1;
        set_alloc.pSetLayouts = &set_layout_;
        if (AllocateDescriptorSets(device, &set_alloc, &s.set) != VK_SUCCESS) return shutdown(), false;

        const VkDescriptorBufferInfo buffer_desc{s.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorImageInfo image_desc{VK_NULL_HANDLE, targets[i], VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorBufferInfo hd_desc{hd_buffer_, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[3]{};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = s.set;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[0].pBufferInfo = &buffer_desc;
        writes[1] = writes[0];
        writes[1].dstBinding = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[1].pBufferInfo = nullptr;
        writes[1].pImageInfo = &image_desc;
        writes[2] = writes[0];
        writes[2].dstBinding = 2;
        writes[2].pBufferInfo = &hd_desc;
        UpdateDescriptorSets(device, 3, writes, 0, nullptr);
    }
    return true;
}

void GpuCompose::shutdown() {
    if (!dev_.device || !DestroyBuffer) {
        slots_.clear();
        return;
    }
    VkDevice device = dev_.device;
    for (Slot& s : slots_) {
        if (s.buffer) DestroyBuffer(device, s.buffer, nullptr);
        if (s.memory) FreeMemory(device, s.memory, nullptr);
    }
    slots_.clear();
    if (hd_buffer_) DestroyBuffer(device, hd_buffer_, nullptr);
    if (hd_memory_) FreeMemory(device, hd_memory_, nullptr);
    hd_buffer_ = VK_NULL_HANDLE;
    hd_memory_ = VK_NULL_HANDLE;
    if (pool_) DestroyDescriptorPool(device, pool_, nullptr);   // frees the sets
    if (pipeline_) DestroyPipeline(device, pipeline_, nullptr);
    if (layout_) DestroyPipelineLayout(device, layout_, nullptr);
    if (set_layout_) DestroyDescriptorSetLayout(device, set_layout_, nullptr);
    if (shader_) DestroyShaderModule(device, shader_, nullptr);
    pool_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    layout_ = VK_NULL_HANDLE;
    set_layout_ = VK_NULL_HANDLE;
    shader_ = VK_NULL_HANDLE;
    dev_ = Device{};
}

void GpuCompose::set_lut(const uint32_t* lut512) { lut_.assign(lut512, lut512 + kLutWords); }

void GpuCompose::record(VkCommandBuffer cmd, uint32_t slot, const FrameLog& log,
                        const std::vector<uint32_t>* hd_refs) {
    if (!ready() || slot >= slots_.size()) return;
    uint32_t* map = slots_[slot].map;
    auto put = [&](uint32_t at, const uint32_t* src, size_t words, size_t max_words) {
        words = std::min(words, max_words);
        std::memcpy(map + at, src, words * 4);
        last_upload_ += words * 4;
    };
    last_upload_ = 0;
    put(kLutAt, lut_.data(), kLutWords, kLutWords);
    put(kLinesAt, log.lines.data(), log.lines.size(), size_t(FrameLog::kLines) * FrameLog::kLineWords);
    put(kEventsAt, log.events.data(), log.events.size(), FrameLog::kMaxEvents);
    put(kPalettesAt, log.palettes.data(), log.palettes.size(),
        size_t(FrameLog::kLines) * FrameLog::kPaletteWords);
    put(kFallbackAt, log.fallback.data(), log.fallback.size(),
        size_t(FrameLog::kLines) * FrameLog::kFallbackWords);

    const bool hd = hd_ && hd_refs && !hd_refs->empty();
    if (hd)
        put(kHdRefsAt, hd_refs->data(), hd_refs->size(), size_t(FrameLog::kLines) * HdMatcher::kLineRefs);
    const Sections sections{kLutAt,      kLinesAt,      kEventsAt, kPalettesAt, kFallbackAt,
                            hd ? kHdRefsAt : kNone, scale_, hd_atlas_};
    CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &slots_[slot].set, 0, nullptr);
    CmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sections), &sections);
    CmdDispatch(cmd, FrameLog::kWidth / 8, FrameLog::kLines / 8, 1);   // one invocation per NES pixel
}

}  // namespace nespire
