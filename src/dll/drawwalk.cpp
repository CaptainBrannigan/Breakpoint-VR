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
// The deferred contexts' draws and FinishCommandList are hooked too: each recorded list is tied to the context that
// recorded it and its draws by type (the log gives a replay's breakdown).
// Level 2 first tried "draw M inside unit N's list", targeting the context that recorded it. Live it jittered: the game
// hands its lists to 10 worker contexts in a different order every frame (unit 35's recorder changed every frame).
// Level 2 now walks GPU BATCH SLOTS: most draws inside the lists are indirect draws reading their arguments from one
// shared args buffer, each at its own offset. Offset / 20 (DrawIndexedInstancedIndirect) or / 16 (DrawInstancedIndirect)
// is a slot that stays the same every frame, whichever thread records it. "Indirect slot mode" (0 off, 1 hide slot B,
// 2 hide slots B and after, 3 hide slots before B; B = hundreds x 100 + ones) hides indirect draws by slot, on every
// context, independently of the unit walker. Hiding a dispatch can leave GPU-built draw lists stale. The log describes
// unit N (for a replay its recording context and draw breakdown) and slot B when the selection changes, and gives the
// frame's totals every 10 s while either walker is on. All hooks are in d3d11.dll (MinHook, like Present): not game
// code.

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
ListInfo g_selectedList; // unit N's list this frame (immediate thread)

// ---- GPU batch slots: indirect draws on any context (worker threads too, so atomics) ----
std::atomic<unsigned> g_slotDraws{0}, g_slotHidden{0}, g_slotMax{0}, g_slotHitsIndexed{0}, g_slotHitsPlain{0};
std::atomic<ID3D11Buffer*> g_slotBuffers[4];

int Mode()
{
    return settings::kDrawWalkMode;
}
unsigned Index()
{
    return static_cast<unsigned>(settings::kDrawWalkHundreds) * 100u + static_cast<unsigned>(settings::kDrawWalkOnes);
}
int SlotMode()
{
    return settings::kDrawWalkSlotMode;
}
unsigned SlotIndex()
{
    return static_cast<unsigned>(settings::kDrawWalkSlotHundreds) * 100u + static_cast<unsigned>(settings::kDrawWalkSlotOnes);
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

// Indirect draws by slot (args offset / their argument size); true when it must be skipped.
bool HideSlot(int type, unsigned offset, void* buffer)
{
    if (type != kDrawIndexedInstancedIndirect && type != kDrawInstancedIndirect)
        return false;
    g_slotDraws.fetch_add(1, std::memory_order_relaxed);
    const unsigned slot = offset / (type == kDrawIndexedInstancedIndirect ? 20u : 16u);
    unsigned top = g_slotMax.load(std::memory_order_relaxed);
    while (slot > top && !g_slotMax.compare_exchange_weak(top, slot))
    {
    }
    const int mode = SlotMode();
    if (!mode)
        return false;
    const unsigned b = SlotIndex();
    if (slot == b)
    {
        (type == kDrawIndexedInstancedIndirect ? g_slotHitsIndexed : g_slotHitsPlain).fetch_add(1, std::memory_order_relaxed);
        ID3D11Buffer* buf = static_cast<ID3D11Buffer*>(buffer);
        for (std::atomic<ID3D11Buffer*>& seen : g_slotBuffers)
        {
            ID3D11Buffer* expected = nullptr;
            if (seen.load(std::memory_order_relaxed) == buf || seen.compare_exchange_strong(expected, buf))
                break;
        }
    }
    const bool hide = (mode == 1 && slot == b) || (mode == 2 && slot >= b) || (mode == 3 && slot < b);
    if (hide)
        g_slotHidden.fetch_add(1, std::memory_order_relaxed);
    return hide;
}

void CountDeferred(ID3D11DeviceContext* ctx, int type)
{
    const int i = DeferredIndex(ctx);
    g_deferredDraws.fetch_add(1, std::memory_order_relaxed);
    if (i < 0)
        return;
    ++g_def[i].draws;
    ++g_def[i].types[type];
}

// Numbers the unit (immediate) or counts the recorded draw (deferred); true when it must be skipped.
bool Hide(ID3D11DeviceContext* ctx, int type, unsigned a, unsigned b, unsigned c, void* p)
{
    const bool slotHide = HideSlot(type, a, p); // indirect draws: a = args offset, p = args buffer
    if (ctx != g_immediate.load(std::memory_order_relaxed))
    {
        CountDeferred(ctx, type);
        return slotHide;
    }
    const unsigned unit = g_unit++;
    ++g_typeCount[type];
    const int mode = Mode();
    if (!mode)
        return slotHide;
    const unsigned n = Index();
    if (unit == n)
    {
        g_selected = UnitInfo{type, a, b, c, p};
        if (type == kExecuteCommandList)
        {
            ListInfo l;
            if (FindList(static_cast<ID3D11CommandList*>(p), &l))
                g_selectedList = l;
        }
    }
    const bool hide = (mode == 1 && unit == n) || (mode == 2 && unit >= n) || (mode == 3 && unit < n);
    if (hide)
        ++g_hidden;
    return hide || slotHide;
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

    // Slot counts of the frame just closed (worker threads may already be recording the next: approximate).
    const unsigned slotDraws = g_slotDraws.exchange(0), slotHidden = g_slotHidden.exchange(0), slotMax = g_slotMax.exchange(0);
    const unsigned hitsIndexed = g_slotHitsIndexed.exchange(0), hitsPlain = g_slotHitsPlain.exchange(0);
    ID3D11Buffer* buffers[4];
    for (int i = 0; i < 4; ++i)
        buffers[i] = g_slotBuffers[i].exchange(nullptr);

    const int mode = Mode(), slotMode = SlotMode();
    const unsigned n = Index(), slot = SlotIndex();
    static int lastMode = 0, lastSlotMode = 0;
    static unsigned lastIndex = ~0u, lastSlot = ~0u;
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
    if (slotMode && (slotMode != lastSlotMode || slot != lastSlot))
    {
        char bufs[120] = "";
        size_t k = 0;
        for (ID3D11Buffer* b : buffers)
            if (b)
                k += snprintf(bufs + k, sizeof(bufs) - k, "%s%p", k ? ", " : "", static_cast<void*>(b));
        BPVR_LOG("draw walker: slot mode %d, B = %u: slot B drawn by %u DrawIndexedInstancedIndirect (args +%u) and %u "
                 "DrawInstancedIndirect (args +%u) last frame%s%s; %u indirect draw(s) hidden of %u, highest slot %u",
                 slotMode, slot, hitsIndexed, slot * 20, hitsPlain, slot * 16, k ? ", args buffers " : "", bufs, slotHidden,
                 slotDraws, slotMax);
        lastSlotMode = slotMode;
        lastSlot = slot;
    }
    else if (!slotMode && lastSlotMode)
    {
        BPVR_LOG("draw walker: slot mode off");
        lastSlotMode = 0;
        lastSlot = ~0u;
    }
    if ((mode || slotMode) && now >= nextStats)
    {
        nextStats = now + 10000;
        char b[220];
        Breakdown(types, b, sizeof(b));
        int contexts = 0;
        for (const Deferred& d : g_def)
            contexts += d.ctx.load(std::memory_order_relaxed) != nullptr;
        BPVR_LOG("draw walker: frame of %u units (%s); %d deferred contexts, %lld deferred draws in 10 s; %u indirect draws, "
                 "highest slot %u",
                 units, b, contexts, g_deferredDraws.exchange(0), slotDraws, slotMax);
    }
}

} // namespace bpvr::drawwalk
