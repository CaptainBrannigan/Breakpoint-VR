#include "drawwalk.h"

#include "log.h"
#include "settings.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdio>
#include <mutex>

// DRAW WALKER (2026-11-25, branch gpu-occlusion-and-draw-walker). The MOHW way of isolating a draw.
// Level 1, the game's IMMEDIATE context: every draw, dispatch and command-list replay is a numbered "unit", counted
// from 0 each frame (Present closes the frame). "Draw walker mode": 0 off, 1 hide unit N, 2 hide units N and after,
// 3 hide units before N; N = hundreds x 100 + ones.
// Live (first run): a frame is ~227 units -- 67 command-list replays, 78 dispatches, ~80 direct draws. The scene is
// recorded on worker threads' DEFERRED contexts (d3d11 gives those their own code) and replayed as lists; the
// flickering bushes were inside unit 35, a replay.
// Level 2, inside a list: the deferred contexts' draws and FinishCommandList are hooked too. Each recorded list is
// tied to the context that recorded it and its draws by type; when unit N is a replay, its recording context becomes
// the target, and "Inside list mode" (0 off, 1 hide draw M, 2 hide draws M and after; M = hundreds x 100 + ones)
// hides draws by their number within each list that context records (one context may record several lists a frame:
// the log says how many). Hiding a dispatch can leave GPU-built draw lists stale. The log describes unit N (and for a
// replay its recording context and draw breakdown) and draw M when the selection changes, and gives the frame's
// totals every 10 s while the walker is on. All hooks are in d3d11.dll (MinHook, like Present): not game code.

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
const char* const kShortNames[kTypeCount] = {"DI", "D", "DII", "DInst", "DAuto", "DIIIndirect", "DInstIndirect", "Disp", "DispIndirect", "Exec"};

struct UnitInfo
{
    int type = -1;
    unsigned a = 0, b = 0, c = 0;
    void* p = nullptr;
};

void Describe(const UnitInfo& u, char* out, size_t size)
{
    if (u.type < 0)
        snprintf(out, size, "past the end");
    else if (u.type == kDrawIndexedInstancedIndirect || u.type == kDrawInstancedIndirect || u.type == kDispatchIndirect)
        snprintf(out, size, "%s (args buffer %p +%u)", kTypeNames[u.type], u.p, u.a);
    else if (u.type == kExecuteCommandList)
        snprintf(out, size, "ExecuteCommandList (list %p, restore state %u)", u.p, u.a);
    else if (u.type == kDrawIndexedInstanced || u.type == kDrawInstanced)
        snprintf(out, size, "%s (%u per instance, %u instances, start %u)", kTypeNames[u.type], u.a, u.b, u.c);
    else
        snprintf(out, size, "%s (%u, %u, %u)", kTypeNames[u.type], u.a, u.b, u.c);
}

void Breakdown(const unsigned types[kTypeCount], char* out, size_t size)
{
    size_t n = 0;
    out[0] = 0;
    for (int t = 0; t < kTypeCount && n < size; ++t)
        if (types[t])
            n += snprintf(out + n, size - n, "%s%u %s", n ? ", " : "", types[t], kShortNames[t]);
    if (!n)
        snprintf(out, size, "nothing");
}

// ---- Immediate context (one thread at a time by D3D11's rules) ----
std::atomic<ID3D11DeviceContext*> g_immediate{nullptr};
unsigned g_unit = 0;
unsigned g_typeCount[kTypeCount] = {};
unsigned g_hidden = 0;
UnitInfo g_selected; // unit N this frame

// ---- Deferred contexts (each used by one worker at a time) ----
constexpr int kMaxContexts = 64;
struct Deferred
{
    std::atomic<ID3D11DeviceContext*> ctx{nullptr};
    unsigned draws = 0; // in the recording under way
    unsigned types[kTypeCount] = {};
    std::atomic<unsigned> finished{0}, finishedLastFrame{0};
    UnitInfo innerSel; // draw M of its latest recording
    std::atomic<unsigned> innerHidden{0};
};
Deferred g_def[kMaxContexts];
std::atomic<long long> g_deferredDraws{0};

struct ListInfo
{
    ID3D11CommandList* list = nullptr;
    int ctx = -1;
    unsigned draws = 0;
    unsigned types[kTypeCount] = {};
};
ListInfo g_lists[512];
int g_listNext = 0;
std::mutex g_listMutex;
std::atomic<int> g_targetCtx{-1}; // the context that recorded unit N's list, last time it was replayed
ListInfo g_selectedList;           // unit N's list this frame (immediate thread)

