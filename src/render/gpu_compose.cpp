#include "render/gpu_compose.h"

#include <cstring>

namespace nespire {

namespace {

const uint32_t kComposeSpv[] = {
#include "compose.spv.inc"
};

}  // namespace

bool GpuCompose::load_functions() {
    auto load = [&](const char* name) -> PFN_vkVoidFunction {
        // Instance-level functions take the instance; the rest the device.
        if (!std::strcmp(name, "vkGetPhysicalDeviceMemoryProperties"))
            return dev_.get_instance_proc_addr(dev_.instance, name);
        return dev_.get_device_proc_addr(dev_.device, name);
    };
#define NESPIRE_VK_LOAD(fn)                                          \
    fn = reinterpret_cast<PFN_vk##fn>(load("vk" #fn));               \
    if (!fn) return false;
    NESPIRE_VK_FUNCS(NESPIRE_VK_LOAD)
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

bool GpuCompose::init(const VulkanDevice& dev, uint32_t slots) {
    dev_ = dev;
    if (!load_functions() || !create_pipeline()) {
        shutdown();
        return false;
    }
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, slots},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, slots}};
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = slots;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = sizes;
    if (CreateDescriptorPool(dev_.device, &pool_info, nullptr, &pool_) != VK_SUCCESS) {
        shutdown();
        return false;
    }
    slots_.resize(slots);
    for (Slot& s : slots_) {
        if (!create_slot(s)) {
            shutdown();
            return false;
        }
    }
    return true;
}

bool GpuCompose::create_pipeline() {
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 2;
    set_info.pBindings = bindings;
    if (CreateDescriptorSetLayout(dev_.device, &set_info, nullptr, &set_layout_) != VK_SUCCESS)
        return false;

    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &set_layout_;
    if (CreatePipelineLayout(dev_.device, &layout_info, nullptr, &pipeline_layout_) != VK_SUCCESS)
        return false;

    VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module_info.codeSize = sizeof(kComposeSpv);
    module_info.pCode = kComposeSpv;
    VkShaderModule module;
    if (CreateShaderModule(dev_.device, &module_info, nullptr, &module) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo pipe_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipe_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipe_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipe_info.stage.module = module;
    pipe_info.stage.pName = "main";
    pipe_info.layout = pipeline_layout_;
    const VkResult r =
        CreateComputePipelines(dev_.device, VK_NULL_HANDLE, 1, &pipe_info, nullptr, &pipeline_);
    DestroyShaderModule(dev_.device, module, nullptr);
    if (r != VK_SUCCESS) pipeline_ = VK_NULL_HANDLE;
    return r == VK_SUCCESS;
}

bool GpuCompose::create_slot(Slot& s) {
    VkBufferCreateInfo buf_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buf_info.size = kInputWords * 4;
    buf_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (CreateBuffer(dev_.device, &buf_info, nullptr, &s.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    GetBufferMemoryRequirements(dev_.device, s.buffer, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = find_memory_type(
        req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX) return false;
    if (AllocateMemory(dev_.device, &alloc, nullptr, &s.memory) != VK_SUCCESS) return false;
    if (BindBufferMemory(dev_.device, s.buffer, s.memory, 0) != VK_SUCCESS) return false;
    void* mapped = nullptr;
    if (MapMemory(dev_.device, s.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) return false;
    s.mapped = static_cast<uint32_t*>(mapped);

    VkDescriptorSetAllocateInfo set_alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    set_alloc.descriptorPool = pool_;
    set_alloc.descriptorSetCount = 1;
    set_alloc.pSetLayouts = &set_layout_;
    if (AllocateDescriptorSets(dev_.device, &set_alloc, &s.set) != VK_SUCCESS) return false;

    VkDescriptorBufferInfo buffer_desc{s.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = s.set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &buffer_desc;
    UpdateDescriptorSets(dev_.device, 1, &write, 0, nullptr);
    return true;
}

void GpuCompose::shutdown() {
    if (dev_.device) {
        for (Slot& s : slots_) {
            if (s.buffer) DestroyBuffer(dev_.device, s.buffer, nullptr);
            if (s.memory) FreeMemory(dev_.device, s.memory, nullptr);
        }
        if (pool_) DestroyDescriptorPool(dev_.device, pool_, nullptr);   // frees the sets
        if (pipeline_) DestroyPipeline(dev_.device, pipeline_, nullptr);
        if (pipeline_layout_) DestroyPipelineLayout(dev_.device, pipeline_layout_, nullptr);
        if (set_layout_) DestroyDescriptorSetLayout(dev_.device, set_layout_, nullptr);
    }
    slots_.clear();
    pool_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    pipeline_layout_ = VK_NULL_HANDLE;
    set_layout_ = VK_NULL_HANDLE;
    dev_ = VulkanDevice{};
}

void GpuCompose::upload(uint32_t slot, const FrameLog& log, const uint16_t* fallback,
                        const uint32_t lut[64]) {
    if (slot >= slots_.size()) return;
    uint32_t* dst = slots_[slot].mapped;
    std::memcpy(dst, lut, kLutWords * 4);
    std::memcpy(dst + kLogOffset, log.words.data(), log.words.size() * 4);
    uint32_t* fb = dst + kFallbackOffset;
    for (size_t i = 0; i < 256 * 240 / 2; ++i)
        fb[i] = uint32_t(fallback[2 * i]) | uint32_t(fallback[2 * i + 1]) << 16;
}

void GpuCompose::record(VkCommandBuffer cmd, uint32_t slot, VkImageView view) {
    if (slot >= slots_.size() || !pipeline_) return;
    Slot& s = slots_[slot];
    if (s.bound_view != view) {
        // Safe: the caller only records a slot whose last use has finished.
        VkDescriptorImageInfo image_desc{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = s.set;
        write.dstBinding = 1;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.pImageInfo = &image_desc;
        UpdateDescriptorSets(dev_.device, 1, &write, 0, nullptr);
        s.bound_view = view;
    }
    CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout_, 0, 1, &s.set, 0,
                          nullptr);
    CmdDispatch(cmd, 256 / 16, 240 / 16, 1);
}

}  // namespace nespire
