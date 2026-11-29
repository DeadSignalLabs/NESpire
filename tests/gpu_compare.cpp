// Checks that the frame log draws exactly what the reference PPU draws.
//
//   gpu_compare [options] <rom.nes | --dir folder> ...
//     --frames N      frames per ROM (default 600)
//     --device TEXT   use the first Vulkan device whose name contains TEXT
//     --no-gpu        check only the CPU compose of the log (no Vulkan)
//     --dump DIR      on the first mismatch of a ROM, write ref/got PPMs there
//
// Each ROM runs on two consoles fed the same input: one with the reference
// PPU drawing every pixel, one with drawing off and the frame log on (the
// GPU renderer's mode). Every frame, the log is drawn by the CPU compose
// (render/log_compose) and by the GPU compose pass, and both are compared
// pixel for pixel with the reference frame, as 9-bit values (colour index
// and emphasis): the GPU writes the value itself into the image through an
// identity lookup table, so colour conversion cannot hide a difference.
// The two consoles must also stay in step cycle for cycle, which checks
// that turning drawing off changes no timing (sprite 0 hit).
//
// Input: from frame 120 the pads get a fixed pseudo-random sequence, so
// games leave their title screens.
//
// Exit status: 0 if every frame matched, 1 otherwise, 2 on setup errors.
#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "core/cartridge.h"
#include "core/console.h"
#include "core/palette.h"
#include "render/gpu_compose.h"
#include "render/log_compose.h"

using namespace nespire;

namespace {

constexpr int kW = FrameLog::kWidth, kH = FrameLog::kLines;

// --- Headless Vulkan -----------------------------------------------------------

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

    bool init(const char* want) {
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
        ii.extent = {uint32_t(kW), uint32_t(kH), 1};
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
        bi.size = VkDeviceSize(kW) * kH * 4;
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
        if (!compose.init(cd, {view})) return fail("GpuCompose::init failed");
        // Identity lookup: R = value bits 0-7, G = bit 8.
        uint32_t lut[512];
        for (uint32_t i = 0; i < 512; ++i) lut[i] = 0xFF000000u | i;
        compose.set_lut(lut);
        return true;
    }

    bool fail(const char* what) {
        std::fprintf(stderr, "vulkan: %s\n", what);
        return false;
    }

