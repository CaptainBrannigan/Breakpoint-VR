// PHOENIX HUD CENSUS (phoenixcensus.h; 2026-12-23, a logging-only diagnostic). User: "We need to find the actual hud object and use
// those panels to populate our wrist screen". The research (analysis/hudobj_rl1..rl4.txt, hudobj_wg1/wg2.txt, ui_player2.txt; the
// Phoenix_* shader disassemblies) says:
//  - the HUD manager [GRB.exe+5B5D628] holds groups at +0x10 (u16 count +0x1A) and a group by handle at +0x28; a group's entries
//    at +0x3C (u16 count +0x46); entry -> player [entry+0x48] -> core [player+8] = one Phoenix movie (a full-screen 16:9 stage
//    drawing its own element). Core update GRB.exe+3E2A790; scene [core+0x3B0], root widget [scene+0x20] (world 4x4 +0x50, flags
//    +0x168 / +0x16C / +0x16E, size +0x220 / +0x224); the core's own rect: position +0x328 / +0x32C, size +0x318 / +0x31C, native
//    +0x320 / +0x324 (ints), state +0x3C8, play time +0x390 (changes = LIVE, as the hud watch tells it).
//  - the core's renderer is embedded at core+0x88: its render list [core+0x88+0x140] (partner +0x148; counters +0x150, stamps
//    +0x158..+0x170). A list: commands at [+0x10] (0x98 bytes each, count u32 +0x88), u16 indices at [+0x28] (count u32 +0x84),
//    vertices at [+0x40] (0x18 bytes: float3 position in UI-target pixels, BGRA u32, float2 uv; count u32 +0x80), change stamps
//    +0x60..+0x78. A command: +0x00 small vector of u32 soft-mask ids (count +0x08, data +0x10), +0x18 vector of 16-byte entries
//    (count +0x20), +0x58 mask chain, +0x60..+0x78 textures (by kind), +0x80 kind, +0x81 / +0x82 mask / stencil args, +0x83 (3 mask
//    begin, 5 end), +0x84 index count, +0x88 vertex count, +0x8C base vertex, +0x90 start index.
//  - D3D: one indexed draw per command, each core's run restarting start index / base vertex at 0 (bpvr_hud_draws.txt). Phoenix
//    VS cb5 = {World 4x4, ViewProj 4x4 @64, TextureWeights @128, AlphaTestThreshold @136, bUseHDR @140}, SV_Position.i =
//    dot(float4(v0, 1), cb5[4 + i]) (so the stored rows 4..7 ARE the clip rows); DistanceField PS cb6 (InnerColorAndSize,
//    OuterColorAndSize, offsets, Thickness / Gradients); soft masks: cb8 SoftMaskCount, cb9 SoftMaskParams0..3[8] (SV_Position
//    pixels), textures t3..t10; AlphaStencil PS writes the stencil masks.
// This census checks all of it live. One press = frame 0 (buffer uploads tracked only, so buffers mapped once a frame have a copy
// before the draws), then 3 Presents of draws:
//  D3D (hudeye.cpp's draw detours, suntiles.cpp's Map / Unmap / UpdateSubresource; inside a dlss::Guard) -> bpvr_phoenix_draws.txt:
//    every indexed draw into the UI target(s) and every draw with a Phoenix_* pixel shader, grouped by frame / context in recording
//    order, with its input assembler, constant buffers 5 / 6 / 8 / 9 (and their decoded CPU contents), the vertex bbox (raw and
//    through ViewProj into pixels), textures t0 / t3..t10, blend / depth-stencil / rasterizer state, and every Map / Unmap /
//    UpdateSubresource on the buffers these draws use.
//  game (stereo.cpp's frame callback, 3 game frames) -> bpvr_phoenix_cores.txt: every HUD-manager entry's core, scene, root,
//    both render lists (counts, stamps, the first 64 commands with their bboxes), the core bbox and the strings one level out.
//  bpvr.log: "phoenix census: core C (HUD #g/e) <-> ctx K run draws a..b: N/M commands match (list +0x140|+0x148), ViewProj ..."
// RULES: game memory is only READ (game::Read / ReadBytes, SEH-guarded); no game call, no write into GRB.exe's image, no new hook.
// The mapped pointers of large buffers are read (SEH-guarded) after their Unmap -- marked "mapped pointer" where used.

#include "phoenixcensus.h"

#include "dlss.h"
#include "game.h"
#include "hooks.h" // (2026-12-23, DELAYED CENSUS: the pad's RB at the start)
#include "hudeye.h"
#include "log.h"
#include "nvg.h"
#include "settings.h"

#include <d3d11_1.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bpvr::phoenixcensus {
namespace {

using game::Base;
using game::HostAddr;
using game::Read;
using game::ReadBytes;

constexpr unsigned kFrames = 3;                  // Presents of draws / game frames
constexpr unsigned kMaxDraws = 6000;             // draws recorded a census
constexpr size_t kMaxEvents = 200000;            // buffer events kept a census
constexpr size_t kMaxEventLines = 40000;         // ... written
constexpr UINT kSmallCopy = 64 * 1024;           // VB / IB copied whole at Unmap up to this; larger: the mapped pointer kept
constexpr UINT kCbCopyMax = 4096;                // constant buffers copied up to this size (Phoenix's: 144 / 64 / 16 / 512)
constexpr UINT kUpdateShadowMax = 4u << 20;      // UpdateSubresource patches kept for buffers up to this size
constexpr size_t kShadowBudget = 256u << 20;     // all copies together
constexpr unsigned kMaxCmdDetail = 64;           // commands listed per list
constexpr unsigned kMaxCmdMatch = 1024;          // commands read per list for the match
constexpr uintptr_t kHudMgrGlobal = 0x5B5D628;   // the HUD manager

void Addf(std::string& s, const char* fmt, ...)
{
    char b[1536];
    va_list a;
    va_start(a, fmt);
    const int n = vsnprintf(b, sizeof(b), fmt, a);
    va_end(a);
    if (n > 0)
        s.append(b, std::min<size_t>(static_cast<size_t>(n), sizeof(b) - 1));
}

// ---- state ----
std::atomic<bool> g_capturing{false}; // frames 0..3: uploads tracked
std::atomic<unsigned> g_frame{0};     // 0 warm-up (uploads only), 1..3 draws recorded
std::atomic<bool> g_busy{false};      // a census runs or is being written
std::atomic<bool> g_d3dDone{false}, g_gameDone{false}, g_gameReq{false};
std::atomic<unsigned> g_census{0};
std::atomic<unsigned> g_seq{0}; // draws and buffer events share it: one order
std::atomic<unsigned> g_drawsTaken{0};
std::atomic<long long> g_drawsDropped{0}, g_eventsDropped{0}, g_shadowOver{0};
std::atomic<unsigned> g_gameFramesSeen{0};

// CPU copies of the buffers (Unmap / UpdateSubresource while the census runs).
struct Shadow
{
    std::vector<unsigned char> bytes; // a copy from offset 0 (small buffers; UpdateSubresource patches)
    uintptr_t mapped = 0;             // the last mapped pointer (large buffers)
    UINT mappedSize = 0;
};
std::mutex g_shadowMutex;
std::unordered_map<ID3D11Resource*, Shadow> g_shadow;
size_t g_shadowBytes = 0;

struct Ev
{
    unsigned seq, frame;
    DWORD tid;
    void* ctx;
    char op; // 'M' Map, 'U' Unmap, 'W' UpdateSubresource
    ID3D11Resource* res;
    int type;
    UINT size, boxL, boxR;
    unsigned char first[32];
    unsigned firstN;
};
std::mutex g_evMutex;
std::vector<Ev> g_events;

struct DrawRec
{
    unsigned seq = 0, frame = 0;
    int slot = -1;
    void* ctx = nullptr;
    DWORD tid = 0;
    char kind = 0;
    unsigned count = 0, start = 0, inst = 0;
    int base = 0;
    ID3D11Resource* rt = nullptr;
    bool ui = false, phoenix = false;
    unsigned rtW = 0, rtH = 0;
    std::string psName;
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* ib = nullptr;
    ID3D11Buffer* cb[8] = {}; // VS 5 6 8 9, PS 5 6 8 9 (pointers only, no reference kept)
    bool haveVp = false;
    float viewProj[16] = {};
    bool haveRaw = false, havePx = false;
    float rawMin[3] = {}, rawMax[3] = {}, pxMin[2] = {}, pxMax[2] = {};
    std::string text;
};
std::mutex g_drawMutex;
std::vector<DrawRec> g_draws;

// Maps under way on this thread (their Unmap comes from the same thread).
struct Pending
{
    ID3D11Resource* res;
    uintptr_t data;
    UINT size;
    int type;
    unsigned census;
    bool whole; // copied whole at Unmap ("small" is an rpcndr.h macro)
};
constexpr int kPending = 8;
thread_local Pending t_pend[kPending] = {};
thread_local int t_nPend = 0;

// A buffer with a vertex / index / constant binding: its description.
bool WatchedBuffer(ID3D11Resource* res, D3D11_BUFFER_DESC* d)
{
    if (!res)
        return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return false;
    static_cast<ID3D11Buffer*>(res)->GetDesc(d);
    return (d->BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER)) != 0;
}

