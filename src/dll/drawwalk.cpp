#include "drawwalk.h"

#include "log.h"
#include "settings.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdio>

// DRAW WALKER (2026-11-25, branch gpu-occlusion-and-draw-walker; untested live). The MOHW way of isolating a draw:
// every draw, dispatch and command-list replay on the game's IMMEDIATE context is a numbered "unit", counted from 0
// each frame (Present closes the frame). The dashboard's "Draw walker" mode hides units:
//   0 off, 1 hide unit N, 2 hide units N and after, 3 hide units before N;   N = "x100" * 100 + "+1".
// Hiding a command-list replay hides everything the worker threads recorded into it; hiding a dispatch can leave
// GPU-built draw lists stale (that frame's culling / particles). Draws recorded on deferred contexts are counted (if
// d3d11 gives them their own code) but not numbered: once a list is pinned down, the next step walks inside it.
// The log says what the hidden unit is (type, counts, indirect args buffer) when the selection changes, and gives the
// frame's totals every 10 s while the walker is on. Context methods are hooked in d3d11.dll (MinHook, like Present):
// not game code.

namespace bpvr::drawwalk {
namespace {

enum UnitType
{
    kDrawIndexed,
    kDraw,
    kDrawIndexedInstanced,
    kDrawInstanced,
    kDrawAuto,
    kDrawIndexedInstancedIndirect,
    kDrawInstancedIndirect,
    kDispatch,
    kDispatchIndirect,
    kExecuteCommandList,
    kTypeCount
};
const char* const kTypeNames[kTypeCount] = {"DrawIndexed",
                                            "Draw",
                                            "DrawIndexedInstanced",
                                            "DrawInstanced",
                                            "DrawAuto",
                                            "DrawIndexedInstancedIndirect",
                                            "DrawInstancedIndirect",
                                            "Dispatch",
                                            "DispatchIndirect",
                                            "ExecuteCommandList"};

struct UnitInfo
{
    int type = -1;
    unsigned a = 0, b = 0, c = 0;
    void* p = nullptr;
};

std::atomic<ID3D11DeviceContext*> g_immediate{nullptr};
// Immediate-context state: one thread at a time by D3D11's rules.
unsigned g_unit = 0;
unsigned g_typeCount[kTypeCount] = {};
unsigned g_hidden = 0;
UnitInfo g_selected; // the unit at the selected index, this frame
std::atomic<long long> g_deferredDraws{0};

int Mode()
{
    return settings::kDrawWalkMode;
}

unsigned Index()
{
    return static_cast<unsigned>(settings::kDrawWalkHundreds) * 100u + static_cast<unsigned>(settings::kDrawWalkOnes);
}

// Numbers the unit; true when it must be skipped.
bool Hide(ID3D11DeviceContext* ctx, int type, unsigned a, unsigned b, unsigned c, void* p)
{
    if (ctx != g_immediate.load(std::memory_order_relaxed))
    {
        if (type != kExecuteCommandList)
            g_deferredDraws.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const unsigned unit = g_unit++;
    ++g_typeCount[type];
    const int mode = Mode();
    if (!mode)
        return false;
    const unsigned n = Index();
    if (unit == n)
        g_selected = UnitInfo{type, a, b, c, p};
    const bool hide = (mode == 1 && unit == n) || (mode == 2 && unit >= n) || (mode == 3 && unit < n);
    if (hide)
        ++g_hidden;
    return hide;
}

using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DrawAutoFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using DrawIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using DispatchIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);

DrawIndexedFn g_drawIndexed = nullptr;
DrawFn g_draw = nullptr;
DrawIndexedInstancedFn g_drawIndexedInstanced = nullptr;
DrawInstancedFn g_drawInstanced = nullptr;
DrawAutoFn g_drawAuto = nullptr;
DrawIndirectFn g_drawIndexedInstancedIndirect = nullptr;
DrawIndirectFn g_drawInstancedIndirect = nullptr;
DispatchFn g_dispatch = nullptr;
DispatchIndirectFn g_dispatchIndirect = nullptr;
ExecuteCommandListFn g_executeCommandList = nullptr;

void STDMETHODCALLTYPE HookDrawIndexed(ID3D11DeviceContext* c, UINT count, UINT start, INT base)
{
    if (!Hide(c, kDrawIndexed, count, start, static_cast<unsigned>(base), nullptr))
        g_drawIndexed(c, count, start, base);
}
void STDMETHODCALLTYPE HookDraw(ID3D11DeviceContext* c, UINT count, UINT start)
{
    if (!Hide(c, kDraw, count, start, 0, nullptr))
        g_draw(c, count, start);
}
void STDMETHODCALLTYPE HookDrawIndexedInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, INT base, UINT startInst)
{
    if (!Hide(c, kDrawIndexedInstanced, count, instances, start, nullptr))
        g_drawIndexedInstanced(c, count, instances, start, base, startInst);
}
void STDMETHODCALLTYPE HookDrawInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, UINT startInst)
{
    if (!Hide(c, kDrawInstanced, count, instances, start, nullptr))
        g_drawInstanced(c, count, instances, start, startInst);
}
void STDMETHODCALLTYPE HookDrawAuto(ID3D11DeviceContext* c)
{
    if (!Hide(c, kDrawAuto, 0, 0, 0, nullptr))
        g_drawAuto(c);
}
void STDMETHODCALLTYPE HookDrawIndexedInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset)
{
    if (!Hide(c, kDrawIndexedInstancedIndirect, offset, 0, 0, args))
        g_drawIndexedInstancedIndirect(c, args, offset);
}
void STDMETHODCALLTYPE HookDrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset)
{
    if (!Hide(c, kDrawInstancedIndirect, offset, 0, 0, args))
        g_drawInstancedIndirect(c, args, offset);
}
void STDMETHODCALLTYPE HookDispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z)
{
    if (!Hide(c, kDispatch, x, y, z, nullptr))
        g_dispatch(c, x, y, z);
}
void STDMETHODCALLTYPE HookDispatchIndirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset)
{
    if (!Hide(c, kDispatchIndirect, offset, 0, 0, args))
        g_dispatchIndirect(c, args, offset);
}
void STDMETHODCALLTYPE HookExecuteCommandList(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
{
    if (!Hide(c, kExecuteCommandList, restore, 0, 0, list))
        g_executeCommandList(c, list, restore);
}

bool HookSlot(void** vtable, int slot, void* detour, void** original, const char* name)
{
    void* target = vtable[slot];
    MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s == MH_OK)
        s = MH_EnableHook(target);
    if (s != MH_OK)
        BPVR_LOG("draw walker: %s hook @ %p: %s", name, target, MH_StatusToString(s));
    return s == MH_OK;
}

} // namespace

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** vt = *reinterpret_cast<void***>(immediate);
    int ok = 0;
    ok += HookSlot(vt, 12, reinterpret_cast<void*>(&HookDrawIndexed), reinterpret_cast<void**>(&g_drawIndexed), "DrawIndexed");
    ok += HookSlot(vt, 13, reinterpret_cast<void*>(&HookDraw), reinterpret_cast<void**>(&g_draw), "Draw");
    ok += HookSlot(vt, 20, reinterpret_cast<void*>(&HookDrawIndexedInstanced), reinterpret_cast<void**>(&g_drawIndexedInstanced),
                   "DrawIndexedInstanced");
    ok += HookSlot(vt, 21, reinterpret_cast<void*>(&HookDrawInstanced), reinterpret_cast<void**>(&g_drawInstanced), "DrawInstanced");
    ok += HookSlot(vt, 38, reinterpret_cast<void*>(&HookDrawAuto), reinterpret_cast<void**>(&g_drawAuto), "DrawAuto");
    ok += HookSlot(vt, 39, reinterpret_cast<void*>(&HookDrawIndexedInstancedIndirect),
                   reinterpret_cast<void**>(&g_drawIndexedInstancedIndirect), "DrawIndexedInstancedIndirect");
    ok += HookSlot(vt, 40, reinterpret_cast<void*>(&HookDrawInstancedIndirect), reinterpret_cast<void**>(&g_drawInstancedIndirect),
                   "DrawInstancedIndirect");
    ok += HookSlot(vt, 41, reinterpret_cast<void*>(&HookDispatch), reinterpret_cast<void**>(&g_dispatch), "Dispatch");
    ok += HookSlot(vt, 42, reinterpret_cast<void*>(&HookDispatchIndirect), reinterpret_cast<void**>(&g_dispatchIndirect),
                   "DispatchIndirect");
    ok += HookSlot(vt, 58, reinterpret_cast<void*>(&HookExecuteCommandList), reinterpret_cast<void**>(&g_executeCommandList),
                   "ExecuteCommandList");
    // A deferred context: does d3d11 record its draws through the same code (then they're counted as deferred)?
    ID3D11DeviceContext* deferred = nullptr;
    int shared = -1;
    if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
    {
        void** dvt = *reinterpret_cast<void***>(deferred);
        shared = 0;
        for (int slot : {12, 20, 39, 41})
            shared += dvt[slot] == vt[slot];
        deferred->Release();
    }
    BPVR_LOG("draw walker: %d/10 context methods hooked; deferred contexts %s", ok,
             shared < 0 ? "not checked" : shared == 4 ? "share that code (their draws are counted)" : "have their own code (not counted)");
}

