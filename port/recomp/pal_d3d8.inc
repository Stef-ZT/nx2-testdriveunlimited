// PAL Direct3D 8 (World Racing): the D3D8 interfaces over the D3D9 device, resources and command ring above.
// Included at the end of pal_d3d9.cpp (same translation unit: Device, Tex, Buf, emit() are shared).
//
// What differs from D3D9, and how it is mapped:
// - present parameters (13 words, no MultiSampleQuality), caps (the first 53 words of D3DCAPS9), surface and volume
//   descriptions (Size where D3D9 has MultiSampleType/Quality);
// - sampler states are texture stage states (ADDRESSU..MAXANISOTROPY, ADDRESSW) -> OP_SAMPLER_STATE;
// - vertex shaders are DWORD handles: an FVF code, or a handle from CreateVertexShader (declaration tokens + an
//   optional vs.1.1 function). The declaration becomes a D3D9 vertex declaration (register r -> TEXCOORD r for
//   shaders), the function gets the D3D9 dcl instructions it lacks; constants in the declaration are loaded on Set;
// - pixel shaders are handles too (ps.1.x tokens pass through);
// - SetStreamSource has no offset, SetIndices carries the base vertex index, DrawIndexedPrimitive has none;
// - CreateImageSurface (system-memory surface), CopyRects (CPU copy, uploaded), GetFrontBuffer;
// - state blocks are tokens (recorded and applied here: see Block8).
// Fixed-function draws (no vertex or pixel shader) get shaders generated from the device state (pal_ffp.inc).

#include <array>
#include <cstdarg>
#include <string>