void AddEvent(char op, void* ctx, ID3D11Resource* res, int type, UINT size, UINT l, UINT r, const void* data, size_t dataN)
{
    Ev e{};
    e.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    e.frame = g_frame.load(std::memory_order_relaxed);
    e.tid = GetCurrentThreadId();
    e.ctx = ctx;
    e.op = op;
    e.res = res;
    e.type = type;
    e.size = size;
    e.boxL = l;
    e.boxR = r;
    if (data && dataN)
    {
        const size_t n = std::min<size_t>(dataN, sizeof(e.first));
        if (ReadBytes(reinterpret_cast<uintptr_t>(data), e.first, n))
            e.firstN = static_cast<unsigned>(n);
    }
    std::lock_guard<std::mutex> lock(g_evMutex);
    if (g_events.size() >= kMaxEvents)
    {
        g_eventsDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_events.push_back(e);
}

// Bytes [off, off + n) of a buffer from its CPU copy: 0 none, 1 the copy, 2 the last mapped pointer (read after its Unmap).
int ReadBuf(ID3D11Resource* b, size_t off, size_t n, void* out)
{
    if (!b || !n)
        return 0;
    uintptr_t mapped = 0;
    size_t mappedSize = 0;
    {
        std::lock_guard<std::mutex> lock(g_shadowMutex);
        const auto it = g_shadow.find(b);
        if (it == g_shadow.end())
            return 0;
        const Shadow& s = it->second;
        if (s.bytes.size() >= off + n)
        {
            memcpy(out, s.bytes.data() + off, n);
            return 1;
        }
        mapped = s.mapped;
        mappedSize = s.mappedSize;
    }
    if (mapped && off + n <= mappedSize && ReadBytes(mapped + off, out, n))
        return 2;
    return 0;
}
const char* SrcName(int src) { return src == 1 ? "copy" : src == 2 ? "mapped pointer" : "no CPU copy"; }

std::string BufDesc(ID3D11Buffer* b)
{
    if (!b)
        return "-";
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    char s[96];
    snprintf(s, sizeof(s), "%u B, usage %d, bind %X, cpu %X", d.ByteWidth, static_cast<int>(d.Usage), d.BindFlags, d.CPUAccessFlags);
    return s;
}

std::string TexDesc(ID3D11ShaderResourceView* v)
{
    if (!v)
        return "-";
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    v->GetDesc(&vd);
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    char s[160];
    if (!r)
    {
        snprintf(s, sizeof(s), "view %p (no resource)", static_cast<void*>(v));
        return s;
    }
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
        snprintf(s, sizeof(s), "view %p res %p %ux%u fmt %d (view fmt %d) mips %u", static_cast<void*>(v), static_cast<void*>(r), d.Width, d.Height,
                 static_cast<int>(d.Format), static_cast<int>(vd.Format), d.MipLevels);
    }
    else
        snprintf(s, sizeof(s), "view %p res %p dimension %d (view fmt %d)", static_cast<void*>(v), static_cast<void*>(r), static_cast<int>(dim),
                 static_cast<int>(vd.Format));
    r->Release();
    return s;
}

std::string Vt(uintptr_t obj)
{
    uintptr_t vt = 0;
    char b[48];
    if (!obj || !Read(obj, &vt) || !vt)
        return "-";
    const uintptr_t base = Base();
    if (vt >= base && vt - base < 0x10000000)
        snprintf(b, sizeof(b), "GRB.exe+%llX", static_cast<unsigned long long>(vt - base));
    else
        snprintf(b, sizeof(b), "%p", reinterpret_cast<void*>(vt));
    return b;
}

void Row4(std::string& t, const float* f) { Addf(t, "%.5g %.5g %.5g %.5g", f[0], f[1], f[2], f[3]); }

