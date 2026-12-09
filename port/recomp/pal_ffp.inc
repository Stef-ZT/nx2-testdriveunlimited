// Fixed-function pipeline as generated shaders (World Racing, Direct3D 8). Included by pal_d3d8.inc.
//
// The renderer only draws with shaders, so every fixed-function draw gets a vs_3_0 / ps_3_0 pair written here as D3D9
// bytecode from the device state that matters (a key), created once per key and sent like a game shader. Their
// constants live where the game's shaders never look: vertex c176..c255 (vs.1.1 uses c0..c95), pixel c16..c23
// (ps.1.x uses c0..c7), sent before each draw when they changed.
//
// Vertex shader: position (world*view*projection, or pre-transformed XYZRHW through the viewport), lighting
// (directional, point and spot lights as point lights; material sources; specular), texture coordinates (pass-through,
// camera-space normal / position / reflection vector, sphere map; texture transforms with COUNTn / PROJECTED), fog
// factor (vertex fog linear/exp/exp2 on eye depth; table fog computed per vertex the same way; XYZRHW: specular alpha).
// Pixel shader: the texture stage cascade (COLOROP/ALPHAOP with ARG0..2, TEMP, RESULTARG, every op except bump
// mapping, which samples without the offset), specular add, fog blend.
//
// Varyings: o0 POSITION, o1 COLOR0, o2 COLOR1, o3..o10 TEXCOORD0..7, o11 TEXCOORD8.x = fog factor (1 = no fog).