int Mode()
{
    return settings::kDrawWalkMode;
}
unsigned Index()
{
    return static_cast<unsigned>(settings::kDrawWalkHundreds) * 100u + static_cast<unsigned>(settings::kDrawWalkOnes);
}
int InnerMode()
{
    return settings::kDrawWalkMode ? settings::kDrawWalkInnerMode : 0;
}
unsigned InnerIndex()
{
    return static_cast<unsigned>(settings::kDrawWalkInnerHundreds) * 100u + static_cast<unsigned>(settings::kDrawWalkInnerOnes);
}

int DeferredIndex(ID3D11DeviceContext* c)
{
    for (int i = 0; i < kMaxContexts; ++i)
        if (g_def[i].ctx.load(std::memory_order_relaxed) == c)
            return i;
    for (int i = 0; i < kMaxContexts; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_def[i].ctx.compare_exchange_strong(expected, c))
            return i;
    }
    return -1;
}

bool FindList(ID3D11CommandList* list, ListInfo* out)
{
    std::lock_guard<std::mutex> lock(g_listMutex);
    for (int i = 0; i < 512; ++i)
    {
        const ListInfo& l = g_lists[(g_listNext - 1 - i + 1024) % 512]; // newest first
        if (l.list == list)
        {
            *out = l;
            return true;
        }
    }
    return false;
}

bool HideDeferred(ID3D11DeviceContext* ctx, int type, unsigned a, unsigned b, unsigned c, void* p)
{
    const int i = DeferredIndex(ctx);
    g_deferredDraws.fetch_add(1, std::memory_order_relaxed);
    if (i < 0)
        return false;
    Deferred& d = g_def[i];
    const unsigned m = d.draws++;
    ++d.types[type];
    const int inner = InnerMode();
    if (!inner || i != g_targetCtx.load(std::memory_order_relaxed))
        return false;
    const unsigned mm = InnerIndex();
    if (m == mm)
        d.innerSel = UnitInfo{type, a, b, c, p};
    const bool hide = (inner == 1 && m == mm) || (inner == 2 && m >= mm);
    if (hide)
        d.innerHidden.fetch_add(1, std::memory_order_relaxed);
    return hide;
}

// Numbers the unit (immediate) or the recorded draw (deferred); true when it must be skipped.
bool Hide(ID3D11DeviceContext* ctx, int type, unsigned a, unsigned b, unsigned c, void* p)
{
    if (ctx != g_immediate.load(std::memory_order_relaxed))
        return HideDeferred(ctx, type, a, b, c, p);
    const unsigned unit = g_unit++;
    ++g_typeCount[type];
    const int mode = Mode();
    if (!mode)
        return false;
    const unsigned n = Index();
    if (unit == n)
    {
        g_selected = UnitInfo{type, a, b, c, p};
        if (type == kExecuteCommandList)
        {
            ListInfo l;
            if (FindList(static_cast<ID3D11CommandList*>(p), &l))
            {
                g_selectedList = l;
                g_targetCtx.store(l.ctx, std::memory_order_relaxed);
            }
        }
    }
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
using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using FinishCommandListFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);

// One set of originals per context kind (immediate / deferred code).
struct Originals
{
    DrawIndexedFn drawIndexed = nullptr;
    DrawFn draw = nullptr;
    DrawIndexedInstancedFn drawIndexedInstanced = nullptr;
    DrawInstancedFn drawInstanced = nullptr;
    DrawAutoFn drawAuto = nullptr;
    DrawIndirectFn drawIndexedInstancedIndirect = nullptr;
    DrawIndirectFn drawInstancedIndirect = nullptr;
    DispatchFn dispatch = nullptr;
    DrawIndirectFn dispatchIndirect = nullptr;
    ExecuteCommandListFn executeCommandList = nullptr;
    FinishCommandListFn finishCommandList = nullptr;
};
Originals g_imm, g_def2;

