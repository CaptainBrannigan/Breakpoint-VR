// VR HUD DATA SOURCES (hudsrc.h, 2026-12-16; piece 2 of the VR HUD foundation). The game thread's half: what the game offers
// now (prompts), the rounds (ammo), where the markers are (compass) -- one vrhud::Snapshot a frame (vrhud.cpp draws it).
//
// RULES (Denuvo, the house rules): game memory is only READ (game.h Read / ReadBytes, SEH-safe); nothing in GRB.exe's image
// is written, nothing is hooked. The game calls are the capacity getter GRB.exe+214A890(item, 0) and the weapon data getter
// GRB.exe+2147170(item) (never GRB.exe+2146F40, which builds and destroys temporary encoded values): only from GameCalls
// (stereo.cpp's frame callback right after FrameUpdate returned: the game thread, NONE of our locks held -- not stereo's
// g_stateMutex, not g_ikMutex; review F1), never while the Present fallback drives the frame (game::InPresent), at a weapon
// change / a new magazine (at most every 500 ms) and then at most every 2 s while a magazine is out (or Ammo watch is on),
// their pointers checked first (the handle, the object, its vtable and the slot inside GRB.exe) and SEH-guarded -- the first
// fault turns both off for the session. Frame (under g_stateMutex) only RECORDS the request (atomics); GameCalls publishes the
// results (atomics, with the item they belong to) and the next Frame takes them. The ammo counters are never written (the
// game's load quarters a magazine it finds tampered with).
//
// LOCKS: g_magMutex (the magazine from ManualReloadFrame / IkFrame) is a leaf: copies only, nothing called under it -- the
// conversion to tracking space (stereo::WorldToTrackingRel, its own lock) runs outside it. vrhud::Publish takes vrhud's leaf
// lock for one struct copy. Frame and the Note* calls run in stereo's FrameUpdate (one at a time, under its state lock);
// GameCalls takes no lock (atomics only), and g_ammo is Frame's alone (a Present-driven FrameUpdate can run on another thread).
//
// AXES: the snapshot is OpenVR's own (vrhud.h): rig poses (x right, y forward, z up) go through vrhud::RigToOpenVr.

#include "hudsrc.h"

#include "game.h"
#include "log.h"
#include "perf.h"
#include "settings.h"
#include "stereo.h"
#include "vehicle.h"
#include "vr_input.h"
#include "vrhud.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace bpvr::hudsrc {
namespace {

using game::Base;
using game::Read;
using game::ReadBytes;

// ---- Offsets (GRB.exe+X; research scratchpad hudr/prompts, ammo, markers, uielems; corrections verify1 / verify2) ----
constexpr uintptr_t kInputMgrGlobal = 0x5A67238;  // the input action manager (game.cpp SLOT GAME ACTIONS)
constexpr uintptr_t kInputMgrVtable = 0x46BAA80;
constexpr uintptr_t kAskedBits = 0x688;           // 21 dwords (672 ids) asked this frame; its update GRB.exe+12338E0 clears them
constexpr int kAskedWords = 21, kActionIds = kAskedWords * 32;
constexpr uintptr_t kMarkerMgrGlobal = 0x5B5D700; // the HUD marker manager (ctor GRB.exe+2510450)
constexpr uintptr_t kHudMgrGlobal = 0x5B5D628;    // the HUD manager (vtable GRB.exe+4876A80)
constexpr uintptr_t kHudMgrVtable = 0x4876A80;
constexpr uintptr_t kHudOptionRows = 0xC0;        // 168 per-element option rows of 0x40 bytes, up to +0x2AC0 (FUNCTION_MAP 12-04)
constexpr int kHudOptionRowCount = 168, kHudOptionRowSize = 0x40;
constexpr uintptr_t kCamSnapshot = 0x5B5D8A0;     // the gameplay camera snapshot: position float4, right, forward (+0x20), up
constexpr uintptr_t kHudHeading = 0x55BAD98;      // the HUD compass heading, radians
constexpr uintptr_t kNorthAxis = 0x454DFF0;       // the direction -> heading function's constant axis (static data; logged)
constexpr uintptr_t kCapacityFn = 0x214A890;      // (item, slot): [ResolveHandle(item+0xD8)+0xC8] vt+0x38(slot), a u16
constexpr uintptr_t kWeaponDataFn = 0x2147170;    // (item): ResolveHandle(item+0xD8) vt+0xB8, version-checked
constexpr uintptr_t kFiringIfaceVtable = 0x4A3D968;
// The weapon component's slot item handles and their records (GRB.exe+21A2B90 / +2142DC0): +0x40 u16 reserve, +0x42 u8 rounds
// in the gun (magazine + chamber of the fire slot).
constexpr uintptr_t kSlotHandle[3] = {0x290, 0x2C8, 0x300};
constexpr uintptr_t kSlotRecord[3] = {0xC8, 0x318, 0x110};

constexpr unsigned long long kFreshMs = 150; // a NoteGun / NoteMagazine older than this is gone

std::atomic<bool> g_reportWanted{false};
unsigned long long g_frame = 0; // Frame calls (FrameUpdate's thread, one at a time)

// ---- Small helpers ----
// The age of a tick another call or thread stored (review L1): 0 when it is newer than now (stored after now was read) -- an
// unsigned now - t would wrap to ~2^64 there and read as gone.
unsigned long long Age(unsigned long long now, unsigned long long t) { return t >= now ? 0 : now - t; }

// A handle (the game's usual record: object at [p], valid while the int at p+0xC is negative), as game.cpp ResolveHandle.
uintptr_t Resolve(uintptr_t at)
{
    uintptr_t p = 0, o = 0;
    int f = 0;
    if (!Read(at, &p) || p < 0x10000 || !Read(p + 0xC, &f) || f >= 0 || !Read(p, &o))
        return 0;
    return o;
}

// GRB.exe's image span (its PE header's SizeOfImage; read once): a vtable / function pointer must lie inside it.
uintptr_t ImageSpan()
{
    static uintptr_t span = 0;
    if (!span)
    {
        int lfanew = 0;
        uint32_t size = 0;
        span = Read(Base() + 0x3C, &lfanew) && lfanew > 0 && lfanew < 0x1000 && Read(Base() + static_cast<uintptr_t>(lfanew) + 0x50, &size) && size > 0x1000000
                   ? size
                   : 0x8000000;
    }
    return span;
}
bool InImage(uintptr_t p) { return p >= Base() && p < Base() + ImageSpan(); }

void QRot(const float q[4], const float v[3], float out[3])
{
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float tx = 2.0f * (y * v[2] - z * v[1]), ty = 2.0f * (z * v[0] - x * v[2]), tz = 2.0f * (x * v[1] - y * v[0]);
    out[0] = v[0] + w * tx + (y * tz - z * ty);
    out[1] = v[1] + w * ty + (z * tx - x * tz);
    out[2] = v[2] + w * tz + (x * ty - y * tx);
}
void QMul(const float a[4], const float b[4], float out[4])
{
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
void QNorm(float q[4])
{
    const float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (l > 1e-6f)
        for (int k = 0; k < 4; ++k)
            q[k] /= l;
    else
        q[0] = q[1] = q[2] = 0.0f, q[3] = 1.0f;
}

void Addf(std::string& s, const char* fmt, ...)
{
    char buf[768];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    s += buf;
}

// A file append on a thread of its own (never the game thread's time; game.cpp AppendFileAsync's pattern).
void AppendFileAsync(std::string path, std::string text)
{
    std::thread([path = std::move(path), text = std::move(text)] {
        static std::mutex mutex; // (one append at a time)
        std::lock_guard<std::mutex> lock(mutex);
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "a") || !f)
            return;
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
    }).detach();
}

// A printable ASCII or UTF-16 string (>= 4 characters) at p (game.cpp ReadUiString's rule), for the marker list.
bool ReadStr(uintptr_t p, char* out, size_t n)
{
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || n < 8)
        return false;
    unsigned char b[64] = {};
    size_t got = sizeof(b);
    if (!ReadBytes(p, b, got))
    {
        got = 16;
        if (!ReadBytes(p, b, got))
            return false;
    }
    auto ok = [](unsigned char c) { return c >= 0x20 && c < 0x7F; };
    size_t k = 0;
    while (k < got && ok(b[k]))
        ++k;
    if (k >= 4 && (k == got || b[k] == 0))
    {
        const size_t m = std::min(k, n - 1);
        memcpy(out, b, m);
        out[m] = 0;
        return true;
    }
    k = 0;
    while (2 * k + 1 < got && ok(b[2 * k]) && b[2 * k + 1] == 0)
        ++k;
    if (k >= 4 && (2 * k + 1 >= got || (b[2 * k] == 0 && b[2 * k + 1] == 0)))
    {
        const size_t m = std::min(k, n - 1);
        for (size_t i = 0; i < m; ++i)
            out[i] = static_cast<char>(b[2 * i]);
        out[m] = 0;
        return true;
    }
    return false;
}

// ==== THE GUN (NoteGun) and THE MAGAZINE (NoteMagazine / MagazineWorld) ====
std::atomic<uintptr_t> g_gunItem{0}, g_gunComp{0};
std::atomic<unsigned long long> g_gunTick{0};

struct MagShared
{
    bool valid = false;
    int mode = 0;
    float rel[7] = {0, 0, 0, 0, 0, 0, 1}; // rig axes: in the off-hand controller's frame
    float ml[7] = {0, 0, 0, 0, 0, 0, 1};  // rig axes: the character frame
    unsigned long long tick = 0;
    bool worldValid = false;
    float trk[3] = {}, trkRot[4] = {0, 0, 0, 1}; // OpenVR axes, tracking space
    unsigned long long worldTick = 0;
};
std::mutex g_magMutex; // leaf
MagShared g_mag;

// ==== PROMPTS (2026-12-16 third pass) ====
// User: "did not pick up A for climbing over things and such, did not pick up Y for focus, and while X worked for looting and
// so did Right Stick, X for vehicle interaction did not appear. Every button prompt should appear" (research: scratchpad
// trace2/prompts.md with verify.md's corrections). The first build showed the five ids of a fixed table from the "asked" bitmap
// alone -- but a bit there only says some code polled that action this frame: world interactions are polled only while
// available (those worked), the player-state prompts (focus, traversal) live in the HUD's own data, and an id polled every frame
// (A's 0x10C) can't be told from the baseline there. FOUR SOURCES now, merged in this order -- all READS on the game thread,
// lock-free and validated; no game call, nothing written:
//  A. PROPERTY 0x41 of the HUD data store ([GRB.exe+5B5D628]+0x88): the player-state prompts the game's own prompt widget
//     draws (focus 0x1A9, traversal ...), published with ctx 0x28 by GRB.exe+35EC500 from AddPrompt GRB.exe+35F21B0's records.
//     A persistent list: shown while the game lists the entry, in the game's order (ReadList).
//  W. THE ASKED BITMAP (+0x688) for the world interactions (loot, pick up, carry, vehicle 0x11 ...): a candidate needs a
//     descriptor in the hint table's context 0x28 (the game's interaction-prompt descriptors: "has one" = promptable) and must
//     not be polled every frame in this context set (the baseline, learnt per context signature) -- so a new interaction id
//     needs no table row. Debounced (6 frames / 250 ms).
//  T. THE FIXED TABLE (kPromptIds): the ids the logs named -- always candidates when asked (never baselined), the button when
//     the binding walk can't say, the verb when the game's text can't be read.
//  L. PROPERTY 0x40: the context control legend (turret / seat; GRB.exe+2AB9110 builds it from the hint table), behind its own
//     row (kVrHudPromptLegends), lowest priority.
// THE BUTTON per action: the game's own binding (PadForAction: the pushed layers top-down as GetBinding GRB.exe+12458A0 walks
// them, device 0 = the pad) -> pad code -> XInput bit, checked at runtime against the ids whose button is known (a mismatch:
// the table only, logged once). THE VERB: the entry's override (+0x20), else the game's text for the descriptor's loc id
// (R+0x2C) from the loc tables' plain sorted arrays (GRB.exe+12842F0's lookup, read only -- the compressed bank GRB.exe+1299160
// is not decoded, and the game's loc function is never called: it allocates game strings), else the table's verb, else "Use".
struct PromptDef
{
    uint16_t id, bit;
    const char* button; // the game's button (log)
    const char* verb;
    bool hold;
};
const PromptDef kPromptIds[] = {
    {0x16F, 0x4000, "X", "Pick up", false},  // a weapon on the ground (X started the pick-up class GRB.exe+4A3A428)
    {0x100, 0x4000, "X", "Interact", false}, // loot / short pick-up (classes GRB.exe+4848008 / +4847B50)
    {0x102, 0x4000, "X", "Use", false},      // while carrying
    {0x104, 0x4000, "X", "Use", false},      // while carrying (likely the drop)
    {0x103, 0x0080, "RS", "Carry", true},    // a body near (hold the right stick)
    // (third pass) the vehicle: 0x11 is enter AND exit (verify: X with 0x11 on in the seat, "off the seat" 0.6 s later) -- the
    // verb by vehicle::CurrentPhase, and shown seated only if the game asks it only while an exit is possible (SeatRule). The
    // vehicle interactable's init GRB.exe+2B56390 sets it (SetInteractionAction 0x11).
    {0x11, 0x4000, "X", "Enter", false},
    // (third pass) focus (hold Y): asked only while a focus target is near; property 0x41 lists it (GRB.exe+350D950) -- this
    // row is its fallback while the store can't be read.
    {0x1A9, 0x8000, "Y", "Focus", true},
};
constexpr int kPromptCount = sizeof(kPromptIds) / sizeof(kPromptIds[0]);
const PromptDef* TableRow(uint32_t id)
{
    for (const PromptDef& d : kPromptIds)
        if (d.id == id)
            return &d;
    return nullptr;
}
// PROMPT WATCH: every id debounced the same way (asked within 250 ms), the "always asked" ids learnt per 10 s (asked in 90%
// of the frames), changes of the rest logged.
struct PromptWatch
{
    bool on = false;
    unsigned long long last[kActionIds] = {};
    uint32_t in[kAskedWords] = {};
    uint16_t frames[kActionIds] = {};
    uint32_t always[kAskedWords] = {};
    int windowFrames = 0;
    unsigned long long windowAt = 0;
};
PromptWatch g_pw;
uintptr_t g_inMgr = 0;
const char* g_inWhy = "not read yet";
uint32_t g_askedNow[kAskedWords] = {};

uintptr_t InputManager(const char** why)
{
    uintptr_t mgr = 0, vt = 0;
    uint8_t on = 0;
    if (!Read(Base() + kInputMgrGlobal, &mgr) || mgr < 0x10000)
        *why = "no input manager";
    else if (!Read(mgr, &vt) || vt != Base() + kInputMgrVtable)
        *why = "the input manager's vtable isn't GRB.exe+46BAA80";
    else if (!Read(mgr + 8, &on) || !on)
        *why = "the input manager isn't updating (byte +8 = 0)";
    else
    {
        *why = "ok";
        return mgr;
    }
    return 0;
}

std::string IdList(const uint32_t* bits, int cap)
{
    std::string out;
    int n = 0;
    for (int w = 0; w < kAskedWords; ++w)
        for (int b = 0; b < 32; ++b)
            if ((bits[w] >> b) & 1u)
            {
                if (n++ < cap)
                    Addf(out, "%s%X", out.empty() ? "" : " ", w * 32 + b);
            }
    if (n > cap)
        Addf(out, " ... (%d)", n);
    return out;
}

void PromptWatchFrame(unsigned long long now, bool haveAsked)
{
    PromptWatch& w = g_pw;
    if (!settings::kPromptWatch)
    {
        if (w.on)
        {
            w.on = false;
            BPVR_LOG("prompt watch: off");
        }
        return;
    }
    static int logs = 0, alwaysLogs = 0;
    if (!w.on)
    {
        w = PromptWatch{};
        w.on = true;
        w.windowAt = now;
        if (logs++ < 600)
            BPVR_LOG("prompt watch: on (input manager %p: %s); ids asked within 250 ms, the always-asked ones learnt per 10 s", reinterpret_cast<void*>(g_inMgr),
                     g_inWhy);
    }
    if (!haveAsked)
        return;
    uint32_t in[kAskedWords] = {};
    for (int i = 0; i < kActionIds; ++i)
    {
        if ((g_askedNow[i >> 5] >> (i & 31)) & 1u)
        {
            w.last[i] = now;
            if (w.frames[i] < 0xFFFF)
                ++w.frames[i];
        }
        if (w.last[i] && now - w.last[i] < 250)
            in[i >> 5] |= 1u << (i & 31);
    }
    ++w.windowFrames;
    if (now - w.windowAt >= 10000)
    {
        uint32_t always[kAskedWords] = {};
        if (w.windowFrames >= 50)
            for (int i = 0; i < kActionIds; ++i)
                if (w.frames[i] * 10 >= w.windowFrames * 9)
                    always[i >> 5] |= 1u << (i & 31);
        if (memcmp(always, w.always, sizeof(always)) != 0 && alwaysLogs++ < 30)
            BPVR_LOG("prompt watch: always asked (90%% of %d frames in 10 s): %s", w.windowFrames, IdList(always, 40).c_str());
        memcpy(w.always, always, sizeof(always));
        memset(w.frames, 0, sizeof(w.frames));
        w.windowFrames = 0;
        w.windowAt = now;
    }
    std::string change;
    for (int i = 0; i < kActionIds; ++i)
    {
        const uint32_t bit = 1u << (i & 31);
        if (w.always[i >> 5] & bit)
            continue;
        const bool a = (in[i >> 5] & bit) != 0, b = (w.in[i >> 5] & bit) != 0;
        if (a != b)
            Addf(change, " %c0x%X", a ? '+' : '-', i);
    }
    memcpy(w.in, in, sizeof(in));
    static unsigned long long secAt = 0;
    static int secLines = 0;
    if (now - secAt >= 1000)
    {
        secAt = now;
        secLines = 0;
    }
    if (!change.empty() && secLines < 10 && logs < 600)
    {
        ++secLines;
        ++logs;
        BPVR_LOG("prompt watch: asked%s (now %s)", change.c_str(), IdList(in, 40).c_str());
    }
}

// ---- The prompt sources' offsets (GRB.exe+X; trace2 prompts.md 3-8 with verify.md) ----
constexpr uintptr_t kHudStoreOff = 0x88;      // HUD manager +0x88 = the HUD data store (getter GRB.exe+3939C0; 0xCD properties)
constexpr int kPropLegend = 0x40, kPropPrompts = 0x41;
constexpr uintptr_t kListValueVt = 0x48DC478; // a list property's value V (the setter GRB.exe+2A499D0 allocates a new one per set)
constexpr uintptr_t kHintTable = 0x5B615D0;   // the prompt descriptor ("hint") table (lookup GRB.exe+2A8ECD0, lists GRB.exe+2A8EE70)
constexpr uintptr_t kActionTagDb = 0x5B5D6F8; // action id -> input tag names (Write prompt sources only)
constexpr uintptr_t kLocMgr = 0x5A673A0;      // the loc manager (lookup GRB.exe+12842F0)
constexpr uintptr_t kNullHandle = 0x5968418;  // the game's null handle record (named in the dump)
constexpr uintptr_t kUiDevice = 0x59651C8;    // [ ]+0x320: the UI's current device, 1 = keyboard (Write prompt sources only)
constexpr uint32_t kNoAction = 0x26E;         // "no secondary action" (GRB.exe+2A93160)
constexpr uint32_t kVehicleAction = 0x11;     // enter AND exit (SeatRule)
constexpr int kPromptCtx = 0x28, kLegendNone = 0xA9;
constexpr uint32_t kStyleNormal = 0x5748D47D; // entry +0x38; 0x5C48631B (source +0x3C == 4) / 0x5FC51A05 (source +0x4E): meaning
constexpr uint32_t kStyleOdd1 = 0x5C48631B, kStyleOdd2 = 0x5FC51A05; // unknown (disabled? cooldown?) -- drawn dimmed
constexpr int kMaxEntries = 16;               // a longer list is rejected (the game's own hold a handful)
// The ids AddPrompt GRB.exe+35F21B0 is called with (verify: 20 call sites in 19 functions; GRB.exe+34DCAC0 adds one without a
// constant id): property 0x41 is the game's own list of these, so while it reads fine the asked bitmap leaves them to it.
const uint16_t kStorePromptIds[] = {0x1A9, 0x10A, 0x10D, 0x108, 0x109, 0x124, 0xC3, 0xC4, 0x52, 0x5E, 0x5F, 0x106, 0x183, 0xE, 0x12, 0x18, 0x1AA, 0xD};
bool StorePromptId(uint32_t id)
{
    for (uint16_t s : kStorePromptIds)
        if (s == id)
            return true;
    return false;
}
const char* const kSourceNames[4] = {"table", "0x41", "asked", "0x40"};

// The prompts' own lines (Prompt watch and the rest): at most 10 a second, 2000 a session (PromptWatchFrame keeps its own caps).
bool PromptLine(unsigned long long now)
{
    static unsigned long long secAt = 0;
    static int sec = 0, total = 0;
    if (now - secAt >= 1000)
    {
        secAt = now;
        sec = 0;
    }
    if (sec >= 10 || total >= 2000)
        return false;
    ++sec;
    ++total;
    return true;
}

// A handle record pointer p as stored (a refcounted record; the null one is GRB.exe+5968418): its object while the record is
// live ([p+0xC] < 0) -- Resolve's rule, one dereference later.
uintptr_t ResolveP(uintptr_t p)
{
    uintptr_t o = 0;
    int f = 0;
    if (p < 0x10000 || !Read(p + 0xC, &f) || f >= 0 || !Read(p, &o) || o < 0x10000)
        return 0;
    return o;
}

// A prompt descriptor R (the hint table's records; a list entry's +0x18 handle): +0x18 the action id, +0x28 a secondary action
// (valid while +0x30 is set; 0x26E none -- GRB.exe+2A93160), +0x2C the verb's loc id, +0x30..+0x34 flags. One read.
struct Desc
{
    uintptr_t R = 0;
    uint32_t action = 0, secondary = kNoAction, loc = 0;
    uint8_t flags[5] = {};
    bool HasSecondary() const { return R && flags[0] && secondary != kNoAction && secondary < static_cast<uint32_t>(kActionIds); }
};
bool ReadDesc(uintptr_t p, Desc* d)
{
    *d = Desc{};
    const uintptr_t R = ResolveP(p);
    uint8_t b[0x1D] = {};
    if (!R || !ReadBytes(R + 0x18, b, sizeof(b)))
        return false;
    d->R = R;
    memcpy(&d->action, b, 4);
    memcpy(&d->secondary, b + 0x10, 4);
    memcpy(&d->loc, b + 0x14, 4);
    memcpy(d->flags, b + 0x18, 5);
    return true;
}

