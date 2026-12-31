#include "readback.h"

#include "game.h"
#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "suntiles.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>
#include <intrin.h>

#include "dlss.h" // (DLSS / DLAA, 2026-12-18: the own-work guard)

extern "C" IMAGE_DOS_HEADER __ImageBase; // (THE MOD'S OWN MAPS: this DLL's image base, from the linker)

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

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
// Only the immediate context can Map for reading (deferred contexts only write). (2026-12-15: the mod does read back now --
// its own Maps are told apart by their return address and never waited on: THE MOD'S OWN MAPS, below.)

namespace bpvr::readback {
namespace {

using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
MapFn g_map = nullptr;

// Immediate context thread only (read Maps happen there).
unsigned long long g_waited = 0, g_wereBusy = 0, g_gaveUp = 0;
double g_waitedMs = 0.0;
double g_qpcPerMs = 0.0;

// TERRAIN TILE COUNTERS (2026-12-14 evening; user: low-detail terrain in stereo that only sharpens after a menu; the
// terrain virtual texture analysis, its verdict). The terrain's virtual texture (VT) learns which tiles the frame needs
// from a GPU feedback list, copied (GRB.exe+6C7D70) into a ring of 3 staging slots -- a 16-byte count buffer and a list
// buffer of atlas entries x 128 bytes (131072 at 1024 entries, 524288 at 4096) -- and mapped Map(READ, DO_NOT_WAIT) by the
// VT update GRB.exe+6B7130 (the list only when the count came back). "Still drawing" drops that frame's requests (VT+0x1B8
// and GRB.exe+59A6E50 = 0: no sorting, no request processing, no tiles). How many new tiles a good frame renders is
// unknown (2026-12-15 review T4: the queue reaches 32; kVtQueued is the last update's value, not a per-frame count, and
// "queued" isn't "rendered"). The suspected cause then: the GPU ~3 frames behind at render scale 2.0, so the 2-3 frame old
// copy is busy almost every frame -- starvation (busy readbacks, requests 0) against saturation (requests at the entry
// count) against throughput (neither). (2026-12-15 investigation: starvation, but because in stereo the copy pass and the
// update run per view -- 2 a frame against a ring of 3, so every slot is mapped 1-1.5 frames after its copy. The fix is
// the TERRAIN READBACK HOLD below.)
// Read-only: these globals are sampled at each Present, the Maps counted here. Every 5 s while stereo runs (and for the 3
// windows after it stops: a menu's catch-up) one line. Globals (GRB.exe+X of the analysed build, all in .arch):
constexpr uintptr_t kVtRequests = 0x59A6E50;    // dword: requests read back by the last VT update (0 = busy readback, or none)
constexpr uintptr_t kVtEntries = 0x59A6E54;     // dword: atlas entries (the VT cache's +0x4E; 1024, or 4096 at VT 0x20000)
constexpr uintptr_t kVtQueued = 0x59A6E4C;      // dword: new tiles queued by the last update = min(missing, render slots)
constexpr uintptr_t kVtQueuedMost = 0x59A6E48;  // dword: the most ever queued (GRB.exe+6F34A0's high-water mark)
constexpr uintptr_t kVtStatsObject = 0x59A2850; // [ ]+0xC1 byte: queued == slots (at least a slot's worth of tiles missing)
constexpr uintptr_t kDynResScale = 0x52668E8;   // float c: the render-resolution factor in the VT's DDX / DDY ratio (TAA's c)
constexpr uintptr_t kVtTableReset = 0x5A4F6F1;  // byte: the light refresh (REFRESH TERRAIN TILES, below)
// TERRAIN TILE COUNTERS IN VULKAN (2026-12-30; the terrain port, research_terrain.md design C / D -- for the user's complaint of
// 2026-12-15, "terrain still is needing to be loaded via menu in/out", in GRB_vulkan.exe). That exe runs the same VT code (update
// vk+6B8950, copy pass vk+6C40B0: two virtual methods of one render node, run by the job system) and every key above maps there
// (vk_rva_table.h; the four VT globals confirmed 2026-12-30 by dumpbin: vk+6B8C11 and vk+6D8FA8..6D8FD5, twins of GRB.exe+6B73E1 and
// +6F3C6A..6F3C87; the stats object's +0xC1 at vk+6D8F6B through the getter vk+5BC970). But its readback can't starve: the backend map
// vk+4933F0 never waits and never fails -- it tests only the write bit and 0x40, never DO_NOT_WAIT (0x10) -- and for the ring returns
// VMA's persistent mapping (vk+2CFB30; the ring is made with MAPPED_BIT, vk+2C0C41). So "still drawing" and a frame's requests dropped
// (the DX11 starvation) can't happen there: a slot whose copy hasn't executed yet gives that slot's older requests, never none.
// Ported: the counters and their 5 s line (TerrainFrame, from hooks.cpp VulkanFrameBegin after the stamp, VR connected) and the
// refresh button's code path (OnPresent, from VulkanFrameBegin; its row stays hidden in Vulkan -- below). Not ported (nothing to rescue,
// and no Map call to wait in -- the read is a plain memory read inside a job): the Map hook's GPU readback waits and the TERRAIN READBACK
// HOLD with its one-session trace. HoldVtCopy is reachable only from culltrace.cpp's D3D11 copy detours, so in Vulkan HoldFrame /
// TraceFrame / HoldNote are skipped (settings::VulkanHost()) rather than log holds and traces that can't happen; their rows stay hidden.

// The VT's readback Maps (MapDetour, the immediate context's thread; taken every 5 s by TerrainFrame on the Present
// thread): [0] the 16-byte count buffers, [1] the list buffers. busyFirst = the first try came back "still drawing";
// busy = what the game got (the same outside AER, where the mod never waits). seen = the distinct buffers (the ring is 3:
// more says another system's STAGING buffer of the same size is counted too).
struct VtMaps
{
    std::atomic<unsigned> calls{0}, busyFirst{0}, busy{0};
    std::atomic<void*> seen[8] = {};
};
VtMaps g_vtMaps[2];

// 0 the VT's count buffer, 1 its list buffer, -1 neither: a STAGING buffer of the size (D3D calls only).
int VtBucket(ID3D11Resource* res)
{
    if (!res)
        return -1;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return -1;
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
    if (d.Usage != D3D11_USAGE_STAGING)
        return -1;
    if (d.ByteWidth == 16)
        return 0;
    if (d.ByteWidth == 131072 || d.ByteWidth == 524288)
        return 1;
    return -1;
}

void NoteVtMap(int bucket, ID3D11Resource* res, HRESULT first, HRESULT last)
{
    if (bucket < 0 || bucket > 1)
        return;
    VtMaps& m = g_vtMaps[bucket];
    m.calls.fetch_add(1, std::memory_order_relaxed);
    if (first == DXGI_ERROR_WAS_STILL_DRAWING)
        m.busyFirst.fetch_add(1, std::memory_order_relaxed);
    if (last == DXGI_ERROR_WAS_STILL_DRAWING)
        m.busy.fetch_add(1, std::memory_order_relaxed);
    void* const key = res;
    for (std::atomic<void*>& s : m.seen)
    {
        void* cur = s.load(std::memory_order_relaxed);
        if (cur == key)
            return;
        if (!cur)
        {
            void* expected = nullptr;
            if (s.compare_exchange_strong(expected, key) || expected == key)
                return;
        }
    }
}

// ---- TERRAIN READBACK HOLD (settings.h kTerrainReadbackHold; 2026-12-15, the terrain investigation, plan 2A + 2D, with its
// review's corrections T1-T7) ----
// Why: the VT update GRB.exe+6B7130 maps ring slot [VT+0xE8] (Map(READ, DO_NOT_WAIT): the count buffer +0x88[E8], then the
// list buffer +0xA0[E8] only if the count came back) -- the slot the copy pass GRB.exe+6C7D70 overwrites next (it copies the
// count, 4 bytes, and the list, entries x 128 bytes, into [E8] through the wrapper GRB.exe+7639C0, then E8 = (E8+1)%3).
// In stereo the copy pass and the update run per view (2 a frame: live 2026-12-15 "1.99 a frame, 100% still drawing; list
// readback 0/s"), so every slot is mapped 1-1.5 frames after its copy and is never finished: no requests, no new tiles.
// The hold: a copy into a count slot whose previous copy the game hasn't read yet is skipped (not passed to D3D) -- the slot
// keeps the older, finished data -- and so is the list copy right after it on the same thread, into the list buffer
// learned as that slot's pair. Each slot then goes copied / held / read ~2.5 frames old: ~1 good readback a frame instead
// of none. At most kMaxInRow holds in a row per slot. (T6) Two-view stereo only: AER has its own readback wait (MapDetour)
// and wasn't tested with holds. D3D calls only; nothing is written to the game.
// (T2) Learned, never guessed: the count slots are the 16-byte STAGING buffers the game maps for reading with DO_NOT_WAIT;
// a list buffer is the 128 K / 512 K STAGING buffer the game maps right after a count slot that came back (its pair); only
// copies into those are held, and a count copy only if it is the VT's shape (a 4-byte box at 0, culltrace 2026-12-11).
// (T1) A held copy is kept (its source AddRef'd, box, offsets, context). The full reset GRB.exe+6AC540 copies the cleared
// count into all 3 slots, then the update maps with flags 0x21 (blocking, no DO_NOT_WAIT): a blocking read of a slot whose
// copy was held first issues that copy on the immediate context (the read's own), so the game reads what it copied. Also,
// a count copy right after another count copy on the same thread and context (the reset's burst -- the copy pass always
// puts its list copy between) is never held, and releases the one before it (issued then, in its place in the order).
// (T7) Reusing a table entry for a new buffer clears it and bumps its generation (st) before the new buffer is published;
// the copy side changes st only by compare-exchange, so a decision made against the old buffer can't land on the new one.
constexpr int kRing = 8;                  // count slots tracked (the VT's ring is 3; a VT reconfiguration brings 3 new)
constexpr uint32_t kInRowMask = 0x0Fu;    // st: copies held in a row since the slot was last read
constexpr uint32_t kPending = 0x10u;      // st: a copy went into the slot and the game hasn't read it yet
constexpr unsigned kMaxInRow = 3;
constexpr unsigned long long kReuseMs = 2000; // an entry not mapped for this long may be given to a new buffer

struct VtSlot
{
    std::atomic<ID3D11Resource*> count{nullptr}; // the 16-byte count buffer
    std::atomic<ID3D11Resource*> list{nullptr};  // its list buffer (learned from the game's Maps), or null
    std::atomic<uint32_t> st{0};                 // generation << 8 | kPending | copies held in a row
    std::atomic<unsigned long long> lastMap{0};  // GetTickCount64 of the game's last read Map of count
    std::atomic<bool> hasHeld{false};            // g_held[slot] keeps a copy
};
VtSlot g_ring[kRing];
std::atomic<int> g_ringUsed{0}; // entries ever used (only grows; the copy side scans this many)
std::mutex g_learnMutex;

struct HeldCopy
{
    bool valid = false, whole = false, hasBox = false;
    uint32_t gen = 0;
    ID3D11Resource* dst = nullptr;
    ID3D11Resource* src = nullptr; // AddRef'd while kept
    const void* ctx = nullptr;     // the context it was made on (identity only)
    UINT dstSub = 0, x = 0, y = 0, z = 0, srcSub = 0;
    D3D11_BOX box{};
};
std::mutex g_heldMutex;            // g_held only; never held across a D3D call
HeldCopy g_held[kRing][2];         // [slot][0 count, 1 list]

std::atomic<bool> g_holdActive{false};          // TerrainFrame: hold on, two-view stereo this frame
std::atomic<unsigned long long> g_holdActiveAt{0};
std::atomic<int> g_lastCountSlot{-1};           // Map thread: the count slot the game's previous read Map got back

// The 5 s window (TerrainWindowLog, the note).
struct HoldCounters
{
    std::atomic<unsigned> heldCount{0}, heldList{0}, capped{0}, readAfterHold{0}, maxInRow{0}, reissued{0}, burst{0}, released{0},
        shape{0};
};
HoldCounters g_hc;
std::atomic<int> g_learnLines{0}, g_stateLines{0}, g_reissueLines{0}, g_firstHeld{0}, g_firstList{0}, g_noListLine{0}, g_shapeLine{0},
    g_burstLine{0}, g_fullLine{0};
bool Once(std::atomic<int>& n, int cap) { return n.fetch_add(1, std::memory_order_relaxed) < cap; }

// This thread's copies (HoldVtCopy): the list buffer to hold next (the count copy just before was held), and whether the
// previous copy was a count-ring copy (a burst: the full reset).
thread_local bool t_reissuing = false; // our own re-issue reaches the copy hook: passed through
thread_local ID3D11Resource* t_holdList = nullptr;
thread_local int t_holdListSlot = -1;
thread_local uint32_t t_holdListGen = 0;
thread_local int t_lastRingCopy = -1;
thread_local const void* t_lastRingCtx = nullptr;
thread_local bool t_lastRingHeld = false;

// ONE-SESSION TRACE (plan 2D; "Log frame timing" on, 1500 lines a session): 10 Presents 3 s after each of the first 2
// stereo starts, 1 s into the first flat window after stereo, and 1 s after each of the first 3 hold toggles. Per Present
// one line, per event (the game's Maps of VT-size STAGING buffers, every copy into one, from any context) one line; ring
// index = order of first sight. Settles copies per frame, Map / copy order per slot (the data's age), the copies'
// contexts and threads, and the count / list pairing.
std::atomic<int> g_traceLeft{0};       // Presents left in the running trace (0 = none)
std::atomic<unsigned> g_traceFrameNo{0};
std::atomic<unsigned> g_traceEvent{0};
std::atomic<int> g_traceLines{0};
std::atomic<void*> g_traceSeen[16] = {};
constexpr int kTraceCap = 1500;

bool Tracing() { return g_traceLeft.load(std::memory_order_relaxed) > 0; }
bool TraceLine()
{
    if (!settings::kLogFrameTiming)
        return false;
    const int n = g_traceLines.fetch_add(1, std::memory_order_relaxed);
    if (n == kTraceCap)
        BPVR_LOG("terrain trace: %d lines -- no more this session", kTraceCap);
    return n < kTraceCap;
}
int TraceIndex(void* res)
{
    for (int i = 0; i < 16; ++i)
    {
        void* cur = g_traceSeen[i].load(std::memory_order_relaxed);
        if (cur == res)
            return i;
        if (!cur)
        {
            void* expected = nullptr;
            if (g_traceSeen[i].compare_exchange_strong(expected, res) || expected == res)
                return i;
        }
    }
    return -1;
}
const char* CtxKind(ID3D11DeviceContext* c) { return c && c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "imm" : "def"; }
// kind: 0 count, 1 list, -1 = find out (GetType / GetDesc: only in trace frames).
void TraceCopy(const char* what, int kind, ID3D11DeviceContext* c, ID3D11Resource* dst, const D3D11_BOX* box, bool whole)
{
    if (kind < 0)
        kind = VtBucket(dst);
    if (kind < 0 || !TraceLine())
        return;
    BPVR_LOG("terrain trace f%u.%u %s %s #%d res %p ctx %p %s tid %lu box %u-%u%s", g_traceFrameNo.load(std::memory_order_relaxed),
             g_traceEvent.fetch_add(1, std::memory_order_relaxed), what, kind ? "list" : "count", TraceIndex(dst), static_cast<void*>(dst),
             static_cast<void*>(c), CtxKind(c), GetCurrentThreadId(), box ? box->left : 0u, box ? box->right : 0u, whole ? " (CopyResource)" : "");
}
void TraceReissue(int kind, ID3D11DeviceContext* c, ID3D11Resource* dst, const char* why)
{
    if (!TraceLine())
        return;
    BPVR_LOG("terrain trace f%u.%u REISSUE %s #%d res %p ctx %p %s tid %lu (%s)", g_traceFrameNo.load(std::memory_order_relaxed),
             g_traceEvent.fetch_add(1, std::memory_order_relaxed), kind ? "list" : "count", TraceIndex(dst), static_cast<void*>(dst),
             static_cast<void*>(c), CtxKind(c), GetCurrentThreadId(), why);
}
void TraceMap(int kind, ID3D11DeviceContext* c, ID3D11Resource* res, UINT flags, HRESULT hr)
{
    if (!TraceLine())
        return;
    BPVR_LOG("terrain trace f%u.%u MAP %s #%d res %p ctx %p tid %lu flags 0x%X -> %s", g_traceFrameNo.load(std::memory_order_relaxed),
             g_traceEvent.fetch_add(1, std::memory_order_relaxed), kind ? "list" : "count", TraceIndex(res), static_cast<void*>(res),
             static_cast<void*>(c), GetCurrentThreadId(), flags,
             hr == S_OK ? "ok" : hr == DXGI_ERROR_WAS_STILL_DRAWING ? "still drawing" : "failed");
}

// ---- the kept (held) copies ----
void StoreHeld(int slot, int kind, uint32_t gen, ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, UINT x, UINT y, UINT z,
               ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box, bool whole)
{
    HeldCopy h;
    h.valid = true;
    h.whole = whole;
    h.hasBox = box != nullptr;
    h.gen = gen;
    h.dst = dst;
    h.src = src;
    h.ctx = c;
    h.dstSub = dstSub;
    h.x = x;
    h.y = y;
    h.z = z;
    h.srcSub = srcSub;
    if (box)
        h.box = *box;
    // (batch 2 review M1: dst is AddRef'd too -- a held copy must never be re-issued into a buffer the game released)
    src->AddRef();
    dst->AddRef();
    ID3D11Resource* old = nullptr;
    ID3D11Resource* oldDst = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_heldMutex);
        old = g_held[slot][kind].src;
        oldDst = g_held[slot][kind].dst;
        g_held[slot][kind] = h;
        g_ring[slot].hasHeld.store(true, std::memory_order_release);
    }
    if (old)
        old->Release();
    if (oldDst)
        oldDst->Release();
}