namespace {
// ---- D3D9 bytecode writer ---------------------------------------------------------------------------------------------------
enum : uint32_t { RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_OUTPUT = 6, RT_COLOROUT = 8, RT_SAMPLER = 10 };
enum : uint32_t { OPC_MOV = 1, OPC_ADD = 2, OPC_SUB = 3, OPC_MAD = 4, OPC_MUL = 5, OPC_RCP = 6, OPC_RSQ = 7, OPC_DP3 = 8,
                  OPC_DP4 = 9, OPC_MIN = 10, OPC_MAX = 11, OPC_SLT = 12, OPC_SGE = 13, OPC_EXP = 14, OPC_LOG = 15,
                  OPC_LRP = 18, OPC_POW = 32, OPC_NRM = 36, OPC_DCL = 31, OPC_DEF = 81, OPC_TEX = 66, OPC_CMP = 88 };
const uint32_t SW_XYZW = 0xE4, SW_XXXX = 0x00, SW_YYYY = 0x55, SW_ZZZZ = 0xAA, SW_WWWW = 0xFF;

struct Reg { uint32_t type, num, swz = SW_XYZW, mod = 0; };
Reg R(uint32_t n) { return {RT_TEMP, n}; }
Reg V(uint32_t n) { return {RT_INPUT, n}; }
Reg C(uint32_t n) { return {RT_CONST, n}; }
Reg O(uint32_t n) { return {RT_OUTPUT, n}; }
Reg S(uint32_t n) { return {RT_SAMPLER, n}; }
Reg sw(Reg r, uint32_t swz) { r.swz = swz; return r; }
Reg md(Reg r, uint32_t mod) { r.mod = mod; return r; }      // 1 neg, 6 complement (1-x), 7 x2, 11 abs
uint32_t swz4(int x, int y, int z, int w) { return (uint32_t)(x | (y << 2) | (z << 4) | (w << 6)); }

struct Emit
{
    std::vector<uint32_t> t;
    static uint32_t type_bits(uint32_t ty) { return ((ty & 7) << 28) | ((ty & 0x18) << 8); }
    uint32_t dst(Reg r, uint32_t mask = 0xF, bool sat = false) { return 0x80000000u | type_bits(r.type) | (mask << 16) | (sat ? 1u << 20 : 0) | r.num; }
    uint32_t src(Reg r) { return 0x80000000u | type_bits(r.type) | (r.swz << 16) | (r.mod << 24) | r.num; }
    void op(uint32_t opc, Reg d, uint32_t mask, std::initializer_list<Reg> srcs, bool sat = false, uint32_t ctrl = 0)
    {
        t.push_back(opc | ctrl | ((uint32_t)(1 + srcs.size()) << 24));
        t.push_back(dst(d, mask, sat));
        for (const Reg& r : srcs) t.push_back(src(r));
    }
    void dcl(uint32_t usage, uint32_t index, Reg r, uint32_t mask = 0xF)
    {
        t.push_back(OPC_DCL | (2u << 24));
        t.push_back(0x80000000u | usage | (index << 16));
        t.push_back(dst(r, mask));
    }
    void dcl_sampler(uint32_t kind, uint32_t n)      // kind: 2 = 2D, 3 = cube, 4 = volume
    {
        t.push_back(OPC_DCL | (2u << 24));
        t.push_back(0x80000000u | (kind << 27));
        t.push_back(dst(S(n)));
    }
    void def(uint32_t n, float a, float b, float c, float d)
    {
        t.push_back(OPC_DEF | (5u << 24));
        t.push_back(dst(C(n)));
        float f[4] = {a, b, c, d};
        for (float x : f) { uint32_t u; memcpy(&u, &x, 4); t.push_back(u); }
    }
};

// ---- constants -----------------------------------------------------------------------------------------------------------
enum : uint32_t
{
    VC_LIGHTS = 176,     // 4 lights x 5: position/direction (eye space, w = type), diffuse, specular, ambient, (range, a0, a1, a2)
    VC_MAT = 196,        // diffuse, ambient, specular (w = power), emissive, global ambient
    VC_FOG = 201,        // start, end, 1 / (end - start), density
    VC_WVP = 202,        // world*view*projection (4 rows, transposed: one dp4 each); XYZRHW: viewport scale/offset
    VC_WV = 206,         // world*view (4 rows)
    VC_N = 210,          // normal matrix (3 rows)
    VC_K = 213,          // 0, 1, 0.5, 2
    VC_TEX = 220,        // texture transforms, 4 rows per stage (8 stages)
    PC_TF = 16, PC_FOG = 17, PC_K = 18,
};
const int kMaxLights = 4;

typedef float M4[16];
void mmul(const float* a, const float* b, float* o)           // row-vector convention: o = a * b
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
        {
            float v = 0;
            for (int k = 0; k < 4; ++k) v += a[r * 4 + k] * b[k * 4 + c];
            o[r * 4 + c] = v;
        }
}
const float* xform(Device* d, uint32_t t)
{
    static const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    auto it = d->transforms.find(t);
    return it == d->transforms.end() || it->second.size() < 64 ? id : (const float*)it->second.data();
}
void transpose4(const float* m, float* o) { for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) o[c * 4 + r] = m[r * 4 + c]; }
float rd(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// constants last sent per register (fixed-function ranges only)
float g_ffc_vs[80 * 4], g_ffc_ps[8 * 4];
bool g_ffc_vs_ok[80], g_ffc_ps_ok[8];
void ff_const(uint32_t stage, uint32_t reg, const float* v, uint32_t n)
{
    float* cache = stage ? g_ffc_ps : g_ffc_vs;
    bool* ok = stage ? g_ffc_ps_ok : g_ffc_vs_ok;
    uint32_t base = stage ? 16 : 176;
    uint32_t a = 0, b = n;
    while (a < b && ok[reg - base + a] && !memcmp(cache + (reg - base + a) * 4, v + a * 4, 16)) ++a;
    while (b > a && ok[reg - base + b - 1] && !memcmp(cache + (reg - base + b - 1) * 4, v + (b - 1) * 4, 16)) --b;
    if (a >= b) return;
    memcpy(cache + (reg - base + a) * 4, v + a * 4, (b - a) * 16);
    for (uint32_t i = a; i < b; ++i) ok[reg - base + i] = true;
    emit(OP_SHADER_CONST, {stage, reg + a, b - a}, v + a * 4, (b - a) * 16);
}

// ---- vertex shader key -------------------------------------------------------------------------------------------------------
struct VsKey
{
    uint8_t rhw, normal, color0, color1, ntex, lighting, specular, normalize, localviewer, nlights, colorvertex;
    uint8_t src_diff, src_amb, src_spec, src_emis, fog;            // fog: 0 none, 1 linear, 2 exp, 3 exp2, 4 from specular alpha
    uint8_t light_type[kMaxLights];
    uint8_t texsrc[8], texgen[8], texcount[8], texproj[8];          // per output coordinate i: source set, generation, transform
    uint8_t texdim[8];                                              // components the vertex has in coordinate set i
    uint8_t outputs;                                                // coordinates written (stages in use)
};

// what the fixed-function vertex has: from the FVF, or a declaration's registers (D3DVSDE_*)
void vertex_layout(uint32_t fvf, Vs8* v, VsKey& k)
{
    memset(k.texdim, 0, sizeof k.texdim);
    if (v)
    {
        k.rhw = 0;
        k.normal = (v->ff_regs >> 3) & 1;
        k.color0 = (v->ff_regs >> 5) & 1;
        k.color1 = (v->ff_regs >> 6) & 1;
        k.ntex = 0;
        for (int i = 0; i < 8; ++i)
            if (v->ff_regs & (1u << (7 + i))) { k.ntex = (uint8_t)(i + 1); k.texdim[i] = 4; }
        return;
    }
    k.rhw = (fvf & 0x400e) == 0x004;
    k.normal = (fvf & 0x010) != 0;
    k.color0 = (fvf & 0x040) != 0;
    k.color1 = (fvf & 0x080) != 0;
    k.ntex = (uint8_t)((fvf >> 8) & 15);
    for (int i = 0; i < k.ntex && i < 8; ++i) k.texdim[i] = (uint8_t)((const uint32_t[]){2, 3, 4, 1}[(fvf >> (16 + 2 * i)) & 3]);
}

uint32_t stages_in_use(Device* d)
{
    uint32_t n = 0;
    while (n < 8 && d->tss[n][1] != 1) ++n;                        // COLOROP DISABLE ends the cascade
    return n;
}

std::map<std::string, uint32_t> g_ffp_vs, g_ffp_ps;
uint32_t create_ffp_shader(uint32_t stage, const std::vector<uint32_t>& t)
{
    uint32_t id = g_next_id.fetch_add(1);
    uint32_t h[5];
    sha1((const uint8_t*)t.data(), (uint32_t)t.size() * 4, h);
    emit(OP_CREATE_SHADER, {id, stage, h[0], h[1], h[2], h[3], h[4], (uint32_t)t.size() * 4}, t.data(), (uint32_t)t.size() * 4);
    return id;
}

std::vector<uint32_t> build_vs(const VsKey& k)
{
    Emit e;
    e.t.push_back(0xFFFE0300u);
    // inputs
    e.dcl(k.rhw ? 9 : 0, 0, V(0));
    if (k.normal) e.dcl(3, 0, V(1));
    if (k.color0) e.dcl(10, 0, V(2));
    if (k.color1) e.dcl(10, 1, V(3));
    for (int i = 0; i < k.ntex; ++i) e.dcl(5, i, V(4 + i));
    // outputs
    e.dcl(0, 0, O(0));
    e.dcl(10, 0, O(1));
    e.dcl(10, 1, O(2));
    for (int i = 0; i < 8; ++i) if (k.outputs & (1 << i)) e.dcl(5, i, O(3 + i));
    e.dcl(5, 8, O(11), 1);
    Reg K = C(VC_K);
    Reg k0 = sw(K, SW_XXXX), k1 = sw(K, SW_YYYY);
    // r0 = position (object), r1 = eye position, r2 = eye normal
    if (k.rhw)
    {
        // pre-transformed: screen pixels -> clip space; w = 1 / rhw keeps texturing perspective-correct
        e.op(OPC_MAD, R(0), 0x3, {V(0), C(VC_WVP), C(VC_WVP + 1)});            // ndc.xy
        e.op(OPC_MOV, R(0), 0x4, {V(0)});                                       // z
        e.op(OPC_RCP, R(0), 0x8, {sw(V(0), SW_WWWW)});                          // w
        e.op(OPC_MUL, R(0), 0x7, {R(0), sw(R(0), SW_WWWW)});
        e.op(OPC_MOV, O(0), 0xF, {R(0)});
    }
    else
    {
        e.op(OPC_MOV, R(0), 0x7, {V(0)});
        e.op(OPC_MOV, R(0), 0x8, {k1});
        for (int i = 0; i < 4; ++i) e.op(OPC_DP4, O(0), 1u << i, {R(0), C(VC_WVP + i)});
        for (int i = 0; i < 3; ++i) e.op(OPC_DP4, R(1), 1u << i, {R(0), C(VC_WV + i)});
        if (k.normal)
        {
            for (int i = 0; i < 3; ++i) e.op(OPC_DP3, R(2), 1u << i, {V(1), C(VC_N + i)});
            if (k.normalize || k.lighting) e.op(OPC_NRM, R(2), 0x7, {R(2)});
        }
    }
    // colours: r3 = diffuse, r4 = specular
    auto matsrc = [&](uint8_t src, uint32_t matreg) -> Reg {
        if (k.colorvertex && src == 1 && k.color0) return V(2);
        if (k.colorvertex && src == 2 && k.color1) return V(3);
        return C(matreg);
    };
    if (k.lighting && !k.rhw)
    {
        // r5 = diffuse sum, r6 = specular sum, r7 = ambient sum (light ambient)
        e.op(OPC_MOV, R(5), 0xF, {k0});
        e.op(OPC_MOV, R(6), 0xF, {k0});
        e.op(OPC_MOV, R(7), 0xF, {k0});
        if (k.normal)
            for (int l = 0; l < k.nlights; ++l)
            {
                uint32_t b = VC_LIGHTS + 5 * l;
                if (k.light_type[l] == 3)
                {                                                                // directional: L = -direction
                    e.op(OPC_MOV, R(8), 0x7, {md(C(b), 1)});
                    e.op(OPC_MOV, R(9), 0x1, {k1});                              // attenuation 1
                }
                else
                {                                                                // point / spot: L = pos - eye pos
                    e.op(OPC_ADD, R(8), 0x7, {C(b), md(R(1), 1)});
                    e.op(OPC_DP3, R(9), 0x2, {R(8), R(8)});                      // d^2
                    e.op(OPC_RSQ, R(9), 0x4, {sw(R(9), SW_YYYY)});               // 1/d
                    e.op(OPC_MUL, R(8), 0x7, {R(8), sw(R(9), SW_ZZZZ)});
                    e.op(OPC_RCP, R(9), 0x8, {sw(R(9), SW_ZZZZ)});               // d
                    // att = 1 / (a0 + a1 d + a2 d^2), 0 beyond range
                    e.op(OPC_MAD, R(10), 0x1, {sw(R(9), SW_WWWW), sw(C(b + 4), SW_ZZZZ), sw(C(b + 4), SW_YYYY)});
                    e.op(OPC_MAD, R(10), 0x1, {sw(R(9), SW_YYYY), sw(C(b + 4), SW_WWWW), sw(R(10), SW_XXXX)});
                    e.op(OPC_RCP, R(9), 0x1, {sw(R(10), SW_XXXX)});
                    e.op(OPC_SGE, R(10), 0x2, {sw(C(b + 4), SW_XXXX), sw(R(9), SW_WWWW)});
                    e.op(OPC_MUL, R(9), 0x1, {sw(R(9), SW_XXXX), sw(R(10), SW_YYYY)});
                }
                // diffuse: max(N.L, 0) * att
                e.op(OPC_DP3, R(10), 0x1, {R(2), R(8)});
                e.op(OPC_MAX, R(10), 0x1, {sw(R(10), SW_XXXX), k0});
                e.op(OPC_MUL, R(10), 0x1, {sw(R(10), SW_XXXX), sw(R(9), SW_XXXX)});
                e.op(OPC_MAD, R(5), 0x7, {C(b + 1), sw(R(10), SW_XXXX), R(5)});
                e.op(OPC_MAD, R(7), 0x7, {C(b + 3), sw(R(9), SW_XXXX), R(7)});
                if (k.specular)
                {                                                                // Blinn: H = normalize(L + V)
                    if (k.localviewer) { e.op(OPC_NRM, R(11), 0x7, {md(R(1), 1)}); e.op(OPC_ADD, R(11), 0x7, {R(11), R(8)}); }
                    else { e.op(OPC_ADD, R(11), 0x7, {R(8), {RT_CONST, VC_K, swz4(0, 0, 1, 1)}}); }
                    e.op(OPC_NRM, R(11), 0x7, {R(11)});
                    e.op(OPC_DP3, R(11), 0x1, {R(2), R(11)});
                    e.op(OPC_MAX, R(11), 0x1, {sw(R(11), SW_XXXX), k0});
                    e.op(OPC_POW, R(11), 0x1, {sw(R(11), SW_XXXX), sw(C(VC_MAT + 2), SW_WWWW)});
                    e.op(OPC_SLT, R(10), 0x2, {k0, sw(R(10), SW_XXXX)});          // only lit sides
                    e.op(OPC_MUL, R(11), 0x1, {sw(R(11), SW_XXXX), sw(R(10), SW_YYYY)});
                    e.op(OPC_MUL, R(11), 0x1, {sw(R(11), SW_XXXX), sw(R(9), SW_XXXX)});
                    e.op(OPC_MAD, R(6), 0x7, {C(b + 2), sw(R(11), SW_XXXX), R(6)});
                }
            }
        // diffuse = emissive + ambient * (global + light ambient) + diffuse material * sum
        Reg md_ = matsrc(k.src_diff, VC_MAT), ma = matsrc(k.src_amb, VC_MAT + 1), me = matsrc(k.src_emis, VC_MAT + 3);
        e.op(OPC_ADD, R(7), 0x7, {R(7), C(VC_MAT + 4)});
        e.op(OPC_MUL, R(3), 0x7, {R(7), ma});
        e.op(OPC_ADD, R(3), 0x7, {R(3), me});
        e.op(OPC_MAD, R(3), 0x7, {R(5), md_, R(3)});
        e.op(OPC_MOV, R(3), 0x8, {sw(md_, SW_WWWW)});
        e.op(OPC_MOV, O(1), 0xF, {R(3)}, true);
        if (k.specular)
        {
            Reg ms = matsrc(k.src_spec, VC_MAT + 2);
            e.op(OPC_MUL, R(4), 0x7, {R(6), ms});
            e.op(OPC_MOV, R(4), 0x8, {k0});
            e.op(OPC_MOV, O(2), 0xF, {R(4)}, true);
        }
        else e.op(OPC_MOV, O(2), 0xF, {k0});
    }
    else
    {
        e.op(OPC_MOV, O(1), 0xF, {k.color0 ? V(2) : k1});
        e.op(OPC_MOV, O(2), 0xF, {k.color1 ? V(3) : k0});
    }
    // texture coordinates
    for (int i = 0; i < 8; ++i)
    {
        if (!(k.outputs & (1 << i))) continue;
        Reg tc = R(12);
        uint8_t g = k.texgen[i];
        if (g == 1 && k.normal && !k.rhw) e.op(OPC_MOV, tc, 0x7, {R(2)});
        else if (g == 2 && !k.rhw) e.op(OPC_MOV, tc, 0x7, {R(1)});
        else if ((g == 3 || g == 4) && k.normal && !k.rhw)
        {
            // reflection of the eye vector about the normal: R = 2 (N.E) N - E, E = -normalize(eye pos) or (0,0,1)
            if (k.localviewer) e.op(OPC_NRM, R(13), 0x7, {md(R(1), 1)});
            else e.op(OPC_MOV, R(13), 0x7, {{RT_CONST, VC_K, swz4(0, 0, 1, 1)}});
            e.op(OPC_DP3, R(14), 0x1, {R(2), R(13)});
            e.op(OPC_ADD, R(14), 0x1, {sw(R(14), SW_XXXX), sw(R(14), SW_XXXX)});
            e.op(OPC_MAD, tc, 0x7, {R(2), sw(R(14), SW_XXXX), md(R(13), 1)});
            if (g == 4)
            {                                                                    // sphere map: uv = R.xy / m + 0.5
                e.op(OPC_ADD, R(14), 0x4, {sw(tc, SW_ZZZZ), k1});
                e.op(OPC_MUL, R(14), 0x3, {tc, tc});
                e.op(OPC_ADD, R(14), 0x1, {sw(R(14), SW_XXXX), sw(R(14), SW_YYYY)});
                e.op(OPC_MAD, R(14), 0x1, {sw(R(14), SW_ZZZZ), sw(R(14), SW_ZZZZ), sw(R(14), SW_XXXX)});
                e.op(OPC_RSQ, R(14), 0x1, {sw(R(14), SW_XXXX)});
                e.op(OPC_MUL, R(14), 0x1, {sw(R(14), SW_XXXX), sw(K, SW_ZZZZ)});
                e.op(OPC_MAD, tc, 0x3, {tc, sw(R(14), SW_XXXX), sw(K, SW_ZZZZ)});
            }
        }
        else
        {
            uint8_t src = k.texsrc[i];
            if (src < k.ntex) e.op(OPC_MOV, tc, 0x7, {V(4 + src)});
            else e.op(OPC_MOV, tc, 0x7, {k0});
            uint8_t dim = src < 8 ? k.texdim[src] : 0;
            if (dim < 2) e.op(OPC_MOV, tc, 0x2, {k0});
            if (dim < 3) e.op(OPC_MOV, tc, 0x4, {k0});
        }
        e.op(OPC_MOV, tc, 0x8, {k1});
        if (k.texcount[i])
        {
            // D3D applies the matrix to (u, v, 1, 0)-style vectors: missing components are 1 at the first free slot
            uint8_t src = k.texsrc[i];
            uint8_t dim = g ? 3 : (src < 8 ? k.texdim[src] : 2);
            if (dim < 4) e.op(OPC_MOV, tc, 1u << dim, {k1});
            if (dim < 3) e.op(OPC_MOV, tc, 0x8, {k0});
            for (int c = 0; c < 4; ++c) e.op(OPC_DP4, R(15), 1u << c, {tc, C(VC_TEX + 4 * i + c)});
            if (k.texproj[i] && k.texcount[i] >= 2)
            {
                // projected: divide by the last counted component (the pixel shader samples xy/w)
                uint32_t last = k.texcount[i] - 1;
                e.op(OPC_MOV, R(15), 0x8, {sw(R(15), last * 0x55)});
            }
            else e.op(OPC_MOV, R(15), 0x8, {k1});
            e.op(OPC_MOV, O(3 + i), 0xF, {R(15)});
        }
        else e.op(OPC_MOV, O(3 + i), 0xF, {tc});
    }
    // fog factor
    if (k.fog == 4) e.op(OPC_MOV, O(11), 0x1, {k.color1 ? sw(V(3), SW_WWWW) : k1});
    else if (k.fog && !k.rhw)
    {
        Reg z = sw(R(1), SW_ZZZZ);
        if (k.fog == 1)
        {                                                                        // (end - z) / (end - start)
            e.op(OPC_ADD, R(14), 0x1, {sw(C(VC_FOG), SW_YYYY), md(z, 1)});
            e.op(OPC_MUL, O(11), 0x1, {sw(R(14), SW_XXXX), sw(C(VC_FOG), SW_ZZZZ)}, true);
        }
        else
        {                                                                        // exp(-(d z)) or exp(-(d z)^2), as 2^(-x log2 e)
            e.op(OPC_MUL, R(14), 0x1, {z, sw(C(VC_FOG), SW_WWWW)});
            if (k.fog == 3) e.op(OPC_MUL, R(14), 0x1, {sw(R(14), SW_XXXX), sw(R(14), SW_XXXX)});
            e.op(OPC_MUL, R(14), 0x1, {sw(R(14), SW_XXXX), sw(C(VC_K + 1), SW_XXXX)});   // * -log2(e)
            e.op(OPC_EXP, O(11), 0x1, {sw(R(14), SW_XXXX)}, true);
        }
    }
    else e.op(OPC_MOV, O(11), 0x1, {k1});
    e.t.push_back(0x0000FFFFu);
    return e.t;
}

uint32_t ffp_vertex_shader(Device* d, uint32_t fvf, Vs8* v)
{
    VsKey k;
    memset(&k, 0, sizeof k);
    vertex_layout(fvf, v, k);
    const uint32_t* rs = d->rs;
    k.lighting = rs[137] && !k.rhw;
    k.specular = rs[29] != 0;
    k.normalize = rs[143] != 0;
    k.localviewer = rs[142] != 0;
    k.colorvertex = rs[141] != 0;
    k.src_diff = (uint8_t)rs[145]; k.src_spec = (uint8_t)rs[146]; k.src_amb = (uint8_t)rs[147]; k.src_emis = (uint8_t)rs[148];
    if (rs[28])                                                                  // FOGENABLE
    {
        uint32_t mode = rs[35] ? rs[35] : rs[140];                               // table fog wins, else vertex fog
        k.fog = (uint8_t)(k.rhw ? (rs[35] ? 0 : 4) : (mode <= 3 ? mode : 0));
    }
    if (k.lighting)
    {
        float lights[kMaxLights * 20] = {};
        int n = 0;
        const float* view = xform(d, 2);
        for (auto& le : d->light_enable)
        {
            if (!le.second || n >= kMaxLights) continue;
            auto it = d->lights.find(le.first);
            if (it == d->lights.end()) continue;
            const float* L = (const float*)it->second.data();               // D3DLIGHT8 = D3DLIGHT9
            uint32_t type; memcpy(&type, L, 4);
            k.light_type[n] = (uint8_t)type;
            float* o = lights + n * 20;
            if (type == 3)
            {                                                                // direction into eye space
                for (int c = 0; c < 3; ++c) o[c] = L[16] * view[c] + L[17] * view[4 + c] + L[18] * view[8 + c];
                float l = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
                if (l > 0) for (int c = 0; c < 3; ++c) o[c] /= l;
            }
            else
                for (int c = 0; c < 3; ++c) o[c] = L[13] * view[c] + L[14] * view[4 + c] + L[15] * view[8 + c] + view[12 + c];
            o[3] = (float)type;
            memcpy(o + 4, L + 1, 16);                                       // diffuse
            memcpy(o + 8, L + 5, 16);                                       // specular
            memcpy(o + 12, L + 9, 16);                                      // ambient
            o[16] = L[19]; o[17] = L[21]; o[18] = L[22]; o[19] = L[23];     // range, attenuation 0, 1, 2
            if (o[17] == 0 && o[18] == 0 && o[19] == 0) o[17] = 1;
            ++n;
        }
        k.nlights = (uint8_t)n;
        if (n) ff_const(0, VC_LIGHTS, lights, 5 * n);
        float mat[20];
        memcpy(mat, d->material, 64);                                       // diffuse, ambient, specular, emissive
        mat[11] = rd(M32((uint32_t)0) * 0) + 0;                             // (replaced below)
        float power; memcpy(&power, d->material + 64, 4);
        mat[11] = power;
        uint32_t amb = rs[139];
        mat[16] = ((amb >> 16) & 255) / 255.f; mat[17] = ((amb >> 8) & 255) / 255.f; mat[18] = (amb & 255) / 255.f; mat[19] = 0;
        ff_const(0, VC_MAT, mat, 5);
    }
    if (k.fog && k.fog != 4)
    {
        float st = rd(rs[36]), en = rd(rs[37]);
        float f[4] = {st, en, en != st ? 1.f / (en - st) : 0.f, rd(rs[38])};
        ff_const(0, VC_FOG, f, 1);
    }
    uint32_t nst = stages_in_use(d);
    for (uint32_t i = 0; i < nst; ++i)
    {
        k.outputs |= (uint8_t)(1u << i);
        uint32_t ci = d->tss[i][11];
        k.texsrc[i] = (uint8_t)(ci & 7);
        k.texgen[i] = (uint8_t)((ci >> 16) & 7);
        uint32_t ttf = d->tss[i][24];
        k.texcount[i] = (uint8_t)(ttf & 7);
        k.texproj[i] = (ttf & 256) != 0;
        if (k.texcount[i])
        {
            float m[16];
            transpose4(xform(d, 16 + i), m);
            ff_const(0, VC_TEX + 4 * i, m, 4);
        }
    }
    float kk[8] = {0, 1, 0.5f, 2, -1.44269504f, 0, 0, 0};
    ff_const(0, VC_K, kk, 2);
    if (k.rhw)
    {
        float vx = (float)d->viewport[0], vy = (float)d->viewport[1];
        float vw = d->viewport[2] ? (float)d->viewport[2] : 1, vh = d->viewport[3] ? (float)d->viewport[3] : 1;
        float c[8] = {2 / vw, -2 / vh, 1, 0, -1 - 2 * vx / vw, 1 + 2 * vy / vh, 0, 1};
        ff_const(0, VC_WVP, c, 2);
    }
    else
    {
        float wv[16], wvp[16], t[16];
        mmul(xform(d, 256), xform(d, 2), wv);                              // world (D3DTS_WORLD = 256) * view
        mmul(wv, xform(d, 3), wvp);                                         // * projection
        transpose4(wvp, t);
        ff_const(0, VC_WVP, t, 4);
        transpose4(wv, t);
        ff_const(0, VC_WV, t, 4);
        if (k.normal) ff_const(0, VC_N, t, 3);                          // uniform scale assumed: WV's 3x3 (normalized)
    }
    std::string key((const char*)&k, sizeof k);
    auto it = g_ffp_vs.find(key);
    if (it != g_ffp_vs.end()) return it->second;
    uint32_t id = create_ffp_shader(0, build_vs(k));
    g_ffp_vs[key] = id;
    log8("[ffp] vertex shader %u: rhw %u normal %u colors %u%u tex %u lighting %u (%u lights) specular %u fog %u stages %02x",
         id, k.rhw, k.normal, k.color0, k.color1, k.ntex, k.lighting, k.nlights, k.specular, k.fog, k.outputs);
    return id;
}

// ---- pixel shader ------------------------------------------------------------------------------------------------------------
struct PsKey
{
    uint8_t nstages, specular, fog, game_vs;      // game_vs: 0 the generated one, 1 the game's (no oFog), 2 the game's with oFog
    uint8_t cop[8], aop[8], carg[8][3], aarg[8][3], result[8], kind[8], proj[8];
};

// r0 = current, r1 = temp, r2..r3 scratch, r4 = texture sample of this stage
Reg ps_arg(Emit& e, uint32_t a, Reg tex, uint32_t scratch)
{
    Reg r;
    switch (a & 0xf)
    {
    case 0: r = V(0); break;                       // diffuse
    case 1: r = R(0); break;                       // current
    case 2: r = tex; break;                        // texture
    case 3: r = C(PC_TF); break;                   // texture factor
    case 4: r = V(1); break;                       // specular
    case 5: r = R(1); break;                       // temp
    default: r = R(0); break;
    }
    if (a & 0x30)
    {
        Reg t = R(scratch);
        Reg src = r;
        if (a & 0x20) src = sw(src, SW_WWWW);
        if (a & 0x10) src = md(src, 6);                // 1 - x
        e.op(OPC_MOV, t, 0xF, {src});
        return t;
    }
    return r;
}
// one op into dst.mask (mask 7 colour, 8 alpha)
void ps_op(Emit& e, uint32_t op, Reg dst, uint32_t mask, Reg a1, Reg a2, Reg a0, Reg tex, uint32_t stage_alpha_src)
{
    Reg K = C(PC_K);
    switch (op)
    {
    case 2: e.op(OPC_MOV, dst, mask, {a1}, true); break;
    case 3: e.op(OPC_MOV, dst, mask, {a2}, true); break;
    case 4: e.op(OPC_MUL, dst, mask, {a1, a2}, true); break;
    case 5: e.op(OPC_MUL, R(2), mask, {a1, a2}); e.op(OPC_ADD, dst, mask, {R(2), R(2)}, true); break;
    case 6: e.op(OPC_MUL, R(2), mask, {a1, a2}); e.op(OPC_MUL, dst, mask, {R(2), sw(K, SW_WWWW)}, true); break;
    case 7: e.op(OPC_ADD, dst, mask, {a1, a2}, true); break;
    case 8: e.op(OPC_ADD, R(2), mask, {a1, a2}); e.op(OPC_ADD, dst, mask, {R(2), md(sw(K, SW_ZZZZ), 1)}, true); break;
    case 9: e.op(OPC_ADD, R(2), mask, {a1, a2}); e.op(OPC_ADD, R(2), mask, {R(2), md(sw(K, SW_ZZZZ), 1)});
            e.op(OPC_ADD, dst, mask, {R(2), R(2)}, true); break;
    case 10: e.op(OPC_ADD, dst, mask, {a1, md(a2, 1)}, true); break;
    case 11: e.op(OPC_MAD, R(2), mask, {md(a1, 6), a2, a1}); e.op(OPC_MOV, dst, mask, {R(2)}, true); break;   // a1 + a2 (1 - a1)
    case 12: case 13: case 14: case 16:
    {
        Reg al = op == 12 ? sw(V(0), SW_WWWW) : op == 13 ? sw(tex, SW_WWWW) : op == 14 ? sw(C(PC_TF), SW_WWWW) : sw(R(0), SW_WWWW);
        e.op(OPC_LRP, dst, mask, {al, a1, a2}, true);
        break;
    }
    case 15: e.op(OPC_MAD, dst, mask, {a2, md(sw(tex, SW_WWWW), 6), a1}, true); break;   // a1 + a2 (1 - tex.a)
    case 17: e.op(OPC_MOV, dst, mask, {a1}, true); break;                                // premodulate: approximated
    case 18: e.op(OPC_MAD, dst, mask, {sw(a1, SW_WWWW), a2, a1}, true); break;           // a1.rgb + a1.a * a2.rgb
    case 19: e.op(OPC_MAD, dst, mask, {a1, a2, sw(a1, SW_WWWW)}, true); break;           // a1.rgb * a2.rgb + a1.a
    case 20: e.op(OPC_MAD, dst, mask, {md(sw(a1, SW_WWWW), 6), a2, a1}, true); break;
    case 21: e.op(OPC_MAD, dst, mask, {md(a1, 6), a2, sw(a1, SW_WWWW)}, true); break;
    case 22: case 23: e.op(OPC_MOV, dst, mask, {a2}, true); break;                         // bump mapping: not modelled
    case 24:
    {                                                                                     // dot3: 4 * dot(a1 - 0.5, a2 - 0.5)
        e.op(OPC_ADD, R(2), 0x7, {a1, md(sw(K, SW_ZZZZ), 1)});
        e.op(OPC_ADD, R(3), 0x7, {a2, md(sw(K, SW_ZZZZ), 1)});
        e.op(OPC_DP3, R(2), 0xF, {R(2), R(3)});
        e.op(OPC_MUL, dst, 0xF, {R(2), sw(K, SW_WWWW)}, true);
        break;
    }
    case 25: e.op(OPC_MAD, dst, mask, {a1, a2, a0}, true); break;
    case 26: e.op(OPC_LRP, dst, mask, {a0, a1, a2}, true); break;
    default: e.op(OPC_MOV, dst, mask, {a1}, true); break;
    }
    (void)stage_alpha_src;
}

std::vector<uint32_t> build_ps(const PsKey& k)
{
    Emit e;
    e.t.push_back(0xFFFF0300u);
    e.dcl(10, 0, V(0));
    e.dcl(10, 1, V(1));
    for (int i = 0; i < k.nstages; ++i) e.dcl(5, i, V(2 + i));
    // fog factor: TEXCOORD8.x from the generated vertex shader, FOG from a game vs.1.1 (oFog)
    if (k.game_vs == 2) e.dcl(11, 0, V(10), 1);
    else e.dcl(5, 8, V(10), 1);
    for (int i = 0; i < k.nstages; ++i)
        if (k.kind[i]) e.dcl_sampler(k.kind[i], i);
    e.op(OPC_MOV, R(0), 0xF, {V(0)});
    e.op(OPC_MOV, R(1), 0xF, {C(PC_K)});                 // temp starts at 0 (k.x)
    e.op(OPC_MOV, R(1), 0xF, {sw(C(PC_K), SW_XXXX)});
    for (int i = 0; i < k.nstages; ++i)
    {
        Reg tex = R(4);
        if (k.kind[i]) e.op(OPC_TEX, tex, 0xF, {V(2 + i), S(i)}, false, k.proj[i] ? 1u << 16 : 0);
        else e.op(OPC_MOV, tex, 0xF, {sw(C(PC_K), SW_YYYY)});
        Reg dst = k.result[i] == 5 ? R(1) : R(0);
        Reg c1 = ps_arg(e, k.carg[i][1], tex, 5), c2 = ps_arg(e, k.carg[i][2], tex, 6), c0 = ps_arg(e, k.carg[i][0], tex, 7);
        // the colour result goes to a scratch register so the alpha op still reads the old current
        ps_op(e, k.cop[i], R(8), 0x7, c1, c2, c0, tex, 0);
        if (k.cop[i] == 24) e.op(OPC_MOV, R(9), 0x8, {sw(R(8), SW_WWWW)});
        Reg a1 = ps_arg(e, k.aarg[i][1], tex, 5), a2 = ps_arg(e, k.aarg[i][2], tex, 6), a0 = ps_arg(e, k.aarg[i][0], tex, 7);
        if (k.cop[i] != 24) ps_op(e, k.aop[i] == 1 ? 3 : k.aop[i], R(9), 0x8, a1, a2, a0, tex, 1);
        if (k.aop[i] == 1) e.op(OPC_MOV, R(9), 0x8, {sw(dst, SW_WWWW)});
        e.op(OPC_MOV, dst, 0x7, {R(8)});
        e.op(OPC_MOV, dst, 0x8, {sw(R(9), SW_WWWW)});
    }
    if (k.specular) e.op(OPC_ADD, R(0), 0x7, {R(0), V(1)}, true);
    if (k.fog) e.op(OPC_LRP, R(0), 0x7, {sw(V(10), SW_XXXX), R(0), C(PC_FOG)});
    e.op(OPC_MOV, {RT_COLOROUT, 0}, 0xF, {R(0)});
    e.t.push_back(0x0000FFFFu);
    return e.t;
}

uint32_t ffp_pixel_shader(Device* d, int game_vs)
{
    PsKey k;
    memset(&k, 0, sizeof k);
    k.game_vs = (uint8_t)game_vs;
    k.nstages = (uint8_t)stages_in_use(d);
    k.specular = d->rs[29] != 0;
    k.fog = d->rs[28] != 0 && game_vs != 1;        // a game vertex shader without oFog: no fog factor to use
    for (int i = 0; i < k.nstages; ++i)
    {
        const uint32_t* t = d->tss[i];
        k.cop[i] = (uint8_t)t[1]; k.aop[i] = (uint8_t)t[4];
        k.carg[i][1] = (uint8_t)t[2]; k.carg[i][2] = (uint8_t)t[3]; k.carg[i][0] = (uint8_t)t[26];
        k.aarg[i][1] = (uint8_t)t[5]; k.aarg[i][2] = (uint8_t)t[6]; k.aarg[i][0] = (uint8_t)t[27];
        k.result[i] = (uint8_t)(t[28] == 5 ? 5 : 1);
        k.proj[i] = (t[24] & 256) != 0;
        uint32_t o = d->tex[i];
        k.kind[i] = o ? (uint8_t)(((Tex*)com_host(o))->kind == 1 ? 3 : ((Tex*)com_host(o))->kind == 2 ? 4 : 2) : 0;
    }
    uint32_t tf = d->rs[60], fc = d->rs[34];
    float c[12] = {((tf >> 16) & 255) / 255.f, ((tf >> 8) & 255) / 255.f, (tf & 255) / 255.f, ((tf >> 24) & 255) / 255.f,
                   ((fc >> 16) & 255) / 255.f, ((fc >> 8) & 255) / 255.f, (fc & 255) / 255.f, 1,
                   0, 1, 0.5f, 4};
    ff_const(1, PC_TF, c, 3);
    std::string key((const char*)&k, sizeof k);
    auto it = g_ffp_ps.find(key);
    if (it != g_ffp_ps.end()) return it->second;
    uint32_t id = create_ffp_shader(1, build_ps(k));
    g_ffp_ps[key] = id;
    char ops[160] = "";
    for (int i = 0; i < k.nstages; ++i)
        snprintf(ops + strlen(ops), sizeof ops - strlen(ops), " [%u:%u/%u %02x,%02x a%02x,%02x t%u]", i, k.cop[i], k.aop[i],
                 k.carg[i][1], k.carg[i][2], k.aarg[i][1], k.aarg[i][2], k.kind[i]);
    log8("[ffp] pixel shader %u: %u stages%s specular %u fog %u", id, k.nstages, ops, k.specular, k.fog);
    return id;
}
} // namespace