// A game string (its string objects hold a bare wchar_t*; null or L"" = empty) into ANSI for GDI's DrawTextA: ASCII and Latin-1
// kept (CP-1252), curly quotes straightened, control characters as spaces, anything else '?'. Read up to the page's end first
// (a string near the end of a page), then the rest. False = not readable, or mostly not Latin (the caller's fallback then).
bool ReadWide(uintptr_t p, char* out, size_t n)
{
    out[0] = 0;
    if (!p)
        return true;
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || (p & 1) || n < 2)
        return false;
    wchar_t w[96] = {};
    constexpr size_t cap = sizeof(w) / sizeof(w[0]);
    const size_t first = std::min(sizeof(w), static_cast<size_t>(0x1000 - (p & 0xFFF)));
    if (!ReadBytes(p, w, first))
        return false;
    size_t got = first / sizeof(wchar_t);
    bool ended = false;
    for (size_t i = 0; i < got && !ended; ++i)
        ended = w[i] == 0;
    if (!ended && got < cap && ReadBytes(p + got * sizeof(wchar_t), w + got, (cap - got) * sizeof(wchar_t)))
        got = cap;
    size_t k = 0;
    int bad = 0;
    for (size_t i = 0; i < got && w[i] && k + 1 < n; ++i)
    {
        const unsigned c = static_cast<unsigned>(w[i]);
        char o = '?';
        if ((c >= 0x20 && c < 0x7F) || (c >= 0xA0 && c <= 0xFF))
            o = static_cast<char>(c);
        else if (c == 0x2018 || c == 0x2019)
            o = '\'';
        else if (c < 0x20)
            o = ' ';
        else
            ++bad;
        out[k++] = o;
    }
    out[k] = 0;
    return !(k && bad * 2 > static_cast<int>(k));
}

