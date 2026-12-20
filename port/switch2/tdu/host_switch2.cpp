// Switch 2 (kaiHEN, libounce, OunceVK) platform for the Mercedes-Benz World Racing recompile: the parts host_posix.cpp leaves to the platform (host_platform_*). What it does:
// - the app's own SD folder sdmc:/switch/tdu/ holds the game (mbwr_pc.exe and its folders; the game writes Config.ini,
//   profiles and replays there), mwr.log, mwr_settings.ini and OunceVK's shader cache; nothing is read or written
//   anywhere else;
// - Vulkan through OunceVK: the default NWindow (VK_NN_vi_surface), FIFO swap chain; a renderer thread consumes the
//   game's D3D9 command ring with port/vk/d3d_vk.cpp and blits the back buffer to the screen at each Present;
// - the pad (handheld or the first controller) as an XInput controller, which the PC game supports natively;
// - exit through the system (ISelfController::Exit), so every thread ends with the process.
// No sockets, no clock changes, no extra memory mappings. A CPU fault ends only this process (kaiHEN).
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include <switch.h>
#define VK_USE_PLATFORM_VI_NN 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_vi.h>

#include "../../recomp/guest_mem.h"
#include "../../recomp/pal.h"
#include "../../recomp/pal_d3d9.h"
#include "../../recomp/pal_sound.h"
#include "../../vk/d3d_vk.h"

extern "C" {
// an application (title takeover), not an applet: applet mode leaves far too little memory
u32 __nx_applet_type = AppletType_Application;
extern u32 __nx_applet_exit_mode;
NX_NORETURN void __libnx_exit(int rc);
// libounce's pthread_detach returns ENOSYS and std::thread::detach then aborts (fastcars' finding); detach is a no-op
int __wrap_pthread_detach(pthread_t) { return 0; }
}

void fnv_host_log(const char* text);
int fnv_host_threads_ended();
const char* pal_main_last_import_name();
uint32_t pal_main_last_import_from();
[[noreturn]] void host_platform_exit(int code);
#ifdef FNV_PGO
extern "C" void __gcov_dump(void);
#endif
void host_platform_place_thread(int core);   // below: pin the calling thread (core < 0: round robin)
void quit_if_requested();                  // host_posix.cpp: the game's quit flag -> host_platform_exit

// fnv_recomp_rt.cpp: game-thread time in platform calls
extern int fnv_host_prof;
int fnv_host_prof_report(char* out, int size, uint64_t frames);

namespace {
const char* const kDir = "sdmc:/switch/tdu";
uint32_t kWidth = 1920, kHeight = 1080;           // the game's back buffer (Config.ini) and the swap chain: mwr_settings.ini resolution

void logl(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logl(const char* fmt, ...)
{
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fnv_host_log(b);
}
void log_text(const char* t) { fnv_host_log(t); }

// ---- Vulkan -------------------------------------------------------------------------------------------------------------
struct Vk
{
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent{kWidth, kHeight};
    std::vector<VkImage> images;
    std::vector<VkSemaphore> acquired, rendered;   // per frame slot / per swap chain image
    uint32_t slot = 0, image = 0;
    bool have_image = false;
    D3dVk* renderer = nullptr;
    bool gpl = false;
} g_vk;
std::atomic<bool> g_exiting{false};
// at exit, the host's own threads stop using the system services before libnx closes them (host_platform_exit)
std::atomic<bool> g_main_stopped{false}, g_renderer_stopped{false}, g_audio_stopped{false};
thread_local int t_role;                    // 1 main loop, 2 renderer, 3 audio

bool vk_check(VkResult r, const char* what)
{
    if (r == VK_SUCCESS) return true;
    logl("[switch] %s failed: %d\n", what, (int)r);
    return false;
}

bool vk_init()
{
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "tdu";
    app.apiVersion = VK_API_VERSION_1_3;
    const char* inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_ext;
    if (!vk_check(vkCreateInstance(&ici, nullptr, &g_vk.inst), "vkCreateInstance")) return false;
    uint32_t n = 1;
    VkResult r = vkEnumeratePhysicalDevices(g_vk.inst, &n, &g_vk.phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) { logl("[switch] no Vulkan device\n"); return false; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(g_vk.phys, &props);
    logl("[switch] Vulkan device %s, API %u.%u.%u\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
         VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &qn, qf.data());
    for (uint32_t i = 0; i < qn; ++i)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { g_vk.family = i; break; }

    // the surface first: the queue family must be able to present to it
    NWindow* win = nwindowGetDefault();
    Result rc = nwindowSetDimensions(win, kWidth, kHeight);
    if (R_FAILED(rc)) logl("[switch] nwindowSetDimensions failed: 0x%x\n", rc);
    VkViSurfaceCreateInfoNN sci{VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN};
    sci.window = win;
    if (!vk_check(vkCreateViSurfaceNN(g_vk.inst, &sci, nullptr, &g_vk.surface), "vkCreateViSurfaceNN")) return false;
    VkBool32 can_present = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, g_vk.family, g_vk.surface, &can_present);
    if (!can_present) { logl("[switch] queue family %u cannot present\n", g_vk.family); return false; }

    VkPhysicalDeviceFeatures have;
    vkGetPhysicalDeviceFeatures(g_vk.phys, &have);
    VkPhysicalDeviceFeatures2 feats{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    feats.features.textureCompressionBC = have.textureCompressionBC;
    feats.features.samplerAnisotropy = have.samplerAnisotropy;
    feats.features.shaderClipDistance = have.shaderClipDistance;     // D3D9 user clip planes (ocean reflection)
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    feats.pNext = &f13;
    // pipeline libraries (shaders compiled when the game creates them, not at their first draw), if the driver has them
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &gplf};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        uint32_t ne = 0;
        vkEnumerateDeviceExtensionProperties(g_vk.phys, nullptr, &ne, nullptr);
        std::vector<VkExtensionProperties> ex(ne);
        vkEnumerateDeviceExtensionProperties(g_vk.phys, nullptr, &ne, ex.data());
        int found = 0;
        for (auto& e : ex)
            found += !strcmp(e.extensionName, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) || !strcmp(e.extensionName, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        if (found < 2 || getenv("D3DVK_NO_GPL")) gplf.graphicsPipelineLibrary = VK_FALSE;
        gplf.pNext = nullptr;
    }
    const bool use_gpl = gplf.graphicsPipelineLibrary;
    if (use_gpl) f13.pNext = &gplf;
    const char* dev_ext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
                             VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME};
    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, g_vk.family, 1, &prio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &feats;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = use_gpl ? 4 : 2;
    dci.ppEnabledExtensionNames = dev_ext;
    if (!vk_check(vkCreateDevice(g_vk.phys, &dci, nullptr, &g_vk.dev), "vkCreateDevice")) return false;
    g_vk.gpl = use_gpl;
    logl("[switch] pipeline libraries: %s\n", use_gpl ? "yes" : "no");
    vkGetDeviceQueue(g_vk.dev, g_vk.family, 0, &g_vk.queue);

    // swap chain: FIFO (60 Hz), the game's size; the blit at Present scales if the system gives another size
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(nf);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts.data());
    if (nf) g_vk.format = fmts[0].format;
    for (auto& f : fmts)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) { g_vk.format = f.format; break; }
    if (caps.currentExtent.width != 0xffffffffu) g_vk.extent = caps.currentExtent;
    uint32_t count = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkSwapchainCreateInfoKHR sw{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sw.surface = g_vk.surface;
    sw.minImageCount = count;
    sw.imageFormat = g_vk.format;
    sw.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sw.imageExtent = g_vk.extent;
    sw.imageArrayLayers = 1;
    sw.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sw.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sw.preTransform = caps.currentTransform;
    sw.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sw.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sw.clipped = VK_TRUE;
    if (!vk_check(vkCreateSwapchainKHR(g_vk.dev, &sw, nullptr, &g_vk.swapchain), "vkCreateSwapchainKHR")) return false;
    uint32_t ni = 0;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &ni, nullptr);
    g_vk.images.resize(ni);
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &ni, g_vk.images.data());
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    g_vk.acquired.resize(ni);
    g_vk.rendered.resize(ni);
    for (uint32_t i = 0; i < ni; ++i)
    {
        vkCreateSemaphore(g_vk.dev, &semi, nullptr, &g_vk.acquired[i]);
        vkCreateSemaphore(g_vk.dev, &semi, nullptr, &g_vk.rendered[i]);
    }
    logl("[switch] swap chain %ux%u, %u images, format %d\n", g_vk.extent.width, g_vk.extent.height, ni, (int)g_vk.format);
    return true;
}

