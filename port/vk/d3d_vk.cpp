// Vulkan renderer for the D3D9 command ring (d3d_vk.h). Overview:
// - resources: textures as VkImages (always VK_IMAGE_LAYOUT_GENERAL), vertex/index buffers in host-visible memory,
//   both sub-allocated from 64 MB blocks; uploads go through a per-frame arena as copy commands at their place in the
//   stream (D3D9 lets the game rewrite a resource between two draws of one frame);
// - shaders: d3dbc -> SPIR-V with vkd3d-shader. Constants (c#) are uniform buffers, textures are combined image
//   samplers, alpha test is a specialization constant of the pixel shader; vertex shaders are compiled per pixel
//   shader they are paired with (vkd3d's varying map links D3D9's outputs to the pixel shader's inputs);
// - state: blend, write masks, vertex layout, topology and attachment formats are pipeline state (cached by key);
//   depth/stencil, cull, bias, viewport and scissor are dynamic state; one push-descriptor set for all bindings;
// - D3D9 conventions: y flip and the half-pixel offset are in the viewport (negative height, +0.5 offset).
// Two frames in flight (2026-11-27): each frame has its own command buffer, fence and upload arena; a submit waits only
// for the frame before the previous one, so the CPU records frame N+1 while the GPU draws frame N. Resources the game
// releases are destroyed once the GPU has finished every frame that may use them (no mid-frame waits); a buffer the
// CPU rewrites while an earlier frame may still read it gets fresh memory (renaming) instead of a wait.
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <atomic>
#include "d3d_vk.h"

#include <math.h>
#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <vkd3d_shader.h>

#include "../recomp/d3d_ring_ops.h"

namespace {

// ---- bindings of the one descriptor set --------------------------------------------------------------------------------
enum : uint32_t
{
    B_VS_CONST = 0, B_PS_CONST = 1, B_VS_INT = 2, B_PS_INT = 3, B_VS_BOOL = 4, B_PS_BOOL = 5,
    B_ALPHA_REF = 6,                // pixel shaders: alpha-test reference (a buffer, so it is not compiled in)
    B_CLIP = 7,                     // vertex shaders: the 6 user clip planes (D3DRS_CLIPPLANEENABLE), 96 bytes
    B_PS_TEX = 8,                   // 16 pixel shader samplers: 8..23
    B_VS_TEX = 24,                  // 4 vertex shader samplers: 24..27
    B_COUNT = 28,
};
const uint32_t kVsConsts = 256, kPsConsts = 224;

uint32_t fourcc(const char* s) { return (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24); }
const uint32_t F_DXT1 = fourcc("DXT1"), F_DXT2 = fourcc("DXT2"), F_DXT3 = fourcc("DXT3"), F_DXT4 = fourcc("DXT4"),
               F_DXT5 = fourcc("DXT5"), F_ATI1 = fourcc("ATI1"), F_ATI2 = fourcc("ATI2"), F_INTZ = fourcc("INTZ"),
               F_NULL = fourcc("NULL");
bool is_depth_format(uint32_t f) { return f == 71 || f == 73 || f == 75 || f == 77 || f == 79 || f == 80 || f == 82 || f == 83 || f == F_INTZ; }

const VkComponentMapping kIdentity = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                      VK_COMPONENT_SWIZZLE_IDENTITY};
struct FormatInfo
{
    VkFormat vk;
    VkComponentMapping swz;         // for sampling (D3D9 channel semantics)
    uint32_t bpp, block;            // bytes per pixel, or bytes per 4x4 block
    bool known;
};
FormatInfo format_info(uint32_t f)
{
    const VkComponentSwizzle R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G, B = VK_COMPONENT_SWIZZLE_B,
                             A = VK_COMPONENT_SWIZZLE_A, I = VK_COMPONENT_SWIZZLE_IDENTITY, O = VK_COMPONENT_SWIZZLE_ONE,
                             Z = VK_COMPONENT_SWIZZLE_ZERO;
    auto fi = [](VkFormat vk, VkComponentMapping m, uint32_t bpp, uint32_t block = 0) { return FormatInfo{vk, m, bpp, block, true}; };
    switch (f)
    {
    case 21: return fi(VK_FORMAT_B8G8R8A8_UNORM, kIdentity, 4);
    case 22: return fi(VK_FORMAT_B8G8R8A8_UNORM, {I, I, I, O}, 4);
    case 32: return fi(VK_FORMAT_R8G8B8A8_UNORM, kIdentity, 4);
    case 33: return fi(VK_FORMAT_R8G8B8A8_UNORM, {I, I, I, O}, 4);
    case 31: return fi(VK_FORMAT_A2B10G10R10_UNORM_PACK32, kIdentity, 4);
    case 35: return fi(VK_FORMAT_A2R10G10B10_UNORM_PACK32, kIdentity, 4);
    case 23: return fi(VK_FORMAT_R5G6B5_UNORM_PACK16, kIdentity, 2);
    case 24: return fi(VK_FORMAT_A1R5G5B5_UNORM_PACK16, {I, I, I, O}, 2);
    case 25: return fi(VK_FORMAT_A1R5G5B5_UNORM_PACK16, kIdentity, 2);
    case 26: return fi(VK_FORMAT_B4G4R4A4_UNORM_PACK16, {G, R, A, B}, 2);   // D3D A4R4G4B4 read through B4G4R4A4
    case 28: return fi(VK_FORMAT_R8_UNORM, {Z, Z, Z, R}, 1);                 // A8
    case 50: return fi(VK_FORMAT_R8_UNORM, {R, R, R, O}, 1);                 // L8
    case 51: return fi(VK_FORMAT_R8G8_UNORM, {R, R, R, G}, 2);               // A8L8
    case 81: return fi(VK_FORMAT_R16_UNORM, {R, R, R, O}, 2);                // L16
    case 34: return fi(VK_FORMAT_R16G16_UNORM, {I, I, O, O}, 4);
    case 36: return fi(VK_FORMAT_R16G16B16A16_UNORM, kIdentity, 8);
    case 111: return fi(VK_FORMAT_R16_SFLOAT, {I, O, O, O}, 2);
    case 112: return fi(VK_FORMAT_R16G16_SFLOAT, {I, I, O, O}, 4);
    case 113: return fi(VK_FORMAT_R16G16B16A16_SFLOAT, kIdentity, 8);
    case 114: return fi(VK_FORMAT_R32_SFLOAT, {I, O, O, O}, 4);
    case 115: return fi(VK_FORMAT_R32G32_SFLOAT, {I, I, O, O}, 8);
    case 116: return fi(VK_FORMAT_R32G32B32A32_SFLOAT, kIdentity, 16);
    }
    if (f == F_DXT1) return fi(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, kIdentity, 0, 8);
    if (f == F_DXT2 || f == F_DXT3) return fi(VK_FORMAT_BC2_UNORM_BLOCK, kIdentity, 0, 16);
    if (f == F_DXT4 || f == F_DXT5) return fi(VK_FORMAT_BC3_UNORM_BLOCK, kIdentity, 0, 16);
    if (f == F_ATI1) return fi(VK_FORMAT_BC4_UNORM_BLOCK, kIdentity, 0, 8);
    if (f == F_ATI2) return fi(VK_FORMAT_BC5_UNORM_BLOCK, kIdentity, 0, 16);
    FormatInfo u = fi(VK_FORMAT_B8G8R8A8_UNORM, kIdentity, 4);
    u.known = false;
    return u;
}
VkFormat srgb_of(VkFormat f)
{
    switch (f)
    {
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK;
    default: return VK_FORMAT_UNDEFINED;
    }
}

// ---- D3D9 enums --------------------------------------------------------------------------------------------------------
enum RS : uint32_t
{
    CLIPPLANEENABLE = 152, ZENABLE = 7, FILLMODE = 8, ZWRITEENABLE = 14, ALPHATESTENABLE = 15, SRCBLEND = 19, DESTBLEND = 20, CULLMODE = 22,
    ZFUNC = 23, ALPHAREF = 24, ALPHAFUNC = 25, ALPHABLENDENABLE = 27, STENCILENABLE = 52, STENCILFAIL = 53,
    STENCILZFAIL = 54, STENCILPASS = 55, STENCILFUNC = 56, STENCILREF = 57, STENCILMASK = 58, STENCILWRITEMASK = 59,
    COLORWRITEENABLE = 168, BLENDOP = 171, SCISSORTESTENABLE = 174, SLOPESCALEDEPTHBIAS = 175, TWOSIDEDSTENCILMODE = 185,
    CCW_STENCILFAIL = 186, CCW_STENCILZFAIL = 187, CCW_STENCILPASS = 188, CCW_STENCILFUNC = 189, COLORWRITEENABLE1 = 190,
    COLORWRITEENABLE2 = 191, COLORWRITEENABLE3 = 192, BLENDFACTOR = 193, SRGBWRITEENABLE = 194, DEPTHBIAS = 195,
    SEPARATEALPHABLENDENABLE = 206, SRCBLENDALPHA = 207, DESTBLENDALPHA = 208, BLENDOPALPHA = 209,
};
VkBlendFactor blend_factor(uint32_t b)
{
    static const VkBlendFactor t[] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR};
    return b < 16 ? t[b] : VK_BLEND_FACTOR_ONE;
}
VkBlendOp blend_op(uint32_t o)
{
    static const VkBlendOp t[] = {VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                                  VK_BLEND_OP_MIN, VK_BLEND_OP_MAX};
    return o < 6 ? t[o] : VK_BLEND_OP_ADD;
}
VkCompareOp cmp_op(uint32_t c) { return c >= 1 && c <= 8 ? (VkCompareOp)(c - 1) : VK_COMPARE_OP_ALWAYS; }
VkStencilOp stencil_op(uint32_t o) { return o >= 1 && o <= 8 ? (VkStencilOp)(o - 1) : VK_STENCIL_OP_KEEP; }
VkSamplerAddressMode address_mode(uint32_t a)
{
    switch (a)
    {
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 5: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}
// D3DDECLTYPE -> vertex format and size
struct DeclType { VkFormat vk; uint32_t size; };
const DeclType kDeclTypes[17] = {
    {VK_FORMAT_R32_SFLOAT, 4}, {VK_FORMAT_R32G32_SFLOAT, 8}, {VK_FORMAT_R32G32B32_SFLOAT, 12},
    {VK_FORMAT_R32G32B32A32_SFLOAT, 16}, {VK_FORMAT_B8G8R8A8_UNORM, 4}, {VK_FORMAT_R8G8B8A8_USCALED, 4},
    {VK_FORMAT_R16G16_SSCALED, 4}, {VK_FORMAT_R16G16B16A16_SSCALED, 8}, {VK_FORMAT_R8G8B8A8_UNORM, 4},
    {VK_FORMAT_R16G16_SNORM, 4}, {VK_FORMAT_R16G16B16A16_SNORM, 8}, {VK_FORMAT_R16G16_UNORM, 4},
    {VK_FORMAT_R16G16B16A16_UNORM, 8}, {VK_FORMAT_A2B10G10R10_USCALED_PACK32, 4}, {VK_FORMAT_A2B10G10R10_SNORM_PACK32, 4},
    {VK_FORMAT_R16G16_SFLOAT, 4}, {VK_FORMAT_R16G16B16A16_SFLOAT, 8}};
const char* const kUsageNames[14] = {"POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
                                     "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE"};

// Built-in fixed-function shaders (D3D9 bytecode, compiled by vkd3d-shader like the game's own):
//   vs_3_0: dcl_position v0; dcl_texcoord v1; dcl_position o0; dcl_texcoord o1; mad o0, v0, c0, c1; mov o1, v1
//   ps_3_0: dcl_texcoord v0; dcl_2d s0; texld r0, v0, s0; mov oC0, r0
const uint32_t kFfpVs = 0xfff00001u, kFfpPs = 0xfff00002u;
const uint32_t kFfpVsTokens[] = {0xfffe0300u, 0x0200001fu, 0x80000000u, 0x900f0000u, 0x0200001fu, 0x80000005u, 0x900f0001u,
                                 0x0200001fu, 0x80000000u, 0xe00f0000u, 0x0200001fu, 0x80000005u, 0xe00f0001u,
                                 0x04000004u, 0xe00f0000u, 0x90e40000u, 0xa0e40000u, 0xa0e40001u,
                                 0x02000001u, 0xe00f0001u, 0x90e40001u, 0x0000ffffu};
const uint32_t kFfpPsTokens[] = {0xffff0300u, 0x0200001fu, 0x80000005u, 0x900f0000u, 0x0200001fu, 0x90000000u, 0xa00f0800u,
                                 0x03000042u, 0x800f0000u, 0x90e40000u, 0xa0e40800u,
                                 0x02000001u, 0x800f0800u, 0x80e40000u, 0x0000ffffu};

struct Elem { uint32_t stream, offset, type, usage, index; };
std::vector<Elem> fvf_elements(uint32_t fvf)
{
    std::vector<Elem> el;
    uint32_t off = 0, pos = fvf & 0x400e;
    if (pos == 0x004) { el.push_back({0, off, 3, 9, 0}); off += 16; }
    else if (pos)
    {
        el.push_back({0, off, pos == 0x4002 ? 3u : 2u, 0, 0});
        off += pos == 0x4002 ? 16 : 12;
        uint32_t betas = pos >= 0x006 && pos <= 0x00e ? (pos - 0x004) / 2 : 0;
        if (betas) { el.push_back({0, off, (betas < 4 ? betas : 4) - 1, 1, 0}); off += 4 * betas; }
    }
    if (fvf & 0x010) { el.push_back({0, off, 2, 3, 0}); off += 12; }
    if (fvf & 0x020) { el.push_back({0, off, 0, 4, 0}); off += 4; }
    if (fvf & 0x040) { el.push_back({0, off, 4, 10, 0}); off += 4; }
    if (fvf & 0x080) { el.push_back({0, off, 4, 10, 1}); off += 4; }
    uint32_t ntex = (fvf >> 8) & 15;
    for (uint32_t i = 0; i < ntex; ++i)
    {
        uint32_t comps = (const uint32_t[]){2, 3, 4, 1}[(fvf >> (16 + 2 * i)) & 3];
        el.push_back({0, off, comps - 1, 5, i});
        off += 4 * comps;
    }
    return el;
}
float fbits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// ---- memory ------------------------------------------------------------------------------------------------------------
struct Block { VkDeviceMemory mem; VkDeviceSize size; uint8_t* map; std::map<VkDeviceSize, VkDeviceSize> free_ranges; };
struct Alloc { VkDeviceMemory mem = VK_NULL_HANDLE; VkDeviceSize offset = 0, size = 0; uint8_t* map = nullptr; int block = -1, type = -1; };

struct Tex
{
    uint32_t id, kind, fmt, w, h, depth, levels, usage, layers;
    FormatInfo fi;
    VkFormat vk;
    VkImage image = VK_NULL_HANDLE;
    Alloc mem;
    bool is_depth, is_target, is_null, filterable, has_srgb;
    VkImageView sample_view = VK_NULL_HANDLE, srgb_view = VK_NULL_HANDLE, depth_sample_view = VK_NULL_HANDLE;
    std::map<uint32_t, VkImageView> target_views;
    VkImageViewType view_type;
};
struct Buf
{
    uint32_t id, size, kind;
    VkBuffer buf = VK_NULL_HANDLE;
    Alloc mem;
    uint64_t used_serial = 0;
    // the buffer's contents at the current point of the stream, kept once an upload had to go through a GPU copy (the
    // mapped memory then lags behind until that copy runs); renaming and triangle fans read this
    std::vector<uint8_t> shadow;
    const uint8_t* cpu() const { return shadow.empty() ? mem.map : shadow.data(); }
};
struct Shader
{
    uint32_t id, stage;
    std::vector<uint32_t> tokens;
    vkd3d_shader_scan_signature_info sig{};
    std::vector<vkd3d_shader_descriptor_info> descs;
    bool ok = false, uses_int = false, uses_bool = false;
    uint32_t hash = 0;              // FNV-1a of the bytecode: the same shader under the same name in every run (logs)
    uint32_t cbytes = 0;            // float constant bytes the shader reads (c0..cN), 256-byte rounded; full set if unsure
    // pixel shaders: one module per D3DCMP alpha-test function (vkd3d needs it at compile time; 8 = always = off),
    // compiled on first use; the reference value is a specialization constant
    VkShaderModule ps_modules[9] = {};
    bool ps_failed[9] = {};
    // ps_1_x: `tex tN` declares no texture type, so vkd3d needs the bound textures' dimensions at compile time (cube
    // and volume maps in World Racing); modules per (alpha function, dimensions), dims 0 = all 2D uses ps_modules
    bool sm1 = false;
    std::map<uint32_t, VkShaderModule> sm1_modules;
    std::string name;
    // pipeline libraries (VK_EXT_graphics_pipeline_library), compiled on a worker as soon as the game creates the shader,
    // so a draw only links: vertex shaders use fixed ps_2_x input slots (vs_canon) instead of one module per pixel shader
    bool sm3 = false;
    VkShaderModule vs_canon = VK_NULL_HANDLE;
    VkPipeline lib = VK_NULL_HANDLE;            // vs: pre-rasterization library; ps: fragment library, alpha test off
    std::map<uint32_t, VkPipeline> ps_lib_af;   // ps: fragment libraries with alpha test (per D3DCMP function)
    std::map<uint32_t, std::pair<VkShaderModule, VkPipeline>> clip_vs;   // vs: per clip-plane mask (module, library)
    std::shared_future<void> job;
    std::shared_ptr<std::atomic<bool>> claimed;    // the job was taken (by a worker, or by a draw that needed it now)
    std::function<void()> run;                     // runs the job if nobody took it yet
};
struct Decl { std::vector<Elem> el; uint32_t key; };
struct Stream { uint32_t id = 0, offset = 0, stride = 0, freq = 1; };
struct Target { uint32_t id = 0, face = 0, level = 0; };

} // namespace

struct D3dVk
{
    D3dVkConfig cfg;
    VkDevice dev;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties memprops;
    PFN_vkCmdPushDescriptorSetKHR push_descriptors = nullptr;
    VkFormat depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
    bool bc = true, mirror_once = true, aniso = false;
    float max_aniso = 1;