// The game's rich text made plain: [tags], <markup>, {placeholders} and %s / %d dropped, runs of spaces collapsed, trimmed.
void CleanText(char* s)
{
    char* o = s;
    char close = 0;
    bool space = true;
    for (const char* i = s; *i; ++i)
    {
        const char c = *i;
        if (close)
        {
            if (c == close)
                close = 0;
            continue;
        }
        if (c == '[' || c == '<' || c == '{')
        {
            close = c == '[' ? ']' : c == '<' ? '>' : '}';
            continue;
        }
        const char d = i[1];
        if (c == '%' && ((d >= '0' && d <= '9') || (d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z')))
        {
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t')
        {
            if (!space)
                *o++ = ' ';
            space = true;
            continue;
        }
        *o++ = c;
        space = false;
    }
    while (o > s && o[-1] == ' ')
        --o;
    *o = 0;
}

// ---- THE GAME'S TEXT (GRB.exe+12842F0's lookup, read only) ----
// mgr = [GRB.exe+5A673A0] (skipped while [mgr+0xD0] != 0); its tables: handle list [mgr+0x28], u16 count +0x32. FIRST PASS: the
// first table T with a filter U = Resolve(T+0x40) -- an id found in U's sorted int array (+0x10, count +0x18 & 0x3FFFFFFF) has no
// text (the lookup returns false; verify: "a read-only port should copy the first pass's id filter too"). SECOND PASS: each
// table's two sub-tables S = Resolve(T+0x28) / Resolve(T+0x30): S+0x18 = 16-byte records {wchar* text, int id at +8} sorted by
// id, count [S+0x20] & 0x0FFFFFFF (binary search, one read a step). Not there = the compressed bank S+0x28, which the game
// decodes (GRB.exe+1299160) and we don't (the next table is tried). The manager's lock (+0xA0) isn't taken: the tables change
// only with the language. Cached per loc id.
struct LocEntry
{
    int status = 0; // 1 found, 0 not in the plain arrays, 2 excluded by the filter
    std::string text;
};
struct LocState
{
    std::map<uint32_t, LocEntry> cache;
    int found = 0, missing = 0, excluded = 0;
    const char* why = "not read yet";
};
LocState g_loc;

// The first index whose int key (at base + i * stride + keyOff) is >= key, if it equals key.
bool FindSorted(uintptr_t base, uint32_t count, size_t stride, size_t keyOff, int key, uint32_t* at)
{
    uint32_t lo = 0, hi = count;
    while (lo < hi)
    {
        const uint32_t mid = lo + (hi - lo) / 2;
        int v = 0;
        if (!Read(base + static_cast<uintptr_t>(mid) * stride + keyOff, &v))
            return false;
        if (v < key)
            lo = mid + 1;
        else
            hi = mid;
    }
    int v = 0;
    if (lo >= count || !Read(base + static_cast<uintptr_t>(lo) * stride + keyOff, &v) || v != key)
        return false;
    *at = lo;
    return true;
}

// 1 = found (*text, cleaned), 0 = no plain text (*excluded: the filter has it), -1 = the manager isn't readable now (not cached).
int LocLookup(uint32_t id, std::string* text, bool* excluded, const char** why)
{
    *excluded = false;
    uintptr_t mgr = 0, tables = 0;
    uint16_t nt = 0;
    int busy = 0;
    if (!Read(Base() + kLocMgr, &mgr) || mgr < 0x10000 || !Read(mgr + 0xD0, &busy) || !Read(mgr + 0x28, &tables) || !Read(mgr + 0x32, &nt) || nt > 64 ||
        (nt && tables < 0x10000))
    {
        *why = "no loc manager [GRB.exe+5A673A0]";
        return -1;
    }
    if (busy)
    {
        *why = "the loc manager is busy (+0xD0 set)";
        return -1;
    }
    if (!nt)
    {
        *why = "no loc tables yet"; // (a load: not cached as missing)
        return -1;
    }
    uintptr_t tl[64] = {};
    if (nt && !ReadBytes(tables, tl, sizeof(uintptr_t) * nt))
    {
        *why = "the loc tables aren't readable";
        return -1;
    }
    const int key = static_cast<int>(id);
    for (int i = 0; i < nt; ++i)
    {
        const uintptr_t T = ResolveP(tl[i]);
        uintptr_t up = 0;
        const uintptr_t U = T && Read(T + 0x40, &up) ? ResolveP(up) : 0;
        if (!T || !U)
            continue;
        uintptr_t ids = 0;
        uint32_t c = 0, at = 0;
        if (Read(U + 0x10, &ids) && Read(U + 0x18, &c))
        {
            c &= 0x3FFFFFFFu;
            if (c && c < 0x1000000u && ids >= 0x10000 && FindSorted(ids, c, 4, 0, key, &at))
            {
                *excluded = true;
                *why = "excluded by the first table's filter";
                return 0;
            }
        }
        break; // (the game checks the first table with a filter only)
    }
    for (int i = 0; i < nt; ++i)
    {
        const uintptr_t T = ResolveP(tl[i]);
        if (!T)
            continue;
        for (uintptr_t off : {uintptr_t{0x28}, uintptr_t{0x30}})
        {
            uintptr_t sp = 0, arr = 0, p = 0;
            uint32_t c = 0, at = 0;
            const uintptr_t S = Read(T + off, &sp) ? ResolveP(sp) : 0;
            if (!S || !Read(S + 0x18, &arr) || !Read(S + 0x20, &c))
                continue;
            c &= 0x0FFFFFFFu;
            if (!c || c > 0x1000000u || arr < 0x10000 || !FindSorted(arr, c, 16, 8, key, &at))
                continue;
            char buf[96];
            if (!Read(arr + 16 * static_cast<uintptr_t>(at), &p) || !ReadWide(p, buf, sizeof(buf)))
                continue;
            CleanText(buf);
            *text = buf;
            *why = "ok";
            return 1;
        }
    }
    *why = "not in the tables' plain arrays (the compressed bank isn't read)";
    return 0;
}

// The game's text for loc id `id` ("" = none; cached -- a manager not readable yet isn't).
const std::string& LocText(uint32_t id)
{
    static const std::string none;
    if (!id)
        return none;
    const auto it = g_loc.cache.find(id);
    if (it != g_loc.cache.end())
        return it->second.text;
    std::string text;
    bool excluded = false;
    const char* why = "";
    const int r = LocLookup(id, &text, &excluded, &why);
    g_loc.why = why;
    if (r < 0)
        return none;
    if (g_loc.cache.size() >= 4096)
        g_loc.cache.clear();
    LocEntry& e = g_loc.cache[id];
    e.status = r > 0 ? 1 : excluded ? 2 : 0;
    e.text = std::move(text);
    if (r > 0)
        ++g_loc.found;
    else if (excluded)
        ++g_loc.excluded;
    else
        ++g_loc.missing;
    return e.text;
}

// ---- THE HINT TABLE (context 0x28) ----
// [GRB.exe+5B615D0]: +0x18 an array of 16-byte records {int ctx, qword handle list at +4, u16 count at +0xE}, the record count
// u16 at +0x22 (ctx < 0xA8); each handle resolves to a descriptor R, the lookup's match R+0x18 == id (its first). Context 0x28 =
// the interaction prompts (looked up there: the vehicle's 0x11 / 0x103 GRB.exe+2B56390, the body's 0x103 GRB.exe+301B050, 0x10B
// GRB.exe+2AFDC00 and every AddPrompt id): a descriptor there is the game's own "this action has a prompt" (an inference, verify
// 5). Rebuilt when the table, its context 0x28 list or that count changes (checked every 1 s).
struct HintRec
{
    int ctx = 0;
    uintptr_t list = 0;
    uint16_t count = 0;
};
constexpr int kMaxHintRecs = 256;
int ReadHintRecs(HintRec* out, uintptr_t* table, const char** why)
{
    uintptr_t T = 0, recs = 0;
    uint16_t n = 0;
    if (!Read(Base() + kHintTable, &T) || T < 0x10000 || !Read(T + 0x18, &recs) || !Read(T + 0x22, &n) || (n && recs < 0x10000))
    {
        *why = "no hint table [GRB.exe+5B615D0]";
        return -1;
    }
    if (n > kMaxHintRecs)
    {
        *why = "the hint table has over 256 records";
        return -1;
    }
    static uint8_t raw[kMaxHintRecs * 16];
    if (n && !ReadBytes(recs, raw, 16u * n))
    {
        *why = "the hint table's records aren't readable";
        return -1;
    }
    for (int i = 0; i < n; ++i)
    {
        memcpy(&out[i].ctx, raw + 16 * i, 4);
        memcpy(&out[i].list, raw + 16 * i + 4, 8);
        memcpy(&out[i].count, raw + 16 * i + 0xE, 2);
    }
    *table = T;
    return n;
}
struct HintMap
{
    bool ok = false;
    uintptr_t table = 0, list = 0;
    uint16_t count = 0;
    int ids = 0;
    unsigned long long checkAt = 0;
    const char* why = "not read yet";
    Desc d[kActionIds]; // context 0x28's descriptor per action id (R 0 = none)
};
HintMap g_hint;
HintRec g_hintRecs[kMaxHintRecs];

void RefreshHints(unsigned long long now, bool force)
{
    HintMap& h = g_hint;
    if (!force && h.checkAt && Age(now, h.checkAt) < 1000)
        return;
    h.checkAt = now;
    uintptr_t T = 0;
    const char* why = "";
    const int n = ReadHintRecs(g_hintRecs, &T, &why);
    const HintRec* r28 = nullptr;
    for (int i = 0; i < n && !r28; ++i)
        if (g_hintRecs[i].ctx == kPromptCtx)
            r28 = &g_hintRecs[i];
    static int logs = 0;
    auto fail = [&](const char* w) {
        if ((h.ok || h.why != w) && logs++ < 20)
            BPVR_LOG("prompts: hint table: %s -- new interaction ids aren't recognised (the fixed table's only)", w);
        h.ok = false;
        h.why = w;
        h.ids = 0;
    };
    if (n < 0)
        return fail(why);
    if (!r28)
        return fail("the hint table has no context 0x28");
    if (!r28->count || r28->count > 4096 || r28->list < 0x10000)
        return fail("context 0x28's list isn't usable");
    if (h.ok && T == h.table && r28->list == h.list && r28->count == h.count)
        return;
    std::vector<uintptr_t> ptrs(r28->count);
    if (!ReadBytes(r28->list, ptrs.data(), sizeof(uintptr_t) * ptrs.size()))
        return fail("context 0x28's list isn't readable");
    for (Desc& d : h.d)
        d = Desc{};
    int ids = 0;
    for (uintptr_t p : ptrs)
    {
        Desc d;
        if (ReadDesc(p, &d) && d.action < static_cast<uint32_t>(kActionIds) && !h.d[d.action].R)
        {
            h.d[d.action] = d;
            ++ids;
        }
    }
    if (!ids)
        return fail("no descriptor in context 0x28 resolved");
    h.ok = true;
    h.why = "ok";
    h.table = T;
    h.list = r28->list;
    h.count = r28->count;
    h.ids = ids;
    if (logs++ < 20)
        BPVR_LOG("prompts: hint table %p: context 0x28 has %u descriptors for %d action ids", reinterpret_cast<void*>(T), static_cast<unsigned>(r28->count), ids);
}

// ---- THE CONTEXT SET (the input manager's pushed layers) ----
// [mgr+0x718] = 12-byte layer records {qword context list, u16 count at +0xA}, the layer count u16 at [mgr+0x722]; a context: +8
// its id, +0x18 its 32-byte action entries (u16 count +0x22). Read lock-free (the manager's lock +0x730 isn't taken). The
// SIGNATURE = a hash of the context ids in GetBinding's order (layers top-down, each layer's contexts last to first), taken as
// the current one after 3 frames in a row (a torn read during a push / pop lasts a frame).
struct CtxRef
{
    uintptr_t ctx;
    int id, layer;
};
constexpr int kMaxCtx = 128;
struct InputCtx
{
    CtxRef c[kMaxCtx];
    int n = 0;
    uint64_t sig = 0;
};
bool ReadContexts(uintptr_t mgr, InputCtx* out)
{
    out->n = 0;
    uintptr_t layers = 0;
    uint16_t nl = 0;
    if (!Read(mgr + 0x718, &layers) || !Read(mgr + 0x722, &nl) || nl > 64 || (nl && layers < 0x10000))
        return false;
    uint8_t recs[64 * 12];
    if (nl && !ReadBytes(layers, recs, 12u * nl))
        return false;
    uint64_t h = 1469598103934665603ull; // (FNV-1a)
    auto mix = [&](uint32_t v) {
        for (int b = 0; b < 4; ++b)
        {
            h ^= (v >> (8 * b)) & 0xFFu;
            h *= 1099511628211ull;
        }
    };
    uintptr_t cl[256];
    for (int li = nl - 1; li >= 0; --li)
    {
        uintptr_t list = 0;
        uint16_t cnt = 0;
        memcpy(&list, recs + 12 * li, 8);
        memcpy(&cnt, recs + 12 * li + 0xA, 2);
        if (!cnt)
            continue;
        if (cnt > 256 || list < 0x10000 || !ReadBytes(list, cl, sizeof(uintptr_t) * cnt))
            return false;
        mix(0xFFFF0000u | static_cast<uint32_t>(li));
        for (int ci = cnt - 1; ci >= 0; --ci)
        {
            int id = -1;
            if (cl[ci] < 0x10000 || !Read(cl[ci] + 8, &id))
                continue;
            if (out->n < kMaxCtx)
                out->c[out->n++] = CtxRef{cl[ci], id, li};
            mix(static_cast<uint32_t>(id));
        }
    }
    out->sig = h;
    return true;
}
struct SigState
{
    bool have = false;
    uint64_t cur = 0, pend = 0;
    int pendFrames = 0, nCtx = 0;
};
SigState g_sig;
InputCtx g_ctxNow; // (this frame's read; Frame's thread only)

// ---- THE BUTTON PER ACTION (the game's own bindings) ----
// PadForAction(id) = GetBinding GRB.exe+12458A0's walk, read only: the contexts top-down (the snapshot below), in each the first
// 32-byte entry with that id {u32 id, +4 qword binding list, u16 count +0xE, +0x10 the current binding}, its first binding with
// device +0x14 == 0 (the pad: the UI's icon code GRB.exe+2B112C0 asks device 0) or 3 (any); none = the next context down (as the
// game does). The context blockers (+0x28 vt+0x18) can't be asked without a call: ignored (the dump lists the lower contexts
// binding the same id). The binding's inputs (GetInputDescription GRB.exe+256D700): +0x90 -> list +0x50 (u16 count +0x5A), the
// input whose device +0x14 is the binding's (device 3: the pad's 0) -> its pad codes at +0x38 (u16 count +0x42). Binding +0x80 =
// the LB / RB swap flag: logged (the dump), not followed -- its meaning isn't seen yet.
// THE PAD CODES (the pad name table GRB.exe+4569DC0: Button1-4, PadDown / Left / Up / Right, Select, Start, ShoulderLeft1 / 2,
// ShoulderRight1 / 2, StickLeft / Right): 0 A, 1 B, 2 X, 3 Y, 4 D-pad down, 5 left, 6 up, 7 right, 8 Back, 9 Start, 10 LB, 11 LT,
// 12 RB, 13 RT, 14 LS, 15 RS (the stick directions 0x28..0x2F: no button). That the bindings use this numbering is LIKELY, not
// proven: CheckMapping tests it on the ids whose button the logs showed.
const uint16_t kCodeBit[16] = {0x1000, 0x2000, 0x4000, 0x8000, 0x0002, 0x0004, 0x0001, 0x0008,
                               0x0020, 0x0010, 0x0100, vrinput::kPadBitLT, 0x0200, vrinput::kPadBitRT, 0x0040, 0x0080};
const char* const kCodeName[16] = {"A", "B", "X", "Y", "D-pad down", "D-pad left", "D-pad up", "D-pad right", "Back", "Start", "LB", "LT", "RB", "RT", "LS", "RS"};
uint16_t CodeBit(uint32_t c) { return c < 16 ? kCodeBit[c] : 0; }
const char* CodeName(uint32_t c) { return c < 16 ? kCodeName[c] : c >= 0x28 && c <= 0x2B ? "left stick" : c >= 0x2C && c <= 0x2F ? "right stick" : "?"; }
bool ModifierCode(uint32_t c) { return c >= 10 && c <= 13; } // (a chord's shoulder / trigger: the other code is the button)
const char* BitName(uint16_t bit)
{
    for (int c = 0; c < 16; ++c)
        if (kCodeBit[c] == bit)
            return kCodeName[c];
    return "?";
}

struct PadBind
{
    bool found = false; // an entry with a pad binding (device 0 / 3)
    int ctxId = -1, device = -1, nCodes = 0;
    uint32_t code[2] = {};
    uint8_t swap = 0;
    uint16_t bit = 0, modBit = 0; // the XInput bit (0: the code is no button), a chord's modifier
    uintptr_t binding = 0;
};
struct BindCtx
{
    uintptr_t ctx;
    int id, layer, first, count; // its entries: buf[32 * first ...], count of them
};
// THE SNAPSHOT: every pushed context's entry array, copied at a context change (the signature) and every 1 s; PadForAction's
// results cached per snapshot (gen).
struct BindSnap
{
    bool ok = false;
    uint64_t sig = 0;
    unsigned long long at = 0;
    std::vector<BindCtx> ctx;
    std::vector<uint8_t> buf;
    uint32_t gen = 1;
    int mapVerdict = 0; // 0 not checked yet, 1 verified (a known id matched, none mismatched), -1 mismatched: the table's buttons
    uint32_t verifiedBy = 0;
};
BindSnap g_bs;
PadBind g_bind[kActionIds];
uint32_t g_bindGen[kActionIds] = {};

void RefreshBindings(const InputCtx& ic, unsigned long long now, bool force)
{
    BindSnap& b = g_bs;
    if (!force && b.ok && b.sig == ic.sig && Age(now, b.at) < 1000)
        return;
    b.ctx.clear();
    b.buf.clear();
    int total = 0;
    for (int i = 0; i < ic.n; ++i)
    {
        uintptr_t entries = 0;
        uint16_t n = 0;
        if (!Read(ic.c[i].ctx + 0x18, &entries) || !Read(ic.c[i].ctx + 0x22, &n) || !n || n > 1024 || entries < 0x10000 || total + n > 16384)
            continue;
        const size_t at = b.buf.size();
        b.buf.resize(at + 32u * n);
        if (!ReadBytes(entries, b.buf.data() + at, 32u * n))
        {
            b.buf.resize(at);
            continue;
        }
        b.ctx.push_back(BindCtx{ic.c[i].ctx, ic.c[i].id, ic.c[i].layer, total, static_cast<int>(n)});
        total += n;
    }
    b.ok = !b.ctx.empty();
    b.sig = ic.sig;
    b.at = now;
    if (++b.gen == 0)
        b.gen = 1;
}

void ReadPadCodes(uintptr_t binding, int device, PadBind* r)
{
    uintptr_t io = 0, list = 0, codes = 0, pick = 0;
    uint16_t nIn = 0, n = 0;
    if (!Read(binding + 0x90, &io) || io < 0x10000 || !Read(io + 0x50, &list) || list < 0x10000 || !Read(io + 0x5A, &nIn) || !nIn || nIn > 16)
        return;
    uintptr_t ins[16] = {};
    if (!ReadBytes(list, ins, sizeof(uintptr_t) * nIn))
        return;
    for (int pass = 0; pass < 2 && !pick; ++pass)
        for (int i = 0; i < nIn && !pick; ++i)
        {
            int dev = -1;
            if (ins[i] >= 0x10000 && Read(ins[i] + 0x14, &dev) && dev == (pass == 0 ? device : 0))
                pick = ins[i];
        }
    uint32_t c[2] = {};
    if (!pick || !Read(pick + 0x38, &codes) || !Read(pick + 0x42, &n) || !n || n > 8 || codes < 0x10000 || !ReadBytes(codes, c, 4u * std::min<uint16_t>(n, 2)))
        return;
    r->nCodes = n;
    r->code[0] = c[0];
    r->code[1] = n > 1 ? c[1] : 0;
}

const PadBind& PadForAction(uint32_t id)
{
    static const PadBind none;
    if (id >= static_cast<uint32_t>(kActionIds) || !g_bs.ok)
        return none;
    if (g_bindGen[id] == g_bs.gen)
        return g_bind[id];
    PadBind r;
    for (const BindCtx& c : g_bs.ctx)
    {
        const uint8_t* e = g_bs.buf.data() + 32u * static_cast<size_t>(c.first);
        int i = 0;
        for (; i < c.count; ++i, e += 32)
        {
            uint32_t eid = 0;
            memcpy(&eid, e, 4);
            if (eid == id)
                break;
        }
        if (i >= c.count)
            continue;
        uintptr_t bl = 0;
        uint16_t nb = 0;
        memcpy(&bl, e + 4, 8);
        memcpy(&nb, e + 0xE, 2);
        uintptr_t bs[16] = {};
        if (bl < 0x10000 || !nb || nb > 16 || !ReadBytes(bl, bs, sizeof(uintptr_t) * nb))
            continue;
        for (int k = 0; k < nb && !r.found; ++k)
        {
            int dev = -1;
            if (bs[k] < 0x10000 || !Read(bs[k] + 0x14, &dev) || (dev != 0 && dev != 3))
                continue;
            r.found = true;
            r.binding = bs[k];
            r.device = dev;
            r.ctxId = c.id;
            Read(bs[k] + 0x80, &r.swap);
            ReadPadCodes(bs[k], dev, &r);
        }
        if (r.found)
            break;
    }
    if (r.nCodes == 1)
        r.bit = CodeBit(r.code[0]);
    else if (r.nCodes >= 2)
    {
        // A CHORD (two codes): the shoulder / trigger one is the modifier, the other the button (two of a kind: the second).
        const int main = ModifierCode(r.code[1]) && !ModifierCode(r.code[0]) ? 0 : 1;
        r.bit = CodeBit(r.code[main]);
        r.modBit = CodeBit(r.code[1 - main]);
    }
    g_bind[id] = r;
    g_bindGen[id] = g_bs.gen;
    return g_bind[id];
}

// THE MAPPING CHECK (every frame; PadForAction is cached per snapshot): the ids whose button the logs showed -- 0x16F / 0x100 X,
// 0x103 RS, 0x1A9 Y -- judged only while the game polls them (asked this frame: the gameplay binding in force, not a menu's or a
// vehicle's). Before any match, one bound to another button: the numbering isn't what was assumed (or the game's controls were
// rebound) -- the table's buttons only for the session, logged once with the codes. One matching (none mismatching first):
// verified, logged once; a mismatch after that is logged once and changes nothing (a match can't come from a wrong numbering).
void CheckMapping(bool haveAsked)
{
    BindSnap& b = g_bs;
    if (b.mapVerdict < 0 || !b.ok || !haveAsked)
        return;
    static const struct
    {
        uint16_t id, bit;
    } kKnown[] = {{0x16F, 0x4000}, {0x100, 0x4000}, {0x103, 0x0080}, {0x1A9, 0x8000}};
    for (const auto& k : kKnown)
    {
        if (!((g_askedNow[k.id >> 5] >> (k.id & 31)) & 1u))
            continue;
        const PadBind& p = PadForAction(k.id);
        if (!p.found || !p.nCodes)
            continue;
        if (p.bit != k.bit || p.modBit)
        {
            if (b.mapVerdict > 0)
            {
                static bool logged = false;
                if (!logged)
                {
                    logged = true;
                    BPVR_LOG("prompts: action 0x%X is bound to pad code %u (%s) in context 0x%X, the logs saw %s -- the mapping stays verified (by 0x%X): "
                             "a context-specific or rebound binding, shown as the game binds it",
                             k.id, p.code[p.nCodes > 1 ? 1 : 0], CodeName(p.code[p.nCodes > 1 ? 1 : 0]), p.ctxId, BitName(k.bit), b.verifiedBy);
                }
                continue;
            }
            b.mapVerdict = -1;
            BPVR_LOG("prompts: button mapping MISMATCH: action 0x%X is bound to pad code %u%s%s (%s) in context 0x%X, the logs saw %s -- the pad code "
                     "numbering isn't what was assumed (or the game's controls were rebound): the prompts take the fixed table's buttons this session",
                     k.id, p.code[0], p.nCodes > 1 ? " + " : "", p.nCodes > 1 ? std::to_string(p.code[1]).c_str() : "", CodeName(p.code[p.nCodes > 1 ? 1 : 0]),
                     p.ctxId, BitName(k.bit));
            return;
        }
        if (!b.mapVerdict)
        {
            b.mapVerdict = 1;
            b.verifiedBy = k.id;
            BPVR_LOG("prompts: button mapping verified: action 0x%X -> pad code %u = %s (context 0x%X), as the logs saw -- the prompts take the game's "
                     "own bindings",
                     k.id, p.code[0], CodeName(p.code[0]), p.ctxId);
        }
    }
}

// The button for action id: the binding walk (verified -- or not checked yet and the id has no table row), else the table's;
// 0 = none. how: where it came from (logs).
uint16_t ButtonFor(uint32_t id, uint16_t* modBit, const char** how)
{
    *modBit = 0;
    const PromptDef* row = TableRow(id);
    const PadBind& b = PadForAction(id);
    if (g_bs.mapVerdict >= 0 && b.found && b.bit && (g_bs.mapVerdict > 0 || !row))
    {
        *modBit = b.modBit;
        *how = g_bs.mapVerdict > 0 ? "binding" : "binding, mapping not checked yet";
        return b.bit;
    }
    if (row)
    {
        *how = "table";
        return row->bit;
    }
    *how = g_bs.mapVerdict < 0 ? "the button mapping mismatched" : !g_bs.ok ? "no binding snapshot" : !b.found ? "no pad binding" : "its pad code is no button";
    return 0;
}

// ---- THE BASELINE (the ids polled every frame, per context signature) ----
// prompts.md 2: a world interaction is asked only while available; other code polls its ids every frame (A's 0x10C ...), and
// which ones depends on the contexts pushed (vehicle, menu, carrying). So per signature: LEARNT in the first 2 s of each
// appearance (asked in >= 90% of the frames, at least 10 frames) and added to what the signature learnt before (a union); then
// 10 s windows ADD ids asked in >= 98% of their frames and DROP ids asked in none. The fixed table's ids are never baselined
// (asked only while available, per the logs; the seat's 0x11 has SeatRule). Until a signature has learnt (its first 2 s), only
// the table's ids are candidates. THE COST of the window: an interaction the table doesn't know, stood at for 10 s, is
// baselined (hidden) until a window passes without it.
struct Bits
{
    uint32_t w[kAskedWords] = {};
    bool Has(uint32_t id) const { return id < static_cast<uint32_t>(kActionIds) && ((w[id >> 5] >> (id & 31)) & 1u); }
    void Set(uint32_t id) { w[id >> 5] |= 1u << (id & 31); }
    void Clear(uint32_t id) { w[id >> 5] &= ~(1u << (id & 31)); }
    int Count() const
    {
        int n = 0;
        for (uint32_t v : w)
            for (; v; v &= v - 1)
                ++n;
        return n;
    }
};
struct Baseline
{
    std::map<uint64_t, Bits> known;
    bool learning = false;
    unsigned long long learnAt = 0, winAt = 0;
    int learnFrames = 0, winFrames = 0;
    uint16_t learnCount[kActionIds] = {}, winCount[kActionIds] = {};
};
Baseline g_base;
const Bits* BaselineFor(uint64_t sig)
{
    const auto it = g_base.known.find(sig);
    return it == g_base.known.end() ? nullptr : &it->second;
}

void BaselineFrame(uint64_t sig, bool sigNew, unsigned long long now, bool watch)
{
    Baseline& b = g_base;
    if (sigNew)
    {
        b.learning = true;
        b.learnAt = b.winAt = now;
        b.learnFrames = b.winFrames = 0;
        memset(b.learnCount, 0, sizeof(b.learnCount));
        memset(b.winCount, 0, sizeof(b.winCount));
    }
    for (int i = 0; i < kActionIds; ++i)
        if ((g_askedNow[i >> 5] >> (i & 31)) & 1u)
        {
            if (b.learning && b.learnCount[i] < 0xFFFF)
                ++b.learnCount[i];
            if (b.winCount[i] < 0xFFFF)
                ++b.winCount[i];
        }
    if (b.learning)
        ++b.learnFrames;
    ++b.winFrames;
    if (b.learning && Age(now, b.learnAt) >= 2000 && b.learnFrames >= 10)
    {
        const bool first = b.known.find(sig) == b.known.end();
        if (first && b.known.size() >= 64)
            b.known.clear(); // (a bound on the map; signatures come back and learn again)
        Bits& k = b.known[sig];
        Bits added;
        for (int i = 0; i < kActionIds; ++i)
            if (b.learnCount[i] * 10 >= b.learnFrames * 9 && !TableRow(i) && !k.Has(i))
            {
                k.Set(i);
                added.Set(i);
            }
        b.learning = false;
        b.winAt = now;
        b.winFrames = 0;
        memset(b.winCount, 0, sizeof(b.winCount));
        if (watch && (first || added.Count()) && PromptLine(now))
            BPVR_LOG("prompt watch: baseline of context set %016llX (%s): +%d polled every frame, %d in all: %s", static_cast<unsigned long long>(sig),
                     first ? "new" : "seen before", added.Count(), k.Count(), IdList(added.w, 48).c_str());
    }
    else if (!b.learning && Age(now, b.winAt) >= 10000)
    {
        const auto it = b.known.find(sig);
        if (it != b.known.end() && b.winFrames >= 50)
        {
            Bits& k = it->second;
            Bits add, drop;
            for (int i = 0; i < kActionIds; ++i)
            {
                if (!k.Has(i) && !TableRow(i) && b.winCount[i] * 50 >= b.winFrames * 49)
                {
                    k.Set(i);
                    add.Set(i);
                }
                else if (k.Has(i) && !b.winCount[i])
                {
                    k.Clear(i);
                    drop.Set(i);
                }
            }
            if (watch && (add.Count() || drop.Count()) && PromptLine(now))
                BPVR_LOG("prompt watch: baseline of context set %016llX after 10 s: added %s; dropped %s", static_cast<unsigned long long>(sig),
                         add.Count() ? IdList(add.w, 24).c_str() : "none", drop.Count() ? IdList(drop.w, 24).c_str() : "none");
        }
        b.winAt = now;
        b.winFrames = 0;
        memset(b.winCount, 0, sizeof(b.winCount));
    }
}

// ---- THE SEAT'S 0x11 (verify prompts 1: 0x11 is enter AND exit) ----
// On foot it shows as "Enter". Seated, the first 2 s of each boarding (vehicle::AttachCount) count the frames 0x11 is asked: in
// >= 90% of them the game asks it every seated frame (no "exit possible" signal in it) -- not shown seated; else "Exit" whenever
// it is asked. Boarding / leaving: not shown.
struct SeatRule
{
    bool seated = false;
    unsigned attach = 0;
    unsigned long long at = 0;
    int frames = 0, asked = 0;
    int verdict = -1; // -1 counting, 0 asked only at times ("Exit" when asked), 1 asked every seated frame (not shown seated)
};
SeatRule g_seat;
void SeatFrame(unsigned long long now, bool haveAsked)
{
    SeatRule& r = g_seat;
    if (vehicle::CurrentPhase() != vehicle::Phase::Seated)
    {
        r.seated = false;
        return;
    }
    const unsigned attach = vehicle::AttachCount();
    if (!r.seated || attach != r.attach)
    {
        r = SeatRule{};
        r.seated = true;
        r.attach = attach;
        r.at = now;
    }
    if (r.verdict >= 0 || !haveAsked)
        return;
    ++r.frames;
    r.asked += static_cast<int>((g_askedNow[kVehicleAction >> 5] >> (kVehicleAction & 31)) & 1u);
    if (Age(now, r.at) >= 2000 && r.frames >= 10)
    {
        r.verdict = r.asked * 10 >= r.frames * 9 ? 1 : 0;
        static int logs = 0;
        if (logs++ < 20)
            BPVR_LOG("prompts: vehicle seat: 0x11 asked in %d of %d frames (the first 2 s) -> %s", r.asked, r.frames,
                     r.verdict ? "asked every seated frame: no 'Exit' prompt while seated" : "asked only at times: 'Exit' shown when asked");
    }
}
// 0x11's verb now, or nullptr = not shown (user's rule: "Enter" on foot, "Exit" seated).
const char* VehicleVerb()
{
    const vehicle::Phase ph = vehicle::CurrentPhase();
    if (ph == vehicle::Phase::None)
        return "Enter";
    if (ph == vehicle::Phase::Seated && g_seat.seated && g_seat.verdict == 0)
        return "Exit";
    return nullptr;
}

// ---- THE HUD DATA STORE'S LISTS (properties 0x41 / 0x40) ----
// store = [[GRB.exe+5B5D628]+0x88] (the HUD manager's vtable checked): [store] = one holder per property id, the value V =
// [holder]; store+0xC = the reader / writer lock word (readers in the low 20 bits, a writer adds 0x100000). V (vtable
// GRB.exe+48DC478): +8 int ctx, +0xC int, +0x10 the entries, u32 +0x18 (count = >> 16) -- 0x40-byte entries (copy GRB.exe+2A4E110):
// +0 hold, +1 / +2 / +3 flags (+2: two qwords at +8 / +0x10 too), +0x18 the descriptor's handle, +0x20 the verb override (wchar*),
// +0x28 the object's name, +0x30 the icon, +0x38 the style, +0x3C the hold progress 0..1 (normal style only). NEVER LOCKED
// (ReadList): no writer bits, V's vtable and ctx (0x41: 0x28; 0x40: any, 0xA9 = none), at most 16 entries copied in one read and
// every pointer followed (the descriptors, the two strings); then the lock word (no writer), the holder (still V) and V's own
// fields read again (verify: a freed V can come back at the same address -- ABA); anything changed = the last list kept and read
// again next frame.
struct ListEntry
{
    Desc d;
    bool hold = false;
    float progress = -1.0f;
    uint32_t style = 0;
    uint8_t ef[3] = {};
    char verb[40] = "", object[40] = "";
};
struct StoreList
{
    int prop = 0;
    bool ok = false; // a list validated (kept over skipped frames)
    int ctx = -1, count = 0;
    ListEntry e[kMaxEntries];
    uintptr_t V = 0;
    int skips = 0, fails = 0;
    const char* why = "not read yet";
    // (Prompt watch) what was listed and since when
    uint32_t seenId[kMaxEntries] = {};
    unsigned long long seenAt[kMaxEntries] = {};
    int seenN = 0;
};
StoreList g_listA, g_listL; // properties 0x41 and 0x40

uintptr_t HudStore(const char** why)
{
    uintptr_t hm = 0, vt = 0, store = 0;
    if (!Read(Base() + kHudMgrGlobal, &hm) || hm < 0x10000)
        *why = "no HUD manager [GRB.exe+5B5D628]";
    else if (!Read(hm, &vt) || vt != Base() + kHudMgrVtable)
        *why = "the HUD manager's vtable isn't GRB.exe+4876A80";
    else if (!Read(hm + kHudStoreOff, &store) || store < 0x10000)
        *why = "no HUD data store (+0x88)";
    else
    {
        *why = "ok";
        return store;
    }
    return 0;
}

// 1 = read and validated (into L), 0 = skipped (a writer active, or the value changed during the read: L as it was), -1 failed.
int ReadList(uintptr_t store, int prop, StoreList& L, const char** why)
{
    uint32_t w1 = 0;
    if (!Read(store + 0xC, &w1))
    {
        *why = "the store's lock word isn't readable";
        return -1;
    }
    if (w1 & 0x7FF00000u)
    {
        *why = "a writer is active";
        return 0;
    }
    uintptr_t slots = 0, holder = 0, V = 0, vt = 0, arr = 0;
    int ctx = 0;
    uint32_t cw = 0;
    if (!Read(store, &slots) || slots < 0x10000 || !Read(slots + 8 * static_cast<uintptr_t>(prop), &holder) || holder < 0x10000 || !Read(holder, &V) || V < 0x10000)
    {
        *why = "the property has no value";
        return -1;
    }
    if (!Read(V, &vt) || vt != Base() + kListValueVt)
    {
        *why = "the value's vtable isn't GRB.exe+48DC478";
        return -1;
    }
    if (!Read(V + 8, &ctx) || !Read(V + 0x10, &arr) || !Read(V + 0x18, &cw))
    {
        *why = "the value isn't readable";
        return -1;
    }
    const bool none = ctx == kLegendNone;
    if (prop == kPropPrompts && ctx != kPromptCtx && !none)
    {
        *why = "its ctx isn't 0x28";
        return -1;
    }
    const int count = none ? 0 : static_cast<int>(cw >> 16);
    if (count > kMaxEntries)
    {
        *why = "over 16 entries";
        return -1;
    }
    static uint8_t raw[kMaxEntries * 0x40];
    if (count && (arr < 0x10000 || !ReadBytes(arr, raw, 0x40u * count)))
    {
        *why = "the entries aren't readable";
        return -1;
    }
    static ListEntry tmp[kMaxEntries];
    for (int i = 0; i < count; ++i)
    {
        const uint8_t* r = raw + 0x40 * i;
        ListEntry& e = tmp[i];
        e = ListEntry{};
        uintptr_t h = 0, verbP = 0, objP = 0;
        float prog = 0.0f;
        memcpy(&h, r + 0x18, 8);
        memcpy(&verbP, r + 0x20, 8);
        memcpy(&objP, r + 0x28, 8);
        memcpy(&e.style, r + 0x38, 4);
        memcpy(&prog, r + 0x3C, 4);
        e.hold = r[0] != 0;
        memcpy(e.ef, r + 1, 3);
        e.progress = e.style == kStyleNormal && std::isfinite(prog) ? std::clamp(prog, 0.0f, 1.0f) : -1.0f;
        ReadDesc(h, &e.d);
        if (ReadWide(verbP, e.verb, sizeof(e.verb)))
            CleanText(e.verb);
        else
            e.verb[0] = 0;
        if (ReadWide(objP, e.object, sizeof(e.object)))
            CleanText(e.object);
        else
            e.object[0] = 0;
    }
    // THE CHECK AFTER EVERY READ (the publisher swaps in a new V; verify's ABA note: V's own fields too)
    uint32_t w2 = 0, cw2 = 0;
    uintptr_t V2 = 0, vt2 = 0, arr2 = 0;
    int ctx2 = 0;
    if (!Read(store + 0xC, &w2) || (w2 & 0x7FF00000u) || !Read(holder, &V2) || V2 != V || !Read(V, &vt2) || vt2 != vt || !Read(V + 8, &ctx2) || ctx2 != ctx ||
        !Read(V + 0x10, &arr2) || arr2 != arr || !Read(V + 0x18, &cw2) || cw2 != cw)
    {
        *why = "the list changed during the read";
        return 0;
    }
    L.ctx = ctx;
    L.count = count;
    L.V = V;
    for (int i = 0; i < count; ++i)
        L.e[i] = tmp[i];
    *why = "ok";
    return 1;
}

// (Prompt watch) a list's changes: "+0x10D (loc N 'text', ...)" for a new entry, "-0x10D after N ms" for one gone.
void LogListChanges(StoreList& L, unsigned long long now)
{
    uint32_t ids[kMaxEntries];
    unsigned long long at[kMaxEntries];
    const int n = L.count;
    for (int i = 0; i < n; ++i)
        ids[i] = L.e[i].d.R ? L.e[i].d.action : 0xFFFFFFFFu;
    for (int k = 0; k < L.seenN; ++k)
    {
        bool still = false;
        for (int i = 0; i < n && !still; ++i)
            still = ids[i] == L.seenId[k];
        if (!still && PromptLine(now))
            BPVR_LOG("prompt list 0x%X: -0x%X after %llu ms", L.prop, L.seenId[k], Age(now, L.seenAt[k]));
    }
    for (int i = 0; i < n; ++i)
    {
        at[i] = now;
        bool seen = false;
        for (int k = 0; k < L.seenN && !seen; ++k)
            if (L.seenId[k] == ids[i])
            {
                seen = true;
                at[i] = L.seenAt[k];
            }
        if (seen || !PromptLine(now))
            continue;
        const ListEntry& e = L.e[i];
        if (!e.d.R)
        {
            BPVR_LOG("prompt list 0x%X (ctx 0x%X): + an entry whose descriptor doesn't resolve (style %08X)", L.prop, L.ctx, e.style);
            continue;
        }
        BPVR_LOG("prompt list 0x%X (ctx 0x%X): +0x%X (loc %u '%s', verb '%s', object '%s', hold %d progress %.2f, style %08X, flags %02X %02X %02X, R+0x30 %02X %02X "
                 "%02X %02X %02X, secondary 0x%X)",
                 L.prop, L.ctx, e.d.action, e.d.loc, LocText(e.d.loc).c_str(), e.verb, e.object, e.hold ? 1 : 0, e.progress, e.style, e.ef[0], e.ef[1], e.ef[2],
                 e.d.flags[0], e.d.flags[1], e.d.flags[2], e.d.flags[3], e.d.flags[4], e.d.secondary);
    }
    for (int i = 0; i < n; ++i)
    {
        L.seenId[i] = ids[i];
        L.seenAt[i] = at[i];
    }
    L.seenN = n;
}

void UpdateList(uintptr_t store, const char* storeWhy, StoreList& L, int prop, unsigned long long now, bool watch)
{
    L.prop = prop;
    const char* why = storeWhy;
    const int r = store ? ReadList(store, prop, L, &why) : -1;
    static int logs = 0;
    if (r > 0)
    {
        if (!L.ok && logs++ < 30)
            BPVR_LOG("prompts: property 0x%X readable (ctx 0x%X, %d entr%s)%s", prop, L.ctx, L.count, L.count == 1 ? "y" : "ies",
                     prop == kPropPrompts ? ": the player-state prompts come from the game's own list" : "");
        L.ok = true;
        L.skips = L.fails = 0;
        L.why = why;
    }
    else if (r == 0)
    {
        // (a writer that never lets go: 30 frames, then as a failure)
        if (++L.skips > 30 && L.ok)
        {
            L.ok = false;
            L.count = 0;
            L.why = why;
            if (logs++ < 30)
                BPVR_LOG("prompts: property 0x%X skipped for 30 frames (%s): not used until it reads again", prop, why);
        }
    }
    else if (++L.fails >= 10)
    {
        if ((L.ok || L.why != why) && logs++ < 30)
            BPVR_LOG("prompts: property 0x%X not readable (%s)%s", prop, why,
                     prop == kPropPrompts ? ": focus / traversal prompts only from the asked bitmap (the fixed table's)" : "");
        L.ok = false;
        L.count = 0;
        L.why = why;
    }
    if (watch && L.ok)
        LogListChanges(L, now);
}

bool InListA(uint32_t id)
{
    if (!g_listA.ok)
        return false;
    for (int i = 0; i < g_listA.count; ++i)
    {
        const Desc& d = g_listA.e[i].d;
        if (d.R && (d.action == id || (d.HasSecondary() && d.secondary == id)))
            return true;
    }
    return false;
}

// ---- THE ASKED BITMAP'S CANDIDATES (source W, the table's ids included) ----
// A candidate: a table row, or (the hint table read) a context-0x28 descriptor and not in the current signature's baseline (one
// learnt); never an id the store's list owns while it reads (0x41's AddPrompt ids, an id listed there); 0x11 only while
// VehicleVerb allows. DEBOUNCE: shown while asked in any of the last 6 frames, hidden 250 ms after the last.
struct AskedState
{
    unsigned long long lastFrame = 0, lastTick = 0, shownAt = 0;
    bool shown = false;
};
AskedState g_ask[kActionIds];

void AskedFrame(unsigned long long now, bool haveAsked, bool watch)
{
    const Bits* base = g_sig.have ? BaselineFor(g_sig.cur) : nullptr;
    const bool storeOk = g_listA.ok;
    for (int i = 0; i < kActionIds; ++i)
    {
        const uint32_t id = static_cast<uint32_t>(i);
        AskedState& st = g_ask[i];
        const PromptDef* row = TableRow(id);
        bool cand = row || (g_hint.ok && g_hint.d[i].R && base && !base->Has(id));
        if (cand && storeOk && (StorePromptId(id) || InListA(id)))
            cand = false;
        if (cand && id == kVehicleAction && !VehicleVerb())
            cand = false;
        if (!cand)
        {
            if (st.shown && watch && PromptLine(now))
                BPVR_LOG("prompt watch: asked candidate -0x%X after %llu ms (no longer a candidate)", id, Age(now, st.shownAt));
            st = AskedState{};
            continue;
        }
        if (haveAsked && ((g_askedNow[i >> 5] >> (i & 31)) & 1u))
        {
            st.lastFrame = g_frame;
            st.lastTick = now;
            if (!st.shown)
            {
                st.shown = true;
                st.shownAt = now;
                if (watch && PromptLine(now))
                {
                    const Desc& d = g_hint.d[i];
                    BPVR_LOG("prompt watch: asked candidate +0x%X (%s; loc %u '%s')", id, row ? "the fixed table" : "hint context 0x28, not in the baseline", d.loc,
                             d.R ? LocText(d.loc).c_str() : "");
                }
            }
        }
        const bool visible = st.lastTick && (g_frame - st.lastFrame < 6 || Age(now, st.lastTick) < 250);
        if (st.shown && !visible)
        {
            st.shown = false;
            if (watch && PromptLine(now))
                BPVR_LOG("prompt watch: asked candidate -0x%X after %llu ms", id, Age(now, st.shownAt));
        }
    }
}

// ---- THE MERGE (A, then W, then L; up to 3 a hand, 8 in all; the same button + verb once) ----
struct PromptOut
{
    uint16_t id = 0, bit = 0;
    int hand = -1;
    char label[8] = "";
    char verb[32] = "";
    bool hold = false, dim = false;
    float progress = -1.0f;
    uint8_t source = 0;
    const char* how = "";
};
struct PromptMerge
{
    PromptOut out[vrhud::kMaxPrompts];
    int n = 0, perHand[2] = {};
};
bool g_noButtonLogged[kActionIds] = {};

void NoButton(uint32_t id, const char* verb, const char* why)
{
    static int logs = 0;
    if (id < static_cast<uint32_t>(kActionIds) && !g_noButtonLogged[id] && logs < 100)
    {
        g_noButtonLogged[id] = true;
        ++logs;
        BPVR_LOG("prompts: 0x%X \"%s\" isn't shown: no pad button (%s)", id, verb, why);
    }
}

bool AddOut(PromptMerge& m, uint32_t id, uint16_t bit, uint16_t modBit, const char* verb, bool hold, float progress, bool dim, uint8_t source, const char* how)
{
    if (!bit)
    {
        if (g_bs.ok) // (no snapshot yet -- a load -- isn't an answer: not logged)
            NoButton(id, verb, how);
        return false;
    }
    int hand = -1;
    const char* lab = nullptr;
    if (!vrinput::PadButtonHand(bit, &hand, &lab) || !lab || (hand != 0 && hand != 1))
    {
        NoButton(id, verb, "its button is on no hand (Start / Back)");
        return false;
    }
    for (int k = 0; k < m.n; ++k)
        if (m.out[k].bit == bit && (m.out[k].id == id || strcmp(m.out[k].verb, verb) == 0))
            return false;
    if (m.n >= vrhud::kMaxPrompts || m.perHand[hand] >= vrhud::kMaxPromptsPerHand)
        return false;
    PromptOut& o = m.out[m.n++];
    ++m.perHand[hand];
    o.id = static_cast<uint16_t>(id);
    o.bit = bit;
    o.hand = hand;
    int mh = -1;
    const char* ml = nullptr;
    if (modBit && vrinput::PadButtonHand(modBit, &mh, &ml) && ml)
        snprintf(o.label, sizeof(o.label), "%s+%s", ml, lab);
    else
        snprintf(o.label, sizeof(o.label), "%s", lab);
    snprintf(o.verb, sizeof(o.verb), "%s", verb);
    o.hold = hold;
    o.dim = dim;
    o.progress = progress;
    o.source = source;
    o.how = how;
    return true;
}

// The verb: the entry's override, else the game's text for the loc id, else the table's, else "Use".
const char* ChooseVerb(uint32_t id, const char* overrideText, uint32_t loc, char* out, size_t n)
{
    if (overrideText && overrideText[0])
    {
        snprintf(out, n, "%s", overrideText);
        return "override";
    }
    if (loc)
    {
        const std::string& t = LocText(loc);
        if (!t.empty())
        {
            snprintf(out, n, "%s", t.c_str());
            return "game text";
        }
    }
    if (const PromptDef* row = TableRow(id))
    {
        snprintf(out, n, "%s", row->verb);
        return "table";
    }
    snprintf(out, n, "Use");
    return "default";
}

void AddList(PromptMerge& m, const StoreList& L, uint8_t source)
{
    if (!L.ok || L.ctx == kLegendNone)
        return;
    for (int i = 0; i < L.count; ++i)
    {
        const ListEntry& e = L.e[i];
        if (!e.d.R || e.d.action >= static_cast<uint32_t>(kActionIds))
            continue; // (logged by Prompt watch)
        char verb[32];
        ChooseVerb(e.d.action, e.verb, e.d.loc, verb, sizeof(verb));
        if (e.d.action == kVehicleAction)
        {
            // (a list the game shows itself: no seat rule -- "Enter" on foot, "Exit" seated, nothing while boarding / leaving)
            const vehicle::Phase ph = vehicle::CurrentPhase();
            if (ph != vehicle::Phase::None && ph != vehicle::Phase::Seated)
                continue;
            snprintf(verb, sizeof(verb), "%s", ph == vehicle::Phase::None ? "Enter" : "Exit");
        }
        const PromptDef* row = TableRow(e.d.action);
        const bool hold = e.hold || (row && row->hold);
        const float progress = e.hold ? e.progress : -1.0f;
        const bool dim = e.style == kStyleOdd1 || e.style == kStyleOdd2;
        uint16_t mod = 0;
        const char* how = "";
        const uint16_t bit = ButtonFor(e.d.action, &mod, &how);
        AddOut(m, e.d.action, bit, mod, verb, hold, progress, dim, source, how);
        // THE SECONDARY ACTION (R+0x30 / +0x28; the widget GRB.exe+34041E0 shows both buttons): a second prompt, same verb.
        if (e.d.HasSecondary())
        {
            uint16_t mod2 = 0;
            const char* how2 = "";
            const uint16_t bit2 = ButtonFor(e.d.secondary, &mod2, &how2);
            if (bit2 && bit2 != bit)
                AddOut(m, e.d.secondary, bit2, mod2, verb, hold, progress, dim, source, how2);
        }
    }
}

void AddAsked(PromptMerge& m, uint32_t id)
{
    if (!g_ask[id].shown)
        return;
    const Desc& d = g_hint.d[id];
    char verb[32];
    ChooseVerb(id, nullptr, d.R ? d.loc : 0, verb, sizeof(verb));
    if (id == kVehicleAction)
    {
        const char* v = VehicleVerb();
        if (!v)
            return;
        snprintf(verb, sizeof(verb), "%s", v);
    }
    const PromptDef* row = TableRow(id);
    uint16_t mod = 0;
    const char* how = "";
    const uint16_t bit = ButtonFor(id, &mod, &how);
    AddOut(m, id, bit, mod, verb, row && row->hold, -1.0f, false, row && !d.R ? vrhud::kPromptSourceTable : vrhud::kPromptSourceAsked, how);
}

// (Prompt watch) the merged prompts' changes.
void LogShown(const PromptMerge& m, unsigned long long now)
{
    static uint32_t prevKey[vrhud::kMaxPrompts] = {};
    static unsigned long long prevAt[vrhud::kMaxPrompts] = {};
    static int prevN = 0;
    uint32_t key[vrhud::kMaxPrompts] = {};
    unsigned long long at[vrhud::kMaxPrompts] = {};
    for (int i = 0; i < m.n; ++i)
        key[i] = static_cast<uint32_t>(m.out[i].id) | (static_cast<uint32_t>(m.out[i].source) << 10) | (static_cast<uint32_t>(m.out[i].bit) << 16);
    for (int k = 0; k < prevN; ++k)
    {
        bool still = false;
        for (int i = 0; i < m.n && !still; ++i)
            still = key[i] == prevKey[k];
        if (!still && PromptLine(now))
            BPVR_LOG("prompts: 0x%X (%s) hidden after %llu ms", prevKey[k] & 0x3FFu, kSourceNames[(prevKey[k] >> 10) & 3u], Age(now, prevAt[k]));
    }
    for (int i = 0; i < m.n; ++i)
    {
        at[i] = now;
        bool seen = false;
        for (int k = 0; k < prevN && !seen; ++k)
            if (prevKey[k] == key[i])
            {
                seen = true;
                at[i] = prevAt[k];
            }
        const PromptOut& o = m.out[i];
        if (!seen && PromptLine(now))
            BPVR_LOG("prompts: shown %s \"%s\" (0x%X, from %s, button by %s: game %s)%s%s on the %s hand", o.label, o.verb, o.id, kSourceNames[o.source & 3u], o.how,
                     BitName(o.bit), o.hold ? ", hold" : "", o.dim ? ", dimmed" : "", o.hand == 0 ? "left" : "right");
    }
    for (int i = 0; i < m.n; ++i)
    {
        prevKey[i] = key[i];
        prevAt[i] = at[i];
    }
    prevN = m.n;
}

void WritePromptSources(bool haveAsked, bool haveCtx);

void PromptFrame(vrhud::Snapshot& s, unsigned long long now, bool wanted, bool report)
{
    const bool watch = settings::kPromptWatch;
    const bool dump = settings::ConsumePromptSourcesButton();
    static bool reading = false;
    if (!wanted && !watch && !report && !dump)
    {
        if (reading)
        {
            reading = false;
            for (AskedState& a : g_ask)
                a = AskedState{};
            g_seat = SeatRule{};
            g_base.learning = false;
        }
        PromptWatchFrame(now, false); // (its "off" line when the watch was just turned off)
        return;
    }
    const bool resumed = !reading;
    reading = true;
    g_inMgr = InputManager(&g_inWhy);
    const bool haveAsked = g_inMgr && ReadBytes(g_inMgr + kAskedBits, g_askedNow, sizeof(g_askedNow));
    if (!haveAsked)
        memset(g_askedNow, 0, sizeof(g_askedNow));
    PromptWatchFrame(now, haveAsked);
    // THE CONTEXT SET: its signature (3 frames in a row) -- a new one (or reading again after a pause) starts the baseline's
    // learning and a binding snapshot.
    InputCtx& ic = g_ctxNow;
    const bool haveCtx = g_inMgr && ReadContexts(g_inMgr, &ic);
    bool sigNew = false;
    if (haveCtx)
    {
        if (!g_sig.have)
        {
            g_sig.have = sigNew = true;
            g_sig.cur = ic.sig;
        }
        else if (ic.sig == g_sig.cur)
            g_sig.pendFrames = 0;
        else if (ic.sig == g_sig.pend)
        {
            if (++g_sig.pendFrames >= 2)
            {
                g_sig.cur = ic.sig;
                g_sig.pendFrames = 0;
                sigNew = true;
            }
        }
        else
        {
            g_sig.pend = ic.sig;
            g_sig.pendFrames = 1;
        }
    }
    if (resumed && g_sig.have)
        sigNew = true;
    if (sigNew)
    {
        g_sig.nCtx = ic.n;
        if (watch && PromptLine(now))
        {
            std::string ids;
            for (int i = 0; i < ic.n && i < 40; ++i)
                Addf(ids, " %d:0x%X", ic.c[i].layer, ic.c[i].id);
            BPVR_LOG("prompt watch: context set %016llX (%d contexts, top-down layer:id):%s%s", static_cast<unsigned long long>(g_sig.cur), ic.n, ids.c_str(),
                     BaselineFor(g_sig.cur) ? " -- its baseline is known" : " -- new: its baseline is learnt in 2 s");
        }
    }
    RefreshHints(now, dump);
    if (haveCtx)
        RefreshBindings(ic, now, sigNew || dump);
    else if (!g_inMgr)
        g_bs.ok = false; // (no input manager: a load -- the snapshot's pointers are gone; a torn read keeps it)
    CheckMapping(haveAsked);
    // (a new signature on a frame without the asked bitmap starts its learning on the next frame that has it)
    static bool learnPending = false;
    learnPending = learnPending || sigNew;
    if (haveAsked && g_sig.have)
    {
        BaselineFrame(g_sig.cur, learnPending, now, watch);
        learnPending = false;
    }
    SeatFrame(now, haveAsked);
    const char* storeWhy = "";
    const uintptr_t store = HudStore(&storeWhy);
    UpdateList(store, storeWhy, g_listA, kPropPrompts, now, watch);
    if (settings::kVrHudPromptLegends || watch || dump || report)
        UpdateList(store, storeWhy, g_listL, kPropLegend, now, watch);
    else
    {
        g_listL.ok = false;
        g_listL.count = g_listL.seenN = 0;
    }
    AskedFrame(now, haveAsked, watch);
    PromptMerge m;
    if (wanted)
    {
        AddList(m, g_listA, vrhud::kPromptSourceStore);
        for (const PromptDef& d : kPromptIds)
            AddAsked(m, d.id);
        for (uint32_t id = 0; id < static_cast<uint32_t>(kActionIds); ++id)
            if (!TableRow(id))
                AddAsked(m, id);
        if (settings::kVrHudPromptLegends)
            AddList(m, g_listL, vrhud::kPromptSourceLegend);
        for (int k = 0; k < m.n; ++k)
        {
            const PromptOut& o = m.out[k];
            vrhud::Prompt& p = s.prompt[k];
            p.valid = true;
            p.id = o.id;
            p.padBit = o.bit;
            p.hand = o.hand;
            snprintf(p.label, sizeof(p.label), "%s", o.label);
            snprintf(p.verb, sizeof(p.verb), "%s", o.verb);
            p.hold = o.hold;
            p.dim = o.dim;
            p.progress = o.progress;
            p.source = o.source;
        }
    }
    if (watch)
        LogShown(m, now);
    if (dump)
        WritePromptSources(haveAsked, haveCtx);
    if (report)
    {
        std::string shown;
        for (int k = 0; k < m.n; ++k)
            Addf(shown, " %s \"%s\" (0x%X, %s)", m.out[k].label, m.out[k].verb, m.out[k].id, kSourceNames[m.out[k].source & 3u]);
        BPVR_LOG("hudsrc report: prompts: input manager %p (%s); context set %016llX (%d contexts); hint table %s (%d ids); store 0x41 %s (%d entries), 0x40 %s "
                 "(%d entries, ctx 0x%X); buttons: mapping %s, binding snapshot %s; game text: %d found, %d not in the plain arrays, %d excluded (last: %s)",
                 reinterpret_cast<void*>(g_inMgr), g_inWhy, static_cast<unsigned long long>(g_sig.cur), g_sig.nCtx, g_hint.why, g_hint.ids, g_listA.ok ? "ok" : g_listA.why,
                 g_listA.count, g_listL.ok ? "ok" : g_listL.why, g_listL.count, g_listL.ctx,
                 g_bs.mapVerdict > 0 ? "verified" : g_bs.mapVerdict < 0 ? "MISMATCHED (the table's buttons)" : "not checked yet", g_bs.ok ? "ok" : "none", g_loc.found,
                 g_loc.missing, g_loc.excluded, g_loc.why);
        BPVR_LOG("hudsrc report: prompts: asked now: %s; vehicle phase %d (seat rule %d); shown:%s", haveAsked ? IdList(g_askedNow, 40).c_str() : "(not read)",
                 static_cast<int>(vehicle::CurrentPhase()), g_seat.verdict, shown.empty() ? " none" : shown.c_str());
    }
}

// ==== WRITE PROMPT SOURCES (Diagnostics; 2026-12-16 third pass) ====
// A numbered section appended to bpvr_prompt_sources.txt (written on a thread of its own; collected here on the game thread -- a
// button press, a few ms) -- what the prompts are built from, to settle prompts.md's open points in one session: the input
// manager's device and the UI's; the context set top-down; the button mapping's check (the known ids); the lists 0x41 / 0x40
// (each entry's descriptor, the game's text, hold, style, flags); the asked ids now, the baseline, the candidates, the seat rule;
// the hint table (every context, each descriptor: id, loc id, secondary, flags +0x30..+0x34, the game's text when it is in the
// plain arrays); the action -> input tag names ([GRB.exe+5B5D6F8]+0x58 + id * 0xC, the variants' T+0x28); every action bound
// in the pushed contexts with its pad button (PadForAction) and the lower contexts that bind it too.
void DescribeBind(std::string& t, uint32_t id)
{
    const PadBind& b = PadForAction(id);
    if (!b.found)
    {
        Addf(t, "0x%03X: no pad binding in the pushed contexts", id);
        return;
    }
    Addf(t, "0x%03X: %s%s%s (context 0x%X, device %d, code%s %u", id, b.modBit ? BitName(b.modBit) : "", b.modBit ? "+" : "", b.bit ? BitName(b.bit) : "no button",
         b.ctxId, b.device, b.nCodes > 1 ? "s" : "", b.code[0]);
    if (b.nCodes > 1)
        Addf(t, " + %u", b.code[1]);
    if (b.nCodes > 2)
        Addf(t, " (+%d more)", b.nCodes - 2);
    Addf(t, ", LB/RB swap %02X, binding %p)", b.swap, reinterpret_cast<void*>(b.binding));
}

void DumpList(std::string& t, const StoreList& L, const char* what)
{
    Addf(t, "property %s: %s, ctx 0x%X, %d entr%s, value %p\n", what, L.ok ? "ok" : L.why, L.ctx, L.count, L.count == 1 ? "y" : "ies", reinterpret_cast<void*>(L.V));
    for (int i = 0; i < L.count; ++i)
    {
        const ListEntry& e = L.e[i];
        Addf(t, "  #%d: action 0x%X loc %u '%s' secondary 0x%X | R+0x30 %02X %02X %02X %02X %02X | hold %d progress %.2f style %08X flags %02X %02X %02X | verb '%s' "
                "object '%s' | R %p\n",
             i, e.d.action, e.d.loc, e.d.R ? LocText(e.d.loc).c_str() : "", e.d.secondary, e.d.flags[0], e.d.flags[1], e.d.flags[2], e.d.flags[3], e.d.flags[4],
             e.hold ? 1 : 0, e.progress, e.style, e.ef[0], e.ef[1], e.ef[2], e.verb, e.object, reinterpret_cast<void*>(e.d.R));
    }
}

void WritePromptSources(bool haveAsked, bool haveCtx)
{
    static int dumps = 0;
    const int dump = ++dumps;
    std::string t;
    t.reserve(256 * 1024);
    SYSTEMTIME st;
    GetLocalTime(&st);
    int dev = -1, uiDev = -1;
    uintptr_t ui = 0;
    if (g_inMgr)
        Read(g_inMgr + 0x630, &dev);
    if (Read(Base() + kUiDevice, &ui) && ui >= 0x10000)
        Read(ui + 0x320, &uiDev);
    Addf(t, "\n=== prompt sources, dump %d (%02d:%02d:%02d) ===\n", dump, st.wHour, st.wMinute, st.wSecond);
    Addf(t, "input manager [GRB.exe+5A67238] %p (%s): device +0x630 = %d; the UI's device [GRB.exe+59651C8]+0x320 = %d (1 = keyboard); the prompts take "
            "bindings of device 0 (the pad) or 3 (any)\n",
         reinterpret_cast<void*>(g_inMgr), g_inWhy, dev, uiDev);
    const InputCtx& ic = g_ctxNow;
    if (haveCtx)
    {
        Addf(t, "context set %016llX (the current %016llX), %d contexts top-down (layer:id):", static_cast<unsigned long long>(ic.sig),
             static_cast<unsigned long long>(g_sig.cur), ic.n);
        for (int i = 0; i < ic.n; ++i)
            Addf(t, " %d:0x%X", ic.c[i].layer, ic.c[i].id);
        t += "\n";
    }
    else
        t += "context set: not readable\n";
    Addf(t, "button mapping (pad code -> XInput bit; the LIKELY numbering of the pad name table GRB.exe+4569DC0): %s",
         g_bs.mapVerdict > 0 ? "verified" : g_bs.mapVerdict < 0 ? "MISMATCHED -- the fixed table's buttons" : "not checked yet (no known action bound)");
    if (g_bs.mapVerdict > 0)
        Addf(t, " (by action 0x%X)", g_bs.verifiedBy);
    t += "\nthe known actions (logs: 0x16F / 0x100 / 0x11 X, 0x103 RS, 0x1A9 Y, 0x10C A, 0x17C d-pad):\n";
    static const uint16_t kKnownIds[] = {0x16F, 0x100, 0x11, 0x103, 0x1A9, 0x10C, 0x17C};
    for (uint16_t id : kKnownIds)
    {
        t += "  ";
        DescribeBind(t, id);
        t += "\n";
    }
    DumpList(t, g_listA, "0x41 (the player-state prompts)");
    DumpList(t, g_listL, "0x40 (the control legend)");
    Addf(t, "asked now (%s): %s\n", haveAsked ? "read" : "NOT read", haveAsked ? IdList(g_askedNow, 200).c_str() : "-");
    const Bits* base = g_sig.have ? BaselineFor(g_sig.cur) : nullptr;
    Addf(t, "baseline of the current context set (%d ids, never the fixed table's): %s\n", base ? base->Count() : 0, base ? IdList(base->w, 200).c_str() : "not learnt yet");
    t += "asked candidates shown now:";
    for (int i = 0; i < kActionIds; ++i)
        if (g_ask[i].shown)
            Addf(t, " 0x%X", i);
    Addf(t, "\nvehicle phase %d; seat rule: seated %d, 0x11 asked in %d of %d frames, verdict %d (-1 counting, 0 'Exit' when asked, 1 not shown seated)\n",
         static_cast<int>(vehicle::CurrentPhase()), g_seat.seated ? 1 : 0, g_seat.asked, g_seat.frames, g_seat.verdict);
    // THE HINT TABLE: every context.
    uintptr_t T = 0;
    const char* why = "";
    const int nr = ReadHintRecs(g_hintRecs, &T, &why);
    int descs = 0;
    if (nr < 0)
        Addf(t, "hint table: %s\n", why);
    else
    {
        Addf(t, "hint table [GRB.exe+5B615D0] %p: %d contexts (descriptor: id, loc id 'the game's text', secondary, flags R+0x30..+0x34)\n", reinterpret_cast<void*>(T), nr);
        std::vector<uintptr_t> ptrs;
        for (int r = 0; r < nr; ++r)
        {
            const HintRec& h = g_hintRecs[r];
            Addf(t, "context 0x%X: %u descriptors\n", h.ctx, static_cast<unsigned>(h.count));
            if (!h.count || h.count > 4096 || h.list < 0x10000)
                continue;
            ptrs.assign(h.count, 0);
            if (!ReadBytes(h.list, ptrs.data(), sizeof(uintptr_t) * ptrs.size()))
            {
                t += "  (its list isn't readable)\n";
                continue;
            }
            for (uintptr_t p : ptrs)
            {
                if (descs >= 6000)
                    break;
                Desc d;
                if (!ReadDesc(p, &d))
                {
                    Addf(t, "  (handle %p: not live%s)\n", reinterpret_cast<void*>(p), p == Base() + kNullHandle ? ", the null handle" : "");
                    continue;
                }
                ++descs;
                Addf(t, "  0x%03X loc %u '%s' secondary 0x%X flags %02X %02X %02X %02X %02X\n", d.action, d.loc, LocText(d.loc).c_str(), d.secondary, d.flags[0],
                     d.flags[1], d.flags[2], d.flags[3], d.flags[4]);
            }
        }
    }
    // THE INPUT TAGS per action.
    uintptr_t db = 0;
    int named = 0;
    if (Read(Base() + kActionTagDb, &db) && db >= 0x10000)
    {
        t += "input tags per action ([GRB.exe+5B5D6F8]+0x58 + id * 0xC: {handle list, u16 count +0xA}; each variant's name T+0x28):\n";
        for (int id = 0; id < 0x26D; ++id)
        {
            uint8_t rec[12] = {};
            uintptr_t list = 0;
            uint16_t cnt = 0;
            if (!ReadBytes(db + 0x58 + 0xC * static_cast<uintptr_t>(id), rec, sizeof(rec)))
                continue;
            memcpy(&list, rec, 8);
            memcpy(&cnt, rec + 0xA, 2);
            if (!cnt || cnt > 64 || list < 0x10000)
                continue;
            std::string names;
            for (int k = 0; k < cnt && k < 4; ++k)
            {
                uintptr_t p = 0, np = 0;
                char nm[64];
                const uintptr_t Tv = Read(list + 8 * static_cast<uintptr_t>(k), &p) ? ResolveP(p) : 0;
                if (Tv && Read(Tv + 0x28, &np) && ReadWide(np, nm, sizeof(nm)) && nm[0])
                    Addf(names, "%s%s", names.empty() ? "" : " | ", nm);
            }
            if (!names.empty())
            {
                ++named;
                Addf(t, "  0x%03X: %s%s\n", id, names.c_str(), cnt > 4 ? " ..." : "");
            }
        }
    }
    else
        t += "input tags: [GRB.exe+5B5D6F8] isn't readable\n";
    // EVERY BOUND ACTION in the pushed contexts (the first context down that binds it for the pad wins; the others listed).
    size_t bound = 0;
    if (g_bs.ok)
    {
        std::map<uint32_t, std::vector<int>> where;
        for (const BindCtx& c : g_bs.ctx)
            for (int i = 0; i < c.count; ++i)
            {
                uint32_t eid = 0;
                memcpy(&eid, g_bs.buf.data() + 32u * static_cast<size_t>(c.first + i), 4);
                if (eid < static_cast<uint32_t>(kActionIds))
                    where[eid].push_back(c.id);
            }
        bound = where.size();
        Addf(t, "bound actions in the pushed contexts (%zu; the blockers aren't evaluated) -- id: pad button (context, device, codes, LB/RB swap +0x80) | "
                "contexts binding it, top-down:\n",
             bound);
        for (const auto& kv : where)
        {
            t += "  ";
            DescribeBind(t, kv.first);
            t += " |";
            for (size_t k = 0; k < kv.second.size() && k < 6; ++k)
                Addf(t, " 0x%X", kv.second[k]);
            t += "\n";
        }
    }
    else
        t += "bound actions: no binding snapshot (the input manager or its contexts aren't readable)\n";
    AppendFileAsync(ModuleFolder() + "bpvr_prompt_sources.txt", std::move(t));
    snprintf(settings::gPromptSourcesNote, sizeof(settings::gPromptSourcesNote), "dump %d: %d descriptors, %zu bound actions", dump, descs, bound);
    BPVR_LOG("prompts: prompt sources dump %d: %d hint descriptors, %d actions with input tags, %zu bound actions, lists 0x41 %d / 0x40 %d entries, mapping %s "
             "-> bpvr_prompt_sources.txt",
             dump, descs, named, bound, g_listA.count, g_listL.count, g_bs.mapVerdict > 0 ? "verified" : g_bs.mapVerdict < 0 ? "MISMATCHED" : "not checked");
}

// ==== AMMO ====
// Decode (GRB.exe+1A52020): four byte pointers at rec+0/8/0x10/0x18 (re-read every time: the encoder GRB.exe+1AABC20 rewrites
// them) and a key at +0x20; bit j of byte m is value bit 4j+m, then XOR the key.
bool DecOnce(uintptr_t rec, uint32_t* out)
{
    uintptr_t p[4] = {};
    uint32_t key = 0;
    if (!ReadBytes(rec, p, sizeof(p)) || !Read(rec + 0x20, &key))
        return false;
    uint8_t b[4] = {};
    for (int m = 0; m < 4; ++m)
        if (!Read(p[m], &b[m]))
            return false;
    uint32_t v = 0;
    for (int j = 0; j < 8; ++j)
        for (int m = 0; m < 4; ++m)
            v |= static_cast<uint32_t>((b[m] >> j) & 1u) << (4 * j + m);
    *out = key ^ v;
    return true;
}
// Read twice; kept only when both agree and lie in 0..999 (a torn read or a freed record fails one of them).
bool Dec(uintptr_t rec, int* out)
{
    uint32_t a = 0, b = 0;
    if (!DecOnce(rec, &a) || !DecOnce(rec, &b) || a != b || a > 999)
        return false;
    *out = static_cast<int>(a);
    return true;
}

// (functions of their own: the game's call inside __try, no C++ objects to unwind -- MSVC C2712)
bool CallCapacity(uintptr_t fn, uintptr_t item, unsigned long long* out)
{
    __try
    {
        *out = reinterpret_cast<unsigned long long (*)(uintptr_t, unsigned)>(fn)(item, 0u);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
bool CallWeaponData(uintptr_t fn, uintptr_t item, uintptr_t* out)
{
    __try
    {
        *out = reinterpret_cast<uintptr_t (*)(uintptr_t)>(fn)(item);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

struct AmmoState
{
    uintptr_t item = 0, comp = 0;
    bool countsOk = false;
    int mag0 = 0, ch0 = 0;
    unsigned long long countsAt = 0;
    int recSlot = -1, reserve = -1, loaded = -1;
    int capacity = -1; // accepted 1..200, -1 unknown (GameCalls' result for this item)
    bool dataKnown = false;
    int data250 = 0, data358 = 0, data24c = 0;
    bool calledForItem = false; // asked for this item (or a result for it is already published)
    bool newMagCallDue = false; // a new magazine came into the hand: one call asked (once the 500 ms throttle allows)
    unsigned long long reserveFedSince = 0;
    bool reserveFed = false;
    int lastMode = 0;
    int predKeep = 0, predDiscard = 0, predShown = 0;
    bool seatPending = false;
    unsigned long long seatAt = 0;
    int seatPre = 0, seatKeep = 0, seatDiscard = 0, seatShown = 0;
    std::string lastLine;
    bool rawDumped = false;
    // (Ammo watch) the magazine's relative pose over 1 s windows
    unsigned long long spreadAt = 0;
    bool spreadHave = false;
    float spreadMin[3] = {}, spreadMax[3] = {}, spreadLast[3] = {};
    int spreadMode = 0;
};
AmmoState g_ammo;
int g_learnedKeep = -1;    // the load's rule learnt at a seat: 1 keeps the old magazine's rounds, 0 discards them, -1 unknown
unsigned long long g_callAt = 0; // (Frame's) the last game-call request -- outside AmmoState, so an item reset can't skip the throttle (review F4)

// ==== THE GAME CALLS (review F1) ====
// Frame (HudScaleFrame, under stereo's g_stateMutex) only RECORDS the request: the item (+ its component, the result's key) and
// what is wanted. GameCalls (stereo.cpp HookSlot10, right after FrameUpdate returned: the game thread, no lock of ours held,
// never the Present path) makes the calls and publishes the results; the next Frame takes them for its item. All atomics.
constexpr int kWantCapacity = 1, kWantData = 2;
std::atomic<uintptr_t> g_reqItem{0}, g_reqComp{0};
std::atomic<int> g_reqWhat{0};
std::atomic<bool> g_callsOff{false}; // a game call faulted: no more this session
std::atomic<int> g_capCalls{0};      // capacity calls made (the report)
// The results (GameCalls' own copy; it is the only writer) and their published form: a sequence lock over atomics (odd while
// being written; a reader keeps what it read only when the sequence was even and unchanged across the read).
struct CallResult
{
    uintptr_t item = 0, comp = 0;
    int capacity = -1; // accepted 1..200, -1 unknown
    bool dataKnown = false;
    int data250 = 0, data358 = 0, data24c = 0;
};
CallResult g_callRes; // (GameCalls' thread only)
std::atomic<unsigned> g_resSeq{0};
std::atomic<uintptr_t> g_resItem{0}, g_resComp{0};
std::atomic<int> g_resCapacity{-1}, g_resData250{0}, g_resData358{0}, g_resData24c{0};
std::atomic<bool> g_resDataKnown{false};

void PublishResult(const CallResult& r)
{
    const unsigned s0 = g_resSeq.load(std::memory_order_relaxed);
    g_resSeq.store(s0 + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    g_resItem.store(r.item, std::memory_order_relaxed);
    g_resComp.store(r.comp, std::memory_order_relaxed);
    g_resCapacity.store(r.capacity, std::memory_order_relaxed);
    g_resDataKnown.store(r.dataKnown, std::memory_order_relaxed);
    g_resData250.store(r.data250, std::memory_order_relaxed);
    g_resData358.store(r.data358, std::memory_order_relaxed);
    g_resData24c.store(r.data24c, std::memory_order_relaxed);
    g_resSeq.store(s0 + 2, std::memory_order_release);
}
bool TakeResult(CallResult* out)
{
    const unsigned s1 = g_resSeq.load(std::memory_order_acquire);
    if (s1 & 1u)
        return false;
    out->item = g_resItem.load(std::memory_order_relaxed);
    out->comp = g_resComp.load(std::memory_order_relaxed);
    out->capacity = g_resCapacity.load(std::memory_order_relaxed);
    out->dataKnown = g_resDataKnown.load(std::memory_order_relaxed);
    out->data250 = g_resData250.load(std::memory_order_relaxed);
    out->data358 = g_resData358.load(std::memory_order_relaxed);
    out->data24c = g_resData24c.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    return g_resSeq.load(std::memory_order_relaxed) == s1;
}

// The capacity (GRB.exe+214A890) and the weapon data (GRB.exe+2147170): their pointers checked, then called (SEH). GameCalls
// only (the game thread, no lock of ours held); the results into g_callRes, then published.
void CapacityAndData(uintptr_t item, uintptr_t comp, int what)
{
    static int logs = 0;
    CallResult& c = g_callRes;
    if (c.item != item || c.comp != comp)
    {
        c = CallResult{};
        c.item = item;
        c.comp = comp;
    }
    const uintptr_t S = Resolve(item + 0xD8);
    if (what & kWantCapacity)
    {
        uintptr_t obj = 0, vt = 0, slot = 0;
        if (S && Read(S + 0xC8, &obj) && obj >= 0x10000 && Read(obj, &vt) && InImage(vt) && Read(vt + 0x38, &slot) && InImage(slot))
        {
            unsigned long long raw = 0;
            if (!CallCapacity(Base() + kCapacityFn, item, &raw))
            {
                g_callsOff.store(true);
                BPVR_ERROR("ammo: capacity call GRB.exe+214A890 FAULTED (item %p): the VR HUD's game calls are off for this session", reinterpret_cast<void*>(item));
                return;
            }
            g_capCalls.fetch_add(1, std::memory_order_relaxed);
            const int cap = static_cast<int>(raw & 0xFFFF); // (its callers take a u16)
            if (cap >= 1 && cap <= 200)
            {
                if (cap != c.capacity && logs < 200)
                {
                    ++logs;
                    BPVR_LOG("ammo: capacity call +214A890 -> %d (item %p)", cap, reinterpret_cast<void*>(item));
                }
                c.capacity = cap;
            }
            else if (logs < 200)
            {
                ++logs;
                BPVR_LOG("ammo: capacity call +214A890 -> %d (raw %llX): not 1..200, not used", cap, raw);
            }
        }
        else if (logs < 200)
        {
            ++logs;
            BPVR_LOG("ammo: capacity not asked: the item's object chain didn't check out (S %p, [S+0xC8] %p, vtable %p, slot +0x38 %p)", reinterpret_cast<void*>(S),
                     reinterpret_cast<void*>(obj), reinterpret_cast<void*>(vt), reinterpret_cast<void*>(slot));
        }
    }
    uintptr_t svt = 0, sslot = 0;
    if ((what & kWantData) && S && Read(S, &svt) && InImage(svt) && Read(svt + 0xB8, &sslot) && InImage(sslot))
    {
        uintptr_t data = 0;
        if (!CallWeaponData(Base() + kWeaponDataFn, item, &data))
        {
            g_callsOff.store(true);
            BPVR_ERROR("ammo: weapon data call GRB.exe+2147170 FAULTED (item %p): the VR HUD's game calls are off for this session", reinterpret_cast<void*>(item));
            return;
        }
        int v250 = 0, v358 = 0, v24c = 0;
        if (data >= 0x10000 && Read(data + 0x250, &v250) && Read(data + 0x358, &v358) && Read(data + 0x24C, &v24c))
        {
            if ((!c.dataKnown || v250 != c.data250) && logs < 200)
            {
                ++logs;
                BPVR_LOG("ammo: weapon data +2147170 -> %p: +0x250 %d (%s), +0x358 %d, +0x24C %d", reinterpret_cast<void*>(data), v250,
                         v250 ? "bolt / pump: the shot takes the chamber" : "magazine-fed", v358, v24c);
            }
            c.dataKnown = true;
            c.data250 = v250;
            c.data358 = v358;
            c.data24c = v24c;
        }
    }
    PublishResult(c);
}

// The fire slot (GRB.exe+36974B0's pure chain; logged only -- the count is slot 0's, the wb-Magazine rifle magazine):
// fc = item+0x190 resolved, its firing interface fc+0xA8 (vtable GRB.exe+4A3D968), A = iface+0x38, B = A+0x1F8, C = B+0x78
// resolved; 1 when C+0x104 and B+0xA8 are set. -1 = the chain didn't check out.
int FireSlot(uintptr_t item)
{
    const uintptr_t fc = Resolve(item + 0x190);
    uintptr_t vt = 0;
    if (!fc || !Read(fc + 0xA8, &vt) || vt != Base() + kFiringIfaceVtable)
        return -1;
    const uintptr_t A = Resolve(fc + 0xA8 + 0x38);
    const uintptr_t B = A ? Resolve(A + 0x1F8) : 0;
    const uintptr_t C = B ? Resolve(B + 0x78) : 0;
    uint8_t c104 = 0, bA8 = 0;
    return C && Read(C + 0x104, &c104) && c104 && Read(B + 0xA8, &bA8) && bA8 ? 1 : 0;
}

void AmmoFrame(vrhud::Snapshot& s, unsigned long long now, bool wanted, bool report)
{
    const bool watch = settings::kAmmoWatch;
    AmmoState& a = g_ammo;
    static int watchLogs = 0, seatLogs = 0, learnLogs = 0;
    // The magazine (ManualReloadFrame, this or the last frame).
    MagShared mag;
    {
        std::lock_guard<std::mutex> lock(g_magMutex);
        mag = g_mag;
    }
    const bool magFresh = mag.valid && mag.tick && Age(now, mag.tick) <= kFreshMs && mag.mode != 0;
    const int mode = magFresh ? mag.mode : 0;
    if (!wanted && !watch && !report)
    {
        a.lastMode = 0;
        a.seatPending = false;
        a.spreadHave = false;
        return;
    }
    const unsigned long long gunTick = g_gunTick.load(std::memory_order_relaxed);
    uintptr_t item = g_gunItem.load(std::memory_order_relaxed), comp = g_gunComp.load(std::memory_order_relaxed);
    if (!gunTick || Age(now, gunTick) > (mode != 0 ? 1000ull : kFreshMs))
        item = comp = 0;
    if (item != a.item || comp != a.comp)
    {
        if (watch && item && watchLogs < 800)
        {
            ++watchLogs;
            BPVR_LOG("ammo: weapon item %p, component %p", reinterpret_cast<void*>(item), reinterpret_cast<void*>(comp));
        }
        const std::string keepLine = a.lastLine;
        a = AmmoState{};
        a.item = item;
        a.comp = comp;
        a.lastLine = keepLine;
    }
    // COUNTS (slot 0): the last good pair kept 0.5 s over failed reads.
    int m = 0, c = 0;
    if (item && Dec(item + 0x1E8, &m) && Dec(item + 0x198, &c))
    {
        a.mag0 = m;
        a.ch0 = c;
        a.countsOk = true;
        a.countsAt = now;
    }
    else if (a.countsOk && now - a.countsAt > 500)
        a.countsOk = false;
    // THE RECORD that matches the item: its reserve and rounds in the gun (plain values; refreshed by the game only on a shot
    // or a reserve write -- cross-checked against mag + chamber).
    a.recSlot = -1;
    a.reserve = a.loaded = -1;
    if (item && comp)
        for (int k = 0; k < 3 && a.recSlot < 0; ++k)
            if (Resolve(comp + kSlotHandle[k]) == item)
            {
                uint16_t r = 0;
                uint8_t l = 0;
                if (Read(comp + kSlotRecord[k] + 0x40, &r) && Read(comp + kSlotRecord[k] + 0x42, &l))
                {
                    a.recSlot = k;
                    a.reserve = r;
                    a.loaded = l;
                }
            }
    // THE GAME CALLS' RESULTS (GameCalls, after the last FrameUpdate): taken when they are this item's (item + component) --
    // also right after an item reset, so a gun that ages out and comes back (a vault / climb) keeps its capacity and needs no
    // new call (review F4).
    {
        CallResult res;
        if (item && TakeResult(&res) && res.item == item && res.comp == comp)
        {
            a.calledForItem = true;
            if (res.capacity > 0)
                a.capacity = res.capacity;
            if (res.dataKnown)
            {
                a.dataKnown = true;
                a.data250 = res.data250;
                a.data358 = res.data358;
                a.data24c = res.data24c;
            }
        }
    }
    // THE GAME CALLS, ASKED FOR (made by GameCalls outside every lock of ours; review F1): at a weapon change and a new magazine
    // in the hand (each at most every 500 ms since the last request: review F4), then every 2 s while a magazine is out (or
    // the watch). g_callAt lives outside AmmoState, so an item reset can't skip the throttle.
    if (mode == 2 && a.lastMode != 2)
        a.newMagCallDue = true;
    else if (mode != 2)
        a.newMagCallDue = false;
    const bool callsWanted = item && !g_callsOff.load(std::memory_order_relaxed) && !game::InPresent() && ((wanted && (mode != 0 || !a.calledForItem)) || watch);
    const unsigned long long sinceCall = Age(now, g_callAt);
    if (callsWanted && ((!a.calledForItem || a.newMagCallDue) ? sinceCall >= 500 : sinceCall >= 2000))
    {
        g_callAt = now;
        a.calledForItem = true;
        a.newMagCallDue = false;
        g_reqComp.store(comp, std::memory_order_relaxed);
        g_reqWhat.store(kWantCapacity | kWantData, std::memory_order_relaxed);
        g_reqItem.store(item, std::memory_order_release);
    }
    // RESERVE-FED (verify2 correction 6: a gun whose round comes from the reserve keeps its magazine at 0): the magazine 0
    // while the record says more is in the gun than the chamber, for 0.5 s -- hidden until the magazine reads above 0.
    if (a.countsOk && a.mag0 == 0 && a.recSlot >= 0 && a.loaded > a.ch0)
    {
        if (!a.reserveFedSince)
            a.reserveFedSince = now;
        if (now - a.reserveFedSince >= 500 && !a.reserveFed)
        {
            a.reserveFed = true;
            if (watch && watchLogs < 800)
            {
                ++watchLogs;
                BPVR_LOG("ammo: magazine 0 while the record has %d in the gun: reserve-fed, the count is hidden for this gun", a.loaded);
            }
        }
    }
    else
    {
        a.reserveFedSince = 0;
        if (a.countsOk && a.mag0 > 0)
            a.reserveFed = false;
    }
    // WHICH COUNT. Old magazine (mode 1): the live magazine count -- firing is blocked with the magazine out and the refill
    // comes only at the seat, so it is the pulled one's. New magazine (mode 2): min(capacity - chamber, reserve) (the load's
    // discard rule; the keep rule min(capacity - chamber, magazine + reserve) once a seat has shown it), predicted; hidden
    // without the capacity.
    int count = 0;
    bool have = false, predicted = false;
    if (a.countsOk)
    {
        if (mode == 2)
        {
            if (a.capacity > 0)
            {
                const int magCap = std::max(0, a.capacity - a.ch0);
                a.predDiscard = a.reserve >= 0 ? std::min(magCap, a.reserve) : magCap;
                a.predKeep = a.reserve >= 0 ? std::min(magCap, a.mag0 + a.reserve) : magCap;
                a.predShown = g_learnedKeep == 1 ? a.predKeep : a.predDiscard;
                count = a.predShown;
                have = predicted = true;
            }
        }
        else
        {
            count = a.mag0;
            have = true;
        }
    }
    const bool plusOne = a.countsOk && a.dataKnown && a.data250 != 0 && a.ch0 > 0;
    s.ammo.valid = have && !a.reserveFed;
    s.ammo.count = count;
    s.ammo.reserve = std::max(0, a.reserve);
    s.ammo.predicted = predicted;
    s.ammo.plusOne = plusOne;
    // THE MAGAZINE into the snapshot (OpenVR axes).
    s.mag.valid = magFresh;
    s.mag.mode = mode;
    if (magFresh)
    {
        vrhud::RigToOpenVr(mag.rel, mag.rel + 3, s.mag.rel, s.mag.relRot);
        s.mag.worldValid = mag.worldValid && mag.worldTick && Age(now, mag.worldTick) <= kFreshMs;
        if (s.mag.worldValid)
        {
            memcpy(s.mag.trk, mag.trk, sizeof(s.mag.trk));
            memcpy(s.mag.trkRot, mag.trkRot, sizeof(s.mag.trkRot));
        }
    }
    // SEAT CHECK: 500 ms after a new magazine leaves the hand, the live count against both predictions (learns the rule when
    // they differ and one matches).
    if (a.lastMode == 2 && mode != 2 && a.countsOk && a.capacity > 0)
    {
        a.seatPending = true;
        a.seatAt = now;
        a.seatPre = a.mag0;
        a.seatKeep = a.predKeep;
        a.seatDiscard = a.predDiscard;
        a.seatShown = a.predShown;
    }
    a.lastMode = mode;
    if (a.seatPending && now - a.seatAt >= 500)
    {
        a.seatPending = false;
        if (a.countsOk)
        {
            const int actual = a.mag0;
            const char* verdict = "no refill (the new magazine dropped, or no seat)";
            if (actual != a.seatPre)
            {
                const bool k = actual == a.seatKeep, d = actual == a.seatDiscard;
                verdict = a.seatKeep == a.seatDiscard ? (k ? "matches (both rules agree)" : "matches neither") : k ? "keep" : d ? "discard" : "matches neither";
                if (a.seatKeep != a.seatDiscard && (k || d))
                {
                    const int learnt = k ? 1 : 0;
                    if (learnt != g_learnedKeep && learnLogs++ < 10)
                        BPVR_LOG("ammo: the game's load %s the old magazine's rounds (seen at a seat): new magazines are predicted so now", k ? "KEEPS" : "DISCARDS");
                    g_learnedKeep = learnt;
                }
            }
            if (watch && seatLogs < 200)
            {
                ++seatLogs;
                BPVR_LOG("ammo: seat: predicted %d (keep %d / discard %d), actual %d after 500 ms (before %d) -> %s", a.seatShown, a.seatKeep, a.seatDiscard, actual,
                         a.seatPre, verdict);
            }
        }
    }
    if (!watch)
    {
        a.rawDumped = false;
        a.spreadHave = false;
    }
    else
    {
        // AMMO WATCH: a line on any change; at the watch's start / a new weapon: the item's raw fields and record pointers.
        if (item && !a.rawDumped && watchLogs < 800)
        {
            a.rawDumped = true;
            uint64_t raw[22] = {};
            if (ReadBytes(item + 0x190, raw, sizeof(raw)))
            {
                std::string line;
                for (int i = 0; i < 22; ++i)
                    Addf(line, "%s%llX", i ? " " : "", static_cast<unsigned long long>(raw[i]));
                ++watchLogs;
                BPVR_LOG("ammo: raw item+0x190..+0x240: %s", line.c_str());
            }
            const uintptr_t recs[4] = {0x198, 0x1C0, 0x1E8, 0x210};
            std::string line;
            for (uintptr_t r : recs)
            {
                uintptr_t p[4] = {};
                uint32_t key = 0;
                if (ReadBytes(item + r, p, sizeof(p)) && Read(item + r + 0x20, &key))
                    Addf(line, " | +0x%llX: %llX %llX %llX %llX key %08X", static_cast<unsigned long long>(r), static_cast<unsigned long long>(p[0]),
                         static_cast<unsigned long long>(p[1]), static_cast<unsigned long long>(p[2]), static_cast<unsigned long long>(p[3]), key);
            }
            ++watchLogs;
            BPVR_LOG("ammo: records (byte pointers, key)%s", line.c_str());
        }
        int mag1 = -1, ch1 = -1;
        if (item)
        {
            Dec(item + 0x1E8 + 0x28, &mag1);
            Dec(item + 0x198 + 0x28, &ch1);
        }
        char rec[96];
        if (a.recSlot >= 0)
            snprintf(rec, sizeof(rec), "slot %d +0x40 %d +0x42 %d (%s)", a.recSlot, a.reserve, a.loaded,
                     !a.countsOk ? "counts unread" : a.loaded == a.mag0 + a.ch0 ? "agrees" : "DIFFERS: stale?");
        else
            snprintf(rec, sizeof(rec), "none matches the item");
        char line[400];
        snprintf(line, sizeof(line), "ammo: item %p cur %d mag0 %d ch0 %d (slot 1: %d / %d)%s | rec %s | cap %d, data+0x250 %s | magazine %s%s%s",
                 reinterpret_cast<void*>(item), item ? FireSlot(item) : -1, a.countsOk ? a.mag0 : -1, a.countsOk ? a.ch0 : -1, mag1, ch1,
                 a.reserveFed ? " RESERVE-FED" : "", rec, a.capacity, a.dataKnown ? (a.data250 ? "set (bolt / pump)" : "0") : "?",
                 mode == 1 ? "old one out" : mode == 2 ? "new one in the hand" : "in the gun / none", have ? (predicted ? ", shows (predicted) " : ", shows ") : "",
                 have ? std::to_string(count).c_str() : "");
        if (a.lastLine != line && watchLogs < 800)
        {
            ++watchLogs;
            a.lastLine = line;
            BPVR_LOG("%s", line);
        }
        // The magazine's place on the controller: its spread over each second (a rigid hold stays within a few mm).
        if (magFresh)
        {
            const float p[3] = {s.mag.rel[0] * 100.0f, s.mag.rel[1] * 100.0f, s.mag.rel[2] * 100.0f};
            if (!a.spreadHave || a.spreadMode != mode)
            {
                a.spreadHave = true;
                a.spreadMode = mode;
                a.spreadAt = now;
                for (int k = 0; k < 3; ++k)
                    a.spreadMin[k] = a.spreadMax[k] = p[k];
            }
            for (int k = 0; k < 3; ++k)
            {
                a.spreadMin[k] = std::min(a.spreadMin[k], p[k]);
                a.spreadMax[k] = std::max(a.spreadMax[k], p[k]);
                a.spreadLast[k] = p[k];
            }
            if (now - a.spreadAt >= 1000)
            {
                float spread = 0.0f;
                for (int k = 0; k < 3; ++k)
                    spread = std::max(spread, a.spreadMax[k] - a.spreadMin[k]);
                static int spreadLogs = 0;
                if (spreadLogs++ < 300)
                    BPVR_LOG("vrhud: magazine rel %.1f %.1f %.1f cm (mode %d), spread %.1f mm over 1 s%s", a.spreadLast[0], a.spreadLast[1], a.spreadLast[2], mode,
                             spread * 10.0f, s.mag.worldValid ? ", world pose valid" : "");
                a.spreadHave = false;
            }
        }
        else
            a.spreadHave = false;
    }
    if (report)
        BPVR_LOG("hudsrc report: ammo: item %p comp %p (%s), mag0 %d ch0 %d (%s), record %d (reserve %d, in gun %d), capacity %d (%d calls this session; game calls %s), "
                 "data+0x250 %s, load rule %s%s; magazine %s mode %d (world %s); snapshot %s %d%s%s",
                 reinterpret_cast<void*>(item), reinterpret_cast<void*>(comp), gunTick ? (Age(now, gunTick) <= kFreshMs ? "fresh" : "stale") : "never noted",
                 a.mag0, a.ch0, a.countsOk ? "read" : "unread", a.recSlot, a.reserve, a.loaded, a.capacity, g_capCalls.load(std::memory_order_relaxed),
                 g_callsOff.load() ? "OFF (faulted)" : game::InPresent() ? "skipped (Present thread)" : "on", a.dataKnown ? std::to_string(a.data250).c_str() : "?",
                 g_learnedKeep == 1 ? "keep" : g_learnedKeep == 0 ? "discard" : "not seen yet", a.reserveFed ? ", RESERVE-FED (hidden)" : "",
                 magFresh ? "valid" : "none", mode, s.mag.worldValid ? "valid" : "none", s.ammo.valid ? "count" : "no count", count,
                 predicted ? " predicted" : "", plusOne ? " +1" : "");
}

// ==== COMPASS (markers) ====
// THE MARKER MANAGER (2026-12-16 second pass; research trace2 markers + verify. User: "Compass points north but never at any
// hud markers. I put a mission objective, a map beacon, and a weapon aim marker and did the write marker list" -- the log
// said "marker list NOT written: over 1024 markers"). mgr = [GRB.exe+5B5D700]; +0xA0 = an array of 8-byte pointers to
// 0x38-byte records; +0xA8 = a u32: the capacity in bits 0-13, flags in 14-15, the count in 16-31 (the u16 at +0xAA the first
// build read). EVERY registered marker is listed, the world map's places too, so the open world holds thousands: the game
// grows the array up to 0x3FFF (its append GRB.exe+25F4620; a fatal path at 0x3FFF), and the first build's 1024 cap threw
// every scan away -- only north, which needs no marker, ever worked. The list is DENSE: the manager's update compacts it every
// frame (GRB.exe+25F4C00 moves the last record into each freed slot and writes the new index to rec+0x34 and M+0x1EC), so an
// index only holds until the next compaction: every check goes through rec+0x34 == i and M+0x1EC == i, and the target is
// followed by its M+0x1EC (Revalidate), never by the index saved at the scan.
// Record (the pool GRB.exe+24F8C90): +0x00 the handle record (M = [h] while [h+0xC] < 0); +0x08 + t*4 a style id per widget
// type (0xA9 = none; t 0 = the 3D world markers, 1 = the compass, 2 = the world map; 5 types); +0x1C + t*4 the item index in
// widget t (-1 = none); +0x30 the update phase, +0x31 dirty; +0x34 its own list index.
constexpr uint32_t kNoStyle = 0xA9;
constexpr int kWidgetTypes = 5;
struct MarkerRec
{
    uintptr_t h;
    uint32_t style[kWidgetTypes];
    int32_t item[kWidgetTypes];
    uint8_t phase, dirty;
    uint16_t pad;
    uint32_t index;
};
static_assert(sizeof(MarkerRec) == 0x38, "the game's marker record is 0x38 bytes");

// Why an entry isn't a candidate: the filters in their order (a pass counts each; "passed" = the entries checked less those
// rejected up to that filter).
enum MarkerWhy
{
    kWhyOk,
    kWhyRecord,   // its record isn't readable
    kWhyIndex,    // rec+0x34 isn't its index (moved by a compaction since its pointer was read)
    kWhyNoStyle,  // no world (rec+0x08) and no compass (rec+0x0C) style: the map's places and the like
    kWhyHandle,   // the handle doesn't resolve
    kWhyMIndex,   // M+0x1EC isn't its index
    kWhyInactive, // M+0x25F bit 0 (registered) and bit 1 (active) not both set
    kWhyDisabled, // M+0x259 == 10
    kWhyPosition, // its position isn't finite / is out of bounds / is 0
    kWhyPlayer,   // the local player's own
    kWhyCount
};
const char* const kWhyNames[kWhyCount] = {"ok", "record not readable", "rec+0x34 not its index", "no world / compass style", "handle doesn't resolve",
                                          "M+0x1EC not its index", "not registered + active (+0x25F)", "disabled (+0x259 = 10)",
                                          "position not finite / out of bounds", "the player's own"};
const char* const kPassNames[kWhyCount] = {"", "record", "index", "style", "handle", "M index", "active", "enabled", "position", "not the player's"};

// One marker that passed every check: its list index (as of its last check), handle record, object M, descriptor (M+0x78),
// owner (Resolve(M+0xF0)); kind = desc+0x1C (an icon / state id, stable across launches -- verify2 markers correction 4; M+0x114
// mirrors it); source = M+0x259 (1 entity-owned, 2 a world-map place; GUESSES: 5 the ping slots, 6 a custom beacon); M+0x10
// (world, z up); the horizontal distance from the camera snapshot (an area marker, +0x25D == 2: less its radius +0x1D4).
// onCompass: on the game's compass now (a compass style, a compass item and the compass in-range byte M+0x195); nav: the game's
// navigation target (NavTarget).
struct Cand
{
    int i = -1;
    uintptr_t h = 0, M = 0, desc = 0, owner = 0;
    uint32_t kind = 0;
    uint8_t source = 0;
    bool onCompass = false, nav = false;
    float pos[3] = {};
    float dist = 0.0f, dist3 = 0.0f;
    float gameDist3 = 0.0f, gameDistH = 0.0f, radius = 0.0f;
    bool area = false;
};

// A PASS over the list (lock-free): started 100 ms after the last one finished and run in slices of the game thread a frame
// (the open world lists thousands: ~0.1 us for a map place, ~1 us for a candidate's reads) -- kSliceMs, growing by that much
// per 200 ms the pass has run; one still running kPassFinishMs after its start finishes in one go, one not finished by
// kPassGiveUpMs (the lock held frame after frame) is thrown away. The array pointer is re-read at every slice and at the end --
// a reallocation throws the pass away; a changed count doesn't (each entry is checked against its own index). A marker a
// compaction moves from the unchecked end into a checked slot is missed by that pass only.
constexpr double kSliceMs = 0.25;
constexpr unsigned long long kPassFinishMs = 1000, kPassGiveUpMs = 2000;
constexpr int kChunk = 512; // pointers copied per read
struct ScanPass
{
    bool active = false;
    uintptr_t list = 0;
    int next = 0, slices = 0, onCompass = 0;
    int why[kWhyCount] = {};
    unsigned long long startAt = 0;
    long long ticks = 0; // (QPC, every slice)
    std::vector<Cand> found;
    uintptr_t chunk[kChunk] = {};
    int chunkAt = -1, chunkLen = 0;
};
struct MarkerState
{
    uintptr_t mgr = 0;
    ScanPass pass;
    std::vector<Cand> cands; // up to kMaxCands, nearest first (the current target always among them while it passes the scan)
    // The last finished pass: the count, capacity and flags (+0xA8), pending handles (+0x1A), the candidates (valid, before the
    // cap), the entries per filter, how many are on the game's compass, its cost.
    int entryCount = 0, valid = 0, pending = 0;
    uint32_t cap = 0, flags = 0;
    int whyCount[kWhyCount] = {}, onCompass = 0, slices = 0;
    double passMs = 0.0;
    unsigned long long scanAt = 0, okAt = 0;
    int failStreak = 0; // scans failed in a row (review L7: 3 quick retries, then the 100 ms cadence until one succeeds)
    unsigned long long failSince = 0, failLogAt = 0;
    int busyWindow = 0, busyLastSec = 0, discarded = 0;
    unsigned long long busyAt = 0;
    const char* why = "not scanned yet";
    char whyBuf[64] = "";
    bool haveTarget = false;
    Cand target;
    int targetMode = -1;
    bool haveNav = false; // the game's navigation target, as of the last pass (or the last re-read)
    Cand nav;
    const char* navWhy = "not read yet";
    uintptr_t navLoggedM = 1; // (the nav target last logged; 1 = none logged yet)
    int listPending = 0;      // (Write marker list: frames left to retry a busy scan)
    unsigned long long scanLogAt = 0;
};
MarkerState g_mk;

constexpr int kMaxCands = 256; // (review F2: was 64 -- distant objectives fell out behind the near loot / tagged enemies)

bool ReadCamera(float cam[4])
{
    return ReadBytes(Base() + kCamSnapshot, cam, sizeof(float) * 4) && std::isfinite(cam[0]) && std::isfinite(cam[1]) && std::isfinite(cam[2]);
}

// A world position the compass can use: finite, inside the research's bounds (|x|, |y| < 30000, |z| < 10000), not all 0.
bool PosOk(const float p[3])
{
    return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]) && std::fabs(p[0]) < 30000.0f && std::fabs(p[1]) < 30000.0f &&
           std::fabs(p[2]) < 10000.0f && !(p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f);
}

// One list entry against every filter (trace2 markers.md, verify markers 2), all reads, nothing written: its record in one
// 0x38-byte copy; rec+0x34 == i; a world or compass style (styleNeeded -- one read for the whole record instead of the first
// build's desc+0x80 / +0x90; off for the navigation target, whose end can be a world-map place); the handle; M+0x1EC == i;
// M+0x25F registered AND active (bit 1 = active: the HUD's item loop GRB.exe+344BE90 drops the items of a marker without it --
// not "retired" as the first research read it; the first build checked bit 0 only); M+0x259 != 10; a sane position; not the
// player's own. rec: the record as read (when it was readable).
MarkerWhy CheckEntry(uintptr_t entry, int i, uintptr_t player, const float cam[4], bool styleNeeded, Cand* out, MarkerRec* rec = nullptr)
{
    MarkerRec r{};
    if (entry < 0x10000 || !ReadBytes(entry, &r, sizeof(r)))
        return kWhyRecord;
    if (rec)
        *rec = r;
    if (r.index != static_cast<uint32_t>(i))
        return kWhyIndex;
    if (styleNeeded && r.style[0] == kNoStyle && r.style[1] == kNoStyle)
        return kWhyNoStyle;
    uintptr_t M = 0;
    int tag = 0, id = -1;
    if (r.h < 0x10000 || !Read(r.h + 0xC, &tag) || tag >= 0 || !Read(r.h, &M) || M < 0x10000)
        return kWhyHandle;
    if (!Read(M + 0x1EC, &id) || id != i)
        return kWhyMIndex;
    uint8_t flags = 0, source = 0, areaType = 0, inRange = 0;
    if (!Read(M + 0x25F, &flags) || (flags & 3u) != 3u)
        return kWhyInactive;
    if (!Read(M + 0x259, &source) || source == 10)
        return kWhyDisabled;
    float p[3] = {};
    if (!ReadBytes(M + 0x10, p, sizeof(p)) || !PosOk(p))
        return kWhyPosition;
    Cand c;
    c.owner = Resolve(M + 0xF0);
    if (player && c.owner == player)
        return kWhyPlayer;
    c.i = i;
    c.h = r.h;
    c.M = M;
    c.source = source;
    if (!Read(M + 0x78, &c.desc))
        c.desc = 0;
    if (c.desc >= 0x10000)
        Read(c.desc + 0x1C, &c.kind);
    c.onCompass = r.style[1] != kNoStyle && r.item[1] != -1 && Read(M + 0x195, &inRange) && inRange != 0;
    memcpy(c.pos, p, sizeof(p));
    const float dx = p[0] - cam[0], dy = p[1] - cam[1], dz = p[2] - cam[2];
    c.dist = std::sqrt(dx * dx + dy * dy);
    c.dist3 = std::sqrt(dx * dx + dy * dy + dz * dz);
    Read(M + 0x1D8, &c.gameDist3);
    Read(M + 0x1DC, &c.gameDistH);
    if (Read(M + 0x25D, &areaType) && areaType == 2 && Read(M + 0x1D4, &c.radius) && std::isfinite(c.radius) && c.radius > 0.0f && c.radius < 5000.0f)
    {
        c.area = true;
        c.dist = std::max(0.0f, c.dist - c.radius);
    }
    *out = c;
    return kWhyOk;
}

// THE GAME'S NAVIGATION TARGET (trace2 markers.md 4, verify markers 4): the manager's update refreshes a handle at mgr+0x108
// every frame from GRB.exe+2569D80 (the world map's active route), and the HUD item callback GRB.exe+34614C0 gives that marker
// a style of its own -- LIKELY the map beacon while one is placed, else the tracked objective (the dump's NAV flag checks it).
// Resolve(mgr+0x108): p = [mgr+0x108], M = [p] while [p+0xC] < 0 (verify: not Resolve([mgr+0x108]), one dereference fewer);
// then checked through the list like Revalidate (M+0x1EC within the count, the list's record at that index names the same M)
// and against every filter but the style.
bool NavTarget(uintptr_t mgr, uintptr_t player, const float cam[4], Cand* out, const char** why)
{
    const uintptr_t M = Resolve(mgr + 0x108);
    int id = -1;
    uint32_t cw = 0;
    uintptr_t list = 0, entry = 0;
    if (M < 0x10000)
    {
        *why = "none";
        return false;
    }
    if (!Read(M + 0x1EC, &id) || !Read(mgr + 0xA8, &cw) || id < 0 || id >= static_cast<int>(cw >> 16) || !Read(mgr + 0xA0, &list) || list < 0x10000 ||
        !Read(list + 8 * static_cast<uintptr_t>(id), &entry))
    {
        *why = "not in the list";
        return false;
    }
    Cand c;
    const MarkerWhy w = CheckEntry(entry, id, player, cam, false, &c);
    if (w != kWhyOk || c.M != M)
    {
        *why = w != kWhyOk ? kWhyNames[w] : "the list's record names another marker";
        return false;
    }
    c.nav = true;
    *out = c;
    *why = "ok";
    return true;
}

// The nav target read again (at a pass's end; at once when the Waypoint target fails its re-check) and its change logged: the
// index, M+0x259, the descriptor and its kind, M+0x114 (the icon), the distance.
void UpdateNav(const float cam[4], uintptr_t player)
{
    MarkerState& k = g_mk;
    Cand nav;
    const char* why = "no marker manager";
    k.haveNav = k.mgr && NavTarget(k.mgr, player, cam, &nav, &why);
    k.navWhy = why;
    if (k.haveNav)
        k.nav = nav;
    const uintptr_t M = k.haveNav ? k.nav.M : 0;
    if (M == k.navLoggedM)
        return;
    k.navLoggedM = M;
    static int logs = 0;
    if (logs++ >= 200)
        return;
    if (k.haveNav)
    {
        uint32_t icon = 0;
        Read(M + 0x114, &icon);
        BPVR_LOG("markers: nav target #%d kind259 %u desc %p kind 0x%X icon 0x%X at %.0f m%s%s (M %p)", k.nav.i, k.nav.source, reinterpret_cast<void*>(k.nav.desc),
                 k.nav.kind, icon, k.nav.dist, k.nav.area ? " (area)" : "", k.nav.onCompass ? ", on the game's compass" : "", reinterpret_cast<void*>(M));
    }
    else
        BPVR_LOG("markers: nav target none (%s)", why);
}

// The entry pointer at index i (< n), through the pass's chunk (kChunk pointers a read; dropped at every slice -- a stale
// pointer would only fail its index check). A chunk that can't be read whole is read one pointer at a time; false = not even
// that (the pass stops: no fault storm over thousands of entries).
bool EntryAt(ScanPass& p, int i, int n, uintptr_t* entry)
{
    if (p.chunkAt < 0 || i < p.chunkAt || i >= p.chunkAt + p.chunkLen)
    {
        p.chunkAt = i;
        p.chunkLen = std::min(kChunk, n - i);
        if (!ReadBytes(p.list + 8 * static_cast<uintptr_t>(i), p.chunk, sizeof(uintptr_t) * static_cast<size_t>(p.chunkLen)))
        {
            p.chunkAt = -1;
            return Read(p.list + 8 * static_cast<uintptr_t>(i), entry);
        }
    }
    *entry = p.chunk[i - p.chunkAt];
    return true;
}

// THE SCAN, one slice (lock-free; the manager's lock is never taken): 1 = a pass finished (k.cands replaced), 0 = running /
// this frame's slice waits for the lock, -1 = failed (k.why). mgr = [GRB.exe+5B5D700]; the count and capacity read together
// (u32 +0xA8: count = >> 16, capacity = & 0x3FFF) and only a count over the capacity or no list rejected; a pass starts only
// with the lock word +0xD8 free and a slice waits while it is held (kept from the first build). full: no time budget (the
// marker list wants the whole list now).
int MarkerScanStep(unsigned long long now, bool full)
{
    MarkerState& k = g_mk;
    ScanPass& p = k.pass;
    auto fail = [&](const char* why, bool thrownAway) {
        if (p.active && thrownAway)
            ++k.discarded;
        p.active = false;
        k.why = why;
        return -1;
    };
    uintptr_t mgr = 0, list = 0;
    uint32_t lock = 0, cw = 0;
    if (!p.active)
        k.scanAt = now; // (every start, failed or not: the retry cadence counts from here)
    if (!Read(Base() + kMarkerMgrGlobal, &mgr) || mgr < 0x10000)
    {
        k.mgr = 0;
        k.cands.clear();
        k.haveTarget = false;
        k.haveNav = false;
        return fail("no marker manager", false);
    }
    if (mgr != k.mgr)
    {
        k.cands.clear();
        k.haveTarget = false;
        k.haveNav = false;
        k.mgr = mgr;
        p.active = false;
        k.scanAt = now;
    }
    if (!Read(mgr + 0xD8, &lock) || !Read(mgr + 0xA8, &cw) || !Read(mgr + 0xA0, &list))
        return fail("the marker manager isn't readable", true);
    const uint32_t n = cw >> 16, cap = cw & 0x3FFFu;
    if (n > cap || (n && list < 0x10000))
    {
        if (n > cap)
            snprintf(k.whyBuf, sizeof(k.whyBuf), "count %u over capacity %u", n, cap);
        else
            snprintf(k.whyBuf, sizeof(k.whyBuf), "no marker list (count %u, capacity %u)", n, cap);
        return fail(k.whyBuf, true);
    }
    if (!p.active)
    {
        if (lock)
        {
            ++k.busyWindow;
            return fail("the marker manager is busy (lock held)", false);
        }
        p.active = true;
        p.list = list;
        p.next = 0;
        p.slices = 0;
        p.onCompass = 0;
        memset(p.why, 0, sizeof(p.why));
        p.startAt = now;
        p.ticks = 0;
        p.found.clear();
        uint16_t pending = 0;
        Read(mgr + 0x1A, &pending);
        k.pending = pending;
    }
    else
    {
        if (Age(now, p.startAt) >= kPassGiveUpMs)
            return fail("the scan didn't finish in 2 s: the lock held (thrown away)", true);
        if (lock)
        {
            ++k.busyWindow;
            return 0;
        }
        if (list != p.list)
            return fail("the list moved during the scan (thrown away)", true);
    }
    float cam[4] = {};
    if (!ReadCamera(cam))
        return fail("no camera snapshot", true);
    const uintptr_t player = game::ReadGate().localPlayer;
    const unsigned long long age = Age(now, p.startAt);
    const bool unlimited = full || age >= kPassFinishMs;
    const double budgetMs = kSliceMs * (1.0 + static_cast<double>(age) / 200.0);
    const long long t0 = perf::Now();
    const int count = static_cast<int>(n);
    p.chunkAt = -1;
    ++p.slices;
    for (int done = 0; p.next < count; ++done)
    {
        // (the clock read every 16 entries after the first 64)
        if (!unlimited && done >= 64 && (done & 15) == 0 && perf::ToMs(perf::Now() - t0) >= budgetMs)
            break;
        const int i = p.next++;
        uintptr_t entry = 0;
        if (!EntryAt(p, i, count, &entry))
            return fail("the marker list isn't readable", true);
        Cand c;
        const MarkerWhy w = CheckEntry(entry, i, player, cam, true, &c);
        ++p.why[w];
        if (w == kWhyOk)
        {
            p.onCompass += c.onCompass ? 1 : 0;
            p.found.push_back(c);
        }
        else if (w == kWhyRecord && p.why[kWhyRecord] > 64)
            return fail("over 64 unreadable records (thrown away)", true);
    }
    p.ticks += perf::Now() - t0;
    if (p.next < count)
        return 0;
    // THE END: the array pointer once more (a reallocation throws the pass away -- a changed count doesn't); the nav target;
    // the cap; published.
    uintptr_t list2 = 0;
    if (!Read(mgr + 0xA0, &list2) || list2 != p.list)
        return fail("the list moved during the scan (thrown away)", true);
    p.active = false;
    UpdateNav(cam, player);
    std::vector<Cand>& found = p.found;
    for (Cand& c : found)
        c.nav = k.haveNav && c.M == k.nav.M;
    std::sort(found.begin(), found.end(), [](const Cand& a, const Cand& b) { return a.dist < b.dist; });
    // THE CAP (review F2): the nearest kMaxCands -- but the current target (Picked or Nearest; haveTarget = it passed its last
    // re-check through the list) is never cut: past the cap it takes the last place, after the nearest kMaxCands - 1 (still in
    // distance order, so Next / Previous still step by distance), and is not swapped for the nearest by PickTarget. (One that
    // fails this scan's own checks is gone as before.)
    if (found.size() > static_cast<size_t>(kMaxCands))
    {
        size_t t = found.size();
        if (k.haveTarget)
            for (size_t i = 0; i < found.size(); ++i)
                if (found[i].h == k.target.h && found[i].M == k.target.M && found[i].desc == k.target.desc)
                {
                    t = i;
                    break;
                }
        if (t >= static_cast<size_t>(kMaxCands) && t < found.size())
        {
            const Cand keep = found[t];
            found.resize(kMaxCands - 1);
            found.push_back(keep);
        }
        else
            found.resize(kMaxCands);
    }
    k.cands.swap(found);
    found.clear(); // (the old list; its storage kept for the next pass)
    k.entryCount = count;
    k.cap = cap;
    k.flags = (cw >> 14) & 3u;
    memcpy(k.whyCount, p.why, sizeof(k.whyCount));
    k.valid = p.why[kWhyOk];
    k.onCompass = p.onCompass;
    k.slices = p.slices;
    k.passMs = perf::ToMs(p.ticks);
    k.okAt = now;
    k.scanAt = now; // (the next pass 100 ms after this one finished, not back to back)
    k.why = "ok";
    return 1;
}

// The scan line (the first finished pass, then every 60 s; the marker list): the count and capacity (the first build never
// logged them -- the open world's thousands are why its 1024 cap failed every scan), how many entries passed each filter, the
// candidates (how many on the game's compass now, how many kept), the nav target, the pass's cost.
void LogScan(const char* what)
{
    const MarkerState& k = g_mk;
    int checked = 0;
    for (int w = 0; w < kWhyCount; ++w)
        checked += k.whyCount[w];
    char passed[320] = "";
    size_t at = 0;
    int left = checked;
    for (int w = 1; w < kWhyCount && at < sizeof(passed); ++w)
    {
        left -= k.whyCount[w];
        const int wrote = snprintf(passed + at, sizeof(passed) - at, "%s%s %d", w > 1 ? ", " : "", kPassNames[w], left);
        at += wrote > 0 ? static_cast<size_t>(wrote) : 0;
    }
    char nav[112];
    if (k.haveNav)
        snprintf(nav, sizeof(nav), "#%d kind259 %u kind 0x%X at %.0f m", k.nav.i, k.nav.source, k.nav.kind, k.nav.dist);
    else
        snprintf(nav, sizeof(nav), "none (%s)", k.navWhy);
    BPVR_LOG("markers: %s: manager %p, count %d of capacity %u (flags %u, %d pending); %d checked, passed: %s = %d candidates (%d on the game's "
             "compass now, %d kept); nav target %s; %.2f ms over %d frame(s), lock busy %d/s, %d scans thrown away",
             what, reinterpret_cast<void*>(k.mgr), k.entryCount, k.cap, k.flags, k.pending, checked, passed, k.valid, k.onCompass,
             static_cast<int>(k.cands.size()), nav, k.passMs, k.slices, k.busyLastSec, k.discarded);
}

int RankOf(const Cand& t)
{
    for (size_t i = 0; i < g_mk.cands.size(); ++i)
        if (g_mk.cands[i].h == t.h && g_mk.cands[i].M == t.M && g_mk.cands[i].desc == t.desc)
            return static_cast<int>(i);
    return -1;
}

// The target re-checked through the list every frame (verify2 markers correction 2: a pooled M can come back as another
// marker). FOLLOWED BY ITS OWN INDEX (trace2 markers.md 3, 2026-12-16 second pass): a compaction moves the list's last record
// into a freed slot and re-indexes it, and a newly placed marker (a ping, a beacon) sits at the end -- so the index saved at the
// scan went stale whenever any other marker went (loot, an enemy dying), the target "failed" and Picked silently switched.
// Now: [h] == M, [h+0xC] < 0, id = M+0x1EC within the count (u32 +0xA8 >> 16), the list's record at id names h, M+0x78 == the
// saved desc, M+0x25F registered + active; t.i follows id. The position read lock-free (the per-marker lock M+0x100 guards
// it: a torn read is one frame's position, accepted).
bool Revalidate(Cand& t, float pos[3])
{
    uintptr_t mgr = 0, list = 0, entry = 0, eh = 0, M = 0, desc = 0;
    uint32_t cw = 0;
    int tag = 0, id = -1;
    uint8_t f = 0;
    if (!Read(Base() + kMarkerMgrGlobal, &mgr) || mgr != g_mk.mgr || t.h < 0x10000 || !Read(t.h, &M) || M != t.M || !Read(t.h + 0xC, &tag) || tag >= 0 ||
        !Read(M + 0x1EC, &id) || !Read(mgr + 0xA8, &cw) || id < 0 || id >= static_cast<int>(cw >> 16) || !Read(mgr + 0xA0, &list) || list < 0x10000 ||
        !Read(list + 8 * static_cast<uintptr_t>(id), &entry) || entry < 0x10000 || !Read(entry, &eh) || eh != t.h || !Read(M + 0x78, &desc) ||
        desc != t.desc || !Read(M + 0x25F, &f) || (f & 3u) != 3u || !ReadBytes(M + 0x10, pos, sizeof(float) * 3))
        return false;
    t.i = id;
    return std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]) && std::fabs(pos[0]) < 30000.0f && std::fabs(pos[1]) < 30000.0f &&
           std::fabs(pos[2]) < 10000.0f;
}

// The compass target modes (settings kCompassTargetNames; values appended, never reordered): 0 Nearest, 1 Picked, 2 Waypoint.
const char* ModeName(int mode) { return mode == 1 ? "Picked" : mode == 2 ? "Waypoint" : "Nearest"; }

// Nearest: the nearest candidate at least 2 m away (one closer turns the arrow around), kept until another is nearer by
// max(1 m, 5%). Picked: the target stays while it is in the list; else the nearest. (Waypoint with no route: the Nearest rule.)
void PickTarget(int mode, const char* why)
{
    MarkerState& k = g_mk;
    if (k.cands.empty())
    {
        k.haveTarget = false;
        return;
    }
    int best = 0;
    for (size_t i = 0; i < k.cands.size(); ++i)
        if (k.cands[i].dist >= 2.0f)
        {
            best = static_cast<int>(i);
            break;
        }
    const int cur = k.haveTarget ? RankOf(k.target) : -1;
    int pick = best;
    if (cur >= 0)
    {
        if (mode == 1)
            pick = cur;
        else
        {
            const Cand& b = k.cands[best];
            pick = k.cands[cur].dist > b.dist + std::max(1.0f, 0.05f * b.dist) || k.cands[cur].dist < 2.0f ? best : cur;
        }
    }
    const bool changed = cur != pick || k.targetMode != mode; // (cur -1 = no target before)
    k.target = k.cands[pick];
    k.haveTarget = true;
    if (changed)
    {
        static int logs = 0;
        if (logs++ < 300)
            BPVR_LOG("compass: target -> #%d kind 0x%X at %.0f m (%s%s%s)", k.target.i, k.target.kind, k.target.dist,
                     mode == 2 ? "Waypoint: no route, nearest" : ModeName(mode), why ? ", " : "", why ? why : "");
    }
    k.targetMode = mode;
}

// WAYPOINT (2026-12-16 second pass, the default; user: "Compass points north but never at any hud markers"): the game's
// navigation target while there is one (k.haveNav: the last pass's read, or the re-read when the target went), else the
// Nearest rule (PickTarget).
void ChooseTarget(int mode, const char* why)
{
    MarkerState& k = g_mk;
    if (mode != 2 || !k.haveNav)
    {
        PickTarget(mode, why);
        return;
    }
    const bool changed = !k.haveTarget || !k.target.nav || k.target.M != k.nav.M || k.target.h != k.nav.h || k.targetMode != mode;
    k.target = k.nav;
    k.haveTarget = true;
    k.targetMode = mode;
    if (changed)
    {
        static int logs = 0;
        if (logs++ < 300)
            BPVR_LOG("compass: target -> waypoint #%d kind 0x%X (+0x259 %u) at %.0f m (the game's route%s%s)", k.target.i, k.target.kind, k.target.source,
                     k.target.dist, why ? ", " : "", why ? why : "");
    }
}

void SetCompassNote(const char* text)
{
    if (strncmp(settings::gCompassNote, text, sizeof(settings::gCompassNote)) != 0)
        snprintf(settings::gCompassNote, sizeof(settings::gCompassNote), "%s", text);
}

void WriteMarkerList(unsigned long long now);

void CompassFrame(vrhud::Snapshot& s, unsigned long long now, bool wanted, int step, bool listButton, bool report)
{
    MarkerState& k = g_mk;
    if (listButton)
        k.listPending = 30; // (a busy scan retried for up to 30 frames)
    // Lock busy per second (the scan line).
    if (now - k.busyAt >= 1000)
    {
        k.busyLastSec = k.busyWindow;
        k.busyWindow = 0;
        k.busyAt = now;
    }
    if (!wanted && !k.listPending && !report)
    {
        k.haveTarget = false;
        k.targetMode = -1;
        k.pass.active = false; // (a pass left half-way starts again when the compass is wanted)
        k.failStreak = 0;
        return;
    }
    // THE SCAN: a pass 100 ms after the last one finished, in slices over the frames it takes (MarkerScanStep); a failed one
    // retried after 16 ms, at most 3 times in a row -- then the 100 ms cadence until one succeeds (review L7, a busy list in a
    // firefight no longer scans every frame); at once and whole for the marker list.
    bool scanned = false;
    if (k.pass.active || k.listPending || now - k.scanAt >= 100 || (k.okAt < k.scanAt && k.failStreak <= 3 && now - k.scanAt >= 16))
    {
        const int r = MarkerScanStep(now, k.listPending > 0);
        scanned = r > 0;
        if (r > 0)
            k.failStreak = 0;
        else if (r < 0)
        {
            if (!k.failStreak)
                k.failSince = now;
            k.failStreak = std::min(k.failStreak + 1, 1000);
            // (the first build failed every scan of the session without a line: now one a minute after 10 s of failures)
            static int failLogs = 0;
            if (Age(now, k.failSince) >= 10000 && (!k.failLogAt || Age(now, k.failLogAt) >= 60000) && failLogs < 30)
            {
                ++failLogs;
                k.failLogAt = now;
                BPVR_LOG("markers: no scan has finished for %.0f s (%d failed in a row): %s", static_cast<double>(Age(now, k.failSince)) / 1000.0, k.failStreak,
                         k.why);
            }
        }
        static int scanLogs = 0;
        if (scanned && (!k.scanLogAt || now - k.scanLogAt >= 60000) && scanLogs < 120)
        {
            ++scanLogs;
            k.scanLogAt = now;
            LogScan("scan");
        }
    }
    if (k.listPending)
    {
        if (scanned)
        {
            k.listPending = 0;
            WriteMarkerList(now);
        }
        else if (--k.listPending == 0)
            BPVR_LOG("markers: marker list NOT written: %s (30 frames)", k.why);
    }
    const int mode = settings::kVrHudCompassTarget >= 0 && settings::kVrHudCompassTarget <= 2 ? settings::kVrHudCompassTarget : 2;
    if (wanted)
    {
        if (scanned || k.targetMode != mode)
            ChooseTarget(mode, k.targetMode != mode && k.targetMode >= 0 ? "mode changed" : nullptr);
        // NEXT / PREVIOUS (Picked): through the candidates by distance (Next = farther), wrapping.
        if (step != 0 && mode == 1 && !k.cands.empty())
        {
            const int n = static_cast<int>(k.cands.size());
            int r = k.haveTarget ? RankOf(k.target) : -1;
            r = r < 0 ? 0 : ((r + step) % n + n) % n;
            k.target = k.cands[r];
            k.haveTarget = true;
            static int logs = 0;
            if (logs++ < 300)
                BPVR_LOG("compass: target -> #%d kind 0x%X at %.0f m (Picked, %s)", k.target.i, k.target.kind, k.target.dist, step > 0 ? "Next" : "Previous");
        }
        else if (step != 0 && mode != 1)
        {
            static int logs = 0;
            if (logs++ < 20)
                BPVR_LOG("compass: Next / Previous pressed with the target on %s: set Compass target to Picked to step", ModeName(mode));
        }
    }
    // EVERY FRAME: the target through the list, its position, into tracking space.
    float pos[3] = {};
    bool targetOk = false;
    if (wanted && k.haveTarget)
    {
        targetOk = Revalidate(k.target, pos);
        if (!targetOk)
        {
            static int logs = 0;
            if (logs++ < 200)
                BPVR_LOG("compass: target #%d (kind 0x%X%s) gone (failed its re-check through the list); picking again", k.target.i, k.target.kind,
                         k.target.nav ? ", the waypoint" : "");
            const int r = RankOf(k.target);
            if (r >= 0)
                k.cands.erase(k.cands.begin() + r);
            k.haveTarget = false;
            if (mode == 2)
            {
                // (Waypoint: the route's target read again at once -- a new beacon replaces the old one between passes)
                float c4[4] = {};
                if (ReadCamera(c4))
                    UpdateNav(c4, game::ReadGate().localPlayer);
                else
                    k.haveNav = false;
            }
            ChooseTarget(mode, "the last one went");
            targetOk = k.haveTarget && Revalidate(k.target, pos);
        }
    }
    // NORTH (review M1): the game world's +Y (LIKELY: the heading function's axis; the marker list logs the check) as a tracking
    // direction (OpenVR's axes), from the camera snapshot's position and that point + Y -- whenever stereo places world points,
    // WITH OR WITHOUT a target (northValid), so the watch shows its rose and N with no marker and north can be checked. valid
    // still means "a target exists" (target / distM / label filled only then).
    const float noTurn[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    auto northAt = [&](const float at[3]) {
        const double p0[3] = {at[0], at[1], at[2]}, p1[3] = {at[0], at[1] + 1.0, at[2]};
        float a[3], aq[4], b[3], bq[4];
        if (!stereo::WorldToTracking(p0, noTurn, a, aq) || !stereo::WorldToTracking(p1, noTurn, b, bq))
            return false;
        const float northRig[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        vrhud::RigToOpenVrVec(northRig, s.compass.north);
        s.compass.northValid = true;
        return true;
    };
    float cam[4] = {};
    const bool haveCam = wanted && ReadCamera(cam);
    if (haveCam)
        northAt(cam);
    char note[96];
    if (wanted && targetOk)
    {
        float dist = k.target.dist;
        if (haveCam)
        {
            const float dx = pos[0] - cam[0], dy = pos[1] - cam[1];
            dist = std::sqrt(dx * dx + dy * dy);
            if (k.target.area)
                dist = std::max(0.0f, dist - k.target.radius);
        }
        const double w[3] = {pos[0], pos[1], pos[2]};
        float tp[3], tq[4];
        const int rank = RankOf(k.target);
        // (no camera snapshot: north from the target's point instead, as before -- a target always comes with north)
        if (stereo::WorldToTracking(w, noTurn, tp, tq) && (s.compass.northValid || northAt(pos)))
        {
            s.compass.valid = true;
            vrhud::RigToOpenVrVec(tp, s.compass.target);
            s.compass.distM = dist;
            // (Waypoint: the route's target named as such; in Nearest / Picked a candidate that is also the route's says so)
            if (k.target.nav && mode == 2)
            {
                snprintf(s.compass.label, sizeof(s.compass.label), "Waypoint - kind 0x%X%s", k.target.kind, k.target.area ? " (area)" : "");
                snprintf(note, sizeof(note), "Waypoint: the game's route, kind 0x%X (+0x259 %u), %.0f m", k.target.kind, k.target.source, dist);
            }
            else
            {
                if (k.target.nav)
                    snprintf(s.compass.label, sizeof(s.compass.label), "Marker %d/%d - waypoint", rank >= 0 ? rank + 1 : 0, static_cast<int>(k.cands.size()));
                else
                    snprintf(s.compass.label, sizeof(s.compass.label), "Marker %d/%d - kind 0x%X%s", rank >= 0 ? rank + 1 : 0, static_cast<int>(k.cands.size()),
                             k.target.kind, k.target.area ? " (area)" : "");
                snprintf(note, sizeof(note), "%s: marker %d/%d, kind 0x%X, %.0f m", mode == 2 ? "No route, nearest" : ModeName(mode), rank >= 0 ? rank + 1 : 0,
                         static_cast<int>(k.cands.size()), k.target.kind, dist);
            }
        }
        else
            snprintf(note, sizeof(note), "%s: %s at %.0f m (no tracking placement: stereo not running)", ModeName(mode), k.target.nav ? "the route's target" : "a marker",
                     dist);
    }
    else if (!k.mgr || !k.okAt)
        snprintf(note, sizeof(note), "%s", k.why);
    else if (k.cands.empty())
        snprintf(note, sizeof(note), "no markers (%d in the list, none passed)", k.entryCount);
    else
        snprintf(note, sizeof(note), "%s", mode == 1 ? "Picked: Next / Previous" : mode == 2 ? "the game's route; else the nearest" : "nearest marker");
    if (wanted)
        SetCompassNote(note);
    if (report)
    {
        char nav[112];
        if (k.haveNav)
            snprintf(nav, sizeof(nav), "#%d kind259 %u kind 0x%X at %.0f m", k.nav.i, k.nav.source, k.nav.kind, k.nav.dist);
        else
            snprintf(nav, sizeof(nav), "none (%s)", k.navWhy);
        BPVR_LOG("hudsrc report: markers: manager %p (%s), count %d of capacity %u, %d candidates (%d kept, %d on the game's compass), last pass %.2f ms over %d "
                 "frame(s), lock busy %d/s, %d scans thrown away (%d failed in a row); nav target %s; target %s #%d kind 0x%X%s (%s); compass %s, north %s",
                 reinterpret_cast<void*>(k.mgr), k.why, k.entryCount, k.cap, k.valid, static_cast<int>(k.cands.size()), k.onCompass, k.passMs, k.slices,
                 k.busyLastSec, k.discarded, k.failStreak, nav, k.haveTarget ? "" : "none", k.haveTarget ? k.target.i : -1, k.target.kind,
                 k.haveTarget && k.target.nav ? " (the route's)" : "", ModeName(mode), s.compass.valid ? note : "not valid", s.compass.northValid ? "valid" : "none");
    }
}

// WRITE MARKER LIST (Diagnostics; 2026-12-16 second pass for the open world's thousands -- the first build's list was never
// written: its scan never got past the 1024 cap): a numbered section appended to bpvr_markers.txt in the game folder (written
// on a thread of its own). It runs right after a finished pass (the lock was free), on the game thread: one walk of the whole
// list (a button press; a few ms for thousands). The manager (count, capacity, flags, pending), the navigation target (raw
// and checked), the heading check; the entries per reason (the map's places -- no world / compass style -- are counted, not
// listed) and the records with a style / an item per widget type; then one line per entry WITH a world or compass style (the
// nav target always), at most kListMax: NAV, why, M+0x259 (source kind), M+0x25F (flags), M+0x114 (icon), M+0x1F0 (place
// index), the record's styles and item indices, the in-range bytes M+0x181 / +0x195 / +0x1A9 (world / compass / map), the
// kind, position, distances and owner; raw desc / M bytes and strings for the first kDeepLive candidates and the nav target;
// summaries per source kind and per descriptor. Names the kinds (objective, beacon, aim ping, tagged enemy) by comparing dumps.
void WriteMarkerList(unsigned long long now)
{
    static int dumps = 0;
    MarkerState& k = g_mk;
    const uintptr_t mgr = k.mgr;
    uintptr_t list = 0;
    uint32_t cw = 0;
    if (!mgr || !Read(mgr + 0xA8, &cw) || !Read(mgr + 0xA0, &list) || (cw >> 16) > (cw & 0x3FFFu) || ((cw >> 16) && list < 0x10000))
    {
        BPVR_LOG("markers: marker list NOT written: the manager %p isn't readable now (+0xA8 = 0x%08X, list %p)", reinterpret_cast<void*>(mgr), cw,
                 reinterpret_cast<void*>(list));
        return;
    }
    const int n = static_cast<int>(cw >> 16);
    const int dump = ++dumps;
    float cam[4] = {}, fwd[4] = {}, north[4] = {};
    float heading = 0.0f;
    ReadCamera(cam);
    ReadBytes(Base() + kCamSnapshot + 0x20, fwd, sizeof(fwd));
    Read(Base() + kHudHeading, &heading);
    ReadBytes(Base() + kNorthAxis, north, sizeof(north));
    const uintptr_t player = game::ReadGate().localPlayer;
    const float camDeg = std::atan2(fwd[0], fwd[1]) * 57.29578f;
    // The pointers in chunks of 2048 (a chunk that can't be read stays 0: its entries count as unreadable records).
    std::vector<uintptr_t> ptrs(static_cast<size_t>(n), 0);
    int badChunks = 0;
    for (int at = 0; at < n; at += 2048)
    {
        const int len = std::min(2048, n - at);
        if (!ReadBytes(list + 8 * static_cast<uintptr_t>(at), ptrs.data() + at, sizeof(uintptr_t) * static_cast<size_t>(len)))
        {
            std::fill(ptrs.begin() + at, ptrs.begin() + at + len, uintptr_t{0});
            ++badChunks;
        }
    }
    // The nav target raw: p = [mgr+0x108], M = Resolve(mgr+0x108), its index M+0x1EC.
    uintptr_t navP = 0;
    Read(mgr + 0x108, &navP);
    const uintptr_t navM = Resolve(mgr + 0x108);
    int navIdx = -1;
    if (navM >= 0x10000)
        Read(navM + 0x1EC, &navIdx);
    struct Kind
    {
        int count = 0;
        float nearest = 1e9f;
        uint32_t kind = 0;
    };
    std::map<uintptr_t, Kind> kinds; // per descriptor (candidates)
    struct Source
    {
        int listed = 0, cands = 0, onCompass = 0;
        float nearest = 1e9f;
    };
    std::map<int, Source> sources; // per M+0x259 (listed entries)
    int whyCount[kWhyCount] = {}, withStyle[kWidgetTypes] = {}, withItem[kWidgetTypes] = {};
    int listed = 0, unlisted = 0, cands = 0, deep = 0, deepSkipped = 0;
    bool navListed = false;
    constexpr int kListMax = 3000, kDeepLive = 100;
    std::string lines;
    for (int i = 0; i < n; ++i)
    {
        MarkerRec r{};
        Cand c;
        const MarkerWhy w = CheckEntry(ptrs[static_cast<size_t>(i)], i, player, cam, true, &c, &r);
        ++whyCount[w];
        const bool own = w != kWhyRecord && w != kWhyIndex; // (the record read is this index's)
        if (own)
            for (int ty = 0; ty < kWidgetTypes; ++ty)
            {
                withStyle[ty] += r.style[ty] != kNoStyle ? 1 : 0;
                withItem[ty] += r.item[ty] != -1 ? 1 : 0;
            }
        uintptr_t M = 0;
        const bool isNav = own && i == navIdx && r.h >= 0x10000 && Read(r.h, &M) && M == navM;
        if (!(own && (r.style[0] != kNoStyle || r.style[1] != kNoStyle)) && !isNav)
            continue; // (counted only: the map's places and the like)
        if (listed >= kListMax && !isNav)
        {
            ++unlisted;
            continue;
        }
        ++listed;
        navListed = navListed || isNav;
        if (!M && (r.h < 0x10000 || !Read(r.h, &M)))
            M = 0;
        uint8_t source = 0, flags = 0, inRange[3] = {};
        uint32_t icon = 0, kind = 0;
        int place = -1;
        uintptr_t desc = 0;
        float pos[3] = {};
        if (M >= 0x10000)
        {
            Read(M + 0x259, &source);
            Read(M + 0x25F, &flags);
            Read(M + 0x114, &icon);
            Read(M + 0x1F0, &place);
            Read(M + 0x181, &inRange[0]);
            Read(M + 0x195, &inRange[1]);
            Read(M + 0x1A9, &inRange[2]);
            if (!Read(M + 0x78, &desc))
                desc = 0;
            if (desc >= 0x10000)
                Read(desc + 0x1C, &kind);
            ReadBytes(M + 0x10, pos, sizeof(pos));
        }
        std::string styles, items;
        for (int ty = 0; ty < kWidgetTypes; ++ty)
        {
            if (r.style[ty] == kNoStyle)
                Addf(styles, "%s-", ty ? " " : "");
            else
                Addf(styles, "%s%X", ty ? " " : "", r.style[ty]);
            if (r.item[ty] == -1)
                Addf(items, "%s-", ty ? " " : "");
            else
                Addf(items, "%s%d", ty ? " " : "", r.item[ty]);
        }
        Addf(lines, "#%d%s %s | M %p | src %u flags %02X icon 0x%X place %d | styles %s | items %s | in range %02X %02X %02X | kind 0x%X desc %p | %.1f %.1f %.1f",
             i, isNav ? " NAV" : "", w == kWhyOk ? "ok" : kWhyNames[w], reinterpret_cast<void*>(M), source, flags, icon, place, styles.c_str(), items.c_str(),
             inRange[0], inRange[1], inRange[2], kind, reinterpret_cast<void*>(desc), pos[0], pos[1], pos[2]);
        Source& so = sources[source];
        ++so.listed;
        if (w == kWhyOk)
        {
            ++cands;
            ++so.cands;
            so.onCompass += c.onCompass ? 1 : 0;
            so.nearest = std::min(so.nearest, c.dist);
            Addf(lines, " | %.1f / %.1f m vs game %.1f / %.1f", c.dist, c.dist3, c.gameDistH, c.gameDist3);
            if (c.onCompass)
                lines += " | ON COMPASS";
            if (c.area)
                Addf(lines, " | area %.1f", c.radius);
            Addf(lines, " | owner %p", reinterpret_cast<void*>(c.owner));
            double opos[3] = {};
            uintptr_t ovt = 0;
            if (c.owner && Read(c.owner, &ovt) && ReadBytes(c.owner + 0x20, opos, sizeof(opos)))
                Addf(lines, " (vtable GRB.exe+%llX, at %.1f %.1f %.1f)", static_cast<unsigned long long>(ovt - Base()), opos[0], opos[1], opos[2]);
            else if (c.owner)
                lines += " (not readable)";
            Kind& kd = kinds[c.desc];
            ++kd.count;
            kd.nearest = std::min(kd.nearest, c.dist);
            kd.kind = c.kind;
        }
        lines += "\n";
        // DEEP, for the first kDeepLive candidates and the nav target only (review N1: up to ~500 guarded reads each, on the game
        // thread under stereo's lock): raw desc+0x00..+0x40, M+0x180..+0x1D3 and +0x258..+0x25F; strings in the desc (two
        // levels) and its style pointers desc+0x80..+0xA8 (one level), at most 6.
        if (!isNav && (w != kWhyOk || deep >= kDeepLive))
        {
            deepSkipped += w == kWhyOk ? 1 : 0;
            continue;
        }
        if (!isNav)
            ++deep;
        if (M < 0x10000)
            continue;
        uint64_t dq[8] = {};
        if (desc >= 0x10000 && ReadBytes(desc, dq, sizeof(dq)))
        {
            lines += "    desc+0x00:";
            for (uint64_t q : dq)
                Addf(lines, " %llX", static_cast<unsigned long long>(q));
            lines += "\n";
        }
        uint8_t mb[0x54] = {}, mf[8] = {};
        if (ReadBytes(M + 0x180, mb, sizeof(mb)) && ReadBytes(M + 0x258, mf, sizeof(mf)))
        {
            lines += "    M+0x180:";
            for (int b = 0; b < static_cast<int>(sizeof(mb)); ++b)
                Addf(lines, "%s%02X", (b % 4) ? "" : " ", mb[b]);
            lines += " | M+0x258:";
            for (uint8_t b : mf)
                Addf(lines, " %02X", b);
            lines += "\n";
        }
        if (desc < 0x10000)
            continue;
        int strings = 0;
        char sbuf[80];
        auto scan = [&](const char* where, uintptr_t base, size_t size, bool deeper) {
            for (size_t off = 0; off < size && strings < 6; off += 8)
            {
                uintptr_t q = 0;
                if (!Read(base + off, &q))
                    break;
                if (ReadStr(q, sbuf, sizeof(sbuf)))
                {
                    Addf(lines, "    string %s+0x%zX: \"%s\"\n", where, off, sbuf);
                    ++strings;
                    continue;
                }
                if (!deeper || q < 0x10000)
                    continue;
                for (size_t off2 = 0; off2 < 0x20 && strings < 6; off2 += 8)
                {
                    uintptr_t q2 = 0;
                    if (!Read(q + off2, &q2))
                        break;
                    if (ReadStr(q2, sbuf, sizeof(sbuf)))
                    {
                        Addf(lines, "    string %s+0x%zX -> +0x%zX: \"%s\"\n", where, off, off2, sbuf);
                        ++strings;
                    }
                }
            }
        };
        scan("desc", desc, 0x100, true);
        uintptr_t stylePtrs[6] = {};
        ReadBytes(desc + 0x80, stylePtrs, sizeof(stylePtrs));
        for (int b = 0; b < 6; ++b)
            if (stylePtrs[b] >= 0x10000)
            {
                char where[24];
                snprintf(where, sizeof(where), "style+0x%X", 0x80 + 8 * b);
                scan(where, stylePtrs[b], 0x40, false);
            }
    }
    // The section: the header, the counts, the lines, the summaries.
    std::string t;
    SYSTEMTIME st;
    GetLocalTime(&st);
    Addf(t, "\n=== marker dump %d (%02d:%02d:%02d) -- manager [GRB.exe+5B5D700] %p: count %d of capacity %u (+0xA8 = 0x%08X, flags %u), %d pending, list +0xA0 %p%s; "
            "the last pass %.2f ms over %d frame(s), lock busy %d/s, %d scans thrown away\n",
         dump, st.wHour, st.wMinute, st.wSecond, reinterpret_cast<void*>(mgr), n, cw & 0x3FFFu, cw, (cw >> 14) & 3u, k.pending, reinterpret_cast<void*>(list),
         badChunks ? " (SOME POINTER CHUNKS UNREADABLE)" : "", k.passMs, k.slices, k.busyLastSec, k.discarded);
    Addf(t, "navigation target [mgr+0x108] %p -> M %p (its +0x1EC %d): %s%s\n", reinterpret_cast<void*>(navP), reinterpret_cast<void*>(navM), navIdx,
         k.haveNav ? "passes the checks" : k.navWhy, navM >= 0x10000 && !navListed ? " -- NOT at its index in the list" : "");
    Addf(t, "camera snapshot %.1f %.1f %.1f, forward %.3f %.3f %.3f; HUD heading [GRB.exe+55BAD98] %.1f deg, camera atan2(x, y) %.1f deg; "
            "axis constant [GRB.exe+454DFF0] %.3f %.3f %.3f %.3f; local player %p\n",
         cam[0], cam[1], cam[2], fwd[0], fwd[1], fwd[2], heading * 57.29578f, camDeg, north[0], north[1], north[2], north[3], reinterpret_cast<void*>(player));
    t += "entries per reason:";
    for (int w = 0; w < kWhyCount; ++w)
        Addf(t, "%s %s %d", w ? "," : "", kWhyNames[w], whyCount[w]);
    t += "\npassed each filter:";
    int left = n;
    for (int w = 1; w < kWhyCount; ++w)
    {
        left -= whyCount[w];
        Addf(t, "%s %s %d", w > 1 ? "," : "", kPassNames[w], left);
    }
    t += "\nrecords with a style / an item per widget type (0 world markers, 1 compass, 2 world map):";
    for (int ty = 0; ty < kWidgetTypes; ++ty)
        Addf(t, "%s %d: %d / %d", ty ? "," : "", ty, withStyle[ty], withItem[ty]);
    Addf(t, "\nlisted: the %d entries with a world or compass style (%d candidates)%s", listed, cands, navListed ? ", the NAV one among them" : "");
    if (unlisted)
        Addf(t, " -- %d more with a style NOT listed (over %d)", unlisted, kListMax);
    t += "\ncolumns: #index [NAV] why | M | src +0x259, flags +0x25F, icon +0x114, place +0x1F0 | styles rec+0x08 + t*4 (t 0-4, - = none) | items rec+0x1C + "
         "t*4 | in range +0x181 / +0x195 / +0x1A9 | kind desc+0x1C, desc | pos | ours horizontal / 3D vs the game's +0x1DC / +0x1D8 | ON COMPASS | area radius "
         "+0x1D4 | owner\n";
    t += lines;
    if (deepSkipped)
        Addf(t, "(raw bytes / strings only for the first %d candidates and the nav target: %d more without)\n", kDeepLive, deepSkipped);
    t += "per source kind +0x259 (listed / candidates / on the game's compass, nearest candidate):\n";
    for (const auto& kv : sources)
        Addf(t, "  %d: %d / %d / %d, nearest %.1f m\n", kv.first, kv.second.listed, kv.second.cands, kv.second.onCompass, kv.second.cands ? kv.second.nearest : 0.0f);
    Addf(t, "per descriptor (%zu, candidates):\n", kinds.size());
    for (const auto& kv : kinds)
        Addf(t, "  desc %p kind 0x%X: %d marker(s), nearest %.1f m\n", reinterpret_cast<void*>(kv.first), kv.second.kind, kv.second.count, kv.second.nearest);
    if (k.haveTarget)
        Addf(t, "compass target: #%d kind 0x%X%s (%s)\n", k.target.i, k.target.kind, k.target.nav ? ", the game's route" : "", ModeName(settings::kVrHudCompassTarget));
    AppendFileAsync(ModuleFolder() + "bpvr_markers.txt", std::move(t));
    LogScan("dump scan");
    char navText[112];
    if (k.haveNav)
        snprintf(navText, sizeof(navText), "#%d kind259 %u kind 0x%X at %.0f m", k.nav.i, k.nav.source, k.nav.kind, k.nav.dist);
    else
        snprintf(navText, sizeof(navText), "none (%s)", k.navWhy);
    BPVR_LOG("markers: dump %d written: count %d of capacity %u, %d listed with a world / compass style (%d candidates), %d without a style counted; nav target "
             "%s -> bpvr_markers.txt",
             dump, n, cw & 0x3FFFu, listed + unlisted, cands, whyCount[kWhyNoStyle], navText);
    BPVR_LOG("markers: heading check: hud %.1f deg, camera atan2(x,y) %.1f deg (axis constant %.3f %.3f %.3f)", heading * 57.29578f, camDeg, north[0], north[1],
             north[2]);
    for (size_t i = 0; i < k.cands.size() && i < 3; ++i)
    {
        const Cand& c = k.cands[i];
        BPVR_LOG("markers: distance check #%d: ours %.1f m (horizontal %.1f), game +0x1D8 %.1f m (+0x1DC %.1f)", c.i, c.dist3, c.dist, c.gameDist3, c.gameDistH);
    }
    (void)now;
}

// ==== WRITE HUD OPTION ROWS (Diagnostics) ====
// A numbered dump of the HUD manager's 168 per-element option rows ([GRB.exe+5B5D628]+0xC0, 0x40 bytes each) appended to
// bpvr_hud_options.txt, and the diff against the previous dump logged: turn one of the game's HUD options off between two
// dumps -> its row (for a later "Hide the game's <element>" that flips the game's own option; nothing is written now).
void WriteHudOptions()
{
    static std::vector<uint8_t> prev;
    static int dumps = 0;
    uintptr_t hm = 0, vt = 0, store = 0;
    std::vector<uint8_t> rows(static_cast<size_t>(kHudOptionRowCount) * kHudOptionRowSize);
    if (!Read(Base() + kHudMgrGlobal, &hm) || hm < 0x10000 || !Read(hm, &vt) || vt != Base() + kHudMgrVtable || !ReadBytes(hm + kHudOptionRows, rows.data(), rows.size()))
    {
        BPVR_LOG("hud options: NOT written: the HUD manager [GRB.exe+5B5D628] %p isn't readable (vtable %p, expected GRB.exe+4876A80)", reinterpret_cast<void*>(hm),
                 reinterpret_cast<void*>(vt));
        return;
    }
    Read(hm + 0x88, &store);
    const int dump = ++dumps;
    std::string t;
    SYSTEMTIME st;
    GetLocalTime(&st);
    Addf(t, "\n=== HUD option rows, dump %d (%02d:%02d:%02d): HUD manager %p +0xC0, %d rows x 0x%X bytes; option store [+0x88] %p\n", dump, st.wHour, st.wMinute,
         st.wSecond, reinterpret_cast<void*>(hm), kHudOptionRowCount, kHudOptionRowSize, reinterpret_cast<void*>(store));
    for (int r = 0; r < kHudOptionRowCount; ++r)
    {
        Addf(t, "row %3d (+0x%04X):", r, static_cast<unsigned>(kHudOptionRows + r * kHudOptionRowSize));
        for (int b = 0; b < kHudOptionRowSize; ++b)
            Addf(t, "%s%02X", (b % 8) ? " " : "  ", rows[static_cast<size_t>(r) * kHudOptionRowSize + b]);
        t += "\n";
    }
    if (prev.size() == rows.size())
    {
        int changedRows = 0;
        std::string detail;
        for (int r = 0; r < kHudOptionRowCount; ++r)
        {
            std::string bytes;
            int nb = 0;
            for (int b = 0; b < kHudOptionRowSize; ++b)
            {
                const size_t at = static_cast<size_t>(r) * kHudOptionRowSize + b;
                if (rows[at] != prev[at])
                {
                    if (nb++ < 8)
                        Addf(bytes, " +0x%02X %02X->%02X", b, prev[at], rows[at]);
                }
            }
            if (!nb)
                continue;
            ++changedRows;
            if (nb > 8)
                Addf(bytes, " (+%d more)", nb - 8);
            if (changedRows <= 12)
                Addf(detail, "%srow %d%s", detail.empty() ? "" : "; ", r, bytes.c_str());
        }
        Addf(t, "diff vs dump %d: %d row(s) changed%s%s\n", dump - 1, changedRows, changedRows ? ": " : "", detail.c_str());
        BPVR_LOG("hud options: dump %d vs %d: %d row%s changed%s%s", dump, dump - 1, changedRows, changedRows == 1 ? "" : "s", changedRows ? ": " : "",
                 detail.c_str());
    }
    else
        BPVR_LOG("hud options: dump %d written (the first: the next press logs what changed)", dump);
    prev = rows;
    AppendFileAsync(ModuleFolder() + "bpvr_hud_options.txt", std::move(t));
}

} // namespace

// ==== THE API ====
void NoteGun(uintptr_t item, uintptr_t comp)
{
    // No gun this frame (FindGun failed: a vault / climb moves it off the hand for a few frames -- game.cpp GUN DROPOUT GRACE):
    // the last one just ages out (150 ms; 1 s while a magazine is out, as ManualReloadFrame waits for the gun).
    if (!item || !comp)
        return;
    g_gunItem.store(item, std::memory_order_relaxed);
    g_gunComp.store(comp, std::memory_order_relaxed);
    g_gunTick.store(GetTickCount64(), std::memory_order_relaxed);
}

void NoteMagazine(bool valid, int mode, const float rel7[7], const float magML7[7])
{
    std::lock_guard<std::mutex> lock(g_magMutex);
    g_mag.valid = valid && mode != 0;
    g_mag.mode = g_mag.valid ? mode : 0;
    if (g_mag.valid)
    {
        memcpy(g_mag.rel, rel7, sizeof(g_mag.rel));
        memcpy(g_mag.ml, magML7, sizeof(g_mag.ml));
    }
    else
        g_mag.worldValid = false;
    g_mag.tick = GetTickCount64();
}

void MagazineWorld(const float frameRot[4])
{
    const unsigned long long now = GetTickCount64();
    float ml[7];
    bool valid = false;
    {
        std::lock_guard<std::mutex> lock(g_magMutex);
        valid = g_mag.valid && g_mag.tick && Age(now, g_mag.tick) <= kFreshMs;
        memcpy(ml, g_mag.ml, sizeof(ml));
    }
    // Only for "Count follows: World" (Controller needs no world pose).
    const bool want = valid && settings::kVrHud && settings::kVrHudAmmo == 1 && settings::kVrHudAmmoAttach == 1;
    bool ok = false;
    float op[3] = {}, oq[4] = {0, 0, 0, 1};
    if (want)
    {
        // BodySlotsFrame's conversion: the character frame turned by the frame's rotation is world axes relative to the player;
        // WorldToTrackingRel places it against the player read with this frame's head point (its own lock, outside ours).
        float r[3], q[4];
        QRot(frameRot, ml, r);
        QMul(frameRot, ml + 3, q);
        QNorm(q);
        const double rel[3] = {r[0], r[1], r[2]};
        float tp[3], tq[4];
        ok = stereo::WorldToTrackingRel(rel, q, tp, tq);
        if (ok)
            vrhud::RigToOpenVr(tp, tq, op, oq);
    }
    std::lock_guard<std::mutex> lock(g_magMutex);
    g_mag.worldValid = ok;
    if (ok)
    {
        memcpy(g_mag.trk, op, sizeof(op));
        memcpy(g_mag.trkRot, oq, sizeof(oq));
        g_mag.worldTick = now;
    }
}

void Frame(bool stereo, bool inGame)
{
    const unsigned long long now = GetTickCount64();
    ++g_frame;
    vrhud::Snapshot s{};
    s.tick = now;
    s.stereo = stereo;
    s.inGame = inGame;
    // The panels can show only in stereo, in game, first person, VR HUD on (vrhud.cpp checks the same); the reads run only for
    // what can show (or a watch / a dump / the report).
    const bool live = settings::kVrHud && settings::FirstPersonFeatures() && stereo && inGame;
    const bool report = g_reportWanted.exchange(false);
    if (report)
        BPVR_LOG("hudsrc report: frame %llu: stereo %d, in game %d, first person %d, VR HUD %s; prompts %s, ammo %s (manual reload %s), compass %s", g_frame,
                 stereo ? 1 : 0, inGame ? 1 : 0, settings::FirstPersonFeatures() ? 1 : 0, settings::kVrHud ? "on" : "off", settings::kVrHudPrompts ? "on" : "off",
                 settings::kVrHudAmmo == 1 ? "on" : "off", settings::kManualReload ? "on" : "off", settings::kVrHudCompass ? "on" : "off");
    PromptFrame(s, now, live && settings::kVrHudPrompts, report);
    AmmoFrame(s, now, live && settings::kVrHudAmmo == 1 && settings::kManualReload, report);
    const int step = settings::ConsumeCompassStep();
    const bool listButton = settings::ConsumeMarkerListButton();
    CompassFrame(s, now, live && settings::kVrHudCompass, step, listButton, report);
    if (settings::ConsumeHudOptionsButton())
        WriteHudOptions();
    vrhud::Publish(s);
}

void GameCalls()
{
    // (the session kill switch; never from the Present path -- a defence: stereo.cpp calls this only from the game's frame
    // callback, which never runs inside hooks.cpp's Present span)
    if (g_callsOff.load(std::memory_order_relaxed) || game::InPresent())
        return;
    const uintptr_t item = g_reqItem.exchange(0, std::memory_order_acquire);
    if (!item)
        return; // (idle: one atomic exchange)
    const uintptr_t comp = g_reqComp.load(std::memory_order_relaxed);
    const int what = g_reqWhat.exchange(0, std::memory_order_relaxed);
    // Still the gun NoteGun names (this frame, or the 1 s grace a magazine out gets): a request Frame made for a gun that has
    // since gone is dropped (the next request comes with the next trigger).
    const unsigned long long now = GetTickCount64();
    const unsigned long long gunTick = g_gunTick.load(std::memory_order_relaxed);
    if (item != g_gunItem.load(std::memory_order_relaxed) || !gunTick || Age(now, gunTick) > 1000)
    {
        static int logs = 0;
        if (logs++ < 20)
            BPVR_LOG("ammo: game calls for item %p dropped: no longer the gun in the hand", reinterpret_cast<void*>(item));
        return;
    }
    CapacityAndData(item, comp, what);
}

void RequestReport() { g_reportWanted.store(true); }

} // namespace bpvr::hudsrc
