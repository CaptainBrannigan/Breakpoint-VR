#include "suntiles.h"

#include "aerconst.h"
#include "culltrace.h"
#include "dlss.h" // (DLSS / DLAA, 2026-12-18: the own-work guard)
#include "phoenixcensus.h" // (PHOENIX HUD CENSUS, 2026-12-23: the buffers' CPU contents while a census runs)
#include "hudcap.h"        // (GAME HUD SCREENS, 2026-12-23: the Phoenix pixel constants' CPU copies for the wrist panel's replay)
#include "hudeye.h"        // (SOFT MASKS PER EYE, 2026-12-23: the Phoenix soft-mask constants' CPU copies for the per-eye shift)

#include "log.h"
#include "settings.h"
#include "stereo.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

// SUN TILES (2026-11-27). Mode 2's light leak and its "box" of small squares (not AO; still there in two-view) point
// at the sun-lighting tile classification, DeferredLightingTilingGenRectList_cs (FUNCTION_MAP). Per screen tile it
// builds a view-space box from the tile's depth min / max and cb_g_TileClassificationConsts.tileIDToTileFrustum:
// direction = (tile + 0.5) * .zw + .xy, times depth, Y negated -- then files the tile into shadow / ambient lists
// (full, far, one cascade / near, far, full) by the cascade and GI-volume planes. If .xy is built for a centred
// frustum, every tile box is shifted by the eye's off-centre and tiles near a cascade boundary land in the wrong list.
// For the eye's frustum [hl, hr] x [vb, vt] (tangents, up-positive) the shader's math wants .xy = (hl, -vt); a centred
// build gives (-(hr - hl) / 2, -(vt - vb) / 2). The scales are the same either way.
// Here: the 1280-byte constant buffer is caught on its WRITE_DISCARD Map / Unmap (or UpdateSubresource), recognised
// by tileCountAndSize (int4) matching tileCountAndSizeFloat, and compared with the frustum stereo.cpp gave the main
// view this frame. kSunTileFix (alternating eye: one view renders, with the latest callback's eye) replaces
// .xy with the eye's own values, but only when the game's are exactly the centred ones -- so it can't correct twice.
// (2026-12-18, ROW TRIM; user: "Trim it next") Two views too: their frustum was centred (the eye's values ARE the centred ones,
// nothing to correct), but the trim makes it off-centre vertically ([-halfH, halfH] x [-halfV, vtTrim], stereo.cpp). Both
// views share that one frustum -- the same trimmed vertical, horizontal centred -- so the main view's (ViewFrustum(0)) is
// right for either view's upload. Untrimmed nothing changes (centred: the eye's values match, no correction).

namespace bpvr::suntiles {
namespace {

constexpr UINT kConstantsSize = 1280;

// Candidate constant buffers: 1280 bytes, constant-buffer binding. (2026-12-03) Checked on every call, no cache: the
// old cache by resource pointer kept a freed address's answer, so a tile-constants buffer created at an address that
// had held another resource was never caught again (live 2026-12-03: nothing seen all session, after the render size
// changed twice while loading). GetType / GetDesc are plain accessors.
// (2026-12-17, AER CONSTANTS) Also the sizes aerconst.cpp watches (the pass / frame / TAA / bent-normal constants): the
// candidate's size, 0 = not a candidate.
UINT CandidateSize(ID3D11Resource* res)
{
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return 0;
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER))
        return 0;
    return d.ByteWidth == kConstantsSize || aerconst::Watches(d.ByteWidth) ? d.ByteWidth : 0;
}
constexpr UINT kMaxCopy = 2304; // (the largest watched size, cb_g_Frame's 2128, rounded up)

// The maps under way on this thread (a context's Map and Unmap come from the thread using it). (2026-12-17) Up to four at
// once: with more constant buffers watched, a second Map before the first's Unmap would otherwise drop the first.
struct PendingMap
{
    ID3D11Resource* res;
    void* data;
    UINT size;
};
constexpr int kPending = 4;
thread_local PendingMap t_maps[kPending] = {};
thread_local int t_mapCount = 0;

