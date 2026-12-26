#include "glass.h"
#include "dxbc.h"
#include "nvg.h"
#include "vrs.h"

#include "log.h"
#include "settings.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

// GLASS NEAR THE EYE (glass.h; 2026-12-24, untested in game). User: "Also try to see if you can narrow down the glass shader for
// things like the optics, sunglasses, etc. If we can either hide that pass or make it more transparent we don't have to worry
// about hiding the optic mesh to see through its".
// Why: the optic's see-through glass is cleared today by its LOD 0 distance (game.cpp SCOPE GLASS, settings "Scope glass clears
// within" / "Keep the full optic"), which hides too much on some optics, and eyewear / goggle glass has no LOD of its own.
// Research (2026-12-24, static; FUNCTION_MAP.md "Glass near the eye"): the engine container has no glass / lens shader -- glass is
// a stripped forge MATERIAL shader drawn in the "Transparent" render stage (GRB.exe+6572B0's buckets), often indirectly (no CPU
// object identity at the draw). It is told by its shape (dxbc.h ReadGlass): outputs exactly SV_Target0 (558 forge shaders) or
// SV_Target0 + SV_Target1 (96; 72 a colour / transmittance second target, 24 a depth one), an SV_Position input whose .w is the
// pixel's linear view depth -- so "near the eye" is a per-pixel test that holds per eye in two-view and AER alike. "Lit" = the
// clustered lights (t100 / cb12): 392 + 76 of them; the unlit ones are constant-colour translucents / emissives (the game's own
// holo reticles likely among them), spared by default. The characters' vertex shaders clip at cb_g_Pass row 81
// (m_CharacterExtendedNearClipDistance), which tells gear (the player's optic and eyewear, other characters' visors) from world
// glass (windows, canopies, windscreens) at the draw.
// What: nvg.cpp's CreatePixelShader hook hands every pixel shader here; a candidate's bytecode is kept (by its checksum id, once)
// and its object's address noted (no reference: a streamed-out shader isn't kept alive; every creation re-judges its address, as
// vrs.cpp does). CreateVertexShader flags the character vertex shaders the same way. At a draw (hudeye.cpp: DrawIndexed,
// DrawIndexedInstanced, DrawIndexedInstancedIndirect) with the setting on, in first person, the context's pixel shader a
// candidate (lit only by default), its vertex shader a character one (scope "Player gear"): the patched copy for the setting is
// bound with the original PSSetShader, the draw made, the game's shader bound back. Faded also needs target 0 blended so the
// fade is linear toward the scene (BlendClass: premultiplied / additive scale o0 whole; straight SRC_ALPHA scales o0.w only;
// anything else -- multiplicative, dst * src alpha, dual source -- is left as the game's; 2026-12-24 review: a colour target 1
// must be multiplicative / unblended -- lerped toward clear -- or blended as target 0 -- scaled like o0). Copies are made lazily (the
// first draw that wants one queues it) on a worker thread through the ORIGINAL CreatePixelShader (glass copies never pass the
// hook), the container checksum recomputed (nvg::ContainerChecksum); a settings change makes new ones (the old copy serves until
// then, and is released 10 s after being replaced). No game calls, no game memory written: D3D only.
// Log: "glass: ..." -- each shader's first swap (with its blend state), copies made / failed, every 5 s while on the counts.

namespace bpvr::glass {
namespace {

// ADDRESS TABLES (shader object -> value; open addressing, written under g_mutex, read lock-free). Only noted addresses are
// added; a later creation at the same address overwrites its value (-1 = forgotten).
constexpr int kTableBits = 15, kTable = 1 << kTableBits;
struct AddrTable
{
    std::atomic<const void*> key[kTable];
    std::atomic<int> val[kTable];
    std::atomic<int> live{0};
    int used = 0;          // (under g_mutex)
    bool fullTold = false; // (under g_mutex)

