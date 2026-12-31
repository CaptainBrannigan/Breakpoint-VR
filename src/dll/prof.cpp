#include "prof.h"

#include "game.h"
#include "log.h"
#include "scoperender.h" // (SCOPE RENDER, 2026-12-24: our scope output's lists tagged, its GPU time, its image captured at the switch)
#include "settings.h"
#include "taa.h"
#include "vr_runtime.h"
#include "vrs.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// GPU TIME PER VIEW (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; earlier: "a
// generic addition of a second render call stereo, so that we can see if the game will perform better at 4k with 2 render calls
// than 1 call at 8k"; spec twoout/spec.md M1; settings::kLogGpuTime, on by default on this branch).
// What: the frame's GPU time split into the work shared by the views, each view's own work, the 8K-only work (the back-buffer
// composites, the hand-off copy, the real Present) and the two-image copies -- in ms, every 10 s (bpvr.log "gpu time").
// Why: two views in one 8K image against two images at 4K is decided by how big the shared part is against the per-view part and
// what the 8K container itself costs; the design could only infer those, this measures them.
// How:
//  - D3D11 TIMESTAMP queries on the immediate context: one after every ExecuteCommandList (hudeye.cpp ExecuteDetour, after DLSS's
//    work for the list) and around the mod's Present-side work (hooks.cpp: Tail before it, Compose / Passes / Publish marks inside
//    it, ModOther before the real Present, Present after it); consecutive timestamps partition the frame, so any immediate-context
//    work and any GPU idle before a timestamp falls into that segment. (2026-12-19 review: a timestamp right BEFORE every list too
//    -- Lead -- so a list's segment is its own work, and the immediate context's own work plus any GPU idle between lists, before
//    the first one (the CPU building the frame) and after the last are their own "gaps" term: when the CPU is the limit the idle
//    would otherwise be counted as shared or per-view GPU work.) One TIMESTAMP_DISJOINT per frame (Begin right after a real
//    Present returned, End right after the next). Read back 3 Presents later with GetData(DONOTFLUSH): never waits, never
//    flushes; not ready -> tried again at the next Present; a ring slot still unread when it is needed again -> the frame dropped.
//  - Tags, at record time on whatever context records the list (the game's deferred contexts on its job threads): at the list's
//    first target bind or draw, the render path R = [[GRB.exe+5A4FE08]+0x10] (ONE object for every view of every output: R+0xB58
//    = the scene renderer of the view being drawn, view +0xA40; R+0xB50 = the output's slot-12 target set, window output +0x7F8,
//    off-screen +0x898; live 2026-12-19 12:52:20.229: R+0xB50 = main output + 0x7F8 while the second view was drawn) -- and,
//    exactly, the TAA run's view (taa::CurrentRunJitter, the thread-local Hook3 run) at any draw inside a TAA run. Draws into the
//    back buffer (the 8K composites) and into our second output's image are flagged by the bound render target's resource.
//  - TWO IMAGES (settings::kStereoMethod 1): the same tags find the switch from our second output's lists to the main output's on
//    the immediate context; the right eye is copied there (vr::CaptureSecondImage) before anything can redraw it.
// Cost: a few relaxed loads per draw on the recording threads, two guarded reads per list, two mutex + End pairs per executed list
// (Lead and List), and the read-back's GetData calls at Present (two a list). Off (kLogGpuTime 0, and not two images): one load per hooked call.
// How verified: build only -- untested in game.
namespace bpvr::prof {
namespace {

constexpr uintptr_t kRendererGlobal = 0x5A4FE08;     // [ ] = the renderer; [ ]+0x10 = the render path R (FUNCTION_MAP "Renderer global")
constexpr uintptr_t kRenderPath = 0x10;
constexpr uintptr_t kPathSceneRenderer = 0xB58;      // R+: the scene renderer of the view being drawn (view +0xA40)
constexpr uintptr_t kPathTargetSet = 0xB50;          // R+: the output's slot-12 target set (GRB.exe+2B6280)
constexpr uintptr_t kWindowTargetSet = 0x7F8;        // window output + this = its slot-12 set
constexpr uintptr_t kOffscreenTargetSet = 0x898;     // off-screen output + this
constexpr uintptr_t kDeferredPresentByte = 0x59B8312; // byte: the window output presents in the NEXT frame's PreRenderer

constexpr int kRing = 6;            // frames in flight (read 3 Presents after closing: three tries before a slot comes round)
constexpr int kReadAge = 3;
constexpr int kMaxStamps = 1536;    // per frame (two a list: Lead + List)
constexpr int kPresentReserve = 8;  // of them kept for the Present side
constexpr int kCtxSlots = 128;
constexpr int kListSlots = 4096;    // power of two
constexpr int kListProbe = 32;
constexpr int kRtvSlots = 256;      // power of two, per recording thread
constexpr unsigned long long kLogEveryMs = 10000, kRtvClearMs = 2000;

// Segment kinds (a timestamp's meta describes the segment that ENDS at it).
enum Kind : uint8_t
{
    kBase,     // the frame's first timestamp (right after the previous real Present)
    kList,     // an executed command list (plus the immediate context's own work since the previous timestamp, and DLSS's for it)
    kGap,      // the immediate context's work before a capture
    kCapture,  // TWO IMAGES: the right eye's copy at the switch
    kTail,     // after the last list, up to the mod's Present-side work
    kCompose,  // TWO IMAGES: the right eye into the back buffer (and the Present-side work before it)
    kPasses,   // SMAA, sharpening, the optic's window
    kPublish,  // the hand-off slot copy (vr::PublishEyes)
    kModOther, // the rest of the mod's Present-side work
    kPresent,  // the real Present
    kOverflow, // the Tail of a frame past the stamp cap (its lists after the cap merged in)
    kLead,     // right before a list: the immediate context's own work and any GPU idle since the previous timestamp (2026-12-19 review)
};
bool ExecuteSide(uint8_t k) { return k == kList || k == kGap || k == kCapture || k == kLead; }
// Segments that hold the immediate context's own work and any GPU idle (not a list's): bucketed by their own tags when the
// immediate context drew something tagged, else "gaps".
bool GapKind(uint8_t k) { return k == kLead || k == kGap || k == kTail; }

enum : uint16_t
{
    kFBackBuffer = 1,   // a draw into the back buffer (an 8K composite)
    kFSecondImage = 2,  // a draw into our second output's image
    kFGBuffer = 4,      // the game's G-buffer bound (vrs::IsGBufferTargets)
    kFTaa = 8,          // a draw inside a TAA run
    kFScopeImage = 16,  // SCOPE RENDER (2026-12-24): a draw into our scope output's (O3's) image
};

// One command list's tags, built while it is recorded.
struct Rec
{
    uint8_t pathView = 0;   // the render path's view at the list's first bind / draw: 1 main, 2 second, 3 scope (2026-12-24), 0 unknown
    uint8_t out = 0;        // the render path's output: 1 main (window), 2 our second output, 3 our scope output O3 (2026-12-24), 0 unknown
    uint8_t taaView = 0;    // the TAA run's view (exact), 0 none
    bool tagged = false;    // the render path was read for this list
    uint16_t flags = 0;
    uint16_t gbBinds = 0;
    uint16_t secondDraws = 0;
    ID3D11Resource* rt0 = nullptr; // render target 0's resource (identity only; kept across lists)
    // SCOPE PASSES (2026-12-24): this scope list's timestamp set (-1 none) and the binding now open in it
    int16_t passSet = -1;
    bool passOpen = false, passDepthOnly = false;
    uint8_t passRt = 0;
    uint16_t passFmt = 0, passDraws = 0;
    uint32_t passW = 0, passH = 0;
    ID3D11DepthStencilView* pendingDsv = nullptr; // (NoteDepth: the bind about to be reported; identity only)
};
uint8_t FinalView(const Rec& r) { return r.taaView ? r.taaView : r.pathView; }
void ResetList(Rec& r)
{
    r.pathView = r.out = r.taaView = 0;
    r.tagged = false;
    r.flags = r.gbBinds = r.secondDraws = 0;
    r.passSet = -1; // (SCOPE PASSES: handed on with the list at Finish)
    r.passOpen = false;
    r.passDraws = 0;
}

struct Meta
{
    uint8_t kind = 0, view = 0, out = 0;
    uint16_t flags = 0;
};

// ---- the frame's layout (stereo.cpp, game thread) and the identities compared at record time ----
std::atomic<int> g_method{0};
std::atomic<uintptr_t> g_mainView{0}, g_secondView{0}, g_mainSr{0}, g_secondSr{0}, g_mainOutput{0}, g_secondOutput{0};
std::atomic<ID3D11Resource*> g_backBuffer{nullptr}, g_secondImage{nullptr};
std::atomic<ID3D11DeviceContext*> g_imm{nullptr}; // the game's immediate context (identity; from the swap chain's device)

// FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the same
// frame?"): method 5 has the right eye in our second output too -- its image is captured at the switch exactly as in two images.
bool SecondOutputMethod(int m) { return m == 2 || m == 5; }
// Tagging runs while the log is on, and always while two images are live (the capture needs the tags).
// (SCOPE RENDER, 2026-12-24: and while our scope output is live -- its image is captured at the switch too)
bool Active()
{
    return settings::kLogGpuTime || SecondOutputMethod(g_method.load(std::memory_order_relaxed)) || scoperender::LiveSize() > 0;
}

// ---- render target view -> its resource, per recording thread (no lock; all cleared every 2 s: the game remakes targets) ----
struct RtvEntry
{
    ID3D11RenderTargetView* rtv;
    ID3D11Resource* res;
};
std::atomic<unsigned> g_rtvGen{1};
thread_local RtvEntry t_rtv[kRtvSlots];
thread_local unsigned t_rtvGen = 0;

ID3D11Resource* ResOf(ID3D11RenderTargetView* v)
{
    const unsigned gen = g_rtvGen.load(std::memory_order_relaxed);
    if (t_rtvGen != gen)
    {
        memset(t_rtv, 0, sizeof(t_rtv));
        t_rtvGen = gen;
    }
    const uintptr_t p = reinterpret_cast<uintptr_t>(v);
    RtvEntry& e = t_rtv[((p >> 4) ^ (p >> 12)) & (kRtvSlots - 1)];
    if (e.rtv == v)
        return e.res;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (r)
        r->Release(); // (identity only: the view keeps its resource)
    e.rtv = v;
    e.res = r;
    return r;
}

// ---- a record per context (claimed once by CAS, as hudeye's Get; a deferred context records on one thread at a time) ----
struct CtxSlot
{
    std::atomic<ID3D11DeviceContext*> key{nullptr};
    Rec rec;
};
CtxSlot g_ctx[kCtxSlots];
thread_local ID3D11DeviceContext* t_lastCtx = nullptr;
thread_local Rec* t_lastRec = nullptr;
thread_local Rec t_overflowRec; // (more contexts than slots: this thread's own, never shared)

Rec& RecFor(ID3D11DeviceContext* c)
{
    if (c == t_lastCtx && t_lastRec)
        return *t_lastRec;
    Rec* r = nullptr;
    for (int i = 0; i < kCtxSlots && !r; ++i)
        if (g_ctx[i].key.load(std::memory_order_relaxed) == c)
            r = &g_ctx[i].rec;
    for (int i = 0; i < kCtxSlots && !r; ++i)
    {
        ID3D11DeviceContext* expected = nullptr;
        if (g_ctx[i].key.compare_exchange_strong(expected, c) || expected == c)
            r = &g_ctx[i].rec;
    }
    if (!r)
        r = &t_overflowRec;
    t_lastCtx = c;
    t_lastRec = r;
    return *r;
}

// The render path's view / output now (guarded reads; the path is one object, so on a job thread this is the view whose draw
// recording last set it -- checked against the TAA run's exact view, P2's agreement count).
void Tag(Rec& r)
{
    r.tagged = true;
    uintptr_t renderer = 0, path = 0, sr = 0, set = 0;
    if (!game::Read(game::HostAddr(kRendererGlobal), &renderer) || !renderer || !game::Read(renderer + kRenderPath, &path) || !path)
        return;
    game::Read(path + kPathSceneRenderer, &sr);
    game::Read(path + kPathTargetSet, &set);
    const uintptr_t mainSr = g_mainSr.load(std::memory_order_relaxed), secondSr = g_secondSr.load(std::memory_order_relaxed);
    const uintptr_t mainOut = g_mainOutput.load(std::memory_order_relaxed), secondOut = g_secondOutput.load(std::memory_order_relaxed);
    // (SCOPE RENDER, 2026-12-24: 3 = our scope view / our scope output O3)
    const uintptr_t scopeSr = scoperender::SceneRenderer(), scopeOut = scoperender::Output();
    r.pathView = sr && sr == mainSr ? 1 : sr && sr == secondSr ? 2 : sr && sr == scopeSr ? 3 : 0;
    r.out = set && mainOut && set == mainOut + game::HostLayout().windowSet ? 1 : set && secondOut && set == secondOut + game::HostLayout().offscreenSet ? 2
          : set && scopeOut && set == scopeOut + game::HostLayout().offscreenSet ? 3 : 0;
}

void TaaCheck(Rec& r)
{
    if (r.taaView)
        return;
    taa::RunJitter rj;
    if (!taa::CurrentRunJitter(&rj))
        return;
    r.flags |= kFTaa;
    const uintptr_t mainView = g_mainView.load(std::memory_order_relaxed), secondView = g_secondView.load(std::memory_order_relaxed);
    const uintptr_t scopeView = scoperender::View(); // (SCOPE RENDER, 2026-12-24)
    r.taaView = rj.view && rj.view == mainView ? 1 : rj.view && rj.view == secondView ? 2 : rj.view && rj.view == scopeView ? 3 : 0;
}

// ---- command list -> its record (Finish -> Execute), open addressing, under a lock ----
struct ListEntry
{
    ID3D11CommandList* list = nullptr;
    Rec rec;
};
std::mutex g_listMutex;
ListEntry g_lists[kListSlots];
long long g_listsOverwritten = 0; // (g_listMutex)

size_t ListHash(const void* p)
{
    uint64_t x = reinterpret_cast<uintptr_t>(p);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return static_cast<size_t>(x) & (kListSlots - 1);
}
void ListPut(ID3D11CommandList* l, const Rec& r)
{
    std::lock_guard<std::mutex> lock(g_listMutex);
    const size_t h = ListHash(l);
    int empty = -1;
    for (int k = 0; k < kListProbe; ++k)
    {
        ListEntry& e = g_lists[(h + k) & (kListSlots - 1)];
        if (e.list == l)
        {
            e.rec = r; // (the same list pointer again: a list released unexecuted and its memory reused)
            return;
        }
        if (!e.list && empty < 0)
            empty = static_cast<int>((h + k) & (kListSlots - 1));
    }
    if (empty < 0)
    {
        empty = static_cast<int>(h); // (no free slot near it -- lists finished and never executed: the one at its hash overwritten)
        ++g_listsOverwritten;
    }
    g_lists[empty].list = l;
    g_lists[empty].rec = r;
}
bool ListTake(ID3D11CommandList* l, Rec* out)
{
    std::lock_guard<std::mutex> lock(g_listMutex);
    const size_t h = ListHash(l);
    for (int k = 0; k < kListProbe; ++k) // (removal leaves holes, so the whole window is looked at)
    {
        ListEntry& e = g_lists[(h + k) & (kListSlots - 1)];
        if (e.list == l)
        {
            *out = e.rec;
            e.list = nullptr;
            return true;
        }
    }
    return false;
}

// ---- SCOPE PASSES (2026-12-24; user: "Cheaper scope render: time each pass inside the scope view and skip the ones that don't
// matter at that size. Also find the 0.6 ms that skipped frames still cost" -> "go ahead") ----
// While the scope view renders (and Log GPU time is on), each target bind inside a scope list (its output / view tag 3) ends the
// previous binding with a TIMESTAMP query issued on the RECORDING (deferred) context, and the list's Finish ends the last one. The
// set goes with the list to its Execute, is attached to the frame between that list's Lead and List stamps, and is read back with
// the frame: segment i = mark i - the previous mark (the first from the Lead stamp: the list's start), labelled by the binding it
// ended (render target 0's size / format and the target count, or the depth target for a depth-only bind), with its draw count;
// the tail = the List stamp - the last mark. Every 10 s the 16 costliest (bpvr.log "scope passes"). Skipped-frame work shows up as
// the scope lists of frames whose view was skipped (their passes are the output-level ones).
// (SCOPE VIEW PASS SWITCHES, 2026-12-30; user, 2026-12-24: "Cheaper scope render: time each pass inside the scope view and skip the
// ones that don't matter at that size") Caps raised for the switches' measurements: kPassPerFrame 16 -> 64 -- a scope frame records
// more lists than 16 (the DX11 21:14 log: 32.97 scope lists a frame; only 16 were attached, the rest released unread, so whole
// passes could be missing from the segments -- no 2048-px bind ever showed in them) -- AND kPassSets 128 -> 512: a set stays
// attached from its list's Execute to the frame's read-back (kRing 6, read 3 Presents later: ~4 frames), so 64 a frame needs ~256
// sets held plus those still recording; 64 with 128 sets would starve the lists ("lists without a set"). passSet is an int16_t: 512
// fits.
constexpr int kPassMax = 64, kPassSets = 512, kPassPerFrame = 64;
struct PassMark
{
    ID3D11Query* q = nullptr;
    uint32_t w = 0, h = 0;
    uint16_t fmt = 0, draws = 0;
    uint8_t rt = 0;
    bool depthOnly = false;
};
struct PassSet
{
    std::atomic<bool> used{false};
    bool attached = false;          // (g_ringMutex) on a frame, waiting for its read-back
    unsigned long long allocSeq = 0;
    int n = 0;
    PassMark m[kPassMax];
};
PassSet g_pass[kPassSets];
std::mutex g_passMutex; // the free queries
std::vector<ID3D11Query*> g_passFree;
std::atomic<long long> g_passNoSet{0}, g_passReclaimed{0};

// ---- the frame ring (Execute thread and Present thread: the immediate context's, serialised by the game; one lock anyway) ----
struct Frame
{
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* ts[kMaxStamps] = {};
    Meta meta[kMaxStamps];
    int nPass = 0; // SCOPE PASSES: the scope lists' timestamp sets and their Lead / List stamps
    int passSet[kPassPerFrame] = {}, passLead[kPassPerFrame] = {}, passEnd[kPassPerFrame] = {};
    int n = 0;
    int method = 0;
    unsigned long long seq = 0; // the Present it closed at
    int state = 0;              // 0 free, 1 open, 2 closed (waiting for its read-back)
    bool overflow = false;
};

enum Bucket
{
    kBBefore, kBBetween, kBAfter, kBLeft, kBRight, kBComposite, kBGaps,
    kBCapture, kBCompose, kBPasses, kBPublish, kBOther, kBPresent,
    kBScope, // SCOPE RENDER (2026-12-24): our scope view's / our scope output's lists
    kBFrame, kBucketCount
};
struct Acc
{
    int frames = 0;
    int scopeFrames = 0; // (SCOPE RENDER: frames with scope-output work)
    double ms[kBucketCount] = {};
};
// The 10 s window: timings per method (only the majority method's are logged), list / tag / order counts.
struct Window
{
    Acc acc[6]; // (FRAME-SEQUENTIAL, 2026-12-19: method 4; both eyes per frame, 2026-12-20: 5)
    int notReady = 0, dropped = 0, capped = 0, presents = 0;
    long long lists = 0, listsLeft = 0, listsRight = 0, listsUntagged = 0, listsComposite = 0;
    long long gbLeft = 0, gbRight = 0;
    long long taaLists = 0, taaKnown = 0, taaAgree = 0, taaNoPath = 0;
    long long outTagged = 0;
    long long secondLists = 0, secondDraws = 0;
    int secondAfterMain = 0, captureFrames = 0, twoImageFrames = 0;
    long long scopeLists = 0, scopeDraws = 0, scopeCaptures = 0; // (SCOPE RENDER, 2026-12-24)
    int scopeLivePresents = 0;
};

std::mutex g_ringMutex;
Frame g_ring[kRing];
int g_cur = -1, g_next = 0;
std::atomic<bool> g_open{false};          // a frame is open (cheap test before the lock)
ID3D11Device* g_dev = nullptr;            // a reference: our queries are made on it
ID3D11DeviceContext* g_ringImm = nullptr; // its immediate context (identity)
bool g_failed = false;                    // queries could not be made on this device
unsigned long long g_presentSeq = 0;
Window g_win;
unsigned long long g_winStart = 0;
UINT64 g_t[kMaxStamps]; // (read-back scratch, under the lock)

// ---- SCOPE PASSES: the set pool, the queries, the accumulation ----
struct PassAcc
{
    double ms = 0.0;
    long long draws = 0, n = 0;
};
std::map<std::string, PassAcc> g_passAcc; // (g_ringMutex) this window's segments by label
int g_passFrames = 0;                     // (g_ringMutex) frames with scope passes read
long long g_passUnread = 0;               // (g_ringMutex) sets whose queries weren't ready with their frame

bool PassWanted() { return settings::kLogGpuTime && scoperender::LiveSize() > 0; }

int PassAlloc()
{
    const unsigned long long seq = g_presentSeq; // (a plain read: an age only)
    for (int i = 0; i < kPassSets; ++i)
    {
        bool expected = false;
        if (g_pass[i].used.compare_exchange_strong(expected, true))
        {
            g_pass[i].n = 0;
            g_pass[i].attached = false;
            g_pass[i].allocSeq = seq;
            return i;
        }
    }
    g_passNoSet.fetch_add(1, std::memory_order_relaxed);
    return -1;
}
ID3D11Query* PassQuery()
{
    std::lock_guard<std::mutex> lock(g_passMutex);
    if (!g_passFree.empty())
    {
        ID3D11Query* q = g_passFree.back();
        g_passFree.pop_back();
        return q;
    }
    ID3D11Query* q = nullptr;
    D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP, 0};
    if (!g_dev || FAILED(g_dev->CreateQuery(&d, &q)))
        return nullptr;
    return q;
}
void PassRelease(int s)
{
    if (s < 0 || s >= kPassSets)
        return;
    PassSet& p = g_pass[s];
    {
        std::lock_guard<std::mutex> lock(g_passMutex);
        for (int i = 0; i < p.n; ++i)
            if (p.m[i].q)
                g_passFree.push_back(p.m[i].q);
    }
    p.n = 0;
    p.attached = false;
    p.used.store(false, std::memory_order_release);
}
// A list recorded and never executed (released, or its record overwritten) keeps its set: those not attached after 120 Presents are
// taken back (Present thread, under g_ringMutex).
void PassReclaimLocked()
{
    for (int i = 0; i < kPassSets; ++i)
        if (g_pass[i].used.load(std::memory_order_acquire) && !g_pass[i].attached && g_presentSeq > g_pass[i].allocSeq + 120)
        {
            PassRelease(i);
            g_passReclaimed.fetch_add(1, std::memory_order_relaxed);
        }
}
void FramePassesReleaseLocked(Frame& f)
{
    for (int k = 0; k < f.nPass; ++k)
        PassRelease(f.passSet[k]);
    f.nPass = 0;
}
// The frame's scope passes, its timestamps t read (g_ringMutex held).
void PassAccumulateLocked(Frame& f, const UINT64* t, UINT64 frequency, ID3D11DeviceContext* imm)
{
    if (!f.nPass)
        return;
    const double toMs = 1000.0 / static_cast<double>(frequency);
    bool any = false;
    for (int k = 0; k < f.nPass; ++k)
    {
        PassSet& p = g_pass[f.passSet[k]];
        UINT64 mt[kPassMax];
        bool ready = true;
        for (int i = 0; i < p.n && ready; ++i)
            ready = p.m[i].q && imm->GetData(p.m[i].q, &mt[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ready)
        {
            ++g_passUnread;
            continue;
        }
        any = true;
        UINT64 prev = t[f.passLead[k]];
        char key[96];
        for (int i = 0; i < p.n; ++i)
        {
            const PassMark& m = p.m[i];
            const double ms = mt[i] >= prev ? (mt[i] - prev) * toMs : 0.0;
            prev = mt[i] >= prev ? mt[i] : prev;
            if (m.depthOnly)
                snprintf(key, sizeof(key), "list %d pass %d: depth only %ux%u (format %u)", k, i, m.w, m.h, m.fmt);
            else
                snprintf(key, sizeof(key), "list %d pass %d: %u target%s %ux%u (format %u)", k, i, m.rt, m.rt == 1 ? "" : "s", m.w, m.h, m.fmt);
            PassAcc& a = g_passAcc[key];
            a.ms += ms;
            a.draws += m.draws;
            ++a.n;
        }
        snprintf(key, sizeof(key), "list %d: after its last bind / the list's own end", k);
        PassAcc& a = g_passAcc[key];
        a.ms += t[f.passEnd[k]] >= prev ? (t[f.passEnd[k]] - prev) * toMs : 0.0;
        ++a.n;
    }
    if (any)
        ++g_passFrames;
}

// A render target / depth target's size and format (texture 2D only).
void DescOfResource(ID3D11Resource* r, uint32_t* w, uint32_t* h, uint16_t* fmt)
{
    *w = *h = 0;
    *fmt = 0;
    if (!r)
        return;
    ID3D11Texture2D* t = nullptr;
    if (SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        *w = d.Width;
        *h = d.Height;
        *fmt = static_cast<uint16_t>(d.Format);
        t->Release();
    }
}

// The binding open in this scope list ends here: a timestamp on the recording context (SCOPE PASSES).
void PassMarkNow(ID3D11DeviceContext* c, Rec& r)
{
    if (r.passSet < 0 || !r.passOpen)
        return;
    PassSet& p = g_pass[r.passSet];
    if (p.n >= kPassMax)
        return;
    ID3D11Query* q = PassQuery();
    if (!q)
        return;
    c->End(q);
    PassMark& m = p.m[p.n++];
    m.q = q;
    m.w = r.passW;
    m.h = r.passH;
    m.fmt = r.passFmt;
    m.rt = r.passRt;
    m.depthOnly = r.passDepthOnly;
    m.draws = r.passDraws;
}

// The immediate context's order within a Present interval (its thread only; atomics for the Execute / Present thread pair).
std::atomic<bool> g_inPresentSide{false};
std::atomic<bool> g_sawMain{false}, g_secondAfterMain{false}; // this Present interval
std::atomic<bool> g_sawSecond{false};    // a second-output list ran since the last capture
std::atomic<bool> g_captured{false};     // a capture in this Present interval
std::atomic<long long> g_immSecondDraws{0}; // the immediate context's own draws into the second image (P2; lists' at Execute)
// SCOPE RENDER (2026-12-24): a scope-output list ran since the last scope capture (kept across a Present, as g_sawSecond: with the
// deferred present the next frame's O3 lists run before this Present and its switch after it)
std::atomic<bool> g_sawScope{false};

thread_local Rec t_execRec;
thread_local ID3D11CommandList* t_execList = nullptr;
thread_local bool t_execHave = false;

void ReleaseRingLocked()
{
    for (Frame& f : g_ring)
    {
        if (f.disjoint)
            f.disjoint->Release();
        f.disjoint = nullptr;
        for (ID3D11Query*& q : f.ts)
            if (q)
            {
                q->Release();
                q = nullptr;
            }
        FramePassesReleaseLocked(f); // (SCOPE PASSES)
        f.n = 0;
        f.state = 0;
        f.overflow = false;
    }
    {
        // (SCOPE PASSES: the old device's free queries go with it; a set still in flight keeps its own until it comes back)
        std::lock_guard<std::mutex> lock(g_passMutex);
        for (ID3D11Query* q : g_passFree)
            q->Release();
        g_passFree.clear();
    }
    g_cur = -1;
    g_next = 0;
    g_open.store(false, std::memory_order_relaxed);
}

void FailLocked(HRESULT hr)
{
    BPVR_ERROR("gpu time: queries could not be made (0x%08lX) -- off for this device", static_cast<unsigned long>(hr));
    snprintf(settings::gGpuTimeNote, sizeof(settings::gGpuTimeNote), "queries could not be made: off");
    g_failed = true;
    ReleaseRingLocked();
}

// Made on first use (a frame's stamps grow to what the game executes); false = failed, the ring released.
bool QueryLocked(ID3D11Query** q, D3D11_QUERY kind)
{
    if (*q)
        return true;
    D3D11_QUERY_DESC d{kind, 0};
    const HRESULT hr = g_dev ? g_dev->CreateQuery(&d, q) : E_FAIL;
    if (SUCCEEDED(hr) && *q)
        return true;
    *q = nullptr;
    FailLocked(hr);
    return false;
}

// A timestamp ending the current segment. The immediate context's own record since the previous one (its draws: a composite into
// the back buffer, say) is merged into this segment's meta and started again.
void Stamp(ID3D11DeviceContext* imm, uint8_t kind, const Rec* rec)
{
    if (!imm || !g_open.load(std::memory_order_relaxed))
        return;
    Meta m;
    m.kind = kind;
    if (rec)
    {
        m.view = FinalView(*rec);
        m.out = rec->out;
        m.flags = rec->flags;
    }
    Rec& ir = RecFor(imm);
    m.flags |= ir.flags;
    if (!m.view)
        m.view = FinalView(ir);
    if (!m.out)
        m.out = ir.out;
    ResetList(ir);
    std::lock_guard<std::mutex> lock(g_ringMutex);
    if (g_cur < 0 || imm != g_ringImm || g_failed)
        return;
    Frame& f = g_ring[g_cur];
    if (ExecuteSide(kind) && f.n >= kMaxStamps - kPresentReserve)
    {
        f.overflow = true; // (past the cap: lists aren't stamped; the frame's Tail becomes Overflow)
        return;
    }
    if (f.n >= kMaxStamps)
        return;
    if (kind == kTail && f.overflow)
        m.kind = kOverflow;
    if (!QueryLocked(&f.ts[f.n], D3D11_QUERY_TIMESTAMP))
        return;
    imm->End(f.ts[f.n]);
    f.meta[f.n] = m;
    ++f.n;
}

void OpenLocked(ID3D11DeviceContext* imm)
{
    Frame& f = g_ring[g_next];
    if (f.state == 2)
        ++g_win.dropped; // (still unread when its slot came round)
    FramePassesReleaseLocked(f); // (SCOPE PASSES: an unread frame's sets back to the pool)
    PassReclaimLocked();
    f.state = 0;
    f.n = 0;
    f.overflow = false;
    if (!QueryLocked(&f.disjoint, D3D11_QUERY_TIMESTAMP_DISJOINT) || !QueryLocked(&f.ts[0], D3D11_QUERY_TIMESTAMP))
        return;
    imm->Begin(f.disjoint);
    imm->End(f.ts[0]);
    f.meta[0] = Meta{};
    f.meta[0].kind = kBase;
    f.n = 1;
    f.state = 1;
    g_cur = g_next;
    g_next = (g_next + 1) % kRing;
    g_open.store(true, std::memory_order_relaxed);
}

void CloseLocked(ID3D11DeviceContext* imm, int method)
{
    if (g_cur < 0)
        return;
    Frame& f = g_ring[g_cur];
    imm->End(f.disjoint);
    f.state = 2;
    f.method = method < 0 || method > 5 ? 0 : method; // (FRAME-SEQUENTIAL, 2026-12-19: 4; both eyes per frame, 2026-12-20: 5)
    f.seq = g_presentSeq;
    if (f.overflow)
        ++g_win.capped;
    g_cur = -1;
    g_open.store(false, std::memory_order_relaxed);
}

// A segment's bucket; -1 = shared, placed by position (before / between / after the frame's view-tagged segments). Present-side
// kinds 1:1. Else: a back-buffer draw in it -> the 8K composites; by view; (2026-12-19 review) our second output's work without a
// view tag -> the right eye's (it exists only because the right eye has its own output); an untagged gap -> "gaps" (the immediate
// context's own work and GPU idle, never counted as shared); an untagged list (or the Overflow tail) -> shared.
int BucketOf(const Meta& m)
{
    switch (m.kind)
    {
    case kCapture: return kBCapture;
    case kCompose: return kBCompose;
    case kPasses: return kBPasses;
    case kPublish: return kBPublish;
    case kModOther: return kBOther;
    case kPresent: return kBPresent;
    default: break; // List, Lead, Gap, Tail, Overflow
    }
    if (m.flags & kFBackBuffer)
        return kBComposite;
    if (m.view == 3 || m.out == 3 || (m.flags & kFScopeImage)) // (SCOPE RENDER, 2026-12-24: its own term, never shared / left / right)
        return kBScope;
    if (m.view == 1)
        return kBLeft;
    if (m.view == 2 || m.out == 2)
        return kBRight;
    return GapKind(m.kind) ? kBGaps : -1;
}

// One read frame into the window: each segment into its bucket (BucketOf).
void AccumulateLocked(const Frame& f, const UINT64* t, UINT64 frequency)
{
    const double toMs = 1000.0 / static_cast<double>(frequency);
    int first = -1, last = -1;
    for (int i = 1; i < f.n; ++i)
    {
        const int b = BucketOf(f.meta[i]);
        if (b == kBLeft || b == kBRight)
        {
            if (first < 0)
                first = i;
            last = i;
        }
    }
    double ms[kBucketCount] = {};
    for (int i = 1; i < f.n; ++i)
    {
        const double d = t[i] > t[i - 1] ? static_cast<double>(t[i] - t[i - 1]) * toMs : 0.0;
        int b = BucketOf(f.meta[i]);
        if (b < 0)
            b = (first < 0 || i < first) ? kBBefore : i > last ? kBAfter : kBBetween;
        ms[b] += d;
        ms[kBFrame] += d;
    }
    if (ms[kBFrame] > 1000.0) // (a load / pause: not a frame)
    {
        ++g_win.dropped;
        return;
    }
    Acc& a = g_win.acc[f.method];
    ++a.frames;
    if (ms[kBScope] > 0.0)
        ++a.scopeFrames; // (SCOPE RENDER: a frame its view rendered in -- or one with only O3's output-level work: the line says)
    for (int b = 0; b < kBucketCount; ++b)
        a.ms[b] += ms[b];
}

void ReadBackLocked(ID3D11DeviceContext* imm)
{
    for (Frame& f : g_ring)
    {
        if (f.state != 2 || g_presentSeq - f.seq < kReadAge)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        HRESULT hr = imm->GetData(f.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE)
        {
            ++g_win.notReady;
            continue;
        }
        if (hr != S_OK || dj.Disjoint || !dj.Frequency || f.n < 2)
        {
            ++g_win.dropped;
            FramePassesReleaseLocked(f); // (SCOPE PASSES)
            f.state = 0;
            continue;
        }
        bool ready = true, bad = false;
        for (int i = 0; i < f.n && ready; ++i)
        {
            hr = imm->GetData(f.ts[i], &g_t[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr != S_OK)
            {
                ready = false;
                bad = hr != S_FALSE;
            }
        }
        if (bad)
        {
            ++g_win.dropped;
            FramePassesReleaseLocked(f); // (SCOPE PASSES)
            f.state = 0;
            continue;
        }
        if (!ready)
        {
            ++g_win.notReady;
            continue;
        }
        AccumulateLocked(f, g_t, dj.Frequency);
        PassAccumulateLocked(f, g_t, dj.Frequency, imm); // (SCOPE PASSES: the scope lists' own timestamps)
        FramePassesReleaseLocked(f);
        f.state = 0;
    }
}

// The swap chain's device and immediate context (identities; the device kept while our queries live on it). A new device: the
// old one's queries released, made again on the new one.
void AdoptDevice(IDXGISwapChain* sc)
{
    ID3D11Device* dev = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev)
        return;
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    if (imm)
        imm->Release(); // (identity: the device keeps its immediate context)
    g_imm.store(imm, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_ringMutex);
    if (dev == g_dev)
    {
        dev->Release();
        return;
    }
    if (g_dev)
    {
        BPVR_LOG("gpu time: the game's device changed (%p -> %p): the queries are made again", static_cast<void*>(g_dev), static_cast<void*>(dev));
        ReleaseRingLocked();
        g_dev->Release();
    }
    g_dev = dev; // (GetDevice's reference)
    g_ringImm = imm;
    g_failed = false;
}

void MaybeCapture(ID3D11DeviceContext* imm)
{
    if (!SecondOutputMethod(g_method.load(std::memory_order_relaxed)) || g_inPresentSide.load(std::memory_order_relaxed) ||
        !g_sawSecond.load(std::memory_order_relaxed))
        return;
    Stamp(imm, kGap, nullptr);
    vr::CaptureSecondImage(imm);
    Stamp(imm, kCapture, nullptr);
    g_sawSecond.store(false, std::memory_order_relaxed);
    g_captured.store(true, std::memory_order_relaxed);
}

// SCOPE RENDER (2026-12-24; scoperender.h): at the first main-output list (or back-buffer composite) after our scope output's lists, O3's
// image is final and nothing has redrawn it -- copied into the scope capture texture (bracketed as a capture: its cost is in "capture").
// Only a MAIN-output list triggers it, never O2's: with Stereo method 3 the order is O2, O3, main or O3, O2, main, and O2's lists of the
// next frame can run before this frame's Present (the deferred present) -- the main output's first list is after it.
void MaybeCaptureScope(ID3D11DeviceContext* imm)
{
    if (scoperender::LiveSize() <= 0 || g_inPresentSide.load(std::memory_order_relaxed) || !g_sawScope.load(std::memory_order_relaxed))
        return;
    Stamp(imm, kGap, nullptr);
    scoperender::CaptureAtSwitch(imm);
    Stamp(imm, kCapture, nullptr);
    g_sawScope.store(false, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_ringMutex);
    ++g_win.scopeCaptures;
}

void LogWindow(const Window& w, double secs)
{
    if (!settings::kLogGpuTime)
    {
        snprintf(settings::gGpuTimeNote, sizeof(settings::gGpuTimeNote), "off");
        // SCOPE RENDER (2026-12-24, review: the note below is only written past this return -- it stayed "-" with Log GPU time off)
        if (w.scopeLivePresents > 0 || scoperender::LiveSize() > 0)
            snprintf(settings::gScopeRenderGpuNote, sizeof(settings::gScopeRenderGpuNote), "turn on Log GPU time to measure");
        return;
    }
    int m = 0;
    for (int i = 1; i < 6; ++i)
        if (w.acc[i].frames > w.acc[m].frames)
            m = i;
    const Acc& a = w.acc[m];
    double v[kBucketCount] = {};
    for (int b = 0; b < kBucketCount; ++b)
        v[b] = a.frames ? a.ms[b] / a.frames : 0.0;
    const double shared = v[kBBefore] + v[kBBetween] + v[kBAfter];
    const double presentSide = v[kBCapture] + v[kBCompose] + v[kBPasses] + v[kBPublish] + v[kBOther] + v[kBPresent];
    const double eightK = v[kBComposite] + v[kBPublish] + v[kBPresent];
    const double copies = v[kBCapture] + v[kBCompose];
    // (FRAME-SEQUENTIAL, 2026-12-19: method 4 -- one view a frame, "view" as AER)
    // (FRAME-SEQUENTIAL, BOTH EYES PER FRAME, 2026-12-20: method 5 -- left in the main output, right in our second output)
    static const char* const kMethodNames[6] = {"flat", "two views in one image", "two images", "AER", "frame-sequential (no split screen)",
                                                "frame-sequential, both eyes per frame"};
    const bool twoEyes = m == 1 || m == 2 || m == 5;
    static int lines = 0;
    const LogLevel level = lines < 2000 ? LogLevel::Event : LogLevel::Detail;
    lines += 2;
    // (2026-12-19 review: "gaps" -- the immediate context's own untagged work and any GPU idle around the lists, the Lead / Gap /
    // Tail segments -- its own term, so shared and per-view hold list work only; high gaps = the CPU is the limit.)
    BPVR_LOG_AT(level,
                "gpu time (%.1f s, %s, %d frames timed, %d not ready, %d dropped): frame %.2f ms = shared %.2f (before the views %.2f, between "
                "%.2f, after %.2f) + %s %.2f + right %.2f + back-buffer composite lists %.2f + gaps %.2f (the immediate context's own work and "
                "GPU idle around the lists) + present side %.2f (capture %.2f, compose %.2f, passes %.2f, publish %.2f, other %.2f, Present "
                "%.2f); 8K-only %.2f, two-image copies %.2f",
                secs, kMethodNames[m], a.frames, w.notReady, w.dropped, v[kBFrame], shared, v[kBBefore], v[kBBetween], v[kBAfter],
                twoEyes ? "left" : "view", v[kBLeft], v[kBRight], v[kBComposite], v[kBGaps], presentSide, v[kBCapture], v[kBCompose],
                v[kBPasses], v[kBPublish], v[kBOther], v[kBPresent], eightK, copies);
    const double pf = w.presents ? static_cast<double>(w.presents) : 1.0;
    unsigned char deferredPresent = 0;
    game::Read(game::HostAddr(kDeferredPresentByte), &deferredPresent);
    long long overwritten = 0;
    {
        std::lock_guard<std::mutex> lock(g_listMutex);
        overwritten = g_listsOverwritten;
        g_listsOverwritten = 0;
    }
    // (P2. "its lists after the main output's": with the deferred present byte set the next frame's second-output lists run
    // before this Present, so every frame counts there -- expected, the capture still pairs the eyes; with it clear, any count
    // means the second output's lists interleave with the main output's and the capture may have come early.)
    char extra[128] = "";
    if (w.capped || overwritten)
        snprintf(extra, sizeof(extra), "; the %d-stamp cap reached in %d frames, %lld list records overwritten", kMaxStamps, w.capped, overwritten);
    BPVR_LOG_AT(level,
                "gpu time (%.1f s): lists a frame %.1f (left %.1f, right %.1f, untagged %.1f, composite %.1f), G-buffer binds a frame left %.2f "
                "right %.2f; tags: TAA lists %.2f a frame, the render-path view = the TAA run's view in %lld of %lld (%lld without a render-path "
                "view), output tag in %.0f%% of lists; second output: lists %.1f a frame, draws into its image %.2f a frame, its lists after "
                "the main output's in %d frames, capture at the switch %d of %d frames; deferred present byte %u%s",
                secs, w.lists / pf, w.listsLeft / pf, w.listsRight / pf, w.listsUntagged / pf, w.listsComposite / pf, w.gbLeft / pf,
                w.gbRight / pf, w.taaLists / pf, w.taaAgree, w.taaKnown, w.taaNoPath, w.lists ? 100.0 * w.outTagged / w.lists : 0.0,
                w.secondLists / pf, w.secondDraws / pf, w.secondAfterMain, w.captureFrames, w.twoImageFrames,
                static_cast<unsigned>(deferredPresent), extra);
    snprintf(settings::gGpuTimeNote, sizeof(settings::gGpuTimeNote), "frame %.1f ms: shared %.1f, L %.1f, R %.1f, 8K %.1f, gaps %.1f", v[kBFrame],
             shared, v[kBLeft], v[kBRight], eightK, v[kBGaps]);
    // SCOPE RENDER (2026-12-24; user: "would adding a render call at a low resolution keep the performance hit down"): the scope view's
    // GPU time -- per frame it rendered in (its lists' segments; output-level work of a skipped frame counts as such a frame too) and
    // averaged over every timed frame -- with the frame and the gaps beside it to compare with the setting off. Only while it ran.
    if (w.scopeLivePresents > 0 || a.scopeFrames > 0)
    {
        const double perScope = a.scopeFrames ? a.ms[kBScope] / a.scopeFrames : 0.0;
        static int scopeLines = 0;
        BPVR_LOG_AT(scopeLines++ < 360 ? LogLevel::Event : LogLevel::Detail,
                    "scope render gpu (%.1f s, %s): scope view %.2f ms per frame it ran in (%d of %d timed frames), %.2f ms a frame on average; "
                    "lists a frame %.2f, lists drawing into its image a frame %.2f; captures at the switch %lld in %d Presents with it live; frame %.2f ms, "
                    "gaps %.2f (CPU-bound when high); capture copies %.3f ms a frame",
                    secs, kMethodNames[m], perScope, a.scopeFrames, a.frames, v[kBScope], w.scopeLists / pf, w.scopeDraws / pf, w.scopeCaptures,
                    w.scopeLivePresents, v[kBFrame], v[kBGaps], v[kBCapture]);
        // SCOPE PASSES (2026-12-24): the costliest segments of the scope lists, per frame that had them (taken under the ring lock)
        std::map<std::string, PassAcc> passAcc;
        int passFrames = 0;
        long long passUnread = 0;
        {
            std::lock_guard<std::mutex> lock(g_ringMutex);
            passAcc.swap(g_passAcc);
            passFrames = g_passFrames;
            passUnread = g_passUnread;
            g_passFrames = 0;
            g_passUnread = 0;
        }
        if (passFrames > 0)
        {
            std::vector<std::pair<double, std::string>> top;
            double total = 0.0;
            for (const auto& kv : passAcc)
            {
                top.push_back({kv.second.ms, kv.first});
                total += kv.second.ms;
            }
            std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
            std::string text;
            char item[200];
            for (size_t i = 0; i < top.size() && i < 16; ++i)
            {
                const PassAcc& pa = passAcc[top[i].second];
                snprintf(item, sizeof(item), "%s%zu) %s, %.0f draws: %.3f ms", i ? "; " : "", i + 1, top[i].second.c_str(),
                         pa.n ? static_cast<double>(pa.draws) / pa.n : 0.0, top[i].first / passFrames);
                text += item;
            }
            static int passLines = 0;
            BPVR_LOG_AT(passLines++ < 360 ? LogLevel::Event : LogLevel::Detail,
                        "scope passes (%.1f s, %d frames read, %lld sets not ready with their frame, %lld lists without a set, %lld sets "
                        "reclaimed): %.2f ms of scope-list work a frame in %zu segments; the costliest per frame: %s",
                        secs, passFrames, passUnread, g_passNoSet.exchange(0), g_passReclaimed.exchange(0), total / passFrames, passAcc.size(),
                        text.c_str());
        }
        if (a.scopeFrames > 0)
            snprintf(settings::gScopeRenderGpuNote, sizeof(settings::gScopeRenderGpuNote), "GPU %.2f ms a scope frame (%d%% of frames)", perScope,
                     a.frames ? 100 * a.scopeFrames / a.frames : 0);
        else
            snprintf(settings::gScopeRenderGpuNote, sizeof(settings::gScopeRenderGpuNote), "no scope frames timed%s",
                     settings::kLogGpuTime ? "" : " (Log GPU time is off)");
    }
}

} // namespace

void NoteFrame(const FrameInfo& f)
{
    g_mainView.store(f.mainView, std::memory_order_relaxed);
    g_secondView.store(f.secondView, std::memory_order_relaxed);
    g_mainSr.store(f.mainSr, std::memory_order_relaxed);
    g_secondSr.store(f.secondSr, std::memory_order_relaxed);
    g_mainOutput.store(f.mainOutput, std::memory_order_relaxed);
    g_secondOutput.store(f.secondOutput, std::memory_order_relaxed);
    g_method.store(f.method, std::memory_order_relaxed);
}

void NoteSecondImage(ID3D11Resource* image) { g_secondImage.store(image, std::memory_order_relaxed); }

// (2026-12-25: the depth target is handed over in thread-locals for THIS bind only -- noted right before the OnSetTargets of the same
// call on the same thread; a note OnSetTargets didn't take, e.g. while the log toggled, is never used for a later bind.)
thread_local ID3D11DeviceContext* t_dsvCtx = nullptr;
thread_local ID3D11DepthStencilView* t_dsv = nullptr;
void NoteDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv)
{
    t_dsvCtx = c;
    t_dsv = dsv;
}

