#include "render/vulkan_presenter.h"

#include <cstring>

namespace nespire {

bool VulkanPresenter::load_functions() {
    auto inst = [&](const char* name) {
        return vk_->get_instance_proc_addr(vk_->instance, name);
    };
    auto dev = [&](const char* name) {
        return vk_->get_device_proc_addr(vk_->device, name);
    };
#define NESPIRE_LOAD(loader, fn)                                        \
    fn = reinterpret_cast<PFN_vk##fn>(loader("vk" #fn));                \
    if (!fn) return false;

    NESPIRE_LOAD(inst, GetPhysicalDeviceMemoryProperties)
    NESPIRE_LOAD(dev, CreateImage)
    NESPIRE_LOAD(dev, DestroyImage)
    NESPIRE_LOAD(dev, GetImageMemoryRequirements)
    NESPIRE_LOAD(dev, AllocateMemory)
    NESPIRE_LOAD(dev, FreeMemory)
    NESPIRE_LOAD(dev, BindImageMemory)
    NESPIRE_LOAD(dev, CreateImageView)
    NESPIRE_LOAD(dev, DestroyImageView)
    NESPIRE_LOAD(dev, CreateCommandPool)
    NESPIRE_LOAD(dev, DestroyCommandPool)
    NESPIRE_LOAD(dev, ResetCommandPool)
    NESPIRE_LOAD(dev, AllocateCommandBuffers)
    NESPIRE_LOAD(dev, BeginCommandBuffer)
    NESPIRE_LOAD(dev, EndCommandBuffer)
    NESPIRE_LOAD(dev, CmdPipelineBarrier)
    NESPIRE_LOAD(dev, CreateBuffer)
    NESPIRE_LOAD(dev, DestroyBuffer)
    NESPIRE_LOAD(dev, GetBufferMemoryRequirements)
    NESPIRE_LOAD(dev, BindBufferMemory)
    NESPIRE_LOAD(dev, MapMemory)
    NESPIRE_LOAD(dev, CmdCopyBufferToImage)
#undef NESPIRE_LOAD
    return true;
}

uint32_t VulkanPresenter::find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties props;
    GetPhysicalDeviceMemoryProperties(vk_->gpu, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    }
    return UINT32_MAX;
}

bool VulkanPresenter::init(const retro_hw_render_interface_vulkan* vk, uint32_t width,
                           uint32_t height) {
    if (!vk || vk->interface_version != RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION) return false;
    vk_ = vk;
    width_ = width;
    height_ = height;
    if (!load_functions()) {
        vk_ = nullptr;
        return false;
    }

    // One image per frontend sync index, so we never touch an image the
    // frontend may still be reading.
    const uint32_t mask = vk_->get_sync_index_mask(vk_->handle);
    uint32_t count = 0;
    for (uint32_t i = 0; i < 32; ++i)
        if (mask & (1u << i)) count = i + 1;
    frames_.resize(count);
    for (Frame& f : frames_) {
        if (!create_frame(f)) {
            shutdown();
            return false;
        }
    }

    // The GPU renderer. Without it frames are drawn by the reference PPU
    // and uploaded.
    VulkanDevice dev;
    dev.get_instance_proc_addr = vk_->get_instance_proc_addr;
    dev.get_device_proc_addr = vk_->get_device_proc_addr;
    dev.instance = vk_->instance;
    dev.gpu = vk_->gpu;
    dev.device = vk_->device;
    compose_.init(dev, uint32_t(frames_.size()));
    return true;
}

