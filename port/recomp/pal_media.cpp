// World Racing's videos (.wmv) and music (.wma) on native hosts: DirectShow's multimedia streaming
// (CLSID_AMMultiMediaStream, CLSID_AMAudioData) and the bits of DirectDraw 1 its video player needs, over an own ASF
// reader and FFmpeg's WMV2 / WMA decoders (libavcodec only, as the Switch build has no libavformat).
//
// How the game uses it (mbwr_pc.exe):
// - video player 0x4c1c40: DirectDrawCreate, AMMultiMediaStream with the primary video stream on that DirectDraw and the
//   primary audio stream with the default renderer, OpenFile, a 32-bit system-memory surface + IDirectDrawStreamSample;
//   per frame sample->Update (blocks until the frame is due), surface Lock, copy into a D3D texture, draw. The sound
//   track goes to the PAL mixer here (pal_media_mix).
// - music thread 0x4c9440 / 0x4c7b60: AMMultiMediaStream with the primary audio stream only, OpenFile(RUN|NOCLOCK),
//   IAudioData with an 8 KB buffer, IAudioStreamSample; Update fills the buffer with PCM (as fast as asked), GetInfo
//   reports the bytes, the game streams them into its own DirectSound buffer.
#include "pal_com.h"
#include "pal_fs.h"
#include "pal_sound.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef FNV_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}
#endif

namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))
const uint32_t MS_S_ENDOFSTREAM = 0x00040003u, MS_E_NOSTREAM = 0x8004040Au;

void mlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void mlog(const char* fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    size_t n = strlen(b);
    b[n] = 10; b[n + 1] = 0;
    fnv_host_log(b);
}

// ---- ASF ------------------------------------------------------------------------------------------------------------
struct AsfStream
{
    int num = 0;
    bool video = false;
    uint32_t tag = 0, channels = 0, rate = 0, block_align = 0, byte_rate = 0, bits = 0;   // audio (WAVEFORMATEX)
    uint32_t width = 0, height = 0, fourcc = 0;                                           // video (BITMAPINFOHEADER)
    std::vector<uint8_t> extra;
};
struct AsfPacket { int stream; uint32_t pts_ms; bool key; std::vector<uint8_t> data; };

uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint64_t rd64(const uint8_t* p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
bool guid_is(const uint8_t* g, uint32_t d1) { return rd32(g) == d1; }   // the first word tells the ASF objects apart

struct Asf
{
    PalFile* f = nullptr;
    uint64_t data_pos = 0, packets = 0, next = 0;
    uint32_t packet_size = 0, preroll = 0;
    double duration = 0;                              // seconds
    std::vector<AsfStream> streams;
    struct Part { uint32_t obj = ~0u, size = 0, got = 0, pts = 0; bool key = false; std::vector<uint8_t> buf; };
    std::map<int, Part> part;
    std::deque<AsfPacket> ready;
    std::vector<uint8_t> pk;

    ~Asf() { if (f) pal_fs_close(f); }
    const AsfStream* stream(bool video) const
    {
        for (const AsfStream& s : streams)
            if (s.video == video) return &s;
        return nullptr;
    }
    bool open(const std::string& path)
    {
        f = pal_fs_open(path.c_str(), "rb");
        if (!f) return false;
        uint8_t h[30];
        if (pal_fs_read(h, 30, f) != 30 || !guid_is(h, 0x75B22630u)) return false;
        uint64_t hsize = rd64(h + 16);
        if (hsize < 30 || hsize > (16u << 20)) return false;
        std::vector<uint8_t> hd(hsize - 30);
        if (pal_fs_read(hd.data(), hd.size(), f) != hd.size()) return false;
        size_t o = 0;
        while (o + 24 <= hd.size())
        {
            const uint8_t* g = &hd[o];
            uint64_t sz = rd64(g + 16);
            if (sz < 24 || o + sz > hd.size()) break;
            const uint8_t* b = g + 24;
            if (guid_is(g, 0x8CABDCA1u) && sz >= 24 + 80)
            {                                                                  // file properties
                packets = rd64(b + 32);
                uint64_t play = rd64(b + 40);
                preroll = (uint32_t)rd64(b + 56);
                packet_size = rd32(b + 68);
                duration = play / 1e7 - preroll / 1000.0;
            }
            else if (guid_is(g, 0xB7DC0791u) && sz >= 24 + 54)
            {                                                                  // stream properties
                AsfStream st;
                uint32_t tl = rd32(b + 40);
                st.num = rd16(b + 48) & 0x7f;
                const uint8_t* ts = b + 54;
                if (54 + tl > sz - 24) { o += sz; continue; }
                if (guid_is(b, 0xF8699E40u) && tl >= 16)
                {
                    st.tag = rd16(ts); st.channels = rd16(ts + 2); st.rate = rd32(ts + 4); st.byte_rate = rd32(ts + 8);
                    st.block_align = rd16(ts + 12); st.bits = rd16(ts + 14);
                    uint32_t cb = tl >= 18 ? rd16(ts + 16) : 0;
                    if (18 + cb <= tl) st.extra.assign(ts + 18, ts + 18 + cb);
                    streams.push_back(st);
                }
                else if (guid_is(b, 0xBC19EFC0u) && tl >= 11 + 40)
                {
                    st.video = true;
                    st.width = rd32(ts); st.height = rd32(ts + 4);
                    const uint8_t* bi = ts + 11;
                    uint32_t bsize = rd32(bi);
                    st.fourcc = rd32(bi + 16);
                    if (bsize > 40 && 11 + bsize <= tl) st.extra.assign(bi + 40, bi + bsize);
                    streams.push_back(st);
                }
            }
            o += sz;
        }
        data_pos = hsize + 50;                                                 // data object header: 24 + 16 + 8 + 2
        if (!packet_size || streams.empty()) return false;
        pk.resize(packet_size);
        return true;
    }
    void seek_start()
    {
        next = 0;
        part.clear();
        ready.clear();
    }
    void emit(int stream, uint32_t pts, bool key, const uint8_t* p, size_t n)
    {
        AsfPacket a{stream, pts > preroll ? pts - preroll : 0, key, std::vector<uint8_t>(p, p + n)};
        ready.push_back(std::move(a));
    }
    // one data packet into `ready`; false at the end
    bool read_packet()
    {
        if (next >= packets) return false;
        if (pal_fs_seek(f, (int64_t)(data_pos + next * packet_size), 0) != 0) return false;
        if (pal_fs_read(pk.data(), packet_size, f) != packet_size) return false;
        ++next;
        const uint8_t* p = pk.data();
        const uint8_t* end = p + packet_size;
        if (p[0] & 0x80) p += 1 + (p[0] & 0x0f);                               // error correction data
        if (p + 2 > end) return true;
        uint8_t flags = p[0], prop = p[1];
        p += 2;
        auto rd = [&](int type) -> uint32_t {
            uint32_t v = 0;
            switch (type & 3)
            {
            case 1: v = p < end ? p[0] : 0; p += 1; break;
            case 2: v = p + 2 <= end ? rd16(p) : 0; p += 2; break;
            case 3: v = p + 4 <= end ? rd32(p) : 0; p += 4; break;
            default: break;
            }
            return v;
        };
        uint32_t plen = rd(flags >> 5);
        rd(flags >> 1);                                                        // sequence
        uint32_t padding = rd(flags >> 3);
        p += 6;                                                                // send time, duration
        const uint8_t* pend = pk.data() + (plen && plen <= packet_size ? plen : packet_size);
        if (plen && plen < packet_size) padding = 0;                           // the rest of the packet is padding then
        bool multiple = flags & 1;
        int n = 1, len_type = 2;
        if (multiple && p < end) { n = p[0] & 0x3f; len_type = p[0] >> 6; ++p; }
        for (int i = 0; i < n && p < pend; ++i)
        {
            int sn = p[0] & 0x7f;
            bool key = p[0] & 0x80;
            ++p;
            uint32_t obj = rd(prop >> 4), off = rd(prop >> 2), rep = rd(prop);
            uint32_t osize = 0, pts = 0;
            const uint8_t* r = p;
            p += rep;
            if (rep >= 8) { osize = rd32(r); pts = rd32(r + 4); }
            uint32_t len;
            if (multiple) len = rd(len_type);
            else len = (uint32_t)(pend - p) > padding ? (uint32_t)(pend - p) - padding : 0;
            if (p + len > end) len = (uint32_t)(end - p);
            if (rep == 1)
            {                                                                  // compressed: sub-payloads, each a whole object
                uint32_t t = off;
                uint8_t delta = r[0];
                const uint8_t* q = p;
                while (q < p + len)
                {
                    uint32_t l = q[0];
                    ++q;
                    if (q + l > p + len) break;
                    emit(sn, t, key, q, l);
                    t += delta;
                    q += l;
                }
            }
            else if (rep >= 8)
            {
                Part& pa = part[sn];
                if (pa.obj != obj || off == 0)
                {
                    pa.obj = obj; pa.size = osize; pa.got = 0; pa.pts = pts; pa.key = key;
                    pa.buf.assign(osize, 0);
                }
                if (off + len <= pa.buf.size()) { memcpy(&pa.buf[off], p, len); pa.got += len; }
                if (pa.size && pa.got >= pa.size)
                {
                    emit(sn, pa.pts, pa.key, pa.buf.data(), pa.size);
                    pa.obj = ~0u;
                    pa.got = 0;
                }
            }
            p += len;
        }
        return true;
    }
    bool get(AsfPacket& out)
    {
        while (ready.empty())
            if (!read_packet()) return false;
        out = std::move(ready.front());
        ready.pop_front();
        return true;
    }
};

// ---- the video's sound into the mixer ------------------------------------------------------------------------------
std::mutex g_amx;
std::vector<float> g_pcm;           // interleaved stereo at g_rate
size_t g_pcm_at = 0;
double g_frac = 0;
uint32_t g_rate = 0;
const void* g_owner = nullptr;

void pcm_reset(const void* owner, uint32_t rate)
{
    std::lock_guard<std::mutex> lk(g_amx);
    g_pcm.clear(); g_pcm_at = 0; g_frac = 0; g_rate = rate; g_owner = owner;
}
void pcm_stop(const void* owner)
{
    std::lock_guard<std::mutex> lk(g_amx);
    if (g_owner == owner) { g_owner = nullptr; g_pcm.clear(); g_pcm_at = 0; }
}

#ifdef FNV_HAVE_FFMPEG
// decoded audio as interleaved stereo float
void frame_stereo(const AVFrame* fr, std::vector<float>& out)
{
    int ch = fr->ch_layout.nb_channels;
    if (ch < 1) return;
    size_t base = out.size();
    out.resize(base + (size_t)fr->nb_samples * 2);
    for (int i = 0; i < fr->nb_samples; ++i)
    {
        float l = 0, r = 0;
        switch (fr->format)
        {
        case AV_SAMPLE_FMT_FLTP: l = ((const float*)fr->extended_data[0])[i]; r = ch > 1 ? ((const float*)fr->extended_data[1])[i] : l; break;
        case AV_SAMPLE_FMT_FLT: l = ((const float*)fr->extended_data[0])[i * ch]; r = ch > 1 ? ((const float*)fr->extended_data[0])[i * ch + 1] : l; break;
        case AV_SAMPLE_FMT_S16P: l = ((const int16_t*)fr->extended_data[0])[i] / 32768.f; r = ch > 1 ? ((const int16_t*)fr->extended_data[1])[i] / 32768.f : l; break;
        case AV_SAMPLE_FMT_S16: l = ((const int16_t*)fr->extended_data[0])[i * ch] / 32768.f; r = ch > 1 ? ((const int16_t*)fr->extended_data[0])[i * ch + 1] / 32768.f : l; break;
        default: break;
        }
        out[base + 2 * i] = l;
        out[base + 2 * i + 1] = r;
    }
}

AVCodecContext* open_audio(const AsfStream& st)
{
    AVCodecID id = st.tag == 0x161 ? AV_CODEC_ID_WMAV2 : st.tag == 0x160 ? AV_CODEC_ID_WMAV1 : st.tag == 0x162 ? AV_CODEC_ID_WMAPRO : AV_CODEC_ID_NONE;
    const AVCodec* c = avcodec_find_decoder(id);
    if (!c) return nullptr;
    AVCodecContext* ctx = avcodec_alloc_context3(c);
    ctx->sample_rate = (int)st.rate;
    av_channel_layout_default(&ctx->ch_layout, (int)st.channels);
    ctx->block_align = (int)st.block_align;
    ctx->bit_rate = (int64_t)st.byte_rate * 8;
    ctx->bits_per_coded_sample = (int)st.bits;
    ctx->extradata = (uint8_t*)av_mallocz(st.extra.size() + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(ctx->extradata, st.extra.data(), st.extra.size());
    ctx->extradata_size = (int)st.extra.size();
    if (avcodec_open2(ctx, c, nullptr) < 0) { avcodec_free_context(&ctx); return nullptr; }
    return ctx;
}
AVCodecContext* open_video(const AsfStream& st)
{
    AVCodecID id = st.fourcc == 0x32564D57u ? AV_CODEC_ID_WMV2 : st.fourcc == 0x31564D57u ? AV_CODEC_ID_WMV1 :
                   st.fourcc == 0x33564D57u ? AV_CODEC_ID_WMV3 : AV_CODEC_ID_NONE;
    const AVCodec* c = avcodec_find_decoder(id);
    if (!c) return nullptr;
    AVCodecContext* ctx = avcodec_alloc_context3(c);
    ctx->width = (int)st.width;
    ctx->height = (int)st.height;
    ctx->codec_tag = st.fourcc;
    ctx->extradata = (uint8_t*)av_mallocz(st.extra.size() + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(ctx->extradata, st.extra.data(), st.extra.size());
    ctx->extradata_size = (int)st.extra.size();
    ctx->thread_count = 1;
    if (avcodec_open2(ctx, c, nullptr) < 0) { avcodec_free_context(&ctx); return nullptr; }
    return ctx;
}
// audio object -> stereo float (block by block, as the WMA decoders take one block per packet)
void decode_audio(AVCodecContext* c, AVPacket* pkt, AVFrame* fr, const AsfStream& st, const std::vector<uint8_t>& data,
                  std::vector<float>& out)
{
    size_t ba = st.block_align ? st.block_align : data.size();
    for (size_t o = 0; o + ba <= data.size(); o += ba)
    {
        av_packet_unref(pkt);
        if (av_new_packet(pkt, (int)ba) < 0) return;
        memcpy(pkt->data, data.data() + o, ba);
        if (avcodec_send_packet(c, pkt) < 0) continue;
        while (avcodec_receive_frame(c, fr) >= 0) { frame_stereo(fr, out); av_frame_unref(fr); }
    }
}
#endif

// ---- the streams -------------------------------------------------------------------------------------------------------
struct MMStream;
struct Surface { uint32_t w = 0, h = 0, pitch = 0, mem = 0, obj = 0; };
struct Media
{
    MMStream* mm;
    bool video;
    uint32_t obj = 0, ddraw = 0;
};
struct AudioData { uint32_t size = 0, buf = 0, actual = 0, obj = 0; uint8_t wfx[18] = {}; };
struct Sample { Media* ms; uint32_t obj = 0, surface = 0, audio = 0; };   // surface: Surface obj, audio: AudioData obj

struct MMStream
{
    uint32_t obj = 0;
    Media* vstream = nullptr;
    Media* astream = nullptr;
    bool audio_render = false;                    // the audio stream goes to the default renderer (video sound)
    Asf asf;
    bool opened = false, running = false, ended = false;
    std::chrono::steady_clock::time_point t0;
    std::string file;
    std::mutex mx;
#ifdef FNV_HAVE_FFMPEG
    AVCodecContext* vdec = nullptr;
    AVCodecContext* adec = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* fr = nullptr;
    AVFrame* pic = nullptr;
#endif
    std::deque<std::pair<uint32_t, int>> unused;    // (pts, -) placeholders
    std::vector<int16_t> music;                   // decoded music not yet handed out (interleaved s16)
    size_t music_at = 0;
    const AsfStream* ast = nullptr;
    const AsfStream* vst = nullptr;
    uint32_t frames = 0;
};

#ifdef FNV_HAVE_FFMPEG
// next packet of one kind; packets of the other stream are handled on the way (video sound -> mixer)
bool pull(MMStream* m, bool want_video, AsfPacket& out)
{
    AsfPacket p;
    while (m->asf.get(p))
    {
        bool is_video = m->vst && p.stream == m->vst->num;
        bool is_audio = m->ast && p.stream == m->ast->num;
        if (is_video && want_video) { out = std::move(p); return true; }
        if (is_audio && !want_video) { out = std::move(p); return true; }
        if (is_audio && m->audio_render && m->adec)
        {
            std::vector<float> pcm;
            decode_audio(m->adec, m->pkt, m->fr, *m->ast, p.data, pcm);
            std::lock_guard<std::mutex> lk(g_amx);
            if (g_owner == m)
            {
                if (g_pcm_at > 48000) { g_pcm.erase(g_pcm.begin(), g_pcm.begin() + g_pcm_at * 2); g_pcm_at = 0; }
                g_pcm.insert(g_pcm.end(), pcm.begin(), pcm.end());
            }
        }
    }
    return false;
}

// YUV 4:2:0 -> 32-bit XRGB (BT.601 limited range)
void yuv_to_xrgb(const AVFrame* f, uint8_t* dst, uint32_t pitch, uint32_t w, uint32_t h)
{
    for (uint32_t y = 0; y < h && y < (uint32_t)f->height; ++y)
    {
        const uint8_t* Y = f->data[0] + y * f->linesize[0];
        const uint8_t* U = f->data[1] + (y / 2) * f->linesize[1];
        const uint8_t* V = f->data[2] + (y / 2) * f->linesize[2];
        uint32_t* o = (uint32_t*)(dst + y * pitch);
        for (uint32_t x = 0; x < w && x < (uint32_t)f->width; ++x)
        {
            int c = (Y[x] - 16) * 298, d = U[x / 2] - 128, e = V[x / 2] - 128;
            int r = (c + 409 * e + 128) >> 8, g = (c - 100 * d - 208 * e + 128) >> 8, b = (c + 516 * d + 128) >> 8;
            r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
            o[x] = 0xff000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
}
#endif

std::map<uint32_t, Surface*> g_surfaces;          // guest object -> surface

// ---- COM plumbing ------------------------------------------------------------------------------------------------------
void ok(FnvCpu& s, int n) { hret(s, 0, n); }
void addref_out(uint32_t out, uint32_t obj) { M32(out) = obj; if (obj) ++M32(obj + 8); }

MMStream* MM(FnvCpu& s) { return (MMStream*)com_host(A(0)); }
Media* MS(FnvCpu& s) { return (Media*)com_host(A(0)); }

ComClass* media_class(bool video);
ComClass* sample_class(bool video);

// IAMMultiMediaStream
void mm_qi(FnvCpu& s)
{
    uint32_t d1 = M32(A(1));
    if (d1 == 0xbebe595cu || d1 == 0xb502d1bdu || d1 == 0 || d1 == 0x00000000u) { addref_out(A(2), A(0)); RET(0, 3); }
    M32(A(2)) = 0;
    RET(0x80004002u, 3);
}
void mm_GetMediaStream(FnvCpu& s)
{
    MMStream* m = MM(s);
    uint32_t d1 = M32(A(1));
    Media* st = d1 == 0xa35ff56au ? m->vstream : d1 == 0xa35ff56bu ? m->astream : nullptr;
    if (!st) { M32(A(2)) = 0; RET(MS_E_NOSTREAM, 3); }
    addref_out(A(2), st->obj);
    RET(0, 3);
}
void mm_GetState(FnvCpu& s) { M32(A(1)) = MM(s)->running ? 1 : 0; RET(0, 2); }
void mm_SetState(FnvCpu& s)
{
    MMStream* m = MM(s);
    bool run = A(1) == 1;
    if (run && !m->running)
    {
        m->t0 = std::chrono::steady_clock::now();
        if (m->audio_render && m->ast) pcm_reset(m, m->ast->rate);
    }
    if (!run && m->running) pcm_stop(m);
    m->running = run;
    RET(0, 2);
}
void mm_GetTime(FnvCpu& s)
{
    MMStream* m = MM(s);
    double t = m->running ? std::chrono::duration<double>(std::chrono::steady_clock::now() - m->t0).count() : 0;
    uint64_t v = (uint64_t)(t * 1e7);
    M32(A(1)) = (uint32_t)v; M32(A(1) + 4) = (uint32_t)(v >> 32);
    RET(0, 2);
}
void mm_GetDuration(FnvCpu& s)
{
    MMStream* m = MM(s);
    uint64_t v = (uint64_t)(m->asf.duration * 1e7);
    M32(A(1)) = (uint32_t)v; M32(A(1) + 4) = (uint32_t)(v >> 32);
    RET(m->opened ? 0 : 1, 2);
}
void mm_Seek(FnvCpu& s)
{
    MMStream* m = MM(s);
    uint64_t t = A(1) | (uint64_t)A(2) << 32;
    if (t == 0 && m->opened)
    {                                                  // back to the start (looping music)
        m->asf.seek_start();
        m->music.clear(); m->music_at = 0; m->ended = false;
#ifdef FNV_HAVE_FFMPEG
        if (m->adec) avcodec_flush_buffers(m->adec);
        if (m->vdec) avcodec_flush_buffers(m->vdec);
#endif
        m->t0 = std::chrono::steady_clock::now();
    }
    RET(0, 3);
}
void mm_GetEndOfStreamEventHandle(FnvCpu& s) { M32(A(1)) = 0; RET(0x80004001u, 2); }
void mm_Initialize(FnvCpu& s) { RET(0, 4); }
void mm_GetFilterGraph(FnvCpu& s) { M32(A(1)) = 0; RET(0, 2); }
void mm_AddMediaStream(FnvCpu& s)
{
    MMStream* m = MM(s);
    uint32_t d1 = A(2) ? M32(A(2)) : 0, flags = A(3), out = A(4);
    bool video = d1 == 0xa35ff56au;
    if (d1 != 0xa35ff56au && d1 != 0xa35ff56bu) RET(0x80070057u, 5);
    Media* st = new Media{m, video};
    st->obj = com_new(media_class(video), st);
    if (video) { st->ddraw = A(1); m->vstream = st; }
    else { m->astream = st; m->audio_render = (flags & 1) != 0; }   // AMMSF_ADDDEFAULTRENDERER
    if (out) addref_out(out, st->obj);
    RET(0, 5);
}
std::string wide_path(uint32_t w)
{
    std::string p;
    for (uint32_t a = w; M16(a); a += 2) { uint16_t c = M16(a); p += (char)(c == '\\' ? '/' : c < 256 ? c : '?'); }
    return p;
}
void mm_OpenFile(FnvCpu& s)
{
    MMStream* m = MM(s);
    m->file = wide_path(A(1));
    uint32_t flags = A(2);
    if (!m->asf.open(m->file)) { mlog("[media] cannot open %s", m->file.c_str()); RET(0x80070002u, 3); }
    m->opened = true;
    m->vst = m->vstream ? m->asf.stream(true) : nullptr;
    m->ast = m->astream ? m->asf.stream(false) : nullptr;
#ifdef FNV_HAVE_FFMPEG
    m->pkt = av_packet_alloc();
    m->fr = av_frame_alloc();
    m->pic = av_frame_alloc();
    if (m->ast) m->adec = open_audio(*m->ast);
    if (m->vst) m->vdec = open_video(*m->vst);
#endif
    mlog("[media] %s: %.1f s, video %s, audio %s%s", m->file.c_str(), m->asf.duration,
         m->vst ? (m->vstream && m->vst ? "yes" : "-") : "-", m->ast ? "yes" : "-", m->audio_render ? " (to the mixer)" : "");
    if (flags & 8) { m->running = true; m->t0 = std::chrono::steady_clock::now(); }   // AMMSF_RUN
    RET(0, 3);
}
ComClass* mm_class()
{
    static ComClass* c = com_class_custom("IAMMultiMediaStream", {
        {"QueryInterface", 12, mm_qi}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"GetInformation", 12, [](FnvCpu& s) { if (A(1)) M32(A(1)) = 0; if (A(2)) M32(A(2)) = 0; ok(s, 3); }},
        {"GetMediaStream", 12, mm_GetMediaStream}, {"EnumMediaStreams", 12, [](FnvCpu& s) { hret(s, 1, 3); }},
        {"GetState", 8, mm_GetState}, {"SetState", 8, mm_SetState}, {"GetTime", 8, mm_GetTime},
        {"GetDuration", 8, mm_GetDuration}, {"Seek", 12, mm_Seek}, {"GetEndOfStreamEventHandle", 8, mm_GetEndOfStreamEventHandle},
        {"Initialize", 16, mm_Initialize}, {"GetFilterGraph", 8, mm_GetFilterGraph}, {"GetFilter", 8, mm_GetFilterGraph},
        {"AddMediaStream", 20, mm_AddMediaStream}, {"OpenFile", 12, mm_OpenFile},
        {"OpenMoniker", 16, [](FnvCpu& s) { hret(s, 0x80004001u, 4); }}, {"Render", 8, [](FnvCpu& s) { ok(s, 2); }}});
    return c;
}

// IMediaStream + IDirectDrawMediaStream / IAudioMediaStream
void ms_qi(FnvCpu& s)
{
    Media* st = MS(s);
    uint32_t d1 = M32(A(1));
    bool ok_ = d1 == 0 || d1 == 0xb502d1bcu || (st->video && d1 == 0xf4104fceu) || (!st->video && d1 == 0xf7537560u);
    if (ok_) { addref_out(A(2), A(0)); RET(0, 3); }
    M32(A(2)) = 0;
    RET(0x80004002u, 3);
}
void ms_GetMultiMediaStream(FnvCpu& s) { addref_out(A(1), MS(s)->mm->obj); RET(0, 2); }
void ms_GetInformation(FnvCpu& s)
{
    Media* st = MS(s);
    if (A(1)) { uint32_t g = A(1); M32(g) = st->video ? 0xa35ff56au : 0xa35ff56bu; M16(g + 4) = 0x9fda; M16(g + 6) = 0x11d0;
                M32(g + 8) = 0xc0008f8fu; M32(g + 12) = 0x9d18d94fu; }
    if (A(2)) M32(A(2)) = 0;                                                   // STREAMTYPE_READ
    RET(0, 3);
}
// DDSURFACEDESC of the video: 32-bit XRGB, the movie's size
void video_ddsd(MMStream* m, uint32_t d)
{
    memset(gbuf(d + 4), 0, 104);
    M32(d) = 108;
    M32(d + 4) = 0x1007;                                                       // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    M32(d + 8) = m->vst ? m->vst->height : 480;
    M32(d + 12) = m->vst ? m->vst->width : 640;
    M32(d + 72) = 32; M32(d + 76) = 0x40; M32(d + 84) = 32;
    M32(d + 88) = 0xff0000; M32(d + 92) = 0xff00; M32(d + 96) = 0xff;
    M32(d + 104) = 0x800;                                                      // DDSCAPS_SYSTEMMEMORY
}
void vs_GetFormat(FnvCpu& s)
{
    Media* st = MS(s);
    if (A(1)) video_ddsd(st->mm, A(1));
    if (A(2)) M32(A(2)) = 0;
    if (A(3)) video_ddsd(st->mm, A(3));
    if (A(4)) M32(A(4)) = 0;
    RET(0, 5);
}
void vs_CreateSample(FnvCpu& s)
{
    Media* st = MS(s);
    Sample* sm = new Sample{st};
    sm->surface = A(1);
    if (sm->surface) ++M32(sm->surface + 8);
    sm->obj = com_new(sample_class(true), sm);
    M32(A(4)) = sm->obj;
    RET(0, 5);
}
void vs_GetTimePerFrame(FnvCpu& s) { M32(A(1)) = 333333; M32(A(1) + 4) = 0; RET(0, 2); }
void as_GetFormat(FnvCpu& s)
{
    Media* st = MS(s);
    uint32_t w = A(1);
    const AsfStream* a = st->mm->ast;
    uint32_t ch = 2, rate = a ? a->rate : 44100;
    M16(w) = 1; M16(w + 2) = (uint16_t)ch; M32(w + 4) = rate; M32(w + 8) = rate * ch * 2; M16(w + 12) = (uint16_t)(ch * 2);
    M16(w + 14) = 16; M16(w + 16) = 0;
    RET(st->mm->opened ? 0 : MS_E_NOSTREAM, 2);
}
void as_CreateSample(FnvCpu& s)
{
    Media* st = MS(s);
    Sample* sm = new Sample{st};
    sm->audio = A(1);
    if (sm->audio) ++M32(sm->audio + 8);
    sm->obj = com_new(sample_class(false), sm);
    M32(A(3)) = sm->obj;
    RET(0, 4);
}
ComClass* media_class(bool video)
{
    static ComClass* cv = com_class_custom("IDirectDrawMediaStream", {
        {"QueryInterface", 12, ms_qi}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"GetMultiMediaStream", 8, ms_GetMultiMediaStream}, {"GetInformation", 12, ms_GetInformation},
        {"SetSameFormat", 12, [](FnvCpu& s) { ok(s, 3); }}, {"AllocateSample", 12, [](FnvCpu& s) { hret(s, 0x80004001u, 3); }},
        {"CreateSharedSample", 16, [](FnvCpu& s) { hret(s, 0x80004001u, 4); }}, {"SendEndOfStream", 8, [](FnvCpu& s) { ok(s, 2); }},
        {"GetFormat", 20, vs_GetFormat}, {"SetFormat", 12, [](FnvCpu& s) { ok(s, 3); }},
        {"GetDirectDraw", 8, [](FnvCpu& s) { addref_out(A(1), MS(s)->ddraw); ok(s, 2); }},
        {"SetDirectDraw", 8, [](FnvCpu& s) { MS(s)->ddraw = A(1); ok(s, 2); }},
        {"CreateSample", 20, vs_CreateSample}, {"GetTimePerFrame", 8, vs_GetTimePerFrame}});
    static ComClass* ca = com_class_custom("IAudioMediaStream", {
        {"QueryInterface", 12, ms_qi}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"GetMultiMediaStream", 8, ms_GetMultiMediaStream}, {"GetInformation", 12, ms_GetInformation},
        {"SetSameFormat", 12, [](FnvCpu& s) { ok(s, 3); }}, {"AllocateSample", 12, [](FnvCpu& s) { hret(s, 0x80004001u, 3); }},
        {"CreateSharedSample", 16, [](FnvCpu& s) { hret(s, 0x80004001u, 4); }}, {"SendEndOfStream", 8, [](FnvCpu& s) { ok(s, 2); }},
        {"GetFormat", 8, as_GetFormat}, {"SetFormat", 8, [](FnvCpu& s) { ok(s, 2); }}, {"CreateSample", 16, as_CreateSample}});
    return video ? cv : ca;
}

// IStreamSample + IDirectDrawStreamSample / IAudioStreamSample
Sample* SM(FnvCpu& s) { return (Sample*)com_host(A(0)); }
std::atomic<int64_t> g_video_ms{-100000};     // when a video frame was last asked for (pal_media_video_playing)
int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void video_update(FnvCpu& s, Sample* sm)
{
    g_video_ms = now_ms();
    MMStream* m = sm->ms->mm;
#ifdef FNV_HAVE_FFMPEG
    if (!m->vdec || m->ended) RET(MS_S_ENDOFSTREAM, 5);
    if (!m->running) { m->running = true; m->t0 = std::chrono::steady_clock::now(); if (m->audio_render && m->ast) pcm_reset(m, m->ast->rate); }
    for (;;)
    {
        AsfPacket p;
        if (!pull(m, true, p)) { m->ended = true; RET(MS_S_ENDOFSTREAM, 5); }
        av_packet_unref(m->pkt);
        if (av_new_packet(m->pkt, (int)p.data.size()) < 0) continue;
        memcpy(m->pkt->data, p.data.data(), p.data.size());
        if (avcodec_send_packet(m->vdec, m->pkt) < 0) continue;
        if (avcodec_receive_frame(m->vdec, m->pic) < 0) continue;
        double due = p.pts_ms / 1000.0;
        double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - m->t0).count();
        if (due < now - 0.1) { av_frame_unref(m->pic); continue; }            // late: drop it
        if (due > now) std::this_thread::sleep_for(std::chrono::duration<double>(due - now));
        auto it = g_surfaces.find(sm->surface);
        if (it != g_surfaces.end() && it->second->mem)
        {
            Surface* sf = it->second;
            yuv_to_xrgb(m->pic, (uint8_t*)gbuf(sf->mem), sf->pitch, sf->w, sf->h);
        }
        av_frame_unref(m->pic);
        ++m->frames;
        RET(0, 5);
    }
#else
    (void)m;
    RET(MS_S_ENDOFSTREAM, 5);
#endif
}
void audio_update(FnvCpu& s, Sample* sm)
{
    MMStream* m = sm->ms->mm;
    AudioData* ad = sm->audio ? (AudioData*)com_host(sm->audio) : nullptr;
    if (!ad || !ad->buf) RET(0x80004003u, 5);
    uint32_t want = ad->size / 4 * 4, got = 0;
#ifdef FNV_HAVE_FFMPEG
    while (got < want)
    {
        if (m->music_at * 2 < m->music.size())
        {
            size_t avail = m->music.size() * 2 - m->music_at * 2 * 2;   // bytes
            size_t n = std::min<size_t>(avail, want - got);
            memcpy(gbuf(ad->buf + got), (const uint8_t*)m->music.data() + m->music_at * 2 * 2, n);
            got += (uint32_t)n;
            m->music_at += n / 4;
            continue;
        }
        m->music.clear(); m->music_at = 0;
        AsfPacket p;
        if (!m->adec || !pull(m, false, p)) break;
        std::vector<float> pcm;
        decode_audio(m->adec, m->pkt, m->fr, *m->ast, p.data, pcm);
        m->music.resize(pcm.size());
        for (size_t i = 0; i < pcm.size(); ++i)
        {
            float v = pcm[i] * 32767.f;
            m->music[i] = (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : (int)v);
        }
    }
#endif
    ad->actual = got;
    RET(got ? 0 : MS_S_ENDOFSTREAM, 5);
}
void sm_Update(FnvCpu& s)
{
    Sample* sm = SM(s);
    std::lock_guard<std::mutex> lk(sm->ms->mm->mx);
    if (sm->ms->video) return video_update(s, sm);
    return audio_update(s, sm);
}
ComClass* sample_class(bool video)
{
    static ComClass* cv = com_class_custom("IDirectDrawStreamSample", {
        {"QueryInterface", 12, [](FnvCpu& s) { addref_out(A(2), A(0)); ok(s, 3); }}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"GetMediaStream", 8, [](FnvCpu& s) { addref_out(A(1), SM(s)->ms->obj); ok(s, 2); }},
        {"GetSampleTimes", 16, [](FnvCpu& s) { for (int i = 1; i <= 3; ++i) if (A(i)) { M32(A(i)) = 0; M32(A(i) + 4) = 0; } ok(s, 4); }},
        {"SetSampleTimes", 12, [](FnvCpu& s) { ok(s, 3); }}, {"Update", 20, sm_Update},
        {"CompletionStatus", 12, [](FnvCpu& s) { ok(s, 3); }},
        {"GetSurface", 12, [](FnvCpu& s) { addref_out(A(1), SM(s)->surface); ok(s, 3); }},
        {"SetRect", 8, [](FnvCpu& s) { ok(s, 2); }}});
    static ComClass* ca = com_class_custom("IAudioStreamSample", {
        {"QueryInterface", 12, [](FnvCpu& s) { addref_out(A(2), A(0)); ok(s, 3); }}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"GetMediaStream", 8, [](FnvCpu& s) { addref_out(A(1), SM(s)->ms->obj); ok(s, 2); }},
        {"GetSampleTimes", 16, [](FnvCpu& s) { for (int i = 1; i <= 3; ++i) if (A(i)) { M32(A(i)) = 0; M32(A(i) + 4) = 0; } ok(s, 4); }},
        {"SetSampleTimes", 12, [](FnvCpu& s) { ok(s, 3); }}, {"Update", 20, sm_Update},
        {"CompletionStatus", 12, [](FnvCpu& s) { ok(s, 3); }},
        {"GetAudioData", 8, [](FnvCpu& s) { addref_out(A(1), SM(s)->audio); ok(s, 2); }}});
    return video ? cv : ca;
}

