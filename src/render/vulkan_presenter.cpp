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
    NESPIRE_LOAD(dev, CmdCopyImageToBuffer)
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

bool VulkanPresenter::init(const retro_hw_render_interface_vulkan* vk, uint32_t scale,
                           const HdPack* hd) {
    if (!vk || vk->interface_version != RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION) return false;
    vk_ = vk;
    scale_ = scale < 1 ? 1 : scale;
    width_ = FrameLog::kWidth * scale_;
    height_ = FrameLog::kLines * scale_;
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
    std::vector<VkImageView> views;
    for (Frame& f : frames_) {
        if (!create_frame(f)) {
            shutdown();
            return false;
        }
        views.push_back(f.view);
    }
    // The compose pass is optional: without it the core falls back to the
    // reference PPU and present().
    GpuCompose::Device dev{vk_->instance, vk_->gpu, vk_->device, vk_->get_instance_proc_addr,
                           vk_->get_device_proc_addr};
    if (!compose_.init(dev, views, scale_, hd)) compose_.shutdown();
    stats_ = CheckStats{};
    return true;
}

bool VulkanPresenter::create_readback(Frame& f) {
    VkDevice device = vk_->device;
    VkBufferCreateInfo buf_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buf_info.size = VkDeviceSize(width_) * height_ * 4;
    buf_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (CreateBuffer(device, &buf_info, nullptr, &f.readback) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    GetBufferMemoryRequirements(device, f.readback, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    const VkMemoryPropertyFlags visible =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    alloc.memoryTypeIndex = find_memory_type(req.memoryTypeBits, visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (alloc.memoryTypeIndex == UINT32_MAX) alloc.memoryTypeIndex = find_memory_type(req.memoryTypeBits, visible);
    if (alloc.memoryTypeIndex == UINT32_MAX) return false;
    if (AllocateMemory(device, &alloc, nullptr, &f.readback_memory) != VK_SUCCESS) return false;
    if (BindBufferMemory(device, f.readback, f.readback_memory, 0) != VK_SUCCESS) return false;
    void* map = nullptr;
    if (MapMemory(device, f.readback_memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) return false;
    f.readback_map = static_cast<const uint32_t*>(map);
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
    if (f.readback) DestroyBuffer(device, f.readback, nullptr);
    if (f.readback_memory) FreeMemory(device, f.readback_memory, nullptr);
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

namespace {

// Stages and accesses the frontend uses the image with between our frames:
// RetroArch samples it, Arcadia 20XX copies it.
constexpr VkPipelineStageFlags kFrontendStages =
    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
constexpr VkAccessFlags kFrontendAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

}  // namespace

// Waits for this sync index's last frame, finishes its GPU check, and
// starts recording. Null if the frontend gave an index we have no image for.
VulkanPresenter::Frame* VulkanPresenter::begin_frame() {
    if (!vk_) return nullptr;
    vk_->wait_sync_index(vk_->handle);
    const uint32_t index = vk_->get_sync_index(vk_->handle);
    if (index >= frames_.size()) return nullptr;
    Frame& f = frames_[index];
    finish_check(f);
    ResetCommandPool(vk_->device, f.pool, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    BeginCommandBuffer(f.cmd, &begin);
    ++frame_count_;
    return &f;
}

void VulkanPresenter::end_frame(Frame& f) {
    EndCommandBuffer(f.cmd);
    f.initialized = true;
    vk_->set_image(vk_->handle, &f.retro_image, 0, nullptr, VK_QUEUE_FAMILY_IGNORED);
    vk_->set_command_buffers(vk_->handle, 1, &f.cmd);
}

// The GPU has finished this slot's last frame (wait_sync_index), so its
// readback holds what the compose pass drew.
void VulkanPresenter::finish_check(Frame& f) {
    if (!f.check_pending) return;
    f.check_pending = false;
    ++stats_.frames;
    const size_t n = size_t(width_) * height_;
    uint32_t pixels = 0;
    size_t first = 0;
    for (size_t i = 0; i < n; ++i) {
        if (f.readback_map[i] == f.expected[i]) continue;
        if (!pixels++) first = i;
    }
    if (!pixels) return;
    ++stats_.mismatched;
    stats_.frame = f.check_frame;
    stats_.x = uint32_t(first % width_);
    stats_.y = uint32_t(first / width_);
    stats_.got = f.readback_map[first];
    stats_.want = f.expected[first];
    stats_.pixels = pixels;
}

void VulkanPresenter::present(const uint32_t* rgba) {
    Frame* fp = begin_frame();
    if (!fp) return;
    Frame& f = *fp;
    if (scale_ == 1) {
        std::memcpy(f.staging_map, rgba, size_t(width_) * height_ * 4);
    } else {
        // The reference PPU draws 256x240; repeat each pixel to fill the
        // larger image an HD pack needs.
        auto* dst = static_cast<uint32_t*>(f.staging_map);
        for (uint32_t y = 0; y < height_; ++y) {
            const uint32_t* src = rgba + size_t(y / scale_) * FrameLog::kWidth;
            uint32_t* row = dst + size_t(y) * width_;
            for (uint32_t x = 0; x < width_; ++x) row[x] = src[x / scale_];
        }
    }

    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_dst.srcAccessMask = 0;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_dst.oldLayout = f.initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                     : VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = f.image;
    to_dst.subresourceRange = range;
    CmdPipelineBarrier(f.cmd, kFrontendStages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &to_dst);

    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width_, height_, 1};
    CmdCopyBufferToImage(f.cmd, f.staging, f.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

    VkImageMemoryBarrier to_read = to_dst;
    to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_read.dstAccessMask = kFrontendAccess;
    to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    CmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, kFrontendStages, 0, 0, nullptr, 0,
                       nullptr, 1, &to_read);
    end_frame(f);
}

void VulkanPresenter::present_log(const FrameLog& log, const uint32_t* expected,
                                  const std::vector<uint32_t>* hd_refs) {
    if (!compose_.ready()) return;
    Frame* fp = begin_frame();
    if (!fp) return;
    Frame& f = *fp;
    if (expected && !f.readback && !create_readback(f)) expected = nullptr;

    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.oldLayout = f.initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = f.image;
    b.subresourceRange = range;
    CmdPipelineBarrier(f.cmd, kFrontendStages, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &b);

    compose_.record(f.cmd, uint32_t(&f - frames_.data()), log, hd_refs);

    VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (expected) {
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        CmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {width_, height_, 1};
        CmdCopyImageToBuffer(f.cmd, f.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.readback, 1, &copy);
        VkBufferMemoryBarrier hb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hb.buffer = f.readback;
        hb.size = VK_WHOLE_SIZE;
        CmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                           &hb, 0, nullptr);
        f.expected.assign(expected, expected + size_t(width_) * height_);
        f.check_pending = true;
        f.check_frame = frame_count_;
        src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        b.srcAccessMask = 0;   // the copy only read it
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    b.dstAccessMask = kFrontendAccess;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    CmdPipelineBarrier(f.cmd, src_stage, kFrontendStages, 0, 0, nullptr, 0, nullptr, 1, &b);
    end_frame(f);
}

}  // namespace nespire