    static unsigned Hash(const void* p)
    {
        return static_cast<unsigned>((static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)) * 0x9E3779B97F4A7C15ull) >> (64 - kTableBits));
    }
    int Find(const void* p) const
    {
        if (!p || live.load(std::memory_order_relaxed) == 0)
            return -1;
        unsigned h = Hash(p);
        for (int i = 0; i < kTable; ++i, h = (h + 1) & (kTable - 1))
        {
            const void* k = key[h].load(std::memory_order_acquire);
            if (k == p)
                return val[h].load(std::memory_order_acquire);
            if (!k)
                return -1;
        }
        return -1;
    }
    // (under g_mutex) p -> v (v < 0 forgets it; an address not in the table is only added for v >= 0). false = full.
    bool Set(const void* p, int v)
    {
        unsigned h = Hash(p);
        for (int i = 0; i < kTable; ++i, h = (h + 1) & (kTable - 1))
        {
            const void* k = key[h].load(std::memory_order_relaxed);
            if (k == p)
            {
                const int was = val[h].exchange(v, std::memory_order_acq_rel);
                if (was >= 0 && v < 0)
                    live.fetch_sub(1, std::memory_order_relaxed);
                else if (was < 0 && v >= 0)
                    live.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if (!k)
            {
                if (v < 0)
                    return true; // (nothing to forget)
                if (used >= kTable * 3 / 4)
                    return false;
                val[h].store(v, std::memory_order_relaxed);
                key[h].store(p, std::memory_order_release);
                ++used;
                live.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }
};
AddrTable g_ps; // pixel shader object -> index into g_shaders
AddrTable g_vs; // vertex shader object -> 1 = a character vertex shader

constexpr int kShaders = 2048; // unique glass bytecodes (the forge extraction has 610 patchable)
struct Shader
{
    uint64_t id = 0; // the bytecode's checksum, first 8 bytes
    uint32_t size = 0;
    std::vector<uint8_t> code; // (filled before the entry is published, never changed after)
    dxbc::GlassInfo info;
    // [0] hide, [1] fade, [2] fade o0.w only, [3] / [4] = [1] / [2] with o1 scaled like o0 (the latest made, maybe for an older key)
    // (2026-12-24: [5] o0 lerped toward clear -- multiplicative target 0; kKindCount below)
    std::atomic<ID3D11PixelShader*> copy[6] = {};
    std::atomic<uint32_t> copyKey[6] = {};         // the key each copy was made for
    std::atomic<uint32_t> queuedKey[6] = {};       // the key last queued (not queued again)
    std::atomic<uint32_t> failedKey[6] = {};       // the key a copy failed for (not tried again)
    std::atomic<bool> told{false};                 // its first swap logged
    std::atomic<unsigned> seenWin{0};              // the 5 s window it was last drawn in (distinct count)
};
Shader g_shaders[kShaders];
std::atomic<int> g_shaderCount{0};
std::mutex g_mutex; // the tables' writers, the shader list, the job queue
std::unordered_map<uint64_t, int> g_byId; // (id, size) -> shader index (under g_mutex)

std::atomic<ID3D11Device*> g_device{nullptr};
std::atomic<CreatePsFn> g_create{nullptr};
std::atomic<bool> g_deviceChanged{false};

// Totals (session) and the 5 s window's counts.
std::atomic<long long> g_psMade{0}, g_candMade{0}, g_unpatchable{0}, g_vsMade{0}, g_vsChar{0};
std::atomic<int> g_unique{0}, g_uniqueLit{0}, g_uniqueTwo{0}, g_uniqueO1Depth{0};
std::atomic<long long> g_copiesMade{0}, g_copiesFailed{0};
struct Window
{
    std::atomic<long long> gear{0}, world{0}, unlit{0}, scoped{0}, third{0}, noCopy{0}, fadeOpaque{0}, fadeOther{0}, fadeO1{0}, nvgSkipped{0};
    std::atomic<long long> swapI{0}, swapi{0}, swapX{0}, distinct{0};
};
Window g_win;
std::atomic<unsigned> g_winNo{1};

void Bump(std::atomic<long long>& n) { n.fetch_add(1, std::memory_order_relaxed); }

// The copy kinds (dxbc MakeGlassCopy): 0 hide, 1 fade (o0 whole: premultiplied / additive), 2 fade o0.w only (straight alpha);
// 3 / 4 = 1 / 2 with a colour o1 scaled like o0 instead of lerped toward clear (2026-12-24, review: target 1 blended as target 0).
// 5 (2026-12-24, live: Faded changed nothing on the lens -- multiplicative glass) o0 lerped toward clear (1): a transmittance in
// target 0 (dest x o0).
constexpr int kKindCount = 6;
const char* const kKindNames[kKindCount] = {"hidden", "faded", "faded (alpha)", "faded, o1 too", "faded (alpha), o1.w too", "faded toward clear (multiplicative)"};

// The copy key for kind from the settings now: distance in cm, the fade's strength in percent.
uint32_t KeyNow(int kind)
{
    long cm = std::lround(settings::kGlassNearDist * 100.0f);
    cm = cm < 1 ? 1 : cm > 1000 ? 1000 : cm;
    long pct = kind >= 1 ? std::lround(settings::kGlassNearFadePct) : 0;
    pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    return 0x80000000u | (static_cast<uint32_t>(cm) << 8) | static_cast<uint32_t>(pct);
}
void KeyValues(uint32_t key, float* dist, float* keep)
{
    *dist = static_cast<float>((key >> 8) & 0xFFFF) / 100.0f;
    *keep = static_cast<float>(key & 0xFF) / 100.0f;
}

// COPY WORKER: one thread, started by the first request; made copies replace the older one (released 10 s later).
struct Job
{
    int shader = 0, kind = 0;
    uint32_t key = 0;
};
std::deque<Job> g_jobs; // (under g_mutex)
std::condition_variable g_cv;
bool g_workerStarted = false; // (under g_mutex)
struct Grave
{
    ID3D11PixelShader* ps;
    unsigned long long at;
};
std::vector<Grave> g_graves; // (the worker's own)

void MakeCopy(const Job& j)
{
    Shader& s = g_shaders[j.shader];
    if (s.copyKey[j.kind].load(std::memory_order_relaxed) == j.key)
        return;
    // (2026-12-24, review: a stale job dropped -- queuedKey holds the latest key asked for, so stepping "within" / "strength" on
    // the dashboard no longer builds a copy per step per shader before the one for the final value; the latest job is still
    // queued behind this one)
    if (s.queuedKey[j.kind].load(std::memory_order_relaxed) != j.key)
        return;
    ID3D11Device* d = g_device.load(std::memory_order_acquire);
    const CreatePsFn create = g_create.load(std::memory_order_acquire);
    float dist = 0.0f, keep = 0.0f;
    KeyValues(j.key, &dist, &keep);
    std::vector<uint8_t> copy;
    const char* why = "";
    HRESULT hr = E_FAIL;
    ID3D11PixelShader* ps = nullptr;
    if (!d || !create)
        why = "no device yet";
    else if (dxbc::MakeGlassCopy(s.code.data(), s.code.size(), j.kind, dist, keep, &copy, &why))
    {
        nvg::ContainerChecksum(copy.data(), copy.size(), copy.data() + 4);
        hr = create(d, copy.data(), copy.size(), nullptr, &ps);
        if (FAILED(hr))
            why = "CreatePixelShader refused it";
    }
    if (FAILED(hr) || !ps)
    {
        s.failedKey[j.kind].store(j.key, std::memory_order_relaxed);
        const long long n = g_copiesFailed.fetch_add(1) + 1;
        if (n <= 20)
            BPVR_LOG("glass: copy (%s, %.2f m, keep %.0f%%) of pixel shader %016llX (%u bytes) FAILED: %s (%08lX); the game's shader stays",
                     kKindNames[j.kind], dist, keep * 100.0f, static_cast<unsigned long long>(s.id), s.size, why, static_cast<unsigned long>(hr));
        return;
    }
    vrs::NoteShader(copy.data(), copy.size(), ps); // (made past the hook: its address re-judged)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ps.Set(ps, -1); // (our copy's address: never a candidate, whatever was there before)
    }
    ID3D11PixelShader* old = s.copy[j.kind].exchange(ps, std::memory_order_acq_rel);
    s.copyKey[j.kind].store(j.key, std::memory_order_release);
    if (old)
        g_graves.push_back({old, GetTickCount64()});
    const long long n = g_copiesMade.fetch_add(1) + 1;
    if (n <= 12)
        BPVR_LOG("glass: copy (%s, %.2f m, keep %.0f%%) of pixel shader %016llX made (%zu -> %zu bytes)%s", kKindNames[j.kind], dist,
                 keep * 100.0f, static_cast<unsigned long long>(s.id), s.code.size(), copy.size(), n == 12 ? " (further copies counted only)" : "");
}

void Worker()
{
    for (;;)
    {
        Job j;
        bool have = false;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::seconds(2), [] { return !g_jobs.empty(); });
            if (!g_jobs.empty())
            {
                j = g_jobs.front();
                g_jobs.pop_front();
                have = true;
            }
        }
        const unsigned long long now = GetTickCount64();
        for (size_t k = 0; k < g_graves.size();)
            if (now - g_graves[k].at >= 10000)
            {
                g_graves[k].ps->Release();
                g_graves[k] = g_graves.back();
                g_graves.pop_back();
            }
            else
                ++k;
        if (have)
            MakeCopy(j);
    }
}