// The references a taken-out held copy carries (src and dst, StoreHeld).
void ReleaseHeldRefs(const HeldCopy& h)
{
    if (h.src)
        h.src->Release();
    if (h.dst)
        h.dst->Release();
}

// The kept copy taken out (valid = false: none that matches). dst / ctx null = any.
HeldCopy TakeHeld(int slot, int kind, const ID3D11Resource* dst, uint32_t gen, const void* ctx)
{
    HeldCopy h;
    std::lock_guard<std::mutex> lock(g_heldMutex);
    HeldCopy& k = g_held[slot][kind];
    if (k.valid && (!dst || k.dst == dst) && k.gen == gen && (!ctx || k.ctx == ctx))
    {
        h = k;
        k = HeldCopy{};
    }
    g_ring[slot].hasHeld.store(g_held[slot][0].valid || g_held[slot][1].valid, std::memory_order_release);
    return h;
}

// Dropped (the slot was read, or a copy into it went through: the held one's data will never be wanted). kind -1 = both.
void DropHeld(int slot, int kind)
{
    if (!g_ring[slot].hasHeld.load(std::memory_order_acquire))
        return;
    HeldCopy rel[2] = {};
    {
        std::lock_guard<std::mutex> lock(g_heldMutex);
        for (int k = 0; k < 2; ++k)
            if (kind < 0 || kind == k)
            {
                rel[k] = g_held[slot][k];
                g_held[slot][k] = HeldCopy{};
            }
        g_ring[slot].hasHeld.store(g_held[slot][0].valid || g_held[slot][1].valid, std::memory_order_release);
    }
    for (const HeldCopy& r : rel)
        ReleaseHeldRefs(r);
}