// The draw's vertex positions (float3 at each vertex's start) from the CPU copies: the raw bbox, and through ViewProj (rows
// 4..7 of cb5 = the clip rows) into the viewport's pixels.
void VertexBox(DrawRec& r, ID3D11Buffer* vb, UINT stride, UINT vbOff, ID3D11Buffer* ib, DXGI_FORMAT ibFmt, UINT ibOff, bool indexed,
               const D3D11_VIEWPORT* view)
{
    std::string& t = r.text;
    if (!vb || stride < 12)
    {
        Addf(t, "  verts: no vertex buffer bound or stride < 12\n");
        return;
    }
    const unsigned n = std::min<unsigned>(r.count, 65536);
    if (!n)
        return;
    std::vector<uint32_t> idx(n);
    int srcI = 0;
    if (indexed)
    {
        if (!ib)
        {
            Addf(t, "  verts: no index buffer bound\n");
            return;
        }
        const unsigned isz = ibFmt == DXGI_FORMAT_R32_UINT ? 4u : 2u;
        std::vector<unsigned char> raw(static_cast<size_t>(n) * isz);
        srcI = ReadBuf(ib, ibOff + static_cast<size_t>(r.start) * isz, raw.size(), raw.data());
        if (!srcI)
        {
            Addf(t, "  verts: index buffer %p: no CPU copy\n", static_cast<void*>(ib));
            return;
        }
        for (unsigned i = 0; i < n; ++i)
        {
            if (isz == 4)
                memcpy(&idx[i], raw.data() + 4 * static_cast<size_t>(i), 4);
            else
            {
                uint16_t v = 0;
                memcpy(&v, raw.data() + 2 * static_cast<size_t>(i), 2);
                idx[i] = v;
            }
        }
    }
    else
        for (unsigned i = 0; i < n; ++i)
            idx[i] = r.start + i;
    long long mn = LLONG_MAX, mx = LLONG_MIN;
    for (unsigned i = 0; i < n; ++i)
    {
        const long long v = static_cast<long long>(idx[i]) + (indexed ? r.base : 0);
        mn = std::min(mn, v);
        mx = std::max(mx, v);
    }
    if (mn < 0 || mx - mn + 1 > 65536)
    {
        Addf(t, "  verts: vertex ids %lld..%lld out of range\n", mn, mx);
        return;
    }
    std::vector<unsigned char> vbytes(static_cast<size_t>(mx - mn + 1) * stride);
    const int srcV = ReadBuf(vb, vbOff + static_cast<size_t>(mn) * stride, vbytes.size(), vbytes.data());
    if (!srcV)
    {
        Addf(t, "  verts: vertex buffer %p (ids %lld..%lld): no CPU copy (IB %s)\n", static_cast<void*>(vb), mn, mx, indexed ? SrcName(srcI) : "-");
        return;
    }
    float rmn[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, rmx[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    float pmn[2] = {FLT_MAX, FLT_MAX}, pmx[2] = {-FLT_MAX, -FLT_MAX};
    unsigned behind = 0, px = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        const long long v = static_cast<long long>(idx[i]) + (indexed ? r.base : 0);
        float p[3];
        memcpy(p, vbytes.data() + static_cast<size_t>(v - mn) * stride, sizeof(p));
        for (int k = 0; k < 3; ++k)
        {
            rmn[k] = std::min(rmn[k], p[k]);
            rmx[k] = std::max(rmx[k], p[k]);
        }
        if (r.haveVp && view && view->Width > 0.0f)
        {
            const float* m = r.viewProj;
            float c4[4];
            for (int k = 0; k < 4; ++k)
                c4[k] = p[0] * m[4 * k] + p[1] * m[4 * k + 1] + p[2] * m[4 * k + 2] + m[4 * k + 3];
            if (c4[3] > 1e-6f)
            {
                const float x = view->TopLeftX + (c4[0] / c4[3] * 0.5f + 0.5f) * view->Width;
                const float y = view->TopLeftY + (0.5f - c4[1] / c4[3] * 0.5f) * view->Height;
                pmn[0] = std::min(pmn[0], x);
                pmn[1] = std::min(pmn[1], y);
                pmx[0] = std::max(pmx[0], x);
                pmx[1] = std::max(pmx[1], y);
                ++px;
            }
            else
                ++behind;
        }
    }
    r.haveRaw = true;
    memcpy(r.rawMin, rmn, sizeof(rmn));
    memcpy(r.rawMax, rmx, sizeof(rmx));
    Addf(t, "  verts (%u refs, ids %lld..%lld; IB %s, VB %s): raw x %.2f..%.2f y %.2f..%.2f z %.4g..%.4g", n, mn, mx, indexed ? SrcName(srcI) : "-",
         SrcName(srcV), rmn[0], rmx[0], rmn[1], rmx[1], rmn[2], rmx[2]);
    if (px)
    {
        r.havePx = true;
        memcpy(r.pxMin, pmn, sizeof(pmn));
        memcpy(r.pxMax, pmx, sizeof(pmx));
        Addf(t, " | through ViewProj: px x %.1f..%.1f y %.1f..%.1f (viewport %.0f,%.0f %.0fx%.0f)%s", pmn[0], pmx[0], pmn[1], pmx[1], view->TopLeftX,
             view->TopLeftY, view->Width, view->Height, behind ? " (some w <= 0)" : "");
    }
    else if (!r.haveVp)
        Addf(t, " | no ViewProj (cb5 not read)");
    Addf(t, "\n");
}

// ---- game side (the game thread only, until g_gameDone) ----
struct GCmd
{
    unsigned idx = 0, start = 0, vtx = 0;
    int base = 0;
    unsigned char kind = 0;
    bool box = false;
    float mn[3] = {}, mx[3] = {};
};
struct GList
{
    uintptr_t list = 0;
    unsigned nCmd = 0;
    std::vector<GCmd> cmds;
};
struct GCore
{
    std::string label; // "#g/e"
    uintptr_t entry = 0, core = 0;
    int nativeW = 0, nativeH = 0;
    std::string head, rest;
    GList lists[2];
};
std::vector<GCore> g_cores;
std::string g_gameText;
std::atomic<unsigned> g_gameStep{0}; // (the game thread; the worker only waits on it)
std::atomic<bool> g_gameAbort{false}; // (the worker gave up on the game side: a late frame doesn't dump)
std::map<uintptr_t, long long> g_t390;
std::set<uintptr_t> g_live;

struct GEnt
{
    int group; // -1 = the group by handle (+0x28)
    unsigned idx;
    uintptr_t entry;
};
std::vector<GEnt> HudEntries(uintptr_t* mgrOut, std::string* why)
{
    std::vector<GEnt> out;
    uintptr_t hm = 0;
    if (!Read(HostAddr(kHudMgrGlobal), &hm) || !hm)
    {
        if (why)
            *why = "no HUD manager [GRB.exe+5B5D628]";
        return out;
    }
    if (mgrOut)
        *mgrOut = hm;
    std::vector<std::pair<int, uintptr_t>> groups;
    uintptr_t gl = 0, g = 0;
    unsigned short ng = 0;
    if (Read(hm + 0x10, &gl) && gl && Read(hm + 0x1A, &ng) && ng < 64)
        for (unsigned k = 0; k < ng; ++k)
            if (Read(gl + 8 * static_cast<uintptr_t>(k), &g) && g)
                groups.push_back({static_cast<int>(k), g});
    {
        uintptr_t h = 0, p = 0;
        int tag = 0;
        if (Read(hm + 0x28, &h) && h && Read(h + 0x18, &p) && p && Read(p + 0xC, &tag) && tag < 0 && Read(p, &g) && g)
        {
            bool dup = false;
            for (const auto& x : groups)
                dup |= x.second == g;
            if (!dup)
                groups.push_back({-1, g});
        }
    }
    std::set<uintptr_t> seen;
    for (const auto& grp : groups)
    {
        uintptr_t el = 0;
        unsigned short ne = 0;
        if (!Read(grp.second + 0x3C, &el) || !el || !Read(grp.second + 0x46, &ne) || ne > 256)
            continue;
        for (unsigned k = 0; k < ne; ++k)
        {
            uintptr_t e = 0;
            if (Read(el + 8 * static_cast<uintptr_t>(k), &e) && e && seen.insert(e).second)
                out.push_back({grp.first, k, e});
        }
    }
    return out;
}
uintptr_t CoreOf(uintptr_t entry)
{
    uintptr_t player = 0, core = 0;
    if (!Read(entry + 0x48, &player) || !player || !Read(player + 8, &core))
        return 0;
    return core;
}

// Strings reachable through the object's pointers (FindUiStrings-style: game.cpp's reader), one level, and with deeper one
// more (the first 0x20 bytes of what a pointer leads to).
void Strings(std::string& t, const char* name, uintptr_t base, size_t size, bool deeper, int& lines)
{
    if (!base)
        return;
    char s[100];
    for (size_t off = 0; off < size && lines < 48; off += 8)
    {
        uintptr_t q = 0;
        if (!Read(base + off, &q))
            break;
        if (game::UiStringAt(q, s, sizeof(s)))
        {
            Addf(t, "    %s +0x%zX: \"%s\"\n", name, off, s);
            ++lines;
            continue;
        }
        if (!deeper || q < 0x10000)
            continue;
        for (size_t off2 = 0; off2 < 0x20 && lines < 48; off2 += 8)
        {
            uintptr_t q2 = 0;
            if (!Read(q + off2, &q2))
                break;
            if (game::UiStringAt(q2, s, sizeof(s)))
            {
                Addf(t, "    %s +0x%zX -> +0x%zX: \"%s\"\n", name, off, off2, s);
                ++lines;
            }
        }
    }
}

// One render list: counts, stamps, the commands (the first kMaxCmdDetail listed, kMaxCmdMatch kept for the match).
void DumpList(std::string& t, GList& gl, const char* which, uintptr_t list)
{
    gl.list = list;
    if (!list)
    {
        Addf(t, "  list %s: null\n", which);
        return;
    }
    uintptr_t cmdPtr = 0, idxPtr = 0, vtxPtr = 0;
    unsigned nV = 0, nI = 0, nC = 0;
    unsigned long long st[4] = {};
    Read(list + 0x10, &cmdPtr);
    Read(list + 0x28, &idxPtr);
    Read(list + 0x40, &vtxPtr);
    Read(list + 0x80, &nV);
    Read(list + 0x84, &nI);
    Read(list + 0x88, &nC);
    ReadBytes(list + 0x60, st, sizeof(st));
    gl.nCmd = nC;
    Addf(t, "  list %s %p (%s): vertices %u at %p, indices %u at %p, commands %u at %p; stamps +0x60 %llu +0x68 %llu +0x70 %llu +0x78 %llu\n", which,
         reinterpret_cast<void*>(list), Vt(list).c_str(), nV, reinterpret_cast<void*>(vtxPtr), nI, reinterpret_cast<void*>(idxPtr), nC,
         reinterpret_cast<void*>(cmdPtr), st[0], st[1], st[2], st[3]);
    if (!cmdPtr || nC > 100000)
        return;
    const unsigned take = std::min(nC, kMaxCmdMatch);
    for (unsigned i = 0; i < take; ++i)
    {
        unsigned char c[0x98];
        if (!ReadBytes(cmdPtr + 0x98 * static_cast<uintptr_t>(i), c, sizeof(c)))
        {
            Addf(t, "    cmd %u: unreadable\n", i);
            break;
        }
        GCmd g;
        g.kind = c[0x80];
        memcpy(&g.idx, c + 0x84, 4);
        memcpy(&g.vtx, c + 0x88, 4);
        memcpy(&g.base, c + 0x8C, 4);
        memcpy(&g.start, c + 0x90, 4);
        // bbox from the list's own arrays (u16 indices, 0x18-byte vertices with the position first)
        if (g.idx && idxPtr && vtxPtr && g.idx <= 65536 && static_cast<unsigned long long>(g.start) + g.idx <= nI)
        {
            std::vector<uint16_t> ix(g.idx);
            if (ReadBytes(idxPtr + 2 * static_cast<uintptr_t>(g.start), ix.data(), ix.size() * 2))
            {
                long long mn = LLONG_MAX, mx = LLONG_MIN;
                for (uint16_t v : ix)
                {
                    mn = std::min(mn, static_cast<long long>(v) + g.base);
                    mx = std::max(mx, static_cast<long long>(v) + g.base);
                }
                if (mn >= 0 && mx < static_cast<long long>(nV) && mx - mn < 65536)
                {
                    std::vector<unsigned char> vv(static_cast<size_t>(mx - mn + 1) * 0x18);
                    if (ReadBytes(vtxPtr + 0x18 * static_cast<uintptr_t>(mn), vv.data(), vv.size()))
                    {
                        float mnf[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, mxf[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
                        for (uint16_t v : ix)
                        {
                            float p[3];
                            memcpy(p, vv.data() + static_cast<size_t>(v + g.base - mn) * 0x18, sizeof(p));
                            for (int k = 0; k < 3; ++k)
                            {
                                mnf[k] = std::min(mnf[k], p[k]);
                                mxf[k] = std::max(mxf[k], p[k]);
                            }
                        }
                        g.box = true;
                        memcpy(g.mn, mnf, sizeof(mnf));
                        memcpy(g.mx, mxf, sizeof(mxf));
                    }
                }
            }
        }
        gl.cmds.push_back(g);
        if (i >= kMaxCmdDetail)
            continue;
        unsigned long long nIds = 0, nVec2 = 0, ids = 0, chain = 0, tex[4] = {};
        memcpy(&nIds, c + 0x08, 8);
        memcpy(&ids, c + 0x10, 8);
        memcpy(&nVec2, c + 0x20, 8);
        memcpy(&chain, c + 0x58, 8);
        memcpy(tex, c + 0x60, sizeof(tex));
        Addf(t, "    cmd %u: kind %u args +0x81 %02X +0x82 %02X +0x83 %02X | idx %u vtx %u base %d start %u | +0x94 %02X | tex %llX %llX %llX %llX | chain %llX | "
                "+0x18 entries %llu | masks %llu",
             i, g.kind, c[0x81], c[0x82], c[0x83], g.idx, g.vtx, g.base, g.start, c[0x94], tex[0], tex[1], tex[2], tex[3], chain, nVec2, nIds);
        if (nIds && nIds <= 64 && ids)
        {
            uint32_t v[8] = {};
            const unsigned k = static_cast<unsigned>(std::min<unsigned long long>(nIds, 8));
            if (ReadBytes(static_cast<uintptr_t>(ids), v, 4 * static_cast<size_t>(k)))
            {
                Addf(t, " [");
                for (unsigned j = 0; j < k; ++j)
                    Addf(t, j ? " %u" : "%u", v[j]);
                Addf(t, "]");
            }
        }
        if (g.box)
            Addf(t, " | bbox x %.1f..%.1f y %.1f..%.1f z %.4g..%.4g", g.mn[0], g.mx[0], g.mn[1], g.mx[1], g.mn[2], g.mx[2]);
        Addf(t, "\n");
    }
    if (nC > kMaxCmdDetail)
        Addf(t, "    (%u more commands not listed)\n", nC - kMaxCmdDetail);
}

void GameDump()
{
    g_cores.clear();
    g_gameText.clear();
    uintptr_t hm = 0;
    std::string why;
    const std::vector<GEnt> ents = HudEntries(&hm, &why);
    Addf(g_gameText, "HUD manager [GRB.exe+5B5D628] = %p (%s); %zu entries%s%s\n", reinterpret_cast<void*>(hm), Vt(hm).c_str(), ents.size(),
         why.empty() ? "" : " -- ", why.c_str());
    for (const GEnt& e : ents)
    {
        GCore gc;
        char label[24];
        if (e.group < 0)
            snprintf(label, sizeof(label), "#H/%u", e.idx);
        else
            snprintf(label, sizeof(label), "#%d/%u", e.group, e.idx);
        gc.label = label;
        gc.entry = e.entry;
        uintptr_t player = 0, core = 0;
        Read(e.entry + 0x48, &player);
        if (player)
            Read(player + 8, &core);
        gc.core = core;
        std::string& t = gc.head;
        int mode = 0;
        uint8_t f8c = 0, f9c = 0;
        float rect[4] = {};
        Read(e.entry + 0x20, &mode);
        Read(e.entry + 0x8C, &f8c);
        Read(e.entry + 0x9C, &f9c);
        ReadBytes(e.entry + 0x7C, rect, sizeof(rect));
        Addf(t, "--- HUD %s: entry %p (%s) mode %d +0x8C %02X +0x9C %02X rect %.0f,%.0f %.0fx%.0f | player %p (%s) | core %p (%s)\n", label,
             reinterpret_cast<void*>(e.entry), Vt(e.entry).c_str(), mode, f8c, f9c, rect[0], rect[1], rect[2], rect[3], reinterpret_cast<void*>(player),
             Vt(player).c_str(), reinterpret_cast<void*>(core), Vt(core).c_str());
        if (!core)
        {
            g_cores.push_back(std::move(gc));
            continue;
        }
        uint32_t state = 0, dirty = 0;
        long long t390 = 0;
        int pos[2] = {}, size[2] = {}, native[2] = {};
        unsigned long long rc[5] = {};
        Read(core + 0x3C8, &state);
        Read(core + 0x3CC, &dirty);
        Read(core + 0x390, &t390);
        ReadBytes(core + 0x328, pos, sizeof(pos));
        ReadBytes(core + 0x318, size, sizeof(size));
        ReadBytes(core + 0x320, native, sizeof(native));
        ReadBytes(core + 0x88 + 0x150, rc, sizeof(rc));
        gc.nativeW = native[0];
        gc.nativeH = native[1];
        Addf(t, "  core: state +0x3C8 %08X dirty +0x3CC %08X, %s (play time +0x390 %lld), position +0x328 %d,%d size +0x318 %dx%d native +0x320 %dx%d; "
                "renderer +0x88: counter +0x150 %llu, stamps +0x158 %llu +0x160 %llu +0x168 %llu +0x170 %llu\n",
             state, dirty, g_live.count(core) ? "LIVE" : "idle", t390, pos[0], pos[1], size[0], size[1], native[0], native[1], rc[0], rc[1], rc[2], rc[3],
             rc[4]);
        uintptr_t scene = 0, root = 0;
        Read(core + 0x3B0, &scene);
        if (scene)
            Read(scene + 0x20, &root);
        Addf(t, "  scene [core+0x3B0] %p (%s)\n", reinterpret_cast<void*>(scene), Vt(scene).c_str());
        if (root)
        {
            float w[16] = {}, b0[2] = {}, sz[2] = {};
            uint32_t f168 = 0;
            uint8_t f16c = 0, f16e = 0;
            ReadBytes(root + 0x50, w, sizeof(w));
            ReadBytes(root + 0xB0, b0, sizeof(b0));
            ReadBytes(root + 0x220, sz, sizeof(sz));
            Read(root + 0x168, &f168);
            Read(root + 0x16C, &f16c);
            Read(root + 0x16E, &f16e);
            Addf(t, "  root [scene+0x20] %p (%s): world +0x50 [", reinterpret_cast<void*>(root), Vt(root).c_str());
            for (int r = 0; r < 4; ++r)
            {
                Row4(t, w + 4 * r);
                Addf(t, r < 3 ? " | " : "]");
            }
            Addf(t, " +0xB0/+0xB4 %.5g %.5g, size +0x220/+0x224 %.5g x %.5g, flags +0x168 %08X +0x16C %02X +0x16E %02X\n", b0[0], b0[1], sz[0], sz[1], f168,
                 f16c, f16e);
        }
        else
            Addf(t, "  root [scene+0x20]: null\n");
        uintptr_t l0 = 0, l1 = 0;
        Read(core + 0x88 + 0x140, &l0);
        Read(core + 0x88 + 0x148, &l1);
        DumpList(gc.rest, gc.lists[0], "+0x140", l0);
        DumpList(gc.rest, gc.lists[1], "+0x148", l1);
        int lines = 0;
        std::string strs;
        Strings(strs, "entry", e.entry, 0x100, true, lines);
        Strings(strs, "player", player, 0x80, true, lines);
        Strings(strs, "core", core, 0x3D0, false, lines);
        Strings(strs, "scene", scene, 0x100, true, lines);
        Strings(strs, "root", root, 0x230, true, lines);
        Addf(gc.rest, "  strings (%d):\n%s", lines, strs.c_str());
        g_cores.push_back(std::move(gc));
    }
}

// ---- the writer (a worker thread, once both sides are done) ----
struct RunInfo
{
    size_t first, last; // indices into the sorted draws
    int slot;
    void* ctx;
    unsigned frame;
    bool raw = false;
    float rmn[2] = {FLT_MAX, FLT_MAX}, rmx[2] = {-FLT_MAX, -FLT_MAX};
};

bool BoxOf(const GList& gl, float tw, float th, float mn[2], float mx[2], unsigned* excluded)
{
    bool any = false;
    mn[0] = mn[1] = FLT_MAX;
    mx[0] = mx[1] = -FLT_MAX;
    for (const GCmd& c : gl.cmds)
    {
        if (!c.box)
            continue;
        if (tw > 0.0f && th > 0.0f && (c.mx[0] - c.mn[0]) * (c.mx[1] - c.mn[1]) > 0.8f * tw * th)
        {
            if (excluded)
                ++*excluded;
            continue;
        }
        mn[0] = std::min(mn[0], c.mn[0]);
        mn[1] = std::min(mn[1], c.mn[1]);
        mx[0] = std::max(mx[0], c.mx[0]);
        mx[1] = std::max(mx[1], c.mx[1]);
        any = true;
    }
    return any;
}

void Write(unsigned census, unsigned gameFrames)
{
    static bool written = false; // the first census of a session starts the files afresh
    const char* mode = written ? "a" : "w";
    written = true;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    std::vector<DrawRec> draws;
    std::vector<Ev> events;
    {
        std::lock_guard<std::mutex> lock(g_drawMutex);
        draws.swap(g_draws);
    }
    {
        std::lock_guard<std::mutex> lock(g_evMutex);
        events.swap(g_events);
    }
    std::stable_sort(draws.begin(), draws.end(), [](const DrawRec& a, const DrawRec& b) {
        if (a.frame != b.frame)
            return a.frame < b.frame;
        if (a.slot != b.slot)
            return a.slot < b.slot;
        return a.seq < b.seq;
    });
    // the UI target size (the most common one of the UI draws): the "covers > 80%" test
    std::map<std::pair<unsigned, unsigned>, unsigned> sizes;
    for (const DrawRec& d : draws)
        if (d.ui)
            ++sizes[{d.rtW, d.rtH}];
    float tw = 0.0f, th = 0.0f;
    unsigned best = 0;
    for (const auto& s : sizes)
        if (s.second > best)
        {
            best = s.second;
            tw = static_cast<float>(s.first.first);
            th = static_cast<float>(s.first.second);
        }
    // runs: within a frame / context, a new run at start index 0 + base vertex 0 or a new target (indexed draws only)
    std::vector<RunInfo> runs;
    for (size_t i = 0; i < draws.size(); ++i)
    {
        const DrawRec& d = draws[i];
        if (d.kind != 'I' && d.kind != 'i')
            continue;
        RunInfo* cur = runs.empty() ? nullptr : &runs.back();
        const bool same = cur && cur->frame == d.frame && cur->slot == d.slot && cur->ctx == d.ctx && draws[cur->last].rt == d.rt;
        if (!same || (d.start == 0 && d.base == 0))
        {
            RunInfo r{};
            r.first = r.last = i;
            r.slot = d.slot;
            r.ctx = d.ctx;
            r.frame = d.frame;
            runs.push_back(r);
            cur = &runs.back();
        }
        cur->last = i;
        if (d.haveRaw)
        {
            cur->raw = true;
            cur->rmn[0] = std::min(cur->rmn[0], d.rawMin[0]);
            cur->rmn[1] = std::min(cur->rmn[1], d.rawMin[1]);
            cur->rmx[0] = std::max(cur->rmx[0], d.rawMax[0]);
            cur->rmx[1] = std::max(cur->rmx[1], d.rawMax[1]);
        }
    }
    // the draws file
    const std::string drawPath = ModuleFolder() + "bpvr_phoenix_draws.txt";
    FILE* f = nullptr;
    if (!fopen_s(&f, drawPath.c_str(), mode) && f)
    {
        void* ui[4] = {};
        hudeye::UiTargets(ui);
        fprintf(f,
                "\n=== Phoenix HUD census %u (%02d:%02d:%02d): %u Presents of draws (frame 0: uploads only), %zu draws (%lld not kept), %zu buffer events "
                "(%lld not kept), copies over budget %lld; shader names %s; UI targets %p %p %p %p; UI target size %.0fx%.0f ===\n"
                "Per draw: #seq frame ctx-slot (context) thread, kind / counts, shaders, target (UI = the UI target); IA; constant buffers 5/6/8/9 "
                "(VS and PS, *GetConstantBuffers1: first / num in 16-byte constants); cb5 World + ViewProj (rows; SV_Position.i = dot(float4(pos,1), "
                "ViewProj row i)), TextureWeights / AlphaTestThreshold / bUseHDR; cb6[0..3]; cb8 SoftMaskCount; cb9 rows i < count: SoftMaskParams0..3[i]; "
                "the vertex bbox (raw; through ViewProj into the game's viewport); textures t0 + t3..t10; blend RT0, depth-stencil + ref, DSV, rasterizer "
                "+ scissor, viewports (game = before the HUD shift).\n",
                census, now.wHour, now.wMinute, now.wSecond, kFrames, draws.size(), g_drawsDropped.load(), events.size(), g_eventsDropped.load(),
                g_shadowOver.load(), nvg::ShaderNamesReady() ? "read" : "NOT read (no Phoenix_ names: only the UI-target draws are in)", ui[0], ui[1], ui[2],
                ui[3], tw, th);
        unsigned curFrame = ~0u;
        int curSlot = INT_MIN;
        void* curCtx = nullptr;
        for (size_t i = 0; i < draws.size(); ++i)
        {
            const DrawRec& d = draws[i];
            if (d.frame != curFrame || d.slot != curSlot || d.ctx != curCtx)
            {
                curFrame = d.frame;
                curSlot = d.slot;
                curCtx = d.ctx;
                size_t n = 0;
                for (size_t j = i; j < draws.size() && draws[j].frame == d.frame && draws[j].slot == d.slot && draws[j].ctx == d.ctx; ++j)
                    ++n;
                fprintf(f, "\n== frame %u, context slot %d (%p): %zu draws ==\n", d.frame, d.slot, d.ctx, n);
            }
            fputs(d.text.c_str(), f);
        }
        fprintf(f, "\n-- runs (a new one at start index 0 + base vertex 0, or a new target): %zu --\n", runs.size());
        for (const RunInfo& r : runs)
        {
            fprintf(f, "  frame %u slot %d draws #%u..#%u (%zu)", r.frame, r.slot, draws[r.first].seq, draws[r.last].seq, r.last - r.first + 1);
            if (r.raw)
                fprintf(f, ", raw bbox x %.1f..%.1f y %.1f..%.1f", r.rmn[0], r.rmx[0], r.rmn[1], r.rmx[1]);
            fprintf(f, ", first PS \"%s\"\n", draws[r.first].psName.c_str());
        }
        // the buffer events on the buffers these draws use
        std::set<void*> used;
        for (const DrawRec& d : draws)
        {
            used.insert(d.vb);
            used.insert(d.ib);
            for (ID3D11Buffer* b : d.cb)
                used.insert(b);
        }
        used.erase(nullptr);
        size_t lines = 0, skipped = 0;
        fprintf(f, "\n-- Map / Unmap / UpdateSubresource on the %zu buffers these draws use (seq, frame, thread, context, op, buffer, map type, size, "
                   "box, first bytes) --\n",
                used.size());
        for (const Ev& e : events)
        {
            if (!used.count(e.res))
                continue;
            if (lines >= kMaxEventLines)
            {
                ++skipped;
                continue;
            }
            ++lines;
            fprintf(f, "  #%u f%u tid %lu ctx %p %c %p type %d size %u", e.seq, e.frame, e.tid, e.ctx, e.op, static_cast<void*>(e.res), e.type, e.size);
            if (e.op == 'W')
                fprintf(f, " box %u..%u", e.boxL, e.boxR);
            if (e.firstN)
            {
                fprintf(f, " |");
                for (unsigned k = 0; k < e.firstN; ++k)
                    fprintf(f, " %02X", e.first[k]);
            }
            fprintf(f, "\n");
        }
        if (skipped)
            fprintf(f, "  (%zu more events not written)\n", skipped);
        fclose(f);
    }
    // the cores file
    const std::string corePath = ModuleFolder() + "bpvr_phoenix_cores.txt";
    f = nullptr;
    if (!fopen_s(&f, corePath.c_str(), mode) && f)
    {
        fprintf(f,
                "\n=== Phoenix HUD census %u (%02d:%02d:%02d): game side, %u of %u game frames (LIVE = play time +0x390 changed over them) ===\n%s"
                "Per entry: the entry (+0x20 mode, +0x8C / +0x9C flags, +0x7C rect), player, core (state +0x3C8, rect, renderer counters / stamps), scene, "
                "root widget, the render lists [core+0x88+0x140] / +0x148 with their first %u commands (bbox from the list's own u16 indices + 0x18-byte "
                "vertices), the core bbox (union of the commands, without those covering > 80%% of the %s), strings one level out.\n",
                census, now.wHour, now.wMinute, now.wSecond, gameFrames, kFrames, g_gameText.c_str(), kMaxCmdDetail,
                tw > 0.0f ? "UI target" : "core's native size");
        for (const GCore& gc : g_cores)
        {
            fputs(gc.head.c_str(), f);
            if (gc.core)
            {
                const float w = tw > 0.0f ? tw : static_cast<float>(gc.nativeW), h = th > 0.0f ? th : static_cast<float>(gc.nativeH);
                for (int L = 0; L < 2; ++L)
                {
                    float mn[2], mx[2];
                    unsigned ex = 0;
                    if (BoxOf(gc.lists[L], w, h, mn, mx, &ex))
                        fprintf(f, "  core bbox (list %s): x %.1f..%.1f y %.1f..%.1f (%.0fx%.0f)%s\n", L ? "+0x148" : "+0x140", mn[0], mx[0], mn[1], mx[1],
                                mx[0] - mn[0], mx[1] - mn[1], ex ? " (full-target commands left out)" : "");
                    else if (gc.lists[L].list)
                        fprintf(f, "  core bbox (list %s): none (%u commands, %u full-target)\n", L ? "+0x148" : "+0x140", gc.lists[L].nCmd, ex);
                }
            }
            fputs(gc.rest.c_str(), f);
        }
        fclose(f);
    }
    // MATCH: each core's list against every draw run -- the in-order commands whose (index count, start index, base vertex)
    // a run's draws repeat; ties broken by the raw bbox (the vertices are the same numbers on both sides if it is the same data)
    int matchLines = 0, matched = 0, unmatched = 0;
    for (const GCore& gc : g_cores)
    {
        for (int L = 0; L < 2; ++L)
        {
            const GList& gl = gc.lists[L];
            std::vector<const GCmd*> cmds;
            for (const GCmd& c : gl.cmds)
                if (c.idx)
                    cmds.push_back(&c);
            if (cmds.empty())
                continue;
            float cmn[2] = {}, cmx[2] = {};
            const bool cbox = BoxOf(gl, 0.0f, 0.0f, cmn, cmx, nullptr);
            std::vector<int> scores(runs.size(), 0);
            int bestScore = 0;
            for (size_t r = 0; r < runs.size(); ++r)
            {
                const RunInfo& ri = runs[r];
                size_t j = ri.first;
                int score = 0;
                for (const GCmd* c : cmds)
                {
                    size_t k = j;
                    while (k <= ri.last && !((draws[k].kind == 'I' || draws[k].kind == 'i') && draws[k].count == c->idx && draws[k].start == c->start &&
                                             draws[k].base == c->base))
                        ++k;
                    if (k <= ri.last)
                    {
                        ++score;
                        j = k + 1;
                    }
                }
                scores[r] = score;
                bestScore = std::max(bestScore, score);
            }
            // among the runs with the best score: the nearest raw bbox
            int bestRun = -1, ties = 0;
            float bestDist = FLT_MAX;
            for (size_t r = 0; bestScore && r < runs.size(); ++r)
            {
                if (scores[r] != bestScore)
                    continue;
                const RunInfo& ri = runs[r];
                float dist = FLT_MAX;
                if (cbox && ri.raw)
                    dist = std::fabs(cmn[0] - ri.rmn[0]) + std::fabs(cmn[1] - ri.rmn[1]) + std::fabs(cmx[0] - ri.rmx[0]) + std::fabs(cmx[1] - ri.rmx[1]);
                if (bestRun >= 0)
                    ++ties;
                if (bestRun < 0 || dist < bestDist)
                {
                    bestDist = dist;
                    bestRun = static_cast<int>(r);
                }
            }
            if (matchLines >= 120)
                continue;
            ++matchLines;
            if (bestRun < 0)
            {
                ++unmatched;
                BPVR_LOG("phoenix census: core %p (HUD %s) list %s: %zu commands, no draw run repeats any of them", reinterpret_cast<void*>(gc.core),
                         gc.label.c_str(), L ? "+0x148" : "+0x140", cmds.size());
                continue;
            }
            ++matched;
            const RunInfo& ri = runs[static_cast<size_t>(bestRun)];
            const DrawRec& d0 = draws[ri.first];
            char vp[160] = "not read";
            if (d0.haveVp)
                snprintf(vp, sizeof(vp), "x [%.5g %.5g %.5g %.5g] y [%.5g %.5g %.5g %.5g] w [%.5g %.5g %.5g %.5g]", d0.viewProj[0], d0.viewProj[1],
                         d0.viewProj[2], d0.viewProj[3], d0.viewProj[4], d0.viewProj[5], d0.viewProj[6], d0.viewProj[7], d0.viewProj[12], d0.viewProj[13],
                         d0.viewProj[14], d0.viewProj[15]);
            char boxes[200] = "";
            if (cbox && ri.raw)
                snprintf(boxes, sizeof(boxes), "; raw bbox core x %.1f..%.1f y %.1f..%.1f vs run x %.1f..%.1f y %.1f..%.1f", cmn[0], cmx[0], cmn[1], cmx[1],
                         ri.rmn[0], ri.rmx[0], ri.rmn[1], ri.rmx[1]);
            BPVR_LOG("phoenix census: core %p (HUD %s) <-> ctx %d run draws #%u..#%u (frame %u, %zu draws): %d/%zu commands match (list %s)%s, ViewProj %s%s",
                     reinterpret_cast<void*>(gc.core), gc.label.c_str(), ri.slot, d0.seq, draws[ri.last].seq, ri.frame, ri.last - ri.first + 1, bestScore,
                     cmds.size(), L ? "+0x148" : "+0x140", ties ? " (other runs score the same: the nearest raw bbox picked)" : "", vp, boxes);
        }
    }
    BPVR_LOG("phoenix census %u: written (bpvr_phoenix_draws.txt: %zu draws, %zu runs; bpvr_phoenix_cores.txt: %zu HUD entries, %u game frames); %d lists matched "
             "a draw run, %d not",
             census, draws.size(), runs.size(), g_cores.size(), gameFrames, matched, unmatched);
    snprintf(settings::gPhoenixCensusNote, sizeof(settings::gPhoenixCensusNote), "census %u written (%02d:%02d:%02d); HUD elements on Always first", census,
             now.wHour, now.wMinute, now.wSecond);
    g_cores.clear();
    g_gameText.clear();
}

void Worker(unsigned census)
{
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsedMs = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    };
    while (!g_d3dDone.load(std::memory_order_acquire) && elapsedMs() < 15000)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (!g_d3dDone.load(std::memory_order_acquire))
    {
        g_capturing.store(false); // (no Presents: stopped here)
        g_d3dDone.store(true);
        BPVR_LOG("phoenix census %u: the Presents stopped -- the D3D side cut short", census);
    }
    // the game side: up to 3 s more (its 3 frames run alongside the Presents)
    const long long d3dAt = elapsedMs();
    while (!g_gameDone.load(std::memory_order_acquire) && elapsedMs() - d3dAt < 3000)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    unsigned gameFrames = g_gameFramesSeen.load();
    if (!g_gameDone.load(std::memory_order_acquire))
    {
        // the game thread never got there (no frame callback): its side is left empty; a late GameFrame finds no request
        g_gameReq.store(false);
        g_gameAbort.store(true);
        BPVR_LOG("phoenix census %u: the game side didn't finish (%u of %u game frames) -- bpvr_phoenix_cores.txt has no entries", census, gameFrames, kFrames);
        // wait for a GameFrame that may be in the middle of its dump (it ends with g_gameDone)
        for (int i = 0; i < 100 && g_gameStep.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    {
        std::lock_guard<std::mutex> lock(g_shadowMutex);
        g_shadow.clear();
        g_shadowBytes = 0;
    }
    Write(census, gameFrames);
    g_busy.store(false, std::memory_order_release);
}

// (2026-12-23, review stereo-input[4]) true = a census started (OnPresent then leaves frame 0 for this whole Present).
bool Start()
{
    if (g_busy.exchange(true))
    {
        BPVR_LOG("phoenix census: still running / writing the previous one -- press again in a moment");
        return false;
    }
    const unsigned census = g_census.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(g_drawMutex);
        g_draws.clear();
        g_draws.reserve(1024);
    }
    {
        std::lock_guard<std::mutex> lock(g_evMutex);
        g_events.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_shadowMutex);
        g_shadow.clear();
        g_shadowBytes = 0;
    }
    g_drawsTaken.store(0);
    g_drawsDropped.store(0);
    g_eventsDropped.store(0);
    g_shadowOver.store(0);
    g_gameFramesSeen.store(0);
    g_d3dDone.store(false);
    g_gameDone.store(false);
    g_gameAbort.store(false);
    g_frame.store(0);
    g_gameReq.store(true);
    g_capturing.store(true, std::memory_order_release);
    BPVR_LOG("phoenix census %u: started (1 frame of uploads, then %u Presents of draws; %u game frames)", census, kFrames, kFrames);
    snprintf(settings::gPhoenixCensusNote, sizeof(settings::gPhoenixCensusNote), "census %u running ...", census);
    std::thread(Worker, census).detach();
    return true;
}

} // namespace

bool Capturing() { return g_capturing.load(std::memory_order_relaxed); }

void OnDraw(ID3D11DeviceContext* c, int ctxSlot, char kind, unsigned count, unsigned start, int base, unsigned instances, void* vs, void* ps,
            ID3D11Resource* rt, bool uiTarget, unsigned rtW, unsigned rtH, unsigned rtFmt, const D3D11_VIEWPORT* gameVp)
{
    if (!g_capturing.load(std::memory_order_relaxed) || !c)
        return;
    const unsigned frame = g_frame.load(std::memory_order_relaxed);
    if (frame < 1 || frame > kFrames)
        return;
    const bool indexed = kind == 'I' || kind == 'i';
    const char* name = ps ? nvg::ShaderName(ps) : "";
    if (!name)
        name = "";
    const bool phoenix = strncmp(name, "Phoenix_", 8) == 0;
    if (!phoenix && !(uiTarget && indexed))
        return;
    if (g_drawsTaken.fetch_add(1, std::memory_order_relaxed) >= kMaxDraws)
    {
        g_drawsDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    dlss::Guard guard; // (the queries below: any of the mod's detours lets them straight through)
    DrawRec r;
    r.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    r.frame = frame;
    r.slot = ctxSlot;
    r.ctx = c;
    r.tid = GetCurrentThreadId();
    r.kind = kind;
    r.count = count;
    r.start = start;
    r.base = base;
    r.inst = instances;
    r.rt = rt;
    r.ui = uiTarget;
    r.phoenix = phoenix;
    r.psName = name;
    r.rtW = rtW;
    r.rtH = rtH;
    std::string& t = r.text;
    Addf(t, "#%u f%u ctx %d tid %lu  %c count %u start %u base %d inst %u | VS %p PS %p \"%s\" | RT %p %ux%u fmt %u%s\n", r.seq, frame, ctxSlot, r.tid, kind,
         count, start, base, instances, vs, ps, name, static_cast<void*>(rt), rtW, rtH, rtFmt, uiTarget ? " UI" : "");
    // input assembler
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, vbOff = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOff);
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOff = 0;
    c->IAGetIndexBuffer(&ib, &ibFmt, &ibOff);
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    c->IAGetPrimitiveTopology(&topo);
    ID3D11InputLayout* il = nullptr;
    c->IAGetInputLayout(&il);
    r.vb = vb;
    r.ib = ib;
    Addf(t, "  IA: VB %p stride %u off %u (%s) | IB %p fmt %d off %u (%s) | topology %d, layout %p\n", static_cast<void*>(vb), stride, vbOff,
         BufDesc(vb).c_str(), static_cast<void*>(ib), static_cast<int>(ibFmt), ibOff, BufDesc(ib).c_str(), static_cast<int>(topo), static_cast<void*>(il));
    // constant buffers 5 / 6 / 8 / 9, VS and PS
    ID3D11DeviceContext1* c1 = nullptr;
    c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1));
    static const UINT kSlots[4] = {5, 6, 8, 9};
    ID3D11Buffer* cb[2][4] = {};
    UINT first[2][4] = {}, num[2][4] = {};
    for (int k = 0; k < 4; ++k)
    {
        if (c1)
        {
            c1->VSGetConstantBuffers1(kSlots[k], 1, &cb[0][k], &first[0][k], &num[0][k]);
            c1->PSGetConstantBuffers1(kSlots[k], 1, &cb[1][k], &first[1][k], &num[1][k]);
        }
        else
        {
            c->VSGetConstantBuffers(kSlots[k], 1, &cb[0][k]);
            c->PSGetConstantBuffers(kSlots[k], 1, &cb[1][k]);
        }
        r.cb[k] = cb[0][k];
        r.cb[4 + k] = cb[1][k];
    }
    Addf(t, "  CB:");
    for (int s = 0; s < 2; ++s)
        for (int k = 0; k < 4; ++k)
            if (cb[s][k])
            {
                D3D11_BUFFER_DESC d{};
                cb[s][k]->GetDesc(&d);
                Addf(t, " %s%u %p first %u num %u (%u B)", s ? "PS" : "VS", kSlots[k], static_cast<void*>(cb[s][k]), first[s][k], num[s][k], d.ByteWidth);
            }
            else
                Addf(t, " %s%u -", s ? "PS" : "VS", kSlots[k]);
    Addf(t, "%s\n", c1 ? "" : " (no ID3D11DeviceContext1: offsets unknown)");
    // their contents (the CPU copies)
    auto cbRead = [&](int stage, int k, size_t want, unsigned char* out) -> int {
        ID3D11Buffer* b = cb[stage][k];
        if (!b)
            return 0;
        if (num[stage][k])
            want = std::min<size_t>(want, static_cast<size_t>(num[stage][k]) * 16);
        return ReadBuf(b, static_cast<size_t>(first[stage][k]) * 16, want, out);
    };
    {
        alignas(16) unsigned char b5[144] = {};
        int s5 = cbRead(0, 0, sizeof(b5), b5), stage5 = 0;
        if (!s5)
        {
            s5 = cbRead(1, 0, sizeof(b5), b5);
            stage5 = 1;
        }
        if (s5)
        {
            float f[36];
            memcpy(f, b5, sizeof(f));
            memcpy(r.viewProj, f + 16, sizeof(r.viewProj));
            r.haveVp = true;
            uint32_t hdr = 0;
            memcpy(&hdr, b5 + 140, 4);
            Addf(t, "  cb5 (%s, %s) World [", stage5 ? "PS" : "VS", SrcName(s5));
            for (int i = 0; i < 4; ++i)
            {
                Row4(t, f + 4 * i);
                Addf(t, i < 3 ? " | " : "] ViewProj [");
            }
            for (int i = 0; i < 4; ++i)
            {
                Row4(t, f + 16 + 4 * i);
                Addf(t, i < 3 ? " | " : "]");
            }
            Addf(t, " TextureWeights %.5g %.5g AlphaTestThreshold %.5g bUseHDR %u\n", f[32], f[33], f[34], hdr);
        }
        else if (cb[0][0] || cb[1][0])
            Addf(t, "  cb5: no CPU copy\n");
    }
    {
        alignas(16) unsigned char b6[64] = {};
        if (const int s6 = cbRead(1, 1, sizeof(b6), b6))
        {
            float f[16];
            memcpy(f, b6, sizeof(f));
            Addf(t, "  cb6 (PS, %s) [0] ", SrcName(s6));
            Row4(t, f);
            Addf(t, " [1] ");
            Row4(t, f + 4);
            Addf(t, " [2] ");
            Row4(t, f + 8);
            Addf(t, " [3] ");
            Row4(t, f + 12);
            Addf(t, "\n");
        }
        else if (cb[1][1])
            Addf(t, "  cb6: no CPU copy\n");
    }
    {
        alignas(16) unsigned char b8[16] = {};
        uint32_t softCount = 0;
        const int s8 = cbRead(1, 2, sizeof(b8), b8);
        if (s8)
        {
            memcpy(&softCount, b8, 4);
            Addf(t, "  cb8 (PS, %s) SoftMaskCount %u\n", SrcName(s8), softCount);
        }
        else if (cb[1][2])
            Addf(t, "  cb8: no CPU copy\n");
        alignas(16) unsigned char b9[512] = {};
        if (cb[1][3])
        {
            const int s9 = cbRead(1, 3, sizeof(b9), b9);
            if (!s9)
                Addf(t, "  cb9: no CPU copy\n");
            else
            {
                const unsigned rows = s8 ? std::min<unsigned>(softCount, 8) : 0;
                Addf(t, "  cb9 (PS, %s): %u active rows%s\n", SrcName(s9), rows, s8 ? "" : " (cb8 unknown: none listed)");
                for (unsigned i = 0; i < rows; ++i)
                {
                    float p[4][4];
                    for (int a = 0; a < 4; ++a)
                        memcpy(p[a], b9 + 128 * a + 16 * i, 16);
                    Addf(t, "    [%u] P0 ", i);
                    Row4(t, p[0]);
                    Addf(t, " P1 ");
                    Row4(t, p[1]);
                    Addf(t, " P2 ");
                    Row4(t, p[2]);
                    Addf(t, " P3 ");
                    Row4(t, p[3]);
                    Addf(t, "\n");
                }
            }
        }
    }
    // viewports (the game's, before the HUD shift, for the pixels; the bound ones)
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&nvp, vps);
    const D3D11_VIEWPORT* view = gameVp ? gameVp : (nvp ? &vps[0] : nullptr);
    VertexBox(r, vb, stride, vbOff, ib, ibFmt, ibOff, indexed, view);
    // textures t0, t3..t10
    ID3D11ShaderResourceView* srv[11] = {};
    c->PSGetShaderResources(0, 11, srv);
    Addf(t, "  tex:");
    bool anyTex = false;
    for (UINT k = 0; k < 11; ++k)
    {
        if (k == 1 || k == 2)
        {
            if (srv[k])
                srv[k]->Release();
            continue;
        }
        if (srv[k])
        {
            Addf(t, "%s t%u %s", anyTex ? ";" : "", k, TexDesc(srv[k]).c_str());
            anyTex = true;
            srv[k]->Release();
        }
    }
    Addf(t, "%s\n", anyTex ? "" : " none");
    // output merger + rasterizer
    ID3D11BlendState* bs = nullptr;
    float factor[4] = {};
    UINT sampleMask = 0;
    c->OMGetBlendState(&bs, factor, &sampleMask);
    if (bs)
    {
        D3D11_BLEND_DESC d{};
        bs->GetDesc(&d);
        const D3D11_RENDER_TARGET_BLEND_DESC& b = d.RenderTarget[0];
        Addf(t, "  blend %p RT0: enable %d src %d dst %d op %d | alpha src %d dst %d op %d | write %X (a2c %d, independent %d)", static_cast<void*>(bs),
             b.BlendEnable, b.SrcBlend, b.DestBlend, b.BlendOp, b.SrcBlendAlpha, b.DestBlendAlpha, b.BlendOpAlpha, b.RenderTargetWriteMask, d.AlphaToCoverageEnable,
             d.IndependentBlendEnable);
        bs->Release();
    }
    else
        Addf(t, "  blend: default (off)");
    ID3D11DepthStencilState* dss = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&dss, &ref);
    if (dss)
    {
        D3D11_DEPTH_STENCIL_DESC d{};
        dss->GetDesc(&d);
        Addf(t, " | depth %d write %d func %d | stencil %d read %02X write %02X front fail %d dfail %d pass %d func %d back %d %d %d %d ref %u",
             d.DepthEnable, d.DepthWriteMask, d.DepthFunc, d.StencilEnable, d.StencilReadMask, d.StencilWriteMask, d.FrontFace.StencilFailOp,
             d.FrontFace.StencilDepthFailOp, d.FrontFace.StencilPassOp, d.FrontFace.StencilFunc, d.BackFace.StencilFailOp, d.BackFace.StencilDepthFailOp,
             d.BackFace.StencilPassOp, d.BackFace.StencilFunc, ref);
        dss->Release();
    }
    else
        Addf(t, " | depth-stencil: default, ref %u", ref);
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(1, &rtv, &dsv);
    if (dsv)
    {
        ID3D11Resource* dr = nullptr;
        dsv->GetResource(&dr);
        D3D11_TEXTURE2D_DESC d{};
        if (dr)
        {
            D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
            dr->GetType(&dim);
            if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
                static_cast<ID3D11Texture2D*>(dr)->GetDesc(&d);
            dr->Release();
        }
        Addf(t, " | DSV %p %ux%u fmt %d", static_cast<void*>(dsv), d.Width, d.Height, static_cast<int>(d.Format));
        dsv->Release();
    }
    else
        Addf(t, " | no DSV");
    if (rtv)
        rtv->Release();
    Addf(t, "\n");
    ID3D11RasterizerState* rs = nullptr;
    c->RSGetState(&rs);
    BOOL scissorOn = FALSE;
    if (rs)
    {
        D3D11_RASTERIZER_DESC d{};
        rs->GetDesc(&d);
        scissorOn = d.ScissorEnable;
        Addf(t, "  raster %p: scissor %d cull %d fill %d", static_cast<void*>(rs), d.ScissorEnable, d.CullMode, d.FillMode);
        rs->Release();
    }
    else
        Addf(t, "  raster: default (scissor off)");
    D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nsc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetScissorRects(&nsc, sc);
    if (nsc)
        Addf(t, " | scissor %ld,%ld..%ld,%ld%s", sc[0].left, sc[0].top, sc[0].right, sc[0].bottom, scissorOn ? "" : " (not enabled)");
    if (nvp)
        Addf(t, " | viewport bound %.1f,%.1f %.1fx%.1f", vps[0].TopLeftX, vps[0].TopLeftY, vps[0].Width, vps[0].Height);
    if (gameVp)
        Addf(t, " game %.1f,%.1f %.1fx%.1f", gameVp->TopLeftX, gameVp->TopLeftY, gameVp->Width, gameVp->Height);
    Addf(t, "\n");
    // the references the Get calls added
    for (int s = 0; s < 2; ++s)
        for (int k = 0; k < 4; ++k)
            if (cb[s][k])
                cb[s][k]->Release();
    if (c1)
        c1->Release();
    if (il)
        il->Release();
    if (vb)
        vb->Release();
    if (ib)
        ib->Release();
    std::lock_guard<std::mutex> lock(g_drawMutex);
    g_draws.push_back(std::move(r));
}