void Request(int i, int kind, uint32_t key)
{
    Shader& s = g_shaders[i];
    if (s.queuedKey[kind].load(std::memory_order_relaxed) == key || s.failedKey[kind].load(std::memory_order_relaxed) == key)
        return;
    if (s.queuedKey[kind].exchange(key, std::memory_order_relaxed) == key)
        return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_jobs.push_back({i, kind, key});
        if (!g_workerStarted)
        {
            g_workerStarted = true;
            std::thread(Worker).detach();
        }
    }
    g_cv.notify_one();
}

// Target 0's blend: 0 off; 1 a fade scales o0 whole and stays linear (src ONE / ZERO / BLEND_FACTOR / INV_BLEND_FACTOR, dst
// ONE / INV_SRC_ALPHA / INV_SRC_COLOR: premultiplied, additive, darkening by alpha -- at 0 % exactly the scene behind);
// 3 straight alpha (src SRC_ALPHA, dst ONE / INV_SRC_ALPHA): only o0.w may be scaled (copy kind 2), scaling rgb too would fade the
// colour by f squared; 2 any other (left as the game's). 2026-12-24 (review): an allowlist -- dst SRC_ALPHA (dst * a -> black at
// 0 %), dst SRC1_* / INV_SRC1_* and src SRC1_* (dual source: o1 is pulled toward 1 for the MRT transmittance target, not a blend
// factor), dst ZERO / DEST_* / BLEND_FACTOR (not the scene at 0 %), src DEST_ALPHA / DEST_COLOR / SRC_COLOR / INV_SRC_ALPHA /
// SRC_ALPHA_SAT (not linear in the scale) and a subtract / min / max op all fall in 2. text (optional): both targets.
// 4 (2026-12-24, review: for target 1 only -- target 0 checks it first and it isn't 1 / 3, so it stays 2 there) multiplicative:
// src DEST_COLOR + dst ZERO, or src ZERO + dst SRC_COLOR -- a transmittance, 1 = clear.
int TargetClass(const D3D11_RENDER_TARGET_BLEND_DESC& r)
{
    if (!r.BlendEnable)
        return 0;
    if (r.BlendOp != D3D11_BLEND_OP_ADD)
        return 2;
    if ((r.SrcBlend == D3D11_BLEND_DEST_COLOR && r.DestBlend == D3D11_BLEND_ZERO) || (r.SrcBlend == D3D11_BLEND_ZERO && r.DestBlend == D3D11_BLEND_SRC_COLOR))
        return 4;
    // (2026-12-24, live: the lens Faded left alone was dual-source -- "RT0 on src 2 dst 16": o0 + dest x o1, o1 the transmittance.
    // 5: dst SRC1_COLOR -- clear = o0 -> 0, o1 -> 1 (the fade copy: o0 scaled, the colour o1 lerped toward 1); 6: dst INV_SRC1_COLOR
    // -- clear = o0 -> 0, o1 -> 0 (o1 scaled like o0). Only with src ONE / ZERO.)
    if ((r.SrcBlend == D3D11_BLEND_ONE || r.SrcBlend == D3D11_BLEND_ZERO) && r.DestBlend == D3D11_BLEND_SRC1_COLOR)
        return 5;
    if ((r.SrcBlend == D3D11_BLEND_ONE || r.SrcBlend == D3D11_BLEND_ZERO) && r.DestBlend == D3D11_BLEND_INV_SRC1_COLOR)
        return 6;
    const bool dstAlphaOk = r.DestBlend == D3D11_BLEND_ONE || r.DestBlend == D3D11_BLEND_INV_SRC_ALPHA;
    if (r.SrcBlend == D3D11_BLEND_SRC_ALPHA)
        return dstAlphaOk ? 3 : 2;
    const bool srcOk = r.SrcBlend == D3D11_BLEND_ONE || r.SrcBlend == D3D11_BLEND_ZERO || r.SrcBlend == D3D11_BLEND_BLEND_FACTOR ||
                       r.SrcBlend == D3D11_BLEND_INV_BLEND_FACTOR;
    return srcOk && (dstAlphaOk || r.DestBlend == D3D11_BLEND_INV_SRC_COLOR) ? 1 : 2;
}
// Target 0's class (4 counts as 2 there: not a linear fade toward the scene); rt1 = target 1's (its own with
// IndependentBlendEnable, else target 0's state; a write mask of 0 = 0: nothing of o1 reaches it).
int BlendClass(ID3D11DeviceContext* c, int* rt1, char* text, size_t cap)
{
    *rt1 = 0;
    ID3D11BlendState* bs = nullptr;
    FLOAT factor[4] = {};
    UINT mask = 0;
    c->OMGetBlendState(&bs, factor, &mask);
    if (!bs)
    {
        if (text)
            snprintf(text, cap, "the default state (blending off)");
        return 0;
    }
    D3D11_BLEND_DESC d = {};
    bs->GetDesc(&d);
    bs->Release();
    const D3D11_RENDER_TARGET_BLEND_DESC& r = d.RenderTarget[0];
    if (text)
    {
        const D3D11_RENDER_TARGET_BLEND_DESC& r1 = d.RenderTarget[d.IndependentBlendEnable ? 1 : 0];
        snprintf(text, cap, "RT0 %s src %d dst %d op %d (alpha %d %d %d) write %X; RT1 %s src %d dst %d op %d write %X%s", r.BlendEnable ? "on" : "off",
                 r.SrcBlend, r.DestBlend, r.BlendOp, r.SrcBlendAlpha, r.DestBlendAlpha, r.BlendOpAlpha, r.RenderTargetWriteMask,
                 r1.BlendEnable ? "on" : "off", r1.SrcBlend, r1.DestBlend, r1.BlendOp, r1.RenderTargetWriteMask,
                 d.IndependentBlendEnable ? "" : " (= RT0)");
    }
    const D3D11_RENDER_TARGET_BLEND_DESC& r1 = d.RenderTarget[d.IndependentBlendEnable ? 1 : 0];
    *rt1 = r1.RenderTargetWriteMask ? TargetClass(r1) : 0;
    // (2026-12-24: 4 is kept for target 0 now -- faded toward clear, copy kind 5)
    return TargetClass(r);
}

} // namespace

