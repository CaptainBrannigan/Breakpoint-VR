#include "culltrace.h"
#include "aerconst.h"
#include "gradelog.h"
#include "nvgcut.h"
#include "nvg.h"
#include "hudeye.h"
#include "readback.h"
#include "dlss.h" // (DLSS / DLAA, 2026-12-18: the own-work guard, the game's dispatches and CS UAVs)

#include "log.h"
#include "settings.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

// CULLING TRACE (2026-12-11; user: "Yes, trace it" -- the per-object list the GPU culling reads). See culltrace.h.
// Frames, one per Present: S1, S2 (goggles shown), H1..H4 (settings::gNvgForceHide on: MeshHideFrame hides the added
// pieces), R1..R4 (shown again). Every upload -- Map WRITE_DISCARD (whole buffer, at Unmap) and UpdateSubresource (its
// box) -- is hashed in 64-byte blocks, keyed by (resource, nth upload of it this frame). S2 is also kept raw. In H frames
// a block that differs from S2 while S1 == S2 there (not changing on its own) is recorded with both contents. A
// change that is back to S2 in R frames ("reverted") is the strongest sign of the goggles. In S1 the compute dispatches
// writing an indirect-args buffer are recorded with their shader, UAVs, SRVs, constant buffers -- the culling and its
// inputs -- and the buffer copies (copy sources feeding those inputs).

namespace bpvr::culltrace {
namespace {

constexpr int kFrames = 10;
const char* const kFrameNames[kFrames] = {"S1", "S2", "H1", "H2", "H3", "H4", "R1", "R2", "R3", "R4"};
constexpr int kHideAt = 2, kShowAt = 6;
constexpr unsigned kMaxHashed = 4u << 20;   // per upload
constexpr size_t kMaxRaw = 256u << 20;       // S2's raw copies in all
constexpr size_t kMaxDiffs = 6000, kMaxDiffsPerKey = 24;

std::atomic<int> g_frame{-1};
std::atomic<unsigned> g_gen{0};
std::mutex g_m;

using Key = std::pair<void*, int>;
struct Upload
{
    unsigned size = 0, offset = 0;
    char kind = 'M'; // M map (discard), U UpdateSubresource
    std::vector<uint64_t> blocks;
};
std::map<Key, Upload> g_up[kFrames];
std::map<Key, std::vector<uint8_t>> g_s2raw;
size_t g_s2rawBytes = 0;
std::unordered_map<void*, int> g_nth;
std::map<void*, int> g_noOverwrite[kFrames];
std::map<void*, std::string> g_desc; // every resource seen, described once
// v2 (2026-12-11: the culling's record lists -- 24-byte records, dynamic, CPU-written -- are mapped NO_OVERWRITE, so v1
// never read them). Dynamic SRV buffers up to 1 MB are snapshotted at every Unmap (the frame's last kept);
// UpdateSubresource uploads are kept by (buffer, offset) (the scene buffer is updated by box); each frame's indirect
// draws (args buffer, offset) come from hudeye.cpp -- to tie a record's index to its draw's args slot.
std::map<void*, std::vector<uint8_t>> g_snap[kFrames];
std::map<void*, unsigned> g_snapStride;
std::map<std::pair<void*, unsigned>, std::vector<uint8_t>> g_upd[kFrames];
size_t g_updCount[kFrames] = {};
std::set<std::pair<void*, unsigned>> g_drawn[kFrames];
struct Open
{
    void* data = nullptr;
    unsigned size = 0;
    bool snapshot = false, discard = false;
};
std::map<ID3D11Resource*, Open> g_open; // maps under way (any thread)
// v3: one-off GPU readbacks at the end of S2 (copied on the immediate context at Present, read at the end): the most
// drawn indirect-args buffer -- each drawn slot's 5 dwords (index count, instance count, start index, base vertex,
// start instance) -- and the culling's 36-byte-stride table (SRV, > 1 MB: probably the mesh parts).
// (the game's device / context, from the args buffer's GetDevice: the hooks are installed on a dummy device)
ID3D11Resource* g_partTable = nullptr; // (AddRef'd while a trace runs)
ID3D11Buffer* g_argsStaging = nullptr;
ID3D11Buffer* g_argsLater[2] = {}; // (v4) the same args buffer at the end of H3 and R3
ID3D11Buffer* g_partStaging = nullptr;
void* g_argsSource = nullptr;
// (v7, 2026-12-11; user: the goggles were in view but only 3 parts were found) the second most drawn args buffer, S2 / H3 / R3
void* g_argsSource2 = nullptr;
ID3D11Buffer* g_args2[3] = {};

struct Diff
{
    int frame;
    Key key;
    unsigned offset; // in the buffer
    size_t blk;      // block index in its upload
    bool newKey, hasOld;
    uint8_t oldB[64], newB[64];
};
std::vector<Diff> g_diffs;
std::map<Key, size_t> g_diffsPerKey;

// S1: the dispatches that write an indirect-args buffer.
struct Dispatch
{
    void* cs;
    std::string groups, uavs, srvs, cbs;
    int count;
};
std::map<std::string, Dispatch> g_dispatches; // by (shader, UAV resources)
int g_dispatchCount = 0, g_argsDispatchCount = 0;
std::set<void*> g_cullInputs;
struct Copy
{
    void* dst;
    void* src;
    unsigned dstX, srcL, srcR;
    int count;
};
std::map<std::pair<void*, void*>, Copy> g_copies;

uint64_t HashBlock(const uint8_t* p, size_t n)
{
    uint64_t h = 1469598103934665603ull ^ n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
    {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < n; ++i)
        h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

std::string Describe(ID3D11Resource* res)
{
    char s[200] = "";
    if (!res)
        return "null";
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER)
    {
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
        snprintf(s, sizeof(s), "buffer %u B, stride %u, usage %u, bind %X, misc %X, cpu %X", d.ByteWidth, d.StructureByteStride, d.Usage, d.BindFlags,
                 d.MiscFlags, d.CPUAccessFlags);
    }
    else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
        snprintf(s, sizeof(s), "texture %ux%u fmt %u", d.Width, d.Height, d.Format);
    }
    else
        snprintf(s, sizeof(s), "resource type %d", static_cast<int>(dim));
    return s;
}

// (under g_m)
void NoteDesc(ID3D11Resource* res)
{
    if (res && !g_desc.count(res))
        g_desc[res] = Describe(res);
}

bool IsBuffer(ID3D11Resource* res, D3D11_BUFFER_DESC* d)
{
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return false;
    static_cast<ID3D11Buffer*>(res)->GetDesc(d);
    return true;
}

void Capture(ID3D11Resource* res, const void* data, unsigned size, unsigned offset, char kind)
{
    const int f = g_frame.load();
    if (f < 0 || !res || !data || !size)
        return;
    const unsigned hashed = std::min(size, kMaxHashed);
    const uint8_t* p = static_cast<const uint8_t*>(data);
    Upload u;
    u.size = size;
    u.offset = offset;
    u.kind = kind;
    u.blocks.resize((hashed + 63) / 64);
    for (size_t b = 0; b < u.blocks.size(); ++b)
        u.blocks[b] = HashBlock(p + b * 64, std::min<size_t>(64, hashed - b * 64));
    std::lock_guard<std::mutex> lock(g_m);
    if (g_frame.load() != f)
        return;
    NoteDesc(res);
    const Key key{res, g_nth[res]++};
    if (f == 1 && g_s2rawBytes + hashed <= kMaxRaw)
    {
        g_s2raw[key].assign(p, p + hashed);
        g_s2rawBytes += hashed;
    }
    if (f >= kHideAt && f < kShowAt && g_diffs.size() < kMaxDiffs)
    {
        auto s2 = g_up[1].find(key);
        auto s1 = g_up[0].find(key);
        size_t& perKey = g_diffsPerKey[key];
        if (s2 == g_up[1].end())
        {
            if (perKey < kMaxDiffsPerKey)
            {
                Diff d{};
                d.frame = f;
                d.key = key;
                d.offset = offset;
                d.newKey = true;
                memcpy(d.newB, p, std::min<unsigned>(64, hashed));
                g_diffs.push_back(d);
                ++perKey;
            }
        }
        else
        {
            const auto raw = g_s2raw.find(key);
            for (size_t b = 0; b < u.blocks.size() && b < s2->second.blocks.size() && g_diffs.size() < kMaxDiffs && perKey < kMaxDiffsPerKey; ++b)
            {
                if (u.blocks[b] == s2->second.blocks[b])
                    continue;
                if (s1 == g_up[0].end() || b >= s1->second.blocks.size() || s1->second.blocks[b] != s2->second.blocks[b])
                    continue; // changes on its own
                Diff d{};
                d.frame = f;
                d.key = key;
                d.offset = offset + static_cast<unsigned>(b * 64);
                d.blk = b;
                const size_t n = std::min<size_t>(64, hashed - b * 64);
                memcpy(d.newB, p + b * 64, n);
                if (raw != g_s2raw.end() && raw->second.size() >= b * 64 + n)
                {
                    memcpy(d.oldB, raw->second.data() + b * 64, n);
                    d.hasOld = true;
                }
                g_diffs.push_back(d);
                ++perKey;
            }
        }
    }
    g_up[f][key] = std::move(u);
}

// ---- Map / Unmap (called from the existing detours) ----

// ---- CS bindings, per context (only while a trace runs; a context's entries from before it count as empty) ----
struct CsCtx
{
    std::atomic<ID3D11DeviceContext*> key{nullptr};
    unsigned gen = 0;
    void* cs = nullptr;
    ID3D11ShaderResourceView* srv[32] = {};
    ID3D11UnorderedAccessView* uav[8] = {};
    ID3D11Buffer* cb[14] = {};
};
constexpr int kCtxSlots = 64;
CsCtx g_ctx[kCtxSlots];

CsCtx* Ctx(ID3D11DeviceContext* c)
{
    CsCtx* s = nullptr;
    for (int i = 0; i < kCtxSlots && !s; ++i)
        if (g_ctx[i].key.load(std::memory_order_relaxed) == c)
            s = &g_ctx[i];
    for (int i = 0; i < kCtxSlots && !s; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_ctx[i].key.compare_exchange_strong(expected, c) || expected == c)
            s = &g_ctx[i];
    }
    if (!s)
        return nullptr;
    const unsigned gen = g_gen.load();
    if (s->gen != gen)
    {
        s->gen = gen;
        s->cs = nullptr;
        memset(s->srv, 0, sizeof(s->srv));
        memset(s->uav, 0, sizeof(s->uav));
        memset(s->cb, 0, sizeof(s->cb));
    }
    return s;
}