void AfterMap(ID3D11Resource* res, D3D11_MAP type, HRESULT hr, const D3D11_MAPPED_SUBRESOURCE* out)
{
    if (!g_capturing.load(std::memory_order_relaxed) || FAILED(hr) || !out || !out->pData)
        return;
    D3D11_BUFFER_DESC d{};
    if (!WatchedBuffer(res, &d))
        return;
    const bool isCb = (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
    Pending p{res, reinterpret_cast<uintptr_t>(out->pData), d.ByteWidth, static_cast<int>(type), g_census.load(std::memory_order_relaxed),
              isCb ? d.ByteWidth <= kCbCopyMax : d.ByteWidth <= kSmallCopy};
    int slot = -1;
    for (int i = 0; i < t_nPend; ++i)
        if (t_pend[i].res == res)
            slot = i;
    if (slot < 0)
    {
        if (t_nPend == kPending)
        {
            for (int j = 0; j + 1 < kPending; ++j)
                t_pend[j] = t_pend[j + 1];
            --t_nPend;
        }
        slot = t_nPend++;
    }
    t_pend[slot] = p;
    AddEvent('M', nullptr, res, static_cast<int>(type), d.ByteWidth, 0, 0, nullptr, 0);
}

void BeforeUnmap(ID3D11DeviceContext* c, ID3D11Resource* res)
{
    if (!t_nPend || !res)
        return;
    int slot = -1;
    for (int i = 0; i < t_nPend; ++i)
        if (t_pend[i].res == res)
            slot = i;
    if (slot < 0)
        return;
    const Pending p = t_pend[slot];
    for (int j = slot; j + 1 < t_nPend; ++j)
        t_pend[j] = t_pend[j + 1];
    --t_nPend;
    if (!g_capturing.load(std::memory_order_relaxed) || p.census != g_census.load(std::memory_order_relaxed))
        return;
    if (p.whole)
    {
        std::vector<unsigned char> copy(p.size);
        if (ReadBytes(p.data, copy.data(), copy.size()))
        {
            std::lock_guard<std::mutex> lock(g_shadowMutex);
            Shadow& s = g_shadow[res];
            if (g_shadowBytes + copy.size() > s.bytes.size() + kShadowBudget)
                g_shadowOver.fetch_add(1, std::memory_order_relaxed);
            else
            {
                g_shadowBytes = g_shadowBytes - s.bytes.size() + copy.size();
                s.bytes.swap(copy);
            }
            s.mapped = p.data;
            s.mappedSize = p.size;
        }
    }
    else
    {
        std::lock_guard<std::mutex> lock(g_shadowMutex);
        Shadow& s = g_shadow[res];
        g_shadowBytes -= s.bytes.size();
        s.bytes.clear();
        s.bytes.shrink_to_fit();
        s.mapped = p.data;
        s.mappedSize = p.size;
    }
    AddEvent('U', c, res, p.type, p.size, 0, 0, reinterpret_cast<const void*>(p.data), p.size);
}

void OnUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, const D3D11_BOX* box, const void* src)
{
    if (!g_capturing.load(std::memory_order_relaxed) || !src)
        return;
    D3D11_BUFFER_DESC d{};
    if (!WatchedBuffer(dst, &d))
        return;
    const UINT l = box ? box->left : 0, r = box ? std::min(box->right, d.ByteWidth) : d.ByteWidth;
    if (r > l && d.ByteWidth <= kUpdateShadowMax)
    {
        std::vector<unsigned char> part(r - l);
        if (ReadBytes(reinterpret_cast<uintptr_t>(src), part.data(), part.size()))
        {
            std::lock_guard<std::mutex> lock(g_shadowMutex);
            Shadow& s = g_shadow[dst];
            if (s.bytes.size() < d.ByteWidth)
            {
                if (g_shadowBytes + d.ByteWidth - s.bytes.size() > kShadowBudget)
                    g_shadowOver.fetch_add(1, std::memory_order_relaxed);
                else
                {
                    g_shadowBytes += d.ByteWidth - s.bytes.size();
                    s.bytes.resize(d.ByteWidth);
                }
            }
            if (s.bytes.size() >= r)
                memcpy(s.bytes.data() + l, part.data(), part.size());
            s.mapped = 0; // (the copy is the current contents now)
            s.mappedSize = 0;
        }
    }
    AddEvent('W', c, dst, -1, d.ByteWidth, l, r, src, r > l ? r - l : 0);
}