void NotePixelShader(ID3D11Device* device, const void* code, size_t size, ID3D11PixelShader* ps, CreatePsFn create)
{
    if (!ps || !code || size < 32)
        return;
    g_psMade.fetch_add(1, std::memory_order_relaxed);
    const dxbc::GlassInfo g = dxbc::ReadGlass(code, size);
    if (!(g.parsed && g.stripped && g.targetsOk))
    {
        if (g_ps.live.load(std::memory_order_relaxed) > 0)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_ps.Set(ps, -1); // (a reused address: no longer glass)
        }
        return;
    }
    g_candMade.fetch_add(1, std::memory_order_relaxed);
    uint64_t id = 0;
    memcpy(&id, static_cast<const uint8_t*>(code) + 4, sizeof(id));
    if (!g.patchable)
    {
        const long long n = g_unpatchable.fetch_add(1) + 1;
        if (n <= 8)
            BPVR_LOG("glass: pixel shader %016llX (%zu bytes, %d target(s), %s) looks like glass but can't be patched: %s", static_cast<unsigned long long>(id),
                     size, g.targets, g.lit ? "lit" : "unlit", g.why);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_ps.Set(ps, -1);
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (device && create)
    {
        ID3D11Device* had = g_device.load(std::memory_order_relaxed);
        if (!had)
        {
            device->AddRef(); // (kept for the session: the worker makes the copies on it)
            g_create.store(create, std::memory_order_release);
            g_device.store(device, std::memory_order_release);
        }
        else if (had != device && !g_deviceChanged.exchange(true))
            BPVR_LOG("glass: a second D3D11 device made glass shaders (%p, first %p) -- glass near the eye stays off for the session",
                     static_cast<void*>(device), static_cast<void*>(had));
    }
    const uint64_t mapKey = id ^ (static_cast<uint64_t>(size) << 40);
    int idx = -1;
    if (auto it = g_byId.find(mapKey); it != g_byId.end() && g_shaders[it->second].size == size && g_shaders[it->second].id == id)
        idx = it->second;
    else
    {
        const int count = g_shaderCount.load(std::memory_order_relaxed);
        if (count >= kShaders)
        {
            static bool told = false;
            if (!told)
            {
                told = true;
                BPVR_LOG("glass: more than %d glass pixel shaders -- the rest are left as the game's", kShaders);
            }
            g_ps.Set(ps, -1);
            return;
        }
        Shader& s = g_shaders[count];
        s.id = id;
        s.size = static_cast<uint32_t>(size);
        s.info = g;
        s.code.assign(static_cast<const uint8_t*>(code), static_cast<const uint8_t*>(code) + size);
        g_byId[mapKey] = count;
        g_shaderCount.store(count + 1, std::memory_order_release);
        idx = count;
        g_unique.fetch_add(1, std::memory_order_relaxed);
        if (g.lit)
            g_uniqueLit.fetch_add(1, std::memory_order_relaxed);
        if (g.targets == 2)
            g_uniqueTwo.fetch_add(1, std::memory_order_relaxed);
        if (g.o1Depth)
            g_uniqueO1Depth.fetch_add(1, std::memory_order_relaxed);
    }
    if (!g_ps.Set(ps, idx) && !g_ps.fullTold)
    {
        g_ps.fullTold = true;
        BPVR_LOG("glass: the pixel shader table is full (%d addresses) -- glass shaders made from now on are left as the game's", g_ps.used);
    }
}