// The written data of a candidate on its way to the GPU: the sun tile constants here, the rest to aerconst.cpp. (2026-12-18,
// AER: MOTION VECTORS PER EYE) dst = the buffer it goes to: aerconst keeps each cb_g_Pass buffer's last upload for its
// diagnostic C (the G-buffer's bound cb2 looked up).
// (2026-12-20, COLUMN TRIM) ctx = the context it is written on: the view its pass belongs to (aerconst::ContextView).
void Dispatch(void* data, UINT size, bool viaUpdate, ID3D11Resource* dst, ID3D11DeviceContext* ctx);

// This 10 s window (any thread).
std::atomic<long long> g_seen{0}, g_viaUpdate{0}, g_centred{0}, g_eye{0}, g_neither{0}, g_corrected{0}, g_noFrustum{0};
std::atomic<long long> g_candidates{0}; // writes of any 1280-byte constant buffer (2026-12-03 diagnostic)
// The last write that looked like tile counts / sizes (ints in range) but whose floats didn't match (diagnostic).
std::atomic<long long> g_rejected{0};
std::atomic<int> g_rejectInt[4];
std::atomic<float> g_rejectFloat[4];
std::atomic<int> g_lastTiles[4];
std::atomic<float> g_lastGame[4], g_lastFrustum[4];

struct Constants
{
    int32_t tileCountAndSize[4];
    float tileCountAndSizeFloat[4];
    float tileIDToTileFrustum[4]; // .xy offset, .zw scale (per tile)
};

// COLUMN TRIM (2026-12-20; stereo.cpp; user: "Trim the right eye's unused columns inside two-view ... build this"). With a view's
// columns trimmed its frustum is off-centre horizontally, and the two views' frusta differ ("Right eye": the left view centred
// across, the right [hl1, halfH]; "Both eyes": mirrored). An upload is matched against BOTH views' frusta: the game writes the
// centred offset for the view's own span, which names the view where the spans differ; where they are equal (Both eyes on a
// symmetric headset: the same spans, opposite offsets) the view of the last pass constants recognised on this context
// (aerconst::ContextView) decides, and with neither it is left alone (counted: "ambiguous").
std::atomic<long long> g_ambiguous{0}, g_byContext{0};

