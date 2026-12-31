#include "taa.h"

#include "game.h"
#include "log.h"
#include "settings.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

// TAA HISTORY PER EYE (2026-11-25, static; untested live).
// The TAA is a post-process effect object: class vtable GRB.exe+4A57D78, 0x560 bytes, made by GRB.exe+36F5640 and
// kept at +0x20 of the post-process owner (vtable GRB.exe+4A57B40). Slots:
//  - 3 run (GRB.exe+36FB850 -> GRB.exe+3708F10);
//  - 8 per-view setup: the view's jitter flags +0x97 / +0x95 (GRB.exe+3716630);
//  - 9 history check (GRB.exe+37193B0): (re)makes its four history textures whenever the target's size differs.
// Its per-frame state sits in one block, +0x190 .. +0x2E0 (up to the constant-buffer helper object at +0x2E0):
//  - mode +0x190, the "history invalid" flag +0x19C, size-derived terms +0x1A0..;
//  - the previous camera +0x1F0 (written from the view's pose at the end of each run);
//  - history colour / alpha textures +0x270 / +0x280 / +0x290 / +0x2A0 (0x10-byte handles);
//  - the ping-pong index +0x2D0 (flipped on every run).
// One object serves both of our views (one per output, it seems), so each eye reprojected the other eye's previous
// camera and read the other eye's history: the translucent sideways copies. The 2-rows-shorter right eye stopped that
// only because slot 9 then remade the textures (and flagged a reset) on every view: no history, so no AA and the
// jitter left visible, as seen live.
// Fix (kTaaPerEyeHistory): a shadow vtable on each TAA object (a data pointer, no code patched). Slots 3, 8 and 9
// first swap in the calling view's own copy of the block (the view through the render context's +0x100 getter); a view
// the object hasn't served yet starts with empty history handles and the reset flag, so slot 9 makes it its own
// textures. A copy unused for over half a second is swapped back in with the reset flag (no stale history).

namespace bpvr::taa {
namespace {

using namespace bpvr::game;

constexpr uintptr_t kTaaVtable = 0x4A57D78;     // TAA class vtable (10 slots)
constexpr uintptr_t kTaaCbHelperVt = 0x4A57D70; // embedded at +0x2E0
constexpr uintptr_t kTaaCbHelperVt2 = 0x45E1108; // embedded at +0x470
constexpr int kTaaSlots = 10;
constexpr uintptr_t kStateBegin = 0x190, kStateSize = 0x150; // +0x190 .. +0x2E0
constexpr uintptr_t kHistoryHandles = 0x270, kHistorySize = 0x40, kResetFlag = 0x19C;
constexpr int kMaxObjects = 4, kMaxViews = 4;

using Slot3Fn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Slot8Fn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using Slot9Fn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t);
using GetViewFn = uintptr_t (*)(uintptr_t);

struct ViewState
{
    uintptr_t view = 0;
    bool valid = false;
    unsigned long long lastUse = 0;
    unsigned char state[kStateSize];
};

struct TaaObject
{
    uintptr_t object = 0;
    uintptr_t current = 0; // the view whose state is in the object
    ViewState views[kMaxViews];
    std::atomic<long long> swaps{0}, fresh{0}, runs{0};
    // TWO IMAGES (2026-12-19; HookOutputTaa): our second output's TAA object, hooked without a scan. Left out of OnStereoFrame's
    // "is any of ours still hooked" test, so a rebuilt main TAA object is still searched for while this one stays hooked.
    std::atomic<bool> direct{false};
};

TaaObject g_objects[kMaxObjects];
std::atomic<int> g_objectCount{0};
uintptr_t g_shadow[1 + kTaaSlots] = {};
Slot3Fn g_orig3 = nullptr;
Slot8Fn g_orig8 = nullptr;
Slot9Fn g_orig9 = nullptr;
std::atomic<bool> g_scanning{false};
unsigned long long g_lastScan = 0;
// SCAN BACKOFF (2026-12-15, review TAA-1: with nothing hooked -- AA off, or a fifth object the full table couldn't take --
// a 13 GB / 7 s memory scan repeated every 30 s for the rest of the session). A scan that hooks nothing doubles the wait
// before the next one (30 s .. 5 min); one that hooks an object sets it back to 30 s.
std::atomic<unsigned long long> g_scanEveryMs{30000};

// (TAA-1) An entry's per-view state forgotten: a new object in it (a reused entry, or the same address made again) must not
// get the old object's history handles. Only for an entry whose object doesn't carry our vtable (no Hook call reaches it).
void ResetEntry(TaaObject& t, uintptr_t object)
{
    t.current = 0;
    for (ViewState& v : t.views)
    {
        v.view = 0;
        v.valid = false;
        v.lastUse = 0;
    }
    t.swaps.store(0, std::memory_order_relaxed);
    t.fresh.store(0, std::memory_order_relaxed);
    t.runs.store(0, std::memory_order_relaxed);
    t.direct.store(false, std::memory_order_relaxed);
    t.object = object;
}

TaaObject* Find(uintptr_t object)
{
    const int n = g_objectCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_objects[i].object == object)
            return &g_objects[i];
    return nullptr;
}