void NoteVertexShader(const void* code, size_t size, ID3D11VertexShader* vs)
{
    if (!vs || !code)
        return;
    g_vsMade.fetch_add(1, std::memory_order_relaxed);
    static const uint32_t kRow81 = 81; // cb_g_Pass @1296: m_CharacterExtendedNearClipDistance (the characters' near clip)
    const dxbc::CbRowReads r = dxbc::ReadsCbRows(code, size, 2, &kRow81, 1, false);
    const bool character = r.parsed && r.reads > 0;
    if (character)
        g_vsChar.fetch_add(1, std::memory_order_relaxed);
    if (!character && g_vs.live.load(std::memory_order_relaxed) == 0)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_vs.Set(vs, character ? 1 : -1) && !g_vs.fullTold)
    {
        g_vs.fullTold = true;
        BPVR_LOG("glass: the vertex shader table is full (%d addresses) -- character vertex shaders made from now on count as world", g_vs.used);
    }
}

ID3D11PixelShader* ForDraw(ID3D11DeviceContext* c, void* vs, void* ps, char kind)
{
    const int mode = settings::kGlassNearMode;
    if (mode < 1 || mode > 2 || !ps || !c)
        return nullptr;
    const int i = g_ps.Find(ps);
    if (i < 0 || i >= g_shaderCount.load(std::memory_order_acquire))
        return nullptr;
    if (!settings::FirstPersonFeatures())
    {
        Bump(g_win.third);
        return nullptr;
    }
    if (g_deviceChanged.load(std::memory_order_relaxed))
        return nullptr;
    Shader& s = g_shaders[i];
    const bool gear = vs && g_vs.Find(vs) > 0;
    Bump(gear ? g_win.gear : g_win.world);
    const unsigned win = g_winNo.load(std::memory_order_relaxed);
    if (s.seenWin.load(std::memory_order_relaxed) != win)
    {
        s.seenWin.store(win, std::memory_order_relaxed);
        Bump(g_win.distinct);
    }
    if (settings::kGlassLitOnly && !s.info.lit)
    {
        Bump(g_win.unlit);
        return nullptr;
    }
    if (settings::kGlassScope == 0 && !gear)
    {
        Bump(g_win.scoped);
        return nullptr;
    }
    const bool tell = !s.told.load(std::memory_order_relaxed);
    char blendText[200] = "";
    int blend = -1, blend1 = 0;
    if (mode == 2 || tell)
        blend = BlendClass(c, &blend1, tell ? blendText : nullptr, sizeof(blendText));
    auto tellOnce = [&](const char* what) {
        if (!s.told.exchange(true))
        {
            static std::atomic<int> logs{0};
            if (logs.fetch_add(1, std::memory_order_relaxed) < 80)
                BPVR_LOG("glass: pixel shader %016llX (%u bytes, %s, %d target%s%s) at a '%c' draw with a %s vertex shader: %s -- blend %s",
                         static_cast<unsigned long long>(s.id), s.size, s.info.lit ? "lit" : "unlit", s.info.targets, s.info.targets == 2 ? "s" : "",
                         s.info.targets == 2 ? (s.info.o1Depth ? ", o1 depth" : ", o1 colour") : "", kind, gear ? "character" : "world", what,
                         blendText);
        }
    };
    // (2026-12-24, live: dual-source (5 / 6) and multiplicative (4) glass fade too -- they need a colour o1 (dual source) / no colour
    // o1 the copy can't account for (multiplicative))
    const bool o1ColourShader = s.info.targets == 2 && !s.info.o1Depth;
    if (mode == 2 && (blend == 5 || blend == 6) && !o1ColourShader)
        blend = 2;
    if (mode == 2 && blend == 4 && o1ColourShader && blend1 != 0 && blend1 != 4)
        blend = 2;
    if (mode == 2 && blend != 1 && blend != 3 && blend != 4 && blend != 5 && blend != 6)
    {
        Bump(blend == 0 ? g_win.fadeOpaque : g_win.fadeOther);
        if (tell)
            tellOnce(blend == 0 ? "left (fade: target 0 isn't blended)" : "left (fade: target 0's blend wouldn't fade evenly toward the scene)");
        return nullptr;
    }
    // (2026-12-24, review: target 1's blend checked too for a colour o1 -- the copy lerps it toward 1, right only for a
    // transmittance: target 1 multiplicative (DEST_COLOR / ZERO, ZERO / SRC_COLOR) or not blended. Blended as target 0 (the same
    // linear class, e.g. IndependentBlendEnable off with a premultiplied target 0): o1 scaled like o0 (kinds 3 / 4). Anything
    // else -- e.g. coverage / opacity in target 1, where o1 -> 1 would black the lens out -- left as the game's, counted.)
    bool o1Scaled = false;
    if (mode == 2 && blend <= 3 && s.info.targets == 2 && !s.info.o1Depth && blend1 != 0 && blend1 != 4)
    {
        if (blend1 != blend)
        {
            Bump(g_win.fadeO1);
            if (tell)
                tellOnce("left (fade: target 1's blend is neither a transmittance nor target 0's)");
            return nullptr;
        }
        o1Scaled = true;
    }
    // (straight alpha: the o0.w-only copy; dual source SRC1_COLOR = the fade copy (o1 toward 1), INV_SRC1_COLOR = o1 scaled like o0;
    // multiplicative target 0 = o0 toward clear)
    const int k = mode == 1     ? 0
                  : blend == 5 ? 1
                  : blend == 6 ? 3
                  : blend == 4 ? 5
                               : (blend == 3 ? 2 : 1) + (o1Scaled ? 2 : 0);
    const uint32_t want = KeyNow(k);
    if (s.copyKey[k].load(std::memory_order_relaxed) != want)
        Request(i, k, want);
    ID3D11PixelShader* copy = s.copy[k].load(std::memory_order_acquire);
    if (!copy)
    {
        Bump(g_win.noCopy); // (its copy is being made: the game's shader this time)
        return nullptr;
    }
    if (tell)
        tellOnce(mode == 1      ? "HIDDEN near the eye"
                 : blend == 5   ? "FADED near the eye (dual source: o0 scaled, the transmittance o1 toward clear)"
                 : blend == 6   ? "FADED near the eye (dual source, inverted: o0 and o1 scaled)"
                 : k == 2       ? "FADED near the eye (alpha only: straight-alpha blend)"
                 : k == 3       ? "FADED near the eye (o1 scaled like o0: target 1 blended as target 0)"
                 : k == 4       ? "FADED near the eye (alpha only, o1.w too: both targets straight alpha)"
                 : k == 5       ? "FADED near the eye (toward clear: a multiplicative target 0)"
                                : "FADED near the eye");
    Bump(kind == 'I' ? g_win.swapI : kind == 'i' ? g_win.swapi : g_win.swapX);
    return copy;
}