namespace {
const uint32_t kVsHandleBase = 0x80000001u;    // D3D8 FVF codes have bit 0 clear and stay below 0x01000000

struct Vs8
{
    uint32_t handle;
    uint32_t decl_id;                          // D3D9 declaration sent to the renderer
    uint32_t shader_obj = 0;                   // D3D9 shader object (0: fixed function with a declaration)
    std::vector<uint32_t> decl_tokens, func_tokens;
    std::vector<std::pair<uint32_t, std::vector<float>>> consts;   // D3DVSD_CONST blocks
    uint32_t ff_regs = 0;                      // fixed function: bit r = register r is fed by the declaration
    uint32_t ff_fvf_like = 0;                  // fixed function: the equivalent FVF (for the generator), 0 = none
    bool writes_fog = false;                   // vs.1.1 writes oFog (the generated pixel shader reads FOG then)
};
struct Ps8 { uint32_t handle, shader_obj; std::vector<uint32_t> tokens; };

std::map<uint32_t, Vs8*> g_vs8;
std::map<uint32_t, Ps8*> g_ps8;
uint32_t g_next_vs8 = kVsHandleBase, g_next_ps8 = 1;
uint32_t g_vs_handle = 0, g_ps_handle = 0, g_base_vertex = 0;
uint32_t g_stream_obj8[16] = {}, g_stream_stride8[16] = {};
float g_vsc8[96 * 4] = {}, g_psc8[8 * 4] = {};

// ---- D3D8 caps: the D3D9 table's first 53 words, with SM1 shader versions -----------------------------------------------
void caps8(uint32_t out)
{
    uint32_t c[53];
    memcpy(c, kCaps, sizeof c);
    c[49] = 0xFFFE0101u;                       // VertexShaderVersion vs.1.1
    c[50] = 96;                                // MaxVertexShaderConst
    c[51] = 0xFFFF0104u;                       // PixelShaderVersion ps.1.4
    float one = 1.0f; memcpy(&c[52], &one, 4); // MaxPixelShaderValue
    memcpy(gbuf(out), c, sizeof c);
}

// ---- resources ---------------------------------------------------------------------------------------------------------------
void sf8_GetDesc(FnvCpu& s)
{
    Surf* sf = (Surf*)com_host(A(0));
    Tex* t = sf->tex;
    uint32_t d = A(1);
    uint32_t lw = t->lw(sf->level), lh = t->lh(sf->level);
    M32(d) = t->fmt; M32(d + 4) = 1; M32(d + 8) = t->usage; M32(d + 12) = t->pool;
    M32(d + 16) = pal_d3d_format_bytes(t->fmt, lw, lh, nullptr, nullptr); M32(d + 20) = 0;
    M32(d + 24) = lw; M32(d + 28) = lh;
    RET(0, 2);
}
void sf8_LockRect(FnvCpu& s) { Surf* sf = (Surf*)com_host(A(0)); lock_rect(sf->tex, sf->face, sf->level, A(1), A(2), A(3)); RET(0, 4); }
void sf8_GetContainer(FnvCpu& s)
{
    Surf* sf = (Surf*)com_host(A(0));
    if (sf->tex->kind < 3 && sf->tex->obj) { M32(A(2)) = sf->tex->obj; ++M32(sf->tex->obj + 8); RET(0, 3); }
    M32(A(2)) = g_device_obj; ++M32(g_device_obj + 8);
    RET(0, 3);
}
ComClass* surface_class8()
{
    static ComClass* c = com_class("IDirect3DSurface8", {
        {"Release", sf_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5},
        {"GetPrivateData", [](FnvCpu& s) { hret(s, 0x88760866u, 4); }}, {"FreePrivateData", res_ok2},
        {"GetContainer", sf8_GetContainer}, {"GetDesc", sf8_GetDesc}, {"LockRect", sf8_LockRect},
        {"UnlockRect", sf_UnlockRect}});
    return c;
}
void tx8_GetLevelDesc(FnvCpu& s)
{
    Tex* t = (Tex*)com_host(A(0));
    uint32_t l = A(1), d = A(2);
    if (l >= t->levels) RET(D3DERR_INVALIDCALL, 3);
    M32(d) = t->fmt; M32(d + 4) = t->kind == 2 ? 2 : 1; M32(d + 8) = t->usage; M32(d + 12) = t->pool;
    M32(d + 16) = pal_d3d_format_bytes(t->fmt, t->lw(l), t->lh(l), nullptr, nullptr) * (t->kind == 2 ? t->ld(l) : 1);
    if (t->kind == 2) { M32(d + 20) = t->lw(l); M32(d + 24) = t->lh(l); M32(d + 28) = t->ld(l); }
    else { M32(d + 20) = 0; M32(d + 24) = t->lw(l); M32(d + 28) = t->lh(l); }
    RET(0, 3);
}
void vt8_GetVolumeLevel(FnvCpu& s) { M32(A(2)) = 0; RET(D3DERR_INVALIDCALL, 3); }
ComClass* texture_class8(uint32_t kind)
{
    static ComClass* c2 = com_class("IDirect3DTexture8", {
        {"Release", tx_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", tx_GetType},
        {"SetLOD", tx_SetLOD}, {"GetLOD", res_zero1}, {"GetLevelCount", tx_GetLevelCount},
        {"GetLevelDesc", tx8_GetLevelDesc}, {"GetSurfaceLevel", tx_GetSurfaceLevel}, {"LockRect", tx_LockRect},
        {"UnlockRect", tx_UnlockRect}, {"AddDirtyRect", tx_AddDirtyRect}});
    static ComClass* cc = com_class("IDirect3DCubeTexture8", {
        {"Release", tx_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", tx_GetType},
        {"SetLOD", tx_SetLOD}, {"GetLOD", res_zero1}, {"GetLevelCount", tx_GetLevelCount},
        {"GetLevelDesc", tx8_GetLevelDesc}, {"GetCubeMapSurface", tx_GetCubeMapSurface}, {"LockRect", cu_LockRect},
        {"UnlockRect", cu_UnlockRect}, {"AddDirtyRect", tx_AddDirtyRect3}});
    static ComClass* cv = com_class("IDirect3DVolumeTexture8", {
        {"Release", tx_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", tx_GetType},
        {"SetLOD", tx_SetLOD}, {"GetLOD", res_zero1}, {"GetLevelCount", tx_GetLevelCount},
        {"GetLevelDesc", tx8_GetLevelDesc}, {"GetVolumeLevel", vt8_GetVolumeLevel}, {"LockBox", vt_LockBox},
        {"UnlockBox", vt_UnlockBox}, {"AddDirtyBox", tx_AddDirtyRect}});
    return kind == 1 ? cc : kind == 2 ? cv : c2;
}
ComClass* buffer_class8(bool index)
{
    static ComClass* cv = com_class("IDirect3DVertexBuffer8", {
        {"Release", bf_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", bf_GetTypeV},
        {"Lock", bf_Lock}, {"Unlock", bf_Unlock}, {"GetDesc", bf_GetDesc}});
    static ComClass* ci = com_class("IDirect3DIndexBuffer8", {
        {"Release", bf_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", bf_GetTypeI},
        {"Lock", bf_Lock}, {"Unlock", bf_Unlock}, {"GetDesc", bf_GetDesc}});
    return index ? ci : cv;
}

void log8(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log8(const char* fmt, ...)
{
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    size_t n = strlen(buf);
    buf[n] = 10; buf[n + 1] = 0;
    fnv_host_log(buf);
}

// ---- state blocks (D3D8 tokens) --------------------------------------------------------------------------------------------
// Recorded between BeginStateBlock/EndStateBlock or captured whole by CreateStateBlock; Apply replays the calls.
struct Block8
{
    std::vector<std::pair<uint32_t, uint32_t>> rs;                 // render states
    std::vector<std::array<uint32_t, 3>> tss;                       // stage, type, value
    std::vector<std::pair<uint32_t, uint32_t>> tex;                 // stage, texture object
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> xf;      // transforms
    bool has_vs = false, has_ps = false; uint32_t vs = 0, ps = 0;
};
std::map<uint32_t, Block8*> g_blocks8;
uint32_t g_next_block8 = 1;
Block8* g_rec8 = nullptr;

// ---- the device -----------------------------------------------------------------------------------------------------------
void set_rs(Device* d, uint32_t st, uint32_t v)
{
    if (st >= 256) return;
    if (d->rs[st] != v || !d->rs_sent[st]) { emit(OP_RENDER_STATE, {st, v}); d->rs_sent[st] = 1; }
    d->rs[st] = v;
}
void set_ss(Device* d, uint32_t stage, uint32_t type, uint32_t v)
{
    if (stage >= 20 || type >= 14) return;
    if (d->ss[stage][type] != v || !d->ss_sent[stage][type]) { emit(OP_SAMPLER_STATE, {stage, type, v}); d->ss_sent[stage][type] = 1; }
    d->ss[stage][type] = v;
}
// D3D8 texture stage state -> D3D9 sampler state type (0 = a real texture stage state)
uint32_t tss_to_ss(uint32_t t)
{
    switch (t)
    {
    case 13: return 1; case 14: return 2; case 25: return 3; case 15: return 4; case 16: return 5; case 17: return 6;
    case 18: return 7; case 19: return 8; case 20: return 9; case 21: return 10;
    default: return 0;
    }
}

void dv8_GetDeviceCaps(FnvCpu& s) { caps8(A(1)); RET(0, 2); }
void dv8_GetDisplayMode(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t m = A(1);
    M32(m) = d->bb_w; M32(m + 4) = d->bb_h; M32(m + 8) = 60; M32(m + 12) = 22;
    RET(0, 2);
}
void pp8_to_9(uint32_t src, uint32_t* pp)
{
    const uint32_t* p8 = (const uint32_t*)gbuf(src);
    memset(pp, 0, 56);
    for (int i = 0; i < 5; ++i) pp[i] = p8[i];
    pp[5] = 0;
    for (int i = 5; i < 13; ++i) pp[i + 1] = p8[i];
    pp[4] = 0;                                 // no multisampling
}
void dv8_Reset(FnvCpu& s)
{
    Device* d = D(s);
    pp8_to_9(A(1), d->pp);
    make_backbuffer(d);
    log8("[d3d8] Reset: %ux%u format %u", d->pp[0], d->pp[1], d->pp[2]);
    RET(0, 2);
}
void dv8_GetBackBuffer(FnvCpu& s) { Device* d = D(s); M32(A(3)) = d->bb_surf; ++M32(d->bb_surf + 8); RET(0, 4); }
void dv8_GetRasterStatus(FnvCpu& s) { M32(A(1)) = 0; M32(A(1) + 4) = 0; RET(0, 2); }
void dv8_SetGammaRamp(FnvCpu& s) { RET(0, 3); }
void dv8_GetGammaRamp(FnvCpu& s)
{
    uint16_t* r = (uint16_t*)(void*)gbuf(A(1));
    for (int c = 0; c < 3; ++c)
        for (int i = 0; i < 256; ++i) r[c * 256 + i] = (uint16_t)(i * 257);
    RET(0, 2);
}
void dv8_CreateTexture(FnvCpu& s)
{
    Device* d = D(s);
    M32(A(7)) = new_texture_obj(d, 0, A(1), A(2), 1, A(3), A(4), A(5), A(6));
    static uint64_t seen[4];                                                         // each format once in the log
    uint32_t f = A(5);
    if (f < 256 && !(seen[f >> 6] >> (f & 63) & 1)) { seen[f >> 6] |= 1ull << (f & 63); log8("[d3d8] CreateTexture format %u (%ux%u, usage %x, pool %u)", f, A(1), A(2), A(4), A(6)); }
    else if (f >= 256) { static int n; if (n++ < 10) log8("[d3d8] CreateTexture format %08x (%ux%u)", f, A(1), A(2)); }
    RET(0, 8);
}
void dv8_CreateVolumeTexture(FnvCpu& s) { M32(A(8)) = new_texture_obj(D(s), 2, A(1), A(2), A(3), A(4), A(5), A(6), A(7)); RET(0, 9); }
void dv8_CreateCubeTexture(FnvCpu& s) { M32(A(6)) = new_texture_obj(D(s), 1, A(1), A(1), 1, A(2), A(3), A(4), A(5)); RET(0, 7); }
void dv8_CreateVertexBuffer(FnvCpu& s) { M32(A(5)) = new_buffer(D(s), A(1), 0, A(2), A(3), 100, A(4)); RET(0, 6); }
void dv8_CreateIndexBuffer(FnvCpu& s)
{
    uint32_t fmt = A(3);
    M32(A(5)) = new_buffer(D(s), A(1), fmt == 102 ? 2 : 1, A(2), 0, fmt, A(4));
    RET(0, 6);
}
void dv8_CreateRenderTarget(FnvCpu& s) { M32(A(6)) = standalone_surface(D(s), 3, A(1), A(2), A(3), 1, 0); RET(0, 7); }
void dv8_CreateDepthStencilSurface(FnvCpu& s) { M32(A(5)) = standalone_surface(D(s), 4, A(1), A(2), A(3), 2, 0); RET(0, 6); }
void dv8_CreateImageSurface(FnvCpu& s) { M32(A(4)) = standalone_surface(D(s), 0, A(1), A(2), A(3), 0, 2); RET(0, 5); }
// CopyRects(src, rects, count, dst, points): system-memory copy of the rectangles, then the changed area is uploaded
void dv8_CopyRects(FnvCpu& s)
{
    Surf* a = (Surf*)com_host(A(1));
    Surf* b = (Surf*)com_host(A(4));
    if (!a || !b) RET(D3DERR_INVALIDCALL, 6);
    Tex* ta = a->tex; Tex* tb = b->tex;
    { static int n; if (n++ < 20) log8("[d3d8] CopyRects %u rects: kind %u pool %u %ux%u fmt %u -> kind %u pool %u fmt %u", A(3), ta->kind, ta->pool, ta->lw(a->level), ta->lh(a->level), ta->fmt, tb->kind, tb->pool, tb->fmt); }
    uint32_t ma = level_mem(ta, a->face, a->level), mb = level_mem(tb, b->face, b->level);
    Level& La = ta->lv[a->face * ta->levels + a->level];
    Level& Lb = tb->lv[b->face * tb->levels + b->level];
    uint32_t n = A(3) ? A(3) : 1, rects = A(2), pts = A(5);
    uint32_t bb;
    bool block = is_block(ta->fmt, &bb);
    uint32_t bpp = block ? bb : bytes_per_pixel(ta->fmt), unit = block ? 4 : 1;
    for (uint32_t i = 0; i < n; ++i)
    {
        uint32_t x0 = 0, y0 = 0, x1 = ta->lw(a->level), y1 = ta->lh(a->level);
        if (rects) { x0 = M32(rects + 16 * i); y0 = M32(rects + 16 * i + 4); x1 = M32(rects + 16 * i + 8); y1 = M32(rects + 16 * i + 12); }
        uint32_t dx = x0, dy = y0;
        if (pts) { dx = M32(pts + 8 * i); dy = M32(pts + 8 * i + 4); }
        uint32_t w = x1 - x0, h = y1 - y0;
        if (dx + w > tb->lw(b->level)) w = tb->lw(b->level) - dx;
        if (dy + h > tb->lh(b->level)) h = tb->lh(b->level) - dy;
        for (uint32_t r = 0; r < h / unit + (h % unit ? 1 : 0); ++r)
            memmove((void*)FNV_P(mb + (dy / unit + r) * Lb.pitch + dx / unit * bpp),
                    (const void*)FNV_P(ma + (y0 / unit + r) * La.pitch + x0 / unit * bpp), (w + unit - 1) / unit * bpp);
        if (tb->kind != 4 && tb->pool != 2) upload_level(tb, b->face, b->level, dx, dy, w, h);
    }
    RET(0, 6);
}
void dv8_UpdateTexture(FnvCpu& s) { dv_UpdateTexture(s); }
void dv8_GetFrontBuffer(FnvCpu& s) { RET(0, 2); }
void dv8_SetRenderTarget(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t rt = A(1), ds = A(2);
    if (rt)
    {
        ++M32(rt + 8);
        if (d->rt[0]) release(d->rt[0]);
        d->rt[0] = rt;
        uint32_t f, l, id = tex_id_of_surface(rt, &f, &l);
        emit(OP_SET_TARGET, {0, id, f, l});
        Surf* sf = (Surf*)com_host(rt);
        d->viewport[0] = 0; d->viewport[1] = 0; d->viewport[2] = sf->tex->lw(sf->level); d->viewport[3] = sf->tex->lh(sf->level);
        d->viewport[4] = fbits(0.f); d->viewport[5] = fbits(1.f);
        emit(OP_VIEWPORT, {d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->viewport[4], d->viewport[5]});
    }
    if (ds) ++M32(ds + 8);
    if (d->ds) release(d->ds);
    d->ds = ds;
    uint32_t f, l;
    emit(OP_SET_DEPTH, {tex_id_of_surface(ds, &f, &l)});
    RET(0, 3);
}
void dv8_GetRenderTarget(FnvCpu& s)
{
    Device* d = D(s);
    M32(A(1)) = d->rt[0];
    if (d->rt[0]) ++M32(d->rt[0] + 8);
    RET(0, 2);
}
void dv8_SetRenderState(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t st = A(1), v = A(2);
    if (g_rec8) g_rec8->rs.push_back({st, v});
    if (st == 47)
    {                                          // D3DRS_ZBIAS (0..16) -> D3DRS_DEPTHBIAS (a float, negative = nearer)
        d->rs[47] = v;
        set_rs(d, 195, fbits(-(float)v * 0.000005f));
        RET(0, 3);
    }
    set_rs(d, st, v);
    RET(0, 3);
}
void dv8_GetRenderState(FnvCpu& s) { Device* d = D(s); M32(A(2)) = A(1) < 256 ? d->rs[A(1)] : 0; RET(0, 3); }
void dv8_SetTransform(FnvCpu& s)
{
    if (g_rec8) g_rec8->xf.push_back({A(1), std::vector<uint8_t>((uint8_t*)gbuf(A(2)), (uint8_t*)gbuf(A(2)) + 64)});
    static const bool log_proj = getenv("MWR_LOG_PROJ") != nullptr;   // test: the projection's x/y scale (aspect, FOV)
    if (log_proj && A(1) == 3)
    {
        static float last[3];
        static int n;
        const float* m = (const float*)gbuf(A(2));
        if ((m[0] != last[0] || m[5] != last[5] || m[10] != last[2]) && n++ < 200)
        {
            char b[200];
            const float zn = m[10] != 0 ? -m[14] / m[10] : 0, zf = m[10] != 1 ? m[10] * zn / (m[10] - 1) : 0;
            snprintf(b, sizeof b, "[d3d8] projection m11 %.4f m22 %.4f (x/y %.4f) m33 %.4f m43 %.4f near %.3f far %.1f\n",
                     m[0], m[5], m[0] / m[5], m[10], m[14], zn, zf);
            fnv_host_log(b);
            last[0] = m[0]; last[5] = m[5]; last[2] = m[10];
        }
    }
    dv_SetTransform(s);
}
void dv8_SetTexture(FnvCpu& s)
{
    if (g_rec8) g_rec8->tex.push_back({A(1), A(2)});
    dv_SetTexture(s);
}
void dv8_SetTextureStageState(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t st = A(1), t = A(2), v = A(3);
    if (g_rec8) g_rec8->tss.push_back({st, t, v});
    if (st < 8 && t < 33) d->tss[st][t] = v;
    if (uint32_t ss = tss_to_ss(t)) set_ss(d, st, ss, v);
    RET(0, 4);
}
void dv8_GetTextureStageState(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t st = A(1), t = A(2);
    M32(A(3)) = st < 8 && t < 33 ? d->tss[st][t] : 0;
    RET(0, 4);
}
void dv8_GetInfo(FnvCpu& s) { RET(1, 4); }     // S_FALSE: no information

// state blocks
void apply_block(FnvCpu& s, Device* d, Block8* b);
void dv8_BeginStateBlock(FnvCpu& s) { g_rec8 = new Block8; RET(0, 1); }
void dv8_EndStateBlock(FnvCpu& s)
{
    uint32_t tok = g_next_block8++;
    g_blocks8[tok] = g_rec8 ? g_rec8 : new Block8;
    g_rec8 = nullptr;
    M32(A(1)) = tok;
    RET(0, 2);
}
void capture_all(Device* d, Block8* b)
{
    b->rs.clear(); b->tss.clear(); b->tex.clear(); b->xf.clear();
    for (uint32_t i = 0; i < 256; ++i) b->rs.push_back({i, d->rs[i]});
    for (uint32_t st = 0; st < 8; ++st)
        for (uint32_t t = 1; t < 29; ++t) b->tss.push_back({st, t, d->tss[st][t]});
    for (uint32_t st = 0; st < 8; ++st) b->tex.push_back({st, d->tex[st]});
    for (auto& x : d->transforms) b->xf.push_back({x.first, x.second});
    b->has_vs = b->has_ps = true;
    b->vs = g_vs_handle; b->ps = g_ps_handle;
}
void dv8_CreateStateBlock(FnvCpu& s)
{
    uint32_t tok = g_next_block8++;
    Block8* b = new Block8;
    capture_all(D(s), b);
    g_blocks8[tok] = b;
    M32(A(2)) = tok;
    RET(0, 3);
}
void dv8_CaptureStateBlock(FnvCpu& s)
{
    auto it = g_blocks8.find(A(1));
    if (it == g_blocks8.end()) RET(D3DERR_INVALIDCALL, 2);
    Device* d = D(s);
    Block8* b = it->second;
    // a recorded block captures the current values of the states it holds
    for (auto& r : b->rs) r.second = r.first < 256 ? d->rs[r.first] : 0;
    for (auto& t : b->tss) t[2] = t[0] < 8 && t[1] < 33 ? d->tss[t[0]][t[1]] : 0;
    for (auto& t : b->tex) t.second = t.first < 20 ? d->tex[t.first] : 0;
    for (auto& x : b->xf) { auto f = d->transforms.find(x.first); if (f != d->transforms.end()) x.second = f->second; }
    if (b->has_vs) b->vs = g_vs_handle;
    if (b->has_ps) b->ps = g_ps_handle;
    RET(0, 2);
}
void dv8_DeleteStateBlock(FnvCpu& s) { auto it = g_blocks8.find(A(1)); if (it != g_blocks8.end()) { delete it->second; g_blocks8.erase(it); } RET(0, 2); }

void dv8_DrawIndexedPrimitive(FnvCpu& s);
void dv8_SetVertexShader(FnvCpu& s);
void dv8_SetPixelShader(FnvCpu& s);

// ---- vertex shaders ----------------------------------------------------------------------------------------------------
// D3D8 declaration register (D3DVSDE_*) -> FVF-style semantic for fixed function: usage, index
void vsde_semantic(uint32_t reg, uint32_t* usage, uint32_t* index)
{
    static const uint8_t u[17] = {0, 1, 2, 3, 4, 10, 10, 5, 5, 5, 5, 5, 5, 5, 5, 0, 3};
    static const uint8_t i[17] = {0, 0, 0, 0, 0, 0, 1, 0, 1, 2, 3, 4, 5, 6, 7, 1, 1};
    *usage = reg < 17 ? u[reg] : 5;
    *index = reg < 17 ? i[reg] : reg;
}
uint32_t decl_from_tokens(Device* dev, Vs8* v, const uint32_t* tok, bool fixed)
{
    struct E9 { uint16_t stream, offset; uint8_t type, method, usage, index; };
    std::vector<E9> el;
    uint32_t stream = 0, off = 0;
    size_t n = 0;
    while (n < 4096)
    {
        uint32_t t = tok[n++];
        if (t == 0xFFFFFFFFu) break;
        uint32_t type = t >> 29;
        if (type == 1) { stream = t & 0xf; off = 0; }                              // STREAM
        else if (type == 2)
        {                                                                          // STREAMDATA
            if (t & 0x10000000u) { off += ((t >> 16) & 0xf) * 4; continue; }       // SKIP
            uint32_t dt = (t >> 16) & 0xf, reg = t & 0x1f;
            static const uint8_t sz[8] = {4, 8, 12, 16, 4, 4, 4, 8};
            uint32_t usage = 5, index = reg;
            if (fixed) vsde_semantic(reg, &usage, &index);
            el.push_back({(uint16_t)stream, (uint16_t)off, (uint8_t)dt, 0, (uint8_t)usage, (uint8_t)index});
            v->ff_regs |= 1u << reg;
            off += dt < 8 ? sz[dt] : 4;
        }
        else if (type == 4)
        {                                                                          // CONSTMEM: count vec4s follow
            uint32_t cnt = (t >> 25) & 0xf, addr = t & 0x7f;
            std::vector<float> f(cnt * 4);
            memcpy(f.data(), &tok[n], cnt * 16);
            n += cnt * 4;
            v->consts.push_back({addr, f});
        }
        else if (type == 5) n += (t >> 24) & 0x1f;                                 // EXT: skip its data
        else if (type == 3) {}                                                     // tessellator: not used
    }
    v->decl_tokens.assign(tok, tok + n);
    uint32_t id = g_next_id.fetch_add(1);
    std::vector<uint8_t> data(el.size() * 8);
    for (size_t i = 0; i < el.size(); ++i)
    {
        uint8_t* p = &data[i * 8];
        memcpy(p, &el[i].stream, 2); memcpy(p + 2, &el[i].offset, 2);
        p[4] = el[i].type; p[5] = 0; p[6] = el[i].usage; p[7] = el[i].index;
    }
    emit(OP_CREATE_DECL, {id, (uint32_t)el.size()}, data.data(), (uint32_t)data.size());
    (void)dev;
    return id;
}
// vs.1.1 function from D3D8: the D3D9 vs_1_1 equivalent needs a dcl for each input register (here TEXCOORD r)
std::vector<uint32_t> vs11_with_dcl(const uint32_t* f, uint32_t regs, bool* writes_fog = nullptr)
{
    std::vector<uint32_t> out;
    out.push_back(f[0]);
    for (uint32_t r = 0; r < 16; ++r)
        if (regs & (1u << r))
        {
            out.push_back(0x0000001Fu);
            out.push_back(0x80000000u | 5u | (r << 16));                            // usage TEXCOORD, index r
            out.push_back(0x900F0000u | r);                                         // v#.xyzw
        }
    // the instructions, with the matrix macros (m4x4, m4x3, m3x4, m3x3, m3x2) expanded into dp4/dp3 per row: vkd3d's
    // SM1 reader does not take them (World Racing's car and track shaders use m4x4). vs_1_1 tokens: an opcode token
    // (bit 31 clear), then its parameters (bit 31 set); def's 4 floats are raw; comments carry their length.
    size_t i = 1;
    while (i < (1u << 16) && f[i] != 0x0000FFFFu)
    {
        uint32_t op = f[i] & 0xFFFFu;
        if (op == 0xFFFEu)
        {
            uint32_t len = (f[i] >> 16) & 0x7FFFu;
            out.insert(out.end(), f + i, f + i + 1 + len);
            i += 1 + len;
            continue;
        }
        size_t np = 0;
        if (op == 0x51u) np = 5;                                                     // def
        else
            while (f[i + 1 + np] & 0x80000000u) ++np;
        if (writes_fog && op != 0x51u && np && (f[i + 1] & 0x700007FFu) == 0x40000001u) *writes_fog = true;   // dst oFog
        int rows = 0, dp = 0;
        switch (op)
        {
        case 20: rows = 4; dp = 9; break;                                            // m4x4 -> 4 x dp4
        case 21: rows = 3; dp = 9; break;                                            // m4x3
        case 22: rows = 4; dp = 8; break;                                            // m3x4 -> dp3
        case 23: rows = 3; dp = 8; break;                                            // m3x3
        case 24: rows = 2; dp = 8; break;                                            // m3x2
        default: break;
        }
        if (op == 0x4Eu && np == 2)
        {
            // expp (2^x in partial precision: x = 2^floor(s), y = frac(s), z = 2^s, w = 1): vkd3d's SM1 reader does
            // not take it either (World Racing: "expp r.y" / "expp r.yw" for a fraction; the shader failed, its
            // draws were skipped, e.g. on the Alps track). Per written component: y -> frc, w -> sge s, s (1.0),
            // x and z -> exp (2^s). The component the source reads is written last (dst and src may be one register).
            uint32_t dst = f[i + 1], src = f[i + 2], mask = (dst >> 16) & 0xFu, sc = (src >> 16) & 3u;
            uint32_t order[4], k = 0;
            for (uint32_t c = 0; c < 4; ++c) if (c != sc) order[k++] = c;
            order[3] = sc;
            for (uint32_t c : order)
            {
                if (!(mask & (1u << c))) continue;
                uint32_t dc = (dst & ~0x000F0000u) | (1u << (16 + c));
                if (c == 1) out.insert(out.end(), {0x13u, dc, src});                    // frc
                else if (c == 3) out.insert(out.end(), {0x0Du, dc, src, src});          // sge -> 1.0
                else out.insert(out.end(), {0x0Eu, dc, src});                           // exp
            }
        }
        else if (rows && np == 3)
        {
            uint32_t dst = f[i + 1], s0 = f[i + 2], s1 = f[i + 3], mask = (dst >> 16) & 0xFu;
            for (int k = 0; k < rows; ++k)
            {
                if (!(mask & (1u << k))) continue;
                out.push_back((f[i] & ~0xFFFFu) | (uint32_t)dp);
                out.push_back((dst & ~0x000F0000u) | (1u << (16 + k)));
                out.push_back(s0);
                out.push_back((s1 & ~0x7FFu) | ((s1 + (uint32_t)k) & 0x7FFu));
            }
        }
        else
            out.insert(out.end(), f + i, f + i + 1 + np);
        i += 1 + np;
    }
    out.push_back(0x0000FFFFu);
    return out;
}
void dv8_CreateVertexShader(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t decl = A(1), func = A(2);
    Vs8* v = new Vs8;
    v->handle = g_next_vs8;
    g_next_vs8 += 2;
    v->decl_id = decl_from_tokens(d, v, (const uint32_t*)gbuf(decl), func == 0);
    if (func)
    {
        size_t n = 1;
        const uint32_t* f = (const uint32_t*)gbuf(func);
        while (n < (1u << 16) && f[n - 1] != 0x0000FFFFu) ++n;
        v->func_tokens.assign(f, f + n);
        std::vector<uint32_t> t = vs11_with_dcl(f, v->ff_regs, &v->writes_fog);
        if (const char* dir = getenv("MWR_DUMP_VS"))                                // test host: the shaders as files
        {
            char path[300];
            snprintf(path, sizeof path, "%s/vs_%08x.bin", dir, v->handle);
            if (FILE* df = fopen(path, "wb")) { fwrite(t.data(), 4, t.size(), df); fclose(df); }
        }
        uint32_t tmp = gmalloc((uint32_t)t.size() * 4);
        memcpy((void*)FNV_P(tmp), t.data(), t.size() * 4);
        v->shader_obj = new_shader(d, 0, tmp);
        gfree(tmp);
    }
    g_vs8[v->handle] = v;
    M32(A(3)) = v->handle;
    static int logged;
    if (logged++ < 40) log8("[d3d8] CreateVertexShader %08x: %s, %u registers, %zu constant blocks", v->handle,
                             func ? "vs.1.1" : "fixed function", (unsigned)__builtin_popcount(v->ff_regs), v->consts.size());
    RET(0, 5);
}
void dv8_GetVertexShader(FnvCpu& s) { M32(A(1)) = g_vs_handle; RET(0, 2); }
void dv8_DeleteVertexShader(FnvCpu& s) { RET(0, 2); }
void dv8_SetVertexShaderConstant(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t start = A(1), count = A(3);
    if (start >= 96) RET(0, 4);
    if (start + count > 96) count = 96 - start;
    memcpy(g_vsc8 + start * 4, gbuf(A(2)), count * 16);
    float* arr = d->vsf;
    memcpy(arr + start * 4, gbuf(A(2)), count * 16);
    emit(OP_SHADER_CONST, {0, start, count}, gbuf(A(2)), count * 16);
    static const char* lv = getenv("MWR_LOG_VSC");                                  // test host: "<from frame>"
    static int lvn;
    if (lv && d->frame >= (uint32_t)atoi(lv) && lvn < 60 && count >= 4)
    {
        // rows of the transposed world-view-projection: |row0.xyz| / |row1.xyz| is the projection's x/y scale
        const float* v = (const float*)gbuf(A(2));
        double lx = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), ly = sqrt(v[4] * v[4] + v[5] * v[5] + v[6] * v[6]);
        double lw = sqrt(v[12] * v[12] + v[13] * v[13] + v[14] * v[14]);
        // z row = A * w row + (0, 0, 0, B): near = -B / A, far = B / (1 - A) (in units of the w row)
        double lz = sqrt(v[8] * v[8] + v[9] * v[9] + v[10] * v[10]), A_ = lz / lw, B_ = v[11] - A_ * v[15];
        log8("[d3d8] vs c%u+: x scale %.4f, y scale %.4f, x/y %.4f (w row %.4f) -> vertical FOV %.1f deg, near %.2f far %.1f",
             start, lx / lw, ly / lw, lx / ly, lw, 2 * atan(lw / ly) * 57.29578, -B_ / A_ / lw, B_ / (1 - A_) / lw);
        ++lvn;
    }
    RET(0, 4);
}
void dv8_GetVertexShaderConstant(FnvCpu& s)
{
    uint32_t start = A(1), count = A(3);
    if (start + count <= 96) memcpy(gbuf(A(2)), g_vsc8 + start * 4, count * 16);
    RET(0, 4);
}
void dv8_GetVertexShaderDeclaration(FnvCpu& s)
{
    auto it = g_vs8.find(A(1));
    if (it == g_vs8.end()) RET(D3DERR_INVALIDCALL, 4);
    uint32_t bytes = (uint32_t)it->second->decl_tokens.size() * 4;
    if (A(2) && M32(A(3)) >= bytes) memcpy(gbuf(A(2)), it->second->decl_tokens.data(), bytes);
    M32(A(3)) = bytes;
    RET(0, 4);
}
void dv8_GetVertexShaderFunction(FnvCpu& s)
{
    auto it = g_vs8.find(A(1));
    if (it == g_vs8.end()) RET(D3DERR_INVALIDCALL, 4);
    uint32_t bytes = (uint32_t)it->second->func_tokens.size() * 4;
    if (A(2) && M32(A(3)) >= bytes) memcpy(gbuf(A(2)), it->second->func_tokens.data(), bytes);
    M32(A(3)) = bytes;
    RET(0, 4);
}
void dv8_SetStreamSource(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t i = A(1);
    if (i >= 16) RET(D3DERR_INVALIDCALL, 4);
    if (A(2)) ++M32(A(2) + 8);
    if (g_stream_obj8[i]) release(g_stream_obj8[i]);
    g_stream_obj8[i] = A(2); g_stream_stride8[i] = A(3);
    d->stream[i] = A(2); d->stream_off[i] = 0; d->stream_stride[i] = A(3);
    uint32_t id = A(2) ? ((Buf*)com_host(A(2)))->id : 0;
    if (id != d->sent_stream[i][0] || 0 != d->sent_stream[i][1] || A(3) != d->sent_stream[i][2])
    {
        emit(OP_SET_STREAM, {i, id, 0, A(3)});
        d->sent_stream[i][0] = id; d->sent_stream[i][1] = 0; d->sent_stream[i][2] = A(3);
    }
    RET(0, 4);
}
void dv8_GetStreamSource(FnvCpu& s)
{
    uint32_t i = A(1) < 16 ? A(1) : 0;
    M32(A(2)) = g_stream_obj8[i]; if (g_stream_obj8[i]) ++M32(g_stream_obj8[i] + 8);
    M32(A(3)) = g_stream_stride8[i];
    RET(0, 4);
}
void dv8_SetIndices(FnvCpu& s)
{
    Device* d = D(s);
    if (A(1)) ++M32(A(1) + 8);
    if (d->ib) release(d->ib);
    d->ib = A(1);
    g_base_vertex = A(2);
    emit(OP_SET_INDICES, {A(1) ? ((Buf*)com_host(A(1)))->id : 0});
    RET(0, 3);
}
void dv8_GetIndices(FnvCpu& s) { Device* d = D(s); M32(A(1)) = d->ib; if (d->ib) ++M32(d->ib + 8); M32(A(2)) = g_base_vertex; RET(0, 3); }

// ---- pixel shaders ---------------------------------------------------------------------------------------------------------
void dv8_CreatePixelShader(FnvCpu& s)
{
    Device* d = D(s);
    Ps8* p = new Ps8;
    p->handle = g_next_ps8++;
    const uint32_t* f = (const uint32_t*)gbuf(A(1));
    size_t n = 1;
    while (n < (1u << 16) && f[n - 1] != 0x0000FFFFu) ++n;
    p->tokens.assign(f, f + n);
    p->shader_obj = new_shader(d, 1, A(1));
    g_ps8[p->handle] = p;
    if (const char* dir = getenv("MWR_DUMP_VS"))                                    // test host: the shaders as files
    {
        char path[300];
        snprintf(path, sizeof path, "%s/ps_%08x.bin", dir, p->handle);
        if (FILE* df = fopen(path, "wb")) { fwrite(f, 4, n, df); fclose(df); }
    }
    M32(A(2)) = p->handle;
    static int logged;
    if (logged++ < 40) log8("[d3d8] CreatePixelShader %u: version %08x, %zu tokens", p->handle, f[0], n);
    RET(0, 3);
}
void dv8_GetPixelShader(FnvCpu& s) { M32(A(1)) = g_ps_handle; RET(0, 2); }
void dv8_DeletePixelShader(FnvCpu& s) { RET(0, 2); }
void dv8_SetPixelShaderConstant(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t start = A(1), count = A(3);
    if (start >= 8) RET(0, 4);
    if (start + count > 8) count = 8 - start;
    memcpy(g_psc8 + start * 4, gbuf(A(2)), count * 16);
    memcpy(d->psf + start * 4, gbuf(A(2)), count * 16);
    emit(OP_SHADER_CONST, {1, start, count}, gbuf(A(2)), count * 16);
    static const char* lp = getenv("MWR_LOG_PSC");                                  // test host: "<from frame>"
    static int lpn;
    if (lp && d->frame >= (uint32_t)atoi(lp) && lpn++ < 60)
    {
        const float* v = (const float*)gbuf(A(2));
        for (uint32_t i = 0; i < count; ++i)
            log8("[d3d8] ps c%u = %.3f %.3f %.3f %.3f (ps %u)", start + i, v[4 * i], v[4 * i + 1], v[4 * i + 2], v[4 * i + 3], g_ps_handle);
    }
    RET(0, 4);
}
void dv8_GetPixelShaderConstant(FnvCpu& s)
{
    uint32_t start = A(1), count = A(3);
    if (start + count <= 8) memcpy(gbuf(A(2)), g_psc8 + start * 4, count * 16);
    RET(0, 4);
}
void dv8_GetPixelShaderFunction(FnvCpu& s)
{
    auto it = g_ps8.find(A(1));
    if (it == g_ps8.end()) RET(D3DERR_INVALIDCALL, 4);
    uint32_t bytes = (uint32_t)it->second->tokens.size() * 4;
    if (A(2) && M32(A(3)) >= bytes) memcpy(gbuf(A(2)), it->second->tokens.data(), bytes);
    M32(A(3)) = bytes;
    RET(0, 4);
}
} // namespace

#include "pal_ffp.inc"

namespace {
// ---- draws: shaders for the current state, then the D3D9 draw ------------------------------------------------------------
// The renderer always gets a vertex and a pixel shader: the game's, or generated ones for fixed function (pal_ffp.inc).
void apply_shaders(Device* d)
{
    Vs8* v = nullptr;
    if (g_vs_handle & 1) { auto it = g_vs8.find(g_vs_handle); if (it != g_vs8.end()) v = it->second; }
    Ps8* p = nullptr;
    if (g_ps_handle) { auto it = g_ps8.find(g_ps_handle); if (it != g_ps8.end()) p = it->second; }
    uint32_t vs_id, ps_id;
    if (v && v->shader_obj) vs_id = ((Shader*)com_host(v->shader_obj))->id;
    else vs_id = ffp_vertex_shader(d, v ? 0 : g_vs_handle, v);
    if (p) ps_id = ((Shader*)com_host(p->shader_obj))->id;
    else ps_id = ffp_pixel_shader(d, !(v && v->shader_obj) ? 0 : v->writes_fog ? 2 : 1);
    if (vs_id != d->sent_vs) { emit(OP_SET_SHADER, {0, vs_id}); d->sent_vs = vs_id; }
    if (ps_id != d->sent_ps) { emit(OP_SET_SHADER, {1, ps_id}); d->sent_ps = ps_id; }
}
// HUD scale (MWR_HUD_SCALE, Switch: mwr_settings.ini hud_scale): World Racing draws its race HUD with screen-space
// vertices (FVF XYZRHW, pixels) of a fixed size in pixels: at 1080p they cover 2/3 of what they cover at 720p. The
// factor is relative to 1080p (the Switch default): the HUD covers the same part of the screen at either resolution. Each such draw grows by the factor toward the screen corner or
// edge nearest to it (its bounding box's centre in the left/middle/right and top/middle/bottom thirds), so the pieces
// of one display (speedometer dial, needle, digits) keep together. Draws covering more than half the screen (fades,
// full-screen overlays) stay as they are. The menus draw with transformed vertices and are not touched.
float hud_scale()
{
    static const float s = [] {
        const char* e = getenv("MWR_HUD_SCALE");
        float v = e ? (float)atof(e) : 1.0f;
        return v >= 0.5f && v <= 4.0f ? v : 1.0f;
    }();
    return s;
}
// the HUD's vertex format: XYZRHW, diffuse, specular, one texture. The sun and its glow are XYZRHW too (two textures,
// at the far plane: z 1, rhw ~0.0002) and must stay where the game puts them (hud_transform also wants z 0).
bool rhw_draw() { return g_vs_handle == 0x1c4; }
// when the race HUD was last drawn (pal_input: + opens the pause menu only in a race)
std::atomic<int64_t> g_hud_ms{-100000};
void note_hud(Device* d)
{
    if (rhw_draw() && d->rt[0] == d->bb_surf)
        g_hud_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
// scales the positions (the first two floats of each vertex) of n vertices in place. Only draws to the back buffer.
// A draw clipped by a smaller viewport (the track map) is placed by that viewport, which is scaled along for the draw
// (hud_end puts the game's viewport back). Called before apply_shaders: the XYZRHW constants come from d->viewport.
bool g_hud_vp = false;
uint32_t g_hud_saved_vp[6];
void hud_transform(Device* d, uint8_t* v, uint32_t n, uint32_t stride)
{
    float W = (float)d->bb_w, H = (float)d->bb_h;
    float s = hud_scale() * H / 1080.0f;
    if (s <= 1.01f || !n || stride < 8 || d->rt[0] != d->bb_surf || g_hud_vp) return;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (uint32_t i = 0; i < n; ++i)
    {
        float x, y;
        memcpy(&x, v + i * stride, 4); memcpy(&y, v + i * stride + 4, 4);
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    static const bool lg = getenv("MWR_LOG_HUD") != nullptr;
    if (lg)
    {
        float z, w;
        memcpy(&z, v + 8, 4); memcpy(&w, v + 12, 4);
        fprintf(stderr, "[hud] n %u box %.0f,%.0f-%.0f,%.0f vp %u,%u %ux%u z %g rhw %g tex %x fvf %x zen %u ab %u src %u dst %u\n", n, x0, y0,
                x1, y1, d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], z, w, d->tex[0], g_vs_handle, d->rs[7],
                d->rs[27], d->rs[19], d->rs[20]);
    }
    {
        float z;
        memcpy(&z, v + 8, 4);
        if (z != 0.0f) return;              // not a HUD draw (sky, sun)
    }
    bool part = d->viewport[0] || d->viewport[1] || d->viewport[2] < d->bb_w || d->viewport[3] < d->bb_h;
    if (part)
    {
        x0 = (float)d->viewport[0]; y0 = (float)d->viewport[1];
        x1 = x0 + d->viewport[2]; y1 = y0 + d->viewport[3];
    }
    if (x1 - x0 > W * 0.5f || y1 - y0 > H * 0.5f) return;
    float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    float ax = cx < W / 3 ? 0 : cx > W * 2 / 3 ? W : W / 2, ay = cy < H / 3 ? 0 : cy > H * 2 / 3 ? H : H / 2;
    for (uint32_t i = 0; i < n; ++i)
    {
        float x, y;
        memcpy(&x, v + i * stride, 4); memcpy(&y, v + i * stride + 4, 4);
        x = ax + (x - ax) * s; y = ay + (y - ay) * s;
        memcpy(v + i * stride, &x, 4); memcpy(v + i * stride + 4, &y, 4);
    }
    if (part)
    {
        float vx0 = ax + (x0 - ax) * s, vy0 = ay + (y0 - ay) * s, vx1 = ax + (x1 - ax) * s, vy1 = ay + (y1 - ay) * s;
        if (vx0 < 0) vx0 = 0;
        if (vy0 < 0) vy0 = 0;
        if (vx1 > W) vx1 = W;
        if (vy1 > H) vy1 = H;
        memcpy(g_hud_saved_vp, d->viewport, sizeof g_hud_saved_vp);
        d->viewport[0] = (uint32_t)vx0; d->viewport[1] = (uint32_t)vy0;
        d->viewport[2] = (uint32_t)(vx1 - vx0); d->viewport[3] = (uint32_t)(vy1 - vy0);
        emit(OP_VIEWPORT, {d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->viewport[4], d->viewport[5]});
        g_hud_vp = true;
    }
}
void hud_end(Device* d)
{
    if (!g_hud_vp) return;
    g_hud_vp = false;
    memcpy(d->viewport, g_hud_saved_vp, sizeof g_hud_saved_vp);
    emit(OP_VIEWPORT, {d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->viewport[4], d->viewport[5]});
}

bool any_lazy_stream()
{
    for (int i = 0; i < 16; ++i)
        if (g_stream_obj8[i])
            if (Buf* b = (Buf*)com_host(g_stream_obj8[i]); b && b->lazy) return true;
    return false;
}
// the vertices [first, first + count) of every bound lazy vertex buffer (pal_d3d9.cpp Buf::lazy) go to the renderer
// before the draw that reads them (NOOVERWRITE: the game does not change data a pending draw uses); screen-space
// HUD vertices scaled on the way (hud_transform)
void send_lazy_vertices(Device* d, uint32_t first, uint32_t count)
{
    for (int i = 0; i < 16; ++i)
    {
        if (!g_stream_obj8[i]) continue;
        Buf* b = (Buf*)com_host(g_stream_obj8[i]);
        if (!b || !b->lazy) continue;
        uint64_t stride = g_stream_stride8[i] ? g_stream_stride8[i] : 1, lo = first * stride, hi = (uint64_t)(first + count) * stride;
        if (lo >= b->size) continue;
        if (hi > b->size) hi = b->size;
        const uint8_t* src = (const uint8_t*)FNV_P(b->mem + (uint32_t)lo);
        if (i == 0 && rhw_draw() && hud_scale() != 1.0f)
        {
            static std::vector<uint8_t> tmp;
            tmp.assign(src, src + (hi - lo));
            hud_transform(d, tmp.data(), (uint32_t)((hi - lo) / stride), (uint32_t)stride);
            emit(OP_UPLOAD_BUFFER_FLAGS, {b->id, (uint32_t)lo, (uint32_t)(hi - lo), 0x1000u}, tmp.data(), (uint32_t)(hi - lo));
            continue;
        }
        emit(OP_UPLOAD_BUFFER_FLAGS, {b->id, (uint32_t)lo, (uint32_t)(hi - lo), 0x1000u}, src, (uint32_t)(hi - lo));
    }
}
void dv8_DrawPrimitive(FnvCpu& s)
{
    note_hud(D(s));
    send_lazy_vertices(D(s), A(2), prim_vertices(A(1), A(3)));
    apply_shaders(D(s));
    emit(OP_DRAW, {A(1), A(2), A(3)});
    hud_end(D(s));
    RET(0, 4);
}
void dv8_DrawIndexedPrimitive(FnvCpu& s)
{
    {
        // the vertex range from the indices themselves: the game's MinIndex/NumVertices need not cover them
        Device* d = D(s);
        uint32_t lo = A(2), hi = A(2) + A(3);
        if (d->ib && any_lazy_stream())
        {
            Buf* ib = (Buf*)com_host(d->ib);
            uint32_t isz = ib->fmt == 102 ? 4 : 2, n = prim_vertices(A(1), A(5)), first = A(4);
            if (ib->mem && (uint64_t)(first + n) * isz <= ib->size)
            {
                uint32_t mn = 0xffffffffu, mx = 0;
                const uint8_t* p = (const uint8_t*)FNV_P(ib->mem) + (size_t)first * isz;
                for (uint32_t i = 0; i < n; ++i)
                {
                    uint32_t x = isz == 4 ? ((const uint32_t*)p)[i] : ((const uint16_t*)p)[i];
                    if (x < mn) mn = x;
                    if (x > mx) mx = x;
                }
                if (n)
                {
                    static const bool lg = getenv("MWR_LOG_HUD") != nullptr;
                    if (lg && (mn < lo || mx >= hi)) fprintf(stderr, "[lazy] range %u-%u, indices %u-%u\n", lo, hi, mn, mx + 1);
                    if (mn < lo) lo = mn;
                    if (mx + 1 > hi) hi = mx + 1;
                }
            }
        }
        send_lazy_vertices(d, g_base_vertex + lo, hi - lo);
    }
    apply_shaders(D(s));
    emit(OP_DRAW_INDEXED, {A(1), g_base_vertex, A(2), A(3), A(4), A(5)});
    hud_end(D(s));
    RET(0, 6);
}
void dv8_DrawPrimitiveUP(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t type = A(1), count = A(2), data = A(3), stride = A(4);
    uint32_t bytes = prim_vertices(type, count) * stride;
    note_hud(d);
    static const bool lsun = getenv("MWR_LOG_SUN") != nullptr;
    if (lsun && g_vs_handle == 0x2c4 && type == 6 && count == 2)
    {
        const float* v = (const float*)FNV_P(data);
        const float *w = xform(d, 256), *vw = xform(d, 2), *pr = xform(d, 3);
        fprintf(stderr, "[sun] v0 %.1f %.1f %.1f v2 %.1f %.1f %.1f | world t %.1f %.1f %.1f | view r0 %.3f %.3f %.3f t %.1f %.1f %.1f | proj %.3f %.3f %.3f %.3f\n",
                v[0], v[1], v[2], v[2 * stride / 4], v[2 * stride / 4 + 1], v[2 * stride / 4 + 2], w[12], w[13], w[14], vw[0], vw[1], vw[2],
                vw[12], vw[13], vw[14], pr[0], pr[5], pr[10], pr[14]);
    }
    if (rhw_draw() && hud_scale() != 1.0f && stride)
    {
        static std::vector<uint8_t> tmp;
        tmp.assign((const uint8_t*)FNV_P(data), (const uint8_t*)FNV_P(data) + bytes);
        hud_transform(d, tmp.data(), bytes / stride, stride);
        apply_shaders(d);
        emit(OP_DRAW_UP, {type, count, stride, bytes}, tmp.data(), bytes);
        hud_end(d);
    }
    else
    {
        apply_shaders(d);
        emit(OP_DRAW_UP, {type, count, stride, bytes}, (const void*)FNV_P(data), bytes);
    }
    d->stream[0] = 0; d->stream_off[0] = 0; d->stream_stride[0] = 0;
    d->sent_stream[0][0] = 0xffffffffu;        // the renderer's stream 0 is the UP data now
    if (g_stream_obj8[0]) { release(g_stream_obj8[0]); g_stream_obj8[0] = 0; }
    RET(0, 5);
}
void dv8_DrawIndexedPrimitiveUP(FnvCpu& s)
{
    Device* d = D(s);
    apply_shaders(d);
    uint32_t type = A(1), minidx = A(2), nverts = A(3), count = A(4), idx = A(5), fmt = A(6), verts = A(7), stride = A(8);
    uint32_t isz = fmt == 102 ? 4 : 2;
    uint32_t ibytes = prim_vertices(type, count) * isz, vbytes = (minidx + nverts) * stride;
    std::vector<uint8_t> data(((ibytes + 3) & ~3u) + vbytes);
    memcpy(data.data(), (const void*)FNV_P(idx), ibytes);
    memcpy(data.data() + ((ibytes + 3) & ~3u), (const void*)FNV_P(verts), vbytes);
    emit(OP_DRAW_INDEXED_UP, {type, minidx, nverts, count, isz == 4, stride, ibytes, vbytes}, data.data(), (uint32_t)data.size());
    d->stream[0] = 0; d->sent_stream[0][0] = 0xffffffffu;
    if (g_stream_obj8[0]) { release(g_stream_obj8[0]); g_stream_obj8[0] = 0; }
    if (d->ib) { release(d->ib); d->ib = 0; }
    RET(0, 9);
}
void dv8_SetVertexShader(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t h = A(1);
    if (g_rec8) { g_rec8->has_vs = true; g_rec8->vs = h; }
    g_vs_handle = h;
    if (h & 1)
    {
        auto it = g_vs8.find(h);
        if (it == g_vs8.end()) RET(D3DERR_INVALIDCALL, 2);
        Vs8* v = it->second;
        d->fvf = 0;
        if (d->decl != v->decl_id) { emit(OP_SET_DECL, {v->decl_id}); d->decl = v->decl_id; }
        for (auto& c : v->consts)
        {                                      // the declaration's constants are loaded with the shader
            uint32_t start = c.first, cnt = (uint32_t)c.second.size() / 4;
            if (start + cnt > 96) continue;
            memcpy(g_vsc8 + start * 4, c.second.data(), cnt * 16);
            memcpy(d->vsf + start * 4, c.second.data(), cnt * 16);
            emit(OP_SHADER_CONST, {0, start, cnt}, c.second.data(), cnt * 16);
        }
    }
    else
    {
        if (d->decl || d->fvf != h) { emit(OP_SET_FVF, {h}); }
        d->decl = 0;
        d->fvf = h;
    }
    RET(0, 2);
}
void dv8_SetPixelShader(FnvCpu& s)
{
    if (g_rec8) { g_rec8->has_ps = true; g_rec8->ps = A(1); }
    g_ps_handle = A(1);
    RET(0, 2);
}

// a guest call frame for the dv* functions that take their arguments from the guest stack
void call_dv(FnvCpu& s, HostFn fn, std::initializer_list<uint32_t> args)
{
    uint32_t esp = s.esp, eax = s.eax;
    s.esp -= 4 * (uint32_t)args.size() + 4;
    uint32_t p = s.esp + 4;
    for (uint32_t a : args) { M32(p) = a; p += 4; }
    M32(s.esp) = 0;
    fn(s);
    s.esp = esp;
    s.eax = eax;
}
void apply_block(FnvCpu& s, Device* d, Block8* b)
{
    Block8* rec = g_rec8;
    g_rec8 = nullptr;
    for (auto& r : b->rs) call_dv(s, dv8_SetRenderState, {d->obj, r.first, r.second});
    for (auto& t : b->tss) call_dv(s, dv8_SetTextureStageState, {d->obj, t[0], t[1], t[2]});
    for (auto& t : b->tex) call_dv(s, dv8_SetTexture, {d->obj, t.first, t.second});
    for (auto& x : b->xf)
    {
        uint32_t m = gmalloc(64);
        memcpy((void*)FNV_P(m), x.second.data(), 64);
        call_dv(s, dv_SetTransform, {d->obj, x.first, m});
        gfree(m);
    }
    if (b->has_vs) call_dv(s, dv8_SetVertexShader, {d->obj, b->vs});
    if (b->has_ps) call_dv(s, dv8_SetPixelShader, {d->obj, b->ps});
    g_rec8 = rec;
}
void dv8_ApplyStateBlock(FnvCpu& s)
{
    auto it = g_blocks8.find(A(1));
    if (it == g_blocks8.end()) RET(D3DERR_INVALIDCALL, 2);
    apply_block(s, D(s), it->second);
    RET(0, 2);
}

ComClass* device_class8()
{
    static ComClass* c = com_class("IDirect3DDevice8", {
        {"Release", dv_Release}, {"TestCooperativeLevel", dv_TestCooperativeLevel},
        {"GetAvailableTextureMem", dv_GetAvailableTextureMem}, {"ResourceManagerDiscardBytes", dv_ok2},
        {"GetDirect3D", dv_GetDirect3D}, {"GetDeviceCaps", dv8_GetDeviceCaps}, {"GetDisplayMode", dv8_GetDisplayMode},
        {"GetCreationParameters", dv_GetCreationParameters}, {"SetCursorProperties", dv_SetCursorProperties},
        {"SetCursorPosition", dv_SetCursorPosition}, {"ShowCursor", dv_ShowCursor},
        {"CreateAdditionalSwapChain", dv_CreateAdditionalSwapChain}, {"Reset", dv8_Reset}, {"Present", dv_Present},
        {"GetBackBuffer", dv8_GetBackBuffer}, {"GetRasterStatus", dv8_GetRasterStatus},
        {"SetGammaRamp", dv8_SetGammaRamp}, {"GetGammaRamp", dv8_GetGammaRamp},
        {"CreateTexture", dv8_CreateTexture}, {"CreateVolumeTexture", dv8_CreateVolumeTexture},
        {"CreateCubeTexture", dv8_CreateCubeTexture}, {"CreateVertexBuffer", dv8_CreateVertexBuffer},
        {"CreateIndexBuffer", dv8_CreateIndexBuffer}, {"CreateRenderTarget", dv8_CreateRenderTarget},
        {"CreateDepthStencilSurface", dv8_CreateDepthStencilSurface}, {"CreateImageSurface", dv8_CreateImageSurface},
        {"CopyRects", dv8_CopyRects}, {"UpdateTexture", dv8_UpdateTexture}, {"GetFrontBuffer", dv8_GetFrontBuffer},
        {"SetRenderTarget", dv8_SetRenderTarget}, {"GetRenderTarget", dv8_GetRenderTarget},
        {"GetDepthStencilSurface", dv_GetDepthStencilSurface}, {"BeginScene", dv_ok1}, {"EndScene", dv_ok1},
        {"Clear", dv_Clear}, {"SetTransform", dv8_SetTransform}, {"GetTransform", dv_GetTransform},
        {"MultiplyTransform", dv_MultiplyTransform}, {"SetViewport", dv_SetViewport}, {"GetViewport", dv_GetViewport},
        {"SetMaterial", dv_SetMaterial}, {"GetMaterial", dv_GetMaterial}, {"SetLight", dv_SetLight},
        {"GetLight", dv_GetLight}, {"LightEnable", dv_LightEnable}, {"GetLightEnable", dv_GetLightEnable},
        {"SetClipPlane", dv_SetClipPlane}, {"GetClipPlane", dv_GetClipPlane}, {"SetRenderState", dv8_SetRenderState},
        {"GetRenderState", dv8_GetRenderState}, {"BeginStateBlock", dv8_BeginStateBlock},
        {"EndStateBlock", dv8_EndStateBlock}, {"ApplyStateBlock", dv8_ApplyStateBlock},
        {"CaptureStateBlock", dv8_CaptureStateBlock}, {"DeleteStateBlock", dv8_DeleteStateBlock},
        {"CreateStateBlock", dv8_CreateStateBlock}, {"SetClipStatus", dv_SetClipStatus},
        {"GetClipStatus", dv_GetClipStatus}, {"GetTexture", dv_GetTexture}, {"SetTexture", dv8_SetTexture},
        {"GetTextureStageState", dv8_GetTextureStageState}, {"SetTextureStageState", dv8_SetTextureStageState},
        {"ValidateDevice", dv_ValidateDevice}, {"GetInfo", dv8_GetInfo}, {"SetPaletteEntries", dv_ok3},
        {"GetPaletteEntries", dv_ok3}, {"SetCurrentTexturePalette", dv_ok2}, {"GetCurrentTexturePalette", dv_ok2},
        {"DrawPrimitive", dv8_DrawPrimitive}, {"DrawIndexedPrimitive", dv8_DrawIndexedPrimitive},
        {"DrawPrimitiveUP", dv8_DrawPrimitiveUP}, {"DrawIndexedPrimitiveUP", dv8_DrawIndexedPrimitiveUP},
        {"CreateVertexShader", dv8_CreateVertexShader}, {"SetVertexShader", dv8_SetVertexShader},
        {"GetVertexShader", dv8_GetVertexShader}, {"DeleteVertexShader", dv8_DeleteVertexShader},
        {"SetVertexShaderConstant", dv8_SetVertexShaderConstant}, {"GetVertexShaderConstant", dv8_GetVertexShaderConstant},
        {"GetVertexShaderDeclaration", dv8_GetVertexShaderDeclaration},
        {"GetVertexShaderFunction", dv8_GetVertexShaderFunction}, {"SetStreamSource", dv8_SetStreamSource},
        {"GetStreamSource", dv8_GetStreamSource}, {"SetIndices", dv8_SetIndices}, {"GetIndices", dv8_GetIndices},
        {"CreatePixelShader", dv8_CreatePixelShader}, {"SetPixelShader", dv8_SetPixelShader},
        {"GetPixelShader", dv8_GetPixelShader}, {"DeletePixelShader", dv8_DeletePixelShader},
        {"SetPixelShaderConstant", dv8_SetPixelShaderConstant}, {"GetPixelShaderConstant", dv8_GetPixelShaderConstant},
        {"GetPixelShaderFunction", dv8_GetPixelShaderFunction}});
    return c;
}

// ---- IDirect3D8 ------------------------------------------------------------------------------------------------------------
void d8_GetAdapterIdentifier(FnvCpu& s)
{
    // D3DADAPTER_IDENTIFIER8: Driver[512], Description[512], then the same fields as D3D9's identifier
    // up to WHQLLevel (D3D8 has no DeviceName[32])
    uint8_t* o = (uint8_t*)gbuf(A(3));
    memcpy(o, kIdentifier, 1024);
    memcpy(o + 1024, kIdentifier + 1024 + 32, 8 + 16 + 16 + 4);
    RET(0, 4);
}
void d8_GetAdapterModeCount(FnvCpu& s)
{
    uint32_t n = 0;
    for (const CapsMode& m : kModes) n += m.fmt == 22;
    RET(n, 2);
}
void d8_EnumAdapterModes(FnvCpu& s)
{
    uint32_t i = 0;
    for (const CapsMode& m : kModes)
        if (m.fmt == 22 && i++ == A(2))
        {
            uint32_t o = A(3);
            M32(o) = m.w; M32(o + 4) = m.h; M32(o + 8) = m.refresh; M32(o + 12) = m.fmt;
            RET(0, 4);
        }
    RET(D3DERR_INVALIDCALL, 4);
}
void d8_GetAdapterDisplayMode(FnvCpu& s) { memcpy(gbuf(A(2)), kCurrentMode, sizeof kCurrentMode); RET(0, 3); }
void d8_CheckDeviceType(FnvCpu& s) { RET(0, 6); }
void d8_CheckDeviceFormat(FnvCpu& s)
{
    uint32_t usage = A(4), rtype = A(5), fmt = A(6);
    for (const CapsFormat& f : kFormats)
        if (f.ok && f.fmt == fmt && f.rtype == rtype && f.usage == usage) RET(0, 7);
    RET(D3DERR_NOTAVAILABLE, 7);
}
void d8_CheckDeviceMultiSampleType(FnvCpu& s) { RET(A(5) == 0 ? 0 : D3DERR_NOTAVAILABLE, 6); }
void d8_CheckDepthStencilMatch(FnvCpu& s) { RET(0, 6); }
void d8_GetDeviceCaps(FnvCpu& s) { caps8(A(3)); RET(0, 4); }
void d8_GetAdapterMonitor(FnvCpu& s) { RET(0x00050001, 2); }
void d8_CreateDevice(FnvCpu& s)
{
    Device* d = new Device;
    g_dev = d;
    d->d3d = A(0);
    d->hwnd = A(3);
    d->behavior = A(4);
    pp8_to_9(A(5), d->pp);
    d->obj = com_new(device_class8(), d);
    g_device_obj = d->obj;
    d->rs[7] = 1; d->rs[8] = 3; d->rs[9] = 2; d->rs[14] = 1; d->rs[19] = 2; d->rs[20] = 1; d->rs[22] = 3; d->rs[23] = 4;
    d->rs[25] = 8; d->rs[168] = 0xf; d->rs[171] = 1;
    d->rs[137] = 1;          // LIGHTING
    d->rs[141] = 1;          // COLORVERTEX
    d->rs[145] = 1;          // DIFFUSEMATERIALSOURCE color1
    d->rs[146] = 2;          // SPECULARMATERIALSOURCE color2
    d->rs[136] = 1;          // CLIPPING
    for (int i = 0; i < 20; ++i)
    {
        d->ss[i][1] = 1; d->ss[i][2] = 1; d->ss[i][3] = 1;
        d->ss[i][5] = 1; d->ss[i][6] = 1;
        d->ss[i][10] = 1;
    }
    // D3D8 texture stage defaults: stage 0 modulates texture and diffuse, the others are off
    for (int i = 0; i < 8; ++i)
    {
        d->tss[i][1] = i ? 1 : 4;              // COLOROP: disable / modulate
        d->tss[i][2] = 2; d->tss[i][3] = 0;    // COLORARG1 texture, COLORARG2 current
        d->tss[i][4] = i ? 1 : 2;              // ALPHAOP: disable / selectarg1
        d->tss[i][5] = 2; d->tss[i][6] = 0;
        d->tss[i][11] = i;                     // TEXCOORDINDEX
        d->tss[i][13] = d->tss[i][14] = d->tss[i][25] = 1;
        d->tss[i][16] = d->tss[i][17] = 1;
    }
    for (int i = 0; i < 16; ++i) d->stream_freq[i] = 1;
    log8("[d3d8] CreateDevice: %ux%u format %u, %s, depth %u (format %u), behaviour %08x", d->pp[0], d->pp[1], d->pp[2],
         d->pp[8] ? "windowed" : "full screen", d->pp[9], d->pp[10], d->behavior);
    make_backbuffer(d);
    M32(A(6)) = d->obj;
    RET(0, 7);
}

void p_Direct3DCreate8(FnvCpu& s)
{
    g_api8 = true;
    static ComClass* c = com_class("IDirect3D8", {
        {"GetAdapterCount", d9_GetAdapterCount}, {"GetAdapterIdentifier", d8_GetAdapterIdentifier},
        {"GetAdapterModeCount", d8_GetAdapterModeCount}, {"EnumAdapterModes", d8_EnumAdapterModes},
        {"GetAdapterDisplayMode", d8_GetAdapterDisplayMode}, {"CheckDeviceType", d8_CheckDeviceType},
        {"CheckDeviceFormat", d8_CheckDeviceFormat}, {"CheckDeviceMultiSampleType", d8_CheckDeviceMultiSampleType},
        {"CheckDepthStencilMatch", d8_CheckDepthStencilMatch}, {"GetDeviceCaps", d8_GetDeviceCaps},
        {"GetAdapterMonitor", d8_GetAdapterMonitor}, {"CreateDevice", d8_CreateDevice}});
    fnv_host_log("[d3d8] Direct3DCreate8\n");
    RET(com_new(c, nullptr), 1);
}
} // namespace