std::string ViewList(ID3D11View* const* views, int n, std::vector<ID3D11Resource*>* out)
{
    std::string s;
    for (int i = 0; i < n; ++i)
    {
        if (!views[i])
            continue;
        ID3D11Resource* r = nullptr;
        views[i]->GetResource(&r);
        if (!r)
            continue;
        char head[48];
        snprintf(head, sizeof(head), "%s[%d] %p ", s.empty() ? "" : "; ", i, static_cast<void*>(r));
        s += head;
        s += Describe(r);
        if (out)
            out->push_back(r);
        r->Release();
    }
    return s.empty() ? "none" : s;
}

void OnDispatch(ID3D11DeviceContext* c, const char* groups)
{
    if (g_frame.load() != 0)
        return;
    CsCtx* s = Ctx(c);
    if (!s)
        return;
    // Does it write an args buffer?
    bool args = false;
    std::string uavKey;
    for (int i = 0; i < 8; ++i)
    {
        if (!s->uav[i])
            continue;
        ID3D11Resource* r = nullptr;
        s->uav[i]->GetResource(&r);
        if (!r)
            continue;
        D3D11_BUFFER_DESC d{};
        if (IsBuffer(r, &d) && (d.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS))
            args = true;
        char k[24];
        snprintf(k, sizeof(k), "%p,", static_cast<void*>(r));
        uavKey += k;
        r->Release();
    }
    std::lock_guard<std::mutex> lock(g_m);
    ++g_dispatchCount;
    if (!args)
        return;
    ++g_argsDispatchCount;
    char head[40];
    snprintf(head, sizeof(head), "%p|", s->cs);
    const std::string key = head + uavKey;
    auto it = g_dispatches.find(key);
    if (it != g_dispatches.end())
    {
        ++it->second.count;
        return;
    }
    Dispatch d;
    d.cs = s->cs;
    d.groups = groups;
    d.count = 1;
    d.uavs = ViewList(reinterpret_cast<ID3D11View* const*>(s->uav), 8, nullptr);
    std::vector<ID3D11Resource*> inputs;
    d.srvs = ViewList(reinterpret_cast<ID3D11View* const*>(s->srv), 32, &inputs);
    for (ID3D11Resource* r : inputs)
    {
        D3D11_BUFFER_DESC bd{};
        if (!g_partTable && IsBuffer(r, &bd) && bd.StructureByteStride == 36 && bd.ByteWidth > (1u << 20))
        {
            g_partTable = r;
            r->AddRef();
        }
    }
    for (ID3D11Resource* r : inputs)
        g_cullInputs.insert(r);
    std::string cbs;
    for (int i = 0; i < 14; ++i)
        if (s->cb[i])
        {
            char t[48];
            snprintf(t, sizeof(t), "%s[%d] %p ", cbs.empty() ? "" : "; ", i, static_cast<void*>(s->cb[i]));
            cbs += t;
            cbs += Describe(s->cb[i]);
            g_cullInputs.insert(s->cb[i]);
        }
    d.cbs = cbs.empty() ? "none" : cbs;
    g_dispatches[key] = d;
}

// ---- Hooks ----
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using DispatchIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using CsSrvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);
using CsUavFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using CsShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11ComputeShader*, ID3D11ClassInstance* const*, UINT);
using CsCbFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
struct Originals
{
    DispatchFn dispatch = nullptr;
    DispatchIndirectFn dispatchIndirect = nullptr;
    CopyRegionFn copyRegion = nullptr;
    CopyResourceFn copyResource = nullptr;
    CsSrvFn srv = nullptr;
    CsUavFn uav = nullptr;
    CsShaderFn shader = nullptr;
    CsCbFn cb = nullptr;
    ClearDsvFn clearDsv = nullptr; // (NVG LENS CUT: the circle per view)
};
Originals g_orig[2];
// OWN COPIES (2026-12-17, review of gradelog.cpp): set around a copy the mod itself issues on a game context, so it goes
// straight to D3D -- the terrain readback hold pairs the game's copies per thread, and the trace logs the game's.
thread_local bool t_ownCopy = false;

// DLSS / DLAA (2026-12-18; dlss.cpp, hudeye.cpp's note on it): every detour here passes a call made inside the mod's DLSS / NGX
// work (dlss::InOwnWork) straight to D3D -- NGX's dispatches, copies and CS bindings, and the mod's own motion-vector pass, are
// not the game's (the trace, the terrain readback hold, the SSBC swap and the census leave them alone). While dlss::Wanted():
// each game dispatch is noted (NoteWork: what follows the TAA draw in its list), each CS UAV bind (NoteTargets: what the
// list writes) and each game copy (NoteGameCopy, review the same day: a texture the list writes, and after its TAA draw a
// copy into the TAA's inputs or out of its output; the mod's own copies -- t_ownCopy -- aren't the game's).
// SSBC AO PER VIEW (2026-12-20, COLUMN TRIM; user: "Trim the right eye's unused columns inside two-view ... build this"). With
// the two views' frusta different, CSSetShader can't tell which view's AO pass it binds for (nvg::SsbcShader sets perView): the
// game's SSBC object is bound and remembered for this thread's context, and at each Dispatch on it the view is read from the
// cb_g_Pass the AO reads (cb2 of SSBC_ComputeAO_cs: its reflection, analysis\shaders_all\SSBC_ComputeAO_cs.asm) -- the view whose
// pass constants this context last uploaded into that buffer (aerconst::PassView) -- and that view's copy bound for it (the game's
// object when the view isn't known). The binding stays the copy until the game binds another shader (its next CSSetShader).
struct SsbcPending
{
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11ComputeShader* game = nullptr;  // the game's SSBC object it bound
    ID3D11ComputeShader* bound = nullptr; // what is bound now (the game's or a copy)
};
thread_local SsbcPending t_ssbc;

template <int K> void SsbcAtDispatch(ID3D11DeviceContext* c)
{
    if (t_ssbc.ctx != c || !t_ssbc.game)
        return;
    ID3D11Buffer* pass = nullptr;
    c->CSGetConstantBuffers(2, 1, &pass);
    const int view = pass ? aerconst::PassView(c, pass) : -1;
    if (pass)
        pass->Release();
    ID3D11ComputeShader* copy = settings::kSsbcFix ? nvg::SsbcShader(t_ssbc.game, view, nullptr) : nullptr;
    ID3D11ComputeShader* want = copy ? copy : t_ssbc.game;
    if (want != t_ssbc.bound)
    {
        g_orig[K].shader(c, want, nullptr, 0);
        t_ssbc.bound = want;
    }
}