// IAudioData (CLSID_AMAudioData)
AudioData* AD(FnvCpu& s) { return (AudioData*)com_host(A(0)); }
ComClass* audiodata_class()
{
    static ComClass* c = com_class_custom("IAudioData", {
        {"QueryInterface", 12, [](FnvCpu& s) { addref_out(A(2), A(0)); ok(s, 3); }}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"SetBuffer", 16, [](FnvCpu& s) { AudioData* a = AD(s); a->size = A(1); a->buf = A(2); a->actual = 0; ok(s, 4); }},
        {"GetInfo", 16, [](FnvCpu& s) { AudioData* a = AD(s); if (A(1)) M32(A(1)) = a->size; if (A(2)) M32(A(2)) = a->buf;
                                         if (A(3)) M32(A(3)) = a->actual; ok(s, 4); }},
        {"SetActual", 8, [](FnvCpu& s) { AD(s)->actual = A(1); ok(s, 2); }},
        {"GetFormat", 8, [](FnvCpu& s) { memcpy(gbuf(A(1)), AD(s)->wfx, 18); ok(s, 2); }},
        {"SetFormat", 8, [](FnvCpu& s) { memcpy(AD(s)->wfx, gbuf(A(1)), 16); ok(s, 2); }}});
    return c;
}

// ---- DirectDraw 1: the video player's system-memory surface -----------------------------------------------------------
Surface* SF(FnvCpu& s) { auto it = g_surfaces.find(A(0)); return it == g_surfaces.end() ? nullptr : it->second; }
void sf_Lock(FnvCpu& s)
{
    Surface* sf = SF(s);
    uint32_t d = A(2);
    if (!sf || !d) RET(0x80070057u, 5);
    memset(gbuf(d + 4), 0, 104);
    M32(d) = 108;
    M32(d + 4) = 0x100f;                                                       // CAPS | HEIGHT | WIDTH | PITCH | PIXELFORMAT
    M32(d + 8) = sf->h; M32(d + 12) = sf->w; M32(d + 16) = sf->pitch; M32(d + 36) = sf->mem;
    M32(d + 72) = 32; M32(d + 76) = 0x40; M32(d + 84) = 32;
    M32(d + 88) = 0xff0000; M32(d + 92) = 0xff00; M32(d + 96) = 0xff; M32(d + 104) = 0x840;
    RET(0, 5);
}
void sf_GetSurfaceDesc(FnvCpu& s)
{
    Surface* sf = SF(s);
    uint32_t d = A(1);
    if (!sf) RET(0x80070057u, 2);
    memset(gbuf(d + 4), 0, 104);
    M32(d) = 108; M32(d + 4) = 0x100f; M32(d + 8) = sf->h; M32(d + 12) = sf->w; M32(d + 16) = sf->pitch;
    M32(d + 72) = 32; M32(d + 76) = 0x40; M32(d + 84) = 32;
    M32(d + 88) = 0xff0000; M32(d + 92) = 0xff00; M32(d + 96) = 0xff; M32(d + 104) = 0x840;
    RET(0, 2);
}
ComClass* surface_class()
{
    static ComClass* c = com_class_custom("IDirectDrawSurface", {
        {"QueryInterface", 12, [](FnvCpu& s) { addref_out(A(2), A(0)); ok(s, 3); }}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"AddAttachedSurface", 8, nullptr}, {"AddOverlayDirtyRect", 8, nullptr}, {"Blt", 24, nullptr}, {"BltBatch", 16, nullptr},
        {"BltFast", 24, nullptr}, {"DeleteAttachedSurface", 12, nullptr}, {"EnumAttachedSurfaces", 12, nullptr},
        {"EnumOverlayZOrders", 16, nullptr}, {"Flip", 12, nullptr}, {"GetAttachedSurface", 12, nullptr},
        {"GetBltStatus", 8, [](FnvCpu& s) { ok(s, 2); }}, {"GetCaps", 8, [](FnvCpu& s) { M32(A(1)) = 0x840; ok(s, 2); }},
        {"GetClipper", 8, nullptr}, {"GetColorKey", 12, nullptr}, {"GetDC", 8, nullptr},
        {"GetFlipStatus", 8, [](FnvCpu& s) { ok(s, 2); }}, {"GetOverlayPosition", 12, nullptr}, {"GetPalette", 8, nullptr},
        {"GetPixelFormat", 8, [](FnvCpu& s) { uint32_t p = A(1); M32(p) = 32; M32(p + 4) = 0x40; M32(p + 8) = 0; M32(p + 12) = 32;
                                               M32(p + 16) = 0xff0000; M32(p + 20) = 0xff00; M32(p + 24) = 0xff; M32(p + 28) = 0; ok(s, 2); }},
        {"GetSurfaceDesc", 8, sf_GetSurfaceDesc}, {"Initialize", 12, nullptr}, {"IsLost", 4, [](FnvCpu& s) { ok(s, 1); }},
        {"Lock", 20, sf_Lock}, {"ReleaseDC", 8, nullptr}, {"Restore", 4, [](FnvCpu& s) { ok(s, 1); }},
        {"SetClipper", 8, nullptr}, {"SetColorKey", 12, nullptr}, {"SetOverlayPosition", 12, nullptr},
        {"SetPalette", 8, nullptr}, {"Unlock", 8, [](FnvCpu& s) { ok(s, 2); }}, {"UpdateOverlay", 24, nullptr},
        {"UpdateOverlayDisplay", 8, nullptr}, {"UpdateOverlayZOrder", 12, nullptr}});
    return c;
}
void dd_CreateSurface(FnvCpu& s)
{
    uint32_t d = A(1);
    Surface* sf = new Surface;
    sf->w = (M32(d + 4) & 4) ? M32(d + 12) : 640;
    sf->h = (M32(d + 4) & 2) ? M32(d + 8) : 480;
    sf->pitch = sf->w * 4;
    sf->mem = gcalloc(sf->pitch * sf->h, 1);
    sf->obj = com_new(surface_class(), sf);
    g_surfaces[sf->obj] = sf;
    M32(A(2)) = sf->obj;
    RET(0, 4);
}
ComClass* ddraw_class()
{
    static ComClass* c = com_class_custom("IDirectDraw", {
        {"QueryInterface", 12, [](FnvCpu& s) { M32(A(2)) = 0; hret(s, 0x80004002u, 3); }}, {"AddRef", 4, nullptr},
        {"Release", 4, nullptr}, {"Compact", 4, nullptr}, {"CreateClipper", 16, nullptr}, {"CreatePalette", 20, nullptr},
        {"CreateSurface", 16, dd_CreateSurface}, {"DuplicateSurface", 12, nullptr}, {"EnumDisplayModes", 20, nullptr},
        {"EnumSurfaces", 20, nullptr}, {"FlipToGDISurface", 4, nullptr}, {"GetCaps", 12, nullptr},
        {"GetDisplayMode", 8, nullptr}, {"GetFourCCCodes", 12, nullptr}, {"GetGDISurface", 8, nullptr},
        {"GetMonitorFrequency", 8, nullptr}, {"GetScanLine", 8, nullptr}, {"GetVerticalBlankStatus", 8, nullptr},
        {"Initialize", 8, nullptr}, {"RestoreDisplayMode", 4, [](FnvCpu& s) { ok(s, 1); }},
        {"SetCooperativeLevel", 12, [](FnvCpu& s) { ok(s, 3); }}, {"SetDisplayMode", 16, [](FnvCpu& s) { ok(s, 4); }},
        {"WaitForVerticalBlank", 12, [](FnvCpu& s) { ok(s, 3); }}});
    return c;
}
void p_DirectDrawCreate(FnvCpu& s)
{
    if (A(1)) M32(A(1)) = com_new(ddraw_class(), nullptr);
    mlog("[media] DirectDrawCreate (from %08x)", M32(s.esp));
    RET(0, 3);
}
void p_DirectDrawCreateEx(FnvCpu& s) { if (A(1)) M32(A(1)) = 0; RET(0x80004005u, 4); }   // DirectDraw 7: not offered