void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                   VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

uint64_t g_acquire_ticks, g_queue_present_ticks;     // for the log (renderer thread only)

// at the game's Present: the back buffer onto the next swap chain image
void present_hook(VkCommandBuffer cb, const D3dVkImage& bb, uint32_t, VkSemaphore* wait, VkPipelineStageFlags* wait_stage,
                  VkSemaphore* signal)
{
    g_vk.have_image = false;
    if (g_exiting) return;
    VkSemaphore acq = g_vk.acquired[g_vk.slot];
    uint64_t t0 = armGetSystemTick();
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, acq, VK_NULL_HANDLE, &g_vk.image);
    g_acquire_ticks += armGetSystemTick() - t0;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
    {
        static int warned;
        if (warned++ < 5) logl("[switch] vkAcquireNextImageKHR: %d\n", (int)r);
        return;
    }
    g_vk.slot = (g_vk.slot + 1) % (uint32_t)g_vk.acquired.size();
    VkImage dst = g_vk.images[g_vk.image];
    image_barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {(int32_t)bb.width, (int32_t)bb.height, 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstOffsets[1] = {(int32_t)g_vk.extent.width, (int32_t)g_vk.extent.height, 1};
    vkCmdBlitImage(cb, bb.image, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
    image_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    *wait = acq;
    *wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    *signal = g_vk.rendered[g_vk.image];
    g_vk.have_image = true;
}

// frame pacing for the log: time between presents over the last 600 frames
// Who limits the frame rate, every 600 frames: the renderer thread's idle time (nothing from the game to do: the game
// thread is the limit) and the game thread's waits for the renderer (frame ahead or ring full: the renderer is).
volatile uint64_t g_renderer_idle_ticks;
extern "C" uint64_t* fnv_present_stats();
void perf_split(double window_ms)
{
    static uint64_t last_idle, last_ahead, last_ring, last_cap, last_presents;
    uint64_t* ps = fnv_present_stats();
    uint64_t idle = g_renderer_idle_ticks, ahead = ps[2], ring = ps[3];
    double idle_ms = armTicksToNs(idle - last_idle) / 1e6, ahead_ms = (ahead - last_ahead) / 1e3, ring_ms = (ring - last_ring) / 1e3;
    uint64_t cap = ps[4], presents = ps[0];
    double cap_ms = (cap - last_cap) / 1e3;
    uint64_t np = presents - last_presents;
    last_idle = idle; last_ahead = ahead; last_ring = ring; last_cap = cap; last_presents = presents;
    if (window_ms <= 0) return;
    logl("[perf] renderer thread idle (waits for the game) %.0f%%; game thread waits for the renderer %.0f%% "
         "(frame ahead %.0f%%, command ring full %.0f%%)\n", 100 * idle_ms / window_ms,
         100 * (ahead_ms + ring_ms) / window_ms, 100 * ahead_ms / window_ms, 100 * ring_ms / window_ms);
    logl("[perf] game thread: %.1f ms of its own work per frame, %.0f%% waiting at the 60 fps cap\n",
         np ? (window_ms - ahead_ms - ring_ms - cap_ms) / (double)np : 0.0, 100 * cap_ms / window_ms);
    logl("[perf] renderer thread waits for the screen: acquire %.0f%%, present %.0f%%\n",
         100 * (armTicksToNs(g_acquire_ticks) / 1e6) / window_ms, 100 * (armTicksToNs(g_queue_present_ticks) / 1e6) / window_ms);
    g_acquire_ticks = g_queue_present_ticks = 0;
    static char hp[1024];
    if (fnv_host_prof_report(hp, sizeof hp, np)) logl("%s\n", hp);
}

bool g_stats;                                // tdu_settings.ini stats=1: the periodic frame/GPU reports in tdu.log
void frame_times()
{
    static uint64_t last = 0, n = 0, slow20 = 0, slow34 = 0, slow50 = 0;
    static double sum = 0, worst = 0;
    uint64_t now = armGetSystemTick();
    if (last)
    {
        double ms = armTicksToNs(now - last) / 1e6;
        sum += ms;
        ++n;
        if (ms > worst) worst = ms;
        if (ms > 20) ++slow20;
        if (ms > 34) ++slow34;
        if (ms > 50) ++slow50;
        if (n == 600 && !g_stats) { n = slow20 = slow34 = slow50 = 0; sum = worst = 0; }
        else if (n == 600)
        {
            logl("[switch] frame times: %.1f fps average, worst %.1f ms; %llu over 20 ms, %llu over 34 ms, %llu over 50 ms\n",
                 1000.0 * n / sum, worst, (unsigned long long)slow20, (unsigned long long)slow34, (unsigned long long)slow50);
            perf_split(sum);
            n = slow20 = slow34 = slow50 = 0;
            sum = worst = 0;
        }
    }
    last = now;
}

// The Vulkan pipeline cache on the SD card: compiled pipelines from earlier runs are not compiled again (each new one
// is a hitch the first time an effect, object or area is seen). Saved from a worker thread when it grew.
const char* const kPipelineCache = "sdmc:/switch/tdu/vk_pipelines.bin";
std::vector<uint8_t> g_pipeline_seed;
void load_pipeline_cache()
{
    if (FILE* f = fopen(kPipelineCache, "rb"))
    {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && n < (256l << 20))
        {
            g_pipeline_seed.resize((size_t)n);
            if (fread(g_pipeline_seed.data(), 1, (size_t)n, f) != (size_t)n) g_pipeline_seed.clear();
        }
        fclose(f);
    }
}
void save_pipeline_cache()
{
    static size_t saved_count = 0;
    static std::atomic<bool> busy{false};
    size_t count = d3dvk_pipeline_count(g_vk.renderer);
    if (count <= saved_count + 8 || busy.exchange(true)) return;
    saved_count = count;
    std::thread([] {
        std::vector<uint8_t> data;
        if (d3dvk_pipeline_cache(g_vk.renderer, data) && !data.empty())
        {
            const std::string tmp = std::string(kPipelineCache) + ".tmp";
            if (FILE* f = fopen(tmp.c_str(), "wb"))
            {
                bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
                ok = fclose(f) == 0 && ok;
                if (ok)
                {
                    remove(kPipelineCache);
                    ok = rename(tmp.c_str(), kPipelineCache) == 0;
                }
                logl("[switch] pipeline cache saved: %zu KB%s\n", data.size() >> 10, ok ? "" : " (failed)");
            }
        }
        busy = false;
    }).detach();
}