template <int K> void DispatchBody(ID3D11DeviceContext* c, UINT x, UINT y, UINT z);
template <int K> void STDMETHODCALLTYPE DispatchDetour(ID3D11DeviceContext* c, UINT x, UINT y, UINT z)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].dispatch(c, x, y, z);
        return;
    }
    SsbcAtDispatch<K>(c); // (SSBC AO PER VIEW, above: only while this context has the game's SSBC object bound per view)
    if (dlss::Wanted())
        dlss::NoteWork(c); // (DLSS / DLAA: a game dispatch in this list)
    gradelog::OnDispatch(c); // (COLOUR AND GRAIN LOG: the game sharpening's constants, every 5 s; one atomic load otherwise)
    if (nvgcut::Active())
        nvgcut::OnDispatch(c); // (NVG LENS CUT: the culling may have rewritten the args)
    DispatchBody<K>(c, x, y, z);
}
template <int K> void DispatchBody(ID3D11DeviceContext* c, UINT x, UINT y, UINT z)
{
    if (g_frame.load(std::memory_order_relaxed) == 0)
    {
        char g[48];
        snprintf(g, sizeof(g), "%u x %u x %u groups", x, y, z);
        OnDispatch(c, g);
    }
    g_orig[K].dispatch(c, x, y, z);
}
template <int K> void DispatchIndirectBody(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT off);
template <int K> void STDMETHODCALLTYPE DispatchIndirectDetour(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT off)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].dispatchIndirect(c, args, off);
        return;
    }
    SsbcAtDispatch<K>(c); // (SSBC AO PER VIEW)
    if (dlss::Wanted())
        dlss::NoteWork(c); // (DLSS / DLAA: a game dispatch in this list)
    gradelog::OnDispatch(c); // (COLOUR AND GRAIN LOG)
    if (nvgcut::Active())
        nvgcut::OnDispatch(c);
    DispatchIndirectBody<K>(c, args, off);
}
template <int K> void DispatchIndirectBody(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT off)
{
    if (g_frame.load(std::memory_order_relaxed) == 0)
    {
        char g[64];
        snprintf(g, sizeof(g), "indirect (args %p + %u)", static_cast<void*>(args), off);
        OnDispatch(c, g);
    }
    g_orig[K].dispatchIndirect(c, args, off);
}
void NoteCopy(ID3D11Resource* dst, ID3D11Resource* src, unsigned dstX, unsigned srcL, unsigned srcR)
{
    if (g_frame.load(std::memory_order_relaxed) != 0 || !dst || !src)
        return;
    D3D11_BUFFER_DESC d{};
    if (!IsBuffer(dst, &d))
        return;
    std::lock_guard<std::mutex> lock(g_m);
    NoteDesc(dst);
    NoteDesc(src);
    auto it = g_copies.find({dst, src});
    if (it != g_copies.end())
    {
        ++it->second.count;
        return;
    }
    g_copies[{dst, src}] = Copy{dst, src, dstX, srcL, srcR, 1};
}
template <int K>
void STDMETHODCALLTYPE CopyRegionDetour(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, UINT x, UINT y, UINT z, ID3D11Resource* src, UINT srcSub,
                                        const D3D11_BOX* box)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].copyRegion(c, dst, dstSub, x, y, z, src, srcSub, box);
        return;
    }
    if (!t_ownCopy && dlss::Wanted())
        dlss::NoteGameCopy(c, dst, src); // (DLSS / DLAA: a texture this list writes; after a TAA draw, a copy touching its views)
    // TERRAIN READBACK HOLD (readback.cpp): a copy into a terrain readback slot the game hasn't read yet is held back.
    if (readback::HoldVtCopy(c, dst, dstSub, x, y, z, src, srcSub, box, false))
        return;
    if (g_frame.load(std::memory_order_relaxed) == 0)
        NoteCopy(dst, src, x, box ? box->left : 0, box ? box->right : 0);
    g_orig[K].copyRegion(c, dst, dstSub, x, y, z, src, srcSub, box);
}
template <int K> void STDMETHODCALLTYPE CopyResourceDetour(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src)
{
    if (t_ownCopy || dlss::InOwnWork()) // (OWN COPIES: the mod's own, straight to D3D -- not the game's copy stream; DLSS / DLAA too)
    {
        g_orig[K].copyResource(c, dst, src);
        return;
    }
    if (dlss::Wanted())
        dlss::NoteGameCopy(c, dst, src); // (DLSS / DLAA: as in CopyRegionDetour)
    if (readback::HoldVtCopy(c, dst, 0, 0, 0, 0, src, 0, nullptr, true)) // (TERRAIN READBACK HOLD)
        return;
    if (g_frame.load(std::memory_order_relaxed) == 0)
        NoteCopy(dst, src, 0, 0, 0);
    g_orig[K].copyResource(c, dst, src);
}
template <int K> void STDMETHODCALLTYPE CsSrvDetour(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11ShaderResourceView* const* v)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].srv(c, start, n, v);
        return;
    }
    if (g_frame.load(std::memory_order_relaxed) >= 0)
        if (CsCtx* s = Ctx(c))
            for (UINT i = 0; i < n; ++i)
                if (start + i < 32)
                    s->srv[start + i] = v ? v[i] : nullptr;
    g_orig[K].srv(c, start, n, v);
}
template <int K>
void STDMETHODCALLTYPE CsUavDetour(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11UnorderedAccessView* const* v, const UINT* counts)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].uav(c, start, n, v, counts);
        return;
    }
    if (dlss::Wanted())
        dlss::NoteTargets(c, 0, nullptr, n, v); // (DLSS / DLAA: the UAVs this list's dispatches write)
    if (g_frame.load(std::memory_order_relaxed) >= 0)
        if (CsCtx* s = Ctx(c))
            for (UINT i = 0; i < n; ++i)
                if (start + i < 8)
                    s->uav[start + i] = v ? v[i] : nullptr;
    g_orig[K].uav(c, start, n, v, counts);
}
template <int K> void STDMETHODCALLTYPE CsShaderDetour(ID3D11DeviceContext* c, ID3D11ComputeShader* sh, ID3D11ClassInstance* const* ci, UINT n)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].shader(c, sh, ci, n);
        return;
    }
    nvg::OnComputeShader(sh); // (THERMAL HEAT SHADERS)
    aerconst::OnShaderBound(sh); // (AER CONSTANTS: temporal pass census, always on)
    if (g_frame.load(std::memory_order_relaxed) >= 0)
        if (CsCtx* s = Ctx(c))
            s->cs = sh;
    // SSBC AO: EYE'S FRUSTUM (settings::kSsbcFix, 2026-12-18; the row trim, user: "Trim it next"): the AO shader's patched copy
    // (its view positions rebuilt for the off-centre frustum rendering now, nvg.cpp) in place of the game's; the heat shaders,
    // the census and the trace above keep the game's as bound, as the pixel shader hook keeps its TAA / vignette swaps.
    // (2026-12-20, COLUMN TRIM: the views' frusta differ -> the game's object now, the view's copy at each Dispatch -- SSBC AO PER
    // VIEW above; any other shader ends this context's pending SSBC.)
    if (t_ssbc.ctx == c)
        t_ssbc = SsbcPending{};
    if (settings::kSsbcFix)
    {
        bool perView = false;
        if (ID3D11ComputeShader* copy = nvg::SsbcShader(sh, -1, &perView))
        {
            g_orig[K].shader(c, copy, ci, n);
            return;
        }
        if (perView && n == 0)
            t_ssbc = SsbcPending{c, sh, sh};
    }
    g_orig[K].shader(c, sh, ci, n);
}
template <int K> void STDMETHODCALLTYPE CsCbDetour(ID3D11DeviceContext* c, UINT start, UINT n, ID3D11Buffer* const* b)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].cb(c, start, n, b);
        return;
    }
    if (g_frame.load(std::memory_order_relaxed) >= 0)
        if (CsCtx* s = Ctx(c))
            for (UINT i = 0; i < n; ++i)
                if (start + i < 14)
                    s->cb[start + i] = b ? b[i] : nullptr;
    g_orig[K].cb(c, start, n, b);
}

template <int K>
void STDMETHODCALLTYPE ClearDsvDetour(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_orig[K].clearDsv(c, dsv, flags, depth, stencil);
        return;
    }
    nvgcut::OnClearDsv(c, dsv, flags); // (NVG LENS CUT: the scope's circle ends; an eye target's clear ticks the GPU's view count)
    g_orig[K].clearDsv(c, dsv, flags, depth, stencil);
}

template <typename F> bool HookOne(void* target, void* detour, F* original, const char* what)
{
    MH_STATUS st = MH_CreateHook(target, detour, reinterpret_cast<void**>(original));
    if (st == MH_OK)
        st = MH_EnableHook(target);
    if (st != MH_OK)
        BPVR_ERROR("culling trace: %s hook @ %p: %s", what, target, MH_StatusToString(st));
    return st == MH_OK;
}

template <int K> int HookAll(void** vt, void** same)
{
    auto need = [&](int slot) { return !same || vt[slot] != same[slot]; };
    int ok = 0;
    if (need(41)) ok += HookOne(vt[41], reinterpret_cast<void*>(&DispatchDetour<K>), &g_orig[K].dispatch, "Dispatch");
    if (need(42)) ok += HookOne(vt[42], reinterpret_cast<void*>(&DispatchIndirectDetour<K>), &g_orig[K].dispatchIndirect, "DispatchIndirect");
    if (need(46)) ok += HookOne(vt[46], reinterpret_cast<void*>(&CopyRegionDetour<K>), &g_orig[K].copyRegion, "CopySubresourceRegion");
    if (need(47)) ok += HookOne(vt[47], reinterpret_cast<void*>(&CopyResourceDetour<K>), &g_orig[K].copyResource, "CopyResource");
    if (need(67)) ok += HookOne(vt[67], reinterpret_cast<void*>(&CsSrvDetour<K>), &g_orig[K].srv, "CSSetShaderResources");
    if (need(68)) ok += HookOne(vt[68], reinterpret_cast<void*>(&CsUavDetour<K>), &g_orig[K].uav, "CSSetUnorderedAccessViews");
    if (need(69)) ok += HookOne(vt[69], reinterpret_cast<void*>(&CsShaderDetour<K>), &g_orig[K].shader, "CSSetShader");
    if (need(71)) ok += HookOne(vt[71], reinterpret_cast<void*>(&CsCbDetour<K>), &g_orig[K].cb, "CSSetConstantBuffers");
    if (need(53)) ok += HookOne(vt[53], reinterpret_cast<void*>(&ClearDsvDetour<K>), &g_orig[K].clearDsv, "ClearDepthStencilView");
    return ok;
}

std::string Hex(const uint8_t* old, const uint8_t* now, bool hasOld)
{
    std::string s;
    for (int i = 0; i < 16; ++i)
    {
        uint32_t a = 0, b = 0;
        memcpy(&b, now + i * 4, 4);
        if (hasOld)
            memcpy(&a, old + i * 4, 4);
        char t[48];
        if (hasOld && a != b)
        {
            float fa, fb;
            memcpy(&fa, &a, 4);
            memcpy(&fb, &b, 4);
            snprintf(t, sizeof(t), " [%08X>%08X (%g>%g)]", a, b, fa, fb);
        }
        else
            snprintf(t, sizeof(t), " %08X", b);
        s += t;
    }
    return s;
}

// v2 analysis (under g_m). A value / offset "vanishes with the goggles" when it's in S1 and S2, in at least two of R1-R4,
// and in none of H2-H4 (H1 may still hold the old frame).
bool InS(const std::vector<bool>& in) { return in[0] && in[1]; }
bool Vanishes(const std::vector<bool>& in)
{
    int r = 0;
    for (int i = kShowAt; i < kFrames; ++i)
        r += in[i];
    return InS(in) && r >= 2 && !in[3] && !in[4] && !in[5];
}
bool Appears(const std::vector<bool>& in) { return !in[0] && !in[1] && in[3] && in[4] && in[5]; }

std::string Dwords(const uint8_t* p, size_t n)
{
    std::string s;
    for (size_t i = 0; i + 4 <= n; i += 4)
    {
        uint32_t v;
        memcpy(&v, p + i, 4);
        char t[12];
        snprintf(t, sizeof(t), " %08X", v);
        s += t;
    }
    return s;
}

std::string Ranges(const std::vector<unsigned>& sorted, size_t maxRanges)
{
    std::string s;
    size_t n = 0;
    for (size_t i = 0; i < sorted.size() && n < maxRanges;)
    {
        size_t j = i;
        while (j + 1 < sorted.size() && sorted[j + 1] == sorted[j] + 20)
            ++j;
        char t[40];
        snprintf(t, sizeof(t), j > i ? " %u-%u" : " %u", sorted[i], sorted[j]);
        s += t;
        ++n;
        i = j + 1;
    }
    if (n >= maxRanges)
        s += " ...";
    return s;
}

