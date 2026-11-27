#include "drawwalk.h"

#include "log.h"
#include "settings.h"
#include "stereo.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <unordered_map>
#include <mutex>
#include <vector>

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
// code. OMSetRenderTargets(AndUnorderedAccessViews) are hooked too, only to note each recording's targets.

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

// QPC ticks; the start of the immediate context's frame = the previous Present.
double g_qpcPerMs = 0.0;
long long g_frameStart = 0;
long long Now()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}
float MsSinceFrameStart(long long t)
{
    return g_qpcPerMs > 0.0 && g_frameStart ? static_cast<float>(static_cast<double>(t - g_frameStart) / g_qpcPerMs) : 0.0f;
}

// The first render targets a recording set (which pass a list is): RT count, RT 0 and depth size and format.
struct Targets
{
    unsigned char rtvs = 0xFF; // 0xFF: none set
    unsigned char rtFormat = 0, dsFormat = 0;
    unsigned char sets = 0;    // OMSetRenderTargets calls in the recording (to 255)
    unsigned short rtW = 0, rtH = 0, dsW = 0, dsH = 0;
};

// ---- Deferred contexts (each used by one worker at a time) ----
constexpr int kMaxContexts = 64;
struct Deferred
{
    std::atomic<ID3D11DeviceContext*> ctx{nullptr};
    unsigned draws = 0; // in the recording under way
    unsigned types[kTypeCount] = {};
    std::vector<uint32_t> keys; // its indirect draws' batch keys (BatchKey)
    bool recording = false;     // a call seen since the last FinishCommandList
    long long t0 = 0;           // QPC of that first call
    Targets targets;
    std::atomic<unsigned> finished{0}, finishedLastFrame{0};
};
Deferred g_def[kMaxContexts];
std::atomic<long long> g_deferredDraws{0};

void TouchRecording(Deferred& d)
{
    if (!d.recording)
    {
        d.recording = true;
        d.t0 = Now();
    }
}

struct ListInfo
{
    ID3D11CommandList* list = nullptr;
    int ctx = -1;
    unsigned draws = 0;
    unsigned types[kTypeCount] = {};
    long long t0 = 0, t1 = 0; // QPC: recording's first call, FinishCommandList
    Targets targets;
    unsigned slotMin = 0, slotMax = 0; // its indirect draws' slots (none: min > max)
    unsigned bufferMask = 0;           // args buffers they used (bit = BatchKey buffer)
};
ListInfo g_lists[512];
std::vector<uint32_t> g_listKeys[512]; // g_lists[i]'s batch keys
int g_listNext = 0;
std::mutex g_listMutex;
ListInfo g_selectedList; // unit N's list this frame (immediate thread)

// ---- FRAME STATS (2026-11-26, AER pop-in): what each frame actually executed ----
// The TV mirror shows the pop-in, so the meshes are missing from the rendered frames. Each frame's draws are counted
// as executed on the immediate context: its replays' recorded draws plus its own (dispatches apart). Every 10 s the log
// gives their spread and the ONE-FRAME DIPS: frames below both same-eye neighbours (N-2 and N+2; in AER N+-1 is the
// other eye) by 3% or more. Dips mean whole batches went missing on the CPU side; none during the pop-in means the
// draws were all there and the GPU drew nothing for them (instance counts from GPU culling, instance data).
// Live 2026-11-26 (AER, AO very high, 100%): uncapped ~120 fps 24-45 dips per 10 s (3-7%), capped 70 none. The game's
// Present never waited (0.1 ms median uncapped), so Present time was dropped as the GPU measure: an event query at each
// frame's end says how many frames the GPU is still behind when the CPU closes one.
// DIP FORENSICS: each frame keeps its indirect draws' BATCH KEYS (args buffer, slot = the slot walker's B) and its
// replays' draw counts in order; for the first dips of each 10 s the log names the batches both same-eye neighbours
// drew and the dip frame didn't (as slot ranges), the replays that came up short, the eye and the GPU's lag.
// Live 2026-11-26 21:12-21:15: the missing batches are the TAIL of a replay. Its slots run 0..count-1 in order and
// the dip frame's copy stops early (#16 drew slots 0-958 against 0-1335 / 0-1597 either side); other replays (#43 /
// #44, ~140 non-indirect draws) come up empty. Rare at the 70 cap (0-6 dips per 10 s), 43-67 uncapped, both eyes.
// So each recording also keeps its first render targets (OMSetRenderTargets on the deferred contexts: which pass) and
// when it ran (first call, FinishCommandList; ms from the frame's start = the previous Present). The short replays
// in a DIP line show both against the neighbours', and every 2 minutes a LIST MAP gives one line per replay.
unsigned g_frameDraws = 0, g_frameDispatches = 0, g_frameLists = 0, g_frameListsUnseen = 0;
struct FrameRecord
{
    unsigned draws, dispatches, lists;
    float intervalMs; // CPU time since the previous Present
    int gpuBehind;    // frames the GPU was still behind when this one closed (-1 unknown)
};
constexpr int kMaxFrames = 4096;
FrameRecord g_frames[kMaxFrames];
int g_frameCount = 0;

