// GPU renderer vs reference PPU.
//
//   gpu_compare <rom.nes> [--frames N] [--buttons HEX@FRAME ...] [--ppm out.ppm]
//
// Runs the ROM and, for every frame, draws it twice from the frame log:
// once with the compose shader on the GPU and once with the same algorithm
// in C++ here (so a mismatch says whether the log or the shader is wrong).
// Both are compared pixel for pixel with the reference PPU. Irregular lines
// are drawn from the reference pixels by design, so the report also counts
// how many lines were really composed from the log.
//
// Creates its own Vulkan 1.1 device through libvulkan.so.1 (loaded at run
// time). Exit status 0 if every frame matched, 1 if not, 2 on setup errors.
#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/cartridge.h"
#include "core/console.h"
#include "core/palette.h"
#include "render/gpu_compose.h"

using namespace nespire;

namespace {

// The compose algorithm from compose.comp, on the CPU. Returns the colour
// index of every pixel, or -1 for pixels of irregular lines.
void compose_cpu(const FrameLog& log, std::vector<int>& out) {
    out.assign(256 * 240, -1);
    for (int y = 0; y < 240; ++y) {
        const uint32_t* line = log.line(y);
        const uint32_t header = line[FrameLog::kWordHeader];
        if ((header >> 16) & FrameLog::kFlagIrregular) continue;
        const uint32_t mask = header & 0xFF, fine_x = (header >> 8) & 7, count = header >> 24;
        for (int x = 0; x < 256; ++x) {
            uint32_t bg = 0, bg_pal = 0;
            if ((mask & 0x08) && (x >= 8 || (mask & 0x02))) {
                const uint32_t q = uint32_t(x) + fine_x;
                const uint32_t t = line[FrameLog::kWordTiles + q / 8];
                const uint32_t bit = 7 - (q & 7);
                bg = (((t >> (8 + bit)) & 1) << 1) | ((t >> bit) & 1);
                bg_pal = (t >> 16) & 3;
            }
            uint32_t sp = 0, sp_pal = 0;
            bool behind = false;
            if ((mask & 0x10) && (x >= 8 || (mask & 0x04))) {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t s = line[FrameLog::kWordSprites + i];
                    const int off = x - int(s & 0xFF);
                    if (off < 0 || off > 7) continue;
                    const uint32_t bit = 7 - uint32_t(off);
                    const uint32_t p = (((s >> (24 + bit)) & 1) << 1) | ((s >> (16 + bit)) & 1);
                    if (!p) continue;
                    sp = p;
                    sp_pal = (s >> 8) & 3;
                    behind = (s >> 13) & 1;
                    break;
                }
            }
            uint32_t addr = 0;
            if (sp && (!bg || !behind)) addr = 16 | (sp_pal << 2) | sp;
            else if (bg) addr = (bg_pal << 2) | bg;
            uint32_t c = (line[FrameLog::kWordPalette + addr / 4] >> (8 * (addr & 3))) & 0x3F;
            if (mask & 0x01) c &= 0x30;
            out[size_t(y) * 256 + size_t(x)] = int(c);
        }
    }
}