void Process(void* data, bool viaUpdate, ID3D11DeviceContext* ctx)
{
    Constants* c = static_cast<Constants*>(data);
    g_candidates.fetch_add(1, std::memory_order_relaxed);
    const int32_t* t = c->tileCountAndSize;
    if (t[0] < 1 || t[0] > 2048 || t[1] < 1 || t[1] > 2048 || t[2] < 4 || t[2] > 256 || t[3] < 4 || t[3] > 256)
        return;
    // The tile COUNTS may be the exact quotient as floats while the ints are rounded up (2026-12-03: at render scale 1.75
    // an eye is 3780 px high = 236.25 tiles of 16 -- the old exact match never caught it; at 2.0 every count was whole):
    // a float count within (int - 1, int]; the tile SIZES exactly.
    const float* tf = c->tileCountAndSizeFloat;
    const bool match = tf[0] > t[0] - 1 && tf[0] <= t[0] && tf[1] > t[1] - 1 && tf[1] <= t[1] && tf[2] == static_cast<float>(t[2]) &&
                       tf[3] == static_cast<float>(t[3]);
    if (!match)
    {
        for (int k = 0; k < 4; ++k)
        {
            g_rejectInt[k].store(t[k], std::memory_order_relaxed);
            g_rejectFloat[k].store(tf[k], std::memory_order_relaxed);
        }
        g_rejected.fetch_add(1, std::memory_order_relaxed);
        return; // not the tile classification constants
    }
    g_seen.fetch_add(1, std::memory_order_relaxed);
    if (viaUpdate)
        g_viaUpdate.fetch_add(1, std::memory_order_relaxed);
    float* f = c->tileIDToTileFrustum;
    for (int k = 0; k < 4; ++k)
    {
        g_lastTiles[k].store(t[k], std::memory_order_relaxed);
        g_lastGame[k].store(f[k], std::memory_order_relaxed);
    }
    float fr[4];
    bool alternating = false;
    if (!stereo::ViewFrustum(0, fr, &alternating)) // (AER or two views: ROW TRIM above)
    {
        g_noFrustum.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    constexpr float kTolerance = 2e-3f;
    // COLUMN TRIM (above): two views with columns trimmed -- the view this upload is for, by its centred offset, else by context.
    if (!alternating && stereo::ColumnTrim())
    {
        float fv[2][4];
        bool centredFor[2] = {}, eyeFor[2] = {};
        const bool have1 = stereo::ViewFrustum(1, fv[1], nullptr);
        memcpy(fv[0], fr, sizeof(fr));
        for (int v = 0; v < (have1 ? 2 : 1); ++v)
        {
            const float cx = -(fv[v][1] - fv[v][0]) * 0.5f, cy = -(fv[v][3] - fv[v][2]) * 0.5f;
            centredFor[v] = std::fabs(f[0] - cx) < kTolerance && std::fabs(f[1] - cy) < kTolerance;
            eyeFor[v] = std::fabs(f[0] - fv[v][0]) < kTolerance && std::fabs(f[1] + fv[v][3]) < kTolerance;
        }
        int view = centredFor[0] != centredFor[1] ? (centredFor[0] ? 0 : 1) : -1;
        if (view < 0 && centredFor[0] && centredFor[1])
        {
            view = aerconst::ContextView(ctx);
            if (view >= 0)
                g_byContext.fetch_add(1, std::memory_order_relaxed);
        }
        if (view >= 0)
            memcpy(fr, fv[view], sizeof(fr));
        else if (centredFor[0] || centredFor[1])
        {
            g_ambiguous.fetch_add(1, std::memory_order_relaxed); // (centred for both, the view not known: left alone)
            if (!eyeFor[0] && !eyeFor[1])
            {
                g_centred.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        else if (eyeFor[1] && !eyeFor[0])
            memcpy(fr, fv[1], sizeof(fr)); // (the eye's values already: counted as such below)
    }
    for (int k = 0; k < 4; ++k)
        g_lastFrustum[k].store(fr[k], std::memory_order_relaxed);
    const float hl = fr[0], hr = fr[1], vb = fr[2], vt = fr[3];
    const float centredX = -(hr - hl) * 0.5f, centredY = -(vt - vb) * 0.5f;
    const float eyeX = hl, eyeY = -vt;
    const bool isCentred = std::fabs(f[0] - centredX) < kTolerance && std::fabs(f[1] - centredY) < kTolerance;
    const bool isEye = std::fabs(f[0] - eyeX) < kTolerance && std::fabs(f[1] - eyeY) < kTolerance;
    if (isEye)
        g_eye.fetch_add(1, std::memory_order_relaxed); // (also when the frustum is centred: then both hold)
    else if (isCentred)
        g_centred.fetch_add(1, std::memory_order_relaxed);
    else
        g_neither.fetch_add(1, std::memory_order_relaxed);
    if (settings::kSunTileFix && isCentred && !isEye) // (2026-12-18: two views too -- ROW TRIM above)
    {
        f[0] = eyeX;
        f[1] = eyeY;
        g_corrected.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- Hooks ----
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using UpdateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
MapFn g_deferredMap = nullptr;
UnmapFn g_unmap[2] = {};
UpdateFn g_update[2] = {};

void Dispatch(void* data, UINT size, bool viaUpdate, ID3D11Resource* dst, ID3D11DeviceContext* ctx)
{
    if (size == kConstantsSize)
        Process(data, viaUpdate, ctx);
    else
        aerconst::OnUpload(size, data, dst, ctx); // (AER CONSTANTS; 2026-12-18 MV PER EYE: and its buffer; 2026-12-20 COLUMN TRIM: its context)
}

// DLSS / DLAA (2026-12-18; dlss.cpp): the Map / Unmap / UpdateSubresource made inside the mod's DLSS / NGX work
// (dlss::InOwnWork: NGX's own uploads, the mod's motion-vector constants) go straight to D3D -- never taken for the game's
// constants here or in aerconst.cpp (its Map is passed the same way by readback.cpp's hook, so no pending map is left).
template <int K> void STDMETHODCALLTYPE UnmapDetour(ID3D11DeviceContext* c, ID3D11Resource* res, UINT sub)
{
    if (dlss::InOwnWork())
    {
        g_unmap[K](c, res, sub);
        return;
    }
    culltrace::BeforeUnmap(res); // (CULLING TRACE: the discard map's data, while a trace runs)
    phoenixcensus::BeforeUnmap(c, res); // (PHOENIX HUD CENSUS: the buffer's contents, while a census runs; idle: one thread-local test)
    if (res && t_mapCount > 0)
        for (int i = t_mapCount - 1; i >= 0; --i)
            if (t_maps[i].res == res)
            {
                const PendingMap m = t_maps[i];
                for (int j = i; j + 1 < t_mapCount; ++j)
                    t_maps[j] = t_maps[j + 1];
                --t_mapCount;
                if (m.data)
                    Dispatch(m.data, m.size, false, m.res, c);
                break;
            }
    g_unmap[K](c, res, sub);
}

template <int K>
void STDMETHODCALLTYPE UpdateDetour(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box, const void* src,
                                    UINT rowPitch, UINT depthPitch)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
    {
        g_update[K](c, dst, sub, box, src, rowPitch, depthPitch);
        return;
    }
    culltrace::BeforeUpdate(dst, box, src); // (CULLING TRACE)
    phoenixcensus::OnUpdate(c, dst, box, src); // (PHOENIX HUD CENSUS: while a census runs; idle: one atomic)
    hudcap::OnUpdate(c, dst, box, src);        // (GAME HUD SCREENS, 2026-12-23: cb6 / cb9's writes copied; off: one atomic)
    hudeye::OnConstantsUpdate(c, dst, box, src); // (SOFT MASKS PER EYE, 2026-12-23: cb8 / cb9's writes copied; not learnt yet: one atomic)
    if (dst && src && !box)
        if (const UINT size = CandidateSize(dst); size && size <= kMaxCopy)
        {
            alignas(16) unsigned char copy[kMaxCopy];
            memcpy(copy, src, size);
            Dispatch(copy, size, true, dst, c);
            g_update[K](c, dst, sub, box, copy, rowPitch, depthPitch);
            return;
        }
    g_update[K](c, dst, sub, box, src, rowPitch, depthPitch);
}

HRESULT STDMETHODCALLTYPE DeferredMapDetour(ID3D11DeviceContext* c, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags,
                                            D3D11_MAPPED_SUBRESOURCE* out)
{
    if (dlss::InOwnWork()) // (DLSS / DLAA: the mod's own work, straight to D3D)
        return g_deferredMap(c, res, sub, type, flags, out);
    const HRESULT hr = g_deferredMap(c, res, sub, type, flags, out);
    AfterMap(res, type, hr, out);
    return hr;
}

bool Hook(void* target, void* detour, void** original, const char* what)
{
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s == MH_OK)
        s = MH_EnableHook(target);
    if (s != MH_OK)
        BPVR_ERROR("sun tiles: %s hook @ %p: %s", what, target, MH_StatusToString(s));
    return s == MH_OK;
}

} // namespace

void AfterMap(ID3D11Resource* res, D3D11_MAP type, HRESULT hr, const D3D11_MAPPED_SUBRESOURCE* out)
{
    culltrace::AfterMap(res, type, hr, out); // (CULLING TRACE)
    phoenixcensus::AfterMap(res, type, hr, out); // (PHOENIX HUD CENSUS: while a census runs; idle: one atomic)
    if (type != D3D11_MAP_WRITE_DISCARD || FAILED(hr) || !res || !out || !out->pData)
        return;
    const UINT size = CandidateSize(res);
    if (!size)
        return;
    for (int i = 0; i < t_mapCount; ++i)
        if (t_maps[i].res == res) // (mapped again before its Unmap: the newer data)
        {
            t_maps[i].data = out->pData;
            t_maps[i].size = size;
            return;
        }
    if (t_mapCount == kPending) // (full: the oldest dropped)
    {
        for (int j = 0; j + 1 < kPending; ++j)
            t_maps[j] = t_maps[j + 1];
        --t_mapCount;
    }
    t_maps[t_mapCount++] = PendingMap{res, out->pData, size};
}

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** iv = *reinterpret_cast<void***>(immediate);
    Hook(iv[15], reinterpret_cast<void*>(&UnmapDetour<0>), reinterpret_cast<void**>(&g_unmap[0]), "Unmap (immediate)");
    Hook(iv[48], reinterpret_cast<void*>(&UpdateDetour<0>), reinterpret_cast<void**>(&g_update[0]), "UpdateSubresource (immediate)");
    ID3D11DeviceContext* deferred = nullptr;
    if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
    {
        void** dv = *reinterpret_cast<void***>(deferred);
        if (dv[14] != iv[14]) // else readback.cpp's Map hook covers it
            Hook(dv[14], reinterpret_cast<void*>(&DeferredMapDetour), reinterpret_cast<void**>(&g_deferredMap), "Map (deferred)");
        if (dv[15] != iv[15])
            Hook(dv[15], reinterpret_cast<void*>(&UnmapDetour<1>), reinterpret_cast<void**>(&g_unmap[1]), "Unmap (deferred)");
        if (dv[48] != iv[48])
            Hook(dv[48], reinterpret_cast<void*>(&UpdateDetour<1>), reinterpret_cast<void**>(&g_update[1]),
                 "UpdateSubresource (deferred)");
        deferred->Release();
    }
}

void OnPresent()
{
    aerconst::OnPresent(); // (AER CONSTANTS: the census, samples, 10 s counts and the AER test notes)
    static unsigned long long next = 0, nextNone = 0;
    const unsigned long long now = GetTickCount64();
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const long long seen = g_seen.exchange(0), viaUpdate = g_viaUpdate.exchange(0), centred = g_centred.exchange(0),
                    eye = g_eye.exchange(0), neither = g_neither.exchange(0), corrected = g_corrected.exchange(0),
                    noFrustum = g_noFrustum.exchange(0), candidates = g_candidates.exchange(0), rejected = g_rejected.exchange(0);
    if (!seen)
    {
        if (now >= nextNone)
        {
            nextNone = now + 60000;
            BPVR_LOG("sun tiles: no tile-classification constants seen in 10 s (%lld writes of 1280-byte constant buffers through "
                     "Map / UpdateSubresource, none of them the tile constants; %lld had tile-like ints, the last: %d %d %d %d "
                     "with floats %.3f %.3f %.3f %.3f)",
                     candidates, rejected, g_rejectInt[0].load(), g_rejectInt[1].load(), g_rejectInt[2].load(), g_rejectInt[3].load(),
                     g_rejectFloat[0].load(), g_rejectFloat[1].load(), g_rejectFloat[2].load(), g_rejectFloat[3].load());
        }
        return;
    }
    float g[4], fr[4];
    int t[4];
    for (int k = 0; k < 4; ++k)
    {
        g[k] = g_lastGame[k].load(std::memory_order_relaxed);
        fr[k] = g_lastFrustum[k].load(std::memory_order_relaxed);
        t[k] = g_lastTiles[k].load(std::memory_order_relaxed);
    }
    BPVR_DETAIL("sun tiles: %lld writes in 10 s (%lld via UpdateSubresource), %dx%d tiles of %dx%d px. Last: offset %.4f %.4f, "
             "scale %.5f %.5f; the main view's frustum x %.3f..%.3f, y %.3f..%.3f (centred offset would be %.4f %.4f, the "
             "eye's %.4f %.4f). Matched the eye %lld, centred %lld, neither %lld, no stereo %lld; corrected %lld (fix %s)",
             seen, viaUpdate, t[0], t[1], t[2], t[3], g[0], g[1], g[2], g[3], fr[0], fr[1], fr[2], fr[3], -(fr[1] - fr[0]) * 0.5f,
             -(fr[3] - fr[2]) * 0.5f, fr[0], -fr[3], eye, centred, neither, noFrustum, corrected, settings::kSunTileFix ? "on" : "off");
    // (2026-12-20, COLUMN TRIM) the views told apart by context where both views' centred offsets matched; left alone where not
    const long long byContext = g_byContext.exchange(0), ambiguous = g_ambiguous.exchange(0);
    if (byContext || ambiguous)
        BPVR_DETAIL("sun tiles (column trim, 10 s): %lld uploads matched both views' centred offset -- %lld told apart by the context's pass view, %lld "
                    "left alone (view unknown)",
                    byContext + ambiguous, byContext, ambiguous);
}

} // namespace bpvr::suntiles