void OnSetTargets(ID3D11DeviceContext* c, unsigned count, ID3D11RenderTargetView* const* views)
{
    ID3D11DepthStencilView* const dsv = t_dsvCtx == c ? t_dsv : nullptr; // (this bind's depth target, if noted)
    t_dsvCtx = nullptr;
    t_dsv = nullptr;
    if (!c || !Active())
        return;
    Rec& r = RecFor(c);
    r.pendingDsv = dsv;
    r.rt0 = count && views && views[0] ? ResOf(views[0]) : nullptr;
    if (count >= 3 && views && vrs::IsGBufferTargets(count, views))
    {
        r.flags |= kFGBuffer;
        if (r.gbBinds < 0xFFFF)
            ++r.gbBinds;
    }
    if (!r.tagged)
        Tag(r);
    // SCOPE PASSES (2026-12-24): in a scope list on a recording (deferred) context, this bind ends the binding open before it
    if (c != g_imm.load(std::memory_order_relaxed) && (r.out == 3 || r.pathView == 3) && PassWanted())
    {
        if (r.passSet < 0)
            r.passSet = static_cast<int16_t>(PassAlloc());
        if (r.passSet >= 0)
        {
            PassMarkNow(c, r);
            r.passOpen = true;
            r.passDraws = 0;
            r.passRt = static_cast<uint8_t>(count > 8 ? 8 : count);
            r.passDepthOnly = !(count && views && views[0]);
            // (2026-12-25, live crash: r.rt0 comes from ResOf's per-thread cache -- an IDENTITY only: a view freed and another made at
            // its address returns the old, possibly freed resource, and QueryInterface on it faulted (dxgi.dll+0x20BE5E). The size is
            // asked of the live view / depth view being bound, which hold their resources for this call.)
            ID3D11Resource* res = nullptr;
            if (!r.passDepthOnly)
                views[0]->GetResource(&res);
            else if (r.pendingDsv)
                r.pendingDsv->GetResource(&res);
            DescOfResource(res, &r.passW, &r.passH, &r.passFmt);
            if (res)
                res->Release();
        }
    }
    r.pendingDsv = nullptr;
}

