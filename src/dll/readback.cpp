#include "readback.h"

#include "log.h"
#include "settings.h"
#include "suntiles.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>

#include <cmath>

// THE AER POP-IN (2026-11-26, solved). With alternating-eye rendering uncapped (~120 fps), rocks, ferns, cliffs and vines
// vanished for single frames. The draw walker's frame stats (out of the build since the fix: tools/diagnostics) showed whole
// batches missing from the main view's G-buffer lists on single frames: the CPU culling's result was short.
// The game maps a ring of three 50000-byte buffers (plus 16-byte and 512 KB ones) with Map(READ, DO_NOT_WAIT) on the
// immediate context, ~75 a second each; uncapped, 20-25% of the 50000-byte ones came back
// DXGI_ERROR_WAS_STILL_DRAWING, on alternate frames (one eye's, in AER). The game then keeps an older result, likely
// the other eye's, and its culling drops what only this eye sees. How often a result isn't ready depends on GPU time
// against the frame interval: hence the dependence on AO, resolution and the frame cap.
// The fix: drop DO_NOT_WAIT from the game's read Maps, so each waits for its result. Live: busy 380-680 of ~1130
// frames per 10 s -> 0, one-frame draw dips of 3% or more 26-42 per 10 s -> 0, frame time 8.7 -> 8.5 ms (~100 ms
// waited per 10 s); the user saw no pop-in and no fps change.
// Only the immediate context can Map for reading (deferred contexts only write), and the mod itself never maps for
// reading, so every read Map seen here is the game's.

namespace bpvr::readback {
namespace {

using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
MapFn g_map = nullptr;

// Immediate context thread only (read Maps happen there).
unsigned long long g_waited = 0, g_wereBusy = 0, g_gaveUp = 0;
double g_waitedMs = 0.0;
double g_qpcPerMs = 0.0;

HRESULT STDMETHODCALLTYPE MapDetour(ID3D11DeviceContext* c, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags,
                                    D3D11_MAPPED_SUBRESOURCE* out)
{
    if (!settings::kWaitForGpuReadbacks || !(flags & D3D11_MAP_FLAG_DO_NOT_WAIT) ||
        (type != D3D11_MAP_READ && type != D3D11_MAP_READ_WRITE))
    {
        const HRESULT hr = g_map(c, res, sub, type, flags, out);
        suntiles::AfterMap(res, type, hr, out); // the sun tile constants (WRITE_DISCARD; this hook is the only one on Map's code)
        return hr;
    }
    // (2026-12-14, user: "large spikes that briefly froze the VR connection"; log 12:46-12:53: in normal stereo these
    // waits took 32-40 s of every minute -- the GPU's queue was deep at render scale 2.0, so each read waited for all of
    // it, CPU and GPU in lockstep.) Only in AER now, where the pop-in it fixes comes from (one eye's culling result
    // reused by the other); and each read waits at most kReadbackWaitMaxMs, then the game gets "still drawing" as before.
    if (!settings::AerOn())
    {
        const HRESULT hr = g_map(c, res, sub, type, flags, out);
        suntiles::AfterMap(res, type, hr, out);
        return hr;
    }
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    HRESULT hr = g_map(c, res, sub, type, flags, out);
    const double budget = std::fmax(0.0, static_cast<double>(settings::kReadbackWaitMaxMs));
    double ms = 0.0;
    while (hr == DXGI_ERROR_WAS_STILL_DRAWING)
    {
        QueryPerformanceCounter(&t1);
        ms = g_qpcPerMs > 0.0 ? static_cast<double>(t1.QuadPart - t0.QuadPart) / g_qpcPerMs : budget;
        if (ms >= budget)
        {
            ++g_gaveUp;
            break;
        }
        YieldProcessor();
        hr = g_map(c, res, sub, type, flags, out);
    }
    QueryPerformanceCounter(&t1);
    ++g_waited;
    ms = g_qpcPerMs > 0.0 ? static_cast<double>(t1.QuadPart - t0.QuadPart) / g_qpcPerMs : 0.0;
    g_waitedMs += ms;
    g_wereBusy += ms > 0.05; // it actually had to wait (it would have come back "still drawing")
    return hr;
}

} // namespace

void Install(ID3D11DeviceContext* immediate)
{
    if (!immediate)
        return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcPerMs = static_cast<double>(f.QuadPart) / 1000.0;
    void* target = (*reinterpret_cast<void***>(immediate))[14]; // ID3D11DeviceContext::Map
    MH_STATUS s = MH_CreateHook(target, reinterpret_cast<void*>(&MapDetour), reinterpret_cast<void**>(&g_map));
    if (s == MH_OK)
        s = MH_EnableHook(target);
    if (s == MH_OK)
        BPVR_LOG("GPU readbacks: Map hook @ %p (wait for GPU readbacks %s)", target, settings::kWaitForGpuReadbacks ? "on" : "off");
    else
        BPVR_ERROR("GPU readbacks: Map hook @ %p: %s (the AER pop-in fix is unavailable)", target, MH_StatusToString(s));
}

void OnPresent()
{
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    if (next && g_waited)
        BPVR_DETAIL("GPU readbacks in 60 s (AER): %llu made to wait, %llu of them for real, %llu gave up at the limit, %.1f ms waited in all", g_waited, g_wereBusy, g_gaveUp,
                    g_waitedMs);
    next = now + 60000;
    g_waited = g_wereBusy = g_gaveUp = 0;
    g_waitedMs = 0.0;
}

} // namespace bpvr::readback