constexpr int kMaxListsPerFrame = 160;
// A replay as the frame executed it; times in ms from the frame's start (the previous Present).
struct ListDetail
{
    unsigned draws;     // dispatches apart
    unsigned indirect;  // indirect draws
    int ctx;            // recording context, -1 recording not seen
    float t0, t1, exec; // recording's first call, its FinishCommandList, the replay
    Targets targets;
    unsigned slotMin, slotMax, bufferMask;
};
struct FrameDetail
{
    std::vector<uint32_t> keys; // batch keys executed (sorted only when a dip needs them)
    bool sorted = false;
    unsigned draws = 0;
    int lists = 0;
    ListDetail list[kMaxListsPerFrame] = {}; // the replays in execution order
    float intervalMs = 0.0f;
    int gpuBehind = -1;
    int eye = -1; // 0 left, 1 right, -1 both / unknown (hooks.cpp, from the frame's stamp)
    // READBACKS: the game's Map(READ) on the immediate context (busy = DXGI_ERROR_WAS_STILL_DRAWING) and its query
    // GetData calls (not ready = S_FALSE), this frame.
    unsigned mapsRead = 0, mapsBusy = 0, queries = 0, queriesNotReady = 0;
    float mapWaitMs = 0.0f; // time spent inside those Maps (a blocking one waits for the GPU)
    // The do-not-wait readbacks (the first 8 resources the game maps with DO_NOT_WAIT, bit = order seen): mapped this
    // frame, and came back busy.
    unsigned char dnwMapped = 0, dnwBusy = 0;
    // CAMERA (stereo::CameraForStats): valid, game camera's distance from the head, its vertical FOV, the view's turn.
    bool camValid = false;
    float camDistance = 0.0f, camFovDeg = 0.0f, turnDeg = 0.0f;
};
constexpr int kRing = 8;
FrameDetail g_ring[kRing];
unsigned long long g_closed = 0; // frames closed so far (immediate thread)
std::vector<uint32_t> g_curKeys; // the frame under way (immediate thread)
ListDetail g_curList[kMaxListsPerFrame];
int g_curLists = 0;
// This 10 s window's dips (each judged when the frame after next closes).
int g_winDips = 0, g_winBigDips = 0, g_winDetailed = 0;
float g_winWorst = 1.0f;
int g_winDipEye[3] = {};    // left, right, unknown
int g_winDipBehind[4] = {}; // GPU 0, 1, 2+ frames behind at the dip frame, unknown
unsigned long long g_lastDipSerial = 0;
std::vector<unsigned> g_winDipGaps; // frames between consecutive dips
int g_winSmallDips = 0;             // one-frame dips of 1% or more (the 3% count misses a few rocks)
// Do-not-wait readbacks against dips: frames judged / dips whose own frame (N) or the frame before (N-1) had one
// come back busy.
int g_winBusyFrames = 0, g_winBusyDips = 0, g_winPrevBusyFrames = 0, g_winPrevBusyDips = 0;
// Bins: the game camera's FOV (aiming < 40 deg, hip, stereo off; live 2026-11-26: 50 hip, 26.4 aiming; its distance
// from the head was always 0, so that bin went) and turn per frame (< 0.05 deg, < 0.3, < 1, >= 1, unknown): frames
// judged and dips in each.
int g_winFovFrames[3] = {}, g_winFovDips[3] = {}, g_winTurnFrames[5] = {}, g_winTurnDips[5] = {};
int FovBin(const FrameDetail& f)
{
    return !f.camValid ? 2 : f.camFovDeg < 40.0f ? 0 : 1;
}
int TurnBin(const FrameDetail& f)
{
    return !f.camValid ? 4 : f.turnDeg < 0.05f ? 0 : f.turnDeg < 0.3f ? 1 : f.turnDeg < 1.0f ? 2 : 3;
}

// ---- READBACKS (2026-11-26): what the CPU reads back from the GPU, and whether it was ready ----
// Live 2026-11-26 21:50: 15 Map(READ) a frame, 2-3 ms waited in them on most frames (blocking readbacks: where the
// game waits for the GPU, not Present). It also maps a ring of three 50000-byte buffers (plus 16-byte and 512 KB
// ones) DO_NOT_WAIT, ~75 a second each, and ~20-25% of the 50000-byte ones came back busy, on alternate frames (one
// eye's frames in AER). Head motion was ruled out (dips ~3-5% of frames at every turn rate).
// THE AER POP-IN FIX (kWaitForGpuReadbacks, default on): drop DO_NOT_WAIT so the game always gets the result. Live
// 2026-11-26 22:05: busy 380-680 of ~1130 frames -> 0; dips >= 3% 26-42 per 10 s -> 0, >= 1% 160-212 -> 4-12;
// frame time 8.7 -> 8.5 ms (~100 ms waited per 10 s); the user saw no pop-in and no fps change. So when a result
// wasn't ready, the game's culling fell back to an older one (in AER, likely the other eye's) and dropped objects.
// (The first ~10 s after switching it on still had dips: the dashboard was open then, or the culling state settled.)
unsigned g_frameMapsRead = 0, g_frameMapsBusy = 0, g_frameQueries = 0, g_frameQueriesNotReady = 0;
float g_frameMapWaitMs = 0.0f;
unsigned char g_frameDnwMapped = 0, g_frameDnwBusy = 0;
unsigned g_winForced = 0;       // do-not-wait maps made to wait (kWaitForGpuReadbacks), this 10 s
float g_winForcedWaitMs = 0.0f; // and the time they waited
bool g_ourGetData = false; // GpuProgress's own queries
struct ReadbackStat
{
    ID3D11Resource* res;
    unsigned maps, busy, doNotWait;
    float waitMs;
    int dnwIndex; // bit in dnwMapped / dnwBusy, -1 none yet
    char desc[64];
};
constexpr int kMaxReadbacks = 48;
ReadbackStat g_readbacks[kMaxReadbacks];
int g_readbackCount = 0, g_dnwCount = 0;
struct QueryStat
{
    unsigned calls, notReady;
};
constexpr int kQueryKinds = 17; // D3D11_QUERY 0-15, 16 = not a query (counter)
QueryStat g_queryStats[kQueryKinds];

// GPU progress: an event query at each frame's end (immediate context, Present thread).
constexpr int kQueries = 16;
ID3D11Query* g_query[kQueries] = {};
unsigned long long g_querySerial[kQueries] = {};
bool g_queryPending[kQueries] = {};
long long g_gpuDone = -1; // newest frame whose end the GPU has passed

// An indirect draw's batch: args buffer (0-6 in the order first seen, 7 = any other) << 21, DrawInstancedIndirect
// << 20, slot (args offset / argument size: the slot walker's B).
std::atomic<ID3D11Buffer*> g_argBuffers[7];
uint32_t BatchKey(int type, unsigned offset, void* buffer)
{
    ID3D11Buffer* const buf = static_cast<ID3D11Buffer*>(buffer);
    uint32_t b = 7;
    for (uint32_t i = 0; i < 7; ++i)
    {
        ID3D11Buffer* seen = g_argBuffers[i].load(std::memory_order_relaxed);
        if (!seen && g_argBuffers[i].compare_exchange_strong(seen, buf))
            seen = buf;
        if (seen == buf)
        {
            b = i;
            break;
        }
    }
    const unsigned slot = offset / (type == kDrawIndexedInstancedIndirect ? 20u : 16u);
    return (b << 21) | (type == kDrawInstancedIndirect ? 1u << 20 : 0u) | (slot < 0xFFFFFu ? slot : 0xFFFFFu);
}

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

