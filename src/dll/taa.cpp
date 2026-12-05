#include "taa.h"

#include "game.h"
#include "log.h"
#include "settings.h"

#include <windows.h>

#include <atomic>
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
};

TaaObject g_objects[kMaxObjects];
std::atomic<int> g_objectCount{0};
uintptr_t g_shadow[1 + kTaaSlots] = {};
Slot3Fn g_orig3 = nullptr;
Slot8Fn g_orig8 = nullptr;
Slot9Fn g_orig9 = nullptr;
std::atomic<bool> g_scanning{false};
unsigned long long g_lastScan = 0;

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
std::atomic<long long> g_aerRuns{0}, g_aerEyeAgrees{0}, g_aerOverlap{0}, g_aerPatched{0}, g_aerNoPrev{0}, g_aerWholeFrame{0}, g_aerStillOurs{0};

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
    std::atomic<long long> enabled{0}, disabled{0}, runs{0};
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
    Patch patches[3];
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
        if (rec.valid && rec.havePrev)
        {
            unsigned char held[0x50];
            if (settings::kAerPrevPerEye > 0 && ReadBytes(raw + 0x900, held, sizeof(held)) && memcmp(held, rec.prev790, sizeof(held)) == 0)
                g_aerStillOurs.fetch_add(1, std::memory_order_relaxed); // the whole-frame write still in place at the TAA
            Apply(patches[0], raw + 0x8B0, rec.prevPose, sizeof(rec.prevPose));
            Apply(patches[1], raw + 0x900, rec.prev790, sizeof(rec.prev790));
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
    const uintptr_t r = g_orig3(self, a2, context, a4, a5);
    for (const Patch& p : patches)
        Undo(p);
    return r;
}

uintptr_t Hook8(uintptr_t self, uintptr_t context, uintptr_t a3, uintptr_t a4, uintptr_t a5, uintptr_t a6, uintptr_t a7)
{
    SwapTo(self, KeyOf(ViewOf(context)));
    return g_orig8(self, context, a3, a4, a5, a6, a7);
}

uintptr_t Hook9(uintptr_t self, uintptr_t a2, uintptr_t context)
{
    SwapTo(self, KeyOf(ViewOf(context)));
    return g_orig9(self, a2, context);
}