void AnalyseArgs(FILE* f, const std::map<void*, std::vector<unsigned>>& candidates);
void AnalyseV2(FILE* f)
{
    fprintf(f, "\n== V2: RECORD LISTS (dynamic SRV buffers <= 1 MB, the frame's last snapshot) -- records that vanish with the goggles ==\n");
    std::map<void*, std::vector<unsigned>> candidates; // buffer -> S2 indices
    for (const auto& kv : g_snap[1])
    {
        void* res = kv.first;
        if (!g_snap[0].count(res))
            continue;
        const unsigned stride = g_snapStride[res];
        if (!stride)
            continue;
        // value -> frames it's in; S2 value -> its indices
        std::map<std::string, std::vector<bool>> in;
        for (int fr = 0; fr < kFrames; ++fr)
        {
            const auto it = g_snap[fr].find(res);
            if (it == g_snap[fr].end())
                continue;
            const std::vector<uint8_t>& b = it->second;
            for (size_t o = 0; o + stride <= b.size(); o += stride)
            {
                std::string v(reinterpret_cast<const char*>(b.data() + o), stride);
                if (v.find_first_not_of('\0') == std::string::npos)
                    continue;
                auto& flags = in[v];
                flags.resize(kFrames);
                flags[fr] = true;
            }
        }
        int vanish = 0, appear = 0;
        for (const auto& e : in)
        {
            vanish += Vanishes(e.second);
            appear += Appears(e.second);
        }
        const std::vector<uint8_t>& s2 = kv.second;
        fprintf(f, "  %p %s (stride %u, %zu records): %d vanish, %d appear\n", res, g_desc[res].c_str(), stride, s2.size() / stride, vanish, appear);
        if (!vanish || vanish > 300)
            continue;
        int shown = 0;
        for (size_t o = 0; o + stride <= s2.size(); o += stride)
        {
            std::string v(reinterpret_cast<const char*>(s2.data() + o), stride);
            const auto e = in.find(v);
            if (e == in.end() || !Vanishes(e->second))
                continue;
            candidates[res].push_back(static_cast<unsigned>(o / stride));
            if (shown++ < 60)
                fprintf(f, "      S2 #%zu:%s\n", o / stride, Dwords(s2.data() + o, stride).c_str());
        }
    }
    // The same frame's draws.
    fprintf(f, "\n== V2: INDIRECT DRAWS per frame (args buffer: count, offsets as ranges of 20-byte slots) ==\n");
    std::map<void*, std::vector<unsigned>> drawnS2;
    for (const auto& d : g_drawn[1])
        drawnS2[d.first].push_back(d.second);
    for (auto& kv : drawnS2)
    {
        std::sort(kv.second.begin(), kv.second.end());
        int counts[kFrames] = {};
        for (int fr = 0; fr < kFrames; ++fr)
            for (const auto& d : g_drawn[fr])
                counts[fr] += d.first == kv.first;
        std::string c;
        for (int fr = 0; fr < kFrames; ++fr)
            c += std::to_string(counts[fr]) + (fr + 1 < kFrames ? "," : "");
        fprintf(f, "  args %p %s: per frame %s\n    S2 offsets:%s\n", kv.first, g_desc[kv.first].c_str(), c.c_str(), Ranges(kv.second, 400).c_str());
    }
    for (const auto& kv : candidates)
    {
        std::string idx;
        for (unsigned i : kv.second)
            idx += " " + std::to_string(i) + "(*20=" + std::to_string(i * 20) + ")";
        fprintf(f, "  vanishing records of %p, S2 indices:%s\n", kv.first, idx.c_str());
    }
    // UpdateSubresource by offset.
    AnalyseArgs(f, candidates);
    fprintf(f, "\n== V2: UpdateSubresource by (buffer, offset) -- offsets whose upload vanishes / appears with the goggles hidden ==\n");
    std::map<void*, std::map<unsigned, std::vector<bool>>> upd;
    for (int fr = 0; fr < kFrames; ++fr)
        for (const auto& kv : g_upd[fr])
        {
            auto& flags = upd[kv.first.first][kv.first.second];
            flags.resize(kFrames);
            flags[fr] = true;
        }
    for (const auto& b : upd)
    {
        int vanish = 0, appear = 0, steady = 0;
        for (const auto& o : b.second)
        {
            vanish += Vanishes(o.second);
            appear += Appears(o.second);
            steady += InS(o.second);
        }
        if (!vanish && !appear)
            continue;
        fprintf(f, "  %p %s: %zu offsets, %d in S1+S2, %d vanish, %d appear\n", b.first, g_desc[b.first].c_str(), b.second.size(), steady, vanish, appear);
        int shown = 0;
        for (const auto& o : b.second)
        {
            if (!Vanishes(o.second) && !Appears(o.second))
                continue;
            if (shown++ >= 40)
                break;
            const int from = Vanishes(o.second) ? 1 : 4;
            const auto it = g_upd[from].find({b.first, o.first});
            const std::vector<uint8_t>* bytes = it != g_upd[from].end() ? &it->second : nullptr;
            fprintf(f, "      %s @ %u (%zu B):%s\n", Vanishes(o.second) ? "vanishes" : "appears", o.first, bytes ? bytes->size() : size_t{0},
                    bytes ? Dwords(bytes->data(), std::min<size_t>(bytes->size(), 96)).c_str() : "");
        }
    }
    fprintf(f, "\n");
}

// End of S2 (Present thread = the game's immediate-context thread): copy the most drawn args buffer and the part
// table into staging buffers, read in Analyse.
ID3D11Buffer* StageCopy(ID3D11Resource* src)
{
    D3D11_BUFFER_DESC d{};
    if (!src || !IsBuffer(src, &d))
        return nullptr;
    ID3D11Device* dev = nullptr;
    src->GetDevice(&dev);
    if (!dev)
        return nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    D3D11_BUFFER_DESC s{};
    s.ByteWidth = d.ByteWidth;
    s.Usage = D3D11_USAGE_STAGING;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* staging = nullptr;
    if (ctx && SUCCEEDED(dev->CreateBuffer(&s, nullptr, &staging)) && staging)
        ctx->CopyResource(staging, src);
    if (ctx)
        ctx->Release();
    dev->Release();
    return staging;
}

void CopyAtEndOfS2()
{
    std::map<void*, int> perArgs;
    void* best = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_m);
        for (const auto& d : g_drawn[1])
            ++perArgs[d.first];
        int most = 0;
        for (const auto& kv : perArgs)
            if (kv.second > most)
                most = kv.second, best = kv.first;
    }
    void* second = nullptr;
    {
        int most = 0;
        for (const auto& kv : perArgs)
            if (kv.first != best && kv.second > most)
                most = kv.second, second = kv.first;
    }
    g_argsSource2 = second;
    g_args2[0] = StageCopy(static_cast<ID3D11Resource*>(second));
    g_argsSource = best;
    g_argsStaging = StageCopy(static_cast<ID3D11Resource*>(best));
    g_partStaging = StageCopy(g_partTable);
    BPVR_LOG("culling trace: args buffer %p (%d draws in S2) %s, part table %p %s", best, best ? perArgs[best] : 0, g_argsStaging ? "copied" : "NOT copied",
             static_cast<void*>(g_partTable), g_partStaging ? "copied" : "NOT copied");
}

bool ReadStaging(ID3D11Buffer* b, std::vector<uint8_t>* out)
{
    if (!b)
        return false;
    ID3D11Device* dev = nullptr;
    b->GetDevice(&dev);
    ID3D11DeviceContext* ctx = nullptr;
    if (dev)
        dev->GetImmediateContext(&ctx);
    bool ok = false;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (ctx && SUCCEEDED(ctx->Map(b, 0, D3D11_MAP_READ, 0, &m)) && m.pData)
    {
        D3D11_BUFFER_DESC d{};
        b->GetDesc(&d);
        out->assign(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + d.ByteWidth);
        ctx->Unmap(b, 0);
        ok = true;
    }
    if (ctx)
        ctx->Release();
    if (dev)
        dev->Release();
    return ok;
}

// (under g_m) The S2 args slots, the vanishing records, and what ties them.
// (v4, 2026-12-11) The same args buffer at the end of H3 (k 0) and R3 (k 1).
void CopyArgsLater(int k)
{
    if (g_argsSource && !g_argsLater[k])
        g_argsLater[k] = StageCopy(static_cast<ID3D11Resource*>(g_argsSource));
    if (g_argsSource2 && !g_args2[k + 1])
        g_args2[k + 1] = StageCopy(static_cast<ID3D11Resource*>(g_argsSource2));
}

// (under g_m) Mesh parts by (indexCount, startIndex, baseVertex) drawn with a non-zero count in a frame's args.
using Part = std::array<uint32_t, 3>;
std::map<Part, std::vector<unsigned>> PartsOf(const std::vector<uint8_t>& args, int frame, void* source)
{
    std::map<Part, std::vector<unsigned>> out;
    for (const auto& d : g_drawn[frame])
    {
        if (d.first != source || d.second + 20 > args.size())
            continue;
        uint32_t a[5];
        memcpy(a, args.data() + d.second, 20);
        if (a[0] && a[1])
            out[{a[0], a[2], a[3]}].push_back(d.second);
    }
    return out;
}