template <Originals* O> struct Detours
{
    static void STDMETHODCALLTYPE DrawIndexed(ID3D11DeviceContext* c, UINT count, UINT start, INT base)
    {
        if (!Hide(c, kDrawIndexed, count, start, static_cast<unsigned>(base), nullptr))
            O->drawIndexed(c, count, start, base);
    }
    static void STDMETHODCALLTYPE Draw(ID3D11DeviceContext* c, UINT count, UINT start)
    {
        if (!Hide(c, kDraw, count, start, 0, nullptr))
            O->draw(c, count, start);
    }
    static void STDMETHODCALLTYPE DrawIndexedInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, INT base,
                                                       UINT startInst)
    {
        if (!Hide(c, kDrawIndexedInstanced, count, instances, start, nullptr))
            O->drawIndexedInstanced(c, count, instances, start, base, startInst);
    }
    static void STDMETHODCALLTYPE DrawInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, UINT startInst)
    {
        if (!Hide(c, kDrawInstanced, count, instances, start, nullptr))
            O->drawInstanced(c, count, instances, start, startInst);
    }
    static void STDMETHODCALLTYPE DrawAuto(ID3D11DeviceContext* c)
    {
        if (!Hide(c, kDrawAuto, 0, 0, 0, nullptr))
            O->drawAuto(c);
    }
    static void STDMETHODCALLTYPE DrawIndexedInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset)
    {
        if (!Hide(c, kDrawIndexedInstancedIndirect, offset, 0, 0, args))
            O->drawIndexedInstancedIndirect(c, args, offset);
    }
    static void STDMETHODCALLTYPE DrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset)
    {
        if (!Hide(c, kDrawInstancedIndirect, offset, 0, 0, args))
            O->drawInstancedIndirect(c, args, offset);
    }
    static void STDMETHODCALLTYPE Dispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z)
    {
        if (!Hide(c, kDispatch, x, y, z, nullptr))
            O->dispatch(c, x, y, z);
    }
    static void STDMETHODCALLTYPE DispatchIndirect(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset)
    {
        if (!Hide(c, kDispatchIndirect, offset, 0, 0, args))
            O->dispatchIndirect(c, args, offset);
    }
    static void STDMETHODCALLTYPE ExecuteCommandList(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
    {
        if (!Hide(c, kExecuteCommandList, restore, 0, 0, list))
            O->executeCommandList(c, list, restore);
    }
    static HRESULT STDMETHODCALLTYPE FinishCommandList(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** out)
    {
        const HRESULT r = O->finishCommandList(c, restore, out);
        const int i = DeferredIndex(c);
        if (i < 0)
            return r;
        Deferred& d = g_def[i];
        if (SUCCEEDED(r) && out && *out)
        {
            ListInfo l;
            l.list = *out;
            l.ctx = i;
            l.draws = d.draws;
            memcpy(l.types, d.types, sizeof(l.types));
            std::lock_guard<std::mutex> lock(g_listMutex);
            g_lists[g_listNext] = l;
            g_listNext = (g_listNext + 1) % 512;
        }
        d.draws = 0;
        memset(d.types, 0, sizeof(d.types));
        d.finished.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
};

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

// Hooks a context kind's methods; slots whose code is already hooked (shared with the other kind) are left alone.
template <Originals* O> int HookContext(void** vt, void** already)
{
    using D = Detours<O>;
    struct Slot
    {
        int index;
        void* detour;
        void** original;
        const char* name;
    } slots[] = {
        {12, reinterpret_cast<void*>(&D::DrawIndexed), reinterpret_cast<void**>(&O->drawIndexed), "DrawIndexed"},
        {13, reinterpret_cast<void*>(&D::Draw), reinterpret_cast<void**>(&O->draw), "Draw"},
        {20, reinterpret_cast<void*>(&D::DrawIndexedInstanced), reinterpret_cast<void**>(&O->drawIndexedInstanced), "DrawIndexedInstanced"},
        {21, reinterpret_cast<void*>(&D::DrawInstanced), reinterpret_cast<void**>(&O->drawInstanced), "DrawInstanced"},
        {38, reinterpret_cast<void*>(&D::DrawAuto), reinterpret_cast<void**>(&O->drawAuto), "DrawAuto"},
        {39, reinterpret_cast<void*>(&D::DrawIndexedInstancedIndirect), reinterpret_cast<void**>(&O->drawIndexedInstancedIndirect),
         "DrawIndexedInstancedIndirect"},
        {40, reinterpret_cast<void*>(&D::DrawInstancedIndirect), reinterpret_cast<void**>(&O->drawInstancedIndirect), "DrawInstancedIndirect"},
        {41, reinterpret_cast<void*>(&D::Dispatch), reinterpret_cast<void**>(&O->dispatch), "Dispatch"},
        {42, reinterpret_cast<void*>(&D::DispatchIndirect), reinterpret_cast<void**>(&O->dispatchIndirect), "DispatchIndirect"},
        {58, reinterpret_cast<void*>(&D::ExecuteCommandList), reinterpret_cast<void**>(&O->executeCommandList), "ExecuteCommandList"},
        {114, reinterpret_cast<void*>(&D::FinishCommandList), reinterpret_cast<void**>(&O->finishCommandList), "FinishCommandList"},
    };
    int ok = 0;
    for (const Slot& s : slots)
    {
        if (already && already[s.index] == vt[s.index])
            continue; // same code as the other kind: already hooked there
        ok += HookSlot(vt, s.index, s.detour, s.original, s.name);
    }
    return ok;
}

} // namespace

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** vt = *reinterpret_cast<void***>(immediate);
    static void* immediateTable[115];
    memcpy(immediateTable, vt, sizeof(immediateTable)); // the code addresses, before any hook rewrites them (it doesn't)
    const int ok = HookContext<&g_imm>(vt, nullptr);
    ID3D11DeviceContext* deferred = nullptr;
    int okDeferred = -1;
    if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
    {
        okDeferred = HookContext<&g_def2>(*reinterpret_cast<void***>(deferred), immediateTable);
        deferred->Release();
    }
    BPVR_LOG("draw walker: %d context methods hooked on the immediate context's code, %d on the deferred contexts' code", ok,
             okDeferred);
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
    const ListInfo selList = g_selectedList;
    g_unit = 0;
    g_hidden = 0;
    memset(g_typeCount, 0, sizeof(g_typeCount));
    g_selected = UnitInfo{};
    g_selectedList = ListInfo{};
    for (Deferred& d : g_def)
        if (d.ctx.load(std::memory_order_relaxed))
            d.finishedLastFrame.store(d.finished.exchange(0));

    const int mode = Mode(), inner = InnerMode();
    const unsigned n = Index(), m = InnerIndex();
    const int target = g_targetCtx.load();
    static int lastMode = 0, lastInner = 0;
    static unsigned lastIndex = ~0u, lastInnerIndex = ~0u;
    static unsigned long long nextStats = 0;
    const unsigned long long now = GetTickCount64();
    if (mode && (mode != lastMode || n != lastIndex))
    {
        char what[200], list[200] = "";
        Describe(sel, what, sizeof(what));
        if (sel.type == kExecuteCommandList)
        {
            if (selList.ctx >= 0)
            {
                char b[160];
                Breakdown(selList.types, b, sizeof(b));
                snprintf(list, sizeof(list), "; recorded on deferred context #%d (%u lists a frame): %u draws: %s", selList.ctx,
                         g_def[selList.ctx].finishedLastFrame.load(), selList.draws, b);
            }
            else
                snprintf(list, sizeof(list), "; its recording wasn't seen");
        }
        BPVR_LOG("draw walker: mode %d, N = %u of %u units: unit N is %s%s; %u unit(s) hidden", mode, n, units, what, list, hidden);
        lastMode = mode;
        lastIndex = n;
    }
    else if (!mode && lastMode)
    {
        BPVR_LOG("draw walker: off");
        lastMode = 0;
        lastIndex = ~0u;
    }
    if (inner && target >= 0 && (inner != lastInner || m != lastInnerIndex))
    {
        char what[200];
        Describe(g_def[target].innerSel, what, sizeof(what));
        BPVR_LOG("draw walker: inside deferred context #%d's lists, mode %d, M = %u: draw M is %s; %u draw(s) hidden since", target,
                 inner, m, what, g_def[target].innerHidden.exchange(0));
        lastInner = inner;
        lastInnerIndex = m;
    }
    else if (!inner && lastInner)
    {
        BPVR_LOG("draw walker: inside lists off");
        lastInner = 0;
        lastInnerIndex = ~0u;
    }
    if (mode && now >= nextStats)
    {
        nextStats = now + 10000;
        char b[220];
        Breakdown(types, b, sizeof(b));
        int contexts = 0;
        for (const Deferred& d : g_def)
            contexts += d.ctx.load(std::memory_order_relaxed) != nullptr;
        BPVR_LOG("draw walker: frame of %u units (%s); %d deferred contexts, %lld deferred draws in 10 s", units, b, contexts,
                 g_deferredDraws.exchange(0));
    }
}

} // namespace bpvr::drawwalk