// Minimal headless Vulkan: instance, device, one queue, an RGBA8 storage
// image and a readback buffer.
struct Gpu {
    void* lib = nullptr;
    VulkanDevice dev;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkBuffer readback = VK_NULL_HANDLE;
    VkDeviceMemory readback_memory = VK_NULL_HANDLE;
    void* readback_map = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::string name;

#define G(fn) PFN_vk##fn fn = nullptr;
    G(CreateInstance) G(EnumeratePhysicalDevices) G(GetPhysicalDeviceProperties)
    G(GetPhysicalDeviceQueueFamilyProperties) G(GetPhysicalDeviceMemoryProperties)
    G(CreateDevice) G(GetDeviceQueue) G(CreateImage) G(GetImageMemoryRequirements)
    G(AllocateMemory) G(BindImageMemory) G(CreateImageView) G(CreateBuffer)
    G(GetBufferMemoryRequirements) G(BindBufferMemory) G(MapMemory) G(CreateCommandPool)
    G(AllocateCommandBuffers) G(CreateFence) G(BeginCommandBuffer) G(EndCommandBuffer)
    G(CmdPipelineBarrier) G(CmdCopyImageToBuffer) G(QueueSubmit) G(WaitForFences)
    G(ResetFences) G(ResetCommandBuffer)
#undef G

    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags flags) {
        VkPhysicalDeviceMemoryProperties props;
        GetPhysicalDeviceMemoryProperties(dev.gpu, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        return UINT32_MAX;
    }

    bool init() {
        lib = dlopen("libvulkan.so.1", RTLD_NOW);
        if (!lib) return false;
        dev.get_instance_proc_addr =
            reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
        if (!dev.get_instance_proc_addr) return false;
        auto global = [&](const char* n) { return dev.get_instance_proc_addr(VK_NULL_HANDLE, n); };
        CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(global("vkCreateInstance"));

        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "nespire gpu_compare";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        if (CreateInstance(&ici, nullptr, &dev.instance) != VK_SUCCESS) return false;
        auto inst = [&](const char* n) { return dev.get_instance_proc_addr(dev.instance, n); };
#define L(fn) fn = reinterpret_cast<PFN_vk##fn>(inst("vk" #fn));
        L(EnumeratePhysicalDevices) L(GetPhysicalDeviceProperties)
        L(GetPhysicalDeviceQueueFamilyProperties) L(GetPhysicalDeviceMemoryProperties)
        L(CreateDevice) L(GetDeviceQueue)
#undef L
        dev.get_device_proc_addr =
            reinterpret_cast<PFN_vkGetDeviceProcAddr>(inst("vkGetDeviceProcAddr"));

        uint32_t count = 0;
        EnumeratePhysicalDevices(dev.instance, &count, nullptr);
        std::vector<VkPhysicalDevice> gpus(count);
        EnumeratePhysicalDevices(dev.instance, &count, gpus.data());
        // Prefer real hardware over software rasterisers.
        for (VkPhysicalDevice g : gpus) {
            VkPhysicalDeviceProperties p;
            GetPhysicalDeviceProperties(g, &p);
            if (!dev.gpu || p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
                if (dev.gpu && p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
                dev.gpu = g;
                name = p.deviceName;
                if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) break;
            }
        }
        if (!dev.gpu) return false;

        uint32_t nfam = 0;
        GetPhysicalDeviceQueueFamilyProperties(dev.gpu, &nfam, nullptr);
        std::vector<VkQueueFamilyProperties> fams(nfam);
        GetPhysicalDeviceQueueFamilyProperties(dev.gpu, &nfam, fams.data());
        family = UINT32_MAX;
        for (uint32_t i = 0; i < nfam; ++i)
            if (fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { family = i; break; }
        if (family == UINT32_MAX) return false;

        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        if (CreateDevice(dev.gpu, &dci, nullptr, &dev.device) != VK_SUCCESS) return false;
        GetDeviceQueue(dev.device, family, 0, &queue);

        auto d = [&](const char* n) { return dev.get_device_proc_addr(dev.device, n); };
#define L(fn) fn = reinterpret_cast<PFN_vk##fn>(d("vk" #fn));
        L(CreateImage) L(GetImageMemoryRequirements) L(AllocateMemory) L(BindImageMemory)
        L(CreateImageView) L(CreateBuffer) L(GetBufferMemoryRequirements) L(BindBufferMemory)
        L(MapMemory) L(CreateCommandPool) L(AllocateCommandBuffers) L(CreateFence)
        L(BeginCommandBuffer) L(EndCommandBuffer) L(CmdPipelineBarrier) L(CmdCopyImageToBuffer)
        L(QueueSubmit) L(WaitForFences) L(ResetFences) L(ResetCommandBuffer)
#undef L

        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {256, 240, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (CreateImage(dev.device, &ii, nullptr, &image) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        GetImageMemoryRequirements(dev.device, image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (AllocateMemory(dev.device, &ai, nullptr, &image_memory) != VK_SUCCESS) return false;
        BindImageMemory(dev.device, image, image_memory, 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (CreateImageView(dev.device, &vi, nullptr, &view) != VK_SUCCESS) return false;

        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = 256 * 240 * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (CreateBuffer(dev.device, &bi, nullptr, &readback) != VK_SUCCESS) return false;
        GetBufferMemoryRequirements(dev.device, readback, &req);
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (AllocateMemory(dev.device, &ai, nullptr, &readback_memory) != VK_SUCCESS) return false;
        BindBufferMemory(dev.device, readback, readback_memory, 0);
        MapMemory(dev.device, readback_memory, 0, VK_WHOLE_SIZE, 0, &readback_map);

        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = family;
        if (CreateCommandPool(dev.device, &pi, nullptr, &pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ci.commandPool = pool;
        ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ci.commandBufferCount = 1;
        if (AllocateCommandBuffers(dev.device, &ci, &cmd) != VK_SUCCESS) return false;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        return CreateFence(dev.device, &fi, nullptr, &fence) == VK_SUCCESS;
    }

    // Composes slot 0 into the image and reads it back.
    const uint32_t* draw(GpuCompose& compose, bool first) {
        ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        BeginCommandBuffer(cmd, &bi);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = first ? 0 : VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &b);
        compose.record(cmd, 0, view);
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {256, 240, 1};
        CmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        EndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        ResetFences(dev.device, 1, &fence);
        QueueSubmit(queue, 1, &si, fence);
        WaitForFences(dev.device, 1, &fence, VK_TRUE, UINT64_MAX);
        return static_cast<const uint32_t*>(readback_map);
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <rom.nes> [--frames N] [--buttons HEX@FRAME] [--ppm out.ppm]\n",
                     argv[0]);
        return 2;
    }
    long frames = 600;
    const char* ppm = nullptr;
    struct Press { long frame; uint8_t buttons; };
    std::vector<Press> presses;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--frames")) frames = std::atol(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--ppm")) ppm = argv[i + 1];
        else if (!std::strcmp(argv[i], "--buttons")) {
            unsigned b = 0;
            long at = 0;
            if (std::sscanf(argv[i + 1], "%x@%ld", &b, &at) == 2) presses.push_back({at, uint8_t(b)});
        }
    }

    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<uint8_t> image((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
    Cartridge cart;
    std::string error;
    Console nes;
    if (image.empty() || !load_cartridge(image.data(), image.size(), cart, error) ||
        !nes.load(cart, error)) {
        std::fprintf(stderr, "%s: cannot load: %s\n", argv[1], error.c_str());
        return 2;
    }

    Gpu gpu;
    if (!gpu.init()) {
        std::fprintf(stderr, "no usable Vulkan device\n");
        return 2;
    }
    GpuCompose compose;
    if (!compose.init(gpu.dev, 1)) {
        std::fprintf(stderr, "compose pipeline failed\n");
        return 2;
    }

    uint32_t lut[64];
    const auto& pal = ntsc_palette();
    for (int i = 0; i < 64; ++i)
        lut[i] = 0xFF000000u | uint32_t(pal[i].b) << 16 | uint32_t(pal[i].g) << 8 | pal[i].r;

    long log_bad = 0, gpu_bad = 0, bad_frames = 0, regular_lines = 0;
    std::vector<int> cpu;
    const uint32_t* out = nullptr;
    for (long f = 0; f < frames; ++f) {
        for (const Press& p : presses)
            if (p.frame == f) nes.set_buttons(0, p.buttons);
        nes.run_frame();
        const FrameLog& log = nes.ppu().frame_log();
        const uint16_t* ref = nes.ppu().framebuffer();

        compose_cpu(log, cpu);
        compose.upload(0, log, ref, lut);
        out = gpu.draw(compose, f == 0);

        long frame_bad = 0;
        for (int i = 0; i < 256 * 240; ++i) {
            const int want = ref[i] & 0x3F;
            if (cpu[i] >= 0 && cpu[i] != want) {
                if (log_bad == 0)
                    std::printf("first log mismatch: frame %ld x %d y %d: log %d, reference %d\n",
                                f, i % 256, i / 256, cpu[i], want);
                ++log_bad;
            }
            if (out[i] != lut[want]) {
                if (gpu_bad == 0)
                    std::printf("first GPU mismatch: frame %ld x %d y %d: %08x, reference %08x\n",
                                f, i % 256, i / 256, out[i], lut[want]);
                ++gpu_bad;
                ++frame_bad;
            }
        }
        if (frame_bad) ++bad_frames;
        for (int y = 0; y < 240; ++y)
            if (!((log.line(y)[FrameLog::kWordHeader] >> 16) & FrameLog::kFlagIrregular))
                ++regular_lines;
    }

    if (ppm && out) {
        if (std::FILE* fp = std::fopen(ppm, "wb")) {
            std::fprintf(fp, "P6\n256 240\n255\n");
            for (int i = 0; i < 256 * 240; ++i) {
                const uint8_t px[3] = {uint8_t(out[i]), uint8_t(out[i] >> 8), uint8_t(out[i] >> 16)};
                std::fwrite(px, 1, 3, fp);
            }
            std::fclose(fp);
        }
    }

    std::printf("%s on %s: %ld frames, %.1f%% of lines composed from the log, "
                "%ld log mismatches, %ld GPU mismatches in %ld frames\n",
                argv[1], gpu.name.c_str(), frames, 100.0 * regular_lines / (frames * 240.0), log_bad,
                gpu_bad, bad_frames);
    return (log_bad || gpu_bad) ? 1 : 0;
}
