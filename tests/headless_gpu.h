// A headless Vulkan device with one output image, for the tests that run
// the GPU compose pass without a frontend (gpu_compare, hd_pack_test).
// Loads libvulkan at run time and asks for Vulkan 1.1, as Arcadia does.
#pragma once

#include <dlfcn.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "core/frame_log.h"
#include "hd/hd_pack.h"
#include "render/gpu_compose.h"

namespace nespire {

struct Gpu {
    void* lib = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    std::string name;

    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    const uint8_t* readback_map = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    GpuCompose compose;
    uint32_t width = FrameLog::kWidth, height = FrameLog::kLines;
    bool readback_on = true;   // false: compose only, for timing
    double total_ms = 0;
    long frames = 0;

#define GPU_FUNCS(X)                                                                        \
    X(CreateInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties)          \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties)        \
    X(CreateDevice) X(DestroyInstance)
#define DEV_FUNCS(X)                                                                        \
    X(GetDeviceQueue) X(DestroyDevice) X(CreateImage) X(DestroyImage)                     \
    X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory)      \
    X(CreateImageView) X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer)               \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) X(CreateCommandPool)  \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer)                 \
    X(EndCommandBuffer) X(ResetCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyImageToBuffer) \
    X(QueueSubmit) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences)         \
    X(DeviceWaitIdle)
#define MEMBER(fn) PFN_vk##fn fn = nullptr;
    GPU_FUNCS(MEMBER)
    DEV_FUNCS(MEMBER)
#undef MEMBER

    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
        VkPhysicalDeviceMemoryProperties props;
        GetPhysicalDeviceMemoryProperties(phys, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
        return UINT32_MAX;
    }

    // `scale` and `hd` as for GpuCompose::init. `lut` (512 RGBA words) is
    // what pixel values become; null gives the identity, R = value bits
    // 0-7 and G = bit 8, so a readback compares values, not colours.
    bool init(const char* want, uint32_t scale = 1, const HdPack* hd = nullptr,
              const uint32_t* lut = nullptr, bool effects = false) {
        width = FrameLog::kWidth * scale;
        height = FrameLog::kLines * scale;
        lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return fail("cannot load libvulkan");
        gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
        if (!gipa) return fail("no vkGetInstanceProcAddr");
        CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));

        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "nespire gpu_compare";
        app.apiVersion = VK_API_VERSION_1_1;   // what Arcadia gives the core
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        if (CreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return fail("vkCreateInstance failed");
#define LOAD_I(fn) fn = reinterpret_cast<PFN_vk##fn>(gipa(instance, "vk" #fn));
        GPU_FUNCS(LOAD_I)
#undef LOAD_I
        gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(instance, "vkGetDeviceProcAddr"));

        uint32_t n = 0;
        EnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> devs(n);
        EnumeratePhysicalDevices(instance, &n, devs.data());
        for (VkPhysicalDevice d : devs) {
            VkPhysicalDeviceProperties p;
            GetPhysicalDeviceProperties(d, &p);
            if (want && !std::strstr(p.deviceName, want)) continue;
            phys = d;
            name = p.deviceName;
            break;
        }
        if (!phys) return fail("no matching Vulkan device");

        uint32_t qn = 0;
        GetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        GetPhysicalDeviceQueueFamilyProperties(phys, &qn, qf.data());
        family = UINT32_MAX;
        for (uint32_t i = 0; i < qn; ++i)
            if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                family = i;
                break;
            }
        if (family == UINT32_MAX) return fail("no compute queue");
        const float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (CreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) return fail("vkCreateDevice failed");
#define LOAD_D(fn) fn = reinterpret_cast<PFN_vk##fn>(gdpa(device, "vk" #fn));
        DEV_FUNCS(LOAD_D)
#undef LOAD_D
        GetDeviceQueue(device, family, 0, &queue);

        // The same image the presenter makes, minus the usages only the
        // frontend needs.
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {width, height, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (CreateImage(device, &ii, nullptr, &image) != VK_SUCCESS) return fail("vkCreateImage failed");
        VkMemoryRequirements req;
        GetImageMemoryRequirements(device, image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0);
        if (AllocateMemory(device, &ai, nullptr, &image_memory) != VK_SUCCESS) return fail("image memory");
        BindImageMemory(device, image, image_memory, 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (CreateImageView(device, &vi, nullptr, &view) != VK_SUCCESS) return fail("image view");

        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = VkDeviceSize(width) * height * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (CreateBuffer(device, &bi, nullptr, &readback) != VK_SUCCESS) return fail("readback buffer");
        GetBufferMemoryRequirements(device, readback, &req);
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX)
            ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (AllocateMemory(device, &ai, nullptr, &readback_memory) != VK_SUCCESS) return fail("readback memory");
        BindBufferMemory(device, readback, readback_memory, 0);
        void* map = nullptr;
        MapMemory(device, readback_memory, 0, VK_WHOLE_SIZE, 0, &map);
        readback_map = static_cast<const uint8_t*>(map);

        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = family;
        CreateCommandPool(device, &pi, nullptr, &pool);
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.commandPool = pool;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        AllocateCommandBuffers(device, &ca, &cmd);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        CreateFence(device, &fi, nullptr, &fence);

        GpuCompose::Device cd{instance, phys, device, gipa, gdpa};
        if (!compose.init(cd, {view}, scale, hd, effects)) return fail("GpuCompose::init failed");
        uint32_t identity[512];
        for (uint32_t i = 0; i < 512; ++i) identity[i] = 0xFF000000u | i;
        compose.set_lut(lut ? lut : identity);
        return true;
    }

    bool fail(const char* what) {
        std::fprintf(stderr, "vulkan: %s\n", what);
        return false;
    }

    // Draws `log` and returns the image read back: width x height RGBA8.
    const uint8_t* draw_rgba(const FrameLog& log, const HdFrame* hd = nullptr) {
        const auto t0 = std::chrono::steady_clock::now();
        ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        BeginCommandBuffer(cmd, &begin);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
        compose.record(cmd, 0, log, hd);
        if (readback_on) {
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {width, height, 1};
        CmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        VkBufferMemoryBarrier hb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hb.buffer = readback;
        hb.size = VK_WHOLE_SIZE;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb,
                           0, nullptr);
        }
        EndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        ResetFences(device, 1, &fence);
        QueueSubmit(queue, 1, &si, fence);
        WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        total_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++frames;
        return readback_map;
    }

    // Draws `log` at scale 1 with the identity lookup and reads the 9-bit
    // values back into `out`.
    void draw(const FrameLog& log, uint16_t* out) {
        const uint8_t* px = draw_rgba(log);
        for (uint32_t i = 0; i < width * height; ++i) out[i] = uint16_t(px[i * 4] | (px[i * 4 + 1] << 8));
    }

    void shutdown() {
        if (!device) return;
        DeviceWaitIdle(device);
        compose.shutdown();
        DestroyFence(device, fence, nullptr);
        DestroyCommandPool(device, pool, nullptr);
        DestroyBuffer(device, readback, nullptr);
        FreeMemory(device, readback_memory, nullptr);
        DestroyImageView(device, view, nullptr);
        DestroyImage(device, image, nullptr);
        FreeMemory(device, image_memory, nullptr);
        DestroyDevice(device, nullptr);
        DestroyInstance(instance, nullptr);
        device = VK_NULL_HANDLE;
    }
};

}  // namespace nespire