void AnalyseParts(FILE* f, const std::vector<uint8_t>& s2args, const std::vector<uint8_t>& partTable)
{
    std::vector<uint8_t> h3, r3;
    const bool haveH = ReadStaging(g_argsLater[0], &h3), haveR = ReadStaging(g_argsLater[1], &r3);
    fprintf(f, "\n== V4: MESH PARTS (indexCount, startIndex, baseVertex) drawn in S2 and R3 but not in H3 (args read: H3 %s, R3 %s) ==\n",
            haveH ? "yes" : "NO", haveR ? "yes" : "NO");
    if (haveH && haveR && !s2args.empty())
    {
        auto s = PartsOf(s2args, 1, g_argsSource), h = PartsOf(h3, 4, g_argsSource), r = PartsOf(r3, 8, g_argsSource);
        // (v7) and the second args buffer's parts
        std::vector<uint8_t> b2[3];
        bool have2 = true;
        for (int k = 0; k < 3; ++k)
            have2 = ReadStaging(g_args2[k], &b2[k]) && have2;
        if (have2 && g_argsSource2)
        {
            for (auto& kv : PartsOf(b2[0], 1, g_argsSource2))
                s[kv.first].insert(s[kv.first].end(), kv.second.begin(), kv.second.end());
            for (auto& kv : PartsOf(b2[1], 4, g_argsSource2))
                h[kv.first].insert(h[kv.first].end(), kv.second.begin(), kv.second.end());
            for (auto& kv : PartsOf(b2[2], 8, g_argsSource2))
                r[kv.first].insert(r[kv.first].end(), kv.second.begin(), kv.second.end());
        }
        fprintf(f, "  second args buffer %p: %s\n", g_argsSource2, have2 ? "read" : "NOT read");
        fprintf(f, "  parts drawn: S2 %zu, H3 %zu, R3 %zu\n", s.size(), h.size(), r.size());
        int n = 0;
        settings::gNvgPartCount = 0;
        for (const auto& kv : s)
        {
            if (h.count(kv.first) || !r.count(kv.first))
                continue;
            std::string slots;
            for (unsigned o : kv.second)
                slots += " " + std::to_string(o);
            if (n < 32)
            {
                settings::gNvgParts[n][0] = kv.first[0];
                settings::gNvgParts[n][1] = kv.first[1];
                settings::gNvgParts[n][2] = 0xFFFFFFFFu;
                // (v5) the part-table entries holding this start index
                for (size_t e = 0; e + 36 <= partTable.size(); e += 36)
                {
                    uint32_t w[9];
                    memcpy(w, partTable.data() + e, 36);
                    bool has = false;
                    for (uint32_t x : w)
                        has = has || x == kv.first[1];
                    if (!has)
                        continue;
                    if (settings::gNvgParts[n][2] == 0xFFFFFFFFu)
                        settings::gNvgParts[n][2] = static_cast<uint32_t>(e / 36);
                    fprintf(f, "      part table #%zu:%s\n", e / 36, Dwords(partTable.data() + e, 36).c_str());
                }
                settings::gNvgPartCount = n + 1;
            }
            fprintf(f, "  NVG? indexCount %u, startIndex %u, baseVertex %d -- S2 slots%s\n", kv.first[0], kv.first[1], static_cast<int>(kv.first[2]),
                    slots.c_str());
            // where the start index shows up in the S2 record lists
            int shown = 0;
            for (const auto& snap : g_snap[1])
            {
                const unsigned stride = g_snapStride[snap.first];
                for (size_t o = 0; o + 4 <= snap.second.size() && shown < 4; o += 4)
                {
                    uint32_t v;
                    memcpy(&v, snap.second.data() + o, 4);
                    if (v != kv.first[1])
                        continue;
                    const size_t rec = o / stride * stride;
                    fprintf(f, "      in %p record #%zu (dword %zu):%s\n", snap.first, o / stride, (o - rec) / 4,
                            Dwords(snap.second.data() + rec, stride).c_str());
                    ++shown;
                }
            }
            ++n;
        }
        fprintf(f, "  %d part(s) vanish with the goggles\n", n);
        settings::gNvgPartSearch = n > 0; // (game.cpp: find these start indices in the goggles' mesh objects)
        // and parts in H3 not in S2 / R3 (what replaced them, if anything)
        int appear = 0;
        for (const auto& kv : h)
            if (!s.count(kv.first) && !r.count(kv.first))
                ++appear;
        fprintf(f, "  %d part(s) only in H3\n", appear);
    }
    for (ID3D11Buffer*& b : g_args2)
        if (b)
        {
            b->Release();
            b = nullptr;
        }
    for (ID3D11Buffer*& b : g_argsLater)
        if (b)
        {
            b->Release();
            b = nullptr;
        }
}

void AnalyseArgs(FILE* f, const std::map<void*, std::vector<unsigned>>& candidates)
{
    std::vector<uint8_t> args, parts;
    const bool haveArgs = ReadStaging(g_argsStaging, &args), haveParts = ReadStaging(g_partStaging, &parts);
    AnalyseParts(f, args, haveParts ? parts : std::vector<uint8_t>{}); // (v4: the parts that vanish with the goggles)
    fprintf(f, "\n== V3: S2 ARGS SLOTS of %p (%s): offset: indexCount instanceCount startIndex baseVertex startInstance ==\n", g_argsSource,
            haveArgs ? "read" : "NOT read");
    std::vector<unsigned> drawn;
    for (const auto& d : g_drawn[1])
        if (d.first == g_argsSource)
            drawn.push_back(d.second);
    std::sort(drawn.begin(), drawn.end());
    std::vector<std::array<uint32_t, 5>> slots;
    for (unsigned off : drawn)
    {
        std::array<uint32_t, 5> a{};
        if (haveArgs && off + 20 <= args.size())
            memcpy(a.data(), args.data() + off, 20);
        slots.push_back(a);
        fprintf(f, "  %6u: %u %u %u %d %u\n", off, a[0], a[1], a[2], static_cast<int>(a[3]), a[4]);
    }
    // Vanishing records vs slots: any record dword equal to a slot's start index, base vertex or start instance.
    fprintf(f, "\n== V3: VANISHING RECORDS vs S2 SLOTS (a record dword equal to a slot's startIndex / baseVertex / startInstance) ==\n");
    for (const auto& kv : candidates)
    {
        const auto snap = g_snap[1].find(kv.first);
        if (snap == g_snap[1].end())
            continue;
        const unsigned stride = g_snapStride[kv.first];
        for (unsigned idx : kv.second)
        {
            const uint8_t* rec = snap->second.data() + static_cast<size_t>(idx) * stride;
            std::string hits;
            for (unsigned w = 0; w + 4 <= stride; w += 4)
            {
                uint32_t v;
                memcpy(&v, rec + w, 4);
                if (v == 0)
                    continue;
                for (size_t s = 0; s < slots.size(); ++s)
                {
                    const char* what = slots[s][2] == v ? "startIndex" : slots[s][3] == v ? "baseVertex" : slots[s][4] == v ? "startInstance" : nullptr;
                    if (!what)
                        continue;
                    char t[96];
                    snprintf(t, sizeof(t), " [dword %u = slot %u %s]", w / 4, drawn[s], what);
                    hits += t;
                }
            }
            fprintf(f, "  %p #%u:%s ->%s\n", kv.first, idx, Dwords(rec, stride).c_str(), hits.empty() ? " no slot matches" : hits.c_str());
            // the record's dwords as part-table indices
            if (haveParts)
                for (unsigned w = 0; w + 4 <= stride; w += 4)
                {
                    uint32_t v;
                    memcpy(&v, rec + w, 4);
                    if (v && static_cast<size_t>(v) * 36 + 36 <= parts.size())
                        fprintf(f, "      dword %u as a part-table index: %s\n", w / 4, Dwords(parts.data() + static_cast<size_t>(v) * 36, 36).c_str());
                }
        }
    }
    if (g_argsStaging)
        g_argsStaging->Release();
    if (g_partStaging)
        g_partStaging->Release();
    if (g_partTable)
        g_partTable->Release();
    g_argsStaging = g_partStaging = nullptr;
    g_partTable = nullptr;
}

void Analyse()
{
    std::lock_guard<std::mutex> lock(g_m);
    const std::string path = ModuleFolder() + "bpvr_culltrace.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "w") != 0 || !f)
    {
        BPVR_ERROR("culling trace: can't write %s", path.c_str());
        return;
    }
    fprintf(f, "CULLING TRACE -- frames S1 S2 (goggles shown), H1-H4 (hidden), R1-R4 (shown again)\n\n-- uploads per frame (Map WRITE_DISCARD + "
               "UpdateSubresource; NO_OVERWRITE maps counted, not read):\n");
    for (int i = 0; i < kFrames; ++i)
    {
        size_t bytes = 0;
        for (const auto& kv : g_up[i])
            bytes += kv.second.size;
        int nOver = 0;
        for (const auto& kv : g_noOverwrite[i])
            nOver += kv.second;
        fprintf(f, "   %s: %zu uploads, %.1f MB, %d NO_OVERWRITE maps\n", kFrameNames[i], g_up[i].size(), bytes / 1048576.0, nOver);
    }
    AnalyseV2(f);
    fprintf(f, "\n-- S1: %d dispatches, %d write an indirect-args buffer; distinct (shader, UAVs):\n", g_dispatchCount, g_argsDispatchCount);
    for (const auto& kv : g_dispatches)
    {
        const Dispatch& d = kv.second;
        fprintf(f, "   CS %p x%d, %s\n      UAVs: %s\n      SRVs: %s\n      CBs: %s\n", d.cs, d.count, d.groups.c_str(), d.uavs.c_str(), d.srvs.c_str(),
                d.cbs.c_str());
    }
    fprintf(f, "\n-- S1: buffer copies (dst <- src), * = into a culling input:\n");
    std::set<void*> copySources;
    for (const auto& kv : g_copies)
    {
        const Copy& c = kv.second;
        const bool in = g_cullInputs.count(c.dst) != 0;
        if (in)
            copySources.insert(c.src);
        fprintf(f, "  %s %p (%s) at %u <- %p (%s) [%u, %u) x%d\n", in ? "*" : " ", c.dst, g_desc[c.dst].c_str(), c.dstX, c.src, g_desc[c.src].c_str(), c.srcL,
                c.srcR, c.count);
    }
    // Per resource: uploads per frame, changed blocks in H, reverted in R, new / missing keys.
    struct Res
    {
        int count[kFrames] = {};
        int changed[kFrames] = {};
        int newKeys[kFrames] = {};
        int missing[kFrames] = {};
        int reverted = 0, changedAll = 0;
    };
    std::map<void*, Res> res;
    for (int i = 0; i < kFrames; ++i)
        for (const auto& kv : g_up[i])
            ++res[kv.first.first].count[i];
    for (int i = kHideAt; i < kShowAt; ++i)
        for (const auto& kv : g_up[1])
            if (!g_up[i].count(kv.first))
                ++res[kv.first.first].missing[i];
    for (const Diff& d : g_diffs)
    {
        Res& r = res[d.key.first];
        if (d.newKey)
        {
            ++r.newKeys[d.frame];
            continue;
        }
        ++r.changed[d.frame];
        ++r.changedAll;
        // back to S2 in an R frame?
        const auto s2 = g_up[1].find(d.key);
        const size_t b = d.blk;
        for (int i = kShowAt; i < kFrames; ++i)
        {
            const auto rk = g_up[i].find(d.key);
            if (rk != g_up[i].end() && b < rk->second.blocks.size() && b < s2->second.blocks.size() && rk->second.blocks[b] == s2->second.blocks[b])
            {
                ++r.reverted;
                break;
            }
        }
    }
    std::vector<std::pair<void*, Res>> ranked;
    for (const auto& kv : res)
    {
        const Res& r = kv.second;
        int hNew = 0, hMiss = 0;
        for (int i = kHideAt; i < kShowAt; ++i)
            hNew += r.newKeys[i], hMiss += r.missing[i];
        if (r.changedAll || hNew || hMiss)
            ranked.push_back(kv);
    }
    auto score = [&](const std::pair<void*, Res>& p) {
        const bool input = g_cullInputs.count(p.first) || copySources.count(p.first);
        return (input ? 1000000 : 0) + (p.second.reverted ? 100000 : 0) - std::min(p.second.changedAll, 99999);
    };
    std::sort(ranked.begin(), ranked.end(), [&](const auto& a, const auto& b) { return score(a) > score(b); });
    fprintf(f, "\n-- %zu resources with uploads that changed while the goggles were hidden (C = culling input, S = copy source into one):\n",
            ranked.size());
    fprintf(f, "   per frame: uploads | changed blocks (H) | new uploads (H) | S2 uploads missing (H); reverted = changed blocks back to S2 in R\n");
    for (const auto& kv : ranked)
    {
        const Res& r = kv.second;
        std::string counts, changed, news, miss;
        for (int i = 0; i < kFrames; ++i)
            counts += std::to_string(r.count[i]) + (i + 1 < kFrames ? "," : "");
        for (int i = kHideAt; i < kShowAt; ++i)
        {
            changed += std::to_string(r.changed[i]) + (i + 1 < kShowAt ? "," : "");
            news += std::to_string(r.newKeys[i]) + (i + 1 < kShowAt ? "," : "");
            miss += std::to_string(r.missing[i]) + (i + 1 < kShowAt ? "," : "");
        }
        fprintf(f, "  %s%s %p %s\n      uploads %s | changed %s | new %s | missing %s | reverted %d of %d\n", g_cullInputs.count(kv.first) ? "C" : " ",
                copySources.count(kv.first) ? "S" : " ", kv.first, g_desc[kv.first].c_str(), counts.c_str(), changed.c_str(), news.c_str(), miss.c_str(),
                r.reverted, r.changedAll);
    }
    fprintf(f, "\n-- changed blocks of the first 25 resources above (16 dwords; [old>new (as floats)] where different):\n");
    for (size_t k = 0; k < ranked.size() && k < 25; ++k)
    {
        int shown = 0;
        for (const Diff& d : g_diffs)
        {
            if (d.key.first != ranked[k].first || shown >= 10)
                continue;
            fprintf(f, "   %p %s upload #%d @ %u%s:%s\n", d.key.first, kFrameNames[d.frame], d.key.second, d.offset, d.newKey ? " (NEW upload)" : "",
                    Hex(d.oldB, d.newB, d.hasOld).c_str());
            ++shown;
        }
    }
    fclose(f);
    int reverted = 0;
    for (const auto& kv : ranked)
        reverted += kv.second.reverted > 0;
    BPVR_LOG("culling trace: %d args-writing dispatches (%zu distinct), %zu culling inputs, %zu resources changed with the goggles hidden (%d "
             "reverted when shown) -- bpvr_culltrace.txt",
             g_argsDispatchCount, g_dispatches.size(), g_cullInputs.size(), ranked.size(), reverted);
    snprintf(settings::gCullTraceNote, sizeof(settings::gCullTraceNote), "done: %zu changed, %d reverted (bpvr_culltrace.txt)", ranked.size(), reverted);
}