// The recording of a replayed list; keys: its batch keys appended there.
bool FindList(ID3D11CommandList* list, ListInfo* out, std::vector<uint32_t>* keys = nullptr)
{
    std::lock_guard<std::mutex> lock(g_listMutex);
    for (int i = 0; i < 512; ++i)
    {
        const int at = (g_listNext - 1 - i + 1024) % 512; // newest first
        const ListInfo& l = g_lists[at];
        if (l.list == list)
        {
            *out = l;
            if (keys)
                keys->insert(keys->end(), g_listKeys[at].begin(), g_listKeys[at].end());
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

void CountDeferred(ID3D11DeviceContext* ctx, int type, bool indirect, unsigned a, void* p)
{
    const int i = DeferredIndex(ctx);
    g_deferredDraws.fetch_add(1, std::memory_order_relaxed);
    if (i < 0)
        return;
    TouchRecording(g_def[i]);
    ++g_def[i].draws;
    ++g_def[i].types[type];
    if (indirect)
        g_def[i].keys.push_back(BatchKey(type, a, p));
}

// A view's texture size and the view's format.
void ViewSize(ID3D11View* view, DXGI_FORMAT format, unsigned short* w, unsigned short* h, unsigned char* fmt)
{
    *fmt = static_cast<unsigned char>(format);
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    if (!res)
        return;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
    {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        *w = static_cast<unsigned short>(d.Width);
        *h = static_cast<unsigned short>(d.Height);
        tex->Release();
    }
    res->Release();
}

// Deferred contexts: the recording's first render targets (which pass the list is).
void NoteTargets(ID3D11DeviceContext* ctx, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
{
    if (ctx == g_immediate.load(std::memory_order_relaxed))
        return;
    const int i = DeferredIndex(ctx);
    if (i < 0)
        return;
    Deferred& d = g_def[i];
    TouchRecording(d);
    if (d.targets.sets < 255)
        ++d.targets.sets;
    if (d.targets.rtvs != 0xFF || (!count && !dsv))
        return;
    d.targets.rtvs = static_cast<unsigned char>(count > 8 ? 8 : count);
    if (count && rtvs && rtvs[0])
    {
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rtvs[0]->GetDesc(&rd);
        ViewSize(rtvs[0], rd.Format, &d.targets.rtW, &d.targets.rtH, &d.targets.rtFormat);
    }
    if (dsv)
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
        dsv->GetDesc(&dd);
        ViewSize(dsv, dd.Format, &d.targets.dsW, &d.targets.dsH, &d.targets.dsFormat);
    }
}

// "3x1920x2160 f10 + depth 1920x2160 f40", for the log.
void DescribeTargets(const Targets& t, char* out, size_t size)
{
    if (t.rtvs == 0xFF)
    {
        snprintf(out, size, "no targets set");
        return;
    }
    size_t n = 0;
    out[0] = 0;
    if (t.rtvs)
        n += snprintf(out, size, "%ux%ux%u f%u", t.rtvs, t.rtW, t.rtH, t.rtFormat);
    if (t.dsW || t.dsFormat)
        snprintf(out + n, size - n, "%sdepth %ux%u f%u", n ? " + " : "", t.dsW, t.dsH, t.dsFormat);
    else if (!n)
        snprintf(out, size, "none");
}

// Numbers the unit (immediate) or counts the recorded draw (deferred); true when it must be skipped.
bool Hide(ID3D11DeviceContext* ctx, int type, unsigned a, unsigned b, unsigned c, void* p)
{
    const bool slotHide = HideSlot(type, a, p); // indirect draws: a = args offset, p = args buffer
    const bool indirect = type == kDrawIndexedInstancedIndirect || type == kDrawInstancedIndirect;
    if (ctx != g_immediate.load(std::memory_order_relaxed))
    {
        CountDeferred(ctx, type, indirect, a, p);
        return slotHide;
    }
    const unsigned unit = g_unit++;
    ++g_typeCount[type];
    if (type == kExecuteCommandList)
    {
        ++g_frameLists;
        ListInfo l;
        const bool seen = FindList(static_cast<ID3D11CommandList*>(p), &l, &g_curKeys);
        unsigned listDraws = 0;
        if (seen)
        {
            const unsigned dispatches = l.types[kDispatch] + l.types[kDispatchIndirect];
            g_frameDispatches += dispatches;
            g_frameDraws += l.draws - dispatches;
            listDraws = l.draws - dispatches;
        }
        else
            ++g_frameListsUnseen;
        if (g_curLists < kMaxListsPerFrame)
        {
            ListDetail& ld = g_curList[g_curLists++];
            ld.draws = listDraws;
            ld.indirect = l.types[kDrawIndexedInstancedIndirect] + l.types[kDrawInstancedIndirect];
            ld.ctx = l.ctx;
            ld.t0 = seen ? MsSinceFrameStart(l.t0) : 0.0f;
            ld.t1 = seen ? MsSinceFrameStart(l.t1) : 0.0f;
            ld.exec = MsSinceFrameStart(Now());
            ld.targets = l.targets;
            ld.slotMin = l.slotMin;
            ld.slotMax = l.slotMax;
            ld.bufferMask = l.bufferMask;
        }
    }
    else if (type == kDispatch || type == kDispatchIndirect)
        ++g_frameDispatches;
    else
    {
        ++g_frameDraws;
        if (indirect)
            g_curKeys.push_back(BatchKey(type, a, p));
    }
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
using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                      ID3D11DepthStencilView*);
using OMSetRenderTargetsAndUavsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                             ID3D11DepthStencilView*, UINT, UINT,
                                                             ID3D11UnorderedAccessView* const*, const UINT*);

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
    OMSetRenderTargetsFn omSetRenderTargets = nullptr;
    OMSetRenderTargetsAndUavsFn omSetRenderTargetsAndUavs = nullptr;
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
    static void STDMETHODCALLTYPE OMSetRenderTargets(ID3D11DeviceContext* c, UINT count, ID3D11RenderTargetView* const* rtvs,
                                                     ID3D11DepthStencilView* dsv)
    {
        NoteTargets(c, count, rtvs, dsv);
        O->omSetRenderTargets(c, count, rtvs, dsv);
    }
    static void STDMETHODCALLTYPE OMSetRenderTargetsAndUavs(ID3D11DeviceContext* c, UINT count, ID3D11RenderTargetView* const* rtvs,
                                                            ID3D11DepthStencilView* dsv, UINT uavStart, UINT uavCount,
                                                            ID3D11UnorderedAccessView* const* uavs, const UINT* initialCounts)
    {
        if (count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
            NoteTargets(c, count, rtvs, dsv);
        O->omSetRenderTargetsAndUavs(c, count, rtvs, dsv, uavStart, uavCount, uavs, initialCounts);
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
            l.t1 = Now();
            l.t0 = d.recording ? d.t0 : l.t1;
            l.targets = d.targets;
            l.slotMin = ~0u;
            for (const uint32_t k : d.keys)
            {
                const unsigned slot = k & 0xFFFFFu;
                l.slotMin = slot < l.slotMin ? slot : l.slotMin;
                l.slotMax = slot > l.slotMax ? slot : l.slotMax;
                l.bufferMask |= 1u << (k >> 21);
            }
            std::lock_guard<std::mutex> lock(g_listMutex);
            g_lists[g_listNext] = l;
            g_listKeys[g_listNext].swap(d.keys); // d.keys gets the old entry's storage back, cleared below
            g_listNext = (g_listNext + 1) % 512;
        }
        d.draws = 0;
        memset(d.types, 0, sizeof(d.types));
        d.keys.clear();
        d.recording = false;
        d.targets = Targets{};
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
        {33, reinterpret_cast<void*>(&D::OMSetRenderTargets), reinterpret_cast<void**>(&O->omSetRenderTargets), "OMSetRenderTargets"},
        {34, reinterpret_cast<void*>(&D::OMSetRenderTargetsAndUavs), reinterpret_cast<void**>(&O->omSetRenderTargetsAndUavs),
         "OMSetRenderTargetsAndUnorderedAccessViews"},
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

// ---- READBACKS: Map and GetData on the immediate context ----
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using GetDataFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*, void*, UINT, UINT);
MapFn g_map = nullptr;
GetDataFn g_getData = nullptr;

void DescribeResource(ID3D11Resource* res, char* out, size_t size)
{
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER)
    {
        D3D11_BUFFER_DESC d{};
        static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
        snprintf(out, size, "buffer %u bytes (usage %d)", d.ByteWidth, d.Usage);
    }
    else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    {
        D3D11_TEXTURE2D_DESC d{};
        static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
        snprintf(out, size, "texture %ux%u f%d x%u (usage %d)", d.Width, d.Height, d.Format, d.ArraySize, d.Usage);
    }
    else
        snprintf(out, size, "resource kind %d", dim);
}

// gameFlags: the flags as the game passed them (before kWaitForGpuReadbacks).
void NoteReadback(ID3D11Resource* res, UINT gameFlags, HRESULT hr, float ms)
{
    const bool busy = hr == DXGI_ERROR_WAS_STILL_DRAWING;
    const bool dnw = (gameFlags & D3D11_MAP_FLAG_DO_NOT_WAIT) != 0;
    ++g_frameMapsRead;
    g_frameMapsBusy += busy;
    g_frameMapWaitMs += ms;
    ReadbackStat* s = nullptr;
    for (int i = 0; i < g_readbackCount; ++i)
        if (g_readbacks[i].res == res)
            s = &g_readbacks[i];
    if (!s && g_readbackCount < kMaxReadbacks)
    {
        s = &g_readbacks[g_readbackCount++];
        *s = ReadbackStat{res, 0, 0, 0, 0.0f, -1, {}};
        DescribeResource(res, s->desc, sizeof(s->desc));
    }
    if (!s)
        return;
    ++s->maps;
    s->busy += busy;
    s->doNotWait += dnw;
    s->waitMs += ms;
    if (dnw && s->dnwIndex < 0 && g_dnwCount < 8)
        s->dnwIndex = g_dnwCount++;
    if (dnw && s->dnwIndex >= 0)
    {
        g_frameDnwMapped |= static_cast<unsigned char>(1u << s->dnwIndex);
        if (busy)
            g_frameDnwBusy |= static_cast<unsigned char>(1u << s->dnwIndex);
    }
}

HRESULT STDMETHODCALLTYPE MapDetour(ID3D11DeviceContext* c, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags,
                                    D3D11_MAPPED_SUBRESOURCE* out)
{
    if ((type != D3D11_MAP_READ && type != D3D11_MAP_READ_WRITE) || c != g_immediate.load(std::memory_order_relaxed) || !res)
        return g_map(c, res, sub, type, flags, out);
    const bool force = settings::kWaitForGpuReadbacks && (flags & D3D11_MAP_FLAG_DO_NOT_WAIT);
    const long long t0 = Now();
    const HRESULT hr = g_map(c, res, sub, type, force ? flags & ~static_cast<UINT>(D3D11_MAP_FLAG_DO_NOT_WAIT) : flags, out);
    const float ms = g_qpcPerMs > 0.0 ? static_cast<float>(static_cast<double>(Now() - t0) / g_qpcPerMs) : 0.0f;
    if (force)
    {
        ++g_winForced;
        g_winForcedWaitMs += ms;
    }
    NoteReadback(res, flags, hr, ms);
    return hr;
}

HRESULT STDMETHODCALLTYPE GetDataDetour(ID3D11DeviceContext* c, ID3D11Asynchronous* a, void* data, UINT size, UINT flags)
{
    const HRESULT hr = g_getData(c, a, data, size, flags);
    if (g_ourGetData || !a || c != g_immediate.load(std::memory_order_relaxed))
        return hr;
    static std::unordered_map<ID3D11Asynchronous*, int> kinds; // immediate thread only
    auto it = kinds.find(a);
    int kind = kQueryKinds - 1;
    if (it != kinds.end())
        kind = it->second;
    else
    {
        ID3D11Query* q = nullptr;
        if (SUCCEEDED(a->QueryInterface(__uuidof(ID3D11Query), reinterpret_cast<void**>(&q))) && q)
        {
            D3D11_QUERY_DESC d{};
            q->GetDesc(&d);
            kind = d.Query >= 0 && d.Query < kQueryKinds - 1 ? d.Query : kQueryKinds - 1;
            q->Release();
        }
        if (kinds.size() > 8192)
            kinds.clear();
        kinds[a] = kind;
    }
    ++g_frameQueries;
    ++g_queryStats[kind].calls;
    if (hr == S_FALSE)
    {
        ++g_frameQueriesNotReady;
        ++g_queryStats[kind].notReady;
    }
    return hr;
}

unsigned Percentile(std::vector<unsigned>& v, int percent)
{
    if (v.empty())
        return 0;
    const size_t k = (v.size() - 1) * static_cast<size_t>(percent) / 100;
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}

// Polls the frame-end queries, then ends this frame's: how many frames the GPU is still behind (0 = it had finished
// the previous frame when the CPU closed this one), -1 before the first answer.
int GpuProgress(ID3D11Device* device, unsigned long long serial)
{
    ID3D11DeviceContext* const ctx = g_immediate.load(std::memory_order_relaxed);
    if (!device || !ctx)
        return -1;
    g_ourGetData = true; // not the game's (READBACKS)
    for (int i = 0; i < kQueries; ++i)
        if (g_queryPending[i] && ctx->GetData(g_query[i], nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK)
        {
            g_queryPending[i] = false;
            if (static_cast<long long>(g_querySerial[i]) > g_gpuDone)
                g_gpuDone = static_cast<long long>(g_querySerial[i]);
        }
    g_ourGetData = false;
    const int behind = g_gpuDone < 0 ? -1 : static_cast<int>(static_cast<long long>(serial) - 1 - g_gpuDone);
    const int q = static_cast<int>(serial % kQueries);
    if (!g_query[q])
    {
        D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
        device->CreateQuery(&desc, &g_query[q]);
    }
    if (g_query[q])
    {
        ctx->End(g_query[q]);
        g_querySerial[q] = serial;
        g_queryPending[q] = true;
    }
    return behind;
}

void SortKeys(FrameDetail& f)
{
    if (!f.sorted)
    {
        std::sort(f.keys.begin(), f.keys.end());
        f.sorted = true;
    }
}

int BehindBucket(int behind)
{
    return behind < 0 ? 3 : behind > 2 ? 2 : behind;
}

// A dip at frame N (b), between the same eye's N-2 (a) and N+2 (c); pa / nc are the other eye's N-1 / N+1.
void LogDip(FrameDetail& a, const FrameDetail& pa, FrameDetail& b, const FrameDetail& nc, FrameDetail& c, float ratio)
{
    SortKeys(a);
    SortKeys(b);
    SortKeys(c);
    static std::vector<uint32_t> common, missing, tmp, extra;
    common.clear();
    missing.clear();
    tmp.clear();
    extra.clear();
    std::set_intersection(a.keys.begin(), a.keys.end(), c.keys.begin(), c.keys.end(), std::back_inserter(common));
    std::set_difference(common.begin(), common.end(), b.keys.begin(), b.keys.end(), std::back_inserter(missing));
    std::set_difference(b.keys.begin(), b.keys.end(), a.keys.begin(), a.keys.end(), std::back_inserter(tmp));
    std::set_difference(tmp.begin(), tmp.end(), c.keys.begin(), c.keys.end(), std::back_inserter(extra));
    // The missing batches as runs of consecutive slots: "buffer:first-last (draws)", p = DrawInstancedIndirect.
    char ranges[700];
    size_t r = 0;
    ranges[0] = 0;
    int runs = 0;
    for (size_t i = 0; i < missing.size();)
    {
        size_t j = i;
        while (j + 1 < missing.size() && missing[j + 1] - missing[j] <= 1 && (missing[j + 1] >> 20) == (missing[i] >> 20))
            ++j;
        if (runs < 12 && r < sizeof(ranges) - 40)
        {
            const uint32_t k0 = missing[i], k1 = missing[j];
            const unsigned buf = k0 >> 21, first = k0 & 0xFFFFFu, last = k1 & 0xFFFFFu;
            const char* plain = (k0 >> 20) & 1u ? "p" : "";
            r += first == last ? snprintf(ranges + r, sizeof(ranges) - r, "%s%u%s:%u (%zu)", runs ? ", " : "", buf, plain, first,
                                          j - i + 1)
                               : snprintf(ranges + r, sizeof(ranges) - r, "%s%u%s:%u-%u (%zu)", runs ? ", " : "", buf, plain,
                                          first, last, j - i + 1);
        }
        ++runs;
        i = j + 1;
    }
    if (runs > 12)
        snprintf(ranges + r, sizeof(ranges) - r, ", +%d more runs", runs - 12);
    // Replays that came up short (same replay count in all three frames): position, recording context, draws against
    // the neighbours, targets, and when each frame's recording ran (first call..finish, ms from its frame's start).
    char shortLists[1000];
    size_t s = 0;
    shortLists[0] = 0;
    if (a.lists == b.lists && b.lists == c.lists)
    {
        int shown = 0;
        for (int k = 0; k < b.lists && s < sizeof(shortLists) - 200; ++k)
        {
            const ListDetail &la = a.list[k], &lb = b.list[k], &lc = c.list[k];
            const unsigned ref = la.draws < lc.draws ? la.draws : lc.draws;
            if (lb.draws + 2 < ref && shown++ < 5)
            {
                char t[80];
                DescribeTargets(lb.targets, t, sizeof(t));
                s += snprintf(shortLists + s, sizeof(shortLists) - s,
                              "%s#%d (context #%d, %s) %u vs %u / %u, recorded %.1f..%.1f vs %.1f..%.1f / %.1f..%.1f",
                              s ? "; " : "", k, lb.ctx, t, lb.draws, la.draws, lc.draws, lb.t0, lb.t1, la.t0, la.t1, lc.t0,
                              lc.t1);
            }
        }
        if (!s)
            snprintf(shortLists, sizeof(shortLists), "none by more than 2");
    }
    else
        snprintf(shortLists, sizeof(shortLists), "replay counts differ (%d / %d / %d)", a.lists, b.lists, c.lists);
    const char* const eyes[] = {"left", "right"};
    BPVR_LOG("frame stats: DIP: %u draws (%s eye) vs %u / %u two frames either side (%.0f%%; the other eye's frames %u / "
             "%u). Batches both neighbours drew and this frame didn't: %zu, in %d slot runs (buffer:slots): %s. Batches "
             "neither neighbour drew: %zu. Short replays (draws vs the neighbours): %s. GPU behind %d frame(s); frame %.1f ms "
             "(neighbours %.1f / %.1f)",
             b.draws, b.eye == 0 || b.eye == 1 ? eyes[b.eye] : "both / unknown", a.draws, c.draws, ratio * 100.0f, pa.draws,
             nc.draws, missing.size(), runs, missing.empty() ? "none" : ranges, extra.size(), shortLists, b.gpuBehind,
             b.intervalMs, a.intervalMs, c.intervalMs);
    // Same dip, second line: readbacks in the frames N-2..N+2 and the camera.
    const FrameDetail* five[5] = {&a, &pa, &b, &nc, &c};
    char rb[300];
    size_t q = 0;
    for (int i = 0; i < 5; ++i)
        q += snprintf(rb + q, sizeof(rb) - q, "%s%u maps (do-not-wait mapped 0x%X busy 0x%X, %.2f ms)", i ? " | " : "",
                      five[i]->mapsRead, five[i]->dnwMapped, five[i]->dnwBusy, five[i]->mapWaitMs);
    BPVR_LOG("frame stats: DIP (cont.): readbacks N-2..N+2: %s. Camera: %s, FOV %.1f deg, view turned %.2f deg "
             "(neighbours %.2f / %.2f)",
             rb, b.camValid ? "stereo" : "no stereo data", b.camFovDeg, b.turnDeg, a.turnDeg, c.turnDeg);
}

// Every 2 minutes, a frame with 50+ replays: one line per replay (which pass is where, for reading the dips).
void LogListMap(const FrameDetail& f)
{
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (f.lists < 50 || now < next)
        return;
    next = now + 120000;
    BPVR_LOG("frame stats: LIST MAP of this frame (%d replays, %u draws, %s eye); times in ms from the frame's start "
             "(the previous Present):",
             f.lists, f.draws, f.eye == 0 ? "left" : f.eye == 1 ? "right" : "both / unknown");
    for (int k = 0; k < f.lists; ++k)
    {
        const ListDetail& l = f.list[k];
        char t[80], slots[60];
        DescribeTargets(l.targets, t, sizeof(t));
        if (l.slotMin <= l.slotMax)
            snprintf(slots, sizeof(slots), "slots %u-%u, buffers 0x%X", l.slotMin, l.slotMax, l.bufferMask);
        else
            snprintf(slots, sizeof(slots), "no indirect");
        BPVR_LOG("frame stats: list #%d: context #%d, %u draws (%u indirect, %s), %s (%u target sets), recorded %.1f..%.1f, "
                 "replayed %.1f",
                 k, l.ctx, l.draws, l.indirect, slots, t, l.targets.sets, l.t0, l.t1, l.exec);
    }
}

// After a frame closes: judges the frame two before it against the same eye's frames either side.
void CheckDip()
{
    if (g_closed < 5)
        return;
    FrameDetail& a = g_ring[(g_closed - 5) % kRing];
    const FrameDetail& pa = g_ring[(g_closed - 4) % kRing];
    FrameDetail& b = g_ring[(g_closed - 3) % kRing];
    const FrameDetail& nc = g_ring[(g_closed - 2) % kRing];
    FrameDetail& c = g_ring[(g_closed - 1) % kRing];
    const unsigned ref = a.draws < c.draws ? a.draws : c.draws;
    if (!ref)
        return;
    const float ratio = static_cast<float>(b.draws) / ref;
    if (ratio < g_winWorst)
        g_winWorst = ratio;
    const int fovBin = FovBin(b), turnBin = TurnBin(b);
    ++g_winFovFrames[fovBin];
    ++g_winTurnFrames[turnBin];
    const bool busyNow = b.dnwBusy != 0, busyPrev = pa.dnwBusy != 0;
    g_winBusyFrames += busyNow;
    g_winPrevBusyFrames += busyPrev;
    g_winSmallDips += ratio < 0.99f;
    if (ratio >= 0.97f)
        return;
    ++g_winDips;
    g_winBigDips += ratio < 0.85f;
    ++g_winDipEye[b.eye == 0 ? 0 : b.eye == 1 ? 1 : 2];
    ++g_winDipBehind[BehindBucket(b.gpuBehind)];
    ++g_winFovDips[fovBin];
    ++g_winTurnDips[turnBin];
    g_winBusyDips += busyNow;
    g_winPrevBusyDips += busyPrev;
    const unsigned long long serial = g_closed - 3;
    if (g_lastDipSerial && g_winDipGaps.size() < 48)
        g_winDipGaps.push_back(static_cast<unsigned>(serial - g_lastDipSerial));
    g_lastDipSerial = serial;
    if (g_winDetailed < 4)
    {
        ++g_winDetailed;
        LogDip(a, pa, b, nc, c, ratio);
    }
}

// Every 10 s: the frames since the last line (FRAME STATS above).
void LogFrameStats(ID3D11Device* device)
{
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (!next)
        next = now + 10000;
    if (now < next)
        return;
    next = now + 10000;
    const int n = g_frameCount;
    g_frameCount = 0;
    const unsigned unseen = g_frameListsUnseen;
    g_frameListsUnseen = 0;
    const int dips = g_winDips, bigDips = g_winBigDips;
    const float worst = g_winWorst;
    int dipEye[3], dipBehind[4];
    memcpy(dipEye, g_winDipEye, sizeof(dipEye));
    memcpy(dipBehind, g_winDipBehind, sizeof(dipBehind));
    g_winDips = g_winBigDips = g_winDetailed = 0;
    g_winWorst = 1.0f;
    memset(g_winDipEye, 0, sizeof(g_winDipEye));
    memset(g_winDipBehind, 0, sizeof(g_winDipBehind));
    if (n < 5)
        return;
    std::vector<unsigned> draws, dispatches, lists, intervalUs;
    draws.reserve(n);
    dispatches.reserve(n);
    lists.reserve(n);
    intervalUs.reserve(n);
    int behind[4] = {};
    for (int i = 0; i < n; ++i)
    {
        draws.push_back(g_frames[i].draws);
        dispatches.push_back(g_frames[i].dispatches);
        lists.push_back(g_frames[i].lists);
        intervalUs.push_back(static_cast<unsigned>(g_frames[i].intervalMs * 1000.0f));
        ++behind[BehindBucket(g_frames[i].gpuBehind)];
    }
    const unsigned dMin = Percentile(draws, 0), dMed = Percentile(draws, 50), dMax = Percentile(draws, 100);
    const unsigned lMin = Percentile(lists, 0), lMax = Percentile(lists, 100);
    const unsigned xMin = Percentile(dispatches, 0), xMax = Percentile(dispatches, 100);
    const unsigned tMed = Percentile(intervalUs, 50), t90 = Percentile(intervalUs, 90), tMax = Percentile(intervalUs, 100);
    BPVR_LOG("frame stats: %d frames in 10 s; draws a frame %u / %u / %u (min / median / max), one-frame dips %d "
             "(>= 3%%), %d (>= 15%%), worst %.0f%% of its neighbours, on left-eye frames %d, right %d, both / unknown %d; "
             "replays %u-%u (%u not matched to a recording); dispatches %u-%u",
             n, dMin, dMed, dMax, dips, bigDips, worst * 100.0f, dipEye[0], dipEye[1], dipEye[2], lMin, lMax, unseen, xMin,
             xMax);
    // VRAM as Windows counts it for this process, against the budget Windows gives it.
    static IDXGIAdapter3* adapter = nullptr;
    if (!adapter && device)
    {
        IDXGIDevice* dxgi = nullptr;
        IDXGIAdapter* plain = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))) && dxgi &&
            SUCCEEDED(dxgi->GetAdapter(&plain)) && plain)
            plain->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter)); // kept for the session
        if (plain)
            plain->Release();
        if (dxgi)
            dxgi->Release();
    }
    char vram[200] = "VRAM unknown";
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
    if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
        SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared)))
    {
        const double gb = 1024.0 * 1024.0 * 1024.0;
        snprintf(vram, sizeof(vram), "VRAM used %.2f GB of a %.2f GB budget, shared memory %.2f GB of %.2f GB",
                 local.CurrentUsage / gb, local.Budget / gb, shared.CurrentUsage / gb, shared.Budget / gb);
    }
    BPVR_LOG("frame stats (GPU): frame time %.1f / %.1f / %.1f ms (median / 90%% / max); GPU still behind when a frame "
             "closed: 0 frames %d, 1 frame %d, 2+ %d, unknown %d; at the dips: 0 %d, 1 %d, 2+ %d, unknown %d; %s",
             tMed / 1000.0f, t90 / 1000.0f, tMax / 1000.0f, behind[0], behind[1], behind[2], behind[3], dipBehind[0],
             dipBehind[1], dipBehind[2], dipBehind[3], vram);

    // Motion and aiming: frames judged and dips per bin (dips / frames).
    BPVR_LOG("frame stats (camera): aiming (game camera FOV < 40 deg) %d/%d, hip %d/%d, no stereo %d/%d; view turn per "
             "frame < 0.05 deg %d/%d, < 0.3 %d/%d, < 1 %d/%d, >= 1 %d/%d, unknown %d/%d; dips of 1%% or more: %d",
             g_winFovDips[0], g_winFovFrames[0], g_winFovDips[1], g_winFovFrames[1], g_winFovDips[2], g_winFovFrames[2],
             g_winTurnDips[0], g_winTurnFrames[0], g_winTurnDips[1], g_winTurnFrames[1], g_winTurnDips[2], g_winTurnFrames[2],
             g_winTurnDips[3], g_winTurnFrames[3], g_winTurnDips[4], g_winTurnFrames[4], g_winSmallDips);
    const int judged = g_winFovFrames[0] + g_winFovFrames[1] + g_winFovFrames[2];
    memset(g_winFovFrames, 0, sizeof(g_winFovFrames));
    memset(g_winFovDips, 0, sizeof(g_winFovDips));
    memset(g_winTurnFrames, 0, sizeof(g_winTurnFrames));
    memset(g_winTurnDips, 0, sizeof(g_winTurnDips));
    g_winSmallDips = 0;

    // Readbacks: the do-not-wait ones, then the rest by time waited (top 6).
    char res[1400];
    size_t r = 0;
    res[0] = 0;
    int order[kMaxReadbacks];
    for (int i = 0; i < g_readbackCount; ++i)
        order[i] = i;
    std::sort(order, order + g_readbackCount, [](int x, int y) {
        const ReadbackStat &a = g_readbacks[x], &b = g_readbacks[y];
        if ((a.doNotWait > 0) != (b.doNotWait > 0))
            return a.doNotWait > 0;
        return a.waitMs > b.waitMs;
    });
    int shown = 0, others = 0;
    unsigned otherMaps = 0;
    float otherMs = 0.0f;
    for (int j = 0; j < g_readbackCount; ++j)
    {
        const ReadbackStat& s = g_readbacks[order[j]];
        if (!s.maps)
            continue;
        if ((s.doNotWait || shown < 6) && r < sizeof(res) - 160)
        {
            ++shown;
            r += snprintf(res + r, sizeof(res) - r, "%s%s%s: %u maps, %u busy, %u do-not-wait, %.1f ms waited", r ? "; " : "",
                          s.dnwIndex >= 0 ? (s.dnwIndex == 0 ? "[0x1] " : s.dnwIndex == 1 ? "[0x2] " : "[0x4+] ") : "", s.desc,
                          s.maps, s.busy, s.doNotWait, s.waitMs);
        }
        else
        {
            ++others;
            otherMaps += s.maps;
            otherMs += s.waitMs;
        }
    }
    char qs[600];
    size_t qn = 0;
    qs[0] = 0;
    for (int k = 0; k < kQueryKinds && qn < sizeof(qs) - 60; ++k)
        if (g_queryStats[k].calls)
            qn += snprintf(qs + qn, sizeof(qs) - qn, "%stype %d: %u calls, %u not ready", qn ? "; " : "", k,
                           g_queryStats[k].calls, g_queryStats[k].notReady);
    BPVR_LOG("frame stats (readbacks): %s%s; %d other resources: %u maps, %.1f ms waited; queries: %s", g_readbackCount ? "" : "none",
             res, others, otherMaps, otherMs, qn ? qs : "no GetData calls");
    BPVR_LOG("frame stats (readbacks vs dips): a do-not-wait readback busy in the frame itself: %d of %d frames, %d of %d "
             "dips; in the frame before: %d of %d frames, %d of %d dips; wait for GPU readbacks %s: %u maps made to wait, "
             "%.1f ms waited",
             g_winBusyFrames, judged, g_winBusyDips, dips, g_winPrevBusyFrames, judged, g_winPrevBusyDips, dips,
             settings::kWaitForGpuReadbacks ? "ON" : "off", g_winForced, g_winForcedWaitMs);
    for (int i = 0; i < g_readbackCount; ++i)
        g_readbacks[i].maps = g_readbacks[i].busy = g_readbacks[i].doNotWait = 0, g_readbacks[i].waitMs = 0.0f;
    memset(g_queryStats, 0, sizeof(g_queryStats));
    g_winBusyFrames = g_winBusyDips = g_winPrevBusyFrames = g_winPrevBusyDips = 0;
    g_winForced = 0;
    g_winForcedWaitMs = 0.0f;

    // Frames between consecutive dips (a fixed rhythm shows as repeated values).
    char gaps[400];
    size_t gn = 0;
    gaps[0] = 0;
    for (size_t i = 0; i < g_winDipGaps.size() && gn < sizeof(gaps) - 8; ++i)
        gn += snprintf(gaps + gn, sizeof(gaps) - gn, "%s%u", i ? " " : "", g_winDipGaps[i]);
    BPVR_LOG("frame stats (rhythm): frames between dips: %s", gn ? gaps : "none");
    g_winDipGaps.clear();
}

} // namespace