void after_present(uint32_t frame)
{
    if (g_vk.have_image)
    {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &g_vk.rendered[g_vk.image];
        pi.swapchainCount = 1;
        pi.pSwapchains = &g_vk.swapchain;
        pi.pImageIndices = &g_vk.image;
        uint64_t t0 = armGetSystemTick();
        VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
        g_queue_present_ticks += armGetSystemTick() - t0;
        static int warned;
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && warned++ < 5) logl("[switch] vkQueuePresentKHR: %d\n", (int)r);
    }
    frame_times();
    if (frame == 1 || frame % 600 == 0)
    {
        char st[2400];
        d3dvk_stats(g_vk.renderer, st, sizeof st);       // also resets the counters
        if (g_stats || frame == 1 || frame % 6000 == 0) logl(   // every ~100 s even with stats=0 (compile hitches)
            "[switch] frame %u: %s; guest heap %llu MB\n", frame, st, (unsigned long long)(gmem_in_use() >> 20));
        save_pipeline_cache();
    }
}

// the renderer thread: consumes the game's command ring (pal_d3d9.cpp) packet by packet
void renderer_thread(void*)
{
    host_platform_place_thread(2);
    t_role = 2;
    D3dRing* r = pal_d3d_ring();
    for (;;)
    {
        if (g_exiting) { g_renderer_stopped = true; return; }
        uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
        if (rd == w)
        {
            uint64_t t0 = armGetSystemTick();
            svcSleepThread(100000);         // 0.1 ms
            g_renderer_idle_ticks += armGetSystemTick() - t0;
            continue;
        }
        uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
        if (op == OP_WRAP) { __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE); continue; }
        d3dvk_exec(g_vk.renderer, op, g2h<uint8_t>(r->data + rd + 8), len);
        if (op == OP_PRESENT) __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
    }
}