// Issued now on c. Through the copy hook (culltrace.cpp), which passes it on (t_reissuing).
void IssueHeld(ID3D11DeviceContext* c, const HeldCopy& h)
{
    t_reissuing = true;
    if (h.whole)
        c->CopyResource(h.dst, h.src);
    else
        c->CopySubresourceRegion(h.dst, h.dstSub, h.x, h.y, h.z, h.src, h.srcSub, h.hasBox ? &h.box : nullptr);
    t_reissuing = false;
}

// st updates. The slot was read: not pending, none held in a row (returns how many it had).
unsigned SlotRead(VtSlot& sl)
{
    uint32_t s = sl.st.load(std::memory_order_acquire);
    while (!sl.st.compare_exchange_weak(s, s & ~0xFFu, std::memory_order_acq_rel, std::memory_order_acquire))
    {
    }
    return s & kInRowMask;
}
// A copy into the slot went through after all (a released hold): pending, none held in a row -- if still generation gen.
void SlotPassed(VtSlot& sl, uint32_t gen)
{
    uint32_t s = sl.st.load(std::memory_order_acquire);
    while ((s >> 8) == gen && !sl.st.compare_exchange_weak(s, (s & ~0xFFu) | kPending, std::memory_order_acq_rel, std::memory_order_acquire))
    {
    }
}

// ---- the Map side (MapDetour: the game's read Maps, the immediate context's thread) ----
// A 16-byte STAGING buffer the game reads with DO_NOT_WAIT: a count slot. Only the Map side adds entries.
int LearnCount(ID3D11Resource* res, unsigned long long now)
{
    std::lock_guard<std::mutex> lock(g_learnMutex);
    const int used = g_ringUsed.load(std::memory_order_acquire);
    for (int i = 0; i < used; ++i)
        if (g_ring[i].count.load(std::memory_order_acquire) == res)
            return i;
    int pick = used < kRing ? used : -1;
    if (pick < 0)
    {
        unsigned long long oldest = ~0ull;
        for (int i = 0; i < kRing; ++i)
        {
            const unsigned long long t = g_ring[i].lastMap.load(std::memory_order_relaxed);
            if (now - t > kReuseMs && t < oldest)
            {
                oldest = t;
                pick = i;
            }
        }
    }
    if (pick < 0)
    {
        if (Once(g_fullLine, 3))
            BPVR_LOG("terrain hold: the table is full (%d count buffers read within 2 s) -- %p not tracked (no holds for it)", kRing,
                     static_cast<void*>(res));
        return -1;
    }
    VtSlot& sl = g_ring[pick];
    const void* const old = sl.count.load(std::memory_order_acquire);
    // (T7) retire the entry first: a copy thread that matched the old buffer fails its compare-exchange on the new generation.
    sl.count.store(nullptr);
    sl.list.store(nullptr);
    sl.st.store((((sl.st.load() >> 8) + 1u) & 0xFFFFFFu) << 8);
    DropHeld(pick, -1);
    sl.lastMap.store(now, std::memory_order_relaxed);
    sl.count.store(res);
    if (pick == used)
        g_ringUsed.store(used + 1, std::memory_order_release);
    if (Once(g_learnLines, 20))
        BPVR_LOG("terrain hold: count ring buffer %p learned (table entry %d%s)", static_cast<void*>(res), pick,
                 old ? "; reused -- its old buffer wasn't read for 2 s" : "");
    return pick;
}

// (T2) The list buffer the game read right after count slot `slot` came back: that slot's pair.
void PairList(int slot, ID3D11Resource* res)
{
    const int used = g_ringUsed.load(std::memory_order_acquire);
    for (int j = 0; j < used; ++j)
        if (j != slot && g_ring[j].list.load(std::memory_order_acquire) == res)
            g_ring[j].list.store(nullptr); // (a stale pair)
    // (batch 2 review M1: a new pair drops the list copy held for the old one)
    if (g_ring[slot].list.load(std::memory_order_acquire) != res)
        DropHeld(slot, 1);
    g_ring[slot].list.store(res);
    if (Once(g_learnLines, 20))
        BPVR_LOG("terrain hold: list buffer %p learned (read right after count buffer %p came back: its pair)", static_cast<void*>(res),
                 static_cast<void*>(g_ring[slot].count.load()));
}