void OnDraw(ID3D11DeviceContext* c, unsigned /*count*/)
{
    if (!c || !Active())
        return;
    Rec& r = RecFor(c);
    if (r.passOpen && r.passDraws < 0xFFFF)
        ++r.passDraws; // (SCOPE PASSES)
    const bool intoBack = r.rt0 && r.rt0 == g_backBuffer.load(std::memory_order_relaxed);
    // TWO IMAGES: a back-buffer composite on the immediate context itself is a switch to the main output too -- the capture
    // before it (its Gap stamp takes the immediate context's work so far, so this draw's own tags come after it).
    if (intoBack && c == g_imm.load(std::memory_order_relaxed))
    {
        MaybeCapture(c);
        MaybeCaptureScope(c); // (SCOPE RENDER, 2026-12-24: a back-buffer composite is after O3's lists too)
    }
    if (!r.tagged)
        Tag(r);
    TaaCheck(r);
    // SCOPE RENDER (2026-12-24): a draw into O3's image (a list's, counted at its Execute; the immediate context's own re-arms the capture)
    ID3D11Resource* const scopeImage = scoperender::ImageIdentity();
    if (scopeImage && r.rt0 == scopeImage)
    {
        r.flags |= kFScopeImage;
        if (c == g_imm.load(std::memory_order_relaxed))
            g_sawScope.store(true, std::memory_order_relaxed);
    }
    if (intoBack)
        r.flags |= kFBackBuffer;
    else if (r.rt0 && r.rt0 == g_secondImage.load(std::memory_order_relaxed))
    {
        r.flags |= kFSecondImage;
        if (r.secondDraws < 0xFFFF)
            ++r.secondDraws;
        if (c == g_imm.load(std::memory_order_relaxed))
        {
            // (2026-12-19 review, d3d #3) A write into the second image on the immediate context itself (an output-level composite,
            // spec 4.4): as a second-output list's, it re-arms the capture -- the next main-output list or back-buffer draw captures
            // again, after this write (the latest capture wins) -- and is counted for P2 (a list's draws are counted at its Execute).
            if (g_sawMain.load(std::memory_order_relaxed))
                g_secondAfterMain.store(true, std::memory_order_relaxed);
            g_sawSecond.store(true, std::memory_order_relaxed);
            g_immSecondDraws.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void OnFinish(ID3D11DeviceContext* c, ID3D11CommandList* list)
{
    if (!c || !list || !Active())
        return;
    Rec& r = RecFor(c);
    // (2026-12-19 review, d3d #5; spec 4.3) Only a list never tagged (no bind or draw: copies, dispatches) is tagged here. A list
    // whose first bind found no view keeps that: R is one object, and at Finish it holds whatever view another job thread draws.
    if (!r.tagged)
        Tag(r);
    PassMarkNow(c, r); // (SCOPE PASSES: the last binding ends with the list; the set goes with it to its Execute)
    ListPut(list, r);
    ResetList(r); // (rt0 kept: a list finished with its state restored goes on with the same target)
}

void BeforeExecute(ID3D11DeviceContext* immediate, ID3D11CommandList* list)
{
    t_execList = list;
    t_execHave = false;
    if (!immediate || !list)
        return;
    // (the game's immediate context only: the hooked code is shared by every device's contexts -- the SteamVR worker's included)
    if (Active() && immediate == g_imm.load(std::memory_order_relaxed))
    {
        t_execHave = ListTake(list, &t_execRec);
        // TWO IMAGES: the first main-output list (or a back-buffer composite) after our second output's lists -- its image is final
        // now and nothing has redrawn it: copied into the hold before this list (and before DLSS's work for it). The flag that a
        // second-output list ran is cleared only by a capture (not at Present): with the deferred present (GRB.exe+59B8312 set) the
        // window output presents in the NEXT frame's PreRenderer, after that frame's second-output lists, so the switch from frame
        // N's second-output lists to its main lists lies across Present N-1 -- the capture there is Present N's right eye.
        if (t_execHave && (t_execRec.out == 1 || (t_execRec.flags & kFBackBuffer)))
        {
            MaybeCapture(immediate);
            MaybeCaptureScope(immediate); // (SCOPE RENDER, 2026-12-24: O3's image, the same switch)
        }
    }
    // (2026-12-19 review, d3d #4) The Lead timestamp: what ran since the previous one (the immediate context's own work, GPU idle)
    // ends here, so the List segment AfterExecute closes is the list alone (with DLSS's work for it). Nothing when no frame is open
    // or on another device's immediate context (Stamp).
    Stamp(immediate, kLead, nullptr);
}

void AfterExecute(ID3D11DeviceContext* immediate, ID3D11CommandList* list)
{
    if (!immediate)
        return;
    const bool have = t_execList == list && t_execHave;
    const Rec rec = have ? t_execRec : Rec{};
    t_execList = nullptr;
    t_execHave = false;
    Stamp(immediate, kList, &rec); // (nothing when no frame is open, or on another device's immediate context)
    // SCOPE PASSES: the list's timestamp set onto the open frame, between this list's Lead and List stamps -- else back to the pool
    if (rec.passSet >= 0)
    {
        std::lock_guard<std::mutex> lock(g_ringMutex);
        bool attached = false;
        if (g_cur >= 0 && immediate == g_ringImm)
        {
            Frame& f = g_ring[g_cur];
            if (f.state == 1 && f.n >= 2 && f.meta[f.n - 1].kind == kList && f.meta[f.n - 2].kind == kLead && f.nPass < kPassPerFrame &&
                g_pass[rec.passSet].n > 0)
            {
                f.passSet[f.nPass] = rec.passSet;
                f.passLead[f.nPass] = f.n - 2;
                f.passEnd[f.nPass] = f.n - 1;
                ++f.nPass;
                g_pass[rec.passSet].attached = true;
                attached = true;
            }
        }
        if (!attached)
            PassRelease(rec.passSet);
    }
    if (!Active() || immediate != g_imm.load(std::memory_order_relaxed))
        return;
    const bool isSecond = rec.out == 2 || (rec.flags & kFSecondImage);
    const bool isMain = rec.out == 1 || (rec.flags & kFBackBuffer);
    if (isSecond)
    {
        if (g_sawMain.load(std::memory_order_relaxed))
            g_secondAfterMain.store(true, std::memory_order_relaxed);
        g_sawSecond.store(true, std::memory_order_relaxed);
    }
    if (isMain)
        g_sawMain.store(true, std::memory_order_relaxed);
    const uint8_t v = FinalView(rec);
    // SCOPE RENDER (2026-12-24): our scope output's list (by its output tag, its view's, or a draw into its image) -- the capture waits
    // for the next main-output list
    const bool isScope = rec.out == 3 || v == 3 || (rec.flags & kFScopeImage);
    if (isScope)
        g_sawScope.store(true, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_ringMutex);
    Window& w = g_win;
    ++w.lists;
    if (rec.flags & kFBackBuffer)
        ++w.listsComposite;
    else if (v == 1)
        ++w.listsLeft;
    else if (v == 2)
        ++w.listsRight;
    else
        ++w.listsUntagged;
    if (v == 1)
        w.gbLeft += rec.gbBinds;
    else if (v == 2)
        w.gbRight += rec.gbBinds;
    if (rec.flags & kFTaa)
        ++w.taaLists;
    if (rec.taaView)
    {
        ++w.taaKnown;
        if (!rec.pathView)
            ++w.taaNoPath;
        else if (rec.pathView == rec.taaView)
            ++w.taaAgree;
    }
    if (rec.out)
        ++w.outTagged;
    if (isSecond)
        ++w.secondLists;
    w.secondDraws += rec.secondDraws;
    if (isScope)
        ++w.scopeLists;
    if (rec.flags & kFScopeImage)
        ++w.scopeDraws; // (lists that drew into O3's image)
}

void OnPresentStart(IDXGISwapChain* sc)
{
    if (!sc || (!Active() && !g_open.load(std::memory_order_relaxed)))
        return;
    AdoptDevice(sc);
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) && back)
    {
        g_backBuffer.store(back, std::memory_order_relaxed); // (identity, compared with render target 0's resource)
        back->Release();
    }
    Stamp(g_imm.load(std::memory_order_relaxed), kTail, nullptr);
    g_inPresentSide.store(true, std::memory_order_relaxed);
}

void Mark(ID3D11DeviceContext* immediate, MarkKind m)
{
    Stamp(immediate, m == kMarkCompose ? kCompose : m == kMarkPasses ? kPasses : kPublish, nullptr);
}

void OnPresentModDone(IDXGISwapChain* /*sc*/) { Stamp(g_imm.load(std::memory_order_relaxed), kModOther, nullptr); }

void OnPresentEnd(IDXGISwapChain* /*sc*/)
{
    ID3D11DeviceContext* const imm = g_imm.load(std::memory_order_relaxed);
    const int method = g_method.load(std::memory_order_relaxed);
    Stamp(imm, kPresent, nullptr);
    const unsigned long long now = GetTickCount64();
    Window done;
    double secs = 0.0;
    bool haveWindow = false;
    {
        std::lock_guard<std::mutex> lock(g_ringMutex);
        ++g_presentSeq;
        const bool ours = imm && imm == g_ringImm;
        if (ours)
        {
            CloseLocked(imm, method);
            ReadBackLocked(imm);
        }
        ++g_win.presents;
        g_win.secondDraws += g_immSecondDraws.exchange(0, std::memory_order_relaxed);
        if (g_secondAfterMain.load(std::memory_order_relaxed))
            ++g_win.secondAfterMain;
        if (SecondOutputMethod(method))
        {
            ++g_win.twoImageFrames;
            if (g_captured.load(std::memory_order_relaxed))
                ++g_win.captureFrames;
        }
        if (scoperender::LiveSize() > 0)
            ++g_win.scopeLivePresents; // (SCOPE RENDER, 2026-12-24)
        if (ours && settings::kLogGpuTime && !g_failed && g_dev)
        {
            static bool announced = false;
            if (!announced)
            {
                announced = true;
                BPVR_LOG("gpu time: on -- a timestamp after every command list on the immediate context and around the mod's Present-side "
                         "work, read 3 frames later without waiting; lists tagged by the render path's view / output (R = "
                         "[[GRB.exe+5A4FE08]+0x10] +0xB58 / +0xB50) and the TAA run's view");
            }
            OpenLocked(imm);
        }
        if (!g_winStart)
            g_winStart = now;
        if (now - g_winStart >= kLogEveryMs)
        {
            done = g_win;
            g_win = Window{};
            secs = static_cast<double>(now - g_winStart) / 1000.0;
            g_winStart = now;
            haveWindow = true;
        }
    }
    g_inPresentSide.store(false, std::memory_order_relaxed);
    g_sawMain.store(false, std::memory_order_relaxed);
    g_secondAfterMain.store(false, std::memory_order_relaxed);
    g_captured.store(false, std::memory_order_relaxed);
    if (!SecondOutputMethod(method))
        g_sawSecond.store(false, std::memory_order_relaxed); // (kept across the Present in two images: see BeforeExecute)
    if (scoperender::LiveSize() <= 0)
        g_sawScope.store(false, std::memory_order_relaxed); // (SCOPE RENDER: kept across the Present while live, as g_sawSecond)
    static unsigned long long nextRtvClear = 0;
    if (now >= nextRtvClear)
    {
        nextRtvClear = now + kRtvClearMs;
        g_rtvGen.fetch_add(1, std::memory_order_relaxed);
    }
    if (haveWindow)
        LogWindow(done, secs);
}

} // namespace bpvr::prof