bool VulkanPresenter::create_frame(Frame& f) {
    VkDevice device = vk_->device;

    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    image_info.extent = {width_, height_, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    // SAMPLED: RetroArch samples the image. TRANSFER_SRC: Arcadia 20XX copies
    // it out (to GL by interop, or to a readback buffer).
    image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (CreateImage(device, &image_info, nullptr, &f.image) != VK_SUCCESS) return false;

    VkMemoryRequirements req;
    GetImageMemoryRequirements(device, f.image, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX) return false;
    if (AllocateMemory(device, &alloc, nullptr, &f.memory) != VK_SUCCESS) return false;
    if (BindImageMemory(device, f.image, f.memory, 0) != VK_SUCCESS) return false;

    VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = f.image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = image_info.format;
    view_info.components = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                            VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (CreateImageView(device, &view_info, nullptr, &f.view) != VK_SUCCESS) return false;

    f.retro_image.image_view = f.view;
    f.retro_image.image_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    f.retro_image.create_info = view_info;

    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.queueFamilyIndex = vk_->queue_index;
    if (CreateCommandPool(device, &pool_info, nullptr, &f.pool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cmd_info.commandPool = f.pool;
    cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd_info.commandBufferCount = 1;
    if (AllocateCommandBuffers(device, &cmd_info, &f.cmd) != VK_SUCCESS) return false;

    // Host-visible staging buffer the CPU frame is copied into, mapped for good.
    VkBufferCreateInfo buf_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buf_info.size = VkDeviceSize(width_) * height_ * 4;
    buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (CreateBuffer(device, &buf_info, nullptr, &f.staging) != VK_SUCCESS) return false;
    GetBufferMemoryRequirements(device, f.staging, &req);
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = find_memory_type(
        req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX) return false;
    if (AllocateMemory(device, &alloc, nullptr, &f.staging_memory) != VK_SUCCESS) return false;
    if (BindBufferMemory(device, f.staging, f.staging_memory, 0) != VK_SUCCESS) return false;
    return MapMemory(device, f.staging_memory, 0, VK_WHOLE_SIZE, 0, &f.staging_map) == VK_SUCCESS;
}

void VulkanPresenter::destroy_frame(Frame& f) {
    VkDevice device = vk_->device;
    if (f.pool) DestroyCommandPool(device, f.pool, nullptr);  // frees f.cmd too
    if (f.staging) DestroyBuffer(device, f.staging, nullptr);
    if (f.staging_memory) FreeMemory(device, f.staging_memory, nullptr);   // unmaps too
    if (f.view) DestroyImageView(device, f.view, nullptr);
    if (f.image) DestroyImage(device, f.image, nullptr);
    if (f.memory) FreeMemory(device, f.memory, nullptr);
    f = Frame{};
}

void VulkanPresenter::shutdown() {
    if (!vk_) return;
    compose_.shutdown();
    for (Frame& f : frames_) destroy_frame(f);
    frames_.clear();
    vk_ = nullptr;
}

void VulkanPresenter::present(const FrameLog& log, const uint16_t* pixels,
                              const uint32_t lut[64]) {
    if (!vk_) return;
    vk_->wait_sync_index(vk_->handle);
    const uint32_t index = vk_->get_sync_index(vk_->handle);
    if (index >= frames_.size()) return;
    Frame& f = frames_[index];
    const bool gpu = compose_.ready();
    if (gpu) {
        compose_.upload(index, log, pixels, lut);
    } else {
        auto* dst = static_cast<uint32_t*>(f.staging_map);
        for (size_t i = 0; i < size_t(width_) * height_; ++i) dst[i] = lut[pixels[i] & 0x3F];
    }

    ResetCommandPool(vk_->device, f.pool, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    BeginCommandBuffer(f.cmd, &begin);

    // The frontend reads the image in SHADER_READ_ONLY layout: RetroArch
    // samples it, Arcadia copies it out with a transfer.
    const VkPipelineStageFlags reader_stages =
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkAccessFlags reader_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    const VkPipelineStageFlags write_stage =
        gpu ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkAccessFlags write_access = gpu ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    const VkImageLayout write_layout =
        gpu ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

    VkImageMemoryBarrier to_write{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_write.srcAccessMask = f.initialized ? reader_access : 0;
    to_write.dstAccessMask = write_access;
    to_write.oldLayout = f.initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                       : VK_IMAGE_LAYOUT_UNDEFINED;
    to_write.newLayout = write_layout;
    to_write.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_write.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_write.image = f.image;
    to_write.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    CmdPipelineBarrier(f.cmd, reader_stages, write_stage, 0, 0, nullptr, 0, nullptr, 1, &to_write);

    if (gpu) {
        compose_.record(f.cmd, index, f.view);
    } else {
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {width_, height_, 1};
        CmdCopyBufferToImage(f.cmd, f.staging, f.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                             &copy);
    }

    VkImageMemoryBarrier to_read = to_write;
    to_read.srcAccessMask = write_access;
    to_read.dstAccessMask = reader_access;
    to_read.oldLayout = write_layout;
    to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    CmdPipelineBarrier(f.cmd, write_stage, reader_stages, 0, 0, nullptr, 0, nullptr, 1, &to_read);
    EndCommandBuffer(f.cmd);
    f.initialized = true;

    vk_->set_image(vk_->handle, &f.retro_image, 0, nullptr, VK_QUEUE_FAMILY_IGNORED);
    vk_->set_command_buffers(vk_->handle, 1, &f.cmd);
}

}  // namespace nespire