void OnPresent(ID3D11Device* gameDevice)
{
    if (gameDevice && !g_immediate.load(std::memory_order_relaxed))
    {
        ID3D11DeviceContext* ctx = nullptr;
        gameDevice->GetImmediateContext(&ctx);
        if (ctx)
        {
            g_immediate.store(ctx); // the game's immediate context (the device keeps it alive)
            ctx->Release();
        }
    }
    const unsigned units = g_unit, hidden = g_hidden;
    unsigned types[kTypeCount];
    memcpy(types, g_typeCount, sizeof(types));
    const UnitInfo sel = g_selected;
    g_unit = 0;
    g_hidden = 0;
    memset(g_typeCount, 0, sizeof(g_typeCount));
    g_selected = UnitInfo{};

    const int mode = Mode();
    const unsigned n = Index();
    static int lastMode = 0;
    static unsigned lastIndex = ~0u;
    static unsigned long long nextStats = 0;
    const unsigned long long now = GetTickCount64();
    if (mode && (mode != lastMode || n != lastIndex))
    {
        char what[160] = "past the frame's end";
        if (sel.type >= 0)
        {
            if (sel.type == kDrawIndexedInstancedIndirect || sel.type == kDrawInstancedIndirect || sel.type == kDispatchIndirect)
                snprintf(what, sizeof(what), "%s (args buffer %p +%u)", kTypeNames[sel.type], sel.p, sel.a);
            else if (sel.type == kExecuteCommandList)
                snprintf(what, sizeof(what), "ExecuteCommandList (list %p, restore state %u)", sel.p, sel.a);
            else
                snprintf(what, sizeof(what), "%s (%u, %u, %u)", kTypeNames[sel.type], sel.a, sel.b, sel.c);
        }
        BPVR_LOG("draw walker: mode %d, N = %u of %u units: unit N is %s; %u unit(s) hidden", mode, n, units, what, hidden);
        lastMode = mode;
        lastIndex = n;
    }
    else if (!mode && lastMode)
    {
        BPVR_LOG("draw walker: off");
        lastMode = 0;
        lastIndex = ~0u;
    }
    if (mode && now >= nextStats)
    {
        nextStats = now + 10000;
        BPVR_LOG("draw walker: frame of %u units: %u DrawIndexed, %u Draw, %u DrawIndexedInstanced, %u DrawInstanced, %u DrawAuto, "
                 "%u DrawIndexedInstancedIndirect, %u DrawInstancedIndirect, %u Dispatch, %u DispatchIndirect, %u command lists; "
                 "%lld deferred draws in 10 s",
                 units, types[kDrawIndexed], types[kDraw], types[kDrawIndexedInstanced], types[kDrawInstanced], types[kDrawAuto],
                 types[kDrawIndexedInstancedIndirect], types[kDrawInstancedIndirect], types[kDispatch], types[kDispatchIndirect],
                 types[kExecuteCommandList], g_deferredDraws.exchange(0));
    }
}

} // namespace bpvr::drawwalk