bool IsCharacterVs(void* vs)
{
    return vs && g_vs.Find(vs) > 0;
}

void NoteSkippedNvgDraw(void* ps)
{
    if (settings::kGlassNearMode && g_ps.Find(ps) >= 0)
        Bump(g_win.nvgSkipped);
}

void Frame()
{
    static unsigned long long next = 0;
    static int logs = 0, idleLogs = 0;
    static int lastUnique = -1;
    static unsigned long long nextIdle = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 5000;
    g_winNo.fetch_add(1, std::memory_order_relaxed);
    const long long gear = g_win.gear.exchange(0), world = g_win.world.exchange(0), unlit = g_win.unlit.exchange(0), scoped = g_win.scoped.exchange(0),
                    third = g_win.third.exchange(0), noCopy = g_win.noCopy.exchange(0), fadeOpaque = g_win.fadeOpaque.exchange(0),
                    fadeOther = g_win.fadeOther.exchange(0), fadeO1 = g_win.fadeO1.exchange(0), nvgSkipped = g_win.nvgSkipped.exchange(0), swapI = g_win.swapI.exchange(0),
                    swapi = g_win.swapi.exchange(0), swapX = g_win.swapX.exchange(0), distinct = g_win.distinct.exchange(0);
    const long long swaps = swapI + swapi + swapX;
    const int mode = settings::kGlassNearMode;
    const int unique = g_unique.load();
    if (mode < 1 || mode > 2)
        snprintf(settings::gGlassNote, sizeof(settings::gGlassNote), "%d glass shaders known", unique);
    else if (!settings::FirstPersonFeatures())
        snprintf(settings::gGlassNote, sizeof(settings::gGlassNote), "first person only");
    else if (g_deviceChanged.load())
        snprintf(settings::gGlassNote, sizeof(settings::gGlassNote), "off: a second D3D device");
    else
        snprintf(settings::gGlassNote, sizeof(settings::gGlassNote), "%lld glass draws changed / 5 s (%d shaders known)", swaps, unique);
    const bool on = mode >= 1 && mode <= 2;
    if (on && logs < 300)
    {
        ++logs;
        BPVR_LOG("glass (5 s, %s, %.2f m, %s, %s): %lld draws with a glass shader (%lld distinct shaders; character VS %lld, world %lld) -> "
                 "changed %lld (DrawIndexed %lld, instanced %lld, indirect %lld); left: unlit %lld, not gear %lld, third person %lld, no copy yet %lld, "
                 "fade blend off %lld / multiplicative %lld / target 1's blend %lld, NVG cut path %lld. Session: %lld PS made, %lld glass (%d unique: lit %d, two targets %d, "
                 "o1 depth %d; not patchable %lld); VS %lld made, %lld character; copies made %lld, failed %lld",
                 settings::kGlassNearModeNames[mode], settings::kGlassNearDist, settings::kGlassScopeNames[settings::kGlassScope ? 1 : 0],
                 settings::kGlassLitOnly ? "lit only" : "lit + unlit", gear + world, distinct, gear, world, swaps, swapI, swapi, swapX, unlit, scoped, third,
                 noCopy, fadeOpaque, fadeOther, fadeO1, nvgSkipped, g_psMade.load(), g_candMade.load(), unique, g_uniqueLit.load(), g_uniqueTwo.load(),
                 g_uniqueO1Depth.load(), g_unpatchable.load(), g_vsMade.load(), g_vsChar.load(), g_copiesMade.load(), g_copiesFailed.load());
        if (mode == 2)
            BPVR_LOG("glass (5 s): faded to %.0f%% within %.2f m (0.1 m soft edge beyond)", settings::kGlassNearFadePct, settings::kGlassNearDist);
    }
    else if (!on && unique != lastUnique && idleLogs < 20 && now >= nextIdle)
    {
        ++idleLogs;
        lastUnique = unique;
        nextIdle = now + 60000; // (the totals while off: when they changed, at most once a minute)
        BPVR_LOG("glass (off): %lld PS made, %lld glass (%d unique: lit %d, two targets %d, o1 depth %d; not patchable %lld); VS %lld made, %lld character",
                 g_psMade.load(), g_candMade.load(), unique, g_uniqueLit.load(), g_uniqueTwo.load(), g_uniqueO1Depth.load(), g_unpatchable.load(),
                 g_vsMade.load(), g_vsChar.load());
    }
}

} // namespace bpvr::glass
