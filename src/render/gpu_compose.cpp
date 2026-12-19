#include "render/gpu_compose.h"

#include <algorithm>
#include <cstring>

#include "hd/hd_pack.h"

namespace nespire {

namespace {

// SPIR-V for shaders/compose.comp (plain 1x) and the two HD passes,
// compose_layers.comp and compose_resolve.comp (HD packs, effects and larger
// scales), compiled at build time (CMakeLists.txt).
const uint32_t kComposeSpv[] = {
#include "compose.spv.inc"
};
const uint32_t kLayersSpv[] = {
#include "compose_layers.spv.inc"
};
const uint32_t kResolveSpv[] = {
#include "compose_resolve.spv.inc"
};
// compose_layers.comp's record per NES pixel: count, backdrop, 10 layers.
constexpr VkDeviceSize kLayersBytes = VkDeviceSize(FrameLog::kWidth) * FrameLog::kLines * (2 + 2 * 10) * 4;

// Where each part of the log goes in a slot buffer, in words.
constexpr uint32_t kLutWords = 512;
constexpr uint32_t kLutAt = 0;
constexpr uint32_t kLinesAt = kLutAt + kLutWords;
constexpr uint32_t kEventsAt = kLinesAt + FrameLog::kLines * FrameLog::kLineWords;
constexpr uint32_t kPalettesAt = kEventsAt + FrameLog::kMaxEvents;
constexpr uint32_t kFallbackAt = kPalettesAt + FrameLog::kLines * FrameLog::kPaletteWords;
constexpr uint32_t kHdRefsAt = kFallbackAt + FrameLog::kLines * FrameLog::kFallbackWords;
// The frame's background list (HdFrame::backgrounds) follows the refs.
constexpr uint32_t kHdBgAt = kHdRefsAt + FrameLog::kLines * HdFrame::kLineRefs;
constexpr uint32_t kBufferWords = kHdBgAt + HdFrame::kBgSlots;
constexpr uint32_t kNone = 0xFFFFFFFFu;

// The HD passes' push constants; compose.comp reads the first five.
struct Sections {
    uint32_t lut, lines, events, palettes, fallback, hd_refs, scale, hd_cols, hd_rows, bg_table, bg_count[4], shadow;
};
static_assert(HdFrame::kLineRefs == 97, "update compose_layers.comp");
static_assert(FrameLog::kSprites == 64, "update compose_layers.comp");
static_assert(HdFrame::kBgPerLayer == 10, "update compose_layers.comp");

// compose.comp repeats these.
static_assert(FrameLog::kLineWords == 198, "update compose.comp");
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
                      const HdPack* hd, bool effects) {
    dev_ = dev;
    scale_ = std::max(1u, scale);
    hd_ = hd != nullptr;
    effects_ = effects;
    if (!dev_.get_instance_proc_addr || !dev_.get_device_proc_addr || !load_functions()) return false;
    VkDevice device = dev_.device;
    if (lut_.empty()) lut_.assign(kLutWords, 0xFF000000u);

    VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    two_pass_ = hd_ || effects_ || scale_ > 1;
    module_info.codeSize = two_pass_ ? sizeof(kLayersSpv) : sizeof(kComposeSpv);
    module_info.pCode = two_pass_ ? kLayersSpv : kComposeSpv;
    if (CreateShaderModule(device, &module_info, nullptr, &shader_) != VK_SUCCESS) return shutdown(), false;
    if (two_pass_) {
        module_info.codeSize = sizeof(kResolveSpv);
        module_info.pCode = kResolveSpv;
        if (CreateShaderModule(device, &module_info, nullptr, &resolve_shader_) != VK_SUCCESS)
            return shutdown(), false;
    }

    const VkDescriptorSetLayoutBinding bindings[5] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 5;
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
    if (two_pass_) {
        pipe_info.stage.module = resolve_shader_;
        const VkSpecializationMapEntry entry{0, 0, sizeof(uint32_t)};
        VkSpecializationInfo spec{};
        spec.mapEntryCount = 1;
        spec.pMapEntries = &entry;
        spec.dataSize = sizeof(scale_);
        spec.pData = &scale_;
        pipe_info.stage.pSpecializationInfo = &spec;
        if (CreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipe_info, nullptr, &resolve_pipeline_) !=
            VK_SUCCESS) {
            resolve_pipeline_ = VK_NULL_HANDLE;
            return shutdown(), false;
        }
    }