// NVG PART LEARNING (2026-12-11; user: "we could just use the dpad nvg toggle to do the hide to discover, but only as
// needed"). The goggles' mesh parts (index count, start index) can't be read from their CPU objects (part search /
// memory scan: no route), and their start indices change between sessions -- so they're learnt by a brief hide: after a
// d-pad right press (the goggles flip down: the blink hides in the motion), when the current NVG model (gNvgModelKey,
// the added pieces) has no parts learnt this session. Learnt parts are kept per model for the session and published to
// settings::gNvgParts.
// v3 (15:49 log: v2 learnt 4 parts, the visible goggles not among them -- its end-of-frame copies of the args buffers
// held whatever culling pass ran last, shadows or the other view: 161-513 "parts" a frame): every indexed indirect draw
// into an eye-sized colour target gets its 20-byte args slot copied, on its own context, right before it draws -- so a
// frame's parts are exactly what was drawn into the eye images. Frames 0-4 shown, 7-12 hidden (gNvgForceHide from the
// end of 4; 5-6 let the hide land), 15-18 shown again. A part: drawn in >= 4 of the 5 shown frames, >= 3 of the 4
// after, <= 1 of the 6 hidden. The cut buffers = the args buffers the learnt parts were drawn from.
// TODO (REFACTOR, user 2026-12-11: "revisit this as a refactor until we can more positively ID the goggles"): the hide is a
// stopgap -- replace it once the goggles' parts can be identified directly (their CPU mesh data or another solid link).
constexpr int kLearnFrames = 19;
constexpr unsigned kLearnCap = 16384; // draws copied per frame
constexpr int kLearnShown[] = {0, 1, 2, 3, 4}, kLearnHidden[] = {7, 8, 9, 10, 11, 12}, kLearnAfter[] = {15, 16, 17, 18};
constexpr int kLearnHideAt = 4, kLearnShowAt = 12; // (end of these frames)
std::atomic<int> g_learnFrame{-1};
std::atomic<unsigned long long> g_learnAt{0};
std::atomic<bool> g_learnForced{false};
// (16:51 hang: this was Install's device -- the mod's throwaway device for finding the vtables, released right after;
// creating the slot buffers on it froze the game when learning started. Now the game's own, from its first indirect draw.)
std::atomic<ID3D11Device*> g_learnDevice{nullptr};
ID3D11Buffer* g_learnSlots[kLearnFrames] = {};         // per frame: the copied slots (GPU buffer, read at the end)
std::atomic<unsigned> g_learnCount[kLearnFrames] = {}; // draws copied per frame
void* g_learnSrcOf[kLearnFrames][kLearnCap];           // the args buffer of each copied draw
int g_learnWait = 0;
struct Learnt
{
    std::vector<std::array<uint32_t, 2>> parts;
    void* src[2] = {};
};
std::map<unsigned long long, Learnt> g_learnt;
std::set<unsigned long long> g_relearn; // (STALE PARTS: learnt keys whose parts weren't found again: learn at the next d-pad press)
unsigned long long g_publishedKey = ~0ull;

void Publish(const Learnt* l)
{
    const int n = l ? static_cast<int>(std::min<size_t>(l->parts.size(), 32)) : 0;
    for (int i = 0; i < n; ++i)
    {
        settings::gNvgParts[i][0] = l->parts[i][0];
        settings::gNvgParts[i][1] = l->parts[i][1];
        settings::gNvgParts[i][2] = 0xFFFFFFFFu;
    }
    settings::gNvgPartCount = n;
    if (l)
        nvgcut::SetArgsBuffers(l->src[0], l->src[1]); // (NVG LENS CUT: the buffers these parts are drawn from)
}

bool EyeColourTarget(ID3D11DeviceContext* c)
{
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv)
        return false;
    ID3D11Resource* r = nullptr;
    rtv->GetResource(&r);
    rtv->Release();
    bool ok = false;
    ID3D11Texture2D* t = nullptr;
    if (r && SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        ok = d.Width >= 1024 && d.Height >= 1024;
        t->Release();
    }
    if (r)
        r->Release();
    return ok;
}

void FreeLearnSlots()
{
    for (auto*& b : g_learnSlots)
        if (b)
        {
            b->Release();
            b = nullptr;
        }
}

// ONE READBACK, NOT WAITED FOR (2026-12-15, review CT-1: the 19 learn frames were read with 19 back-to-back StageCopy +
// blocking Map(READ) on the Present thread -- the first drained the GPU queue, each later one another round trip: a freeze
// of several frames on top of the intended blink). At the end all 19 slot buffers are copied into ONE staging buffer (each
// at frame * its size), mapped with DO_NOT_WAIT on the next Presents; only after 60 still-drawing tries does it wait.
// LearnAnalyse returns false while that readback isn't back yet (LearnFrame calls it again next Present).
ID3D11Buffer* g_learnStaging = nullptr;
bool g_learnStaged[kLearnFrames] = {};
int g_learnReadTries = 0;
constexpr UINT kLearnFrameBytes = kLearnCap * 20;