// ---- sound: the PAL's mixer (DirectSound, music, voices: 48 kHz stereo float ring) -> audout, 16-bit ----------------
const uint32_t kAudioBlock = 1024, kAudioBuffers = 3;   // 21.3 ms per buffer, ~64 ms queued in the device
AudioOutBuffer g_aout[kAudioBuffers];
Thread g_audio_thread;
void audio_fill(AudioOutBuffer& b)
{
    PalAudioRing* r = pal_sound_ring();
    int16_t* out = (int16_t*)b.buffer;
    uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE), have = w - rd;
    const float* ring = g2h<float>(r->data);
    for (uint32_t i = 0; i < kAudioBlock; ++i)
    {
        float l = 0, rr = 0;
        if (i < have) { uint32_t at = (rd + i) % r->frames; l = ring[2 * at]; rr = ring[2 * at + 1]; }
        out[2 * i] = (int16_t)(l * 32767.f);
        out[2 * i + 1] = (int16_t)(rr * 32767.f);
    }
    __atomic_store_n(&r->read, rd + (have < kAudioBlock ? have : kAudioBlock), __ATOMIC_RELEASE);
    b.data_size = kAudioBlock * 4;
    b.data_offset = 0;
    audoutAppendAudioOutBuffer(&b);
}
void audio_thread(void*)
{
    t_role = 3;
    for (auto& b : g_aout) audio_fill(b);
    while (!g_exiting)
    {
        AudioOutBuffer* released = nullptr;
        u32 count = 0;
        Result rc = audoutWaitPlayFinish(&released, &count, 100000000ull);   // 100 ms at most
        while (R_SUCCEEDED(rc) && released && count && !g_exiting)
        {
            audio_fill(*released);
            released = nullptr;
            count = 0;
            rc = audoutGetReleasedAudioOutBuffer(&released, &count);
        }
    }
    g_audio_stopped = true;
}
// Game-thread sampler (stats=1, 2026-12-20): about every millisecond a thread on core 0 pauses the game thread, reads
// its pc and lr and lets it run again. Samples go to sdmc:/switch/tdu/prof.bin: header "TDUP", version 1, the runtime
// address of host_platform_place_thread (the ELF's load offset follows from it), then (pc, lr) pairs as u64. The build's tdu.elf
// names the functions (tools/mwr/swprof.py).
Handle g_game_handle;                        // set when the game thread is placed
Thread g_sampler;
void sampler_thread(void*)
{
    while (!g_game_handle && !g_exiting) svcSleepThread(10000000);
    FILE* f = fopen("sdmc:/switch/tdu/prof.bin", "wb");
    if (!f) { logl("[switch] sampler: cannot write prof.bin\n"); return; }
    uint32_t hdr[2] = {0x50554454u, 1u};
    uint64_t anchor = (uint64_t)(uintptr_t)&host_platform_place_thread;
    fwrite(hdr, 4, 2, f);
    fwrite(&anchor, 8, 1, f);
    static uint64_t buf[2 * 4096];
    uint32_t n = 0, total = 0, failed = 0;
    while (!g_exiting)
    {
        svcSleepThread(1000000);
        if (R_FAILED(svcSetThreadActivity(g_game_handle, ThreadActivity_Paused))) { ++failed; continue; }
        ThreadContext ctx;
        Result rc = 0;
        for (int i = 0; i < 50; ++i)          // the pause takes effect when the thread leaves its core
            if (R_SUCCEEDED(rc = svcGetThreadContext3(&ctx, g_game_handle))) break;
        svcSetThreadActivity(g_game_handle, ThreadActivity_Runnable);
        if (R_FAILED(rc)) { ++failed; continue; }
        buf[n * 2] = ctx.pc.x;
        buf[n * 2 + 1] = ctx.lr;
        if (++n == 4096)
        {
            fwrite(buf, 16, n, f);
            fflush(f);
            total += n;
            n = 0;
        }
    }
    fwrite(buf, 16, n, f);
    fclose(f);
}
void sampler_start()
{
    // above the game's priority so it gets its turn on core 0 at once; it sleeps nearly all the time
    if (R_SUCCEEDED(threadCreate(&g_sampler, sampler_thread, nullptr, nullptr, 0x8000, 0x2A, 0)) &&
        R_SUCCEEDED(threadStart(&g_sampler)))
        logl("[switch] game-thread sampler on: sdmc:/switch/tdu/prof.bin\n");
}
void audio_start()
{
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) { logl("[switch] audoutInitialize failed: 0x%x (no sound)\n", rc); return; }
    if (audoutGetSampleRate() != 48000 || audoutGetChannelCount() != 2 || audoutGetPcmFormat() != PcmFormat_Int16)
    {
        logl("[switch] audout format %u Hz %u ch %d unexpected (no sound)\n", audoutGetSampleRate(), audoutGetChannelCount(),
             (int)audoutGetPcmFormat());
        return;
    }
    const uint32_t bytes = (kAudioBlock * 4 + 0xfff) & ~0xfffu;           // audout wants page-aligned buffers
    for (auto& b : g_aout)
    {
        b = AudioOutBuffer{};
        b.buffer = aligned_alloc(0x1000, bytes);
        b.buffer_size = bytes;
        memset(b.buffer, 0, bytes);
    }
    // the mixer, the music player (DirectShow graphs) and the Ogg voices; ~43 ms mixed ahead
    pal_sound_enable(8192, 2048);
    pal_dshow_enable_sink();
    pal_vorbis_enable_decoder();
    if (R_FAILED(audoutStartAudioOut())) { logl("[switch] audoutStartAudioOut failed (no sound)\n"); return; }
    // above the game's threads so the device never runs dry
    if (R_FAILED(threadCreate(&g_audio_thread, audio_thread, nullptr, nullptr, 0x10000, 0x2B, 0)) ||
        R_FAILED(threadStart(&g_audio_thread)))
    {
        logl("[switch] audio thread failed (no sound)\n");
        return;
    }
    logl("[switch] sound: audout 48 kHz stereo\n");
}