    // memory pools: 0 images, 1 buffers
    std::vector<Block> blocks[2][VK_MAX_MEMORY_TYPES];

    static const int kSlots = 2;      // frames in flight
    VkCommandPool pools[kSlots];
    VkCommandBuffer cbs[kSlots];
    VkFence fences[kSlots];
    bool pending[kSlots] = {};
    uint64_t slot_serial[kSlots] = {};
    int slot = 0;
    VkCommandPool pool;               // the recording slot's
    VkCommandBuffer cb;
    uint64_t serial = 1;              // the command buffer being recorded; bumped at every submit
    uint64_t completed = 0;           // every submit up to this serial has finished on the GPU

    VkBuffer arena_bufs[kSlots]; Alloc arenas[kSlots];
    VkBuffer arena_buf; Alloc arena; VkDeviceSize arena_size = 48u << 20, arena_used = 0;

    // destroyed once `serial` has completed
    struct DeadTex { uint64_t serial; std::unique_ptr<Tex> t; };
    struct DeadBuf { uint64_t serial; VkBuffer buf; Alloc mem; };
    std::vector<DeadTex> dead_tex;
    std::vector<DeadBuf> dead_buf;

    // counters for the log (since the last stats call)
    uint64_t st_pipelines = 0, st_submits = 0, st_renames = 0, st_rename_kb = 0, st_gpu_copies = 0, st_waits = 0;
    uint64_t st_nooverwrite = 0, st_discards = 0;
    uint64_t st_barriers = 0, st_uploads = 0, st_upload_kb = 0, st_img_clears = 0, st_blits = 0, st_dedicated = 0, dedicated_bytes = 0;   // outside-pass GPU work
    uint64_t st_const_bytes = 0, st_pipe_lookups = 0, st_pushes = 0, st_pushed = 0, st_pipe_binds = 0, st_passes = 0;
    uint64_t st_max_draws = 0, st_frame_draws0 = 0;
    double st_submit_ms = 0;
    // GPU time for the log: a timestamp at the start and the end of every submit, read once its fence has signalled
    // (never waited for). Work of two submits can overlap in the timestamps: only the time after the last end counts.
    VkQueryPool ts_pool = VK_NULL_HANDLE;
    uint64_t ts_mask = 0, ts_last_end = 0;
    // one frame in 600: GPU time of every render pass (timestamps before and after it), logged once that frame's fence
    // has signalled, to see where the GPU's time goes on the console
    static const uint32_t kPassMax = 128;
    VkQueryPool pt_pool = VK_NULL_HANDLE;
    bool pt_on = false, pt_open = false;
    int pt_slot = -1;
    uint32_t pt_n = 0;
    uint64_t pt_draws0 = 0;
    struct PassInfo { uint32_t w, h, ncolor, depth; uint64_t draws; } pt_info[kPassMax];
    // the same sampled frame: GPU time of each draw (timestamps around it), summed per pixel and per vertex shader
    static const uint32_t kDrawMax = 8192;
    VkQueryPool dq_pool = VK_NULL_HANDLE;
    uint32_t dq_n = 0;
    struct DrawInfo { uint32_t vs, ps, pass; } dq_info[kDrawMax];
    void dq_begin() { if (pt_open && dq_pool && dq_n < kDrawMax) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dq_pool, dq_n * 2); }
    void dq_end()
    {
        if (!pt_open || !dq_pool || dq_n >= kDrawMax) return;
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, dq_pool, dq_n * 2 + 1);
        dq_info[dq_n++] = {vs, ps, pt_n};
    }
    double st_gpu_ms = 0;
    uint64_t st_gpu_n = 0;
    double st_pipe_ms = 0, st_pipe_max_ms = 0, st_wait_ms = 0;
    VkPipelineCache pcache = VK_NULL_HANDLE;

    // dynamic state last recorded into this command buffer (skipped when unchanged)
    struct DynState
    {
        bool valid = false;
        VkViewport vp; VkRect2D sc; uint32_t bf, cull, z, zw, zf, bias_on, bias, slope, st, sops[2][4], masks[3];
    } dyn;
    VkBuffer zero_buf; Alloc zero_mem;

    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipe_layout;
    std::unordered_map<std::string, VkPipeline> pipelines;
    std::unordered_map<uint64_t, VkShaderModule> vs_modules;         // (vs id << 32 | ps id)
    // ---- pipeline libraries: worker threads, and the small vertex-input / fragment-output libraries by key
    std::unordered_map<std::string, VkPipeline> vi_libs, fo_libs;
    std::mutex log_mx;
    std::mutex pool_mx;
    std::condition_variable pool_cv;
    std::deque<std::function<void()>> pool_q;
    std::vector<std::thread> workers;
    bool pool_stop = false;
    uint64_t st_libs = 0, st_late_libs = 0, st_links = 0;
    float alpha_ref_up = -1; VkDeviceSize alpha_ref_off = 0;
    float clip[6][4] = {}; uint32_t clip_ver = 1, clip_up_ver = 0;
    std::shared_future<void> run_job(std::function<void()> fn)
    {
        auto task = std::make_shared<std::packaged_task<void()>>(std::move(fn));
        std::shared_future<void> f = task->get_future().share();
        if (workers.empty()) { (*task)(); return f; }
        { std::lock_guard<std::mutex> l(pool_mx); pool_q.push_back([task] { (*task)(); }); }
        pool_cv.notify_one();
        return f;
    }
    void start_pool(int n)
    {
        for (int i = 0; i < n; ++i)
            workers.emplace_back([this] {
                for (;;)
                {
                    std::function<void()> fn;
                    {
                        std::unique_lock<std::mutex> l(pool_mx);
                        pool_cv.wait(l, [this] { return pool_stop || !pool_q.empty(); });
                        if (pool_q.empty()) return;
                        fn = std::move(pool_q.front());
                        pool_q.pop_front();
                    }
                    fn();
                }
            });
    }
    void stop_pool()
    {
        { std::lock_guard<std::mutex> l(pool_mx); pool_stop = true; }
        pool_cv.notify_all();
        for (auto& t : workers) t.join();
        workers.clear();
    }
    struct SamplerKey
    {
        uint32_t v[11];
        bool operator==(const SamplerKey& o) const { return !memcmp(v, o.v, sizeof v); }
    };
    struct SamplerHash
    {
        size_t operator()(const SamplerKey& k) const
        {
            uint64_t h = 1469598103934665603ull;
            for (uint32_t x : k.v) { h ^= x; h *= 1099511628211ull; }
            return (size_t)h;
        }
    };
    std::unordered_map<SamplerKey, VkSampler, SamplerHash> samplers;
    std::string pkey;                 // pipeline key buffer, reused (no allocation per draw)

    // What the last draw used, so a draw does again only what changed. Versions are bumped where the state changes:
    // pipe_ver: anything in the pipeline key except the textures' types; tex_ver: bound textures, samplers, and any
    // texture created or destroyed. Passes, shaders created/destroyed and command buffers reset the rest.
    uint64_t pipe_ver = 1, tex_ver = 1;
    struct { bool valid = false, instanced = false, alpha = false, up = false; uint64_t ver = 0; VkPrimitiveTopology topo; uint32_t dims = 0, up_stride = 0; VkPipeline pipe; } lastp;
    struct { bool valid = false; uint64_t ver = 0; uint32_t dims = 0; } lastdims;
    struct PushedImage { VkSampler smp; VkImageView view; };
    struct PushedUbo { VkBuffer buf; VkDeviceSize off, range; };
    bool push_known[B_COUNT] = {};     // binding b holds pushed_img[b] / pushed_ubo[b] in this command buffer
    PushedImage pushed_img[B_COUNT];
    PushedUbo pushed_ubo[8];
    struct { bool valid = false; uint32_t vs = 0, ps = 0; uint64_t ver = 0; } lasti;   // images pushed for these
    void forget_push() { memset(push_known, 0, sizeof push_known); lasti.valid = false; }
    void forget_state() { forget_push(); lastp.valid = false; lastdims.valid = false; dyn_dirty = true; }
    bool dyn_dirty = true;             // a state set_dynamic_state() reads may have changed
    // direct-mapped in front of the hash maps, emptied when a resource is created or destroyed
    template <class T> struct Near { uint32_t id[256]; T* p[256]; void clear() { memset(p, 0, sizeof p); } };
    Near<Buf> near_buf{};
    Near<Tex> near_tex{};
    Buf* buf_of(uint32_t id)
    {
        uint32_t k = id & 255;
        if (near_buf.p[k] && near_buf.id[k] == id) return near_buf.p[k];
        auto it = bufs.find(id);
        if (it == bufs.end()) return nullptr;
        near_buf.id[k] = id;
        return near_buf.p[k] = it->second.get();
    }
    Tex* tex_of(uint32_t id)
    {
        uint32_t k = id & 255;
        if (near_tex.p[k] && near_tex.id[k] == id) return near_tex.p[k];
        auto it = tex.find(id);
        if (it == tex.end() || !it->second) return nullptr;
        near_tex.id[k] = id;
        return near_tex.p[k] = it->second.get();
    }
    VkImage dummy_img[3]; Alloc dummy_mem[3]; VkImageView dummy_view[3];   // 2d, cube, 3d

    // hash maps: several lookups per draw among thousands of buffers and textures (a tree walk each was a cache miss chain)
    std::unordered_map<uint32_t, std::unique_ptr<Tex>> tex;
    std::unordered_map<uint32_t, std::unique_ptr<Buf>> bufs;
    std::unordered_map<uint32_t, std::unique_ptr<Shader>> shaders;
    std::unordered_map<uint32_t, std::unique_ptr<Decl>> decls;
    std::unordered_map<uint32_t, std::unique_ptr<Decl>> fvf_decls;
    uint32_t next_decl_key = 1;

    // D3D9 state
    uint32_t rs[256];
    uint32_t ss[20][14];
    uint32_t texs[20] = {};
    uint32_t vs = 0, ps = 0, indices = 0, decl = 0, fvf = 0;
    float vsc[kVsConsts * 4] = {}, psc[kPsConsts * 4] = {};
    uint64_t vsc_ver = 1, psc_ver = 1, vsc_up_ver = 0, psc_up_ver = 0;
    uint32_t vsc_up_bytes = 0, psc_up_bytes = 0;
    VkDeviceSize vsc_off = 0, psc_off = 0;
    Stream streams[16];
    Target rt[4];
    uint32_t depth = 0;
    float viewport[6] = {0, 0, 1280, 720, 0, 1};
    int32_t scissor[4] = {0, 0, 1280, 720};

    // the open rendering pass
    bool pass_open = false;
    struct { VkImageView view; VkFormat fmt; Tex* t; } pass_color[4];
    uint32_t pass_ncolor = 0;
    VkImageView pass_depth_view = VK_NULL_HANDLE; Tex* pass_depth = nullptr;
    uint32_t pass_w = 0, pass_h = 0;
    VkPipeline bound_pipe = VK_NULL_HANDLE;
    // vertex/index buffers bound in this command buffer (bindings last for the whole command buffer, across passes):
    // a draw binds only what changed. A buffer bound here cannot be destroyed (and its handle reused) before the
    // command buffer completes (used_serial), so equal handles are the same buffer.
    VkBuffer bound_vb[17]; VkDeviceSize bound_vbo[17];
    VkBuffer bound_ib = VK_NULL_HANDLE; VkDeviceSize bound_ibo = 0; VkIndexType bound_it = VK_INDEX_TYPE_UINT16;
    void bind_vb(uint32_t s, VkBuffer b, VkDeviceSize o)
    {
        if (bound_vb[s] == b && bound_vbo[s] == o) return;
        vkCmdBindVertexBuffers(cb, s, 1, &b, &o);
        bound_vb[s] = b; bound_vbo[s] = o;
    }
    void bind_ib(VkBuffer b, VkDeviceSize o, VkIndexType t)
    {
        if (bound_ib == b && bound_ibo == o && bound_it == t) return;
        vkCmdBindIndexBuffer(cb, b, o, t);
        bound_ib = b; bound_ibo = o; bound_it = t;
    }
    std::map<uint64_t, std::unique_ptr<Tex>> sub_depth;       // depth stand-ins for targets bigger than the depth surface

    // statistics and messages
    uint64_t draws = 0, skipped_noshader = 0, skipped_shader = 0, skipped_pipe = 0, skipped_other = 0, frames = 0;
    std::set<std::string> warned;
    void warn(const std::string& m)
    {
        std::lock_guard<std::mutex> l(log_mx);
        if (warned.size() > 400 || !warned.insert(m).second) return;
        std::string s = "[vk] " + m + "\n";
        cfg.log(s.c_str());
    }

    // ---- memory ------------------------------------------------------------------------------------------------------
    int mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags prefer)
    {
        int best = -1;
        for (uint32_t i = 0; i < memprops.memoryTypeCount; ++i)
        {
            if (!(bits & (1u << i)) || (memprops.memoryTypes[i].propertyFlags & want) != want) continue;
            if ((memprops.memoryTypes[i].propertyFlags & prefer) == prefer) return (int)i;
            if (best < 0) best = (int)i;
        }
        return best;
    }
    bool alloc(int pool, const VkMemoryRequirements& req, bool host, Alloc& out)
    {
        VkMemoryPropertyFlags want = host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0;
        int type = mem_type(req.memoryTypeBits, want, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type < 0) return false;
        bool mappable = (memprops.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        VkDeviceSize align = req.alignment < 256 ? 256 : req.alignment;
        auto& list = blocks[pool][type];
        for (int pass = 0; pass < 2; ++pass)
        {
            for (size_t b = 0; b < list.size(); ++b)
                for (auto it = list[b].free_ranges.begin(); it != list[b].free_ranges.end(); ++it)
                {
                    VkDeviceSize start = (it->first + align - 1) & ~(align - 1), end = it->first + it->second;
                    if (start + req.size > end) continue;
                    VkDeviceSize f0 = it->first, f1 = end;
                    list[b].free_ranges.erase(it);
                    if (start > f0) list[b].free_ranges[f0] = start - f0;
                    if (start + req.size < f1) list[b].free_ranges[start + req.size] = f1 - (start + req.size);
                    out = {list[b].mem, start, req.size, list[b].map ? list[b].map + start : nullptr, (int)b, type};
                    return true;
                }
            if (pass) break;
            VkDeviceSize size = req.size + align > (64u << 20) ? req.size + align : (64u << 20);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, size, (uint32_t)type};
            Block blk{};
            if (vkAllocateMemory(dev, &ai, nullptr, &blk.mem) != VK_SUCCESS) return false;
            blk.size = size;
            if (mappable) vkMapMemory(dev, blk.mem, 0, size, 0, (void**)&blk.map);
            blk.free_ranges[0] = size;
            list.push_back(std::move(blk));
        }
        return false;
    }
    // block -2: an image's own VkDeviceMemory (alloc_dedicated), freed with the image
    bool alloc_dedicated(const VkMemoryRequirements& req, VkImage image, Alloc& out)
    {
        int type = mem_type(req.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type < 0) return false;
        VkMemoryDedicatedAllocateInfo di{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, image, VK_NULL_HANDLE};
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &di, req.size, (uint32_t)type};
        if (vkAllocateMemory(dev, &ai, nullptr, &out.mem) != VK_SUCCESS) return false;
        out.offset = 0; out.size = req.size; out.map = nullptr; out.block = -2; out.type = type;
        dedicated_bytes += req.size;
        return true;
    }
    void release(int pool, Alloc& a)
    {
        if (a.block == -2) { vkFreeMemory(dev, a.mem, nullptr); dedicated_bytes -= a.size; --st_dedicated; a = Alloc{}; return; }
        if (a.block < 0) return;
        auto& fr = blocks[pool][a.type][a.block].free_ranges;
        VkDeviceSize off = a.offset, size = a.size;
        auto next = fr.lower_bound(off);
        if (next != fr.end() && next->first == off + size) { size += next->second; fr.erase(next); }
        auto prev = fr.lower_bound(off);
        if (prev != fr.begin())
        {
            --prev;
            if (prev->first + prev->second == off) { off = prev->first; size += prev->second; fr.erase(prev); }
        }
        fr[off] = size;
        a = Alloc{};
    }

    // ---- command buffer --------------------------------------------------------------------------------------------------
    void begin_cb()
    {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        bound_pipe = VK_NULL_HANDLE;
        for (VkBuffer& b : bound_vb) b = VK_NULL_HANDLE;
        bound_ib = VK_NULL_HANDLE;
        vsc_up_ver = psc_up_ver = 0;
        vsc_up_bytes = psc_up_bytes = 0;
        dyn.valid = false;
        forget_state();
        if (ts_pool)
        {
            vkCmdResetQueryPool(cb, ts_pool, (uint32_t)slot * 2, 2);
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ts_pool, (uint32_t)slot * 2);
        }
        static const uint64_t pt_every = getenv("FNV_GPU_PASS_EVERY") ? strtoull(getenv("FNV_GPU_PASS_EVERY"), nullptr, 10) : 0;
        if (pt_pool && pt_slot < 0 && pt_every && frames % pt_every == pt_every / 2)
        {
            vkCmdResetQueryPool(cb, pt_pool, 0, kPassMax * 2);
            if (dq_pool) vkCmdResetQueryPool(cb, dq_pool, 0, kDrawMax * 2);
            dq_n = 0;
            pt_on = true;
            pt_n = 0;
        }
        barrier();            // orders this frame after the earlier, possibly still running submits
    }
    void report_draw_times()
    {
        uint32_t n = dq_n;
        std::vector<uint64_t> q(n * 2);
        if (!n || vkGetQueryPoolResults(dev, dq_pool, 0, n * 2, q.size() * 8, q.data(), 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
        struct Sum { double ms = 0; uint32_t draws = 0, size = 0, hash = 0, pass = 0; double pass_ms = 0; };
        std::map<uint32_t, Sum> by_ps, by_vs;
        double all = 0;
        for (uint32_t i = 0; i < n; ++i)
        {
            uint64_t a = q[i * 2] & ts_mask, e = q[i * 2 + 1] & ts_mask;
            double v = e >= a ? (double)(e - a) * props.limits.timestampPeriod / 1e6 : 0;
            all += v;
            for (int k = 0; k < 2; ++k)
            {
                uint32_t id = k ? dq_info[i].vs : dq_info[i].ps;
                Sum& m = (k ? by_vs : by_ps)[id];
                m.ms += v; ++m.draws;
                if (v > m.pass_ms) { m.pass_ms = v; m.pass = dq_info[i].pass; }
                auto it = shaders.find(id);
                if (it != shaders.end()) { m.hash = it->second->hash; m.size = (uint32_t)it->second->tokens.size(); }
            }
        }
        for (int k = 0; k < 2; ++k)
        {
            std::vector<std::pair<double, uint32_t>> v;
            for (auto& [id, m] : k ? by_vs : by_ps) v.push_back({m.ms, id});
            std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.first > y.first; });
            char b[2048];
            int o = snprintf(b, sizeof b, "[gpu] %s by GPU time (%u draws timed one by one, %.2f ms):", k ? "vertex shaders" : "pixel shaders", n, all);
            for (size_t j = 0; j < v.size() && j < 10 && o < (int)sizeof b - 100; ++j)
            {
                Sum& m = (k ? by_vs : by_ps)[v[j].second];
                o += snprintf(b + o, sizeof b - o, " %08x (%u tokens) %u draws %.2f ms, slowest draw %.2f ms in pass #%u;", m.hash, m.size, m.draws, m.ms, m.pass_ms, m.pass);
            }
            snprintf(b + o, sizeof b - o, "\n");
            cfg.log(b);
        }
    }
    void barrier()
    {
        ++st_barriers;
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    void submit(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal)
    {
        end_pass();
        if (ts_pool) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool, (uint32_t)slot * 2 + 1);
        if (pt_on) { pt_on = false; pt_slot = slot; }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        if (wait) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &wait; si.pWaitDstStageMask = &wait_stage; }
        if (signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &signal; }
        auto t0 = std::chrono::steady_clock::now();
        VkResult r = vkQueueSubmit(cfg.queue, 1, &si, fences[slot]);
        st_submit_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (r != VK_SUCCESS) warn("vkQueueSubmit failed: " + std::to_string(r));
        pending[slot] = true;
        slot_serial[slot] = serial;
        ++serial;
        ++st_submits;
        slot = (slot + 1) % kSlots;
        wait_slot(slot);                               // the frame before the previous one: its buffers are reused now
        vkResetCommandPool(dev, pools[slot], 0);
        pool = pools[slot];
        cb = cbs[slot];
        arena_buf = arena_bufs[slot];
        arena = arenas[slot];
        arena_used = 0;
        reap();
        begin_cb();
    }
    void wait_slot(int i)
    {
        if (!pending[i]) return;
        if (vkGetFenceStatus(dev, fences[i]) != VK_SUCCESS)
        {
            auto t0 = std::chrono::steady_clock::now();
            vkWaitForFences(dev, 1, &fences[i], VK_TRUE, UINT64_MAX);
            st_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ++st_waits;
        }
        vkResetFences(dev, 1, &fences[i]);
        pending[i] = false;
        uint64_t t[2];
        if (ts_pool && vkGetQueryPoolResults(dev, ts_pool, (uint32_t)i * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        {
            uint64_t a = t[0] & ts_mask, b = t[1] & ts_mask;
            if (a < ts_last_end && ts_last_end <= b) a = ts_last_end;
            if (b >= a) { st_gpu_ms += (double)(b - a) * props.limits.timestampPeriod / 1e6; ++st_gpu_n; }
            ts_last_end = b;
        }
        if (i == pt_slot)
        {
            pt_slot = -1;
            std::vector<uint64_t> q(pt_n * 2);
            if (pt_n && vkGetQueryPoolResults(dev, pt_pool, 0, pt_n * 2, q.size() * 8, q.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            {
                std::vector<std::pair<double, uint32_t>> ms;
                double sum = 0;
                for (uint32_t k = 0; k < pt_n; ++k)
                {
                    uint64_t a = q[k * 2] & ts_mask, b = q[k * 2 + 1] & ts_mask;
                    double v = b >= a ? (double)(b - a) * props.limits.timestampPeriod / 1e6 : 0;
                    ms.push_back({v, k});
                    sum += v;
                }
                std::sort(ms.begin(), ms.end(), [](auto& x, auto& y) { return x.first > y.first; });
                char b[2048];
                int k = snprintf(b, sizeof b, "[gpu] sampled frame: %u passes, %.2f ms inside passes; slowest:", pt_n, sum);
                for (size_t j = 0; j < ms.size() && j < 12 && k < (int)sizeof b - 80; ++j)
                {
                    const PassInfo& p = pt_info[ms[j].second];
                    k += snprintf(b + k, sizeof b - k, " #%u %ux%u%s%s %llu draws %.2f ms;", ms[j].second, p.w, p.h,
                                  p.ncolor ? "" : " depth-only", p.ncolor > 1 ? " MRT" : "", (unsigned long long)p.draws, ms[j].first);
                }
                // between passes: barriers, clears, copies, uploads (pass k's end to pass k+1's start)
                double gaps = 0, gmax = 0;
                uint32_t gat = 0;
                for (uint32_t j = 0; j + 1 < pt_n; ++j)
                {
                    uint64_t e = q[j * 2 + 1] & ts_mask, nb = q[j * 2 + 2] & ts_mask;
                    double g = nb >= e ? (double)(nb - e) * props.limits.timestampPeriod / 1e6 : 0;
                    gaps += g;
                    if (g > gmax) { gmax = g; gat = j; }
                }
                k += snprintf(b + k, sizeof b - k, " between passes %.2f ms (most after #%u: %.2f ms)\n", gaps, gat, gmax);
                cfg.log(b);
                report_draw_times();
            }
        }
        if (slot_serial[i] > completed) completed = slot_serial[i];
    }
    // resources released by the game: destroyed once no submitted frame can use them any more
    void reap()
    {
        size_t k = 0;
        for (size_t i = 0; i < dead_tex.size(); ++i)
            if (dead_tex[i].serial <= completed) destroy_tex(*dead_tex[i].t);
            else dead_tex[k++] = std::move(dead_tex[i]);
        dead_tex.resize(k);
        k = 0;
        for (size_t i = 0; i < dead_buf.size(); ++i)
            if (dead_buf[i].serial <= completed) { vkDestroyBuffer(dev, dead_buf[i].buf, nullptr); release(1, dead_buf[i].mem); }
            else dead_buf[k++] = dead_buf[i];
        dead_buf.resize(k);
    }
    void retire_tex(std::unique_ptr<Tex> t)
    {
        for (uint32_t c = 0; c < pass_ncolor; ++c)
            if (pass_color[c].t == t.get()) { end_pass(); break; }
        if (pass_depth == t.get()) end_pass();
        dead_tex.push_back({serial, std::move(t)});
    }
    void retire_buf(Buf& b)
    {
        dead_buf.push_back({serial, b.buf, b.mem});
        b.buf = VK_NULL_HANDLE;
        b.mem = Alloc{};
    }
    void arena_reserve(VkDeviceSize n)
    {
        if (arena_used + n <= arena_size || n > arena_size) return;
        bool reopen = pass_open;
        submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
        if (reopen) begin_pass();
    }
    VkDeviceSize arena_put(const void* data, VkDeviceSize n, VkDeviceSize align = 16)
    {
        VkDeviceSize a = align < props.limits.minUniformBufferOffsetAlignment ? props.limits.minUniformBufferOffsetAlignment : align;
        VkDeviceSize off = (arena_used + a - 1) & ~(a - 1);
        if (off + n > arena_size)
        {
            bool reopen = pass_open;
            submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE);
            if (reopen) begin_pass();
            off = 0;
        }
        if (n > arena_size) { warn("arena too small for " + std::to_string(n) + " bytes"); n = arena_size; }
        if (data) memcpy(arena.map + off, data, n);
        arena_used = off + n;
        return off;
    }

    // ---- textures ----------------------------------------------------------------------------------------------------------
    VkImageView make_view(Tex& t, VkImageViewType type, VkFormat fmt, VkComponentMapping swz, uint32_t base_level, uint32_t levels,
                          uint32_t base_layer, uint32_t layers, VkImageAspectFlags aspect)
    {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t.image;
        vi.viewType = type;
        vi.format = fmt;
        vi.components = swz;
        vi.subresourceRange = {aspect, base_level, levels, base_layer, layers};
        VkImageView v = VK_NULL_HANDLE;
        if (vkCreateImageView(dev, &vi, nullptr, &v) != VK_SUCCESS) warn("image view failed");
        return v;
    }
    void to_general(VkImage img, VkImageAspectFlags aspect)
    {
        end_pass();
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    void destroy_tex(Tex& t)
    {
        for (auto& v : t.target_views) vkDestroyImageView(dev, v.second, nullptr);
        if (t.sample_view) vkDestroyImageView(dev, t.sample_view, nullptr);
        if (t.srgb_view) vkDestroyImageView(dev, t.srgb_view, nullptr);
        if (t.image) vkDestroyImage(dev, t.image, nullptr);
        release(0, t.mem);
    }
    void create_texture(uint32_t id, uint32_t kind, uint32_t fmt, uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t usage)
    {
        near_tex.clear();
        ++tex_ver;
        auto old = tex.find(id);
        if (old != tex.end())
        {
            retire_tex(std::move(old->second));               // the GPU may still use it: destroyed later
            tex.erase(old);
        }
        auto t = std::make_unique<Tex>();
        t->id = id; t->kind = kind; t->fmt = fmt; t->w = w ? w : 1; t->h = h ? h : 1; t->depth = d ? d : 1; t->usage = usage;
        t->is_null = fmt == F_NULL;
        t->is_depth = kind == 4 || is_depth_format(fmt);
        t->is_target = kind == 3 || (usage & 1) != 0;
        t->fi = format_info(fmt);
        if (!t->fi.known && !t->is_depth && !t->is_null) warn("texture format " + std::to_string(fmt) + " treated as BGRA8");
        t->vk = t->is_depth ? depth_format : t->fi.vk;
        if (t->is_null) t->vk = VK_FORMAT_R8_UNORM;
        if (t->fi.block && (!bc || t->is_target)) { warn("block-compressed texture without BC support or as a target"); }
        t->layers = kind == 1 ? 6 : 1;
        uint32_t maxdim = t->w > t->h ? t->w : t->h;
        if (kind == 2 && t->depth > maxdim) maxdim = t->depth;
        uint32_t max_levels = 1;
        while ((maxdim >> max_levels) > 0) ++max_levels;
        t->levels = levels == 0 || levels > max_levels ? max_levels : levels;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(cfg.phys, t->vk, &fp);
        t->filterable = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        t->has_srgb = !t->is_depth && srgb_of(t->vk) != VK_FORMAT_UNDEFINED;

        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.flags = (kind == 1 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) | (t->has_srgb ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0);
        ci.imageType = kind == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ci.format = t->vk;
        ci.extent = {t->w, t->h, kind == 2 ? t->depth : 1};
        ci.mipLevels = t->levels;
        ci.arrayLayers = t->layers;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (t->is_depth) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        else if (!t->fi.block && (t->is_target || (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)))
            ci.usage |= (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev, &ci, nullptr, &t->image) != VK_SUCCESS)
        {
            warn("texture " + std::to_string(t->w) + "x" + std::to_string(t->h) + " format " + std::to_string(fmt) + " not created");
            return;
        }
        VkMemoryDedicatedRequirements dr{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 req2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dr};
        VkImageMemoryRequirementsInfo2 ri{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, nullptr, t->image};
        vkGetImageMemoryRequirements2(dev, &ri, &req2);
        const VkMemoryRequirements& req = req2.memoryRequirements;
        // targets the driver wants alone get their own memory: OunceVK compresses those (>= 2 MiB) and ZCULLs depth
        // capped: the game's start-up video-memory probe makes ~1000 1024x1024 targets; dedicating all of them ran the
        // console out of memory (log 2026-12-18). 96 MB covers the real screen targets.
        bool own = (t->is_target || t->is_depth) && (dr.requiresDedicatedAllocation ||
                   (dr.prefersDedicatedAllocation && dedicated_bytes + req.size <= (96ull << 20)));
        if (!(own ? alloc_dedicated(req, t->image, t->mem) : alloc(0, req, false, t->mem)))
        { warn("out of image memory"); vkDestroyImage(dev, t->image, nullptr); return; }
        if (own) ++st_dedicated;
        vkBindImageMemory(dev, t->image, t->mem.mem, t->mem.offset);
        VkImageAspectFlags aspect = t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        to_general(t->image, aspect);
        t->view_type = kind == 1 ? VK_IMAGE_VIEW_TYPE_CUBE : kind == 2 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
        t->sample_view = make_view(*t, t->view_type, t->vk, t->is_depth ? kIdentity : t->fi.swz, 0, t->levels, 0, t->layers,
                                   t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
        if (t->has_srgb)
            t->srgb_view = make_view(*t, t->view_type, srgb_of(t->vk), t->fi.swz, 0, t->levels, 0, t->layers, VK_IMAGE_ASPECT_COLOR_BIT);
        // a new texture's contents are undefined in D3D9; zero them so a missing upload shows as black, not noise
        if (!t->is_depth)
        {
            VkClearColorValue c{};
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            if (!t->fi.block) ++st_img_clears, vkCmdClearColorImage(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
        }
        else
        {
            VkClearDepthStencilValue c{1.0f, 0};
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            ++st_img_clears, vkCmdClearDepthStencilImage(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
        }
        barrier();
        tex[id] = std::move(t);
    }
    VkImageView target_view(Tex& t, uint32_t face, uint32_t level)
    {
        uint32_t k = face * 64 + level;
        auto it = t.target_views.find(k);
        if (it != t.target_views.end()) return it->second;
        VkImageView v = make_view(t, VK_IMAGE_VIEW_TYPE_2D, t.vk, kIdentity, level, 1, face, 1,
                                  t.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
        t.target_views[k] = v;
        return v;
    }
    void upload_texture(const uint32_t* w, const uint8_t* data, uint32_t data_bytes)
    {
        uint32_t id = w[0], face = w[1], level = w[2], x = w[3], y = w[4], ww = w[5], hh = w[6], row_bytes = w[7], rows = w[8];
        auto it = tex.find(id);
        if (it == tex.end() || !it->second->image) return;
        Tex& t = *it->second;
        if (level >= t.levels || t.is_depth || t.is_null) return;
        uint32_t lw = t.w >> level ? t.w >> level : 1, lh = t.h >> level ? t.h >> level : 1;
        uint32_t ld = t.kind == 2 ? (t.depth >> level ? t.depth >> level : 1) : 1;
        uint32_t cw = ww, ch = hh;
        if (x + cw > lw) cw = x < lw ? lw - x : 0;
        if (y + ch > lh) ch = y < lh ? lh - y : 0;
        if (!cw || !ch) return;
        uint32_t row_texels, image_rows;
        if (t.fi.block) { row_texels = row_bytes / t.fi.block * 4; image_rows = (t.kind == 2 ? rows / ld : rows) * 4; }
        else { row_texels = row_bytes / (t.fi.bpp ? t.fi.bpp : 4); image_rows = t.kind == 2 ? rows / ld : rows; }
        uint64_t need = (uint64_t)row_bytes * rows;
        if (need > data_bytes) need = data_bytes;
        // a format whose guest size differs from ours would make the copy read past the data: the GPU faults (device lost)
        if (!t.fi.block && (((uint64_t)(ld - 1) * image_rows + ch - 1) * row_texels + cw) * (t.fi.bpp ? t.fi.bpp : 4) > need)
        {
            warn("texture upload skipped: data too short for the format");
            return;
        }
        end_pass();
        VkDeviceSize off = arena_put(data, need, 16);
        VkBufferImageCopy r{};
        r.bufferOffset = off;
        r.bufferRowLength = row_texels;
        r.bufferImageHeight = image_rows;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, t.kind == 1 ? face : 0, 1};
        r.imageOffset = {(int32_t)x, (int32_t)y, 0};
        r.imageExtent = {cw, ch, ld};
        vkCmdCopyBufferToImage(cb, arena_buf, t.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        ++st_uploads; st_upload_kb += data_bytes >> 10;
        barrier();
    }

    // ---- buffers -----------------------------------------------------------------------------------------------------------
    void create_buffer(uint32_t id, uint32_t size, uint32_t kind)
    {
        near_buf.clear();
        auto old = bufs.find(id);
        if (old != bufs.end())
        {
            retire_buf(*old->second);
            bufs.erase(old);
        }
        auto b = std::make_unique<Buf>();
        b->id = id; b->size = size; b->kind = kind;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size ? (size + 3) & ~3u : 4;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vkCreateBuffer(dev, &bi, nullptr, &b->buf);
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, b->buf, &req);
        if (!alloc(1, req, true, b->mem)) { warn("out of buffer memory"); return; }
        vkBindBufferMemory(dev, b->buf, b->mem.mem, b->mem.offset);
        memset(b->mem.map, 0, bi.size);
        bufs[id] = std::move(b);
    }
    void upload_buffer(uint32_t id, uint32_t off, uint32_t size, const uint8_t* data, uint32_t flags = 0)
    {
        auto it = bufs.find(id);
        if (it == bufs.end() || !it->second->mem.map) return;
        Buf& b = *it->second;
        if (off >= b.size) return;
        if (off + size > b.size) size = b.size - off;
        if (flags & 0x1000)
        {
            // D3DLOCK_NOOVERWRITE: the game promises not to touch data a draw still uses (the usual append to a dynamic
            // buffer): straight into the memory, no copy, the render pass stays open
            memcpy(b.mem.map + off, data, size);
            if (!b.shadow.empty()) memcpy(b.shadow.data() + off, data, size);
            ++st_nooverwrite;
            return;
        }
        if ((flags & 0x2000) && b.used_serial > completed)
        {
            // D3DLOCK_DISCARD while a draw (this frame or one in flight) reads it: fresh memory, the old contents need
            // not be kept; earlier draws keep the old memory until their frame is done
            VkBuffer nb = VK_NULL_HANDLE;
            Alloc nm;
            if (new_buffer_memory(b.size, nb, nm))
            {
                retire_buf(b);
                b.buf = nb;
                b.mem = nm;
                b.used_serial = 0;
                b.shadow.clear();
                memcpy(b.mem.map + off, data, size);
                ++st_discards;
                return;
            }
        }
        if (b.used_serial == serial)
        {
            // drawn from earlier in this frame: copy at this point of the stream, so the earlier draws keep the old data
            if (b.shadow.empty()) b.shadow.assign(b.mem.map, b.mem.map + b.size);
            memcpy(b.shadow.data() + off, data, size);
            end_pass();
            VkDeviceSize a = arena_put(data, size, 4);
            VkBufferCopy c{a, off, size};
            vkCmdCopyBuffer(cb, arena_buf, b.buf, 1, &c);
            barrier();
            ++st_gpu_copies;
            return;
        }
        if (b.used_serial > completed)
        {
            // an earlier frame that may still be running reads it: fresh memory with the current contents (renaming),
            // the old memory goes when that frame is done
            VkBuffer nb = VK_NULL_HANDLE;
            Alloc nm;
            if (new_buffer_memory(b.size, nb, nm))
            {
                if (off || size < b.size) memcpy(nm.map, b.cpu(), b.size);    // (reading mapped memory can be slow)
                else b.shadow.clear();                                       // all of it is replaced below
                retire_buf(b);
                b.buf = nb;
                b.mem = nm;
                b.used_serial = 0;
                ++st_renames;
                st_rename_kb += b.size >> 10;
            }
            else wait_slot((slot + 1) % kSlots), wait_slot(slot);    // no memory: wait as before
        }
        memcpy(b.mem.map + off, data, size);
        if (!b.shadow.empty()) memcpy(b.shadow.data() + off, data, size);
        if (!b.shadow.empty() && b.used_serial <= completed) b.shadow.clear();   // memory and contents agree again
    }
    bool new_buffer_memory(uint32_t size, VkBuffer& buf, Alloc& mem)
    {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size ? (size + 3) & ~3u : 4;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(dev, &bi, nullptr, &buf) != VK_SUCCESS) return false;
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, buf, &req);
        if (!alloc(1, req, true, mem)) { vkDestroyBuffer(dev, buf, nullptr); buf = VK_NULL_HANDLE; return false; }
        vkBindBufferMemory(dev, buf, mem.mem, mem.offset);
        return true;
    }

    // ---- shaders ------------------------------------------------------------------------------------------------------------
    void create_shader(uint32_t id, uint32_t stage, const uint32_t* tokens, uint32_t bytes)
    {
        ++pipe_ver;
        if (auto old = shaders.find(id); old != shaders.end() && old->second->job.valid()) { old->second->run(); old->second->job.wait(); }
        lasti.valid = false;
        auto sh = std::make_unique<Shader>();
        sh->id = id; sh->stage = stage;
        sh->tokens.assign(tokens, tokens + bytes / 4);
        sh->hash = 2166136261u;
        for (uint32_t i = 0; i < bytes; ++i) sh->hash = (sh->hash ^ ((const uint8_t*)tokens)[i]) * 16777619u;
        char hash[48];
        snprintf(hash, sizeof hash, "%s#%u", stage ? "ps" : "vs", id);
        sh->name = hash;
        vkd3d_shader_compile_info ci{VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
        ci.source = {sh->tokens.data(), sh->tokens.size() * 4};
        ci.source_type = VKD3D_SHADER_SOURCE_D3D_BYTECODE;
        ci.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
        ci.log_level = VKD3D_SHADER_LOG_ERROR;
        vkd3d_shader_scan_descriptor_info di{VKD3D_SHADER_STRUCTURE_TYPE_SCAN_DESCRIPTOR_INFO};
        sh->sig.type = VKD3D_SHADER_STRUCTURE_TYPE_SCAN_SIGNATURE_INFO;
        sh->sig.next = &di;
        ci.next = &sh->sig;
        char* msg = nullptr;
        int r = vkd3d_shader_scan(&ci, &msg);
        if (r < 0) { warn(sh->name + ": scan failed: " + (msg ? msg : "")); vkd3d_shader_free_messages(msg); shaders[id] = std::move(sh); return; }
        vkd3d_shader_free_messages(msg);
        for (unsigned i = 0; i < di.descriptor_count; ++i)
        {
            sh->descs.push_back(di.descriptors[i]);
            if (di.descriptors[i].type == VKD3D_SHADER_DESCRIPTOR_TYPE_CBV)
            {
                if (di.descriptors[i].register_index == VKD3D_SHADER_D3DBC_INT_CONSTANT_REGISTER) sh->uses_int = true;
                if (di.descriptors[i].register_index == VKD3D_SHADER_D3DBC_BOOL_CONSTANT_REGISTER) sh->uses_bool = true;
            }
        }
        vkd3d_shader_free_scan_descriptor_info(&di);
        sh->sig.next = nullptr;
        sh->cbytes = const_bytes(sh->tokens, stage ? kPsConsts : kVsConsts);
        sh->ok = true;
        sh->sm3 = !sh->tokens.empty() && ((sh->tokens[0] >> 8) & 0xff) >= 3;
        if (stage)
        {
            sh->sm1 = !sh->tokens.empty() && ((sh->tokens[0] >> 8) & 0xff) < 2;
            sh->ps_modules[8] = compile(*sh, nullptr, 8);
            if (!sh->ps_modules[8]) sh->ok = false;
        }
        else if (cfg.gpl && !sh->sm3)
            sh->vs_canon = compile(*sh, nullptr, 8, 0, true);
        // the slow part (the driver's compile) on a worker, now, not at the first draw
        Shader* raw = sh.get();
        if (cfg.gpl && sh->ok && (stage ? !sh->sm1 && !sh->sm3 : sh->vs_canon != VK_NULL_HANDLE))
        {
            auto claimed = std::make_shared<std::atomic<bool>>(false);
            auto task = std::make_shared<std::packaged_task<void()>>([this, raw] {
                raw->lib = stage_lib(*raw, raw->stage ? raw->ps_modules[8] : raw->vs_canon);
            });
            sh->claimed = claimed;
            sh->job = task->get_future().share();
            sh->run = [claimed, task] { if (!claimed->exchange(true)) (*task)(); };
            run_job(sh->run);
        }
        shaders[id] = std::move(sh);
    }
    // Bytes of float constants (c#) a d3dbc shader reads: the highest c register referenced + 1, rounded to 16 registers.
    // Relative addressing, c2048+ banks or anything unexpected: all of them. Shader model 1 instructions do not carry
    // their length: their parameters are the tokens with bit 31 set (a def's four values follow its register).
    static uint32_t const_bytes(const std::vector<uint32_t>& t, uint32_t max_regs)
    {
        const uint32_t full = max_regs * 16;
        if (t.empty()) return full;
        const bool sm1 = ((t[0] >> 8) & 0xff) < 2;
        uint32_t hi = 0;
        bool any = false;
        size_t i = 1;
        while (i < t.size())
        {
            uint32_t tok = t[i], op = tok & 0xffff;
            if (tok == 0x0000ffffu) break;
            if (op == 0xfffe) { i += 1 + ((tok >> 16) & 0x7fff); continue; }
            uint32_t len = (tok >> 24) & 0x0f;
            if (sm1)
            {
                len = 0;
                if (op == 81) len = 5;
                else while (i + len + 1 < t.size() && (t[i + len + 1] & 0x80000000u)) ++len;
            }
            if (i + len >= t.size() + 1) return full;
            size_t first = i + 1, last = i + len;     // parameter tokens
            if (op == 31) first = i + 2;               // dcl: usage token, then the register
            if (op == 81 || op == 82 || op == 83) last = i + 1;   // def/defi/defb: the register, then values
            for (size_t k = first; k <= last && k < t.size(); ++k)
            {
                uint32_t r = t[k];
                uint32_t type = ((r >> 28) & 7) | ((r >> 8) & 0x18), idx = r & 0x7ff;
                if (type == 11 || type == 12 || type == 13) return full;          // CONST2..4
                if (type == 2)
                {
                    if (r & 0x2000) return full;                                     // relative addressing
                    any = true;
                    if (idx > hi) hi = idx;
                }
            }
            i += 1 + len;
        }
        if (i >= t.size()) return full;                // no end token: unsure
        if (!any) return 256;
        uint32_t regs = (hi + 16) & ~15u;
        return regs >= max_regs ? full : regs * 16;
    }
    // SPIR-V for one stage; vertex shaders are linked to `ps` (vkd3d's varying map)
    // the bound textures' types for a ps_1_x shader: 2 bits per stage 0..5 (0 2D, 1 cube, 2 volume)
    uint32_t sm1_dims()
    {
        if (lastdims.valid && lastdims.ver == tex_ver) return lastdims.dims;
        uint32_t d = 0;
        for (uint32_t n = 0; n < 6; ++n)
        {
            Tex* t = tex_of(texs[n]);
            if (t && (t->kind == 1 || t->kind == 2)) d |= t->kind << (2 * n);
        }
        lastdims.valid = true;
        lastdims.ver = tex_ver;
        lastdims.dims = d;
        return d;
    }
    VkShaderModule compile(Shader& sh, Shader* ps, uint32_t alpha_func = 8, uint32_t dims = 0, bool canon = false, uint32_t clip_mask = 0)
    {
        bool is_ps = sh.stage != 0;
        std::vector<vkd3d_shader_resource_binding> binds;
        auto cbv = [&](uint32_t reg, uint32_t binding) {
            vkd3d_shader_resource_binding b{};
            b.type = VKD3D_SHADER_DESCRIPTOR_TYPE_CBV;
            b.register_index = reg;
            b.shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
            b.flags = VKD3D_SHADER_BINDING_FLAG_BUFFER;
            b.binding = {0, binding, 1};
            binds.push_back(b);
        };
        cbv(VKD3D_SHADER_D3DBC_FLOAT_CONSTANT_REGISTER, is_ps ? B_PS_CONST : B_VS_CONST);
        cbv(VKD3D_SHADER_D3DBC_INT_CONSTANT_REGISTER, is_ps ? B_PS_INT : B_VS_INT);
        cbv(VKD3D_SHADER_D3DBC_BOOL_CONSTANT_REGISTER, is_ps ? B_PS_BOOL : B_VS_BOOL);
        std::vector<vkd3d_shader_combined_resource_sampler> comb;
        for (uint32_t n = 0; n < (is_ps ? 16u : 4u); ++n)
        {
            vkd3d_shader_combined_resource_sampler c{};
            c.resource_index = n;
            c.sampler_index = n;
            c.shader_visibility = VKD3D_SHADER_VISIBILITY_ALL;
            c.flags = VKD3D_SHADER_BINDING_FLAG_IMAGE;
            c.binding = {0, (is_ps ? B_PS_TEX : B_VS_TEX) + n, 1};
            comb.push_back(c);
        }
        vkd3d_shader_parameter1 params[2]{};
        params[0].name = VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_FUNC;
        params[0].type = VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT;
        params[0].data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32;
        params[0].u.immediate_constant.u.u32 = alpha_func;     // D3DCMP and vkd3d_shader_comparison_func agree (1..8)
        params[1].name = VKD3D_SHADER_PARAMETER_NAME_ALPHA_TEST_REF;
        params[1].type = VKD3D_SHADER_PARAMETER_TYPE_BUFFER;        // per draw, not compiled in (pipeline libraries)
        params[1].data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32;
        params[1].u.buffer = {0, B_ALPHA_REF, 0};
        vkd3d_shader_parameter_info pi{VKD3D_SHADER_STRUCTURE_TYPE_PARAMETER_INFO};
        pi.parameters = params;
        pi.parameter_count = is_ps ? (alpha_func == 8 ? 1 : 2) : 0;   // the reference buffer only where it is read
        // vertex shaders: user clip planes (mask compiled in, planes from the B_CLIP buffer)
        vkd3d_shader_parameter1 cparams[7]{};
        if (!is_ps && clip_mask)
        {
            unsigned n = 0;
            cparams[n].name = VKD3D_SHADER_PARAMETER_NAME_CLIP_PLANE_MASK;
            cparams[n].type = VKD3D_SHADER_PARAMETER_TYPE_IMMEDIATE_CONSTANT;
            cparams[n].data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_UINT32;
            cparams[n++].u.immediate_constant.u.u32 = clip_mask;
            for (unsigned i = 0; i < 6; ++i)
            {
                if (!(clip_mask & (1u << i))) continue;
                cparams[n].name = (vkd3d_shader_parameter_name)(VKD3D_SHADER_PARAMETER_NAME_CLIP_PLANE_0 + i);
                cparams[n].type = VKD3D_SHADER_PARAMETER_TYPE_BUFFER;
                cparams[n].data_type = VKD3D_SHADER_PARAMETER_DATA_TYPE_FLOAT32_VEC4;
                cparams[n++].u.buffer = {0, B_CLIP, i * 16};
            }
            pi.parameters = cparams;
            pi.parameter_count = n;
        }
        vkd3d_shader_interface_info ii{VKD3D_SHADER_STRUCTURE_TYPE_INTERFACE_INFO};
        ii.bindings = binds.data();
        ii.binding_count = (unsigned)binds.size();
        ii.combined_samplers = comb.data();
        ii.combined_sampler_count = (unsigned)comb.size();
        ii.next = &pi;
        vkd3d_shader_spirv_target_info ti{VKD3D_SHADER_STRUCTURE_TYPE_SPIRV_TARGET_INFO};
        ti.environment = VKD3D_SHADER_SPIRV_ENVIRONMENT_VULKAN_1_1;
        ti.next = &ii;
        vkd3d_shader_compile_info ci{VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO};
        ci.source = {sh.tokens.data(), sh.tokens.size() * 4};
        // D3DVK_PS1_DEBUG=t<n> (texture n), v0, v1 (colours): every ps_1_x replaced by that input (renderer debugging)
        static const char* pdbg = getenv("D3DVK_PS1_DEBUG");
        std::vector<uint32_t> dbg_tokens;
        if (is_ps && sh.sm1 && pdbg)
        {
            uint32_t n = (uint32_t)atoi(pdbg + 1);
            if (pdbg[0] == 't')
                dbg_tokens = {0xFFFF0101u, 0x42u, 0xB00F0000u | n, 0x01u, 0x800F0000u, 0xB0E40000u | n, 0x0000FFFFu};
            else
                dbg_tokens = {0xFFFF0101u, 0x01u, 0x800F0000u, 0x90E40000u | n, 0x0000FFFFu};
            ci.source = {dbg_tokens.data(), dbg_tokens.size() * 4};
        }
        ci.source_type = VKD3D_SHADER_SOURCE_D3D_BYTECODE;
        ci.target_type = VKD3D_SHADER_TARGET_SPIRV_BINARY;
        ci.log_level = VKD3D_SHADER_LOG_ERROR;
        vkd3d_shader_compile_option opts[1] = {{VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_1_19}};
        ci.options = opts;
        ci.option_count = 1;
        ci.next = &ti;
        std::vector<vkd3d_shader_varying_map> vmap;
        vkd3d_shader_varying_map_info vi{VKD3D_SHADER_STRUCTURE_TYPE_VARYING_MAP_INFO};
        // canon: the inputs every ps_2_x pixel shader has at fixed slots (vkd3d d3dbc: TEXCOORDn = n, COLORn = 8 + n),
        // so this vertex shader links with any of them
        static vkd3d_shader_signature_element canon_el[10];
        static vkd3d_shader_signature canon_sig = [] {
            for (unsigned i = 0; i < 10; ++i)
            {
                vkd3d_shader_signature_element& e = canon_el[i];
                e.semantic_name = i < 8 ? "TEXCOORD" : "COLOR";
                e.semantic_index = i < 8 ? i : i - 8;
                e.sysval_semantic = VKD3D_SHADER_SV_NONE;
                e.component_type = VKD3D_SHADER_COMPONENT_FLOAT;
                e.register_index = i;
                e.mask = e.used_mask = 0xf;
            }
            vkd3d_shader_signature g{};
            g.elements = canon_el;
            g.element_count = 10;
            return g;
        }();
        const vkd3d_shader_signature* next_in = canon ? &canon_sig : ps ? &ps->sig.input : nullptr;
        if (!is_ps && next_in)
        {
            // vkd3d_shader_build_varying_map writes one entry per pixel shader input (it was sized by the vertex
            // shader's outputs: a heap overrun when the pixel shader reads more, e.g. World Racing's fog input)
            vmap.resize((sh.sig.output.element_count > next_in->element_count ? sh.sig.output.element_count
                                                                              : next_in->element_count) + 1);
            unsigned count = 0;
            vkd3d_shader_build_varying_map(&sh.sig.output, next_in, &count, vmap.data());
            vi.varying_map = vmap.data();
            vi.varying_count = count;
            vi.next = &ti;
            ci.next = &vi;
        }
        vkd3d_shader_d3dbc_source_info si{VKD3D_SHADER_STRUCTURE_TYPE_D3DBC_SOURCE_INFO};
        if (is_ps && sh.sm1 && dims)
        {
            for (uint32_t n = 0; n < 6; ++n)
            {
                uint32_t k = (dims >> (2 * n)) & 3;
                si.texture_dimensions[n] = k == 1 ? VKD3D_SHADER_RESOURCE_TEXTURE_CUBE : k == 2 ? VKD3D_SHADER_RESOURCE_TEXTURE_3D
                                                                                            : VKD3D_SHADER_RESOURCE_TEXTURE_2D;
            }
            si.next = ci.next;
            ci.next = &si;
            static int nlog;
            if (nlog++ < 20) cfg.log(("[vk] " + sh.name + ": ps_1_x with texture types " + std::to_string(dims) + "\n").c_str());
        }
        vkd3d_shader_code out{};
        char* msg = nullptr;
        int r = vkd3d_shader_compile(&ci, &out, &msg);
        if (r < 0)
        {
            warn(sh.name + ": compile failed: " + (msg ? std::string(msg).substr(0, 300) : std::to_string(r)));
            vkd3d_shader_free_messages(msg);
            return VK_NULL_HANDLE;
        }
        vkd3d_shader_free_messages(msg);
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = out.size;
        mi.pCode = (const uint32_t*)out.code;
        VkShaderModule m = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev, &mi, nullptr, &m) != VK_SUCCESS) warn(sh.name + ": vkCreateShaderModule failed");
        vkd3d_shader_free_shader_code(&out);
        return m;
    }

    // ---- passes -------------------------------------------------------------------------------------------------------------
    void end_pass()
    {
        if (!pass_open) return;
        vkCmdEndRendering(cb);
        if (pt_open)
        {
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pt_pool, pt_n * 2 + 1);
            pt_info[pt_n++].draws = draws - pt_draws0;
            pt_open = false;
        }
        pass_open = false;
        bound_pipe = VK_NULL_HANDLE;
        pass_barrier();
    }
    // after a pass: its attachment writes before what may read or write them next (a texture fetch in any shader, the
    // next pass's attachments, a copy). Narrower than barrier()'s all-commands wait: the GPU sat 3-4 ms a frame between
    // passes (console log 2026-12-20, ~25 passes a frame)
    void pass_barrier()
    {
        // until checked under synchronization validation: off unless D3DVK_PASS_BARRIERS=1 (D3DVK_FULL_BARRIERS forces off)
        static const bool full = getenv("D3DVK_FULL_BARRIERS") != nullptr || getenv("D3DVK_PASS_BARRIERS") == nullptr;
        if (full) return barrier();
        ++st_barriers;
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                           VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    Tex* depth_for(uint32_t w, uint32_t h)
    {
        uint64_t k = ((uint64_t)w << 32) | h;
        auto it = sub_depth.find(k);
        if (it != sub_depth.end()) return it->second.get();
        uint32_t id = 0x80000000u + (uint32_t)sub_depth.size();
        create_texture(id, 4, 75, w, h, 1, 1, 2);
        auto t = tex.find(id);
        if (t == tex.end()) return nullptr;
        Tex* p = t->second.release();
        tex.erase(t);
        sub_depth[k].reset(p);
        return p;
    }
    // the attachments the current targets give; false when there is nothing to draw into
    bool begin_pass()
    {
        end_pass();
        pass_ncolor = 0;
        pass_w = pass_h = 0;
        for (uint32_t i = 0; i < 4; ++i)
        {
            pass_color[i] = {VK_NULL_HANDLE, VK_FORMAT_UNDEFINED, nullptr};
            if (!rt[i].id) continue;
            auto it = tex.find(rt[i].id);
            if (it == tex.end() || !it->second->image || it->second->is_depth || it->second->is_null || it->second->fi.block) continue;
            Tex& t = *it->second;
            uint32_t w = t.w >> rt[i].level ? t.w >> rt[i].level : 1, h = t.h >> rt[i].level ? t.h >> rt[i].level : 1;
            if (!pass_w) { pass_w = w; pass_h = h; }
            if (w < pass_w) pass_w = w;
            if (h < pass_h) pass_h = h;
            pass_color[i] = {target_view(t, rt[i].face, rt[i].level), t.vk, &t};
            pass_ncolor = i + 1;
        }
        pass_depth = nullptr;
        pass_depth_view = VK_NULL_HANDLE;
        if (depth)
        {
            auto it = tex.find(depth);
            if (it != tex.end() && it->second->image && it->second->is_depth)
            {
                Tex* d = it->second.get();
                if (pass_w && (d->w < pass_w || d->h < pass_h)) d = depth_for(pass_w, pass_h);
                if (d)
                {
                    pass_depth = d;
                    pass_depth_view = target_view(*d, 0, 0);
                    if (!pass_w) { pass_w = d->w; pass_h = d->h; }
                }
            }
        }
        if (!pass_ncolor && !pass_depth) return false;
        VkRenderingAttachmentInfo ca[4]{};
        for (uint32_t i = 0; i < pass_ncolor; ++i)
        {
            ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            ca[i].imageView = pass_color[i].view;
            ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        da.imageView = pass_depth_view;
        da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {pass_w, pass_h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = pass_ncolor;
        ri.pColorAttachments = ca;
        ri.pDepthAttachment = pass_depth ? &da : nullptr;
        ri.pStencilAttachment = pass_depth ? &da : nullptr;
        if (pt_on && pt_n < kPassMax)
        {
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pt_pool, pt_n * 2);
            pt_info[pt_n] = {pass_w, pass_h, pass_ncolor, pass_depth ? 1u : 0u, 0};
            pt_draws0 = draws;
            pt_open = true;
        }
        vkCmdBeginRendering(cb, &ri);
        ++st_passes;
        pass_open = true;
        bound_pipe = VK_NULL_HANDLE;
        forget_state();
        return true;
    }
    bool ensure_pass() { return pass_open || begin_pass(); }

    void clear(uint32_t flags, uint32_t color, float z, uint32_t stencil)
    {
        if (!ensure_pass()) return;
        VkClearAttachment at[5];
        uint32_t n = 0;
        if (flags & 1)
            for (uint32_t i = 0; i < pass_ncolor; ++i)
                if (pass_color[i].view)
                {
                    at[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    at[n].colorAttachment = i;
                    at[n].clearValue.color = {{((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f,
                                               (color >> 24) / 255.0f}};
                    ++n;
                }
        if ((flags & 6) && pass_depth)
        {
            at[n].aspectMask = ((flags & 2) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((flags & 4) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            at[n].colorAttachment = 0;
            at[n].clearValue.depthStencil = {z < 0 ? 0 : z > 1 ? 1 : z, stencil & 255};
            ++n;
        }
        if (!n) return;
        // D3D9 clears the viewport (and the scissor rectangle when scissor testing is on)
        int32_t x0 = (int32_t)viewport[0], y0 = (int32_t)viewport[1], x1 = x0 + (int32_t)viewport[2], y1 = y0 + (int32_t)viewport[3];
        if (rs[SCISSORTESTENABLE])
        {
            if (scissor[0] > x0) x0 = scissor[0];
            if (scissor[1] > y0) y0 = scissor[1];
            if (scissor[2] < x1) x1 = scissor[2];
            if (scissor[3] < y1) y1 = scissor[3];
        }
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int32_t)pass_w) x1 = (int32_t)pass_w;
        if (y1 > (int32_t)pass_h) y1 = (int32_t)pass_h;
        if (x1 <= x0 || y1 <= y0) return;
        VkClearRect r{{{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, 1};
        vkCmdClearAttachments(cb, n, at, 1, &r);
        forget_push();        // the driver may clear with a draw of its own
    }

    // ---- samplers ----------------------------------------------------------------------------------------------------------
    VkSampler sampler(uint32_t stage, bool filterable)
    {
        const uint32_t* s = ss[stage];
        SamplerKey key;
        memcpy(key.v, s + 1, 10 * 4);
        key.v[10] = filterable;
        auto it = samplers.find(key);
        if (it != samplers.end()) return it->second;
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        bool lin_mag = filterable && s[5] >= 2, lin_min = filterable && s[6] >= 2;
        si.magFilter = lin_mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.minFilter = lin_min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.mipmapMode = filterable && s[7] == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = address_mode(s[1]);
        si.addressModeV = address_mode(s[2]);
        si.addressModeW = address_mode(s[3]);
        if (!mirror_once)
            for (VkSamplerAddressMode* m : {&si.addressModeU, &si.addressModeV, &si.addressModeW})
                if (*m == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) *m = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.mipLodBias = fbits(s[8]);
        si.anisotropyEnable = aniso && filterable && (s[5] == 3 || s[6] == 3) && s[10] > 1;
        si.maxAnisotropy = si.anisotropyEnable ? (float)(s[10] < max_aniso ? s[10] : max_aniso) : 1.0f;
        si.minLod = (float)s[9];
        si.maxLod = s[7] == 0 ? (float)s[9] + 0.25f : VK_LOD_CLAMP_NONE;   // MIPFILTER NONE: the top level only
        uint32_t bc_ = s[4];
        si.borderColor = bc_ == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                         : (bc_ & 0xffffff) == 0xffffff ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        VkSampler smp = VK_NULL_HANDLE;
        vkCreateSampler(dev, &si, nullptr, &smp);
        samplers[key] = smp;
        return smp;
    }

    // ---- pipelines ----------------------------------------------------------------------------------------------------------
    // ---- pipeline libraries ------------------------------------------------------------------------------------------------
    static const VkDynamicState* lib_dyn(uint32_t* n)
    {
        static const VkDynamicState dyn[] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS,
            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
            VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
            VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE};
        *n = sizeof dyn / sizeof dyn[0];
        return dyn;
    }
    // one library: the pre-rasterization part (vertex shader) or the fragment-shader part; thread-safe (workers)
    VkPipeline stage_lib(Shader& sh, VkShaderModule m)
    {
        if (!m) return VK_NULL_HANDLE;
        bool ps = sh.stage != 0;
        VkGraphicsPipelineLibraryCreateInfoEXT gl{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.flags = ps ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
        VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, &gl};
        rci.depthAttachmentFormat = rci.stencilAttachmentFormat = depth_format;
        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = ps ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st.module = m;
        st.pName = "main";
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vps.viewportCount = vps.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo ras{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        ras.polygonMode = VK_POLYGON_MODE_FILL;
        ras.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo mss{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        mss.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.pDynamicStates = lib_dyn(&ds.dynamicStateCount);
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci};
        gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        gi.stageCount = 1;
        gi.pStages = &st;
        if (ps) { gi.pMultisampleState = &mss; gi.pDepthStencilState = &dss; }
        else { gi.pViewportState = &vps; gi.pRasterizationState = &ras; }
        gi.pDynamicState = &ds;
        gi.layout = pipe_layout;
        VkPipeline lib = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(dev, pcache, 1, &gi, nullptr, &lib) != VK_SUCCESS) { warn(sh.name + ": library failed"); lib = VK_NULL_HANDLE; }
        std::lock_guard<std::mutex> l(log_mx);
        ++st_libs;
        return lib;
    }
    // the small parts (no shader code): vertex input, and fragment output (blend, formats); cached by their key
    VkPipeline part_lib(bool vertex_input, const std::string& key, const VkPipelineVertexInputStateCreateInfo* vis,
                        const VkPipelineInputAssemblyStateCreateInfo* ias, const VkPipelineColorBlendStateCreateInfo* cbs,
                        const VkPipelineRenderingCreateInfo* fmts)
    {
        auto& cache = vertex_input ? vi_libs : fo_libs;
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
        VkGraphicsPipelineLibraryCreateInfoEXT gl{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.flags = vertex_input ? VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        VkPipelineRenderingCreateInfo rci = *fmts;
        rci.pNext = &gl;
        VkPipelineMultisampleStateCreateInfo mss{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        mss.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.pDynamicStates = lib_dyn(&ds.dynamicStateCount);
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rci};
        gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        if (vertex_input) { gi.pVertexInputState = vis; gi.pInputAssemblyState = ias; }
        else { gi.pColorBlendState = cbs; gi.pMultisampleState = &mss; }
        gi.pDynamicState = &ds;
        gi.layout = pipe_layout;
        VkPipeline lib = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(dev, pcache, 1, &gi, nullptr, &lib) != VK_SUCCESS) { warn("part library failed"); lib = VK_NULL_HANDLE; }
        cache[key] = lib;
        return lib;
    }
    VkShaderModule vs_module(Shader& v, Shader& p)
    {
        uint64_t k = ((uint64_t)v.id << 32) | p.id;
        auto it = vs_modules.find(k);
        if (it != vs_modules.end()) return it->second;
        VkShaderModule m = compile(v, &p);
        vs_modules[k] = m;
        return m;
    }
    static bool semantic_matches(const vkd3d_shader_signature_element& e, const Elem& el)
    {
        if (el.usage >= 14) return false;
        if (e.semantic_index != el.index) return false;
        if (!strcasecmp(e.semantic_name, kUsageNames[el.usage])) return true;
        return el.usage == 9 && !strcasecmp(e.semantic_name, "POSITION");     // pre-transformed position
    }
    VkPipeline pipeline(Shader& v, Shader& p, const std::vector<Elem>& el, uint32_t decl_key, VkPrimitiveTopology topo,
                        bool instanced, bool alpha_test)
    {
        // key: everything that is pipeline (not dynamic) state
        std::string& key = pkey;
        key.clear();
        auto put = [&](uint32_t x) { key.append((const char*)&x, 4); };
        put(v.id); put(p.id); put(decl_key); put(topo); put(instanced); put(rs[CLIPPLANEENABLE] & 63);
        for (const Elem& e : el) { put(streams[e.stream].stride); if (instanced) put(streams[e.stream].freq & 0x80000000u); }
        put(rs[ALPHABLENDENABLE]);
        if (rs[ALPHABLENDENABLE])
        {
            put(rs[SRCBLEND]); put(rs[DESTBLEND]); put(rs[BLENDOP]); put(rs[SEPARATEALPHABLENDENABLE]);
            if (rs[SEPARATEALPHABLENDENABLE]) { put(rs[SRCBLENDALPHA]); put(rs[DESTBLENDALPHA]); put(rs[BLENDOPALPHA]); }
        }
        put(rs[COLORWRITEENABLE] & 15); put(rs[COLORWRITEENABLE1] & 15); put(rs[COLORWRITEENABLE2] & 15); put(rs[COLORWRITEENABLE3] & 15);
        put(alpha_test ? rs[ALPHAFUNC] : 8);   // the reference is a buffer (B_ALPHA_REF)
        if (p.sm1) put(sm1_dims());
        put(pass_ncolor);
        for (uint32_t i = 0; i < pass_ncolor; ++i) put(pass_color[i].fmt);
        put(pass_depth ? 1 : 0);
        auto it = pipelines.find(key);
        if (it != pipelines.end()) return it->second;
        auto t0 = std::chrono::steady_clock::now();
        VkPipeline made = make_pipeline(v, p, el, topo, instanced, alpha_test, key);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++st_pipelines;
        st_pipe_ms += ms;
        if (ms > st_pipe_max_ms) st_pipe_max_ms = ms;
        return made;
    }
    VkPipeline make_pipeline(Shader& v, Shader& p, const std::vector<Elem>& el, VkPrimitiveTopology topo, bool instanced,
                             bool alpha_test, const std::string& key)
    {
        // pipeline libraries ready (or compiling) for both shaders: link them, no shader compile here
        bool linked = false;
        if (v.job.valid() && p.job.valid())
        {
            v.run(); p.run();        // still queued: compile it here now rather than wait behind the queue
            v.job.wait(); p.job.wait();
            linked = v.lib && p.lib;
        }
        // user clip planes (the ocean reflection): a vertex shader variant per enabled-plane mask, made at first use
        const uint32_t cm = rs[CLIPPLANEENABLE] & 63;
        VkPipeline vs_lib = v.lib;
        VkShaderModule vm;
        if (linked && cm)
        {
            auto& cv = v.clip_vs[cm];
            if (!cv.first)
            {
                ++st_late_libs;
                cv.first = compile(v, nullptr, 8, 0, true, cm);
                cv.second = stage_lib(v, cv.first);
            }
            vm = cv.first;
            vs_lib = cv.second;
            linked = vs_lib != VK_NULL_HANDLE;
            if (!linked) vm = compile(v, &p, 8, 0, false, cm);
        }
        else if (linked) vm = v.vs_canon;
        else vm = cm ? compile(v, &p, 8, 0, false, cm) : vs_module(v, p);
        uint32_t af = alpha_test && rs[ALPHAFUNC] >= 1 && rs[ALPHAFUNC] <= 8 ? rs[ALPHAFUNC] : 8;
        uint32_t dims = p.sm1 ? sm1_dims() : 0;
        VkShaderModule pm;
        if (dims)
        {
            auto mi = p.sm1_modules.find(af | dims << 4);
            if (mi == p.sm1_modules.end()) mi = p.sm1_modules.emplace(af | dims << 4, compile(p, nullptr, af, dims)).first;
            pm = mi->second;
        }
        else
        {
            if (!p.ps_modules[af] && !p.ps_failed[af])
            {
                p.ps_modules[af] = compile(p, nullptr, af);
                p.ps_failed[af] = !p.ps_modules[af];
            }
            pm = p.ps_modules[af];
        }
        if (!vm || !pm) { pipelines[key] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
        // vertex input: each shader input from the declaration element with its semantic, or a zero buffer
        std::vector<VkVertexInputBindingDescription> bindings;
        std::vector<VkVertexInputAttributeDescription> attrs;
        bool stream_used[16] = {};
        uint32_t need[16] = {};
        bool zero = false;
        for (unsigned i = 0; i < v.sig.input.element_count; ++i)
        {
            const vkd3d_shader_signature_element& e = v.sig.input.elements[i];
            if (e.sysval_semantic != VKD3D_SHADER_SV_NONE && e.sysval_semantic != VKD3D_SHADER_SV_POSITION) continue;
            const Elem* m = nullptr;
            for (const Elem& x : el)
                if (semantic_matches(e, x)) { m = &x; break; }
            if (!m && e.semantic_index == 0)
                for (const Elem& x : el)
                    if (x.usage < 14 && !strcasecmp(e.semantic_name, kUsageNames[x.usage]) && x.index == 0) { m = &x; break; }
            if (!m || m->type > 16 || m->stream >= 16)
            {
                attrs.push_back({e.register_index, 16, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
                zero = true;
                continue;
            }
            attrs.push_back({e.register_index, m->stream, kDeclTypes[m->type].vk, m->offset});
            stream_used[m->stream] = true;
            uint32_t end = m->offset + kDeclTypes[m->type].size;
            if (end > need[m->stream]) need[m->stream] = end;
        }
        for (uint32_t s = 0; s < 16; ++s)
        {
            if (!stream_used[s]) continue;
            uint32_t stride = streams[s].stride;
            bool per_instance = instanced && (streams[s].freq & 0x80000000u);
            bindings.push_back({s, stride, per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        }
        if (zero) bindings.push_back({16, 0, VK_VERTEX_INPUT_RATE_VERTEX});
        VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vis.vertexBindingDescriptionCount = (uint32_t)bindings.size();
        vis.pVertexBindingDescriptions = bindings.data();
        vis.vertexAttributeDescriptionCount = (uint32_t)attrs.size();
        vis.pVertexAttributeDescriptions = attrs.data();

        VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ias.topology = topo;
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vps.viewportCount = 1;
        vps.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo ras{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        ras.polygonMode = VK_POLYGON_MODE_FILL;
        ras.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo mss{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        mss.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState cba[4]{};
        const uint32_t masks[4] = {rs[COLORWRITEENABLE], rs[COLORWRITEENABLE1], rs[COLORWRITEENABLE2], rs[COLORWRITEENABLE3]};
        for (uint32_t i = 0; i < pass_ncolor; ++i)
        {
            cba[i].colorWriteMask = masks[i] & 15;
            bool fp32 = pass_color[i].fmt == VK_FORMAT_R32_SFLOAT || pass_color[i].fmt == VK_FORMAT_R32G32_SFLOAT ||
                        pass_color[i].fmt == VK_FORMAT_R32G32B32A32_SFLOAT;
            if (!rs[ALPHABLENDENABLE] || fp32) continue;
            cba[i].blendEnable = VK_TRUE;
            uint32_t sb = rs[SRCBLEND], db = rs[DESTBLEND];
            VkBlendFactor src = blend_factor(sb), dst = blend_factor(db);
            if (sb == 12) { src = VK_BLEND_FACTOR_SRC_ALPHA; dst = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; }   // BOTHSRCALPHA
            if (sb == 13) { src = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; dst = VK_BLEND_FACTOR_SRC_ALPHA; }   // BOTHINVSRCALPHA
            cba[i].srcColorBlendFactor = src;
            cba[i].dstColorBlendFactor = dst;
            cba[i].colorBlendOp = blend_op(rs[BLENDOP]);
            if (rs[SEPARATEALPHABLENDENABLE])
            {
                cba[i].srcAlphaBlendFactor = blend_factor(rs[SRCBLENDALPHA]);
                cba[i].dstAlphaBlendFactor = blend_factor(rs[DESTBLENDALPHA]);
                cba[i].alphaBlendOp = blend_op(rs[BLENDOPALPHA]);
            }
            else
            {
                cba[i].srcAlphaBlendFactor = src;
                cba[i].dstAlphaBlendFactor = dst;
                cba[i].alphaBlendOp = cba[i].colorBlendOp;
            }
        }
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = pass_ncolor;
        cbs.pAttachments = cba;
        static const VkDynamicState dyn[] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS,
            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
            VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
            VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = sizeof dyn / sizeof dyn[0];
        ds.pDynamicStates = dyn;
        VkFormat cf[4];
        for (uint32_t i = 0; i < pass_ncolor; ++i) cf[i] = pass_color[i].fmt;
        VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rci.colorAttachmentCount = pass_ncolor;
        rci.pColorAttachmentFormats = cf;
        rci.depthAttachmentFormat = pass_depth ? depth_format : VK_FORMAT_UNDEFINED;
        rci.stencilAttachmentFormat = pass_depth ? depth_format : VK_FORMAT_UNDEFINED;
        VkPipelineShaderStageCreateInfo st[2]{};
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vm;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = pm;
        st[1].pName = "main";
        if (linked)
        {
            VkPipeline fs = p.lib;
            if (af != 8)
            {
                auto fi = p.ps_lib_af.find(af);
                if (fi == p.ps_lib_af.end())
                {
                    ++st_late_libs;     // alpha-tested variant: compiled at its first draw (one fragment shader)
                    fi = p.ps_lib_af.emplace(af, pm ? stage_lib(p, pm) : VK_NULL_HANDLE).first;
                }
                fs = fi->second;
            }
            std::string vk_key, fo_key;
            auto add = [](std::string& k, const void* d, size_t n) { k.append((const char*)d, n); };
            add(vk_key, &topo, 4);
            for (auto& b : bindings) add(vk_key, &b, sizeof b);
            vk_key += '|';
            for (auto& a : attrs) add(vk_key, &a, sizeof a);
            add(fo_key, &pass_ncolor, 4);
            for (uint32_t i = 0; i < pass_ncolor; ++i) { add(fo_key, &cf[i], 4); add(fo_key, &cba[i], sizeof cba[i]); }
            add(fo_key, &rci.depthAttachmentFormat, 4);
            VkPipeline vi = part_lib(true, vk_key, &vis, &ias, nullptr, &rci);
            VkPipeline fo = part_lib(false, fo_key, nullptr, nullptr, &cbs, &rci);
            if (vi && fo && fs)
            {
                VkPipeline libs[4] = {vi, vs_lib, fs, fo};
                VkPipelineLibraryCreateInfoKHR li{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, &rci, 4, libs};
                VkGraphicsPipelineCreateInfo gl{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &li};
                gl.layout = pipe_layout;
                VkPipeline pipe = VK_NULL_HANDLE;
                if (vkCreateGraphicsPipelines(dev, pcache, 1, &gl, nullptr, &pipe) == VK_SUCCESS)
                {
                    ++st_links;
                    pipelines[key] = pipe;
                    return pipe;
                }
                warn(v.name + " + " + p.name + ": link failed");
            }
            vm = cm ? compile(v, &p, 8, 0, false, cm) : vs_module(v, p);      // fall back to a whole pipeline
            st[0].module = vm;
        }
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &rci;
        gi.stageCount = 2;
        gi.pStages = st;
        gi.pVertexInputState = &vis;
        gi.pInputAssemblyState = &ias;
        gi.pViewportState = &vps;
        gi.pRasterizationState = &ras;
        gi.pMultisampleState = &mss;
        gi.pDepthStencilState = &dss;
        gi.pColorBlendState = &cbs;
        gi.pDynamicState = &ds;
        gi.layout = pipe_layout;
        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult r = vkCreateGraphicsPipelines(dev, pcache, 1, &gi, nullptr, &pipe);
        if (r != VK_SUCCESS) { warn(v.name + " + " + p.name + ": pipeline failed " + std::to_string(r)); pipe = VK_NULL_HANDLE; }
        pipelines[key] = pipe;
        return pipe;
    }

    // ---- draws ---------------------------------------------------------------------------------------------------------------
    static uint32_t vertex_count(uint32_t prim, uint32_t pc)
    {
        switch (prim)
        {
        case 1: return pc;
        case 2: return pc * 2;
        case 3: return pc + 1;
        case 4: return pc * 3;
        case 5: case 6: return pc + 2;
        default: return 0;
        }
    }
    // Fixed function: only the pre-transformed textured quad (FVF XYZRHW | TEX1, no shaders), e.g. for movies drawn
    // as tiles. Built-in shaders: position from pixels to clip space
    // through c0/c1 (set from the viewport for the draw), colour = texture stage 0. Other fixed-function draws are
    // still skipped and counted.
    void draw(uint32_t op, const uint32_t* w, const uint8_t* data, uint32_t data_bytes)
    {
        if (vs || ps || decl || fvf != 0x104) { draw_shaders(op, w, data, data_bytes); return; }
        auto bv = shaders.find(kFfpVs), bp = shaders.find(kFfpPs);
        if (bv == shaders.end() || bp == shaders.end() || !bv->second->ok || !bp->second->ok) { ++skipped_noshader; return; }
        float saved[8];
        memcpy(saved, vsc, sizeof saved);
        float vx = viewport[0], vy = viewport[1], vw = viewport[2] > 0 ? viewport[2] : 1, vh = viewport[3] > 0 ? viewport[3] : 1;
        const float c[8] = {2 / vw, -2 / vh, 1, 0, -1 - 2 * vx / vw, 1 + 2 * vy / vh, 0, 1};
        memcpy(vsc, c, sizeof c);
        ++vsc_ver;
        vs = kFfpVs;
        ps = kFfpPs;
        ++pipe_ver;
        draw_shaders(op, w, data, data_bytes);
        vs = ps = 0;
        ++pipe_ver;
        memcpy(vsc, saved, sizeof saved);
        ++vsc_ver;
    }
    // renderer debugging (test hosts): D3DVK_DRAWLOG=<present count> lists that frame's draws; D3DVK_SKIP_PS=<id>
    // leaves out the draws with that pixel shader
    uint32_t dbg_presents = 0;
    void dbg_draw(uint32_t op, const uint32_t* w)
    {
        static const char* e = getenv("D3DVK_DRAWLOG");
        if (!e || dbg_presents != (uint32_t)atoi(e)) return;
        static uint32_t n;
        char b[512];
        int k = snprintf(b, sizeof b, "[draw] %u op %u prim %u n %u vs %u ps %u decl %u fvf %x fog %u ab %u", n++, op, w[0],
                         op == OP_DRAW ? w[2] : op == OP_DRAW_INDEXED ? w[5] : op == OP_DRAW_UP ? w[1] : w[3], vs, ps, decl, fvf,
                         rs[28], rs[ALPHABLENDENABLE]);
        for (int i = 0; i < 4; ++i)
        {
            auto it = tex.find(texs[i]);
            if (it == tex.end() || !it->second) continue;
            Tex& x = *it->second;
            k += snprintf(b + k, sizeof b - k, " t%d=%u:k%u f%u %ux%u", i, x.id, x.kind, x.fmt, x.w, x.h);
        }
        snprintf(b + k, sizeof b - k, "\n");
        cfg.log(b);
    }
    void draw_shaders(uint32_t op, const uint32_t* w, const uint8_t* data, uint32_t data_bytes)
    {
        dbg_draw(op, w);
        static const uint32_t skip_ps = getenv("D3DVK_SKIP_PS") ? (uint32_t)atoi(getenv("D3DVK_SKIP_PS")) : 0;
        if (skip_ps && ps == skip_ps) return;
        auto vi = shaders.find(vs), pi = shaders.find(ps);
        if (vi == shaders.end() || pi == shaders.end()) { ++skipped_noshader; return; }
        Shader& v = *vi->second;
        Shader& p = *pi->second;
        if (!v.ok || !p.ok) { ++skipped_shader; return; }
        uint32_t prim = w[0], count = 0, start = 0, instances = 1;
        {
            // room for everything this draw puts in the arena, so no submit falls between its puts (one arena for all offsets)
            uint32_t pc = op == OP_DRAW ? w[2] : op == OP_DRAW_INDEXED ? w[5] : op == OP_DRAW_UP ? w[1] : w[3];
            arena_reserve((VkDeviceSize)data_bytes + (prim == 6 ? (VkDeviceSize)pc * 12 : 0) + v.cbytes + p.cbytes + 4096);
        }
        int32_t base_vertex = 0;
        bool indexed = false, up = false, index32 = false;
        VkDeviceSize up_vb = 0, up_ib = 0;
        uint32_t up_stride = 0;
        if (op == OP_DRAW) { start = w[1]; count = vertex_count(prim, w[2]); }
        else if (op == OP_DRAW_INDEXED) { base_vertex = (int32_t)w[1]; start = w[4]; count = vertex_count(prim, w[5]); indexed = true; }
        else if (op == OP_DRAW_UP)
        {
            count = vertex_count(prim, w[1]);
            up_stride = w[2];
            up = true;
            uint32_t vb = w[3] < data_bytes ? w[3] : data_bytes;
            up_vb = arena_put(data, vb, 16);
        }
        else
        {
            count = vertex_count(prim, w[3]);
            index32 = w[4] != 0;
            up_stride = w[5];
            uint32_t ib = w[6], vb = w[7];
            uint32_t voff = (ib + 3) & ~3u;
            if (voff + vb > data_bytes) voff = ib;
            if (voff + vb > data_bytes) { ++skipped_other; return; }
            up_ib = arena_put(data, ib, 16);
            up_vb = arena_put(data + voff, vb, 16);
            indexed = true;
            up = true;
        }
        if (!count) return;
        const std::vector<Elem>* el;
        uint32_t decl_key;
        if (decl)
        {
            auto d = decls.find(decl);
            if (d == decls.end()) { ++skipped_other; return; }
            el = &d->second->el;
            decl_key = d->second->key;
        }
        else
        {
            auto& d = fvf_decls[fvf];
            if (!d) { d = std::make_unique<Decl>(); d->el = fvf_elements(fvf); d->key = 0x40000000u | next_decl_key++; }
            el = &d->el;
            decl_key = d->key;
        }
        Stream saved0 = streams[0];
        if (up) streams[0] = {0xffffffffu, 0, up_stride, 1};
        bool instanced = (streams[0].freq & 0x40000000u) != 0;
        if (instanced) instances = (streams[0].freq & 0xffff) ? (streams[0].freq & 0xffff) : 1;
        VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        switch (prim)
        {
        case 1: topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
        case 2: topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
        case 3: topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
        case 5: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
        default: break;
        }
        // fans: a triangle list through an index list built here
        bool fan = prim == 6;
        VkDeviceSize fan_ib = 0;
        if (fan)
        {
            uint32_t tris = count - 2;
            std::vector<uint32_t> idx(tris * 3);
            const uint8_t* src = nullptr;
            bool src32 = false;
            if (indexed && up) { src = data; src32 = index32; }
            else if (indexed)
            {
                auto b = bufs.find(indices);
                if (b != bufs.end() && b->second->cpu()) { src = b->second->cpu(); src32 = b->second->kind == 2; }
            }
            auto at = [&](uint32_t i) -> uint32_t {
                if (!src) return i;
                return src32 ? ((const uint32_t*)src)[i] : ((const uint16_t*)src)[i];
            };
            for (uint32_t i = 0; i < tris; ++i)
            {
                idx[i * 3] = at(start);
                idx[i * 3 + 1] = at(start + i + 1);
                idx[i * 3 + 2] = at(start + i + 2);
            }
            fan_ib = arena_put(idx.data(), idx.size() * 4, 16);
            count = tris * 3;
        }
        if (!ensure_pass()) { streams[0] = saved0; ++skipped_other; return; }
        bool alpha_test = rs[ALPHATESTENABLE] && rs[ALPHAFUNC] != 8;
        // the same pipeline as the last draw's when nothing in its key changed
        const uint32_t dims = p.sm1 ? sm1_dims() : 0;
        VkPipeline pipe;
        if (lastp.valid && lastp.ver == pipe_ver && lastp.topo == topo && lastp.up == up && lastp.up_stride == up_stride &&
            lastp.instanced == instanced && lastp.alpha == alpha_test && lastp.dims == dims)
            pipe = lastp.pipe;
        else
        {
            pipe = pipeline(v, p, *el, decl_key, topo, instanced, alpha_test);
            ++st_pipe_lookups;
            lastp.valid = pipe != VK_NULL_HANDLE;
            lastp.ver = pipe_ver; lastp.topo = topo; lastp.up = up; lastp.up_stride = up_stride;
            lastp.instanced = instanced; lastp.alpha = alpha_test; lastp.dims = dims; lastp.pipe = pipe;
        }
        if (!pipe) { streams[0] = saved0; ++skipped_pipe; return; }

        // descriptors: constants (uploaded once per change), textures
        // only the registers the shaders read (Shader::cbytes); a later shader that reads more uploads again
        if (vsc_up_ver != vsc_ver || vsc_up_bytes < v.cbytes)
        {
            vsc_up_bytes = v.cbytes;
            vsc_off = arena_put(vsc, vsc_up_bytes, 256);
            vsc_up_ver = vsc_ver;
            st_const_bytes += vsc_up_bytes;
        }
        if (psc_up_ver != psc_ver || psc_up_bytes < p.cbytes)
        {
            psc_up_bytes = p.cbytes;
            psc_off = arena_put(psc, psc_up_bytes, 256);
            psc_up_ver = psc_ver;
            st_const_bytes += psc_up_bytes;
        }
        if ((rs[CLIPPLANEENABLE] & 63) && (clip_up_ver != clip_ver || !push_known[B_CLIP]))
        {
            VkDescriptorBufferInfo cbi{arena_buf, arena_put(clip, sizeof clip, 256), sizeof clip};
            VkWriteDescriptorSet cw{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, B_CLIP, 0, 1,
                                    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &cbi, nullptr};
            push_descriptors(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &cw);
            push_known[B_CLIP] = true;
            pushed_ubo[B_CLIP] = {cbi.buffer, cbi.offset, cbi.range};
            clip_up_ver = clip_ver;
        }
        if (alpha_test)
        {
            float ref = (rs[ALPHAREF] & 255) / 255.0f;
            if (ref != alpha_ref_up || !push_known[B_ALPHA_REF])
            {
                float v4[4] = {ref, 0, 0, 0};
                alpha_ref_off = arena_put(v4, 16, 256);
                alpha_ref_up = ref;
                VkDescriptorBufferInfo ab{arena_buf, alpha_ref_off, 16};
                VkWriteDescriptorSet aw{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, B_ALPHA_REF, 0, 1,
                                        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &ab, nullptr};
                push_descriptors(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &aw);
                push_known[B_ALPHA_REF] = true;
                pushed_ubo[B_ALPHA_REF] = {arena_buf, alpha_ref_off, 16};
            }
        }
        // (arena_put may have submitted and reopened the pass; the pipeline stays valid)
        VkDescriptorBufferInfo bi[6] = {{arena_buf, vsc_off, vsc_up_bytes}, {arena_buf, psc_off, psc_up_bytes}, {zero_buf, 0, 256},
                                        {zero_buf, 0, 256}, {zero_buf, 0, 256}, {zero_buf, 0, 256}};
        VkWriteDescriptorSet wr[B_COUNT];
        VkDescriptorImageInfo ii[20];
        uint32_t nw = 0, ni = 0;
        for (uint32_t b = 0; b < 6; ++b)
        {
            if ((b == B_VS_INT && !v.uses_int) || (b == B_PS_INT && !p.uses_int) || (b == B_VS_BOOL && !v.uses_bool) ||
                (b == B_PS_BOOL && !p.uses_bool))
                continue;
            PushedUbo& pu = pushed_ubo[b];
            if (push_known[b] && pu.buf == bi[b].buffer && pu.off == bi[b].offset && pu.range == bi[b].range) continue;
            pu = {bi[b].buffer, bi[b].offset, bi[b].range};
            push_known[b] = true;
            wr[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, b, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi[b], nullptr};
            ++nw;
        }
        const bool same_images = lasti.valid && lasti.vs == vs && lasti.ps == ps && lasti.ver == tex_ver;
        for (int si = 0; si < 2 && !same_images; ++si)
        {
            Shader& sh = si ? p : v;
            for (const vkd3d_shader_descriptor_info& d : sh.descs)
            {
                if (d.type != VKD3D_SHADER_DESCRIPTOR_TYPE_SRV) continue;
                uint32_t n = d.register_index;
                if (n >= (si ? 16u : 4u)) continue;
                uint32_t stage = si ? n : 16 + n;
                int dim = d.resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_CUBE ? 1 : d.resource_type == VKD3D_SHADER_RESOURCE_TEXTURE_3D ? 2 : 0;
                if (si && p.sm1 && n < 6) dim = (int)((dims >> (2 * n)) & 3);   // ps_1_x: compiled for the bound textures
                VkImageView view = dummy_view[dim];
                bool filterable = true;
                Tex* t = tex_of(texs[stage]);
                if (t && t->image)
                {
                    Tex& tx = *t;
                    int tdim = tx.kind == 1 ? 1 : tx.kind == 2 ? 2 : 0;
                    bool bound_as_target = pass_depth == &tx;
                    for (uint32_t c = 0; c < pass_ncolor; ++c) bound_as_target |= pass_color[c].t == &tx;
                    if (tdim == dim && !bound_as_target && !tx.is_null)
                    {
                        view = ss[stage][11] && tx.srgb_view ? tx.srgb_view : tx.sample_view;
                        filterable = tx.filterable && !tx.is_depth;
                    }
                }
                const uint32_t bind = (si ? B_PS_TEX : B_VS_TEX) + n;
                VkSampler smp = sampler(stage, filterable);
                if (push_known[bind] && pushed_img[bind].smp == smp && pushed_img[bind].view == view) continue;
                pushed_img[bind] = {smp, view};
                push_known[bind] = true;
                ii[ni] = {smp, view, VK_IMAGE_LAYOUT_GENERAL};
                wr[nw] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, bind, 0, 1,
                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii[ni], nullptr, nullptr};
                ++nw;
                ++ni;
            }
        }
        // (pushed here, even if the draw is then dropped, so the record above stays true)
        if (nw) { push_descriptors(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, nw, wr); ++st_pushes; st_pushed += nw; }
        lasti.valid = true; lasti.vs = vs; lasti.ps = ps; lasti.ver = tex_ver;
        // vertex buffers
        VkBuffer vbs[17];
        VkDeviceSize vbo[17];
        uint32_t first = 0xffffffffu, last = 0;
        bool ok = true;
        for (const Elem& e : *el)
        {
            if (e.stream >= 16) continue;
            const Stream& st = streams[e.stream];
            if (st.id == 0xffffffffu) { vbs[e.stream] = arena_buf; vbo[e.stream] = up_vb; }
            else
            {
                Buf* b = buf_of(st.id);
                if (!b) { ok = false; break; }
                b->used_serial = serial;
                vbs[e.stream] = b->buf;
                vbo[e.stream] = st.offset;
            }
            if (e.stream < first) first = e.stream;
            if (e.stream > last) last = e.stream;
        }
        if (!ok) { streams[0] = saved0; ++skipped_other; return; }
        if (pipe != bound_pipe)
        {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            ++st_pipe_binds;
            bound_pipe = pipe;
        }
        if (first <= last)
            for (uint32_t s = first; s <= last; ++s)
            {
                bool used = false;
                for (const Elem& e : *el) used |= e.stream == s;
                if (used) bind_vb(s, vbs[s], vbo[s]);
            }
        bind_vb(16, zero_buf, 0);
        if (dyn_dirty || !dyn.valid) { set_dynamic_state(); dyn_dirty = false; }
        ++draws;
        if (fan)
        {
            bind_ib(arena_buf, fan_ib, VK_INDEX_TYPE_UINT32);
            dq_begin();
            vkCmdDrawIndexed(cb, count, instances, 0, indexed && !up ? base_vertex : 0, 0);
        }
        else if (indexed && up)
        {
            bind_ib(arena_buf, up_ib, index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
            dq_begin();
            vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        }
        else if (indexed)
        {
            Buf* b = buf_of(indices);
            if (!b) { streams[0] = saved0; return; }
            b->used_serial = serial;
            bind_ib(b->buf, 0, b->kind == 2 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
            dq_begin();
            vkCmdDrawIndexed(cb, count, instances, start, base_vertex, 0);
        }
        else { dq_begin(); vkCmdDraw(cb, count, instances, start, 0); }
        dq_end();
        streams[0] = saved0;
    }
    void set_dynamic_state()
    {
        // viewport: D3D9's y-up clip space through a negative height; +0.5 moves D3D9's pixel centres onto Vulkan's
        float vx = viewport[0], vy = viewport[1], vw = viewport[2], vh = viewport[3];
        if (vx < 0) vx = 0;
        if (vy < 0) vy = 0;
        if (vx + vw > pass_w) vw = pass_w - vx;
        if (vy + vh > pass_h) vh = pass_h - vy;
        if (vw < 1) vw = 1;
        if (vh < 1) vh = 1;
        float z0 = viewport[4] < viewport[5] ? viewport[4] : viewport[5], z1 = viewport[4] < viewport[5] ? viewport[5] : viewport[4];
        VkViewport vp{vx + 0.5f, vy + vh + 0.5f, vw, -vh, z0, z1};
        const bool all = !dyn.valid;
        dyn.valid = true;
        if (all || memcmp(&vp, &dyn.vp, sizeof vp)) { vkCmdSetViewport(cb, 0, 1, &vp); dyn.vp = vp; }
        int32_t sx = 0, sy = 0, sx1 = (int32_t)pass_w, sy1 = (int32_t)pass_h;
        if (rs[SCISSORTESTENABLE])
        {
            sx = scissor[0] < 0 ? 0 : scissor[0];
            sy = scissor[1] < 0 ? 0 : scissor[1];
            sx1 = scissor[2] < sx1 ? scissor[2] : sx1;
            sy1 = scissor[3] < sy1 ? scissor[3] : sy1;
        }
        VkRect2D sc{{sx, sy}, {(uint32_t)(sx1 > sx ? sx1 - sx : 0), (uint32_t)(sy1 > sy ? sy1 - sy : 0)}};
        if (all || memcmp(&sc, &dyn.sc, sizeof sc)) { vkCmdSetScissor(cb, 0, 1, &sc); dyn.sc = sc; }
        uint32_t bf = rs[BLENDFACTOR];
        if (all || bf != dyn.bf)
        {
            float bc_[4] = {((bf >> 16) & 255) / 255.0f, ((bf >> 8) & 255) / 255.0f, (bf & 255) / 255.0f, (bf >> 24) / 255.0f};
            vkCmdSetBlendConstants(cb, bc_);
            dyn.bf = bf;
        }
        uint32_t cull = rs[CULLMODE];
        if (all || cull != dyn.cull)
        {
            vkCmdSetCullMode(cb, cull == 1 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
            vkCmdSetFrontFace(cb, cull == 3 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
            dyn.cull = cull;
        }
        uint32_t z = rs[ZENABLE] != 0 && pass_depth, zw = z && rs[ZWRITEENABLE], zf = rs[ZFUNC];
        if (all || z != dyn.z) { vkCmdSetDepthTestEnable(cb, z); dyn.z = z; }
        if (all || zw != dyn.zw) { vkCmdSetDepthWriteEnable(cb, zw); dyn.zw = zw; }
        if (all || zf != dyn.zf) { vkCmdSetDepthCompareOp(cb, cmp_op(zf)); dyn.zf = zf; }
        if (all)
        {
            vkCmdSetDepthBoundsTestEnable(cb, VK_FALSE);
            vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
            vkCmdSetRasterizerDiscardEnable(cb, VK_FALSE);
        }
        float bias = fbits(rs[DEPTHBIAS]), slope = fbits(rs[SLOPESCALEDEPTHBIAS]);
        uint32_t bias_on = bias != 0 || slope != 0;
        if (all || bias_on != dyn.bias_on) { vkCmdSetDepthBiasEnable(cb, bias_on); dyn.bias_on = bias_on; }
        if (all || rs[DEPTHBIAS] != dyn.bias || rs[SLOPESCALEDEPTHBIAS] != dyn.slope)
        {
            vkCmdSetDepthBias(cb, bias * 16777215.0f, 0, slope);
            dyn.bias = rs[DEPTHBIAS];
            dyn.slope = rs[SLOPESCALEDEPTHBIAS];
        }
        uint32_t st = rs[STENCILENABLE] != 0 && pass_depth;
        if (all || st != dyn.st) { vkCmdSetStencilTestEnable(cb, st); dyn.st = st; }
        uint32_t front[4] = {rs[STENCILFAIL], rs[STENCILPASS], rs[STENCILZFAIL], rs[STENCILFUNC]};
        uint32_t back[4] = {rs[CCW_STENCILFAIL], rs[CCW_STENCILPASS], rs[CCW_STENCILZFAIL], rs[CCW_STENCILFUNC]};
        if (!rs[TWOSIDEDSTENCILMODE]) memcpy(back, front, sizeof back);
        if (all || memcmp(front, dyn.sops[0], sizeof front))
        {
            vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_BIT, stencil_op(front[0]), stencil_op(front[1]), stencil_op(front[2]), cmp_op(front[3]));
            memcpy(dyn.sops[0], front, sizeof front);
        }
        if (all || memcmp(back, dyn.sops[1], sizeof back))
        {
            vkCmdSetStencilOp(cb, VK_STENCIL_FACE_BACK_BIT, stencil_op(back[0]), stencil_op(back[1]), stencil_op(back[2]), cmp_op(back[3]));
            memcpy(dyn.sops[1], back, sizeof back);
        }
        uint32_t m0 = rs[STENCILMASK] & 255, m1 = rs[STENCILWRITEMASK] & 255, m2 = rs[STENCILREF] & 255;
        if (all || m0 != dyn.masks[0]) { vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, m0); dyn.masks[0] = m0; }
        if (all || m1 != dyn.masks[1]) { vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, m1); dyn.masks[1] = m1; }
        if (all || m2 != dyn.masks[2]) { vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, m2); dyn.masks[2] = m2; }
    }

    // ---- copies --------------------------------------------------------------------------------------------------------------
    void stretch(const uint32_t* w)
    {
        auto s = tex.find(w[0]), d = tex.find(w[7]);
        if (s == tex.end() || d == tex.end() || !s->second->image || !d->second->image) return;
        Tex& st = *s->second;
        Tex& dt = *d->second;
        if (st.is_null || dt.is_null || st.is_depth != dt.is_depth) return;
        uint32_t sl = w[2], dl = w[9];
        int32_t sw = (int32_t)(st.w >> sl ? st.w >> sl : 1), sh = (int32_t)(st.h >> sl ? st.h >> sl : 1);
        int32_t dw = (int32_t)(dt.w >> dl ? dt.w >> dl : 1), dh = (int32_t)(dt.h >> dl ? dt.h >> dl : 1);
        auto rect = [](const uint32_t* r, int32_t W, int32_t H, int32_t o[4]) {
            if (r[2] == 0xffffffffu || (r[0] == 0 && r[1] == 0 && r[2] == 0 && r[3] == 0)) { o[0] = 0; o[1] = 0; o[2] = W; o[3] = H; }
            else { o[0] = (int32_t)r[0]; o[1] = (int32_t)r[1]; o[2] = (int32_t)r[2]; o[3] = (int32_t)r[3]; }
        };
        int32_t sr[4], dr[4];
        rect(w + 3, sw, sh, sr);
        rect(w + 10, dw, dh, dr);
        end_pass();
        VkImageAspectFlags aspect = st.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        bool same_size = sr[2] - sr[0] == dr[2] - dr[0] && sr[3] - sr[1] == dr[3] - dr[1];
        if ((st.fi.block || dt.fi.block || st.is_depth) || (same_size && st.vk == dt.vk))
        {
            if (!same_size || st.vk != dt.vk) { warn("stretch between these formats/sizes skipped"); return; }
            VkImageCopy c{};
            c.srcSubresource = {aspect, sl, st.kind == 1 ? w[1] : 0, 1};
            c.srcOffset = {sr[0], sr[1], 0};
            c.dstSubresource = {aspect, dl, dt.kind == 1 ? w[8] : 0, 1};
            c.dstOffset = {dr[0], dr[1], 0};
            c.extent = {(uint32_t)(sr[2] - sr[0]), (uint32_t)(sr[3] - sr[1]), 1};
            ++st_blits;
            vkCmdCopyImage(cb, st.image, VK_IMAGE_LAYOUT_GENERAL, dt.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        }
        else
        {
            VkImageBlit b{};
            b.srcSubresource = {aspect, sl, st.kind == 1 ? w[1] : 0, 1};
            b.srcOffsets[0] = {sr[0], sr[1], 0};
            b.srcOffsets[1] = {sr[2], sr[3], 1};
            b.dstSubresource = {aspect, dl, dt.kind == 1 ? w[8] : 0, 1};
            b.dstOffsets[0] = {dr[0], dr[1], 0};
            b.dstOffsets[1] = {dr[2], dr[3], 1};
            ++st_blits;
            vkCmdBlitImage(cb, st.image, VK_IMAGE_LAYOUT_GENERAL, dt.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                           w[14] == 2 && st.filterable ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        }
        barrier();
    }
    void color_fill(const uint32_t* w)
    {
        auto it = tex.find(w[0]);
        if (it == tex.end() || !it->second->image || it->second->is_depth || it->second->fi.block || it->second->is_null) return;
        Tex& t = *it->second;
        uint32_t color = w[7];
        end_pass();
        VkClearColorValue c{{((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f, (color >> 24) / 255.0f}};
        if (w[3] == 0xffffffffu || w[5] == 0xffffffffu)
        {
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, w[2], 1, t.kind == 1 ? w[1] : 0, 1};
            ++st_img_clears, vkCmdClearColorImage(cb, t.image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
            barrier();
            return;
        }
        // a rectangle: through a one-off rendering pass
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = target_view(t, w[1], w[2]);
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        uint32_t lw = t.w >> w[2] ? t.w >> w[2] : 1, lh = t.h >> w[2] ? t.h >> w[2] : 1;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {lw, lh}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cb, &ri);
        VkClearAttachment at{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        at.clearValue.color = c;
        int32_t x0 = (int32_t)w[3], y0 = (int32_t)w[4], x1 = (int32_t)w[5] < (int32_t)lw ? (int32_t)w[5] : (int32_t)lw,
                y1 = (int32_t)w[6] < (int32_t)lh ? (int32_t)w[6] : (int32_t)lh;
        if (x1 > x0 && y1 > y0)
        {
            VkClearRect r{{{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, 1};
            vkCmdClearAttachments(cb, 1, &at, 1, &r);
        }
        vkCmdEndRendering(cb);
        barrier();
    }

    void present(uint32_t frame)
    {
        end_pass();
        auto bb = tex.find(1);
        VkSemaphore wait = VK_NULL_HANDLE, signal = VK_NULL_HANDLE;
        VkPipelineStageFlags wait_stage = 0;
        if (bb != tex.end() && bb->second->image && cfg.present)
            cfg.present(cb, D3dVkImage{bb->second->image, bb->second->vk, bb->second->w, bb->second->h}, frame, &wait, &wait_stage, &signal);
        submit(wait, wait_stage, signal);
        ++frames;
        if (draws - st_frame_draws0 > st_max_draws) st_max_draws = draws - st_frame_draws0;
        st_frame_draws0 = draws;
        if (cfg.after_present) cfg.after_present(frame);
    }

    void resize(uint32_t w, uint32_t h)
    {
        auto bb = tex.find(1);
        if (bb != tex.end() && bb->second->w == w && bb->second->h == h) return;
        create_texture(1, 3, 22, w, h, 1, 1, 1);
        viewport[0] = viewport[1] = 0; viewport[2] = (float)w; viewport[3] = (float)h; viewport[4] = 0; viewport[5] = 1;
        dyn_dirty = true;
    }

    bool init(const D3dVkConfig& c)
    {
        cfg = c;
        dev = c.device;
        tex.reserve(4096); bufs.reserve(8192); shaders.reserve(2048); vs_modules.reserve(2048);
        vkGetPhysicalDeviceProperties(c.phys, &props);
        vkGetPhysicalDeviceMemoryProperties(c.phys, &memprops);
        push_descriptors = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR");
        if (cfg.gpl) start_pool(3);     // pipeline-library compiles (Switch: the cores the game's main and renderer threads leave)
        if (!push_descriptors) push_descriptors = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSet");
        if (!push_descriptors) { cfg.log("[vk] no push descriptors\n"); return false; }
        VkPhysicalDeviceFeatures f;
        vkGetPhysicalDeviceFeatures(c.phys, &f);
        bc = f.textureCompressionBC;
        aniso = f.samplerAnisotropy;
        max_aniso = props.limits.maxSamplerAnisotropy;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(c.phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;
        for (auto& row : ss)
        {
            const uint32_t d[14] = {0, 1, 1, 1, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0};
            memcpy(row, d, sizeof d);
        }
        memset(rs, 0, sizeof rs);
        rs[ZENABLE] = 1; rs[FILLMODE] = 3; rs[ZWRITEENABLE] = 1; rs[SRCBLEND] = 2; rs[DESTBLEND] = 1; rs[CULLMODE] = 3;
        rs[ZFUNC] = 4; rs[ALPHAFUNC] = 8; rs[STENCILFAIL] = 1; rs[STENCILZFAIL] = 1; rs[STENCILPASS] = 1; rs[STENCILFUNC] = 8;
        rs[STENCILMASK] = 0xffffffffu; rs[STENCILWRITEMASK] = 0xffffffffu; rs[COLORWRITEENABLE] = 15; rs[BLENDOP] = 1;
        rs[CCW_STENCILFAIL] = 1; rs[CCW_STENCILZFAIL] = 1; rs[CCW_STENCILPASS] = 1; rs[CCW_STENCILFUNC] = 8;
        rs[COLORWRITEENABLE1] = rs[COLORWRITEENABLE2] = rs[COLORWRITEENABLE3] = 15; rs[BLENDFACTOR] = 0xffffffffu;
        rs[SRCBLENDALPHA] = 2; rs[DESTBLENDALPHA] = 1; rs[BLENDOPALPHA] = 1;
        rt[0] = {1, 0, 0};

        for (int i = 0; i < kSlots; ++i)
        {
            VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, c.queue_family};
            vkCreateCommandPool(dev, &pci, nullptr, &pools[i]);
            VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pools[i], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            vkAllocateCommandBuffers(dev, &cai, &cbs[i]);
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            vkCreateFence(dev, &fci, nullptr, &fences[i]);
        }
        pool = pools[0];
        cb = cbs[0];
        {
            VkPipelineCacheCreateInfo pc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            pc.initialDataSize = c.pipeline_cache_size;
            pc.pInitialData = c.pipeline_cache_size ? c.pipeline_cache_data : nullptr;
            if (vkCreatePipelineCache(dev, &pc, nullptr, &pcache) != VK_SUCCESS)
            {
                pc.initialDataSize = 0;                    // stale or foreign data: start empty
                pc.pInitialData = nullptr;
                if (vkCreatePipelineCache(dev, &pc, nullptr, &pcache) != VK_SUCCESS) pcache = VK_NULL_HANDLE;
            }
            char m[120];
            snprintf(m, sizeof m, "[vk] pipeline cache: %zu bytes loaded%s\n", c.pipeline_cache_size, pcache ? "" : " (no cache)");
            cfg.log(m);
        }

        auto make_buffer = [&](VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer& b, Alloc& m) {
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = size;
            bi.usage = usage;
            vkCreateBuffer(dev, &bi, nullptr, &b);
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(dev, b, &req);
            if (!alloc(1, req, true, m)) return false;
            vkBindBufferMemory(dev, b, m.mem, m.offset);
            return true;
        };
        for (int i = 0; i < kSlots; ++i)
            if (!make_buffer(arena_size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT, arena_bufs[i], arenas[i]))
                return false;
        arena_buf = arena_bufs[0];
        arena = arenas[0];
        if (!make_buffer(4096, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, zero_buf, zero_mem)) return false;
        memset(zero_mem.map, 0, 4096);

        VkDescriptorSetLayoutBinding lb[B_COUNT];
        uint32_t n = 0;
        for (uint32_t b = 0; b < 6; ++b)
            lb[n++] = {b, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, (b & 1) ? (VkShaderStageFlags)VK_SHADER_STAGE_FRAGMENT_BIT : (VkShaderStageFlags)VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        lb[n++] = {B_ALPHA_REF, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        lb[n++] = {B_CLIP, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        for (uint32_t b = 0; b < 16; ++b) lb[n++] = {B_PS_TEX + b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        for (uint32_t b = 0; b < 4; ++b) lb[n++] = {B_VS_TEX + b, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        lci.bindingCount = n;
        lci.pBindings = lb;
        if (vkCreateDescriptorSetLayout(dev, &lci, nullptr, &set_layout) != VK_SUCCESS) { cfg.log("[vk] descriptor set layout failed\n"); return false; }
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &set_layout;
        vkCreatePipelineLayout(dev, &plci, nullptr, &pipe_layout);

        {
            uint32_t qn = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qn, nullptr);
            std::vector<VkQueueFamilyProperties> qf(qn);
            vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qn, qf.data());
            uint32_t bits = c.queue_family < qn ? qf[c.queue_family].timestampValidBits : 0;
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = kSlots * 2;
            ts_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
            if (bits && vkCreateQueryPool(dev, &qi, nullptr, &ts_pool) != VK_SUCCESS) ts_pool = VK_NULL_HANDLE;
            qi.queryCount = kPassMax * 2;
            if (bits && vkCreateQueryPool(dev, &qi, nullptr, &pt_pool) != VK_SUCCESS) pt_pool = VK_NULL_HANDLE;
            qi.queryCount = kDrawMax * 2;
            if (bits && vkCreateQueryPool(dev, &qi, nullptr, &dq_pool) != VK_SUCCESS) dq_pool = VK_NULL_HANDLE;
        }
        begin_cb();
        // dummy textures (opaque black), for samplers with nothing (or the wrong kind) bound
        for (int k = 0; k < 3; ++k)
        {
            uint32_t id = 0xfffffff0u + k;
            create_texture(id, k == 1 ? 1 : k == 2 ? 2 : 0, 21, 1, 1, 1, 1, 0);
            Tex& t = *tex[id];
            VkClearColorValue cv{{0, 0, 0, 1}};
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            ++st_img_clears, vkCmdClearColorImage(cb, t.image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
            dummy_view[k] = t.sample_view;
        }
        barrier();
        resize(1280, 720);
        char m[200];
        snprintf(m, sizeof m, "[vk] renderer on %s (Vulkan %u.%u), BC %s, depth format %d\n", props.deviceName,
                 VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), bc ? "yes" : "no", depth_format);
        cfg.log(m);
        create_shader(kFfpVs, 0, kFfpVsTokens, sizeof kFfpVsTokens);
        create_shader(kFfpPs, 1, kFfpPsTokens, sizeof kFfpPsTokens);
        if (!shaders[kFfpVs]->ok || !shaders[kFfpPs]->ok) cfg.log("[vk] built-in fixed-function shaders failed\n");
        return true;
    }

    void exec(uint32_t op, const uint8_t* p, uint32_t bytes)
    {
        const uint32_t* w = (const uint32_t*)p;
        uint32_t nw = bytes / 4;
        auto need = [&](uint32_t words) { return nw >= words; };
        switch (op)
        {
        case OP_CREATE_TEXTURE: if (need(8)) create_texture(w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]); break;
        case OP_DESTROY:
        {
            if (!need(1)) break;
            near_tex.clear();
            near_buf.clear();
            ++tex_ver;
            ++pipe_ver;
            lasti.valid = false;
            auto t = tex.find(w[0]);
            if (t != tex.end() && w[0] != 1)
            {
                retire_tex(std::move(t->second));
                tex.erase(t);
            }
            auto b = bufs.find(w[0]);
            if (b != bufs.end())
            {
                retire_buf(*b->second);
                bufs.erase(b);
            }
            shaders.erase(w[0]);
            break;
        }
        case OP_UPLOAD_TEXTURE: if (need(9)) upload_texture(w, p + 36, bytes - 36); break;
        case OP_CREATE_BUFFER: if (need(3)) create_buffer(w[0], w[1], w[2]); break;
        case OP_UPLOAD_BUFFER: if (need(3)) upload_buffer(w[0], w[1], w[2] < bytes - 12 ? w[2] : bytes - 12, p + 12); break;
        case OP_UPLOAD_BUFFER_FLAGS: if (need(4)) upload_buffer(w[0], w[1], w[2] < bytes - 16 ? w[2] : bytes - 16, p + 16, w[3]); break;
        case OP_CREATE_SHADER: if (need(8)) create_shader(w[0], w[1], w + 8, w[7] < bytes - 32 ? w[7] : bytes - 32); break;
        case OP_CREATE_DECL:
        {
            if (!need(2)) break;
            auto d = std::make_unique<Decl>();
            d->key = next_decl_key++;
            for (uint32_t i = 0; i < w[1] && 8 + 8 * i + 8 <= bytes; ++i)
            {
                const uint8_t* e = p + 8 + 8 * i;
                uint16_t stream, offset;
                memcpy(&stream, e, 2);
                memcpy(&offset, e + 2, 2);
                if (stream == 0xff) break;
                if (e[4] == 17) continue;      // D3DDECLTYPE_UNUSED
                d->el.push_back({stream, offset, e[4], e[6], e[7]});
            }
            decls[w[0]] = std::move(d);
            ++pipe_ver;
            break;
        }
        case OP_RENDER_STATE: if (need(2) && w[0] < 256 && rs[w[0]] != w[1]) { rs[w[0]] = w[1]; ++pipe_ver; dyn_dirty = true; } break;
        case OP_SAMPLER_STATE: if (need(3) && w[0] < 20 && w[1] < 14 && ss[w[0]][w[1]] != w[2]) { ss[w[0]][w[1]] = w[2]; ++tex_ver; } break;
        case OP_SET_TEXTURE: if (need(2) && w[0] < 20 && texs[w[0]] != w[1]) { texs[w[0]] = w[1]; ++tex_ver; } break;
        case OP_SET_SHADER: if (need(2)) { uint32_t& sh = w[0] ? ps : vs; if (sh != w[1]) { sh = w[1]; ++pipe_ver; } } break;
        case OP_SHADER_CONST:
        {
            if (!need(3)) break;
            float* arr = w[0] ? psc : vsc;
            uint32_t max = w[0] ? kPsConsts : kVsConsts, start = w[1], count = w[2];
            if (start >= max) break;
            if (start + count > max) count = max - start;
            if (12 + count * 16 > bytes) count = (bytes - 12) / 16;
            if (!memcmp(arr + start * 4, p + 12, count * 16)) break;      // the values already there
            memcpy(arr + start * 4, p + 12, count * 16);
            if (w[0]) ++psc_ver; else ++vsc_ver;
            break;
        }
        case OP_SET_STREAM: if (need(4) && w[0] < 16) { if (streams[w[0]].stride != w[3]) ++pipe_ver; streams[w[0]].id = w[1]; streams[w[0]].offset = w[2]; streams[w[0]].stride = w[3]; } break;
        case OP_STREAM_FREQ: if (need(2) && w[0] < 16) { streams[w[0]].freq = w[1]; ++pipe_ver; } break;
        case OP_SET_INDICES: if (need(1)) indices = w[0]; break;
        case OP_SET_DECL: if (need(1) && decl != w[0]) { decl = w[0]; ++pipe_ver; } break;
        case OP_SET_FVF: if (need(1) && (fvf != w[0] || decl)) { fvf = w[0]; decl = 0; ++pipe_ver; } break;
        case OP_SET_TARGET:
        {
            if (!need(4) || w[0] >= 4) break;
            Target nt{w[1], w[2], w[3]};
            static const bool log_targets = getenv("D3DVK_LOG_TARGETS") != nullptr;    // renderer debugging
            if (log_targets)
            {
                auto lt = tex.find(nt.id);
                char b[160];
                snprintf(b, sizeof b, "[target] frame %u: rt%u = %u face %u level %u kind %d\n", dbg_presents, w[0], nt.id, nt.face,
                         nt.level, lt != tex.end() && lt->second ? (int)lt->second->kind : -1);
                cfg.log(b);
            }
            if (nt.id != rt[w[0]].id || nt.face != rt[w[0]].face || nt.level != rt[w[0]].level) { end_pass(); rt[w[0]] = nt; }
            if (w[0] == 0 && nt.id)
            {
                auto t = tex.find(nt.id);
                if (t != tex.end())
                {
                    viewport[0] = viewport[1] = 0;
                    viewport[2] = (float)(t->second->w >> nt.level ? t->second->w >> nt.level : 1);
                    viewport[3] = (float)(t->second->h >> nt.level ? t->second->h >> nt.level : 1);
                    viewport[4] = 0; viewport[5] = 1;
                    dyn_dirty = true;
                }
            }
            break;
        }
        case OP_SET_DEPTH: if (need(1) && depth != w[0]) { end_pass(); depth = w[0]; } break;
        case OP_VIEWPORT:
            if (need(6)) { viewport[0] = (float)w[0]; viewport[1] = (float)w[1]; viewport[2] = (float)w[2]; viewport[3] = (float)w[3];
                           viewport[4] = fbits(w[4]); viewport[5] = fbits(w[5]); dyn_dirty = true; }
            break;
        case OP_SCISSOR: if (need(4)) { for (int i = 0; i < 4; ++i) scissor[i] = (int32_t)w[i]; dyn_dirty = true; } break;
        case OP_CLEAR: if (need(4)) clear(w[0], w[1], fbits(w[2]), w[3]); break;
        case OP_DRAW: case OP_DRAW_INDEXED: if (need(op == OP_DRAW ? 3 : 6)) draw(op, w, nullptr, 0); break;
        case OP_DRAW_UP: if (need(4)) draw(op, w, p + 16, bytes - 16); break;
        case OP_DRAW_INDEXED_UP: if (need(8)) draw(op, w, p + 32, bytes - 32); break;
        case OP_STRETCH: if (need(15)) stretch(w); break;
        case OP_COLOR_FILL: if (need(8)) color_fill(w); break;
        case OP_PRESENT: present(need(1) ? w[0] : 0); ++dbg_presents; break;
        case OP_RESIZE: if (need(2)) { end_pass(); resize(w[0], w[1]); } break;
        case OP_CLIP_PLANE: if (need(5) && w[0] < 6 && memcmp(clip[w[0]], w + 1, 16)) { memcpy(clip[w[0]], w + 1, 16); ++clip_ver; } break;
        case OP_TEX_STAGE_STATE: case OP_SET_TRANSFORM: break;
        default: warn("unknown op " + std::to_string(op)); break;
        }
    }
};

D3dVk* d3dvk_create(const D3dVkConfig& cfg)
{
    D3dVk* r = new D3dVk();
    if (!r->init(cfg)) { delete r; return nullptr; }
    return r;
}
void d3dvk_destroy(D3dVk* r)
{
    if (!r) return;
    r->stop_pool();
    vkDeviceWaitIdle(r->dev);
    delete r;     // the device goes with the host; its objects go with it
}
// D3DVK_PROFILE=1 (test hosts): time spent per command type (renderer thread, wall clock), printed every 60 presents
static double g_prof_ns[64];
static uint64_t g_prof_n[64];
void d3dvk_exec(D3dVk* r, uint32_t op, const uint8_t* payload, uint32_t bytes)
{
    static const int prof = getenv("D3DVK_PROFILE") ? atoi(getenv("D3DVK_PROFILE")) : 0;   // frames per report
    if (!prof) { r->exec(op, payload, bytes); return; }
    auto t0 = std::chrono::steady_clock::now();
    r->exec(op, payload, bytes);
    double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    g_prof_ns[op & 63] += ns;
    ++g_prof_n[op & 63];
    static uint32_t presents;
    if (op == OP_PRESENT && ++presents % prof == 0)
    {
        char b[2048];
        int k = snprintf(b, sizeof b, "[prof] %d frames, ms per frame by op (count per frame):", prof);
        for (int i = 0; i < 64; ++i)
            if (g_prof_n[i]) k += snprintf(b + k, sizeof b - k, " op%d %.2f (%llu)", i, g_prof_ns[i] / (prof * 1e6), (unsigned long long)(g_prof_n[i] / prof));
        snprintf(b + k, sizeof b - k, "\n");
        r->cfg.log(b);
        memset(g_prof_ns, 0, sizeof g_prof_ns);
        memset(g_prof_n, 0, sizeof g_prof_n);
    }
}
void d3dvk_stats(D3dVk* r, char* out, size_t n)
{
    snprintf(out, n, "frames %llu, draws %llu, skipped: no shader %llu, shader failed %llu, pipeline failed %llu, other %llu; "
             "%zu shaders, %zu pipelines, %zu textures, %zu buffers; since last: %llu new pipelines (%.0f ms, worst %.1f ms), "
             "%llu submits, %llu GPU waits (%.0f ms), %llu buffer renames (%llu KB), %llu in-frame buffer copies, %llu no-overwrite writes, %llu discards; "
             "most draws in a frame %llu, %llu passes, %llu pipeline lookups, %llu pipeline binds, %llu pushes (%llu descriptors), "
             "constants %llu KB, queue submit %.0f ms, GPU busy %.0f ms (%llu submits); outside passes: %llu barriers, "
             "%llu texture uploads (%llu KB), %llu image clears, %llu image copies/blits; %llu targets with own memory (live); "
             "pipeline libraries: %s, %llu compiled, %llu at a draw, %llu links",
             (unsigned long long)r->frames, (unsigned long long)r->draws, (unsigned long long)r->skipped_noshader,
             (unsigned long long)r->skipped_shader, (unsigned long long)r->skipped_pipe, (unsigned long long)r->skipped_other,
             r->shaders.size(), r->pipelines.size(), r->tex.size(), r->bufs.size(), (unsigned long long)r->st_pipelines,
             r->st_pipe_ms, r->st_pipe_max_ms, (unsigned long long)r->st_submits, (unsigned long long)r->st_waits, r->st_wait_ms,
             (unsigned long long)r->st_renames, (unsigned long long)r->st_rename_kb, (unsigned long long)r->st_gpu_copies,
             (unsigned long long)r->st_nooverwrite, (unsigned long long)r->st_discards, (unsigned long long)r->st_max_draws,
             (unsigned long long)r->st_passes, (unsigned long long)r->st_pipe_lookups, (unsigned long long)r->st_pipe_binds,
             (unsigned long long)r->st_pushes, (unsigned long long)r->st_pushed, (unsigned long long)(r->st_const_bytes >> 10),
             r->st_submit_ms, r->st_gpu_ms, (unsigned long long)r->st_gpu_n, (unsigned long long)r->st_barriers,
             (unsigned long long)r->st_uploads, (unsigned long long)r->st_upload_kb, (unsigned long long)r->st_img_clears,
             (unsigned long long)r->st_blits, (unsigned long long)r->st_dedicated, r->cfg.gpl ? "on" : "off",
             (unsigned long long)r->st_libs, (unsigned long long)r->st_late_libs, (unsigned long long)r->st_links);
    r->st_barriers = r->st_uploads = r->st_upload_kb = r->st_img_clears = r->st_blits = 0;
    r->st_max_draws = r->st_passes = r->st_pipe_lookups = r->st_pipe_binds = r->st_pushes = r->st_pushed = r->st_const_bytes = 0;
    r->st_submit_ms = r->st_gpu_ms = 0;
    r->st_gpu_n = 0;
    r->st_pipelines = r->st_submits = r->st_renames = r->st_rename_kb = r->st_gpu_copies = r->st_waits = 0;
    r->st_nooverwrite = r->st_discards = 0;
    r->st_pipe_ms = r->st_pipe_max_ms = r->st_wait_ms = 0;
}
bool d3dvk_pipeline_cache(D3dVk* r, std::vector<uint8_t>& out)
{
    if (!r || !r->pcache) return false;
    size_t n = 0;
    if (vkGetPipelineCacheData(r->dev, r->pcache, &n, nullptr) != VK_SUCCESS || !n) return false;
    out.resize(n);
    if (vkGetPipelineCacheData(r->dev, r->pcache, &n, out.data()) != VK_SUCCESS) return false;
    out.resize(n);
    return true;
}
size_t d3dvk_pipeline_count(D3dVk* r) { return r ? r->pipelines.size() : 0; }