uintptr_t ViewOf(uintptr_t context)
{
    __try
    {
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(context);
        return reinterpret_cast<GetViewFn>(*reinterpret_cast<const uintptr_t*>(vt + 0x100))(context);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

// ALTERNATING EYE (one view renders both eyes in turn; stereo.cpp). Its right-eye frames get their own TAA key, and so
// their own history. The callback records each eye's frame (NoteAerFrame): the position it was rendered at, and its
// current and previous-render blocks. At TAA time a frame's eye is read from the scene renderer's copy of the pose it
// was rendered with (sr+0x80 position floats), not from the latest callback, so a TAA run that lands after the next
// callback still gets its own eye.
// Previous frame (2026-11-25, second draft live): writing the same eye's previous render into the view's previous
// blocks for the WHOLE frame made meshes flicker constantly. The game's occlusion reprojects the last frame's depth
// (the other eye's) with those blocks, so they must stay the game's. Only the TAA run gets the eye's own previous
// render (+0x8B0 pose, +0x900 projection), put back afterwards. With the other eye's previous data the TAA ghosted
// (mode 0) or threw its history away (mode 2: sharper, no ghosting).
std::atomic<uintptr_t> g_altView{0};
std::atomic<int> g_altEye{0};

struct AerEye
{
    bool valid = false, havePrev = false;
    unsigned long long ms = 0;
    float pos[3] = {};
    unsigned char curPose[0x50], cur790[0x50], cur5f0[0x80], cur4b0[0x50], cur5a0[0x50];
    unsigned char prevPose[0x50], prev790[0x50], prev4b0[0x50], prev5a0[0x50];
};
AerEye g_aer[2];
std::mutex g_aerMutex;
std::atomic<long long> g_aerRuns{0}, g_aerEyeAgrees{0}, g_aerOverlap{0}, g_aerPatched{0}, g_aerNoPrev{0};

// The eye an alternating view's current frame was rendered as; -1 when its rendered position matches neither record.
int EyeOfFrame(uintptr_t view)
{
    uintptr_t sr = 0;
    float snap[3];
    if (!Read(view + 0xA40, &sr) || !sr || !ReadBytes(sr + 0x80, snap, sizeof(snap)))
        return -1;
    std::lock_guard<std::mutex> lock(g_aerMutex);
    for (int e = 0; e < 2; ++e)
        if (g_aer[e].valid && memcmp(g_aer[e].pos, snap, sizeof(snap)) == 0)
            return e;
    return -1;
}

uintptr_t KeyOf(uintptr_t view)
{
    if (!view || view != g_altView.load(std::memory_order_relaxed))
        return view;
    int eye = EyeOfFrame(view);
    if (eye < 0)
        eye = g_altEye.load(std::memory_order_relaxed);
    return eye == 1 ? (view ^ 1) : view;
}

struct Patch
{
    uintptr_t at = 0;
    size_t size = 0;
    unsigned char original[0x80];
    unsigned char ours[0x80];
};

void Apply(Patch& p, uintptr_t at, const void* data, size_t size)
{
    p.at = at;
    p.size = size;
    memcpy(p.ours, data, size);
    if (!ReadBytes(at, p.original, size) || !WriteBytes(at, data, size))
        p.at = 0;
}

void Undo(const Patch& p)
{
    unsigned char now[0x80];
    if (p.at && ReadBytes(p.at, now, p.size) && memcmp(now, p.ours, p.size) == 0)
        WriteBytes(p.at, p.original, p.size); // only if nothing wrote it meanwhile
}

ViewState* SlotFor(TaaObject& t, uintptr_t view, bool create)
{
    ViewState* free = nullptr;
    ViewState* oldest = nullptr;
    for (ViewState& v : t.views)
    {
        if (v.view == view)
            return &v;
        if (!v.view && !free)
            free = &v;
        if (v.view && v.view != t.current && (!oldest || v.lastUse < oldest->lastUse))
            oldest = &v;
    }
    if (!create)
        return nullptr;
    ViewState* s = free ? free : oldest; // an evicted view's textures stay alive (rare: more than 4 views)
    if (!s)
        return nullptr;
    s->view = view;
    s->valid = false;
    return s;
}

// Render thread, inside the TAA's own calls: the object then holds this view's state.
void SwapTo(uintptr_t object, uintptr_t view)
{
    if (!settings::kTaaPerEyeHistory || !view)
        return;
    TaaObject* t = Find(object);
    if (!t || view == t->current)
        return;
    unsigned char* state = reinterpret_cast<unsigned char*>(object + kStateBegin);
    const unsigned long long now = GetTickCount64();
    if (!t->current)
    {
        t->current = view; // the first view after install keeps what the object has
        if (ViewState* s = SlotFor(*t, view, true))
            s->lastUse = now;
        return;
    }
    if (ViewState* cur = SlotFor(*t, t->current, true))
    {
        memcpy(cur->state, state, kStateSize);
        cur->valid = true;
        cur->lastUse = now;
    }
    ViewState* next = SlotFor(*t, view, true);
    if (next && next->valid)
    {
        memcpy(state, next->state, kStateSize);
        if (now - next->lastUse > 500)
            state[kResetFlag - kStateBegin] = 1; // not rendered for a while: don't blend a stale history
    }
    else
    {
        // A view this object hasn't served yet: its own textures (slot 9 makes them for empty handles), reset.
        memset(state + (kHistoryHandles - kStateBegin), 0, kHistorySize);
        state[kResetFlag - kStateBegin] = 1;
        t->fresh.fetch_add(1, std::memory_order_relaxed);
    }
    if (next)
        next->lastUse = now;
    t->current = view;
    t->swaps.fetch_add(1, std::memory_order_relaxed);
}

// PER-EYE COUNTS (2026-11-25): TAA calls per view, slot 2 ("enabled") results and runs, logged every 10 s.
// Live findings:
//  - normal stereo: both eyes run TAA every frame, and the live view's current and previous poses at each run were
//    always the ones the frame was rendered with (scene renderer copy sr+0x50 / sr+0x80). So the head-turn shimmer
//    is NOT a stale-pose race; a "rendered poses" fix built on that idea never engaged and was removed;
//  - alternating eye: on right frames (main view skipped) the TAA isn't called at all for the right view.
struct ViewDiag
{
    uintptr_t view = 0;
    std::atomic<long long> enabled{0}, disabled{0}, runs{0}, resets{0}; // (resets: the history-invalid flag set as the run starts)
};
ViewDiag g_diag[4];
std::mutex g_diagMutex;

ViewDiag* DiagFor(uintptr_t view)
{
    if (!view)
        return nullptr;
    std::lock_guard<std::mutex> lock(g_diagMutex);
    for (ViewDiag& d : g_diag)
        if (d.view == view)
            return &d;
    for (ViewDiag& d : g_diag)
        if (!d.view)
        {
            d.view = view;
            return &d;
        }
    return nullptr;
}

using Slot2Fn = uintptr_t (*)(uintptr_t, uintptr_t);
Slot2Fn g_orig2 = nullptr;

// TAA JITTER CHECK (2026-12-18; the stereo clarity analysis: "nothing checks that the baked jitter == the TAA's un-jitter").
// Why: the projection's jitter is added at UpdateMatrices (GRB.exe+605280; the mod's own call on the game thread, and the scene
// setup GRB.exe+4D7070 calls UpdateMatrices again before copying the projection into the scene renderer), while the TAA's
// SubPixelJitter (the getter GRB.exe+611D50), its +0x900 re-jitter and the pass constants' previous matrices read the LIVE
// counter [[GRB.exe+59B8318]+0xF0]+0x2C when the TAA records. If the two differ, the TAA un-jitters by the wrong offset and the
// image shimmers. What (read only): Hook3 notes, per thread for the length of the game's run, the run's view, the jitter the
// frame was RENDERED with -- the scene renderer's copy of the projection (sr = [view+0xA40]; sr+0x90..+0xBF = view +0x480..+0x4AF,
// the projection block's rows 0-2: its row 2 x / y = sr+0xB0 / +0xB4, the off-centre terms the jitter is added to) minus the
// unjittered ones (view +0x790 +0x40: the copy UpdateMatrices takes before the jitter; in two-view each view's off-centre is
// constant; in AER the eye's own record, NoteAerFrame, for the eye the scene renderer's pose copy says was rendered) -- and the
// counter. aerconst.cpp's TaaUpload (the TAA constants written on the same thread inside the run) compares it with
// SubPixelJitter. How verified: the 10 s "TAA jitter check" line (untested in game).
constexpr uintptr_t kSrProjRow2 = 0xB0;
struct RunRecord
{
    bool active = false;
    RunJitter j;
};
thread_local RunRecord t_run;
std::atomic<unsigned long long> g_runSeq{0};
bool ReadJitterCounter(uint32_t* out); // (below)

uintptr_t Hook2(uintptr_t self, uintptr_t context)
{
    const uintptr_t r = g_orig2(self, context);
    if (ViewDiag* d = DiagFor(KeyOf(ViewOf(context))))
        ((r & 0xFF) ? d->enabled : d->disabled).fetch_add(1, std::memory_order_relaxed);
    return r;
}

uintptr_t Hook3(uintptr_t self, uintptr_t a2, uintptr_t context, uintptr_t a4, uintptr_t a5)
{
    const uintptr_t raw = ViewOf(context);
    const uintptr_t view = KeyOf(raw);
    SwapTo(self, view);
    if (TaaObject* t = Find(self))
        t->runs.fetch_add(1, std::memory_order_relaxed);
    if (ViewDiag* d = DiagFor(view))
        d->runs.fetch_add(1, std::memory_order_relaxed);
    // (2026-12-10, user: "AA is not working in AER, only in stereo") Whether this run starts with its history thrown away
    // (the reset flag, after the swap to this view's own state), and every 5 s the counts per view / eye key.
    {
        unsigned char reset = 0;
        if (Read(self + kResetFlag, &reset) && reset)
            if (ViewDiag* d = DiagFor(view))
                d->resets.fetch_add(1, std::memory_order_relaxed);
        static unsigned long long nextLog = 0;
        static int lines = 0;
        const unsigned long long now = GetTickCount64();
        if (now >= nextLog && lines < 60)
        {
            nextLog = now + 5000;
            ++lines;
            char buf[512];
            int at = 0;
            std::lock_guard<std::mutex> lock(g_diagMutex);
            for (ViewDiag& d : g_diag)
                if (d.view && at < 400)
                    at += snprintf(buf + at, sizeof(buf) - at, " | key %p%s: %lld runs, %lld history resets, enabled %lld / off %lld",
                                   reinterpret_cast<void*>(d.view), (d.view & 1) ? " (right eye of the alternating view)" : "", d.runs.exchange(0),
                                   d.resets.exchange(0), d.enabled.exchange(0), d.disabled.exchange(0));
            buf[at] = 0;
            BPVR_LOG("TAA (5 s)%s | alternating: %lld runs, eye agreed %lld, own previous frame %lld, none yet %lld, overlap %lld", buf,
                     g_aerRuns.exchange(0), g_aerEyeAgrees.exchange(0), g_aerPatched.exchange(0), g_aerNoPrev.exchange(0), g_aerOverlap.exchange(0));
        }
    }
    Patch patches[3];
    bool aerRun = false, aerUnjValid = false; // (TAA JITTER CHECK: the AER frame's eye's own unjittered off-centre)
    float aerUnj[2] = {};
    int aerEye = -1;                                  // (2026-12-18, DLSS IN AER: what this run was taken as -- RunJitter's
    bool aerEyeDetected = false, aerOwnPrev = false;  //  aer / eye / eyeDetected / ownPrev, read by dlss.cpp; nothing else)
    if (raw && raw == g_altView.load(std::memory_order_relaxed))
    {
        // Alternating eye: the reprojection gets this eye's previous render (and, if the view already holds the next
        // frame, this frame's current inverse view-projection).
        g_aerRuns.fetch_add(1, std::memory_order_relaxed);
        const int detected = EyeOfFrame(raw);
        const int eye = detected >= 0 ? detected : g_altEye.load(std::memory_order_relaxed);
        if (detected == g_altEye.load(std::memory_order_relaxed))
            g_aerEyeAgrees.fetch_add(1, std::memory_order_relaxed);
        AerEye rec;
        {
            std::lock_guard<std::mutex> lock(g_aerMutex);
            rec = g_aer[eye & 1];
        }
        aerRun = true;
        aerEye = eye & 1;
        aerEyeDetected = detected >= 0;
        if (detected >= 0 && rec.valid)
        {
            memcpy(aerUnj, rec.cur790 + 0x40, sizeof(aerUnj));
            aerUnjValid = true;
        }
        if (rec.valid && rec.havePrev)
        {
            Apply(patches[0], raw + 0x8B0, rec.prevPose, sizeof(rec.prevPose));
            Apply(patches[1], raw + 0x900, rec.prev790, sizeof(rec.prev790));
            aerOwnPrev = patches[0].at && patches[1].at; // (Apply clears .at when its read or write failed)
            unsigned char live[0x50];
            if (ReadBytes(raw + 0xE0, live, sizeof(live)) && memcmp(live, rec.curPose, sizeof(live)) != 0)
            {
                Apply(patches[2], raw + 0x5F0, rec.cur5f0, sizeof(rec.cur5f0));
                g_aerOverlap.fetch_add(1, std::memory_order_relaxed);
            }
            g_aerPatched.fetch_add(1, std::memory_order_relaxed);
        }
        else
            g_aerNoPrev.fetch_add(1, std::memory_order_relaxed);
    }
    // TAA JITTER CHECK (above): this run's rendered jitter, for the TAA constants written inside the game's run on this thread.
    {
        RunJitter j;
        j.view = raw;
        j.seq = g_runSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        uintptr_t sr = 0;
        float rendered[2] = {}, unjittered[2] = {};
        bool haveUnj = false;
        if (raw && Read(raw + 0xA40, &sr) && sr && ReadBytes(sr + kSrProjRow2, rendered, sizeof(rendered)))
        {
            if (aerRun)
            {
                haveUnj = aerUnjValid;
                memcpy(unjittered, aerUnj, sizeof(unjittered));
                if (!haveUnj)
                    j.why = 2;
            }
            else
                haveUnj = ReadBytes(raw + 0x790 + 0x40, unjittered, sizeof(unjittered));
        }
        if (!haveUnj && !j.why)
            j.why = 1;
        if (haveUnj && std::isfinite(rendered[0]) && std::isfinite(rendered[1]) && std::isfinite(unjittered[0]) && std::isfinite(unjittered[1]))
        {
            j.ndc[0] = rendered[0] - unjittered[0];
            j.ndc[1] = rendered[1] - unjittered[1];
            j.haveNdc = true;
        }
        else if (!j.why)
            j.why = 1;
        j.haveCounter = ReadJitterCounter(&j.counter);
        j.aer = aerRun; // (2026-12-18, DLSS IN AER: the run's eye side as taken above)
        j.eye = aerEye;
        j.eyeDetected = aerEyeDetected;
        j.ownPrev = aerOwnPrev;
        t_run.j = j;
        t_run.active = true;
    }
    const uintptr_t r = g_orig3(self, a2, context, a4, a5);
    t_run.active = false;
    for (const Patch& p : patches)
        Undo(p);
    return r;
}

// TAA JITTER (2026-12-17; wf5 aerTemp B / A2 / B2 with its check). The projection's jitter (UpdateMatrices, through
// GRB.exe+605280) and the TAA's SubPixelJitter (the getter GRB.exe+611D50) both index a table by the global frame counter
// [[GRB.exe+59B8318]+0xF0]+0x2C masked by the view's pattern +0x95 (the jitter on: +0x97): 1-4 Halton 4 / 8 / 16 / 32
// (built by GRB.exe+713990), 5 two samples (GRB.exe+5267A98), 6 four (+5267AA8), 7 eight (+5267AD0), 8 sixteen (+5267B10).
// This object's per-view setup (slot 8, GRB.exe+3716630) writes +0x97 = 0, then +0x95 = the AA settings' pattern and +0x97 =
// 1, every frame. In AER each eye only ever gets the even or the odd counter values: patterns 1-4 keep an eye's x jitter in
// one half pixel, 5 gives each eye one fixed offset (no AA at all), 6 splits x by sign; 7 and 8 split evenly.
//  - A2 (log, BeforeUpdateMatrices): the pattern, the counter's step per frame update, the parity each AER eye gets.
//  - B2 (settings::kAerJitterPattern, AER only; 0 = the game's, nothing written): the main view's +0x95 written before
//    UpdateMatrices (the projection) and again here right after the setup (SubPixelJitter), so both use the same pattern.
//    Only while a TAA object carries our vtable (TAA history per eye): without this hook the setup would give SubPixelJitter
//    the game's pattern back and the two would disagree.
std::atomic<uintptr_t> g_jitterView{0}; // the view the pattern is written into (0 = none)
std::atomic<int> g_jitterWant{0};
// (2026-12-17 review) GetTickCount64 of the last BeforeUpdateMatrices that ran with the pattern in use. That only runs on stereo
// frames, so when stereo stops (a menu, a flat cutscene, Stereo off, SteamVR lost) g_jitterView stayed set and Hook8 kept writing
// the AER pattern into the flat game's view; Hook8 now writes only while this is under 250 ms old, else it clears g_jitterView
// (the game's own setup then gives the view its pattern back on the next frame).
std::atomic<unsigned long long> g_jitterUseTick{0};
std::atomic<int> g_gamePattern{-1}; // the pattern the game's setup wrote last (with the jitter on)
std::atomic<long long> g_jitterWritesSetup{0}, g_jitterWritesUpdate{0};

// TAA JITTER (TWO VIEWS) (2026-12-18; settings::kTwoViewJitter; the stereo clarity analysis). Why: in two-view both views index
// the jitter tables by the one global counter with the same pattern, so both eyes get the SAME sub-pixel offset every frame
// (log: SubPixelJitter (-0.031 -0.253)(-0.031 -0.253) ...): the jitter shakes the whole stereo pair together, and the eyes
// never sample between each other's pixels. What, the B2 mechanism above extended to two views (per view: its own wanted
// values, the game's own captured in Hook8 after the game's setup wrote them):
//  - 1 "Eyes differ": the second view's pattern +0x95 = OtherPattern(the game's): a DIFFERENT table with a similar sample count
//    (Halton 32 / 16 -> the 16-sample table GRB.exe+5267B10, Halton 8 -> 8 samples, Halton 4 -> 4 samples, and the fixed tables
//    -> the Halton of their count). Not another Halton length: Halton 16 indexes the same Halton table by counter & 15, so at
//    every counter with counter & 31 < 16 it equals the main view's Halton 32 point -- identical eyes half the frames. The
//    main view keeps the game's pattern. The check line's "both eyes' TAA jitter the same in X of Y frames" (aerconst.cpp)
//    says whether the tables really differ.
//  - 2 "Off": the jitter flag +0x97 = 0 in both views (the TAA still runs, with SubPixelJitter 0 and an unjittered projection).
// Written in BeforeUpdateMatrices (before the projection is built) and in Hook8 right after the game's per-view setup (which
// writes +0x97 = 0, then the AA setting's pattern into +0x95 and +0x97 = 1, every frame; GRB.exe+3716630), so for EACH view
// the projection and the TAA's SubPixelJitter agree. stereo.cpp's mirroring of the main view's +0x97 into the second view
// runs before BeforeUpdateMatrices, so it can't undo either mode within a frame. Only in two-view, with Anti-aliasing on,
// "TAA history per eye" on and a TAA object hooked (without Hook8 the game's setup would put its values back for the TAA and
// the two would disagree). The same 250 ms staleness guard as B2 (Hook8 writes only while a frame update stamped it); the
// game's own values written back once when the setting goes back to 0, AER comes on, AA / the hook goes away, or stereo
// stops (OnStereoStop, before the flat view's UpdateMatrices). How verified: the 10 s "TAA jitter (two views)" line and the
// "TAA jitter check" line (untested in game).
std::atomic<uintptr_t> g_tvView[2] = {}; // [0] the main view, [1] the second (0 = not written)
std::atomic<int> g_tvMode{0};             // 1 eyes differ, 2 off (0 = not written)
std::atomic<int> g_tvGamePat[2] = {-1, -1}, g_tvGameOn[2] = {-1, -1}; // the game's setup's own values per view (-1 = not seen yet)
std::atomic<int> g_tvSecondPat{0};        // "Eyes differ": the second view's pattern
std::atomic<unsigned long long> g_tvUseTick{0};
std::atomic<long long> g_tvWritesSetup{0}, g_tvWritesUpdate{0};
uintptr_t g_tvDirty2 = 0; // (game thread) a second view whose +0x95 we changed and haven't put back

// "Eyes differ": the pattern the second view gets for the game's (1-4 Halton 4 / 8 / 16 / 32, 5-8 two / four / eight / sixteen
// samples). 0 = none (the game's is none / unknown).
int OtherPattern(int game)
{
    static const int kOther[9] = {0, 6, 7, 8, 8, 1, 1, 2, 3};
    return game >= 1 && game <= 8 ? kOther[game] : 0;
}

void TvResetCaptured()
{
    for (int k = 0; k < 2; ++k)
    {
        g_tvGamePat[k].store(-1, std::memory_order_relaxed);
        g_tvGameOn[k].store(-1, std::memory_order_relaxed);
    }
}

// Game thread: stop writing, and the game's own values back into the views written (only those still current).
void TvRestore(uintptr_t mainView, uintptr_t secondView, bool viewsCurrent, const char* why)
{
    const int mode = g_tvMode.exchange(0);
    const uintptr_t v0 = g_tvView[0].exchange(0), v1 = g_tvView[1].exchange(0);
    int restored = 0;
    if (viewsCurrent && mode == 2 && settings::kAntiAliasing)
    {
        // "Off": the jitter flag back to what the game's setup had (it writes it again at the TAA's next setup anyway; the
        // projection built before that needs it now). Not with Anti-aliasing off: stereo.cpp holds the flag off then.
        const uintptr_t vs[2] = {v0, v1}, cur[2] = {mainView, secondView};
        for (int k = 0; k < 2; ++k)
        {
            const int on = g_tvGameOn[k].load();
            unsigned char now = 0;
            if (vs[k] && vs[k] == cur[k] && on >= 0 && Read(vs[k] + 0x97, &now) && now != on &&
                Write<unsigned char>(vs[k] + 0x97, static_cast<unsigned char>(on)))
                ++restored;
        }
    }
    if (viewsCurrent && g_tvDirty2 && g_tvDirty2 == secondView && mainView)
    {
        // "Eyes differ": the second view's pattern = the main view's (the game's; the main view's was never changed).
        unsigned char pm = 0, p2 = 0;
        if (Read(mainView + 0x95, &pm) && Read(secondView + 0x95, &p2) && pm != p2 && Write<unsigned char>(secondView + 0x95, pm))
            ++restored;
    }
    g_tvDirty2 = 0;
    TvResetCaptured();
    if (mode || v0 || v1)
    {
        static int logs = 0;
        if (logs++ < 40)
            BPVR_LOG("TAA jitter (two views): %s -- the game's own values back (%d written)", why, restored);
    }
}

uintptr_t Hook8(uintptr_t self, uintptr_t context, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7)
{
    const uintptr_t raw = ViewOf(context);
    SwapTo(self, KeyOf(raw));
    const uintptr_t r = g_orig8(self, context, a3, a4, a5, a6, a7);
    // TAA JITTER (B2): the setup just wrote the game's pattern; ours over it for this view's TAA run.
    uintptr_t jv = g_jitterView.load(std::memory_order_relaxed);
    if (jv)
    {
        const unsigned long long useAt = g_jitterUseTick.load(std::memory_order_relaxed), now = GetTickCount64();
        if (!useAt || now < useAt || now - useAt > 250)
        {
            // stereo (or the AER frame callback) stopped: no fresh "in use" -- stop writing, forget the view
            if (g_jitterView.compare_exchange_strong(jv, 0))
            {
                g_jitterWant.store(0);
                static std::atomic<int> logs{0};
                if (logs.fetch_add(1, std::memory_order_relaxed) < 20)
                    BPVR_LOG("AER jitter pattern: no stereo frame for %llu ms -- not written any more (the game's own setup restores its pattern)",
                             useAt && now >= useAt ? now - useAt : 0ull);
            }
            jv = 0;
        }
    }
    if (jv && raw == jv)
    {
        unsigned char on = 0, cur = 0;
        if (Read(raw + 0x97, &on) && on && Read(raw + 0x95, &cur))
        {
            const int want = g_jitterWant.load(std::memory_order_relaxed);
            g_gamePattern.store(cur, std::memory_order_relaxed);
            if (want > 0 && want <= 8 && cur != want && Write<unsigned char>(raw + 0x95, static_cast<unsigned char>(want)))
                g_jitterWritesSetup.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // TAA JITTER (TWO VIEWS): the setup just wrote the game's values into this view; ours over them for its TAA run.
    const uintptr_t tv0 = g_tvView[0].load(std::memory_order_relaxed), tv1 = g_tvView[1].load(std::memory_order_relaxed);
    if (raw && (raw == tv0 || raw == tv1))
    {
        const unsigned long long useAt = g_tvUseTick.load(std::memory_order_relaxed), now = GetTickCount64();
        if (!useAt || now < useAt || now - useAt > 250)
        {
            // no two-view frame update for 250 ms (stereo stopped without a teardown we saw, SteamVR lost): stop writing; the
            // game's setup has just written its own values here, and does every frame from now on
            uintptr_t e0 = tv0, e1 = tv1;
            const bool cleared = g_tvView[0].compare_exchange_strong(e0, 0) | g_tvView[1].compare_exchange_strong(e1, 0);
            if (cleared)
            {
                g_tvMode.store(0);
                static std::atomic<int> logs{0};
                if (logs.fetch_add(1, std::memory_order_relaxed) < 20)
                    BPVR_LOG("TAA jitter (two views): no two-view frame for %llu ms -- not written any more (the game's own setup restores its values)",
                             useAt && now >= useAt ? now - useAt : 0ull);
            }
        }
        else
        {
            const int k = raw == tv0 ? 0 : 1;
            unsigned char on = 0, cur = 0;
            Read(raw + 0x97, &on);
            Read(raw + 0x95, &cur);
            g_tvGameOn[k].store(on, std::memory_order_relaxed);
            if (on)
                g_tvGamePat[k].store(cur, std::memory_order_relaxed);
            const int mode = g_tvMode.load(std::memory_order_relaxed);
            if (mode == 2 && on && Write<unsigned char>(raw + 0x97, 0))
                g_tvWritesSetup.fetch_add(1, std::memory_order_relaxed);
            else if (mode == 1 && k == 1 && on)
            {
                const int want = OtherPattern(cur);
                g_tvSecondPat.store(want, std::memory_order_relaxed);
                if (want > 0 && cur != want && Write<unsigned char>(raw + 0x95, static_cast<unsigned char>(want)))
                    g_tvWritesSetup.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    return r;
}

uintptr_t Hook9(uintptr_t self, uintptr_t a2, uintptr_t context)
{
    SwapTo(self, KeyOf(ViewOf(context)));
    return g_orig9(self, a2, context);
}

bool LooksLikeTaa(uintptr_t p, uintptr_t vt, uintptr_t shadow)
{
    uintptr_t v = 0, h1 = 0, h2 = 0;
    return Read(p, &v) && (v == vt || v == shadow) && Read(p + 0x2E0, &h1) && h1 == HostAddr(kTaaCbHelperVt) &&
           Read(p + 0x470, &h2) && h2 == HostAddr(kTaaCbHelperVt2);
}

// Committed read-write private memory, for TAA objects by their vtable (no C++ objects here: __try).
int ScanRegions(uintptr_t vt, uintptr_t shadow, uintptr_t found[kMaxObjects], unsigned long long* scannedOut)
{
    int count = 0;
    unsigned long long scanned = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; a < 0x7FFFFFFF0000ull && count < kMaxObjects;)
    {
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)))
            break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        const DWORD prot = mbi.Protect & 0xFF;
        // (2026-12-30: write-combined pages skipped -- GPU memory the Vulkan build maps; see postfx.cpp ScanRegions: 125 s there, and
        // this scan never finished in the first live Vulkan run, so the TAA per eye was never hooked)
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) &&
            (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE))
        {
            scanned += size;
            __try
            {
                const uintptr_t* q = reinterpret_cast<const uintptr_t*>(base);
                const size_t n = size / sizeof(uintptr_t);
                for (size_t i = 0; i < n && count < kMaxObjects; ++i)
                    if ((q[i] == vt || q[i] == shadow) && LooksLikeTaa(base + i * 8, vt, shadow))
                        found[count++] = base + i * 8;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }
        a = base + size;
    }
    *scannedOut = scanned;
    return count;
}

// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; spec
// twoout/spec.md 2.6): Scan's per-object body, shared with HookOutputTaa (our second output's TAA object, found by its owner
// instead of a scan) -- under g_adoptMutex, since Scan runs on a background thread and HookOutputTaa on the game thread. Unchanged
// otherwise. True when this call put our vtable on p (false: not the TAA class vtable now -- ours already, or gone -- or no entry).
std::mutex g_adoptMutex;
bool AdoptObject(uintptr_t p, uintptr_t vt, uintptr_t shadow, bool direct)
{
    std::lock_guard<std::mutex> lock(g_adoptMutex);
    uintptr_t v = 0;
    if (!Read(p, &v) || v != vt)
        return false; // (ours already, or gone)
    // (2026-12-15, review TAA-1) An entry for it: its own (the same address made again: its old views forgotten), a
    // free one, or -- the table full -- one whose object no longer carries our vtable (rebuilt / freed). Before, the
    // table was never pruned and a fifth TAA object was never hooked.
    TaaObject* t = Find(p);
    if (!t)
    {
        const int k = g_objectCount.load();
        if (k < kMaxObjects)
        {
            ResetEntry(g_objects[k], p);
            g_objectCount.store(k + 1, std::memory_order_release);
            t = &g_objects[k];
        }
        else
            for (int j = 0; j < kMaxObjects && !t; ++j)
            {
                uintptr_t ov = 0;
                if (!Read(g_objects[j].object, &ov) || ov != shadow)
                    t = &g_objects[j];
            }
        if (!t)
        {
            static int told = 0;
            if (told++ < 3)
                BPVR_LOG("TAA per eye: object %p found but all %d entries hold hooked objects: not hooked", reinterpret_cast<void*>(p), kMaxObjects);
            return false;
        }
    }
    ResetEntry(*t, p);
    t->direct.store(direct, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release); // (the entry is ready before our vtable can call into it)
    return Write(p, shadow);
}

// Background thread.
void Scan()
{
    const unsigned long long t0 = GetTickCount64();
    const uintptr_t vt = HostAddr(kTaaVtable);
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    uintptr_t found[kMaxObjects] = {};
    unsigned long long scanned = 0;
    const int count = ScanRegions(vt, shadow, found, &scanned);
    int hookedNow = 0;
    for (int i = 0; i < count; ++i)
    {
        const uintptr_t p = found[i];
        uintptr_t v = 0;
        if (!Read(p, &v) || v != vt)
            continue; // (ours already, or gone)
        if (AdoptObject(p, vt, shadow, false))
        {
            ++hookedNow;
            int mode = 0;
            Read(p + 0x190, &mode);
            BPVR_LOG("TAA per eye: object %p hooked (mode %d)", reinterpret_cast<void*>(p), mode);
        }
    }
    const unsigned long long every = hookedNow ? 30000ull : std::min<unsigned long long>(g_scanEveryMs.load() * 2, 300000ull);
    g_scanEveryMs.store(every);
    BPVR_LOG("TAA per eye: %d TAA object(s) found, %d hooked now (%.1f GB scanned in %llu ms)%s", count, hookedNow, scanned / 1073741824.0,
             GetTickCount64() - t0, hookedNow ? "" : "; the next look in up to 5 min");
    g_scanning.store(false);
}

// A TAA object carries our vtable now (TAA JITTER: B2 needs Hook8).
bool AnyHooked()
{
    if (!g_shadow[1])
        return false;
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    for (int i = 0, n = g_objectCount.load(); i < n; ++i)
    {
        uintptr_t v = 0;
        if (Read(g_objects[i].object, &v) && v == shadow)
            return true;
    }
    return false;
}

// TAA JITTER (A2): the frame counter the jitter tables are indexed by, [[GRB.exe+59B8318]+0xF0]+0x2C.
bool ReadJitterCounter(uint32_t* out)
{
    uintptr_t mgr = 0, p = 0;
    return Read(HostAddr(0x59B8318), &mgr) && mgr && Read(mgr + 0xF0, &p) && p && Read(p + 0x2C, out);
}

const char* PatternName(int p)
{
    return p == 0 ? "none" : p > 0 && p <= 8 ? settings::kAerJitterPatternNames[p] : "?";
}

bool ShadowReady()
{
    if (g_shadow[1])
        return true;
    if (!ReadBytes(HostAddr(kTaaVtable) - sizeof(uintptr_t), g_shadow, sizeof(g_shadow)))
        return false;
    g_orig2 = reinterpret_cast<Slot2Fn>(g_shadow[1 + 2]);
    g_orig3 = reinterpret_cast<Slot3Fn>(g_shadow[1 + 3]);
    g_orig8 = reinterpret_cast<Slot8Fn>(g_shadow[1 + 8]);
    g_orig9 = reinterpret_cast<Slot9Fn>(g_shadow[1 + 9]);
    g_shadow[1 + 2] = reinterpret_cast<uintptr_t>(&Hook2);
    g_shadow[1 + 3] = reinterpret_cast<uintptr_t>(&Hook3);
    g_shadow[1 + 8] = reinterpret_cast<uintptr_t>(&Hook8);
    g_shadow[1 + 9] = reinterpret_cast<uintptr_t>(&Hook9);
    return true;
}

} // namespace

void OnStereoFrame(uintptr_t mainView, uintptr_t secondView)
{
    if (!settings::kTaaPerEyeHistory || !ShadowReady())
        return;
    const unsigned long long now = GetTickCount64();
    // Hooked objects can be rebuilt (graphics settings): look again when none of ours is still hooked. (TWO IMAGES, 2026-12-19:
    // our second output's own TAA object, hooked directly by HookOutputTaa, doesn't count -- it would stop the search for a
    // rebuilt main one. Two views never have such an entry: unchanged there.)
    bool hooked = false;
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    for (int i = 0, n = g_objectCount.load(); i < n; ++i)
    {
        uintptr_t v = 0;
        if (!g_objects[i].direct.load(std::memory_order_relaxed) && Read(g_objects[i].object, &v) && v == shadow)
            hooked = true;
    }
    if (!hooked && !g_scanning.load() && (!g_lastScan || now - g_lastScan > g_scanEveryMs.load())) // (SCAN BACKOFF)
    {
        g_lastScan = now;
        g_scanning.store(true);
        std::thread(Scan).detach();
    }
    static unsigned long long nextLog = 0;
    if (now < nextLog)
        return;
    nextLog = now + 10000;
    for (int i = 0, n = g_objectCount.load(); i < n; ++i)
    {
        TaaObject& t = g_objects[i];
        uintptr_t v = 0;
        Read(t.object, &v);
        int served = 0;
        bool left = false, right = false;
        for (const ViewState& s : t.views)
            if (s.view)
            {
                ++served;
                left |= s.view == mainView;
                right |= s.view == secondView || s.view == (mainView ^ 1);
            }
        BPVR_DETAIL("TAA per eye: object %p %s, %lld runs, %lld swaps, %lld new histories in 10 s; %d view(s) served%s%s%s",
                 reinterpret_cast<void*>(t.object), v == shadow ? "hooked" : "NOT hooked", t.runs.exchange(0),
                 t.swaps.exchange(0), t.fresh.exchange(0), served, left ? ", left" : "", right ? ", right" : "",
                 t.direct.load(std::memory_order_relaxed) ? " (our second output's)" : "");
    }
    for (ViewDiag& d : g_diag)
    {
        if (!d.view)
            continue;
        const char* name = d.view == mainView              ? "left"
                           : d.view == secondView          ? "right"
                           : d.view == (mainView ^ 1)      ? "right (main view, alternating)"
                                                           : "other";
        BPVR_DETAIL("TAA %s eye in 10 s: enabled %lld / not %lld, %lld runs", name, d.enabled.exchange(0), d.disabled.exchange(0),
                 d.runs.exchange(0));
    }
    const long long aerRuns = g_aerRuns.exchange(0);
    if (aerRuns)
        BPVR_DETAIL("TAA alternating eye in 10 s: %lld runs; eye from the rendered pose = latest callback's in %lld; view already on the next "
                    "frame in %lld; own previous frame given in %lld, none yet in %lld",
                    aerRuns, g_aerEyeAgrees.exchange(0), g_aerOverlap.exchange(0), g_aerPatched.exchange(0), g_aerNoPrev.exchange(0));
    // TAA JITTER (B2): while the AER pattern is written, every 10 s (Event for the first 30 lines, then Detail).
    const long long writesUpdate = g_jitterWritesUpdate.exchange(0), writesSetup = g_jitterWritesSetup.exchange(0);
    static int jitterLines = 0;
    if (g_jitterView.load() && jitterLines < 400)
    {
        ++jitterLines;
        const int want = g_jitterWant.load(), game = g_gamePattern.load();
        BPVR_LOG_AT(jitterLines <= 30 ? LogLevel::Event : LogLevel::Detail,
                    "AER jitter pattern (10 s): %d = %s written %lld times before UpdateMatrices and %lld after the TAA's setup (the game's own pattern %d = %s)",
                    want, PatternName(want), writesUpdate, writesSetup, game, PatternName(game));
    }
    // TAA JITTER (TWO VIEWS): while written, every 10 s (Event for the first 30 lines, then Detail; 400 a session).
    const long long tvUpdate = g_tvWritesUpdate.exchange(0), tvSetup = g_tvWritesSetup.exchange(0);
    static int tvLines = 0;
    const int tvMode = g_tvMode.load();
    if (tvMode && g_tvView[0].load() && tvLines < 400)
    {
        ++tvLines;
        const int g0 = g_tvGamePat[0].load(), g1 = g_tvGamePat[1].load(), on0 = g_tvGameOn[0].load(), on1 = g_tvGameOn[1].load(), sp = g_tvSecondPat.load();
        char what[96];
        if (tvMode == 2)
            snprintf(what, sizeof(what), "jitter off in both views");
        else
            snprintf(what, sizeof(what), "the second view's pattern %d = %s", sp, PatternName(sp));
        BPVR_LOG_AT(tvLines <= 30 ? LogLevel::Event : LogLevel::Detail,
                    "TAA jitter (two views, 10 s): %s -- written %lld times before UpdateMatrices and %lld after the TAA's setup (the game's own: main "
                    "view pattern %d = %s, jitter %d; second view %d = %s, jitter %d)",
                    what, tvUpdate, tvSetup, g0, PatternName(g0), on0, g1, PatternName(g1), on1);
    }
}

// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; earlier: "a
// generic addition of a second render call stereo, so that we can see if the game will perform better at 4k with 2 render calls
// than 1 call at 8k"; spec twoout/spec.md 0.7 / 2.6). Why: the TAA object is per OUTPUT (the output base ctor GRB.exe+5FF5C0
// leaves the post-process owner +0x48 to be made later; the TAA sits at owner+0x20), so our second output O2 has its own, and
// OnStereoFrame only scans while none of ours is hooked -- O2's would run unhooked: no CurrentRunJitter for the right eye's runs,
// so DLSS / DLAA (keyed by view pointer, dlss.cpp) would skip the right eye. What: O2's TAA object taken from its owner, checked
// as the scan checks (LooksLikeTaa) and hooked through the same AdoptObject (no scan); per-eye history needs no swap there (one
// view). With "TAA history per eye" off nothing is hooked, as for the main output. How verified: not yet live -- the line below
// and the 10 s DETAIL "TAA per eye" lines (two objects, one view each). Game thread, every frame while O2 renders (cheap reads).
bool HookOutputTaa(uintptr_t output)
{
    if (!output || !settings::kTaaPerEyeHistory || !ShadowReady())
        return false;
    const uintptr_t vt = HostAddr(kTaaVtable);
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    uintptr_t owner = 0, taa = 0, v = 0;
    if (!Read(output + 0x48, &owner) || !owner || !Read(owner + 0x20, &taa) || !taa || !Read(taa, &v))
        return false; // (not made yet: quiet)
    if (v == shadow)
    {
        if (TaaObject* t = Find(taa)) // (a scan may have taken it first: it is still our second output's)
            t->direct.store(true, std::memory_order_relaxed);
        return true;
    }
    if (!LooksLikeTaa(taa, vt, shadow))
    {
        static uintptr_t toldFor = 0;
        static int told = 0;
        if (toldFor != taa && told < 5)
        {
            toldFor = taa;
            ++told;
            BPVR_LOG("TAA per eye: our second output's post-process owner %p +0x20 = %p is not a TAA object", reinterpret_cast<void*>(owner),
                     reinterpret_cast<void*>(taa));
        }
        return false;
    }
    if (!AdoptObject(taa, vt, shadow, true))
        return false;
    BPVR_LOG("TAA per eye: our second output's TAA object %p hooked (owner %p)", reinterpret_cast<void*>(taa), reinterpret_cast<void*>(owner));
    return true;
}

void SetAlternating(uintptr_t view, int eye)
{
    g_altEye.store(eye, std::memory_order_relaxed);
    g_altView.store(view, std::memory_order_relaxed);
}

void NoteAerFrame(uintptr_t view, int eye)
{
    AerEye next;
    if (!view || !ReadBytes(view + 0xE0, next.curPose, sizeof(next.curPose)) ||
        !ReadBytes(view + 0x790, next.cur790, sizeof(next.cur790)) || !ReadBytes(view + 0x5F0, next.cur5f0, sizeof(next.cur5f0)) ||
        !ReadBytes(view + 0x4B0, next.cur4b0, sizeof(next.cur4b0)) || !ReadBytes(view + 0x5A0, next.cur5a0, sizeof(next.cur5a0)))
        return;
    const double* p = reinterpret_cast<const double*>(next.curPose);
    for (int i = 0; i < 3; ++i)
        next.pos[i] = static_cast<float>(p[i]); // as the scene setup copies it (sr+0x80)
    next.ms = GetTickCount64();
    next.valid = true;
    std::lock_guard<std::mutex> lock(g_aerMutex);
    AerEye& a = g_aer[eye & 1];
    if (a.valid && next.ms - a.ms < 200) // this eye's previous render, if recent
    {
        memcpy(next.prevPose, a.curPose, sizeof(next.prevPose));
        memcpy(next.prev790, a.cur790, sizeof(next.prev790));
        memcpy(next.prev4b0, a.cur4b0, sizeof(next.prev4b0));
        memcpy(next.prev5a0, a.cur5a0, sizeof(next.prev5a0));
        next.havePrev = true;
    }
    a = next;
    // (PREVIOUS FRAME PER EYE FOR THE WHOLE FRAME, kAerPrevPerEye, was removed 2026-12-06: it didn't fix the mode 2 leaf shimmer.)
}

// TAA JITTER (above Hook8): A2's log and B2's write before the projection is built.
void BeforeUpdateMatrices(uintptr_t mainView, uintptr_t secondView, bool aer, int eye)
{
    if (!mainView)
        return;
    unsigned char on = 0, pat = 0;
    Read(mainView + 0x97, &on);
    Read(mainView + 0x95, &pat);
    const bool hooked = AnyHooked();
    // (2026-12-18 review) The game's own pattern for the main view. B2 (AER: jitter pattern, below) may still own the main
    // view on the first two-view frame after AER: the teardown doesn't stop it, so for up to 250 ms Hook8 wrote the AER pattern
    // after the game's setup, and +0x95 read above holds it -- B2's restore below only puts the game's back after the TWO VIEWS
    // block has run. "Eyes differ" then gave the second view OtherPattern(the AER pattern) for its projection while Hook8 gave
    // its TAA OtherPattern(the game's): a one-frame mismatch on every AER -> two-view switch (vehicles with "AER in vehicles").
    // So while B2 holds this view, the game's is the pattern its setup wrote last (g_gamePattern, captured in Hook8).
    const int gameBase = g_jitterView.load() == mainView && g_gamePattern.load() > 0 ? g_gamePattern.load() : pat;
    // ---- TAA JITTER (TWO VIEWS) (above Hook8) ----
    {
        const int tvWant = settings::kTwoViewJitter;
        const bool tvUse = !aer && secondView && tvWant >= 1 && tvWant <= 2 && settings::kAntiAliasing && settings::kTaaPerEyeHistory && hooked;
        if (tvUse)
        {
            if (g_tvView[0].load() != mainView || g_tvView[1].load() != secondView || g_tvMode.load() != tvWant)
                TvResetCaptured(); // (new views or mode: the game's own values aren't known until its setup runs)
            g_tvMode.store(tvWant);
            g_tvUseTick.store(GetTickCount64(), std::memory_order_relaxed);
            g_tvView[0].store(mainView);
            g_tvView[1].store(secondView);
            if (tvWant == 2)
            {
                // "Off": the jitter flag off in both views for the projections (stereo.cpp mirrored the main view's into the
                // second just before this; the game's setup turns it on again at the TAA's next setup, Hook8 off after it).
                for (const uintptr_t v : {mainView, secondView})
                {
                    unsigned char vOn = 0;
                    if (Read(v + 0x97, &vOn) && vOn && Write<unsigned char>(v + 0x97, 0))
                        g_tvWritesUpdate.fetch_add(1, std::memory_order_relaxed);
                }
                on = 0; // (what the main view's projection is built with: the A2 log below)
            }
            else
            {
                // "Eyes differ": the second view's pattern; the game's pattern from its setup's last write (the main view keeps
                // the game's, so its +0x95 is the game's when the setup hasn't been seen yet -- gameBase: unless B2 still holds it).
                const int gp = g_tvGamePat[1].load() >= 0 ? g_tvGamePat[1].load() : gameBase;
                const int want2 = OtherPattern(gp);
                g_tvSecondPat.store(want2);
                unsigned char on2 = 0, p2 = 0;
                if (want2 > 0 && Read(secondView + 0x97, &on2) && on2 && Read(secondView + 0x95, &p2) && p2 != want2 &&
                    Write<unsigned char>(secondView + 0x95, static_cast<unsigned char>(want2)))
                    g_tvWritesUpdate.fetch_add(1, std::memory_order_relaxed);
                g_tvDirty2 = secondView;
            }
        }
        else if (g_tvMode.load() || g_tvView[0].load() || g_tvView[1].load() || g_tvDirty2)
            TvRestore(mainView, secondView, true,
                      tvWant == 0 ? "set to the game's" : aer ? "AER on (it keeps its own row)" : !settings::kAntiAliasing ? "Anti-aliasing off"
                      : !settings::kTaaPerEyeHistory ? "TAA history per eye off" : !hooked ? "the TAA object isn't hooked" : "no second view");
        // The dashboard note, on a change.
        static int lastTv = -100;
        const int gpNow = g_tvGamePat[0].load() >= 0 ? g_tvGamePat[0].load() : gameBase;
        const int tvState = tvWant == 0 ? 0 : aer ? 1 : !settings::kAntiAliasing ? 2 : !settings::kTaaPerEyeHistory ? 3 : !hooked ? 4
                            : tvWant == 2 ? 5 : 100 + gpNow * 10 + g_tvSecondPat.load();
        if (tvState != lastTv)
        {
            lastTv = tvState;
            const int sp = g_tvSecondPat.load();
            if (tvState == 0)
                snprintf(settings::gTwoViewJitterNote, sizeof(settings::gTwoViewJitterNote), "the game's: both eyes the same offset");
            else if (tvState == 1)
                snprintf(settings::gTwoViewJitterNote, sizeof(settings::gTwoViewJitterNote), "Splitscreen Stereo only (AER: its own row)");
            else if (tvState == 2)
                snprintf(settings::gTwoViewJitterNote, sizeof(settings::gTwoViewJitterNote), "Anti-aliasing is off: no jitter");
            else if (tvState == 3)
                snprintf(settings::gTwoViewJitterNote, sizeof(settings::gTwoViewJitterNote), "needs \"TAA history per eye\" on");
            else if (tvState == 4)
                snprintf(settings::gTwoViewJitterNote, sizeof(settings::gTwoViewJitterNote), "waiting for the TAA object");
            else if (tvState == 5)
                snprintf(settings::gTwoViewJitterNote, sizeof(settings::gTwoViewJitterNote), "jitter off in both eyes");
            else
                snprintf(settings::gTwoViewJitterNote, sizeof(settings::gTwoViewJitterNote), "left %s, right %s", PatternName(gpNow), PatternName(sp));
        }
    }
    // ---- B2: AER: JITTER PATTERN ----
    const int want = settings::kAerJitterPattern;
    const bool use = aer && want > 0 && want <= 8 && settings::kTaaPerEyeHistory && hooked;
    int gamePat = pat;
    const uintptr_t had = g_jitterView.load();
    if (use)
    {
        if (had != mainView)
            g_gamePattern.store(-1); // (a new view: the game's own isn't known until its setup runs)
        g_jitterWant.store(want);
        g_jitterUseTick.store(GetTickCount64(), std::memory_order_relaxed); // (review: Hook8 writes only while this is fresh)
        g_jitterView.store(mainView);
        const int gp = g_gamePattern.load();
        if (gp >= 0)
            gamePat = gp;
        if (on && pat != want && Write<unsigned char>(mainView + 0x95, static_cast<unsigned char>(want)))
        {
            g_jitterWritesUpdate.fetch_add(1, std::memory_order_relaxed);
            pat = static_cast<unsigned char>(want);
        }
    }
    else if (had)
    {
        // Off again (the setting, AER off, the TAA unhooked): the game's own pattern back at once (its setup writes it next frame
        // anyway). Only into the same view (after a teardown the old one may be gone).
        const int gp = g_gamePattern.load();
        g_jitterView.store(0);
        g_jitterWant.store(0);
        if (had == mainView && on && gp > 0 && gp <= 8 && pat != gp && Write<unsigned char>(mainView + 0x95, static_cast<unsigned char>(gp)))
            pat = static_cast<unsigned char>(gp);
        BPVR_LOG("AER jitter pattern: off -- the game's own pattern %d = %s back", gp, PatternName(gp));
    }
    // The dashboard note, on a change.
    {
        static int lastState = -100;
        const int state = want == 0 ? 0 : !aer ? 1 : !settings::kTaaPerEyeHistory ? 2 : !hooked ? 3 : !on ? 4 : 100 + gamePat * 10 + want;
        if (state != lastState)
        {
            lastState = state;
            if (state == 0)
                snprintf(settings::gAerJitterNote, sizeof(settings::gAerJitterNote), "AA test; AER only");
            else if (state == 1)
                snprintf(settings::gAerJitterNote, sizeof(settings::gAerJitterNote), "acts in AER only");
            else if (state == 2)
                snprintf(settings::gAerJitterNote, sizeof(settings::gAerJitterNote), "needs \"TAA history per eye\" on");
            else if (state == 3)
                snprintf(settings::gAerJitterNote, sizeof(settings::gAerJitterNote), "waiting for the TAA object");
            else if (state == 4)
                snprintf(settings::gAerJitterNote, sizeof(settings::gAerJitterNote), "Anti-aliasing is off: no jitter");
            else
                snprintf(settings::gAerJitterNote, sizeof(settings::gAerJitterNote), "the game's %s -> %s", PatternName(gamePat), PatternName(want));
        }
    }
    // ---- A2: THE JITTER LOG ----
    // A window of 32 frame updates at each stereo start (a gap of over 0.5 s) and each change of the pattern, the jitter flag or
    // AER: the counter's step from one frame update to the next and, in AER, the counter's parity on each eye's frames.
    struct Window
    {
        bool open = false;
        char why[40] = {};
        int frames = 0, step1 = 0, step0 = 0, stepMore = 0, leftEven = 0, leftOdd = 0, rightEven = 0, rightOdd = 0;
    };
    static Window w;
    static unsigned long long lastCall = 0;
    static int lastPat = -1, lastOn = -1, lines = 0;
    static bool lastAer = false, haveLast = false;
    static uint32_t lastCounter = 0;
    const unsigned long long now = GetTickCount64();
    const bool start = !lastCall || now - lastCall > 500;
    lastCall = now;
    if (start || pat != lastPat || on != lastOn || aer != lastAer)
    {
        w = Window{};
        w.open = lines < 60;
        snprintf(w.why, sizeof(w.why), "%s", start ? "stereo started" : aer != lastAer ? (aer ? "AER on" : "AER off") : "the pattern changed");
        haveLast = false;
    }
    lastPat = pat;
    lastOn = on;
    lastAer = aer;
    uint32_t counter = 0;
    const bool haveCounter = ReadJitterCounter(&counter);
    if (w.open && haveCounter)
    {
        if (haveLast)
        {
            const uint32_t d = counter - lastCounter;
            ++(d == 1 ? w.step1 : d == 0 ? w.step0 : w.stepMore);
        }
        if (aer)
            ++(eye == 0 ? ((counter & 1) ? w.leftOdd : w.leftEven) : ((counter & 1) ? w.rightOdd : w.rightEven));
        if (++w.frames >= 32)
        {
            w.open = false;
            ++lines;
            auto parity = [](int even, int odd) { return even && odd ? "even and odd" : even ? "even" : odd ? "odd" : "no"; };
            char aerText[160] = "";
            if (aer)
                snprintf(aerText, sizeof(aerText), "; AER: the left eye got %s indices (even %d, odd %d), the right eye %s (even %d, odd %d)",
                         parity(w.leftEven, w.leftOdd), w.leftEven, w.leftOdd, parity(w.rightEven, w.rightOdd), w.rightEven, w.rightOdd);
            char written[96] = "";
            if (g_jitterView.load() == mainView)
                snprintf(written, sizeof(written), " -- written for AER (the game's own %d = %s)", gamePat, PatternName(gamePat));
            BPVR_LOG("TAA jitter (%s): pattern %d = %s (jitter %s)%s; the index counter stepped by 1 in %d of %d frame updates (by 0 in %d, more in "
                     "%d)%s%s",
                     w.why, pat, PatternName(pat), on ? "on" : "off", written, w.step1, w.frames - 1, w.step0, w.stepMore, aerText,
                     lines == 60 ? " -- the last of these lines this session" : "");
        }
    }
    else if (w.open && !haveCounter && ++w.frames >= 32)
    {
        w.open = false;
        ++lines;
        BPVR_LOG("TAA jitter (%s): pattern %d = %s (jitter %s); the index counter couldn't be read", w.why, pat, PatternName(pat), on ? "on" : "off");
    }
    lastCounter = counter;
    haveLast = haveCounter;
}

int AerRenderEye()
{
    const uintptr_t v = g_altView.load(std::memory_order_relaxed);
    return v ? EyeOfFrame(v) : -1;
}

// TAA JITTER (TWO VIEWS): stereo's teardown.
void OnStereoStop(uintptr_t mainView, uintptr_t secondView, bool viewsCurrent)
{
    // (2026-12-18, the DLSS-in-AER review) SetAlternating only runs at stereo frame updates, so leaving AER for a menu / flat
    // cutscene kept g_altView on the main view and Hook3 went on patching the FLAT view's previous camera with the last AER
    // eye's record (the game's own TAA in menus reprojected through a stale camera). Stereo stopped: no alternating view; the
    // next AER setup sets it again at its first frame update (and NoteAerFrame chains a previous only within 200 ms).
    g_altView.store(0, std::memory_order_relaxed);
    if (g_tvMode.load() || g_tvView[0].load() || g_tvView[1].load() || g_tvDirty2)
        TvRestore(mainView, secondView, viewsCurrent, "stereo stopped");
}

// TAA JITTER CHECK: this thread's TAA run, if one is under way.
bool CurrentRunJitter(RunJitter* out)
{
    if (!t_run.active)
        return false;
    *out = t_run.j;
    return true;
}

} // namespace bpvr::taa