// ---- pad -> XInput ---------------------------------------------------------------------------------------------------
// Two players (split screen). The controllers in use count in this order: the Joy-Cons on the console (handheld), then
// controller 1, then controller 2. The first one is player 1, the second player 2, so a second controller works whether
// player 1 plays handheld or with controller 1. Controllers can be changed at any time in the HOME menu (Controllers);
// each one is read every frame. A single Joy-Con held sideways (SL/SR on top) works too: SR gas, SL brake, the stick
// steers, its four buttons by position (right = A, bottom = B, top = X, left = Y), its + or - = + (pause/menu), the stick
// pressed in = - (reset the car).
const HidNpadIdType kPadIds[3] = {HidNpadIdType_Handheld, HidNpadIdType_No1, HidNpadIdType_No2};
PadState g_pads[3];
// Text entry (profile name, licence plate text): the PC game reads it from the keyboard. With the field's line
// highlighted (not opened), both sticks pressed together (L3 + R3) open the Switch's keyboard; the text then reaches
// the game as key presses: Return opens the field, Backspace clears it, the letters (Shift for capitals), Return
// confirms. World Racing's menus take Backspace as "Back" outside a field, so the field is opened here, not by the
// player. Letters, digits, space, '-' and '.' only.
void open_keyboard()
{
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) { logl("[switch] keyboard: not available\n"); return; }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, "Test Drive Unlimited");
    swkbdConfigSetGuideText(&kbd, "Letters, digits, space");
    swkbdConfigSetStringLenMax(&kbd, 24);
    char out[128] = {};
    Result rc = swkbdShow(&kbd, out, sizeof out);
    swkbdClose(&kbd);
    if (R_FAILED(rc) || !out[0]) { logl("[switch] keyboard: closed without text\n"); return; }
    // the player opened the field first (A on "Name"); the key presses take a moment: not on the input loop
    std::thread([s = std::string(out)] {
        pal_input_type_text(s.c_str());
        logl("[switch] keyboard: typed %u characters\n", (unsigned)s.size());
    }).detach();
}

// one controller -> XInput-style words (buttons by label: World Racing's menus confirm with pad button 0 = A)
uint32_t pad_buttons(PadState& p, u64 k, uint32_t* left, uint32_t* right)
{
    auto clamp16 = [](s32 v) { return (uint32_t)(uint16_t)(int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); };
    u32 style = padGetStyleSet(&p);
    bool full = style & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual);
    uint32_t b = 0;
    if (!full && (style & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight)))
    {
        // single Joy-Con, sideways (the system turns the stick with the hold type; the buttons come as printed)
        bool lj = style & HidNpadStyleTag_NpadJoyLeft;
        u64 a = lj ? HidNpadButton_Down : HidNpadButton_X, bb = lj ? HidNpadButton_Left : HidNpadButton_A;
        u64 x = lj ? HidNpadButton_Right : HidNpadButton_Y, y = lj ? HidNpadButton_Up : HidNpadButton_B;
        if (k & a) b |= 0x1000;
        if (k & bb) b |= 0x2000;
        if (k & x) b |= 0x4000;
        if (k & y) b |= 0x8000;
        if (k & (HidNpadButton_Plus | HidNpadButton_Minus)) b |= 0x0010;
        if (k & (HidNpadButton_StickL | HidNpadButton_StickR)) b |= 0x0020;
        if (k & HidNpadButton_AnySL) b |= 0xffu << 16;
        if (k & HidNpadButton_AnySR) b |= 0xffu << 24;
        HidAnalogStickState s = padGetStickPos(&p, lj ? 0 : 1);
        *left = clamp16(s.x) | (clamp16(s.y) << 16);
        *right = 0;
        return b;
    }
    if (k & HidNpadButton_Up) b |= 0x0001;
    if (k & HidNpadButton_Down) b |= 0x0002;
    if (k & HidNpadButton_Left) b |= 0x0004;
    if (k & HidNpadButton_Right) b |= 0x0008;
    if (k & HidNpadButton_Plus) b |= 0x0010;          // START
    if (k & HidNpadButton_Minus) b |= 0x0020;         // BACK
    if (k & HidNpadButton_StickL) b |= 0x0040;
    if (k & HidNpadButton_StickR) b |= 0x0080;
    if (k & HidNpadButton_L) b |= 0x0100;
    if (k & HidNpadButton_R) b |= 0x0200;
    if (k & HidNpadButton_A) b |= 0x1000;
    if (k & HidNpadButton_B) b |= 0x2000;
    if (k & HidNpadButton_X) b |= 0x4000;
    if (k & HidNpadButton_Y) b |= 0x8000;
    if (k & HidNpadButton_ZL) b |= 0xffu << 16;       // left trigger
    if (k & HidNpadButton_ZR) b |= 0xffu << 24;       // right trigger
    HidAnalogStickState l = padGetStickPos(&p, 0), r = padGetStickPos(&p, 1);
    *left = clamp16(l.x) | (clamp16(l.y) << 16);
    *right = clamp16(r.x) | (clamp16(r.y) << 16);
    return b;
}

// Touch screen = the mouse: a touch puts the Windows cursor there and holds the left button (TDU's PC menus are
// mouse driven: the profile dialog's OK only reacts to a click). Touch coordinates are 1280x720. The pad never drives
// the pointer: the right stick pans the map and looks around, and A is always the game's A (build 10: the stick
// pointer turned A into a mouse click for 5 s after the map was panned).
uint64_t g_pointer_ns;
void pointer_used() { g_pointer_ns = armTicksToNs(armGetSystemTick()); }
bool pointer_active() { return g_pointer_ns && armTicksToNs(armGetSystemTick()) - g_pointer_ns < 1000000000ull; }
void poll_touch()
{
    static bool was_down = false;
    HidTouchScreenState st = {0};
    bool down = false;
    if (hidGetTouchScreenStates(&st, 1) && st.count > 0)
    {
        down = true;
        pal_input_cursor_set(st.touches[0].x / 1280.f, st.touches[0].y / 720.f);    // touch panel: 1280x720
        pointer_used();
    }
    if (down != was_down) pal_input_mouse(0, 0, 0, 0, down);
    was_down = down;
}
// d-pad: the pointer to a corner, unless the screen was just touched (its hover holds the menu highlight)
void park_pointer(uint32_t b)
{
    if ((b & 0xF) && !pointer_active()) pal_input_cursor_set(1.f, 1.f);
}