bool LooksLikeTaa(uintptr_t p, uintptr_t vt, uintptr_t shadow)
{
    uintptr_t v = 0, h1 = 0, h2 = 0;
    return Read(p, &v) && (v == vt || v == shadow) && Read(p + 0x2E0, &h1) && h1 == Base() + kTaaCbHelperVt &&
           Read(p + 0x470, &h2) && h2 == Base() + kTaaCbHelperVt2;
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
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && !(mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) &&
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

// Background thread.
void Scan()
{
    const unsigned long long t0 = GetTickCount64();
    const uintptr_t vt = Base() + kTaaVtable;
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    uintptr_t found[kMaxObjects] = {};
    unsigned long long scanned = 0;
    const int count = ScanRegions(vt, shadow, found, &scanned);
    for (int i = 0; i < count; ++i)
    {
        const uintptr_t p = found[i];
        if (!Find(p))
        {
            const int k = g_objectCount.load();
            if (k >= kMaxObjects)
                break;
            g_objects[k].object = p;
            g_objectCount.store(k + 1, std::memory_order_release);
        }
        uintptr_t v = 0;
        if (Read(p, &v) && v == vt && Write(p, shadow))
        {
            int mode = 0;
            Read(p + 0x190, &mode);
            BPVR_LOG("TAA per eye: object %p hooked (mode %d)", reinterpret_cast<void*>(p), mode);
        }
    }
    BPVR_LOG("TAA per eye: %d TAA object(s) found (%.1f GB scanned in %llu ms)", count, scanned / 1073741824.0,
             GetTickCount64() - t0);
    g_scanning.store(false);
}

bool ShadowReady()
{
    if (g_shadow[1])
        return true;
    if (!ReadBytes(Base() + kTaaVtable - sizeof(uintptr_t), g_shadow, sizeof(g_shadow)))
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
    // Hooked objects can be rebuilt (graphics settings): look again when none of ours is still hooked.
    bool hooked = false;
    const uintptr_t shadow = reinterpret_cast<uintptr_t>(&g_shadow[1]);
    for (int i = 0, n = g_objectCount.load(); i < n; ++i)
    {
        uintptr_t v = 0;
        if (Read(g_objects[i].object, &v) && v == shadow)
            hooked = true;
    }
    if (!hooked && !g_scanning.load() && (!g_lastScan || now - g_lastScan > 30000))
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
        BPVR_DETAIL("TAA per eye: object %p %s, %lld runs, %lld swaps, %lld new histories in 10 s; %d view(s) served%s%s",
                 reinterpret_cast<void*>(t.object), v == shadow ? "hooked" : "NOT hooked", t.runs.exchange(0),
                 t.swaps.exchange(0), t.fresh.exchange(0), served, left ? ", left" : "", right ? ", right" : "");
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
    static int aerLogs = 0;
    const bool aerLoud = settings::kAerPrevPerEye > 0 && aerLogs < 60; // the whole-frame test: in the normal log
    if (aerRuns && aerLoud)
        ++aerLogs;
    if (aerRuns)
        BPVR_LOG_AT(aerLoud ? ::bpvr::LogLevel::Event : ::bpvr::LogLevel::Detail, "TAA alternating eye in 10 s: %lld runs; eye from the rendered pose = latest callback's in %lld; view "
                 "already on the next frame in %lld; own previous frame given in %lld, none yet in %lld; whole frame (setting %d): written %lld, still ours at the TAA %lld",
                 aerRuns, g_aerEyeAgrees.exchange(0), g_aerOverlap.exchange(0), g_aerPatched.exchange(0), g_aerNoPrev.exchange(0),
                 settings::kAerPrevPerEye, g_aerWholeFrame.exchange(0), g_aerStillOurs.exchange(0));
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
    // PREVIOUS FRAME PER EYE FOR THE WHOLE FRAME (2026-12-04, user: distant leaves shimmer in projection mode 2 only).
    // Only the TAA run gets the eye's own previous render (Hook3); the rest of the frame keeps the game's previous
    // blocks, the OTHER eye's last frame. Meshes that write their own motion (wind-blown foliage, skinned meshes) then
    // measure it against the other eye's projection. In modes 0 / 1 both eyes share one frustum shape (only the IPD
    // apart, small far away); mode 2's exact frusta flip the horizontal centre between the eyes (+-0.24 in clip space,
    // about 12% of the eye's width at every depth), so that motion is wrong everywhere and the TAA throws those pixels'
    // history away: the leaves shimmer. kAerPrevPerEye puts the eye's own previous blocks in for the whole frame, the
    // pose (+0x8B0) kept the game's (the other eye, only the IPD apart):
    //   1 = the projection block (+0x790 -> +0x900) only;
    //   2 = every previous block but the pose (also +0x4B0 -> +0x9A0, +0x5A0 -> +0x950).
    // (The 2026-11-25 draft wrote all of them, pose included, and meshes flickered: the occlusion reprojects the last
    // frame's depth, the other eye's, with them. Which blocks it uses is what the two levels tell apart.)
    const int level = settings::kAerPrevPerEye;
    if (level > 0 && a.havePrev)
    {
        WriteBytes(view + 0x900, a.prev790, sizeof(a.prev790));
        if (level >= 2)
        {
            WriteBytes(view + 0x9A0, a.prev4b0, sizeof(a.prev4b0));
            WriteBytes(view + 0x950, a.prev5a0, sizeof(a.prev5a0));
        }
        g_aerWholeFrame.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace bpvr::taa