const PalEntry kMedia[] = {{"DirectDrawCreate", p_DirectDrawCreate}, {"DirectDrawCreateEx", p_DirectDrawCreateEx},
                           {nullptr, nullptr}};
} // namespace

// CoCreateInstance: CLSID_AMMultiMediaStream, CLSID_AMAudioData; 0 for other classes
uint32_t pal_media_create(uint32_t clsid)
{
    uint32_t d1 = M32(clsid);
    static int n;
    if ((d1 == 0x49c47ce5u || d1 == 0xf2468580u) && n++ < 40) mlog("[media] CoCreateInstance %08x", d1);
    if (d1 == 0x49c47ce5u)
    {
        MMStream* m = new MMStream;
        m->obj = com_new(mm_class(), m);
        return m->obj;
    }
    if (d1 == 0xf2468580u)
    {
        AudioData* a = new AudioData;
        a->obj = com_new(audiodata_class(), a);
        return a->obj;
    }
    return 0;
}

const PalEntry* pal_media_entries() { return kMedia; }

// the video's sound, added to n stereo frames at PAL_AUDIO_RATE (mixer thread)
void pal_media_mix(float* out, uint32_t n)
{
    std::lock_guard<std::mutex> lk(g_amx);
    if (!g_owner || !g_rate) return;
    double step = (double)g_rate / PAL_AUDIO_RATE;
    size_t frames = g_pcm.size() / 2;
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_pcm_at + 1 >= frames) break;
        const float* a = &g_pcm[g_pcm_at * 2];
        float t = (float)g_frac;
        out[2 * i] += a[0] + (a[2] - a[0]) * t;
        out[2 * i + 1] += a[1] + (a[3] - a[1]) * t;
        g_frac += step;
        size_t adv = (size_t)g_frac;
        g_frac -= adv;
        g_pcm_at += adv;
    }
}

// a video is on screen (frames asked for in the last half second): the pad's buttons then skip it as keys
// (pal_input.cpp; World Racing reads only the keyboard while a video plays)
bool pal_media_video_playing() { return now_ms() - g_video_ms.load() < 500; }