// The map zooms with the mouse wheel on the PC: there ZR / ZL are the wheel (zoom in / out, a step every 120 ms while
// held). - opens the map; -, B, + or A leave it. ZL / ZR still reach the game too, so gas and brake always work.
u64 map_zoom(u64 k)
{
    static u64 last;
    static bool on_map;
    static uint64_t next_ns;
    u64 pressed = k & ~last;
    last = k;
    if (pressed & HidNpadButton_Minus) on_map = !on_map;
    else if (pressed & (HidNpadButton_B | HidNpadButton_Plus | HidNpadButton_A)) on_map = false;
    if (!on_map) return k;
    int dir = (k & HidNpadButton_ZR) ? 1 : (k & HidNpadButton_ZL) ? -1 : 0;
    uint64_t now = armTicksToNs(armGetSystemTick());
    if (!dir) next_ns = 0;
    else if (now >= next_ns) { pal_input_mouse(0, 0, 120 * dir, -1, false); next_ns = now + 120000000ull; }
    return k;
}

void poll_pad()
{
    int player = 0;
    static int last_ids[2] = {-1, -1};
    int ids[2] = {-1, -1};
    for (int i = 0; i < 3 && player < 2; ++i)
    {
        PadState& p = g_pads[i];
        padUpdate(&p);
        if (!padIsConnected(&p)) continue;
        u64 k = padGetButtons(&p);
        {
            static bool combo[3];
            bool now = (k & HidNpadButton_StickL) && (k & HidNpadButton_StickR);
            if (now && !combo[i]) open_keyboard();
            combo[i] = now;
            if (now) k &= ~(u64)(HidNpadButton_StickL | HidNpadButton_StickR);   // the game does not see the combo
        }
        if (player == 0) k = map_zoom(k);
        uint32_t left = 0, right = 0, b = pad_buttons(p, k, &left, &right);
        if (player == 0) park_pointer(b);
        fnv_gamepad_n(player, 1, b, left, right);
        ids[player++] = i;
    }
    for (; player < 2; ++player) fnv_gamepad_n(player, 0, 0, 0, 0);
    if (ids[0] != last_ids[0] || ids[1] != last_ids[1])
    {
        static const char* const kName[3] = {"handheld", "controller 1", "controller 2"};
        logl("[switch] player 1: %s, player 2: %s\n", ids[0] < 0 ? "-" : kName[ids[0]], ids[1] < 0 ? "-" : kName[ids[1]]);
        last_ids[0] = ids[0]; last_ids[1] = ids[1];
    }
}
} // namespace

// ---- host_posix.cpp's platform hooks -----------------------------------------------------------------------------------
// the process's memory at start (2026-12-20: the bigger PGO build crashed while loading the exe; memory is tight)
void host_platform_memlog()
{
    uint64_t total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    logl("[switch] memory: %llu MB in use of %llu MB\n", (unsigned long long)(used >> 20), (unsigned long long)(total >> 20));
}
void host_platform_paths(const char** exe, const char** docs, const char** log)
{
    mkdir(kDir, 0777);
    mkdir("sdmc:/switch/tdu/_docs", 0777);
    mkdir("sdmc:/switch/tdu/mesa_cache", 0777);
    chdir(kDir);
    // OunceVK's shader cache lives in the app's folder (its default is sdmc:/config/ouncevk, shared with other apps)
    setenv("MESA_SHADER_CACHE_DIR", "sdmc:/switch/tdu/mesa_cache", 1);
    *exe = "sdmc:/switch/tdu/TestDriveUnlimited.exe";
    *docs = "sdmc:/switch/tdu/_docs";
    *log = "sdmc:/switch/tdu/tdu.log";
}

// Thread placement ("main loop and audio on 0, game main thread on 1, renderer on 2, physics on 3, the rest on 4-5"): libnx starts
// every pthread on the process's default core, so without this the game, its workers and the renderer share one core.
// core < 0: the next core of the others, round robin. Only cores in the process's core mask (kaiHEN: 0x3F).
// 2026-12-20: the game main thread (asked for as core 0) gets core 1 to itself. Core 0 had the process's main loop and
// the audio thread (priority above the game's, created on the default core) too, and their time counted as the game
// thread's: core 0 = main loop + audio, 1 = game, 2 = renderer, 3 = physics, 4-5 = the game's other threads.
// TDU's physics thread ("PhysThread", entry 0x81f0b0, created by 0x84d997 when PHYSICSTHREAD is on: it is) gets
// core 3 to itself (2026-12-20); it shared cores 3-5 with the sound engine's threads, and the game thread waits for it
void host_platform_place_thread(int core);
void host_platform_guest_thread(uint32_t entry)
{
    if (entry == 0x81f0b0u)
    {
        host_platform_place_thread(3);
        logl("[switch] physics thread on core 3\n");
    }
}