// (T1) A blocking read: the copy held back from this buffer is issued first, on c (the immediate context, the read's own).
void ReissueForRead(ID3D11DeviceContext* c, int slot, int kind, const ID3D11Resource* dst)
{
    VtSlot& sl = g_ring[slot];
    if (!sl.hasHeld.load(std::memory_order_acquire))
        return;
    const HeldCopy h = TakeHeld(slot, kind, dst, sl.st.load(std::memory_order_acquire) >> 8, nullptr);
    if (!h.valid)
        return;
    // (batch 2 review M1: a held list copy goes only into the slot's CURRENT list buffer -- one aimed at a buffer the game
    // has since replaced is dropped, never issued)
    if (kind == 1 && h.dst != sl.list.load(std::memory_order_acquire))
    {
        ReleaseHeldRefs(h);
        return;
    }
    IssueHeld(c, h);
    g_hc.reissued.fetch_add(1, std::memory_order_relaxed);
    if (Once(g_reissueLines, 10))
        BPVR_LOG("terrain hold: a held %s copy into %p issued on the immediate context before the game's blocking read (a full "
                 "reset?) -- it reads what it copied",
                 kind ? "list" : "count", static_cast<void*>(h.dst));
    if (Tracing())
        TraceReissue(kind, c, h.dst, "before a blocking read");
    ReleaseHeldRefs(h);
}

struct RingMap
{
    int slot = -1, listSlot = -1;
};

RingMap HoldBeforeMap(ID3D11DeviceContext* c, ID3D11Resource* res, UINT flags, int vt)
{
    RingMap m;
    const int used = g_ringUsed.load(std::memory_order_acquire);
    for (int i = 0; i < used && m.slot < 0 && m.listSlot < 0; ++i)
    {
        if (g_ring[i].count.load(std::memory_order_acquire) == res)
            m.slot = i;
        else if (g_ring[i].list.load(std::memory_order_acquire) == res)
            m.listSlot = i;
    }
    if (m.slot < 0 && m.listSlot < 0 && vt == 0)
        m.slot = LearnCount(res, GetTickCount64());
    if ((flags & D3D11_MAP_FLAG_DO_NOT_WAIT) || !c)
        return m;
    if (m.slot >= 0)
    {
        ReissueForRead(c, m.slot, 0, res);
        ReissueForRead(c, m.slot, 1, nullptr); // (its list copy too: the list read follows)
    }
    else if (m.listSlot >= 0)
        ReissueForRead(c, m.listSlot, 1, res);
    return m;
}

void HoldAfterMap(ID3D11DeviceContext* c, ID3D11Resource* res, UINT flags, HRESULT hr, const RingMap& m, int vt)
{
    const int lastCount = g_lastCountSlot.exchange(-1, std::memory_order_relaxed);
    if (m.slot >= 0)
    {
        VtSlot& sl = g_ring[m.slot];
        sl.lastMap.store(GetTickCount64(), std::memory_order_relaxed);
        if (hr == S_OK)
        {
            if (SlotRead(sl))
                g_hc.readAfterHold.fetch_add(1, std::memory_order_relaxed);
            DropHeld(m.slot, 0);
            g_lastCountSlot.store(m.slot, std::memory_order_relaxed);
        }
    }
    else if (m.listSlot >= 0 || vt == 1)
    {
        if (lastCount >= 0 && g_ring[lastCount].list.load(std::memory_order_acquire) != res)
            PairList(lastCount, res);
        if (hr == S_OK && m.listSlot >= 0)
            DropHeld(m.listSlot, 1);
    }
    if (Tracing())
    {
        const int kind = m.slot >= 0 ? 0 : m.listSlot >= 0 ? 1 : vt >= 0 ? vt : VtBucket(res);
        if (kind >= 0)
            TraceMap(kind, c, res, flags, hr);
    }
}

// ---- the copy side (HoldVtCopy: any context, any thread) ----
// The VT's count copy: 4 bytes from 0 into offset 0 of a 16-byte STAGING buffer (culltrace 2026-12-11: "[0, 4)").
bool CountCopyShape(ID3D11Resource* dst, UINT dstSub, UINT x, const D3D11_BOX* box, bool whole)
{
    return !whole && box && box->left == 0 && box->right == 4 && dstSub == 0 && x == 0 && VtBucket(dst) == 0;
}

// The reset's burst: the count copy this thread held just before is issued now on c, ahead of the current one.
void ReleaseHeldNow(int prev, ID3D11DeviceContext* c)
{
    VtSlot& sl = g_ring[prev];
    if (!sl.hasHeld.load(std::memory_order_acquire))
        return;
    const uint32_t gen = sl.st.load(std::memory_order_acquire) >> 8;
    const HeldCopy h = TakeHeld(prev, 0, nullptr, gen, c);
    if (!h.valid)
        return;
    if (sl.count.load(std::memory_order_acquire) == h.dst)
    {
        IssueHeld(c, h);
        SlotPassed(sl, gen);
        g_hc.released.fetch_add(1, std::memory_order_relaxed);
        if (Once(g_burstLine, 5))
            BPVR_LOG("terrain hold: count copies into 2 ring slots back to back (ctx %p %s, tid %lu: the full reset?) -- the held one "
                     "issued now, in its place; no holds in the burst",
                     static_cast<const void*>(c), CtxKind(c), GetCurrentThreadId());
        if (Tracing())
            TraceReissue(0, c, h.dst, "a reset burst");
    }
    ReleaseHeldRefs(h);
}

bool HoldListCopy(int slot, uint32_t gen, ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, UINT x, UINT y, UINT z,
                  ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box, bool whole)
{
    VtSlot& sl = g_ring[slot];
    if (!settings::kTerrainReadbackHold || (sl.st.load(std::memory_order_acquire) >> 8) != gen ||
        sl.list.load(std::memory_order_acquire) != dst || VtBucket(dst) != 1)
        return false;
    StoreHeld(slot, 1, gen, c, dst, dstSub, x, y, z, src, srcSub, box, whole);
    g_hc.heldList.fetch_add(1, std::memory_order_relaxed);
    if (Once(g_firstList, 1))
        BPVR_LOG("terrain hold: first held list copy (list buffer %p, the pair of count buffer %p; ctx %p %s, tid %lu)",
                 static_cast<void*>(dst), static_cast<void*>(sl.count.load()), static_cast<void*>(c), CtxKind(c), GetCurrentThreadId());
    if (Tracing())
        TraceCopy("HELD", 1, c, dst, box, whole);
    return true;
}

bool CountCopy(int slot, ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, UINT x, UINT y, UINT z, ID3D11Resource* src,
               UINT srcSub, const D3D11_BOX* box, bool whole, int burstPrev, bool prevHeld)
{
    VtSlot& sl = g_ring[slot];
    const bool burst = burstPrev >= 0;
    if (burst && prevHeld)
        ReleaseHeldNow(burstPrev, c);
    const bool on = settings::kTerrainReadbackHold && g_holdActive.load(std::memory_order_relaxed);
    bool hold = false, checked = false, shapeOk = false, swapped = false;
    uint32_t s0 = 0;
    for (int tries = 0; tries < 4 && !swapped; ++tries)
    {
        s0 = sl.st.load(std::memory_order_acquire);
        if (sl.count.load(std::memory_order_acquire) != dst)
            break; // (the entry was just given to another buffer)
        hold = on && src && (s0 & kPending) && (s0 & kInRowMask) < kMaxInRow && !burst;
        if (hold && !checked)
        {
            checked = true;
            shapeOk = CountCopyShape(dst, dstSub, x, box, whole); // (GetDesc: only on this path, ~40 a second)
        }
        hold = hold && shapeOk;
        const uint32_t s1 = hold ? s0 + 1 : ((s0 & ~0xFFu) | kPending);
        swapped = sl.st.compare_exchange_strong(s0, s1, std::memory_order_acq_rel, std::memory_order_acquire);
    }
    t_lastRingCopy = slot;
    t_lastRingCtx = c;
    t_lastRingHeld = false;
    if (!swapped || !hold)
    {
        if (swapped && on && (s0 & kPending))
        {
            if (burst)
                g_hc.burst.fetch_add(1, std::memory_order_relaxed);
            else if ((s0 & kInRowMask) >= kMaxInRow)
                g_hc.capped.fetch_add(1, std::memory_order_relaxed);
            else if (checked && !shapeOk)
            {
                g_hc.shape.fetch_add(1, std::memory_order_relaxed);
                if (Once(g_shapeLine, 3))
                    BPVR_LOG("terrain hold: a copy into count buffer %p NOT held -- not the VT's shape (box %u-%u, dst sub %u x %u%s; expected "
                             "4 bytes from 0 into 0)",
                             static_cast<void*>(dst), box ? box->left : 0u, box ? box->right : 0u, dstSub, x, whole ? ", CopyResource" : "");
            }
        }
        if (swapped)
            DropHeld(slot, -1); // (the slot gets this copy: what was held there won't be wanted)
        if (Tracing())
            TraceCopy("COPY", 0, c, dst, box, whole);
        return false;
    }
    StoreHeld(slot, 0, s0 >> 8, c, dst, dstSub, x, y, z, src, srcSub, box, whole);
    t_lastRingHeld = true;
    t_holdList = sl.list.load(std::memory_order_acquire);
    t_holdListSlot = slot;
    t_holdListGen = s0 >> 8;
    g_hc.heldCount.fetch_add(1, std::memory_order_relaxed);
    const unsigned inRow = (s0 & kInRowMask) + 1;
    unsigned most = g_hc.maxInRow.load(std::memory_order_relaxed);
    while (inRow > most && !g_hc.maxInRow.compare_exchange_weak(most, inRow, std::memory_order_relaxed))
    {
    }
    if (Once(g_firstHeld, 1))
        BPVR_LOG("terrain hold: first held copy (count buffer %p, ctx %p %s, tid %lu)", static_cast<void*>(dst), static_cast<void*>(c),
                 CtxKind(c), GetCurrentThreadId());
    if (!t_holdList && Once(g_noListLine, 3))
        BPVR_LOG("terrain hold: count copy into %p held, its list buffer not known yet (learned at the game's next list read: this "
                 "readback still fails)",
                 static_cast<void*>(dst));
    if (Tracing())
        TraceCopy("HELD", 0, c, dst, box, whole);
    return true;
}