bool LearnAnalyse()
{
    ID3D11Device* dev = g_learnDevice.load();
    ID3D11DeviceContext* imm = nullptr;
    if (dev)
        dev->GetImmediateContext(&imm);
    if (!g_learnStaging && imm)
    {
        D3D11_BUFFER_DESC s{};
        s.ByteWidth = kLearnFrameBytes * kLearnFrames;
        s.Usage = D3D11_USAGE_STAGING;
        s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(dev->CreateBuffer(&s, nullptr, &g_learnStaging)) && g_learnStaging)
        {
            for (int f = 0; f < kLearnFrames; ++f)
            {
                g_learnStaged[f] = g_learnSlots[f] != nullptr;
                if (g_learnStaged[f])
                    imm->CopySubresourceRegion(g_learnStaging, 0, kLearnFrameBytes * f, 0, 0, g_learnSlots[f], 0, nullptr);
            }
            g_learnReadTries = 0;
            imm->Release();
            return false; // (read from the next Present on)
        }
        BPVR_ERROR("nvg learn: the readback buffer NOT made: nothing read");
    }
    std::vector<uint8_t> all;
    bool mapped = false;
    if (g_learnStaging && imm)
    {
        D3D11_MAPPED_SUBRESOURCE m{};
        const bool wait = ++g_learnReadTries > 60;
        const HRESULT hr = imm->Map(g_learnStaging, 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
        {
            imm->Release();
            return false; // (the next Present tries again)
        }
        if (SUCCEEDED(hr) && m.pData)
        {
            all.assign(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(kLearnFrameBytes) * kLearnFrames);
            imm->Unmap(g_learnStaging, 0);
            mapped = true;
        }
    }
    if (imm)
        imm->Release();
    if (g_learnStaging)
    {
        g_learnStaging->Release();
        g_learnStaging = nullptr;
    }
    std::set<std::array<uint32_t, 2>> parts[kLearnFrames];
    std::map<std::array<uint32_t, 2>, std::map<void*, int>> srcOf;
    bool read = true;
    std::string draws;
    for (int f = 0; f < kLearnFrames; ++f)
    {
        const unsigned n = std::min(g_learnCount[f].load(), kLearnCap);
        draws += std::to_string(n) + (f + 1 < kLearnFrames ? "," : "");
        if (!mapped || !g_learnStaged[f])
        {
            read = false;
            continue;
        }
        const uint8_t* v = all.data() + static_cast<size_t>(kLearnFrameBytes) * f;
        for (unsigned i = 0; i < n && (i + 1) * 20 <= kLearnFrameBytes; ++i)
        {
            uint32_t a[5];
            memcpy(a, v + static_cast<size_t>(i) * 20, 20);
            if (!a[0] || !a[1])
                continue;
            const std::array<uint32_t, 2> p{a[0], a[2]};
            parts[f].insert(p);
            ++srcOf[p][g_learnSrcOf[f][i]];
        }
    }
    FreeLearnSlots();
    std::map<std::array<uint32_t, 2>, std::array<int, 3>> votes; // shown, hidden, after
    for (int f : kLearnShown)
        for (const auto& p : parts[f])
            ++votes[p][0];
    for (int f : kLearnHidden)
        for (const auto& p : parts[f])
            ++votes[p][1];
    for (int f : kLearnAfter)
        for (const auto& p : parts[f])
            ++votes[p][2];
    Learnt learnt;
    std::map<void*, int> srcVotes;
    for (const auto& kv : votes)
        if (kv.second[0] >= 4 && kv.second[2] >= 3 && kv.second[1] <= 1)
        {
            learnt.parts.push_back(kv.first);
            for (const auto& s : srcOf[kv.first])
                srcVotes[s.first] += s.second;
        }
    for (int k = 0; k < 2; ++k)
    {
        int most = 0;
        for (const auto& kv : srcVotes)
            if (kv.second > most && kv.first != learnt.src[0])
                most = kv.second, learnt.src[k] = kv.first;
    }
    std::string counts;
    for (int f = 0; f < kLearnFrames; ++f)
        counts += std::to_string(parts[f].size()) + (f + 1 < kLearnFrames ? "," : "");
    const unsigned long long key = settings::gNvgModelKey;
    std::string list;
    for (const auto& p : learnt.parts)
        list += " " + std::to_string(p[0]) + "/" + std::to_string(p[1]);
    BPVR_LOG("nvg learn: model %016llX: %zu part(s) (eye-image draws per frame %s; parts per frame %s; slots %s; args buffers %p %p):%s", key,
             learnt.parts.size(), draws.c_str(), counts.c_str(), read ? "read" : "NOT all read", learnt.src[0], learnt.src[1], list.c_str());
    if (learnt.parts.empty() || learnt.parts.size() > 48)
    {
        snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "%s (%zu parts): look at the lowered NVG and try again",
                 learnt.parts.empty() ? "nothing learnt" : "too many", learnt.parts.size());
        return true;
    }
    g_learnt[key] = learnt;
    g_relearn.erase(key);
    settings::NoteNvgLearnt(key); // (NVG PROFILES: a known NVG now -- found by its pieces whatever is added after it)
    g_publishedKey = key;
    Publish(&learnt);
    snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "learnt %zu parts of this NVG", learnt.parts.size());
    return true;
}

// (STALE PARTS, 2026-12-11; user: the cut worked across NVG switches, then after a gear change in the menu none were cut.
// The goggles' mesh is streamed back into the shared index buffer at a new place, so the learnt start indices no longer
// match.) The parts of one mesh keep their index counts and move together: find, among the current args slots, the shift
// that puts most learnt parts on a slot with their index count, take those, repeat for the rest (another piece). A part
// left alone in its group only counts if its index count is on one slot only. All parts placed = relocated; else the next
// d-pad press learns them again (the brief hide).

bool Relocate(Learnt& l, const std::vector<std::array<uint32_t, 2>>& slots, std::string* how)
{
    std::map<uint32_t, std::vector<uint32_t>> startsOf;
    for (const auto& s : slots)
        startsOf[s[0]].push_back(s[1]);
    const size_t n = l.parts.size();
    std::vector<long long> shift(n, 0);
    std::vector<bool> placed(n, false);
    size_t left = n;
    while (left)
    {
        std::map<long long, std::set<size_t>> votes;
        for (size_t i = 0; i < n; ++i)
            if (!placed[i])
                if (const auto it = startsOf.find(l.parts[i][0]); it != startsOf.end())
                    for (uint32_t s : it->second)
                        votes[static_cast<long long>(s) - l.parts[i][1]].insert(i);
        long long best = 0;
        size_t bestCount = 0;
        for (const auto& kv : votes)
            if (kv.second.size() > bestCount || (kv.second.size() == bestCount && std::llabs(kv.first) < std::llabs(best)))
                best = kv.first, bestCount = kv.second.size();
        if (!bestCount)
            break;
        if (bestCount == 1)
        {
            // (a lone part: only if its index count is on one slot only)
            const size_t i = *votes[best].begin();
            if (startsOf[l.parts[i][0]].size() != 1)
                break;
        }
        for (size_t i : votes[best])
        {
            placed[i] = true;
            shift[i] = best;
            --left;
        }
        *how += " " + std::to_string(bestCount) + "@" + std::to_string(best);
    }
    if (left)
        return false;
    for (size_t i = 0; i < n; ++i)
        l.parts[i][1] = static_cast<uint32_t>(static_cast<long long>(l.parts[i][1]) + shift[i]);
    return true;
}

void StaleFrame(unsigned long long key, unsigned long long now)
{
    static unsigned long long nextTry = 0;
    static bool asked = false;
    const auto it = g_learnt.find(key);
    if (!key || it == g_learnt.end() || g_learnFrame.load() >= 0)
        return;
    if (!asked && nvgcut::Stale() && now >= nextTry)
    {
        nvgcut::RequestSnapshot();
        asked = true;
        nextTry = now + 4000;
        return;
    }
    std::vector<std::array<uint32_t, 2>> slots;
    if (!asked || !nvgcut::TakeSnapshot(&slots))
        return;
    asked = false;
    Learnt moved = it->second;
    std::string how;
    // (2026-12-26: a learn that found no parts -- live 09:45, "0 part(s)" -- is never "all relocated": learnt again below)
    if (!moved.parts.empty() && Relocate(moved, slots, &how))
    {
        bool same = true;
        for (size_t i = 0; i < moved.parts.size(); ++i)
            same = same && moved.parts[i] == it->second.parts[i];
        if (same)
        {
            BPVR_LOG("nvg lens cut: no goggle draw cut for 1.5 s, but the learnt parts are all in the %zu args slots: (NVG raised / out of view?)",
                     slots.size());
            return;
        }
        it->second = moved;
        g_relearn.erase(key);
        Publish(&it->second);
        BPVR_LOG("nvg lens cut: the NVG %016llX's parts moved in the index buffer (streamed back in): %zu part(s) relocated, parts@shift:%s", key,
                 moved.parts.size(), how.c_str());
        snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "parts moved: relocated %zu", moved.parts.size());
        return;
    }
    // (2026-12-26; user: "NVG lens cutouts broke and wouldn't come back up ... Seems to happen when nvg's are turned on most of the
    // time" -- live 09:58-10:53: lost 6 times, the cut back only at a d-pad press, and three of the losses had 0 args slots: nothing
    // of the goggles drawn -- raised, out of view -- not moved.) No slots: the goggles aren't drawn now; nothing is marked lost (the
    // learnt parts stand for when they come back down).
    if (slots.empty())
    {
        static int emptyLogs = 0;
        if (emptyLogs++ < 20)
            BPVR_LOG("nvg lens cut: no goggle draw cut for 1.5 s and no args slots drawn (the goggles raised / out of view): the learnt parts kept");
        return;
    }
    if (!g_relearn.count(key))
        BPVR_LOG("nvg lens cut: no goggle draw cut for 1.5 s and the parts aren't found in the %zu args slots (placed:%s): learnt again %s",
                 slots.size(), how.empty() ? " none" : how.c_str(), nvg::NightVisionOn() ? "now (night vision is on)" : "at the next d-pad press");
    g_relearn.insert(key);
    snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "parts not found: lower the NVG (d-pad right) to learn again");
    // AUTOMATIC RE-LEARN (2026-12-26): with night vision on (the goggles down and drawn) the parts are learnt again by themselves (the
    // brief hide, as after a d-pad press) -- at most every 20 s, 30 times a session.
    {
        static unsigned long long lastAuto = 0;
        static int autos = 0;
        if (settings::kNvgLearn && nvg::NightVisionOn() && g_learnFrame.load() < 0 && !g_learnAt.load() && (!lastAuto || now - lastAuto >= 20000) &&
            autos < 30)
        {
            ++autos;
            lastAuto = now;
            g_learnAt.store(now + 500);
            BPVR_LOG("nvg lens cut: learning the NVG's parts again by itself (%d this session)", autos);
            snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "parts not found: learning again...");
        }
    }
}