void host_platform_place_thread(int core)
{
    static uint64_t mask = [] {
        uint64_t m = 0;
        if (R_FAILED(svcGetInfo(&m, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || !m) m = 1;
        return m;
    }();
    static std::atomic<unsigned> next{0};
    if (core < 0)
    {
        int others[64], n = 0;
        for (int c = 0; c < 64; ++c)
            if ((mask >> c & 1) && c > 3) others[n++] = c;
        if (!n) for (int c = 0; c < 64; ++c) if ((mask >> c & 1) && c != 1 && c != 2) others[n++] = c;
        if (!n) return;
        core = others[next.fetch_add(1) % n];
    }
    if (core == 0) g_game_handle = threadGetCurHandle();   // the game main thread (the sampler reads it)
    if (core == 0 && (mask >> 1 & 1)) core = 1;          // the game main thread
    if (!(mask >> core & 1)) return;
    Result rc = svcSetThreadCoreMask(threadGetCurHandle(), core, 1ull << core);
    if (R_FAILED(rc)) logl("[switch] placing a thread on core %d failed (%#x)\n", core, rc);
}

// The size of the exe this build was translated from (out/recomp/exe_info.h, written by tools/build_nro.sh;
// without it: 1.66A, 12,263,424 bytes).
#if __has_include("exe_info.h")
#include "exe_info.h"
#else
#define TDU_EXE_SIZE 12263424
#endif

// The game files on the SD card: the exe this build was translated from and the data folder.
void check_game_files()
{
    std::string problems;
    struct stat st;
    char line[300];
    if (stat("sdmc:/switch/tdu/TestDriveUnlimited.exe", &st))
        problems += "TestDriveUnlimited.exe is missing.\n";
    else if (st.st_size != TDU_EXE_SIZE)
    {
        snprintf(line, sizeof line, "TestDriveUnlimited.exe has %lld bytes, but this tdu.nro was built from one with %lld bytes.\n"
                 "Use the same exe you built tdu.nro from.\n", (long long)st.st_size, (long long)TDU_EXE_SIZE);
        problems += line;
    }
    if (stat("sdmc:/switch/tdu/Euro/Bnk/Bnk1.map", &st)) problems += "Euro/Bnk/Bnk1.map is missing (copy the Euro folder).\n";
    if (problems.empty()) { logl("[switch] game files: exe and Euro folder found\n"); return; }
    logl("[switch] game files:\n%s", problems.c_str());
    std::string full = "Test Drive Unlimited can't start. Copy the game folder (TestDriveUnlimited.exe, Euro) into sdmc:/switch/tdu/\n\n" + problems;
    ErrorApplicationConfig c;
    if (R_SUCCEEDED(errorApplicationCreate(&c, "Test Drive Unlimited: game files missing or wrong (see details)", full.c_str())))
        errorApplicationShow(&c);
    host_platform_exit(5);
}

// sdmc:/switch/tdu/tdu_settings.ini: created on first start, read at each start (resolution of the swap chain and of the
// desktop the game picks its display mode from). 1080 is the default; 720 and auto (720 handheld, 1080 docked, chosen
// at start) are opt-in.
void read_settings()
{
    const char* path = "sdmc:/switch/tdu/tdu_settings.ini";
    char resolution[16] = "1080";
    int stats = 0;
    int draw_distance = 120;                    // percent of the PC game's (also when an older file lacks the line)
    if (FILE* f = fopen(path, "r"))
    {
        char line[256];
        bool has_stats = false, has_dd = false;
        while (fgets(line, sizeof line, f))
        {
            sscanf(line, " resolution = %15s", resolution);
            if (sscanf(line, " stats = %d", &stats) == 1) has_stats = true;
            if (sscanf(line, " draw_distance = %d", &draw_distance) == 1) has_dd = true;
        }
        fclose(f);
        // a file from an older build lacks the newer options: add them with their defaults (user, 2026-12-20)
        if (!has_stats || !has_dd)
            if (FILE* a = fopen(path, "a"))
            {
                if (!has_stats)
                    fputs("\n# stats=1 writes frame-rate and GPU reports to tdu.log every 600 frames (for troubleshooting)\nstats=0\n", a);
                if (!has_dd)
                    fputs("\n# draw_distance: how far away objects stay detailed and visible, in percent of the PC game (100..400).\n"
                          "#                More costs frame rate.\ndraw_distance=120\n", a);
                fclose(a);
            }
    }
    else if (FILE* f = fopen(path, "w"))
    {
        fputs("# Test Drive Unlimited for Switch 2: options, read when the game starts\n"
              "# resolution: 1080 draws the game at 1920x1080, 720 at 1280x720 (less GPU work),\n"
              "#             auto = 720 handheld and 1080 docked (as the console is when the game starts)\n"
              "resolution=1080\n"
              "# stats=1 writes frame-rate and GPU reports to tdu.log every 600 frames (for troubleshooting)\n"
              "stats=0\n"
              "# draw_distance: how far away objects stay detailed and visible, in percent of the PC game (100..400).\n"
              "#                More costs frame rate.\n"
              "draw_distance=120\n", f);
        fclose(f);
    }
    bool docked = appletGetOperationMode() == AppletOperationMode_Console;
    bool hd = !strcmp(resolution, "1080") || (strcmp(resolution, "720") && docked);
    if (!hd) { kWidth = 1280; kHeight = 720; }
    else { kWidth = 1920; kHeight = 1080; }
    char res[32];
    snprintf(res, sizeof res, "%ux%u", kWidth, kHeight);
    setenv("MWR_RES", res, 1);
    setenv("MWR_PAD_ALWAYS", "1", 1);
    g_stats = stats != 0;
    fnv_host_prof = g_stats;                // game-thread time in platform calls ([perf] line)
    char dd[16];
    snprintf(dd, sizeof dd, "%d", draw_distance);
    setenv("MWR_DRAW_DISTANCE", dd, 1);
    if (g_stats) setenv("FNV_GPU_PASS_EVERY", "600", 1);
    else setenv("MWR_LOG_EVERY", "1000000000", 1);         // no "[d3d9] frame N presented" lines
    pal_user_set_screen((int)kWidth, (int)kHeight);    // GetSystemMetrics: the desktop the window sits on
    logl("[switch] settings: resolution %s (%s) -> %ux%u\n", resolution, docked ? "docked" : "handheld", kWidth, kHeight);
}

void host_platform_start()
{
    check_game_files();
    read_settings();
    {
        uint64_t m = 0;
        svcGetInfo(&m, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
        logl("[switch] core mask %#llx; main loop and audio on 0, game main thread on 1, renderer on 2, physics on 3, the rest on 4-5\n", (unsigned long long)m);
    }
    logl("[switch] Test Drive Unlimited recompiled, Switch 2 build %s %s; applet type %d\n", __DATE__, __TIME__, (int)appletGetAppletType());
    if (appletGetAppletType() != AppletType_Application)
        logl("[switch] not started as an application: launch it with title takeover (hold R on a game)\n");
    hidInitializeTouchScreen();
    padConfigureInput(2, HidNpadStyleSet_NpadStandard);       // two players: handheld or controller 1, and controller 2
    hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);      // a single Joy-Con is held sideways
    for (int i = 0; i < 3; ++i) padInitialize(&g_pads[i], kPadIds[i]);
    audio_start();
    if (g_stats) sampler_start();
    if (!vk_init()) { logl("[switch] no Vulkan: nothing can be shown\n"); host_platform_exit(4); }
    D3dVkConfig cfg{};
    cfg.phys = g_vk.phys;
    cfg.device = g_vk.dev;
    cfg.queue = g_vk.queue;
    cfg.queue_family = g_vk.family;
    cfg.log = log_text;
    cfg.present = present_hook;
    cfg.after_present = after_present;
    load_pipeline_cache();
    cfg.pipeline_cache_data = g_pipeline_seed.data();
    cfg.gpl = g_vk.gpl;
    cfg.pipeline_cache_size = g_pipeline_seed.size();
    g_vk.renderer = d3dvk_create(cfg);
    g_pipeline_seed = std::vector<uint8_t>();
    if (!g_vk.renderer) { logl("[switch] renderer start failed\n"); host_platform_exit(4); }
    pal_d3d_enable_ring(64u << 20);
    fnv_host_spawn(renderer_thread, nullptr);
    fflush(nullptr);
}

[[noreturn]] void host_platform_run()
{
    t_role = 1;
    uint64_t last_flush = armGetSystemTick();
    while (!g_exiting && appletMainLoop())
    {
        poll_pad();
        poll_touch();
        quit_if_requested();                 // menu "Quit": the app closes at once
        // last resort for Quit (the game's own shutdown never ended the process on the console): after start-up, 20 s
        // in focus without a single new frame means the game has stopped; HOME / sleep time does not count
        {
            static uint32_t last_frames;
            static uint64_t still_since;
            uint32_t f = pal_d3d_frames();
            uint64_t now = armGetSystemTick();
            // a guest thread ending means the game is shutting down: TDU's threads live for the whole session (no
            // "thread ended" in a 66,000-frame console log); its menu Quit ends some, then stops drawing and never exits
            // (2026-12-19). Then 3 s without a frame are enough.
            static int ended_at_frame = -1;
            int ended = fnv_host_threads_ended();
            if (ended > 0 && ended_at_frame < 0) ended_at_frame = (int)f;
            uint64_t limit = ended_at_frame >= 0 ? 3000000000ull : 20000000000ull;
            if (f != last_frames || f < 600 || appletGetFocusState() != AppletFocusState_InFocus) { last_frames = f; still_since = now; }
            else if (armTicksToNs(now - still_since) > limit)
            {
                logl("[switch] no frame for %u s after the game was running (Quit; %d threads ended): closing; main thread's "
                     "last import %s from %08x\n", (unsigned)(limit / 1000000000ull), ended, pal_main_last_import_name(),
                     pal_main_last_import_from());
                host_platform_exit(0);
            }
        }
        if (armTicksToNs(armGetSystemTick() - last_flush) > 2000000000ull)    // the log, every 2 s, in one block
        {
            fflush(nullptr);
            last_flush = armGetSystemTick();
        }
        svcSleepThread(8000000);           // pad at ~120 Hz
    }
    if (g_exiting)                         // another thread is ending the app: no more pad or applet calls from here
    {
        g_main_stopped = true;
        for (;;) svcSleepThread(1000000000ll);
    }
    logl("[switch] the system asked the app to close\n");
    host_platform_exit(0);
}

[[noreturn]] void host_platform_exit(int code)
{
    static std::atomic<bool> once{false};
    if (once.exchange(true)) for (;;) svcSleepThread(1000000000ll);   // another thread is already ending the process
    g_exiting = true;
    logl("[switch] exiting (%d)\n", code);
    // libnx closes the services (applet, hid, GPU) and runs the static destructors: first the host's own threads
    // stop calling them (the main loop: pad + appletMainLoop, the renderer: Vulkan, the sound thread: audout).
    // Quitting from the menu crashed here when the main loop polled the pad after hid was closed (a guess, 2026-11-29).
    const uint64_t t0 = armGetSystemTick();
    auto stopped = [](int role, std::atomic<bool>& flag) { return t_role == role || flag.load(); };
    while (!(stopped(1, g_main_stopped) && (stopped(2, g_renderer_stopped) || !g_vk.renderer) &&
             (stopped(3, g_audio_stopped) || !g_audio_thread.handle)) &&
           armTicksToNs(armGetSystemTick() - t0) < 500000000ull)
        svcSleepThread(2000000);
    logl("[switch] exit: main loop %s, renderer %s, sound %s\n", g_main_stopped ? "stopped" : "running",
         g_renderer_stopped ? "stopped" : "running", g_audio_stopped ? "stopped" : "running");
    if (g_renderer_stopped && g_vk.dev) vkDeviceWaitIdle(g_vk.dev);   // the GPU's last work, before nvdrv closes
    fflush(nullptr);
#ifdef FNV_PGO
    // PGO=gen build: write the run's profile (one .gcda per object) to sdmc:/switch/tdu/pgo/ (Makefile)
    {
        chdir(kDir);
        mkdir("pgo", 0777);
        const uint64_t t1 = armGetSystemTick();
        __gcov_dump();
        logl("[switch] PGO profile written to %s/pgo in %llu ms\n", kDir,
             (unsigned long long)(armTicksToNs(armGetSystemTick() - t1) / 1000000ull));
        fflush(nullptr);
    }
#endif
    // an application asks the system to end it: libnx closes the services, sends ISelfController::Exit and waits;
    // every game thread ends with the process (returning to hbloader would leave them running)
    __nx_applet_exit_mode = 1;
    __libnx_exit(code);
}