// THE MOD'S OWN MAPS (2026-12-15, review: "the mod itself never maps for reading" stopped being true -- the NVG lens cut
// (every 8th frame and its snapshot), the NVG part learning and the reticle checksum read back with DO_NOT_WAIT, and in AER
// this hook turned those into spin-waits of up to kReadbackWaitMaxMs on the Present thread). A Map called from this DLL
// (its return address inside our image) is passed through untouched: only the game's reads wait. (__ImageBase: the
// linker's symbol for our own image, declared at file scope above.)
bool FromThisModule(const void* ret)
{
    static const uintptr_t lo = reinterpret_cast<uintptr_t>(&__ImageBase);
    static const uintptr_t hi =
        lo + reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const unsigned char*>(&__ImageBase) + __ImageBase.e_lfanew)->OptionalHeader.SizeOfImage;
    const uintptr_t r = reinterpret_cast<uintptr_t>(ret);
    return r >= lo && r < hi;
}

// The Map as before the hold (mine: called from this DLL -- THE MOD'S OWN MAPS).
HRESULT MapBody(ID3D11DeviceContext* c, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* out, bool read,
                bool mine, int vt)
{
    if (!settings::kWaitForGpuReadbacks || !(flags & D3D11_MAP_FLAG_DO_NOT_WAIT) || !read || mine)
    {
        const HRESULT hr = g_map(c, res, sub, type, flags, out);
        suntiles::AfterMap(res, type, hr, out); // the sun tile constants (WRITE_DISCARD; this hook is the only one on Map's code)
        NoteVtMap(vt, res, hr, hr);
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
        NoteVtMap(vt, res, hr, hr);
        return hr;
    }
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    HRESULT hr = g_map(c, res, sub, type, flags, out);
    const HRESULT first = hr; // (TERRAIN TILE COUNTERS: busy before the wait)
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
    NoteVtMap(vt, res, first, hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE MapDetour(ID3D11DeviceContext* c, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags,
                                    D3D11_MAPPED_SUBRESOURCE* out)
{
    // DLSS / DLAA (2026-12-18; dlss.cpp): a Map made inside the mod's DLSS / NGX work (dlss::InOwnWork; NGX's own maps return
    // into NGX's DLL, not ours, so FromThisModule can't tell them) goes straight to D3D: no wait, no hold, no upload watch (its
    // Unmap is passed by suntiles.cpp the same way).
    if (dlss::InOwnWork())
        return g_map(c, res, sub, type, flags, out);
    const bool read = type == D3D11_MAP_READ || type == D3D11_MAP_READ_WRITE;
    const bool mine = read && FromThisModule(_ReturnAddress()); // (here, in the detour itself: the caller's return address)
    // (TERRAIN TILE COUNTERS: only the do-not-wait read Maps are looked at -- a few hundred a second in all.)
    const int vt = read && (flags & D3D11_MAP_FLAG_DO_NOT_WAIT) ? VtBucket(res) : -1;
    if (!read || mine)
        return MapBody(c, res, sub, type, flags, out, read, mine, vt);
    // TERRAIN READBACK HOLD: the game's read Maps -- the count / list slots learned, a blocking read's held copy issued
    // first (T1), and after the Map, a slot read back is no longer pending.
    const RingMap ring = HoldBeforeMap(c, res, flags, vt);
    const HRESULT hr = MapBody(c, res, sub, type, flags, out, read, mine, vt);
    HoldAfterMap(c, res, flags, hr, ring, vt);
    return hr;
}

// REFRESH TERRAIN TILES (settings.h; dashboard Diagnostics button, 2026-12-14 evening). One data write: byte
// GRB.exe+5A4F6F1 = 1 -- the flag the game's own terrain code sets (GRB.exe+5B2060, +582AF3, +5B7012, +5B7B32, +5B80E5,
// +5B8102) and the VT update GRB.exe+6B7130 takes every frame (it clears it and calls GRB.exe+6DD110, which zeroes every
// atlas entry's LRU and flags: every visible terrain tile is asked for again). The GPU likely drops the old tiles at once
// (the whole entry arrays go up with the next tile, GRB.exe+6C7D70), so terrain goes coarse everywhere and refills as good
// readbacks come in (how many tiles a good frame renders is unknown -- review T4: the queue reaches 32): a diagnostic, not
// a fix -- useless while the readbacks starve (6C7D70 uploads the cleared entries only after a good readback). Written only on the
// analysed build (game::VerifyBuild, once), only inside GRB.exe's .arch section (its read/write globals -- never code or
// read-only data), only on a committed writable page, and only while the byte reads 0 or 1.
// (VULKAN HOST, 2026-12-30: the same path is host-correct -- HostAddr(kVtTableReset) = vk+62DBFC0, in GRB_vulkan.exe's .edata
// (section 3, Read Write, in its zero-initialised tail; InArchSection matches HostLayout().rwName); VerifyBuild checks kVerifyBuildVk;
// the game takes the byte at vk+6B8A6C..6B8A83 (clears it, calls vk+6CF170) and sets it itself at vk+5BE2A3 and 5 more sites, and at
// vk+6B899E; the log lines name HostName() + HostRva(). Its dashboard row stays HIDDEN in the Vulkan host all the same (settings.cpp
// Direct3D11OnlyRow): a press is a data write into GRB_vulkan.exe's image, and the hard rule -- never write into the game's image --
// needs the user's explicit OK for it first, whatever GRB.exe's .arch precedent. Not asked yet.)
unsigned long long g_refreshAt = 0; // (Present thread) GetTickCount64 of the write; 0 = none pending

bool InArchSection(uintptr_t rva)
{
    const uintptr_t base = game::Base();
    IMAGE_DOS_HEADER dos{};
    if (!game::Read(base, &dos) || dos.e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    IMAGE_NT_HEADERS64 nt{};
    if (!game::Read(base + static_cast<uintptr_t>(dos.e_lfanew), &nt) || nt.Signature != IMAGE_NT_SIGNATURE)
        return false;
    const uintptr_t sections = base + static_cast<uintptr_t>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                               nt.FileHeader.SizeOfOptionalHeader;
    for (unsigned i = 0; i < nt.FileHeader.NumberOfSections && i < 96; ++i)
    {
        IMAGE_SECTION_HEADER s{};
        if (!game::Read(sections + i * sizeof(IMAGE_SECTION_HEADER), &s))
            return false;
        if (rva >= s.VirtualAddress && rva < static_cast<uintptr_t>(s.VirtualAddress) + s.Misc.VirtualSize)
            return strncmp(reinterpret_cast<const char*>(s.Name), game::HostLayout().rwName, 8) == 0 && (s.Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
    }
    return false;
}

void RefreshTerrainTiles()
{
    static int buildOk = -1; // (checked once: the code doesn't change)
    if (buildOk < 0)
        buildOk = game::VerifyBuild() ? 1 : 0;
    const char* why = nullptr;
    // (VULKAN HOST, 2026-12-30: the running exe's RVA and name in the lines -- GRB.exe's text is as before)
    const uintptr_t rva = game::HostRva(kVtTableReset);
    const uintptr_t at = game::HostAddr(kVtTableReset);
    const bool vk = game::IsVulkanHost();
    unsigned char was = 0xFF;
    MEMORY_BASIC_INFORMATION mbi{};
    const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!buildOk)
        why = vk ? "not the analysed GRB_vulkan.exe build" : "not the analysed GRB.exe build";
    else if (!InArchSection(rva))
        why = vk ? "the address isn't in GRB_vulkan.exe's .edata globals" : "the address isn't in GRB.exe's .arch globals";
    else if (!VirtualQuery(reinterpret_cast<const void*>(at), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || !(mbi.Protect & writable) ||
             (mbi.Protect & PAGE_GUARD))
        why = "its page isn't writable";
    else if (!game::Read(at, &was) || was > 1)
        why = "the byte isn't a flag (0 / 1)";
    const unsigned char one = 1;
    if (!why && !game::Write(at, one))
        why = "the write failed";
    if (why)
    {
        BPVR_LOG("terrain tiles: refresh NOT requested -- %s (%s+%IX reads 0x%02X); nothing written", why, game::HostName(), rva, was);
        snprintf(settings::gTerrainRefreshNote, sizeof(settings::gTerrainRefreshNote), "not done: %s", why);
        return;
    }
    g_refreshAt = GetTickCount64();
    if (!g_refreshAt)
        g_refreshAt = 1;
    BPVR_LOG("terrain tiles: refresh requested (%s+%IX %u -> 1): the next VT update frees every atlas entry, every visible tile "
             "is asked for again (coarse for a moment, then refills)",
             game::HostName(), rva, was);
    snprintf(settings::gTerrainRefreshNote, sizeof(settings::gTerrainRefreshNote), "requested: coarse for a moment, then refills");
}

// The game takes the flag (back to 0) at its next VT update: logged once per press.
void RefreshWatch()
{
    if (!g_refreshAt)
        return;
    const unsigned long long ms = GetTickCount64() - g_refreshAt;
    unsigned char now = 1;
    if (game::Read(game::HostAddr(kVtTableReset), &now) && now == 0)
    {
        g_refreshAt = 0;
        BPVR_LOG("terrain tiles: the game took the refresh after %llu ms (every visible tile re-requested)", ms);
        snprintf(settings::gTerrainRefreshNote, sizeof(settings::gTerrainRefreshNote), "taken after %llu ms; coarse, then refills", ms);
        return;
    }
    if (ms > 5000)
    {
        g_refreshAt = 0;
        BPVR_LOG("terrain tiles: the refresh wasn't taken in 5 s (no VT update running -- not in the world?); left for the game");
        snprintf(settings::gTerrainRefreshNote, sizeof(settings::gTerrainRefreshNote), "not taken in 5 s (in the world?)");
    }
}

// TERRAIN TILE COUNTERS: the 5 s window (Present thread).
struct TerrainWindow
{
    unsigned long long start = 0, last = 0;
    int frames = 0, stereoFrames = 0, readFrames = 0;
    int twoViewFrames = 0, aerFrames = 0; // (TERRAIN READBACK HOLD: stereo frames by mode)
    int reqZero = 0, reqAtEntries = 0, budgetFull = 0;
    unsigned long long reqSum = 0, queuedSum = 0;
    unsigned reqMax = 0, queuedMax = 0, entries = 0, queuedMost = 0;
    float c = 0.0f, cMin = 0.0f, cMax = 0.0f;
} g_tw;
int g_flatWindowsLeft = 0, g_terrainLines = 0;

void TerrainWindowReset(unsigned long long now)
{
    g_tw = TerrainWindow{};
    g_tw.start = now;
    for (VtMaps& m : g_vtMaps)
    {
        m.calls.store(0, std::memory_order_relaxed);
        m.busyFirst.store(0, std::memory_order_relaxed);
        m.busy.store(0, std::memory_order_relaxed);
        for (std::atomic<void*>& s : m.seen)
            s.store(nullptr, std::memory_order_relaxed);
    }
    for (std::atomic<unsigned>* a : {&g_hc.heldCount, &g_hc.heldList, &g_hc.capped, &g_hc.readAfterHold, &g_hc.maxInRow, &g_hc.reissued,
                                     &g_hc.burst, &g_hc.released, &g_hc.shape})
        a->store(0, std::memory_order_relaxed);
}

double Pct(double part, double whole) { return whole > 0.0 ? 100.0 * part / whole : 0.0; }
double PerS(unsigned n, double secs) { return secs > 0.0 ? n / secs : 0.0; }

// TERRAIN READBACK HOLD: the dashboard note, every 5 s (the window's end) while VR is connected.
void HoldNote(unsigned long long now)
{
    const double secs = static_cast<double>(now - g_tw.start) / 1000.0;
    // "readbacks ok" = list reads that came back: the readbacks whose requests the game actually takes.
    const long long ok =
        static_cast<long long>(g_vtMaps[1].calls.load(std::memory_order_relaxed)) - static_cast<long long>(g_vtMaps[1].busy.load(std::memory_order_relaxed));
    const double okPerS = secs > 0.0 && ok > 0 ? static_cast<double>(ok) / secs : 0.0;
    char* const n = settings::gTerrainHoldNote;
    const size_t size = sizeof(settings::gTerrainHoldNote);
    const unsigned capped = g_hc.capped.load(std::memory_order_relaxed);
    if (!settings::kTerrainReadbackHold)
        snprintf(n, size, "off (the game's own); readbacks ok %.0f/s", okPerS);
    else if (g_tw.twoViewFrames > 0)
    {
        char cap[32] = "";
        if (capped)
            snprintf(cap, sizeof(cap), "; capped %u", capped);
        snprintf(n, size, "held %.0f/s (list %.0f/s); readbacks ok %.0f/s%s", PerS(g_hc.heldCount.load(std::memory_order_relaxed), secs),
                 PerS(g_hc.heldList.load(std::memory_order_relaxed), secs), okPerS, cap);
    }
    else if (g_tw.aerFrames > 0)
        snprintf(n, size, "AER: not used (its own wait); readbacks ok %.0f/s", okPerS);
    else
        snprintf(n, size, "flat: not needed; readbacks ok %.0f/s", okPerS);
}

void TerrainWindowLog(unsigned long long now)
{
    const double secs = static_cast<double>(now - g_tw.start) / 1000.0;
    unsigned calls[2], busyFirst[2], busy[2];
    int distinct[2];
    for (int b = 0; b < 2; ++b)
    {
        VtMaps& m = g_vtMaps[b];
        calls[b] = m.calls.load(std::memory_order_relaxed);
        busyFirst[b] = m.busyFirst.load(std::memory_order_relaxed);
        busy[b] = m.busy.load(std::memory_order_relaxed);
        distinct[b] = 0;
        for (std::atomic<void*>& s : m.seen)
            distinct[b] += s.load(std::memory_order_relaxed) != nullptr;
    }
    const bool stereo = g_tw.stereoFrames > 0;
    if (stereo)
        g_flatWindowsLeft = 3;
    else if (g_flatWindowsLeft > 0)
        --g_flatWindowsLeft;
    else
        return;
    // (review 2026-12-14 night: a periodic line at event level, every 5 s for every session -- now with "Log frame timing",
    // the other periodic stats line, so it can be turned off.)
    if (!settings::kLogFrameTiming || g_terrainLines >= 2000)
        return;
    if (++g_terrainLines == 2000)
    {
        BPVR_LOG("terrain tiles: 2000 lines -- no more this session");
        return;
    }
    char waitNote[2][48] = {"", ""};
    for (int b = 0; b < 2; ++b)
        if (busyFirst[b] != busy[b])
            snprintf(waitNote[b], sizeof(waitNote[b]), " (%.0f%% before the AER wait)", Pct(busyFirst[b], calls[b]));
    const double frames = static_cast<double>(g_tw.frames), readFrames = static_cast<double>(g_tw.readFrames);
    const int good = g_tw.readFrames - g_tw.reqZero;
    char counters[384];
    // (review T4: kVtQueued keeps the last update's value -- sampled each frame here, not a per-frame count.)
    if (g_tw.readFrames > 0)
        snprintf(counters, sizeof(counters),
                 "requests 0 on %.0f%% of frames, else avg %.0f / max %u of %u atlas entries (at them on %.0f%%); new tiles queued "
                 "(the last update's, sampled) avg %.1f (max %u, most ever %u), slots full on %.0f%%; c %.3f (%.3f-%.3f)",
                 Pct(g_tw.reqZero, readFrames), good > 0 ? static_cast<double>(g_tw.reqSum) / good : 0.0, g_tw.reqMax, g_tw.entries,
                 Pct(g_tw.reqAtEntries, readFrames), static_cast<double>(g_tw.queuedSum) / readFrames, g_tw.queuedMax, g_tw.queuedMost,
                 Pct(g_tw.budgetFull, readFrames), g_tw.c, g_tw.cMin, g_tw.cMax);
    else
        snprintf(counters, sizeof(counters), "the VT counters weren't readable");
    // TERRAIN TILE COUNTERS IN VULKAN (2026-12-30, above): the engine counters only. No Map counters (no Map hook there: they would read
    // 0/s -- "no readbacks"), no max frame latency (gFrameLatencyNow / Game are DXGI values), no hold block (D3D11 only). Instead, once
    // with the first line, what "requests 0" means there; and the stereo frames by mode -- Splitscreen Stereo still runs in this host
    // (untested: StereoMethodForHost maps only "Stereo" to AER), and its two views run the VT twice a frame: older requests, never none.
    if (settings::VulkanHost())
    {
        static bool explained = false; // (Present thread)
        if (!explained)
        {
            explained = true;
            BPVR_LOG("terrain tiles (Vulkan): the VT update vk+6B8950 reads its ring through vk+4933F0, which ignores DO_NOT_WAIT and "
                     "returns the ring's persistent mapping -- a read never fails; a slot whose copy hasn't run yet gives its older "
                     "requests. \"requests 0\" here = the GPU asked for nothing, an early return that kept the last 0, or the "
                     "pre-mapped path's sticky flag -- never a busy readback. No Map counters, frame latency or readback hold in this "
                     "host (Direct3D 11 only)");
        }
        char modes[48] = "";
        if (stereo)
            snprintf(modes, sizeof(modes), " [AER %d, two views %d]", g_tw.aerFrames, g_tw.twoViewFrames);
        BPVR_LOG("terrain tiles (Vulkan; %.1f s, %s %d of %d frames%s, %.1f fps): %s; VT reads can't fail here (vk+4933F0 ignores "
                 "DO_NOT_WAIT; persistently mapped)",
                 secs, stereo ? "stereo" : "flat, after stereo", g_tw.stereoFrames, g_tw.frames, modes, secs > 0.0 ? frames / secs : 0.0,
                 counters);
        return;
    }
    // TERRAIN READBACK HOLD: this window's holds.
    const char* const mode = !settings::kTerrainReadbackHold ? "off"
                             : g_tw.twoViewFrames > 0     ? (g_tw.aerFrames > 0 ? "on (two-view + AER frames)" : "on (two-view)")
                             : g_tw.aerFrames > 0         ? "idle in AER (its own wait instead)"
                                                          : "idle (flat)";
    char hold[400];
    snprintf(hold, sizeof(hold),
             "; hold %s: held count copies %.1f/s (list %.1f/s), max %u in a row, capped %u, read after a hold %.1f/s, re-issued before "
             "a blocking read %u, reset bursts %u (held copies released %u), not the VT's shape %u; %d count slots known",
             mode, PerS(g_hc.heldCount.load(std::memory_order_relaxed), secs), PerS(g_hc.heldList.load(std::memory_order_relaxed), secs),
             g_hc.maxInRow.load(std::memory_order_relaxed), g_hc.capped.load(std::memory_order_relaxed),
             PerS(g_hc.readAfterHold.load(std::memory_order_relaxed), secs), g_hc.reissued.load(std::memory_order_relaxed),
             g_hc.burst.load(std::memory_order_relaxed), g_hc.released.load(std::memory_order_relaxed), g_hc.shape.load(std::memory_order_relaxed),
             g_ringUsed.load(std::memory_order_relaxed));
    BPVR_LOG("terrain tiles (%.1f s, %s %d of %d frames, %.1f fps): count readback %.1f/s (%.2f a frame, %d buffers), %.0f%% still "
             "drawing%s; list readback %.1f/s (%d buffers), %.0f%% still drawing%s; %s; max frame latency %d (the game's %d)%s",
             secs, stereo ? "stereo" : "flat, after stereo", g_tw.stereoFrames, g_tw.frames, secs > 0.0 ? frames / secs : 0.0,
             secs > 0.0 ? calls[0] / secs : 0.0, frames > 0.0 ? calls[0] / frames : 0.0, distinct[0], Pct(busy[0], calls[0]), waitNote[0],
             secs > 0.0 ? calls[1] / secs : 0.0, distinct[1], Pct(busy[1], calls[1]), waitNote[1], counters,
             static_cast<int>(settings::gFrameLatencyNow), static_cast<int>(settings::gFrameLatencyGame), hold);
}

// TERRAIN READBACK HOLD, per frame (Present thread): AER or two-view (stereo.cpp's latest frame update; the setting if none).
bool AerFrame()
{
    float f[4];
    bool alternating = false;
    if (stereo::ViewFrustum(0, f, &alternating))
        return alternating;
    return settings::AerOn();
}

// The trace's schedule (Present thread).
struct TraceDue
{
    unsigned long long at = 0;
    const char* why = nullptr;
};
TraceDue g_traceDue[6];
void TraceSchedule(unsigned long long at, const char* why)
{
    for (TraceDue& d : g_traceDue)
        if (!d.at)
        {
            d.at = at;
            d.why = why;
            return;
        }
}
void TracePresent(bool stereo, bool aer, bool setting)
{
    const unsigned f = g_traceFrameNo.fetch_add(1, std::memory_order_relaxed) + 1;
    g_traceEvent.store(0, std::memory_order_relaxed);
    if (TraceLine())
        BPVR_LOG("terrain trace f%u PRESENT stereo %d aer %d hold %s latency %d (the game's %d); %d count slots known", f, stereo ? 1 : 0,
                 aer ? 1 : 0, !setting ? "off" : g_holdActive.load(std::memory_order_relaxed) ? "active" : "idle",
                 static_cast<int>(settings::gFrameLatencyNow), static_cast<int>(settings::gFrameLatencyGame), g_ringUsed.load(std::memory_order_relaxed));
}
void TraceFrame(bool stereo, bool aer, bool setting, unsigned long long now)
{
    static bool init = false, prevStereo = false, prevSetting = false, flatDone = false;
    static int starts = 0, toggles = 0;
    if (!init)
    {
        init = true;
        prevSetting = setting;
    }
    if (stereo && !prevStereo && ++starts <= 2)
        TraceSchedule(now + 3000, starts == 1 ? "3 s after the first stereo start" : "3 s after the second stereo start");
    if (!stereo && prevStereo && !flatDone)
    {
        flatDone = true;
        TraceSchedule(now + 1000, "1 s into the first flat window after stereo");
    }
    if (setting != prevSetting && ++toggles <= 3)
        TraceSchedule(now + 1000, setting ? "1 s after the hold was turned on" : "1 s after the hold was turned off");
    prevStereo = stereo;
    prevSetting = setting;
    int left = g_traceLeft.load(std::memory_order_relaxed);
    if (left > 0)
    {
        if (--left == 0)
        {
            g_traceLeft.store(0, std::memory_order_relaxed);
            if (TraceLine())
                BPVR_LOG("terrain trace: end");
            return;
        }
        g_traceLeft.store(left, std::memory_order_relaxed);
        TracePresent(stereo, aer, setting);
        return;
    }
    if (!settings::kLogFrameTiming || g_traceLines.load(std::memory_order_relaxed) >= kTraceCap)
        return;
    TraceDue* due = nullptr;
    for (TraceDue& d : g_traceDue)
        if (d.at && d.at <= now && (!due || d.at < due->at))
            due = &d;
    if (!due)
        return;
    const char* const why = due->why;
    due->at = 0;
    if (TraceLine())
        BPVR_LOG("terrain trace: start (%s) -- 10 Presents; the game's Maps of the VT's STAGING buffers (count 16 B, list 128 / 512 KB) "
                 "and every copy into one, any context; \"fN PRESENT\" opens frame N's events, #i = order of first sight",
                 why);
    g_traceLeft.store(10, std::memory_order_relaxed);
    TracePresent(stereo, aer, setting);
}

void HoldFrame(bool stereo, bool aer, unsigned long long now)
{
    const bool setting = settings::kTerrainReadbackHold;
    const bool active = setting && stereo && !aer; // (T6: two-view only)
    if (active != g_holdActive.load(std::memory_order_relaxed) && Once(g_stateLines, 40))
        BPVR_LOG("terrain hold: %s (%s)", active ? "active" : "idle",
                 active     ? "two-view stereo"
                 : !setting ? "the setting is off"
                 : !stereo  ? "flat frames"
                            : "alternating eye: its own readback wait instead");
    g_holdActive.store(active, std::memory_order_relaxed);
    g_holdActiveAt.store(now, std::memory_order_relaxed);
    TraceFrame(stereo, aer, setting, now);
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
    // (TERRAIN TILE COUNTERS IN VULKAN, 2026-12-30: also run by hooks.cpp VulkanFrameBegin, every frame, VR or not -- the button and its
    // watch; the hold stays idle there and the 60 s line never fires: g_waited stays 0 without the Map hook. The button's row is hidden
    // in the Vulkan host, so no press reaches RefreshTerrainTiles there until the user OKs its byte write.)
    if (settings::ConsumeTerrainRefreshButton())
        RefreshTerrainTiles(); // (REFRESH TERRAIN TILES)
    RefreshWatch();
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    // TERRAIN READBACK HOLD: idle once no frame came through TerrainFrame for 250 ms (VR disconnected: it isn't called).
    if (g_holdActive.load(std::memory_order_relaxed) && now - g_holdActiveAt.load(std::memory_order_relaxed) > 250)
    {
        g_holdActive.store(false, std::memory_order_relaxed);
        if (Once(g_stateLines, 40))
            BPVR_LOG("terrain hold: idle (no stereo frame for 250 ms: VR disconnected?)");
    }
    if (now < next)
        return;
    if (next && g_waited)
        BPVR_DETAIL("GPU readbacks in 60 s (AER): %llu made to wait, %llu of them for real, %llu gave up at the limit, %.1f ms waited in all", g_waited, g_wereBusy, g_gaveUp,
                    g_waitedMs);
    next = now + 60000;
    g_waited = g_wereBusy = g_gaveUp = 0;
    g_waitedMs = 0.0;
}

void TerrainFrame(bool stereo)
{
    const unsigned long long now = GetTickCount64();
    const bool aer = stereo && AerFrame();
    // (TERRAIN TILE COUNTERS IN VULKAN, 2026-12-30: no hold and no trace there -- in Splitscreen Stereo HoldFrame would log "terrain
    // hold: active (two-view stereo)" though nothing can hold, and the trace would run 10 Presents without a Map or copy event)
    if (!settings::VulkanHost())
        HoldFrame(stereo, aer, now); // (TERRAIN READBACK HOLD: on in two-view stereo only; the one-session trace)
    // (A gap -- VR disconnected, a load hitch: the Maps counted meanwhile aren't this window's.)
    if (!g_tw.start || now - g_tw.last > 1000)
        TerrainWindowReset(now);
    g_tw.last = now;
    ++g_tw.frames;
    g_tw.stereoFrames += stereo;
    g_tw.twoViewFrames += stereo && !aer;
    g_tw.aerFrames += aer;
    // Sampled at this Present: an update the game runs more than once a frame (per eye) shows only its last.
    const uintptr_t b = game::Base();
    unsigned req = 0, entries = 0, queued = 0, most = 0;
    uintptr_t stats = 0;
    unsigned char full = 0;
    float c = 0.0f;
    if (game::Read(game::HostAddr(kVtRequests), &req) && game::Read(game::HostAddr(kVtEntries), &entries) && game::Read(game::HostAddr(kVtQueued), &queued) &&
        game::Read(game::HostAddr(kVtQueuedMost), &most) && game::Read(game::HostAddr(kDynResScale), &c))
    {
        if (!g_tw.readFrames)
            g_tw.cMin = g_tw.cMax = c;
        ++g_tw.readFrames;
        g_tw.entries = entries;
        g_tw.queuedMost = most;
        if (req == 0)
            ++g_tw.reqZero;
        else
            g_tw.reqSum += req;
        g_tw.reqAtEntries += entries > 0 && req >= entries;
        g_tw.reqMax = req > g_tw.reqMax ? req : g_tw.reqMax;
        g_tw.queuedSum += queued;
        g_tw.queuedMax = queued > g_tw.queuedMax ? queued : g_tw.queuedMax;
        g_tw.budgetFull += game::Read(game::HostAddr(kVtStatsObject), &stats) && stats && game::Read(stats + 0xC1, &full) && full != 0;
        g_tw.c = c;
        g_tw.cMin = std::fmin(g_tw.cMin, c);
        g_tw.cMax = std::fmax(g_tw.cMax, c);
    }
    if (now - g_tw.start < 5000)
        return;
    if (!settings::VulkanHost()) // (VULKAN HOST, 2026-12-30: the hold's row is hidden there -- its note has no reader)
        HoldNote(now); // (the dashboard note: every 5 s, logged or not)
    TerrainWindowLog(now);
    TerrainWindowReset(now);
}

bool HoldVtCopy(ID3D11DeviceContext* c, ID3D11Resource* dst, unsigned dstSub, unsigned x, unsigned y, unsigned z, ID3D11Resource* src,
                unsigned srcSub, const D3D11_BOX* box, bool whole)
{
    if (t_reissuing || !dst || !c)
        return false;
    const int used = g_ringUsed.load(std::memory_order_acquire);
    const bool tracing = Tracing();
    if (!used && !tracing)
        return false; // (no count slot learned yet: nothing to hold)
    // This thread's previous copy: a held count copy (then this one may be its list copy), or a count-ring copy (then
    // this one, if a count-ring copy too on the same context, is the full reset's burst).
    ID3D11Resource* const holdList = t_holdList;
    const int holdListSlot = t_holdListSlot;
    const uint32_t holdListGen = t_holdListGen;
    const int prevRing = t_lastRingCopy;
    const void* const prevCtx = t_lastRingCtx;
    const bool prevHeld = t_lastRingHeld;
    t_holdList = nullptr;
    t_lastRingCopy = -1;
    t_lastRingHeld = false;
    if (holdList && dst == holdList && src && holdListSlot >= 0 && holdListSlot < kRing &&
        HoldListCopy(holdListSlot, holdListGen, c, dst, dstSub, x, y, z, src, srcSub, box, whole))
        return true;
    for (int i = 0; i < used && i < kRing; ++i)
        if (g_ring[i].count.load(std::memory_order_relaxed) == dst)
            return CountCopy(i, c, dst, dstSub, x, y, z, src, srcSub, box, whole, prevRing >= 0 && prevCtx == c ? prevRing : -1, prevHeld);
    if (tracing)
        TraceCopy("COPY", -1, c, dst, box, whole); // (VT-size STAGING destinations only: GetDesc in trace frames)
    return false;
}

} // namespace bpvr::readback
