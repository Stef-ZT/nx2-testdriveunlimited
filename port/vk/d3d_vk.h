// Vulkan renderer for the D3D9 command ring (port/recomp/pal_d3d9.h): the game's own shaders through vkd3d-shader
// (d3dbc -> SPIR-V), D3D9 state as Vulkan 1.3 pipelines with dynamic rendering and dynamic state, one push-descriptor
// set for everything. Platform-neutral: the Linux test (lavapipe, offscreen) and the Switch 2 (OunceVK) give it a
// device and a present hook.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

#include <functional>
#include <vector>

struct D3dVkImage
{
    VkImage image;
    VkFormat format;
    uint32_t width, height;
};

struct D3dVkConfig
{
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    void (*log)(const char* text);
    // Called at each Present, with the frame's command buffer still recording, the back buffer in
    // VK_IMAGE_LAYOUT_GENERAL. The host records whatever it needs (blit to a swapchain image, copy for a PNG) and
    // returns the semaphores the submit must wait on / signal (may be null). `after_present` follows the submit at once
    // (the frame may still be drawing: up to two frames are in flight; queue the present there).
    std::function<void(VkCommandBuffer cb, const D3dVkImage& backbuffer, uint32_t frame, VkSemaphore* wait,
                       VkPipelineStageFlags* wait_stage, VkSemaphore* signal)> present;
    std::function<void(uint32_t frame)> after_present;
    // VkPipelineCache contents from an earlier run (may be null; stale data is ignored)
    const void* pipeline_cache_data = nullptr;
    size_t pipeline_cache_size = 0;
    // the device has VK_EXT_graphics_pipeline_library enabled: shaders compile on workers when created, draws only link
    bool gpl = false;
};

struct D3dVk;
D3dVk* d3dvk_create(const D3dVkConfig& cfg);
void d3dvk_destroy(D3dVk* r);
// one ring packet (op, payload). Payload pointers must stay valid only for the call.
void d3dvk_exec(D3dVk* r, uint32_t op, const uint8_t* payload, uint32_t bytes);
// counters for the log: draws drawn, draws skipped (and why), pipelines, shaders
void d3dvk_stats(D3dVk* r, char* out, size_t n);
// the pipeline cache's current contents (for saving to disk; callable from another thread); false if none
bool d3dvk_pipeline_cache(D3dVk* r, std::vector<uint8_t>& out);
size_t d3dvk_pipeline_count(D3dVk* r);