void LearnFrame()
{
    const unsigned long long now = GetTickCount64();
    // The current model's parts, if learnt.
    const unsigned long long key = settings::gNvgModelKey;
    if (key != g_publishedKey && g_learnFrame.load() < 0)
    {
        g_publishedKey = key;
        const auto it = g_learnt.find(key);
        Publish(it != g_learnt.end() ? &it->second : nullptr);
        snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "%s",
                 !key ? "no NVG known (put it on in the menu)" : it != g_learnt.end() ? "this NVG's parts are known" : "lower the NVG (d-pad right) to learn its parts");
    }
    StaleFrame(key, now); // (STALE PARTS: relocate them, or learn again at the next d-pad press)
    if (settings::ConsumeNvgLearnButton())
    {
        g_learnForced.store(true);
        g_learnAt.store(now);
    }
    const int f = g_learnFrame.load();
    if (f < 0)
    {
        const unsigned long long at = g_learnAt.load();
        if (!at || now < at || g_frame.load() >= 0)
            return;
        g_learnAt.store(0);
        const bool forced = g_learnForced.exchange(false);
        if (settings::gNvgAddedCount <= 0 || !key)
        {
            if (forced)
                snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "no NVG known: take it off and on in the menu first");
            return;
        }
        if (!forced && (!settings::kNvgLearn || (g_learnt.count(key) && !g_relearn.count(key))))
            return;
        ID3D11Device* dev = g_learnDevice.load();
        if (!dev)
            return;
        FreeLearnSlots();
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = kLearnCap * 20;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE; // (a buffer needs a bind flag; only copied into and out of)
        bool made = true;
        for (int i = 0; i < kLearnFrames; ++i)
        {
            g_learnCount[i].store(0);
            made = SUCCEEDED(dev->CreateBuffer(&d, nullptr, &g_learnSlots[i])) && g_learnSlots[i] && made;
        }
        if (!made)
        {
            FreeLearnSlots();
            BPVR_ERROR("nvg learn: slot buffers NOT made");
            return;
        }
        g_learnFrame.store(0);
        snprintf(settings::gNvgLearnNote, sizeof(settings::gNvgLearnNote), "learning (the goggles blink)...");
        BPVR_LOG("nvg learn: started (model %016llX%s)", key, forced ? ", from the button" : ", after the d-pad");
        return;
    }
    if (f < kLearnFrames)
    {
        if (f == kLearnHideAt)
            settings::gNvgForceHide = true;
        if (f == kLearnShowAt)
            settings::gNvgForceHide = false;
        g_learnWait = 3;
        g_learnFrame.store(f + 1);
        return;
    }
    if (g_learnWait > 0)
    {
        --g_learnWait;
        return;
    }
    settings::gNvgForceHide = false;
    if (!LearnAnalyse())
        return; // (ONE READBACK, NOT WAITED FOR: back at a later Present)
    g_learnFrame.store(-1);
}

void Reset()
{
    std::lock_guard<std::mutex> lock(g_m);
    for (int i = 0; i < kFrames; ++i)
    {
        g_up[i].clear();
        g_noOverwrite[i].clear();
    }
    g_s2raw.clear();
    g_s2rawBytes = 0;
    g_nth.clear();
    g_desc.clear();
    g_diffs.clear();
    g_diffsPerKey.clear();
    g_dispatches.clear();
    g_dispatchCount = g_argsDispatchCount = 0;
    g_cullInputs.clear();
    g_copies.clear();
    for (int i = 0; i < kFrames; ++i)
    {
        g_snap[i].clear();
        g_upd[i].clear();
        g_updCount[i] = 0;
        g_drawn[i].clear();
    }
    g_snapStride.clear();
    g_open.clear();
}

} // namespace

void AfterMap(ID3D11Resource* res, D3D11_MAP type, HRESULT hr, const D3D11_MAPPED_SUBRESOURCE* out)
{
    const int f = g_frame.load(std::memory_order_relaxed);
    if (f < 0 || FAILED(hr) || !res || !out || !out->pData)
        return;
    if (type != D3D11_MAP_WRITE_NO_OVERWRITE && type != D3D11_MAP_WRITE_DISCARD)
        return;
    D3D11_BUFFER_DESC d{};
    if (!IsBuffer(res, &d))
        return;
    // v2: a dynamic SRV buffer up to 1 MB (the culling's record lists) -- snapshotted at its Unmap, either map type.
    // (v3, 2026-12-11: by resource, not per thread -- the record lists are mapped on one thread and unmapped on another.)
    Open o;
    o.data = out->pData;
    o.size = d.ByteWidth;
    o.snapshot = d.Usage == D3D11_USAGE_DYNAMIC && (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) && d.ByteWidth <= (1u << 20);
    o.discard = type == D3D11_MAP_WRITE_DISCARD;
    std::lock_guard<std::mutex> lock(g_m);
    if (type == D3D11_MAP_WRITE_NO_OVERWRITE)
        ++g_noOverwrite[f][res];
    if (!o.discard && !o.snapshot)
        return;
    if (o.snapshot)
        g_snapStride[res] = d.StructureByteStride ? d.StructureByteStride : 16;
    g_open[res] = o;
}

void BeforeUnmap(ID3D11Resource* res)
{
    const int f = g_frame.load(std::memory_order_relaxed);
    if (f < 0 || !res)
        return;
    Open o;
    {
        std::lock_guard<std::mutex> lock(g_m);
        const auto it = g_open.find(res);
        if (it == g_open.end())
            return;
        o = it->second;
        g_open.erase(it);
        if (o.snapshot)
        {
            const uint8_t* p = static_cast<const uint8_t*>(o.data);
            NoteDesc(res);
            g_snap[f][res].assign(p, p + o.size);
        }
    }
    if (o.discard)
        Capture(res, o.data, o.size, 0, 'M');
}

void BeforeUpdate(ID3D11Resource* dst, const D3D11_BOX* box, const void* src)
{
    const int f = g_frame.load(std::memory_order_relaxed);
    if (f < 0 || !dst || !src)
        return;
    D3D11_BUFFER_DESC d{};
    if (!IsBuffer(dst, &d))
        return;
    const unsigned off = box ? box->left : 0;
    const unsigned size = box ? (box->right > box->left ? box->right - box->left : 0) : d.ByteWidth;
    {
        // v2: by (buffer, offset), the first 256 bytes
        std::lock_guard<std::mutex> lock(g_m);
        if (g_updCount[f] < 300000)
        {
            const uint8_t* p = static_cast<const uint8_t*>(src);
            g_upd[f][{dst, off}].assign(p, p + std::min(size, 256u));
            ++g_updCount[f];
        }
    }
    Capture(dst, src, size, off, 'U');
}

void OnIndirectDrawTrace(void* args, unsigned offset);
void OnIndirectDraw(ID3D11DeviceContext* c, void* args, unsigned offset)
{
    // NVG PART LEARNING v3: this draw's args slot, copied on its own context right before it draws (eye images only).
    if (c && !g_learnDevice.load(std::memory_order_relaxed))
    {
        ID3D11Device* d = nullptr;
        c->GetDevice(&d); // (the game's device; the reference is kept)
        ID3D11Device* expected = nullptr;
        if (d && !g_learnDevice.compare_exchange_strong(expected, d))
            d->Release();
    }
    const int lf = g_learnFrame.load(std::memory_order_relaxed);
    if (lf >= 0 && lf < kLearnFrames && c && args && g_learnSlots[lf] && EyeColourTarget(c))
    {
        const unsigned i = g_learnCount[lf].fetch_add(1, std::memory_order_relaxed);
        if (i < kLearnCap)
        {
            g_learnSrcOf[lf][i] = args;
            const D3D11_BOX box{offset, 0, 0, offset + 20, 1, 1};
            c->CopySubresourceRegion(g_learnSlots[lf], 0, i * 20, 0, 0, static_cast<ID3D11Resource*>(static_cast<ID3D11Buffer*>(args)), 0, &box);
        }
    }
    OnIndirectDrawTrace(args, offset);
}
void OnIndirectDrawTrace(void* args, unsigned offset)
{
    const int f = g_frame.load(std::memory_order_relaxed);
    if (f < 0)
        return;
    std::lock_guard<std::mutex> lock(g_m);
    g_drawn[f].insert({args, offset});
}

void SetOwnCopy(bool on) { t_ownCopy = on; }

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** vi = *reinterpret_cast<void***>(immediate);
    const int ok = HookAll<0>(vi, nullptr);
    int okd = 0;
    ID3D11DeviceContext* deferred = nullptr;
    if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
    {
        void** vd = *reinterpret_cast<void***>(deferred);
        okd = HookAll<1>(vd, vi);
        Originals& a = g_orig[0];
        Originals& b = g_orig[1];
        if (vd[41] == vi[41]) b.dispatch = a.dispatch;
        if (vd[42] == vi[42]) b.dispatchIndirect = a.dispatchIndirect;
        if (vd[46] == vi[46]) b.copyRegion = a.copyRegion;
        if (vd[47] == vi[47]) b.copyResource = a.copyResource;
        if (vd[67] == vi[67]) b.srv = a.srv;
        if (vd[68] == vi[68]) b.uav = a.uav;
        if (vd[69] == vi[69]) b.shader = a.shader;
        if (vd[71] == vi[71]) b.cb = a.cb;
        if (vd[53] == vi[53]) b.clearDsv = a.clearDsv;
        deferred->Release();
    }
    BPVR_LOG("culling trace: %d immediate + %d deferred hooks (Dispatch, copies, CS bindings)", ok, okd);
}

void FrameTrace();
void Frame()
{
    LearnFrame(); // (NVG PART LEARNING)
    settings::gNvgLearning = g_learnFrame.load() >= 0 || g_frame.load() >= 0;
    FrameTrace();
}
void FrameTrace()
{
    if (settings::ConsumeCullTraceButton())
    {
        if (g_frame.load() >= 0)
            return;
        if (settings::gNvgAddedCount <= 0)
        {
            snprintf(settings::gCullTraceNote, sizeof(settings::gCullTraceNote), "no NVG pieces known: take the NVG off and on in the menu, then press");
            return;
        }
        Reset();
        g_gen.fetch_add(1);
        g_frame.store(0);
        snprintf(settings::gCullTraceNote, sizeof(settings::gCullTraceNote), "tracing (the goggles vanish for a moment)...");
        BPVR_LOG("culling trace: started");
        return;
    }
    const int f = g_frame.load();
    if (f < 0)
        return;
    {
        std::lock_guard<std::mutex> lock(g_m);
        g_nth.clear();
    }
    if (f == 1)
        CopyAtEndOfS2(); // (v3: the args slots and part table of S2, read at the end)
    if (f == 4 || f == 8)
        CopyArgsLater(f == 4 ? 0 : 1); // (v4: H3, R3)
    const int next = f + 1;
    if (next == kHideAt)
        settings::gNvgForceHide = true;
    if (next == kShowAt)
        settings::gNvgForceHide = false;
    if (next >= kFrames)
    {
        g_frame.store(-1);
        settings::gNvgForceHide = false;
        Analyse();
        return;
    }
    g_frame.store(next);
}

void RequestLearn(unsigned long long atTick)
{
    if (g_learnFrame.load() < 0)
        g_learnAt.store(atTick);
}

} // namespace bpvr::culltrace