void NoteFrameEye(int eye)
{
    if (g_closed)
        g_ring[(g_closed - 1) % kRing].eye = eye;
}

void Install(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    if (!device || !immediate)
        return;
    void** vt = *reinterpret_cast<void***>(immediate);
    static void* immediateTable[115];
    memcpy(immediateTable, vt, sizeof(immediateTable)); // the code addresses, before any hook rewrites them (it doesn't)
    int ok = HookContext<&g_imm>(vt, nullptr);
    // READBACKS: Map and GetData, immediate context only (the detours ignore other contexts sharing the code).
    ok += HookSlot(vt, 14, reinterpret_cast<void*>(&MapDetour), reinterpret_cast<void**>(&g_map), "Map");
    ok += HookSlot(vt, 29, reinterpret_cast<void*>(&GetDataDetour), reinterpret_cast<void**>(&g_getData), "GetData");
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
    // Close the frame: its record, its detail for the dip check, the GPU's progress.
    static LARGE_INTEGER frequency{}, lastClose{};
    if (!frequency.QuadPart)
        QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER nowCounter;
    QueryPerformanceCounter(&nowCounter);
    const float intervalMs = lastClose.QuadPart ? static_cast<float>(static_cast<double>(nowCounter.QuadPart - lastClose.QuadPart) *
                                                                     1000.0 / static_cast<double>(frequency.QuadPart))
                                                : 0.0f;
    lastClose = nowCounter;
    const unsigned long long serial = g_closed;
    const int gpuBehind = GpuProgress(gameDevice, serial);
    if (g_frameCount < kMaxFrames)
        g_frames[g_frameCount++] = FrameRecord{g_frameDraws, g_frameDispatches, g_frameLists, intervalMs, gpuBehind};
    {
        FrameDetail& f = g_ring[serial % kRing];
        f.keys.swap(g_curKeys); // g_curKeys gets the old frame's storage back
        g_curKeys.clear();
        f.sorted = false;
        f.draws = g_frameDraws;
        f.lists = g_curLists;
        memcpy(f.list, g_curList, sizeof(ListDetail) * g_curLists);
        f.intervalMs = intervalMs;
        f.gpuBehind = gpuBehind;
        f.eye = -1; // NoteFrameEye, once the stamp is known
        f.mapsRead = g_frameMapsRead;
        f.mapsBusy = g_frameMapsBusy;
        f.mapWaitMs = g_frameMapWaitMs;
        f.queries = g_frameQueries;
        f.queriesNotReady = g_frameQueriesNotReady;
        f.dnwMapped = g_frameDnwMapped;
        f.dnwBusy = g_frameDnwBusy;
        g_frameMapsRead = g_frameMapsBusy = g_frameQueries = g_frameQueriesNotReady = 0;
        g_frameMapWaitMs = 0.0f;
        g_frameDnwMapped = g_frameDnwBusy = 0;
        stereo::CameraStats cs;
        f.camValid = stereo::CameraForStats(&cs);
        f.camDistance = cs.headDistance;
        f.camFovDeg = cs.vfovDeg;
        f.turnDeg = cs.turnDeg;
        g_curLists = 0;
        g_closed = serial + 1;
        CheckDip();
        LogListMap(f);
    }
    g_qpcPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    g_frameStart = nowCounter.QuadPart; // the next frame's replays and recordings are timed from here
    g_frameDraws = g_frameDispatches = g_frameLists = 0;
    LogFrameStats(gameDevice);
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