    // The HD pack's tables, written once. Host-visible so they can be
    // filled without a staging copy; device-local too where that exists.
    {
        const std::vector<uint32_t> placeholder(1, 0);
        const std::vector<uint32_t>& words = hd ? hd->gpu_words() : placeholder;
        hd_cols_ = hd ? hd->atlas_cols() : 1;
        hd_rows_ = hd ? hd->atlas_rows() : 1;
        hd_bg_table_ = hd ? hd->bg_table_at() : 0;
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
    if (!create_texture(hd)) return shutdown(), false;

    const uint32_t n = uint32_t(targets.size());
    const VkDescriptorPoolSize sizes[3] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * n},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, n},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, n},
    };
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = n;
    pool_info.poolSizeCount = 3;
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

        // The HD passes' per-pixel layer lists (GPU only; a placeholder for
        // the plain pass, which doesn't use them).
        buf_info.size = two_pass_ ? kLayersBytes : 4;
        if (CreateBuffer(device, &buf_info, nullptr, &s.layers) != VK_SUCCESS) return shutdown(), false;
        GetBufferMemoryRequirements(device, s.layers, &req);
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == UINT32_MAX) alloc.memoryTypeIndex = find_memory_type(req.memoryTypeBits, 0);
        if (AllocateMemory(device, &alloc, nullptr, &s.layers_memory) != VK_SUCCESS) return shutdown(), false;
        if (BindBufferMemory(device, s.layers, s.layers_memory, 0) != VK_SUCCESS) return shutdown(), false;

        VkDescriptorSetAllocateInfo set_alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        set_alloc.descriptorPool = pool_;
        set_alloc.descriptorSetCount = 1;
        set_alloc.pSetLayouts = &set_layout_;
        if (AllocateDescriptorSets(device, &set_alloc, &s.set) != VK_SUCCESS) return shutdown(), false;

        const VkDescriptorBufferInfo buffer_desc{s.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorImageInfo image_desc{VK_NULL_HANDLE, targets[i], VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorBufferInfo hd_desc{hd_buffer_, 0, VK_WHOLE_SIZE};
        const VkDescriptorImageInfo tex_desc{tex_sampler_, tex_view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorBufferInfo layers_desc{s.layers, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[5]{};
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
        writes[3] = writes[1];
        writes[3].dstBinding = 3;
        writes[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[3].pImageInfo = &tex_desc;
        writes[4] = writes[0];
        writes[4].dstBinding = 4;
        writes[4].pBufferInfo = &layers_desc;
        UpdateDescriptorSets(device, 5, writes, 0, nullptr);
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
        if (s.layers) DestroyBuffer(device, s.layers, nullptr);
        if (s.layers_memory) FreeMemory(device, s.layers_memory, nullptr);
    }
    slots_.clear();
    if (hd_buffer_) DestroyBuffer(device, hd_buffer_, nullptr);
    if (hd_memory_) FreeMemory(device, hd_memory_, nullptr);
    hd_buffer_ = VK_NULL_HANDLE;
    hd_memory_ = VK_NULL_HANDLE;
    if (tex_sampler_) DestroySampler(device, tex_sampler_, nullptr);
    if (tex_view_) DestroyImageView(device, tex_view_, nullptr);
    if (tex_image_) DestroyImage(device, tex_image_, nullptr);
    if (tex_memory_) FreeMemory(device, tex_memory_, nullptr);
    if (tex_staging_) DestroyBuffer(device, tex_staging_, nullptr);
    if (tex_staging_memory_) FreeMemory(device, tex_staging_memory_, nullptr);
    tex_sampler_ = VK_NULL_HANDLE;
    tex_view_ = VK_NULL_HANDLE;
    tex_image_ = VK_NULL_HANDLE;
    tex_memory_ = VK_NULL_HANDLE;
    tex_staging_ = VK_NULL_HANDLE;
    tex_staging_memory_ = VK_NULL_HANDLE;
    tex_uploaded_ = false;
    if (pool_) DestroyDescriptorPool(device, pool_, nullptr);   // frees the sets
    if (pipeline_) DestroyPipeline(device, pipeline_, nullptr);
    if (resolve_pipeline_) DestroyPipeline(device, resolve_pipeline_, nullptr);
    if (resolve_shader_) DestroyShaderModule(device, resolve_shader_, nullptr);
    resolve_pipeline_ = VK_NULL_HANDLE;
    resolve_shader_ = VK_NULL_HANDLE;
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

bool GpuCompose::create_texture(const HdPack* hd) {
    VkDevice device = dev_.device;
    static const std::vector<uint32_t> placeholder(1, 0);
    const std::vector<uint32_t>& pixels = hd ? hd->texture() : placeholder;
    tex_width_ = hd ? hd->texture_width() : 1;
    tex_height_ = hd ? hd->texture_height() : 1;
    tex_layers_ = hd ? hd->texture_layers() : 1;

    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {tex_width_, tex_height_, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = tex_layers_;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (CreateImage(device, &ii, nullptr, &tex_image_) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    GetImageMemoryRequirements(device, tex_image_, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX) alloc.memoryTypeIndex = find_memory_type(req.memoryTypeBits, 0);
    if (AllocateMemory(device, &alloc, nullptr, &tex_memory_) != VK_SUCCESS) return false;
    if (BindImageMemory(device, tex_image_, tex_memory_, 0) != VK_SUCCESS) return false;

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = tex_image_;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    vi.format = ii.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, tex_layers_};
    if (CreateImageView(device, &vi, nullptr, &tex_view_) != VK_SUCCESS) return false;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};   // texelFetch only: no filtering
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (CreateSampler(device, &si, nullptr, &tex_sampler_) != VK_SUCCESS) return false;

    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = VkDeviceSize(pixels.size()) * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (CreateBuffer(device, &bi, nullptr, &tex_staging_) != VK_SUCCESS) return false;
    GetBufferMemoryRequirements(device, tex_staging_, &req);
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = find_memory_type(
        req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX) return false;
    if (AllocateMemory(device, &alloc, nullptr, &tex_staging_memory_) != VK_SUCCESS) return false;
    if (BindBufferMemory(device, tex_staging_, tex_staging_memory_, 0) != VK_SUCCESS) return false;
    void* map = nullptr;
    if (MapMemory(device, tex_staging_memory_, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) return false;
    std::memcpy(map, pixels.data(), pixels.size() * 4);
    UnmapMemory(device, tex_staging_memory_);
    tex_uploaded_ = false;
    return true;
}

void GpuCompose::set_lut(const uint32_t* lut512) { lut_.assign(lut512, lut512 + kLutWords); }

void GpuCompose::record(VkCommandBuffer cmd, uint32_t slot, const FrameLog& log,
                        const HdFrame* hd_frame) {
    if (!ready() || slot >= slots_.size()) return;
    uint32_t* map = slots_[slot].map;
    auto put = [&](uint32_t at, const uint32_t* src, size_t words, size_t max_words) {
        words = std::min(words, max_words);
        std::memcpy(map + at, src, words * 4);
        last_upload_ += words * 4;
    };
    last_upload_ = 0;
    put(kLutAt, lut_.data(), kLutWords, kLutWords);
    // Line records go up only as far as their sprite count: the shaders
    // read no further, and most lines use 8 of the 64 slots or fewer.
    for (int y = 0; y < FrameLog::kLines && size_t(y + 1) * FrameLog::kLineWords <= log.lines.size(); ++y) {
        const uint32_t* line = log.line(y);
        put(kLinesAt + uint32_t(y) * FrameLog::kLineWords, line,
            size_t(FrameLog::kSpriteWords + 2 * FrameLog::sprite_count(line)), FrameLog::kLineWords);
    }
    put(kEventsAt, log.events.data(), log.events.size(), FrameLog::kMaxEvents);
    put(kPalettesAt, log.palettes.data(), log.palettes.size(),
        size_t(FrameLog::kLines) * FrameLog::kPaletteWords);
    put(kFallbackAt, log.fallback.data(), log.fallback.size(),
        size_t(FrameLog::kLines) * FrameLog::kFallbackWords);

    const bool refs = (hd_ || effects_) && hd_frame && !hd_frame->refs.empty();
    if (refs) {
        for (int y = 0; y < FrameLog::kLines && size_t(y + 1) * HdFrame::kLineRefs <= hd_frame->refs.size(); ++y) {
            put(kHdRefsAt + uint32_t(y) * HdFrame::kLineRefs, &hd_frame->refs[size_t(y) * HdFrame::kLineRefs],
                size_t(FrameLog::kTiles + FrameLog::sprite_count(log.line(y))), HdFrame::kLineRefs);
        }
        if (hd_) put(kHdBgAt, hd_frame->backgrounds.data(), HdFrame::kBgSlots, HdFrame::kBgSlots);
    }
    Sections sections{kLutAt, kLinesAt, kEventsAt, kPalettesAt, kFallbackAt, refs ? kHdRefsAt : kNone,
                      scale_, hd_cols_, hd_rows_, hd_bg_table_, {0, 0, 0, 0}, 0};
    if (refs) {
        for (int i = 0; i < 4; ++i) sections.bg_count[i] = hd_ ? std::min<uint32_t>(hd_frame->bg_count[size_t(i)], HdFrame::kBgPerLayer) : 0;
        sections.shadow = uint32_t(uint8_t(int8_t(hd_frame->shadow_x))) |
                          uint32_t(uint8_t(int8_t(hd_frame->shadow_y))) << 8 |
                          (hd_frame->shadow_strength & 0xFF) << 16;
    }
    if (!tex_uploaded_) {
        // The pack's texture goes up in the first frame's command buffer,
        // ahead of its dispatch.
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, tex_layers_};
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = tex_image_;
        b.subresourceRange = range;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &b);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, tex_layers_};
        copy.imageExtent = {tex_width_, tex_height_, 1};
        CmdCopyBufferToImage(cmd, tex_staging_, tex_image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &b);
        tex_uploaded_ = true;
    }
    CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &slots_[slot].set, 0, nullptr);
    CmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sections), &sections);
    CmdDispatch(cmd, FrameLog::kWidth / 8, FrameLog::kLines / 8, 1);   // one invocation per NES pixel
    if (two_pass_) {
        VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer = slots_[slot].layers;
        b.size = VK_WHOLE_SIZE;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                           nullptr, 1, &b, 0, nullptr);
        CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolve_pipeline_);
        // One invocation per NES pixel and output row.
        CmdDispatch(cmd, FrameLog::kWidth / 8, FrameLog::kLines * scale_ / 8, 1);
    }
}

}  // namespace nespire