    // Draws `log` and reads the 9-bit values back into `out`.
    void draw(const FrameLog& log, uint16_t* out) {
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
        compose.record(cmd, 0, log);
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {uint32_t(kW), uint32_t(kH), 1};
        CmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        VkBufferMemoryBarrier hb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hb.buffer = readback;
        hb.size = VK_WHOLE_SIZE;
        CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb,
                           0, nullptr);
        EndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        ResetFences(device, 1, &fence);
        QueueSubmit(queue, 1, &si, fence);
        WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        total_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++frames;
        for (int i = 0; i < kW * kH; ++i)
            out[i] = uint16_t(readback_map[i * 4] | (readback_map[i * 4 + 1] << 8));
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

// --- Comparison ------------------------------------------------------------------

void write_ppm(const std::string& path, const uint16_t* px) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", kW, kH);
    const auto& pal = ntsc_palette();
    for (int i = 0; i < kW * kH; ++i) {
        const Rgb c = pal[px[i] & 0x3F];
        const uint8_t rgb[3] = {c.r, c.g, c.b};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
}

struct Result {
    long frames = 0, cpu_bad = 0, gpu_bad = 0, cpu_lines = 0, max_events = 0;
    bool desync = false;
    std::string first;   // first mismatch, described
};

int diff(const uint16_t* a, const uint16_t* b) {
    for (int i = 0; i < kW * kH; ++i)
        if (a[i] != b[i]) return i;
    return -1;
}

uint8_t pad(uint32_t& seed) {
    seed = seed * 1103515245u + 12345u;
    uint8_t b = uint8_t(seed >> 16);
    if ((b & 0x30) == 0x30) b &= ~0x20;   // no up+down
    if ((b & 0xC0) == 0xC0) b &= ~0x40;   // no left+right
    return b;
}

bool run_rom(const std::string& path, long frames, Gpu* gpu, const char* dump, Result& r) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8_t> image((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Cartridge cart;
    std::string error;
    if (image.empty() || !load_cartridge(image.data(), image.size(), cart, error)) return false;
    Console ref, test;
    if (!ref.load(cart, error) || !test.load(cart, error)) return false;
    test.ppu().set_draw_pixels(false);
    test.ppu().set_frame_log(true);

    std::vector<uint16_t> cpu(kW * kH), got(kW * kH);
    uint32_t seed = 1;
    uint8_t buttons = 0;
    for (long f = 0; f < frames; ++f) {
        if (f >= 120 && f % 20 == 0) buttons = pad(seed);
        ref.set_buttons(0, buttons);
        test.set_buttons(0, buttons);
        ref.run_frame();
        test.run_frame();
        if (ref.cycles() != test.cycles()) {
            r.desync = true;
            if (r.first.empty()) r.first = "consoles out of step at frame " + std::to_string(f);
            return true;
        }
        const FrameLog& log = test.ppu().frame_log();
        if (!log.complete || !ref.ppu().frame_drawn()) continue;
        ++r.frames;
        r.cpu_lines += log.cpu_lines;
        r.max_events = std::max(r.max_events, long(log.events.size()));
        const uint16_t* want = ref.ppu().framebuffer();

        compose_frame(log, cpu.data());
        const int c = diff(cpu.data(), want);
        int g = -1;
        if (gpu) {
            gpu->draw(log, got.data());
            g = diff(got.data(), want);
        }
        if (c >= 0) ++r.cpu_bad;
        if (g >= 0) ++r.gpu_bad;
        if ((c >= 0 || g >= 0) && r.first.empty()) {
            const int i = c >= 0 ? c : g;
            const uint16_t* bad = c >= 0 ? cpu.data() : got.data();
            char buf[160];
            std::snprintf(buf, sizeof buf, "%s compose, frame %ld, x %d y %d: %03x, want %03x",
                          c >= 0 ? "CPU" : "GPU", f, i % kW, i / kW, bad[i], want[i]);
            r.first = buf;
            if (dump) {
                const std::string base = std::string(dump) + "/" + std::filesystem::path(path).stem().string();
                write_ppm(base + ".ref.ppm", want);
                write_ppm(base + ".got.ppm", bad);
            }
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    long frames = 600;
    const char* device = nullptr;
    const char* dump = nullptr;
    bool use_gpu = true;
    std::vector<std::string> roms;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--frames" && i + 1 < argc) frames = std::atol(argv[++i]);
        else if (a == "--device" && i + 1 < argc) device = argv[++i];
        else if (a == "--dump" && i + 1 < argc) dump = argv[++i];
        else if (a == "--no-gpu") use_gpu = false;
        else if (a == "--dir" && i + 1 < argc) {
            std::error_code ec;
            std::vector<std::string> found;
            for (auto it = std::filesystem::recursive_directory_iterator(argv[++i], ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                std::string ext = it->path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
                if (ext == ".nes") found.push_back(it->path().string());
            }
            std::sort(found.begin(), found.end());
            roms.insert(roms.end(), found.begin(), found.end());
        } else {
            roms.push_back(a);
        }
    }
    if (roms.empty()) {
        std::fprintf(stderr, "usage: %s [--frames N] [--device TEXT] [--no-gpu] [--dump DIR] "
                             "<rom.nes | --dir folder> ...\n", argv[0]);
        return 2;
    }

    Gpu gpu;
    if (use_gpu) {
        if (!gpu.init(device)) return 2;
        std::printf("device: %s\n", gpu.name.c_str());
    } else {
        std::printf("device: none (CPU compose only)\n");
    }

    int ran = 0, failed = 0, skipped = 0;
    for (const std::string& rom : roms) {
        Result r;
        if (!run_rom(rom, frames, use_gpu ? &gpu : nullptr, dump, r)) {
            ++skipped;
            continue;
        }
        ++ran;
        const bool ok = !r.desync && !r.cpu_bad && !r.gpu_bad;
        if (!ok) ++failed;
        std::printf("%-4s %s: %ld frames, CPU-drawn lines %ld, max events %ld", ok ? "ok" : "FAIL",
                    std::filesystem::path(rom).filename().string().c_str(), r.frames, r.cpu_lines,
                    r.max_events);
        if (!ok) std::printf(", bad frames: CPU %ld, GPU %ld; first: %s", r.cpu_bad, r.gpu_bad, r.first.c_str());
        std::printf("\n");
        std::fflush(stdout);
    }
    std::printf("%d ROMs compared, %d failed, %d not loadable (unsupported mapper or not a ROM)\n", ran, failed,
                skipped);
    if (use_gpu && gpu.frames)
        std::printf("GPU: %.3f ms per frame (upload, compose, readback, wait)\n", gpu.total_ms / double(gpu.frames));
    gpu.shutdown();
    return failed ? 1 : (ran ? 0 : 2);
}