void OnPresent()
{
    // (2026-12-23, review stereo-input[4]: the Present that started the census also moved frame 0 to 1 at once, so the "frame 0:
    // uploads only" warm-up lasted no frame and the first recorded frame's buffers had no CPU copies. A start returns before the
    // frame step below: frame 0 lasts until the next Present.)
    bool started = false;
    if (settings::ConsumePhoenixCensusButton())
        started = Start();
    // (2026-12-23, DELAYED CENSUS; the RB menu closes when the SteamVR dashboard opens -- census presses 5 / 6 saw the loot popup, not
    // the wheel) "Phoenix HUD census in 5 s": armed now, started 5 s later -- the dashboard closed, RB held with the wheel open.
    static unsigned long long delayAt = 0; // (the Present thread only)
    if (settings::ConsumePhoenixCensusDelayButton())
    {
        delayAt = GetTickCount64() + 5000;
        BPVR_LOG("phoenix census: census armed: starts in 5 s (close the dashboard, hold RB with the item wheel / teammate orders wheel open "
                 "until it logs done)");
        snprintf(settings::gPhoenixCensusNote, sizeof(settings::gPhoenixCensusNote), "armed: starts in 5 s -- close the dashboard, hold RB");
    }
    if (delayAt && GetTickCount64() >= delayAt)
    {
        delayAt = 0;
        const unsigned short pad = hooks::LastPadButtons();
        BPVR_LOG("phoenix census: the delayed census starts now -- the pad the game gets: %04X (RB %s, LB %s)", pad, (pad & 0x0200) ? "HELD" : "up",
                 (pad & 0x0100) ? "held" : "up");
        started = Start() || started;
    }
    if (started || !g_capturing.load(std::memory_order_relaxed))
        return;
    const unsigned f = g_frame.load(std::memory_order_relaxed);
    if (f >= kFrames)
    {
        g_capturing.store(false, std::memory_order_relaxed);
        g_frame.store(kFrames + 1, std::memory_order_relaxed);
        g_d3dDone.store(true, std::memory_order_release);
        return;
    }
    g_frame.store(f + 1, std::memory_order_relaxed);
}

void GameFrame()
{
    if (g_gameReq.exchange(false))
    {
        g_gameAbort.store(false);
        g_gameStep = 1;
        g_t390.clear();
        g_live.clear();
    }
    if (g_gameAbort.exchange(false))
        g_gameStep = 0;
    const unsigned step = g_gameStep.load();
    if (!step)
        return;
    g_gameFramesSeen.store(step);
    // LIVE: the core's play time +0x390 moved over the census's game frames (the hud watch's test)
    for (const GEnt& e : HudEntries(nullptr, nullptr))
    {
        const uintptr_t core = CoreOf(e.entry);
        long long t = 0;
        if (!core || !Read(core + 0x390, &t))
            continue;
        const auto it = g_t390.find(core);
        if (it == g_t390.end())
            g_t390[core] = t;
        else if (it->second != t)
            g_live.insert(core);
    }
    if (step < kFrames)
    {
        g_gameStep.store(step + 1);
        return;
    }
    GameDump();
    g_gameStep = 0;
    g_gameDone.store(true, std::memory_order_release);
}

} // namespace bpvr::phoenixcensus
