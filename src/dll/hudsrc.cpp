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
#include "phonewatch.h"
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
using game::HostAddr;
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
// A row's fields (2026-12-16 evening, hudoptions.md + verify.md: the constructor loop GRB.exe+25108BD and the game's own setters /
// getters; row R = mgr + 0xC0 + R * 0x40, the row index = the game's HUD element id 0..0xA7):
constexpr size_t kHudRowVisible = 0x00;     // u8 shown now (setter GRB.exe+25DC810, IsRowVisible GRB.exe+258E930)
constexpr size_t kHudRowDynamic = 0x01;     // u8 dynamic now (setter GRB.exe+25DC920, getter GRB.exe+258EA50); +0x02..03 padding
constexpr size_t kHudRowEnumA = 0x04;       // u32 enum hash, 4 values (index <-> hash GRB.exe+2B3D730 / +2B3D760)
constexpr size_t kHudRowEnumB = 0x08;       // u32 enum hash, 4 values (GRB.exe+2B3D970 / +2B3D9A0)
constexpr size_t kHudRowExtra = 0x0C;       // u32 'extra' (setter GRB.exe+25DCA20; rows 141-143's own option)
constexpr size_t kHudRowPresetWords = 0x10; // u16[5] per preset L 0..4: low byte shown, high byte dynamic (ApplyPreset GRB.exe+25DCB30)
constexpr size_t kHudRowPresetEnumB = 0x1C; // u32[4] per second-preset k enum B (k 3 = its custom slot); +0x1A..1B padding
constexpr size_t kHudRowPresetExtra = 0x2C; // u32[5] per preset 'extra'
constexpr uintptr_t kHudMgrPreset = 0x38;   // u32 the current preset L: 0 = Full, 4 = Custom (the per-element options' slot); 1-3 unnamed
constexpr uintptr_t kHudMgrPreset2 = 0x40;  // u32 the second (enum B) preset
constexpr uintptr_t kCamSnapshot = 0x5B5D8A0;     // the gameplay camera snapshot: position float4, right, forward (+0x20), up
// THE GAME'S SHOWN DISTANCE (2026-12-25, measured live): the game's own numbers are 1.5x its world units. The user's binoculars read
// 120 m / 120 m / 150 m where the camera / player positions and the game's own stored marker distance M+0x1DC all gave 80.0 / 80 /
// 100 (`compass distance check`, camera == player to 0.1); a kill stat of 403 m at a compass 260. What the watch and the wrist pages
// show is scaled to match; the mod's sorting and logs keep the world units.
constexpr float kShownDistanceScale = 1.5f;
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

// (review 2026-12-16 #3) [a, a + n) committed and plainly readable -- no PAGE_GUARD, no PAGE_NOACCESS -- checked before following a
// pointer that may be junk: the SEH-guarded reads catch a guard-page fault, but that fault clears the guard of another thread's
// stack, which then crashes when it grows (game.cpp PageCache's reason).
bool PagesReadable(uintptr_t a, size_t n)
{
    const uintptr_t end = a + n;
    for (uintptr_t p = a; p < end;)
    {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(reinterpret_cast<const void*>(p), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            return false;
        p = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

// A printable ASCII or UTF-16 string (>= 4 characters) at p (game.cpp ReadUiString's rule), for the marker list.
bool ReadStr(uintptr_t p, char* out, size_t n)
{
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || n < 8 || !PagesReadable(p, 16))
        return false;
    unsigned char b[64] = {};
    size_t got = PagesReadable(p, sizeof(b)) ? sizeof(b) : 16; // (16 checked above; 64 only if its pages are too)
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
// (2026-12-16 evening) the user wrote both dumps "for a vehicle 3 times and to climb 3 times, focus was already appearing": they
// showed the climb is 0xD and the vehicle 0x11, both from property 0x41 with the game's own 'CLIMB' / 'DRIVE', that the pad code
// numbering was wrong (and its MISMATCH verdict then hid every prompt without a table row), and that no loc text was read.
// THE BUTTON per action: the game's own binding (PadForAction: the pushed layers top-down as GetBinding GRB.exe+12458A0 walks
// them, device 0 = the pad) -> pad code -> XInput bit, ALWAYS (2026-12-16 evening: the numbering is verified, and a mismatch
// verdict no longer hides anything -- CheckMapping only logs); no binding: the table's button, else an input-tag sibling's binding,
// else not shown (logged). THE VERB: the entry's override (+0x20: the game's 'DRIVE', 'CLIMB'), else 0x11's Enter / Exit by the
// vehicle phase, else the game's text for the descriptor's loc id (R+0x2C) -- the loc tables' plain sorted arrays or their
// compressed bank (GRB.exe+12842F0's lookup and GRB.exe+1299160's decoder, ported read only: the game's loc function is never
// called, it allocates game strings) -- else the table's verb, the verb table (kVerbs), the input tag's name, "Use".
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
    // (2026-12-16 evening, the session's input bindings: 0x102 = RELEASE on X, 0x104 = tag "Throw" on RS in context 0 -- the
    // rows had both as X "Use"; the binding walk wins anyway, these are the fallback)
    {0x102, 0x4000, "X", "Release", false},  // while carrying
    {0x104, 0x0080, "RS", "Throw", false},   // while carrying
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
// THE VERB TABLE (2026-12-16 evening; prompts.md 5): "LocText returned '' for every one of the 57 hint descriptors" in the 19:29
// session, so every prompt without an override read "Use" (the driver legend's 0x1F / 0x2A / 0x27 / 0x13, reload, swim ...).
// Verbs only -- kept apart from kPromptIds so the candidate and baseline rules (table rows are always candidates, never
// baselined) don't change. After the game's text and the table's verb; before the input tag's name.
struct VerbDef
{
    uint16_t id;
    const char* verb;
};
const VerbDef kVerbs[] = {
    {0x0D, "Climb"},       {0x0E, "Camouflage"},    {0x12, "Exit"},        {0x13, "Switch seat"}, {0x18, "Sync shot"},
    {0x1F, "Look behind"}, {0x26, "Brake"},         {0x27, "Handbrake"},   {0x2A, "Lights"},      {0x2F, "Lights"},
    {0x33, "Order assault"}, {0x52, "Cancel"},      {0x5E, "Cook"},        {0x5F, "Reload"},      {0x105, "Talk"},
    {0x106, "Leave"},      {0x108, "Interrogate"},  {0x109, "Interrogate"}, {0x10A, "Takedown"},  {0x10D, "Parachute"},
    {0x120, "Dive"},       {0x124, "Stop"},         {0x161, "Call for help"}, {0x183, "Slide down"}, {0x1AA, "Refill water"},
    {0x256, "Deploy seat"},
};
const char* TableVerb(uint32_t id)
{
    for (const VerbDef& v : kVerbs)
        if (v.id == id)
            return v.verb;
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
    if (!Read(HostAddr(kInputMgrGlobal), &mgr) || mgr < 0x10000)
        *why = "no input manager";
    else if (!Read(mgr, &vt) || vt != HostAddr(kInputMgrVtable))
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

// UTF-16 into ANSI for GDI's DrawTextA (up to len characters or a 0): ASCII and Latin-1 kept (CP-1252), curly quotes
// straightened, control characters as spaces, anything else '?'. False = mostly not Latin (the caller's fallback then).
// (2026-12-16 evening: ReadWide's loop on its own -- the loc bank decoder BankText hands its characters here too.)
bool WideToAnsi(const wchar_t* w, size_t len, char* out, size_t n)
{
    size_t k = 0;
    int bad = 0;
    for (size_t i = 0; i < len && w[i] && k + 1 < n; ++i)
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

// A game string (its string objects hold a bare wchar_t*; null or L"" = empty) into ANSI (WideToAnsi). Read up to the page's
// end first (a string near the end of a page), then the rest. False = not readable, or mostly not Latin.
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
    return WideToAnsi(w, got, out, n);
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
// id, count [S+0x20] & 0x0FFFFFFF (binary search, one read a step). [S+0x20] == 0, or not there = the compressed bank S+0x28
// (decoder GRB.exe+1299160, ported read only below as BankText, 2026-12-16 evening); not there either = the next S. The
// manager's lock (+0xA0) isn't taken: the tables change only with the language. Cached per loc id.
struct LocEntry
{
    int status = 0; // 1 found, 0 not in the plain arrays or the bank, 2 excluded by the filter
    bool bank = false; // (found) decoded from the compressed bank
    std::string text;
};
struct LocState
{
    std::map<uint32_t, LocEntry> cache;
    int found = 0, foundBank = 0, missing = 0, excluded = 0; // (found = the plain arrays)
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

// ---- THE COMPRESSED BANK (GRB.exe+1299160 ported, read only; 2026-12-16 evening) ----
// prompts.md 5: in the 19:29 session "LocText returned '' for every one of the 57 hint descriptors" -- the game's lookup goes
// straight to S's bank when [S+0x20] == 0 and falls through to it on a plain miss, and the first port never read it. The bank:
// data = [S+0x28], int [S+0x30] (0 = none; taken as its byte size when it covers the header), every value BIG-ENDIAN: u16 thr at
// 0, u16 n at 2; the dictionary nodes k = 0..n-1 {u16 a, u16 b} at 4 + 4k; the block count u16 at 4n + 4; 12-byte blocks {u32
// firstId, u32 textOff, u32 idxOff} at 4n + 6. The id's block = the last with firstId <= id (the game's signed test), rel = id -
// firstId < 0x10000. Its index at idxOff: {u16 count, u16 end0, then pairs {u16 rel_i, u16 end_i}}: rel 0 = the text bytes [0,
// end0); else the game's binary search for rel_i == rel = [u16 #2i+1, u16 #2i+3). The text at textOff; a byte b < thr is code b,
// b == 0xFF: (b2 << 8) | b3, else (b << 8) - thr * 0xFF + b2 (u16); then + 1. A code expands through the dictionary: node {a, b},
// b != 0: push a, follow b; b == 0: emit the character a, then pop the next code (none left: the next byte code). BOUNDS: code < n
// (node n would be the block count), a stack of 1024, 128 characters out (more: cut), 512 text bytes. All reads -- the pages
// checked first, the pointers may be junk -- no game call, nothing written (anti-tamper safe); the dictionary and the block
// table cached per (S, data, size).
struct LocBank
{
    uintptr_t S = 0, data = 0;
    int size = 0;
    bool ok = false, sized = false; // sized: offsets also kept inside [S+0x30]
    const char* why = "not read";
    uint16_t thr = 0, n = 0;
    std::vector<uint16_t> node;  // 2 per node: a, b (host order)
    std::vector<uint32_t> block; // 3 per block: firstId, textOff, idxOff (host order)
};
std::vector<LocBank> g_banks;
int g_bankLogs = 0; // (the first decoded strings, the load / failure lines: capped)

uint16_t Be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t Be32(const uint8_t* p) { return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | uint32_t{p[3]}; }

// The bank's bytes [off, off + len): inside its size when that covers the header, the pages checked, one SEH-guarded read.
bool BankRead(const LocBank& k, uint64_t off, size_t len, void* out)
{
    if (!len || (k.sized && off + len > static_cast<uint64_t>(k.size)) || off > 0x7FFFFFFFull)
        return false;
    const uintptr_t a = k.data + static_cast<uintptr_t>(off);
    return PagesReadable(a, len) && ReadBytes(a, out, len);
}

const LocBank& BankFor(uintptr_t S, uintptr_t data, int size)
{
    for (const LocBank& k : g_banks)
        if (k.S == S && k.data == data && k.size == size)
            return k;
    // (2026-12-16 review) One entry per S (a language change or reload replaces only that S's entry), up to 128 = the walk's
    // 64 tables x 2, oldest out one at a time. A 16-entry cap cleared all at once could thrash on every walk past bank 16.
    g_banks.erase(std::remove_if(g_banks.begin(), g_banks.end(), [&](const LocBank& b) { return b.S == S; }), g_banks.end());
    if (g_banks.size() >= 128)
        g_banks.erase(g_banks.begin());
    g_banks.emplace_back();
    LocBank& k = g_banks.back();
    k.S = S;
    k.data = data;
    k.size = size;
    auto fail = [&](const char* w) -> const LocBank& {
        k.why = w;
        if (g_bankLogs++ < 40)
            BPVR_LOG("prompts: loc bank of S %p (data %p, [S+0x30] %d): %s -- its texts aren't read", reinterpret_cast<void*>(S), reinterpret_cast<void*>(data), size, w);
        return k;
    };
    uint8_t h[4] = {};
    if (!BankRead(k, 0, 4, h))
        return fail("its header isn't readable");
    k.thr = Be16(h);
    k.n = Be16(h + 2);
    if (!k.n)
        return fail("its dictionary is empty (n = 0)");
    std::vector<uint8_t> raw(4u * k.n + 2);
    if (!BankRead(k, 4, raw.size(), raw.data()))
        return fail("its dictionary isn't readable");
    const uint16_t blocks = Be16(raw.data() + 4u * k.n);
    if (!blocks)
        return fail("it has no blocks");
    const uint64_t tableEnd = 4ull * k.n + 6 + 12ull * blocks;
    k.sized = size > 0 && static_cast<uint64_t>(size) >= tableEnd;
    std::vector<uint8_t> braw(12u * blocks);
    if (!BankRead(k, 4ull * k.n + 6, braw.size(), braw.data()))
        return fail("its block table isn't readable");
    k.node.resize(2u * k.n);
    for (uint32_t i = 0; i < 2u * k.n; ++i)
        k.node[i] = Be16(raw.data() + 2u * i);
    k.block.resize(3u * blocks);
    for (uint32_t i = 0; i < 3u * blocks; ++i)
        k.block[i] = Be32(braw.data() + 4u * i);
    k.ok = true;
    k.why = "ok";
    if (g_bankLogs++ < 40)
        BPVR_LOG("prompts: loc bank of S %p: %u dictionary nodes, %u blocks (ids from %u), thr %u, data %p, [S+0x30] %d%s", reinterpret_cast<void*>(S),
                 static_cast<unsigned>(k.n), static_cast<unsigned>(blocks), k.block[0], static_cast<unsigned>(k.thr), reinterpret_cast<void*>(data), size,
                 k.sized ? " bytes (covers its tables)" : " -- doesn't cover its tables: not taken as its size, page checks only");
    return k;
}

// The bank text of loc id `id` in S: 1 = decoded (*text cleaned; *latin false = mostly not Latin), 0 = not in this bank (or S has
// none), -1 = the bank isn't usable / readable.
int BankText(uintptr_t S, int id, std::string* text, bool* latin, const char** why)
{
    *latin = true;
    uintptr_t data = 0;
    int size = 0;
    if (!Read(S + 0x28, &data) || !Read(S + 0x30, &size))
    {
        *why = "S+0x28 isn't readable";
        return -1;
    }
    if (!size) // (the game's own test: no bank)
    {
        *why = "S has no bank ([S+0x30] = 0)";
        return 0;
    }
    if (data < 0x10000 || data > 0x7FFFFFFFFFFFull)
    {
        *why = "the bank's pointer isn't one";
        return -1;
    }
    const LocBank& k = BankFor(S, data, size);
    if (!k.ok)
    {
        *why = k.why;
        return -1;
    }
    // THE BLOCK: the last whose first id <= id (the game breaks at (int)(id - firstId) < 0).
    const uint32_t uid = static_cast<uint32_t>(id);
    uint32_t first = 0, textOff = 0, idxOff = 0;
    bool any = false;
    for (size_t b = 0; b + 2 < k.block.size(); b += 3)
    {
        if (static_cast<int32_t>(uid - k.block[b]) < 0)
            break;
        first = k.block[b];
        textOff = k.block[b + 1];
        idxOff = k.block[b + 2];
        any = true;
    }
    if (!any || uid - first >= 0x10000u)
    {
        *why = "not in the bank's blocks";
        return 0;
    }
    const uint16_t rel = static_cast<uint16_t>(uid - first);
    // THE INDEX: the string's byte range in the block's text.
    uint8_t ih[4] = {};
    if (!BankRead(k, idxOff, 4, ih))
    {
        *why = "the bank's index isn't readable";
        return -1;
    }
    const uint16_t count = Be16(ih);
    uint32_t start = 0, end = 0;
    if (!rel)
        end = Be16(ih + 2);
    else
    {
        const uint64_t ixLen = 4ull * count + 4;
        if ((k.sized && idxOff + ixLen > static_cast<uint64_t>(k.size)) || !PagesReadable(k.data + idxOff, static_cast<size_t>(ixLen)))
        {
            *why = "the bank's index isn't readable";
            return -1;
        }
        auto u16At = [&](uint64_t byteOff, uint16_t* v) {
            uint8_t b[2] = {};
            if (!ReadBytes(k.data + idxOff + static_cast<uintptr_t>(byteOff), b, 2))
                return false;
            *v = Be16(b);
            return true;
        };
        uint32_t lo = 0, hi = count; // (the game's search: rel_i at u16 #2i+2)
        while (hi - lo > 1)
        {
            const uint32_t mid = (lo + hi) >> 1;
            uint16_t v = 0;
            if (!u16At(4ull * mid + 4, &v))
            {
                *why = "the bank's index isn't readable";
                return -1;
            }
            if (v <= rel)
                lo = mid;
            else
                hi = mid;
        }
        uint16_t s = 0, r = 0, e = 0;
        if (lo >= count)
        {
            *why = "not in the block's index";
            return 0;
        }
        if (!u16At(4ull * lo + 2, &s) || !u16At(4ull * lo + 4, &r) || !u16At(4ull * lo + 6, &e))
        {
            *why = "the bank's index isn't readable";
            return -1;
        }
        if (r != rel)
        {
            *why = "not in the block's index";
            return 0;
        }
        start = s;
        end = e;
    }
    text->clear();
    if (end <= start) // (the game: an empty string, found)
    {
        *why = "ok (bank, empty)";
        return 1;
    }
    // THE BYTE CODES (two bytes past the end read too, as the game does when a code straddles it; zeros if they aren't there)
    const uint32_t len = std::min<uint32_t>(end - start, 512);
    uint8_t buf[512 + 2] = {};
    if (!BankRead(k, static_cast<uint64_t>(textOff) + start, len, buf))
    {
        *why = "the bank's text isn't readable";
        return -1;
    }
    BankRead(k, static_cast<uint64_t>(textOff) + start + len, 2, buf + len);
    wchar_t w[128] = {};
    size_t nw = 0;
    uint16_t stack[1024];
    int sp = 0, steps = 0;
    bool cut = false;
    for (uint32_t p = 0; p < len && !cut;)
    {
        const uint8_t b = buf[p];
        uint16_t code = b;
        uint32_t next = p + 1;
        if (b >= k.thr)
        {
            const uint8_t b2 = buf[p + 1];
            next = p + 2;
            if (b == 0xFF)
            {
                code = static_cast<uint16_t>(b2 * 0x100 + buf[p + 2]);
                next = p + 3;
            }
            else
                code = static_cast<uint16_t>(b * 0x100 - k.thr * 0xFF + b2);
        }
        code = static_cast<uint16_t>(code + 1);
        for (;;)
        {
            uint16_t a = 0;
            for (;;) // (follow b, pushing a, to a leaf)
            {
                if (code >= k.n || ++steps > 128 * 1024)
                {
                    *why = code >= k.n ? "a code past the dictionary (code >= n)" : "the expansion doesn't end";
                    return -1;
                }
                a = k.node[2u * code];
                const uint16_t nx = k.node[2u * code + 1];
                if (!nx)
                    break;
                if (sp >= 1024)
                {
                    *why = "the expansion stack overflowed (1024)";
                    return -1;
                }
                stack[sp++] = a;
                code = nx;
            }
            if (nw + 1 >= sizeof(w) / sizeof(w[0]))
            {
                cut = true;
                break;
            }
            w[nw++] = static_cast<wchar_t>(a);
            if (!sp)
                break;
            code = stack[--sp];
        }
        p = next;
    }
    char out[128];
    *latin = WideToAnsi(w, nw, out, sizeof(out));
    CleanText(out);
    *text = out;
    *why = "ok (bank)";
    // (2026-12-16 review) Its own counter: the load / failure lines no longer use up the decoder check's budget.
    {
        static int decoded = 0;
        if (decoded++ < 12)
        {
            BPVR_LOG("prompts: loc bank: id %d -> '%s' (%u bytes, %zu characters%s%s; S %p) -- the first decoded texts, to check the language and the decoder", id,
                     out, len, nw, cut ? ", CUT at 128" : "", *latin ? "" : ", mostly NOT Latin: not used", reinterpret_cast<void*>(S));
        }
    }
    return 1;
}

// 1 = found (*text, cleaned; *bank: from the compressed bank), 0 = no text (*excluded: the filter has it), -1 = the manager isn't
// readable now (not cached).
int LocLookup(uint32_t id, std::string* text, bool* excluded, bool* bank, const char** why)
{
    *excluded = false;
    *bank = false;
    uintptr_t mgr = 0, tables = 0;
    uint16_t nt = 0;
    int busy = 0;
    if (!Read(HostAddr(kLocMgr), &mgr) || mgr < 0x10000 || !Read(mgr + 0xD0, &busy) || !Read(mgr + 0x28, &tables) || !Read(mgr + 0x32, &nt) || nt > 64 ||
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
    const char* lastBank = "not in the tables' plain arrays, and no bank read"; // (the last bank's answer: the log's "why")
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
            // THE PLAIN ARRAY (the game: [S+0x20] != 0), then -- not there, or none -- THE BANK (2026-12-16 evening)
            const uint32_t cm = c & 0x0FFFFFFFu;
            if (c && cm && cm <= 0x1000000u && arr >= 0x10000 && FindSorted(arr, cm, 16, 8, key, &at))
            {
                char buf[96];
                if (!Read(arr + 16 * static_cast<uintptr_t>(at), &p) || !ReadWide(p, buf, sizeof(buf)))
                    continue; // (found, but not readable / not Latin: the next S, as before)
                CleanText(buf);
                *text = buf;
                *why = "ok";
                return 1;
            }
            bool latin = true;
            const char* bw = "";
            const int r = BankText(S, key, text, &latin, &bw);
            if (r > 0 && latin)
            {
                *bank = true;
                *why = bw;
                return 1;
            }
            lastBank = r > 0 ? "decoded from a bank, but not Latin text" : bw;
        }
    }
    text->clear();
    *why = lastBank;
    return 0;
}

// The game's text for loc id `id` ("" = none; cached -- a manager not readable yet isn't). *bank: it came from the compressed bank.
const std::string& LocText(uint32_t id, bool* bank = nullptr)
{
    static const std::string none;
    if (bank)
        *bank = false;
    if (!id)
        return none;
    const auto it = g_loc.cache.find(id);
    if (it != g_loc.cache.end())
    {
        if (bank)
            *bank = it->second.bank;
        return it->second.text;
    }
    std::string text;
    bool excluded = false, fromBank = false;
    const char* why = "";
    const int r = LocLookup(id, &text, &excluded, &fromBank, &why);
    g_loc.why = why;
    if (r < 0)
        return none;
    if (g_loc.cache.size() >= 4096)
        g_loc.cache.clear();
    LocEntry& e = g_loc.cache[id];
    e.status = r > 0 ? 1 : excluded ? 2 : 0;
    e.bank = r > 0 && fromBank;
    e.text = std::move(text);
    if (r > 0 && fromBank)
        ++g_loc.foundBank;
    else if (r > 0)
        ++g_loc.found;
    else if (excluded)
        ++g_loc.excluded;
    else
        ++g_loc.missing;
    if (bank)
        *bank = e.bank;
    return e.text;
}

// The loc diagnostics (Write prompt sources; 2026-12-16 evening, prompts.md OPEN: "Did LocLookup fail at -1 ... or at 0 ...?"):
// the counters, then each table's sub-tables S with their plain count [S+0x20] and bank (data [S+0x28], size [S+0x30]).
void DescribeLoc(std::string& t)
{
    Addf(t, "game text (GRB.exe+12842F0's lookup, read only): %d found in the plain arrays, %d decoded from the compressed bank, %d missing, %d excluded by "
            "the filter (last: %s); %zu loc ids cached, %zu banks cached\n",
         g_loc.found, g_loc.foundBank, g_loc.missing, g_loc.excluded, g_loc.why, g_loc.cache.size(), g_banks.size());
    uintptr_t mgr = 0, tables = 0;
    uint16_t nt = 0;
    int busy = 0;
    if (!Read(HostAddr(kLocMgr), &mgr) || mgr < 0x10000 || !Read(mgr + 0x28, &tables) || !Read(mgr + 0x32, &nt))
    {
        t += "  loc manager [GRB.exe+5A673A0]: not readable\n";
        return;
    }
    Read(mgr + 0xD0, &busy);
    Addf(t, "  loc manager %p: busy +0xD0 = %d, %u tables at %p\n", reinterpret_cast<void*>(mgr), busy, static_cast<unsigned>(nt), reinterpret_cast<void*>(tables));
    uintptr_t tl[64] = {};
    if (!nt || nt > 64 || tables < 0x10000 || !ReadBytes(tables, tl, sizeof(uintptr_t) * nt))
        return;
    for (int i = 0; i < nt; ++i)
    {
        const uintptr_t T = ResolveP(tl[i]);
        uintptr_t up = 0;
        uint32_t uc = 0;
        const uintptr_t U = T && Read(T + 0x40, &up) ? ResolveP(up) : 0;
        if (U)
            Read(U + 0x18, &uc);
        Addf(t, "  table %d: T %p, filter U %p (%u ids)", i, reinterpret_cast<void*>(T), reinterpret_cast<void*>(U), uc & 0x3FFFFFFFu);
        for (uintptr_t off : {uintptr_t{0x28}, uintptr_t{0x30}})
        {
            uintptr_t sp = 0, data = 0;
            uint32_t c = 0;
            int size = 0;
            const uintptr_t S = T && Read(T + off, &sp) ? ResolveP(sp) : 0;
            if (S)
            {
                Read(S + 0x20, &c);
                Read(S + 0x28, &data);
                Read(S + 0x30, &size);
            }
            Addf(t, " | S+0x%X %p: plain %u ([S+0x20] %08X), bank %p [S+0x30] %d", static_cast<unsigned>(off), reinterpret_cast<void*>(S), c & 0x0FFFFFFFu, c,
                 reinterpret_cast<void*>(data), size);
            for (const LocBank& k : g_banks)
                if (k.S == S && k.data == data && k.size == size)
                    Addf(t, " (%s: %u nodes, %zu blocks, thr %u%s)", k.why, static_cast<unsigned>(k.n), k.block.size() / 3, static_cast<unsigned>(k.thr),
                         k.ok && !k.sized ? ", size not taken" : "");
        }
        t += "\n";
    }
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
    if (!Read(HostAddr(kHintTable), &T) || T < 0x10000 || !Read(T + 0x18, &recs) || !Read(T + 0x22, &n) || (n && recs < 0x10000))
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
// ShoulderRight1 / 2, StickLeft / Right) -- VERIFIED 2026-12-16 evening on the 19:29 session's bpvr_input_bindings.txt (the first
// guess, A B X Y / LB LT RB RT, made CheckMapping log "MISMATCH: action 0x100 is bound to pad code 1 (B) ... the logs saw X" and
// hid every non-table prompt): Button1..4 = A X Y B (clockwise from the bottom), ShoulderLeft1 / 2 = LT / LB, ShoulderRight1 / 2 =
// RT / RB. So 0 A (VAULTPARA 0x0D, SKYDIVE 0x10C), 1 X (RELOAD 0x5F, INTERACT 0x100 / 0x16F / 0x11), 2 Y (FOCUSCAMERA 0x1A9,
// SWAPWEAPON 0x3B), 3 B (CROUCH 0x08, STOPCONVERSATION 0x106), 4 D-pad down, 5 left, 6 up, 7 right, 8 Back, 9 Start, 10 LT (AIM
// 0x02), 11 LB (USESELECTED 0x4D..0x51), 12 RT (FIRE 0x04), 13 RB (SHOLDCAMERA 0x71), 14 LS, 15 RS; SOFTSKILL 0x184 = 11 + 13 =
// LB+RB. The stick directions 0x28..0x2F: no button.
const uint16_t kCodeBit[16] = {0x1000, 0x4000, 0x8000, 0x2000, 0x0002, 0x0004, 0x0001, 0x0008,
                               0x0020, 0x0010, vrinput::kPadBitLT, 0x0100, vrinput::kPadBitRT, 0x0200, 0x0040, 0x0080};
const char* const kCodeName[16] = {"A", "X", "Y", "B", "D-pad down", "D-pad left", "D-pad up", "D-pad right", "Back", "Start", "LT", "LB", "RT", "RB", "LS", "RS"};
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
    // (2026-12-16 evening) the mapping check's verdict, LOGGED ONLY: 0 not checked yet, 1 most known ids match, -1 most don't
    uint32_t mapMatch = 0, mapMiss = 0;
    int mapVerdict = 0;
    uint32_t verifiedBy = 0; // (verdict 1: the first matching id; verdict -1: the first differing one)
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

// ---- THE INPUT TAG NAMES (2026-12-16 evening: the prompt sources dump's reader, shared) ----
// [GRB.exe+5B5D6F8]+0x58 + id * 0xC = {handle list, u16 count +0xA}; each variant T = Resolve, its name a wchar* at T+0x28 (0x11 =
// INTERACT | EXITVEHICLE, 0x18 = PING, 0x1F = LOOKBEHIND ...). The verb's last fallback before "Use" (title case) and the tag
// sibling's key. Up to `most` names into out[] ("" = that variant has none); the variant count, -1 = not readable now.
constexpr uint32_t kTagIds = 0x26D;
int ReadTagNames(uintptr_t db, uint32_t id, std::string* out, int most)
{
    for (int k = 0; k < most; ++k)
        out[k].clear();
    uint8_t rec[12] = {};
    uintptr_t list = 0;
    uint16_t cnt = 0;
    if (!ReadBytes(db + 0x58 + 0xC * static_cast<uintptr_t>(id), rec, sizeof(rec)))
        return -1;
    memcpy(&list, rec, 8);
    memcpy(&cnt, rec + 0xA, 2);
    if (!cnt || cnt > 64 || list < 0x10000)
        return 0;
    if (!PagesReadable(list, 8u * static_cast<size_t>(std::min<int>(cnt, most))))
        return -1;
    for (int k = 0; k < cnt && k < most; ++k)
    {
        uintptr_t p = 0, np = 0;
        char nm[64];
        const uintptr_t Tv = Read(list + 8 * static_cast<uintptr_t>(k), &p) ? ResolveP(p) : 0;
        if (Tv && Read(Tv + 0x28, &np) && np >= 0x10000 && PagesReadable(np, 2) && ReadWide(np, nm, sizeof(nm)) && nm[0])
            out[k] = nm;
    }
    return cnt;
}
struct TagCache
{
    uintptr_t db = 0;
    bool read[kTagIds] = {};
    std::string name[kTagIds];
};
TagCache g_tags;

// The action's first input tag name as the game has it ("" = none; not readable now = not cached). Game thread only.
const std::string& TagName(uint32_t id)
{
    static const std::string none;
    uintptr_t db = 0;
    if (id >= kTagIds || !Read(HostAddr(kActionTagDb), &db) || db < 0x10000)
        return none;
    if (db != g_tags.db)
    {
        for (uint32_t i = 0; i < kTagIds; ++i)
        {
            g_tags.read[i] = false;
            g_tags.name[i].clear();
        }
        g_tags.db = db;
    }
    if (!g_tags.read[id])
    {
        std::string n[1];
        if (ReadTagNames(db, id, n, 1) < 0)
            return none;
        g_tags.name[id] = std::move(n[0]);
        g_tags.read[id] = true;
    }
    return g_tags.name[id];
}

// The tag's name as a verb: title case, '_' as a space ("LOOKBEHIND" -> "Lookbehind", "VEHICLE_FORWARD" -> "Vehicle Forward").
bool TagVerb(uint32_t id, char* out, size_t n)
{
    const std::string& t = TagName(id);
    if (t.empty() || n < 2)
        return false;
    size_t k = 0;
    bool word = true;
    for (char c : t)
    {
        if (k + 1 >= n)
            break;
        if (c == '_' || c == ' ')
        {
            if (k && out[k - 1] != ' ')
                out[k++] = ' ';
            word = true;
            continue;
        }
        if (word && c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 32);
        else if (!word && c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
        out[k++] = c;
        word = false;
    }
    while (k && out[k - 1] == ' ')
        --k;
    out[k] = 0;
    return k > 0;
}

// THE TAG SIBLING (2026-12-16 evening; prompts.md OPEN): 0x18 'SYNC SHOT' is a real 0x41 entry with no pad binding in the pushed
// context 0 -- bound only in input contexts 15 and 30, to A -- and its input tag PING is shared with 0x17, which context 0 binds
// to A. So an id with no pad binding in the pushed contexts takes the binding of the first other id with the same first input
// tag. An INFERENCE (that the game's widget names the button by the tag isn't proven): logged once per id, "tag sibling 0x.."
// in the prompt lines and the dump. Cheap: the tag names are cached (all of them read once, on the first use), the answer per
// binding snapshot.
struct SibCache
{
    uint32_t gen = 0;
    uint16_t sib = 0;
    char how[48] = "";
};
SibCache g_sib[kActionIds];

const PadBind* TagSibling(uint32_t id, const char** how)
{
    if (id >= static_cast<uint32_t>(kActionIds) || !g_bs.ok)
        return nullptr;
    SibCache& c = g_sib[id];
    if (c.gen != g_bs.gen)
    {
        c.gen = g_bs.gen;
        c.sib = 0;
        const std::string tag = TagName(id);
        for (uint32_t o = 0; o < kTagIds && !tag.empty() && !c.sib; ++o)
        {
            if (o == id || TagName(o) != tag)
                continue;
            const PadBind& p = PadForAction(o);
            if (!p.found || !p.bit)
                continue;
            c.sib = static_cast<uint16_t>(o);
            snprintf(c.how, sizeof(c.how), "tag sibling 0x%X (%s)", o, tag.c_str());
            static bool logged[kActionIds] = {};
            static int logs = 0;
            if (!logged[id] && logs < 20)
            {
                logged[id] = true;
                ++logs;
                BPVR_LOG("prompts: 0x%X has no pad binding in the pushed contexts: its input tag %s is shared with 0x%X, bound to %s%s%s (context 0x%X) -- "
                         "shown on that button (an inference: the game's widget may name the button by the tag)",
                         id, tag.c_str(), o, p.modBit ? BitName(p.modBit) : "", p.modBit ? "+" : "", BitName(p.bit), p.ctxId);
            }
        }
    }
    if (!c.sib)
        return nullptr;
    *how = c.how;
    return &PadForAction(c.sib);
}

// THE MAPPING CHECK (2026-12-16 evening: LOG ONLY). The numbering above is verified; this says once whether the game's bindings
// agree with the default layout -- a majority over the known ids the game polls now (asked this frame: the gameplay binding in
// force; on foot 0x02 / 0x04 / 0x08 / 0x3B / 0x5F / 0x10C are polled every frame, so it settles at once), single-code bindings
// only, decided once 3 were seen. It never disables the binding walk: in the 19:29 session the old check's MISMATCH hid every
// non-table prompt for the rest of it, and it would flag a player who rebinds in the game's menu (the walk follows rebinds).
void CheckMapping(bool haveAsked)
{
    BindSnap& b = g_bs;
    if (b.mapVerdict != 0 || !b.ok || !haveAsked)
        return;
    static const struct
    {
        uint16_t id, bit;
    } kKnown[] = {{0x5F, 0x4000},  {0x08, 0x2000},  {0x3B, 0x8000},  {0x10C, 0x1000}, {0x02, vrinput::kPadBitLT}, {0x04, vrinput::kPadBitRT},
                  {0x16F, 0x4000}, {0x100, 0x4000}, {0x11, 0x4000},  {0x103, 0x0080}, {0x1A9, 0x8000},         {0x0D, 0x1000}};
    int match = 0, miss = 0;
    uint32_t mId = 0, xId = 0;
    std::string seen;
    for (const auto& k : kKnown)
    {
        if (!((g_askedNow[k.id >> 5] >> (k.id & 31)) & 1u))
            continue;
        const PadBind& p = PadForAction(k.id);
        if (!p.found || p.nCodes != 1)
            continue;
        if (p.bit == k.bit)
        {
            if (!match++)
                mId = k.id;
            Addf(seen, " 0x%X %s", k.id, CodeName(p.code[0]));
        }
        else
        {
            if (!miss++)
                xId = k.id;
            Addf(seen, " 0x%X %s (default %s, context 0x%X)", k.id, CodeName(p.code[0]), BitName(k.bit), p.ctxId);
        }
    }
    if (match + miss < 3)
        return;
    b.mapVerdict = match > miss ? 1 : -1;
    b.verifiedBy = match > miss ? mId : xId;
    b.mapMatch = static_cast<uint32_t>(match);
    b.mapMiss = static_cast<uint32_t>(miss);
    BPVR_LOG("prompts: button mapping %s: %d of %d known actions bound as the default layout:%s -- logged only: the prompts always take the game's own "
             "bindings",
             match > miss ? "verified" : "differs from the default layout (rebound controls?)", match, match + miss, seen.c_str());
}

// The button for action id: the game's binding (always -- 2026-12-16 evening), else the table's, else an input-tag sibling's
// binding (TagSibling); 0 = none, not shown (logged once per id). how: where it came from (logs, the dump).
uint16_t ButtonFor(uint32_t id, uint16_t* modBit, const char** how)
{
    *modBit = 0;
    const PadBind& b = PadForAction(id);
    if (b.found && b.bit)
    {
        *modBit = b.modBit;
        *how = "binding";
        return b.bit;
    }
    if (const PromptDef* row = TableRow(id))
    {
        *how = "table";
        return row->bit;
    }
    if (g_bs.ok && !b.found)
        if (const PadBind* s = TagSibling(id, how))
        {
            *modBit = s->modBit;
            return s->bit;
        }
    *how = !g_bs.ok ? "no binding snapshot" : !b.found ? "no pad binding" : "its pad code is no button";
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
    if (!Read(HostAddr(kHudMgrGlobal), &hm) || hm < 0x10000)
        *why = "no HUD manager [GRB.exe+5B5D628]";
    else if (!Read(hm, &vt) || vt != HostAddr(kHudMgrVtable))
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
    if (!Read(V, &vt) || vt != HostAddr(kListValueVt))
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
    const char* how = "";     // the button's source (ButtonFor)
    const char* verbHow = ""; // the verb's source (ChooseVerb; 2026-12-16 evening, for the logs and the dump)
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

bool AddOut(PromptMerge& m, uint32_t id, uint16_t bit, uint16_t modBit, const char* verb, const char* verbHow, bool hold, float progress, bool dim, uint8_t source,
            const char* how)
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
    o.verbHow = verbHow;
    return true;
}

// THE VERB (2026-12-16 evening, prompts.md 4 / 5: the game's own override is kept -- it says hold X to 'DRIVE' the 'Trail TX'):
// the entry's override, else vehicleVerb (0x11's Enter / Exit by the vehicle phase: the descriptor's text can't tell them
// apart), else the game's text for the loc id (the plain arrays or the compressed bank), else the table's verb, the verb table
// (kVerbs), the input tag's name, "Use". Returns where it came from.
const char* ChooseVerb(uint32_t id, const char* overrideText, const char* vehicleVerb, uint32_t loc, char* out, size_t n)
{
    if (overrideText && overrideText[0])
    {
        snprintf(out, n, "%s", overrideText);
        return "override";
    }
    if (vehicleVerb && vehicleVerb[0])
    {
        snprintf(out, n, "%s", vehicleVerb);
        return "vehicle phase";
    }
    if (loc)
    {
        bool bank = false;
        const std::string& t = LocText(loc, &bank);
        if (!t.empty())
        {
            snprintf(out, n, "%s", t.c_str());
            return bank ? "game text (bank)" : "game text";
        }
    }
    if (const PromptDef* row = TableRow(id))
    {
        snprintf(out, n, "%s", row->verb);
        return "table";
    }
    if (const char* v = TableVerb(id))
    {
        snprintf(out, n, "%s", v);
        return "verb table";
    }
    if (TagVerb(id, out, n))
        return "input tag";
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
        const char* vehicleVerb = nullptr;
        if (e.d.action == kVehicleAction)
        {
            // (a list the game shows itself: no seat rule -- nothing while boarding / leaving; the game's own override ('DRIVE')
            // when it gives one, else "Enter" on foot, "Exit" seated -- 2026-12-16 evening, prompts.md 4)
            const vehicle::Phase ph = vehicle::CurrentPhase();
            if (ph != vehicle::Phase::None && ph != vehicle::Phase::Seated)
                continue;
            vehicleVerb = ph == vehicle::Phase::None ? "Enter" : "Exit";
        }
        char verb[32];
        const char* verbHow = ChooseVerb(e.d.action, e.verb, vehicleVerb, e.d.loc, verb, sizeof(verb));
        const PromptDef* row = TableRow(e.d.action);
        const bool hold = e.hold || (row && row->hold);
        const float progress = e.hold ? e.progress : -1.0f;
        const bool dim = e.style == kStyleOdd1 || e.style == kStyleOdd2;
        uint16_t mod = 0;
        const char* how = "";
        const uint16_t bit = ButtonFor(e.d.action, &mod, &how);
        AddOut(m, e.d.action, bit, mod, verb, verbHow, hold, progress, dim, source, how);
        // THE SECONDARY ACTION (R+0x30 / +0x28; the widget GRB.exe+34041E0 shows both buttons): a second prompt, same verb.
        if (e.d.HasSecondary())
        {
            uint16_t mod2 = 0;
            const char* how2 = "";
            const uint16_t bit2 = ButtonFor(e.d.secondary, &mod2, &how2);
            if (bit2 && bit2 != bit)
                AddOut(m, e.d.secondary, bit2, mod2, verb, verbHow, hold, progress, dim, source, how2);
        }
    }
}

void AddAsked(PromptMerge& m, uint32_t id)
{
    if (!g_ask[id].shown)
        return;
    const Desc& d = g_hint.d[id];
    const char* vehicleVerb = nullptr;
    if (id == kVehicleAction)
    {
        vehicleVerb = VehicleVerb();
        if (!vehicleVerb)
            return;
    }
    char verb[32];
    const char* verbHow = ChooseVerb(id, nullptr, vehicleVerb, d.R ? d.loc : 0, verb, sizeof(verb));
    const PromptDef* row = TableRow(id);
    uint16_t mod = 0;
    const char* how = "";
    const uint16_t bit = ButtonFor(id, &mod, &how);
    AddOut(m, id, bit, mod, verb, verbHow, row && row->hold, -1.0f, false, row && !d.R ? vrhud::kPromptSourceTable : vrhud::kPromptSourceAsked, how);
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
            BPVR_LOG("prompts: shown %s \"%s\" (0x%X, from %s, verb by %s, button by %s: game %s)%s%s on the %s hand", o.label, o.verb, o.id,
                     kSourceNames[o.source & 3u], o.verbHow, o.how, BitName(o.bit), o.hold ? ", hold" : "", o.dim ? ", dimmed" : "", o.hand == 0 ? "left" : "right");
    }
    for (int i = 0; i < m.n; ++i)
    {
        prevKey[i] = key[i];
        prevAt[i] = at[i];
    }
    prevN = m.n;
}

void WritePromptSources(bool haveAsked, bool haveCtx, const PromptMerge& m, bool hudPrompts);

// PHONE WATCH (phonewatch.cpp; 2026-12-19, user: "Build the phone watch, ..."): it arms on the prompt INVESTIGATE -- every verb the
// merge shows, and every listed entry's (its verb chosen the same way: one with no pad button never reaches the merge).
void PhoneWatchPrompts(const PromptMerge& m)
{
    for (int k = 0; k < m.n; ++k)
        phonewatch::NotePrompt(m.out[k].verb, m.out[k].id);
    const StoreList* lists[2] = {&g_listA, &g_listL};
    for (const StoreList* L : lists)
    {
        if (!L->ok)
            continue;
        for (int i = 0; i < L->count; ++i)
        {
            const ListEntry& e = L->e[i];
            if (!e.d.R || e.d.action >= static_cast<uint32_t>(kActionIds))
                continue;
            char verb[32];
            ChooseVerb(e.d.action, e.verb, nullptr, e.d.loc, verb, sizeof(verb));
            phonewatch::NotePrompt(verb, e.d.action);
        }
    }
}

void PromptFrame(vrhud::Snapshot& s, unsigned long long now, bool wanted, bool report)
{
    const bool watch = settings::kPromptWatch;
    const bool dump = settings::ConsumePromptSourcesButton();
    const bool pw = phonewatch::WantsPrompts(); // (PHONE WATCH, 2026-12-19: the prompts read and merged while it is on)
    static bool reading = false;
    if (!wanted && !watch && !report && !dump && !pw)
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
    if (settings::kVrHudPromptLegends || watch || dump || report || pw)
        UpdateList(store, storeWhy, g_listL, kPropLegend, now, watch);
    else
    {
        g_listL.ok = false;
        g_listL.count = g_listL.seenN = 0;
    }
    AskedFrame(now, haveAsked, watch);
    // THE MERGE -- also built for a dump or a report while the HUD's prompts are off (2026-12-16 evening: the dump's "shown now"
    // block; prompts.md 6: "The dump cannot show what the HUD displayed" with Prompt watch off), but only published when wanted.
    PromptMerge m;
    if (wanted || dump || report || pw)
    {
        AddList(m, g_listA, vrhud::kPromptSourceStore);
        for (const PromptDef& d : kPromptIds)
            AddAsked(m, d.id);
        for (uint32_t id = 0; id < static_cast<uint32_t>(kActionIds); ++id)
            if (!TableRow(id))
                AddAsked(m, id);
        if (settings::kVrHudPromptLegends)
            AddList(m, g_listL, vrhud::kPromptSourceLegend);
    }
    if (pw)
        PhoneWatchPrompts(m); // (PHONE WATCH: INVESTIGATE arms it)
    if (wanted)
    {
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
    {
        static const PromptMerge kNone; // (the HUD's prompts off: nothing shown -- a dump frame's merge isn't logged as shown)
        LogShown(wanted ? m : kNone, now);
    }
    if (dump)
        WritePromptSources(haveAsked, haveCtx, m, wanted);
    if (report)
    {
        std::string shown;
        for (int k = 0; k < m.n; ++k)
            Addf(shown, " %s \"%s\" (0x%X, %s)", m.out[k].label, m.out[k].verb, m.out[k].id, kSourceNames[m.out[k].source & 3u]);
        BPVR_LOG("hudsrc report: prompts: input manager %p (%s); context set %016llX (%d contexts); hint table %s (%d ids); store 0x41 %s (%d entries), 0x40 %s "
                 "(%d entries, ctx 0x%X); buttons: mapping check %s (logged only), binding snapshot %s; game text: %d plain, %d from the bank, %d missing, %d "
                 "excluded (last: %s)",
                 reinterpret_cast<void*>(g_inMgr), g_inWhy, static_cast<unsigned long long>(g_sig.cur), g_sig.nCtx, g_hint.why, g_hint.ids, g_listA.ok ? "ok" : g_listA.why,
                 g_listA.count, g_listL.ok ? "ok" : g_listL.why, g_listL.count, g_listL.ctx,
                 g_bs.mapVerdict > 0 ? "verified" : g_bs.mapVerdict < 0 ? "differs from the default layout" : "not decided yet", g_bs.ok ? "ok" : "none", g_loc.found,
                 g_loc.foundBank, g_loc.missing, g_loc.excluded, g_loc.why);
        BPVR_LOG("hudsrc report: prompts: asked now: %s; vehicle phase %d (seat rule %d); %s:%s", haveAsked ? IdList(g_askedNow, 40).c_str() : "(not read)",
                 static_cast<int>(vehicle::CurrentPhase()), g_seat.verdict, wanted ? "shown" : "the HUD's prompts are off; would show",
                 shown.empty() ? " none" : shown.c_str());
    }
}

// ==== WRITE PROMPT SOURCES (Diagnostics; 2026-12-16 third pass) ====
// A numbered section appended to bpvr_prompt_sources.txt (written on a thread of its own; collected here on the game thread -- a
// button press, a few ms) -- what the prompts are built from, to settle prompts.md's open points in one session: the input
// manager's device and the UI's; the context set top-down; the button mapping's check (the known ids, each with the button the
// prompts take); (2026-12-16 evening) WHAT THE HUD SHOWS NOW (label, verb and its source, id, source, button and its source,
// hold, hand -- with Prompt watch off too); the lists 0x41 / 0x40 (each entry's descriptor, the game's text, hold, style, flags,
// and its button); the game text's sources (found plain / bank / missing, each loc table's S: plain count, bank size); the asked
// ids now, the baseline, the candidates, the seat rule; the hint table (every context, each descriptor: id, loc id, the game's
// text -- plain or bank --, secondary, flags +0x30..+0x34); the action -> input tag names; every action bound in the pushed
// contexts with its pad button (PadForAction) and the lower contexts that bind it too.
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

// (2026-12-16 evening) the button ButtonFor resolves for id, as "LB+RB by binding" / "- (no pad binding)".
void DescribeButton(std::string& t, uint32_t id)
{
    uint16_t mod = 0;
    const char* how = "";
    const uint16_t bit = id < static_cast<uint32_t>(kActionIds) ? ButtonFor(id, &mod, &how) : 0;
    if (bit)
        Addf(t, "%s%s%s by %s", mod ? BitName(mod) : "", mod ? "+" : "", BitName(bit), how);
    else
        Addf(t, "- (%s)", id < static_cast<uint32_t>(kActionIds) ? how : "id out of range");
}

void DumpList(std::string& t, const StoreList& L, const char* what)
{
    Addf(t, "property %s: %s, ctx 0x%X, %d entr%s, value %p\n", what, L.ok ? "ok" : L.why, L.ctx, L.count, L.count == 1 ? "y" : "ies", reinterpret_cast<void*>(L.V));
    for (int i = 0; i < L.count; ++i)
    {
        const ListEntry& e = L.e[i];
        Addf(t, "  #%d: action 0x%X loc %u '%s' secondary 0x%X | R+0x30 %02X %02X %02X %02X %02X | hold %d progress %.2f style %08X flags %02X %02X %02X | verb '%s' "
                "object '%s' | R %p | button ",
             i, e.d.action, e.d.loc, e.d.R ? LocText(e.d.loc).c_str() : "", e.d.secondary, e.d.flags[0], e.d.flags[1], e.d.flags[2], e.d.flags[3], e.d.flags[4],
             e.hold ? 1 : 0, e.progress, e.style, e.ef[0], e.ef[1], e.ef[2], e.verb, e.object, reinterpret_cast<void*>(e.d.R));
        if (e.d.R)
            DescribeButton(t, e.d.action);
        else
            t += "- (the descriptor doesn't resolve)";
        if (e.d.R && e.d.HasSecondary())
        {
            t += " | secondary's button ";
            DescribeButton(t, e.d.secondary);
        }
        t += "\n";
    }
}

void WritePromptSources(bool haveAsked, bool haveCtx, const PromptMerge& m, bool hudPrompts)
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
    if (Read(HostAddr(kUiDevice), &ui) && ui >= 0x10000)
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
    // (2026-12-16 evening) the pad codes as verified on the 19:29 session's bindings: A X Y B, LT LB RT RB; the check only logs.
    Addf(t, "button mapping (pad code -> XInput bit: 0 A, 1 X, 2 Y, 3 B, 10 LT, 11 LB, 12 RT, 13 RB -- verified 2026-12-16 on the input bindings): "
            "the default-layout check (logged only, never changes a button) %s",
         g_bs.mapVerdict > 0 ? "agrees" : g_bs.mapVerdict < 0 ? "DIFFERS (rebound controls?)" : "not decided yet (no known action asked yet)");
    if (g_bs.mapVerdict)
        Addf(t, " (%u of %u known actions as the default layout; first %s 0x%X)", g_bs.mapMatch, g_bs.mapMatch + g_bs.mapMiss,
             g_bs.mapVerdict > 0 ? "matching" : "differing", g_bs.verifiedBy);
    t += "\nthe known actions (default layout: 0x5F RELOAD / 0x16F / 0x100 / 0x11 X, 0x08 CROUCH B, 0x3B SWAPWEAPON / 0x1A9 FOCUS Y, 0x10C SKYDIVE / "
         "0x0D VAULTPARA A, 0x02 AIM LT, 0x04 FIRE RT, 0x103 RS, 0x71 RB, 0x184 LB+RB, 0x17C d-pad; 0x18 SYNC SHOT has no binding in context 0, its tag "
         "sibling 0x17 PING is A):\n";
    static const uint16_t kKnownIds[] = {0x5F, 0x16F, 0x100, 0x11, 0x08, 0x3B, 0x1A9, 0x10C, 0x0D, 0x02, 0x04, 0x103, 0x71, 0x184, 0x17C, 0x18, 0x17};
    for (uint16_t id : kKnownIds)
    {
        t += "  ";
        DescribeBind(t, id);
        t += " -> shown as ";
        DescribeButton(t, id);
        t += "\n";
    }
    // WHAT THE HUD SHOWS NOW (2026-12-16 evening; prompts.md 6: a dump records it even with Prompt watch off)
    Addf(t, "shown now (%s; label \"verb\" (verb by) | id from source | button by | hold, dimmed | hand):\n",
         hudPrompts ? "the VR HUD's prompt panels" : "the VR HUD's prompts are OFF -- what they would show");
    for (int k = 0; k < m.n; ++k)
    {
        const PromptOut& o = m.out[k];
        Addf(t, "  %s \"%s\" (verb by %s) | 0x%X from %s | button by %s (game %s) | hold %d%s%s | %s hand\n", o.label, o.verb, o.verbHow, o.id,
             kSourceNames[o.source & 3u], o.how, BitName(o.bit), o.hold ? 1 : 0, o.progress >= 0.0f ? " (progress known)" : "", o.dim ? ", dimmed" : "",
             o.hand == 0 ? "left" : "right");
    }
    if (!m.n)
        t += "  none\n";
    DumpList(t, g_listA, "0x41 (the player-state prompts)");
    DumpList(t, g_listL, "0x40 (the control legend)");
    DescribeLoc(t);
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
                    Addf(t, "  (handle %p: not live%s)\n", reinterpret_cast<void*>(p), p == HostAddr(kNullHandle) ? ", the null handle" : "");
                    continue;
                }
                ++descs;
                bool bank = false;
                const std::string& text = LocText(d.loc, &bank);
                Addf(t, "  0x%03X loc %u '%s'%s secondary 0x%X flags %02X %02X %02X %02X %02X\n", d.action, d.loc, text.c_str(), bank ? " (bank)" : "", d.secondary,
                     d.flags[0], d.flags[1], d.flags[2], d.flags[3], d.flags[4]);
            }
        }
    }
    // THE INPUT TAGS per action.
    uintptr_t db = 0;
    int named = 0;
    if (Read(HostAddr(kActionTagDb), &db) && db >= 0x10000)
    {
        t += "input tags per action ([GRB.exe+5B5D6F8]+0x58 + id * 0xC: {handle list, u16 count +0xA}; each variant's name T+0x28):\n";
        for (uint32_t id = 0; id < kTagIds; ++id)
        {
            std::string variants[4];
            const int cnt = ReadTagNames(db, id, variants, 4);
            if (cnt <= 0)
                continue;
            std::string names;
            for (const std::string& v : variants)
                if (!v.empty())
                    Addf(names, "%s%s", names.empty() ? "" : " | ", v.c_str());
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
    BPVR_LOG("prompts: prompt sources dump %d: %d hint descriptors, %d actions with input tags, %zu bound actions, lists 0x41 %d / 0x40 %d entries, %d shown, "
             "mapping check %s, game text %d plain / %d bank / %d missing -> bpvr_prompt_sources.txt",
             dump, descs, named, bound, g_listA.count, g_listL.count, m.n, g_bs.mapVerdict > 0 ? "agrees" : g_bs.mapVerdict < 0 ? "differs" : "not decided",
             g_loc.found, g_loc.foundBank, g_loc.missing);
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
            if (!CallCapacity(HostAddr(kCapacityFn), item, &raw))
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
        if (!CallWeaponData(HostAddr(kWeaponDataFn), item, &data))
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
    if (!fc || !Read(fc + 0xA8, &vt) || vt != HostAddr(kFiringIfaceVtable))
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
    kWhyNoStyle,  // no world (rec+0x08) and no compass (rec+0x0C) style. (2026-12-16 evening, verify.md: NOT the map's places --
                  // they carry styles D / 4 / 8 and pass; it rejected 0 entries in all 7 Erewhon dumps. A guard only; the
                  // categories below sort the places out.)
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

// MARKER CATEGORIES (2026-12-16 evening; user: "there was 260+ markers, because in the settings there are markers for
// teammates, locations, enemies, discoverables, etc. We need a way to limit it to categories"; the 19:29 session's 7 dumps,
// scratchpad sess1929 markers.md with verify.md's corrections). Read from M+0x259 (the source kind), the icon (desc+0x1C), M+0x25F
// bit 3 and the record's two style ids -- no heap pointer, no style id VALUE (D / 4 / 8 on every marker), no item index, no
// in-range byte. First match wins:
//  - no compass style (rec+0x0C == 0xA9): never a target (the 0x36 world-only nameplates above people; 12-40 a dump);
//  - Beacon: source 5 (the map beacon; the only marker added between the dumps either side of placing one; LIKELY the
//    per-player slots GRB.exe+264D800 makes, registered only when placed);
//  - Objective / Mission: source 6 / 7 (mission points + their areas) -- Objective with M+0x25F bit 3, which moved with the
//    menu's track presses (#1274, then #1266 + its area #1267; every other marker 03 / 83), else Mission;
//  - Ping: source 1, icon 0, a world style too (aim + A: the only such marker, added between the two dumps around it; a
//    world-only "D - -" source-1 icon-0 marker exists, so the world style is part of the test; ONE ground sample, single player);
//  - Person: source 1, icon 0x7 (the AI teammates, 2-6 m; others with nameplates) or 0x1 (Erewhon's players / NPCs);
//  - Place: source 2 (the world map's ~1215 locations: icon 0x23, a couple 0x19);
//  - Service: source 4 (icon 0x24, compass + map styles only: the hub's stations);
//  - Other: anything else (Erewhon: icon 0x2C on the surface -- vehicles / helipad?; enemies, loot, vehicles and animals are not
//    named yet: no dump outside Erewhon).
// The order is settings.h kMarkerCatNames' (appended, never reordered); kCatNoCompass counts past the end.
enum MarkerCat : uint8_t
{
    kCatObjective,
    kCatBeacon,
    kCatPing,
    kCatMission,
    kCatPerson,
    kCatPlace,
    kCatService,
    kCatOther
};
static_assert(kCatOther + 1 == settings::kMarkerCats, "settings.h kMarkerCatNames follows MarkerCat");
constexpr uint8_t kCatNoCompass = static_cast<uint8_t>(settings::kMarkerCats); // no compass style: never a target
constexpr int kCatSlots = settings::kMarkerCats + 1;                           // (per-category counts: the categories + no compass)
constexpr uint8_t kTrackedBit = 0x08;                                          // M+0x25F bit 3 = tracked
uint8_t MarkerCategory(const MarkerRec& r, uint8_t source, uint32_t icon, bool iconRead, uint8_t flags)
{
    if (r.style[1] == kNoStyle)
        return kCatNoCompass;
    switch (source)
    {
    case 5:
        return kCatBeacon;
    case 6:
    case 7:
        return (flags & kTrackedBit) ? kCatObjective : kCatMission;
    case 1:
        if (!iconRead)
            return kCatOther; // (an unread icon would read as 0: never a ping by default)
        if (icon == 0 && r.style[0] != kNoStyle)
            return kCatPing;
        return icon == 0x7 || icon == 0x1 ? kCatPerson : kCatOther;
    case 2:
        return kCatPlace;
    case 4:
        return kCatService;
    default:
        return kCatOther;
    }
}
const char* CatName(uint8_t c) { return c < settings::kMarkerCats ? settings::kMarkerCatNames[c] : "no compass style"; }
// A category the user has on (settings.h kVrHudMarkerCat; read on the game thread, written by the dashboard: plain bools).
bool CatWanted(uint8_t c) { return c < settings::kMarkerCats && settings::kVrHudMarkerCat[c]; }

// One marker that passed every check: its list index (as of its last check), handle record, object M, descriptor (M+0x78),
// owner (Resolve(M+0xF0)); kind = desc+0x1C (an icon / state id, stable across launches -- verify2 markers correction 4; M+0x114
// mirrors it); source = M+0x259 (2026-12-16 evening, the 19:29 dumps: 0 compass-only icon 0x2C, 1 entity-owned, 2 a world-map
// place, 4 a hub service, 5 the map beacon, 6 / 7 mission points + areas; 10 disabled); flags = M+0x25F (bit 3 tracked); cat =
// MarkerCategory; M+0x10 (world, z up); the horizontal distance from the camera snapshot (an area marker, +0x25D == 2: less its
// radius +0x1D4). onCompass: on the game's compass now (a compass style, a compass item and the compass in-range byte M+0x195);
// lookedAt: the marker the camera looks at (mgr+0x108, LookedAtMarker -- logged, never a target); dup: an area dropped at the
// pass's end (its centre is its own point's).
struct Cand
{
    int i = -1;
    uintptr_t h = 0, M = 0, desc = 0, owner = 0;
    uint32_t kind = 0;
    uint8_t source = 0, flags = 0, cat = kCatOther;
    bool onCompass = false, lookedAt = false, dup = false;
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
    // (2026-12-16 evening) the candidates per category (kCatSlots: + no compass style), those used (a category on, and on the
    // game's compass when "only on the game's compass" is on), the tracked bit (M+0x25F bit 3) on a source other than 6 / 7
    // (counted only: an entity-owned objective would show up here -- markers.md OPEN), the areas dropped as their point's.
    int cats[kCatSlots] = {};
    int used = 0, trackedElsewhere = 0, dups = 0;
    unsigned long long startAt = 0;
    long long ticks = 0; // (QPC, every slice)
    std::vector<Cand> found;
    // (2026-12-17, PING DIAGNOSTICS) the Ping-shaped candidates of this pass (at most 32), before the categories' filter.
    std::vector<Cand> pings;
    uintptr_t chunk[kChunk] = {};
    int chunkAt = -1, chunkLen = 0;
};
// THE SWIPE CYCLE (2026-12-17; CompassFrame's StepCycle): one marker in the order the watch's swipe and the dashboard's Next /
// Previous step through -- known by (h, M, desc) as RankOf does; rank = CycleRank (Ping 0, Beacon 1, tracked Objective 2, then 3
// + the category index) and the distance it had when it joined the order (kept: nothing jumps while you swipe).
struct CycleEntry
{
    uintptr_t h = 0, M = 0, desc = 0;
    int rank = 0;
    float dist = 0.0f;
};
struct MarkerState
{
    uintptr_t mgr = 0;
    ScanPass pass;
    std::vector<Cand> cands; // up to kMaxCands, nearest first, in the categories on (the current target always among them while
                             // it passes the scan)
    // The last finished pass: the count, capacity and flags (+0xA8), pending handles (+0x1A), the candidates (valid, before the
    // categories and the cap), the entries per filter, how many are on the game's compass, its cost; (2026-12-16 evening) the
    // candidates per category, those in the categories on, the tracked bit elsewhere, the areas dropped (ScanPass).
    int entryCount = 0, valid = 0, pending = 0;
    uint32_t cap = 0, flags = 0;
    int whyCount[kWhyCount] = {}, onCompass = 0, slices = 0;
    int catCount[kCatSlots] = {}, used = 0, trackedElsewhere = 0, dups = 0;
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
    // THE SWIPE CYCLE (2026-12-17): the order (Auto is the place before its first entry), whether the target is a pick (it holds
    // until it is gone, its category is turned off or "Compass target" changes -- then back to Auto), the mode it was picked in,
    // and the last step (the order is taken afresh at a step 15 s after the last one).
    std::vector<CycleEntry> cycle;
    bool picked = false;
    int pickMode = -1;
    unsigned long long lastStepAt = 0;
    uintptr_t pingMgr = 0; // (PING DIAGNOSTICS: the manager whose first finished pass was logged)
    // The marker the camera looks at (mgr+0x108; 2026-12-16 evening: NOT the route -- logged and in the dump only, never a
    // target), as of the last pass.
    bool haveLook = false;
    Cand look;
    const char* lookWhy = "not read yet";
    uintptr_t lookLoggedM = 1; // (the looked-at marker last logged; 1 = none logged yet)
    int listPending = 0;      // (Write marker list: frames left to retry a busy scan)
    unsigned long long scanLogAt = 0;
};
MarkerState g_mk;
// COMPASS SWIPE (2026-12-17; SwipeCompass, game.cpp BodySlotsFrame -> Frame): the watch's steps not yet taken (+ next, - previous).
std::atomic<int> g_compassSwipe{0};
// PING DIAGNOSTICS (2026-12-17; LogPingShapes): the Ping-shaped markers seen -- M, desc, when first seen, its last index, the
// finished passes in a row it was missing from (gone after 2: one compaction-missed pass isn't a goodbye).
struct PingSeen
{
    uintptr_t M = 0, desc = 0;
    unsigned long long at = 0;
    int i = -1, missed = 0;
};
std::vector<PingSeen> g_pingSeen;

constexpr int kMaxCands = 256; // (review F2: was 64 -- distant objectives fell out behind the near loot / tagged enemies)

bool ReadCamera(float cam[4])
{
    return ReadBytes(HostAddr(kCamSnapshot), cam, sizeof(float) * 4) && std::isfinite(cam[0]) && std::isfinite(cam[1]) && std::isfinite(cam[2]);
}

// A world position the compass can use: finite, inside the research's bounds (|x|, |y| < 30000, |z| < 10000), not all 0.
bool PosOk(const float p[3])
{
    return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]) && std::fabs(p[0]) < 30000.0f && std::fabs(p[1]) < 30000.0f &&
           std::fabs(p[2]) < 10000.0f && !(p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f);
}

// One list entry against every filter (trace2 markers.md, verify markers 2), all reads, nothing written: its record in one
// 0x38-byte copy; rec+0x34 == i; a world or compass style (styleNeeded -- one read for the whole record instead of the first
// build's desc+0x80 / +0x90; off for the looked-at marker's log line); the handle; M+0x1EC == i;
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
    bool iconRead = c.desc >= 0x10000 && Read(c.desc + 0x1C, &c.kind);
    if (!iconRead)
        iconRead = Read(M + 0x114, &c.kind); // (M+0x114 mirrors desc+0x1C)
    c.onCompass = r.style[1] != kNoStyle && r.item[1] != -1 && Read(M + 0x195, &inRange) && inRange != 0;
    c.flags = flags;
    c.cat = MarkerCategory(r, source, c.kind, iconRead, flags); // (2026-12-16 evening: the compass's categories)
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

// THE LOOKED-AT MARKER (mgr+0x108). The second pass read it as the game's navigation target (trace2 markers.md 4: refreshed
// every frame from GRB.exe+2569D80, given a style of its own by the HUD item callback GRB.exe+34614C0) and made it the default
// "Waypoint" target. WRONG (2026-12-16 evening, the 19:29 session's dumps + log, sess1929 markers.md / verify.md): it is the
// marker the CAMERA LOOKS AT -- null with the tracked objective behind the user (flags 8B), the beacon when the camera was on it,
// 33 changes in 3.5 min as the user looked around (a cone of ~15-20 deg), a person at 133 m during a prompt. So it is LOGGED
// (its changes) and in the dump ("LOOKED-AT") only, never a target.
// Resolve(mgr+0x108): p = [mgr+0x108], M = [p] while [p+0xC] < 0 (verify: not Resolve([mgr+0x108]), one dereference fewer);
// then checked through the list like Revalidate (M+0x1EC within the count, the list's record at that index names the same M)
// and against every filter but the style.
bool LookedAtMarker(uintptr_t mgr, uintptr_t player, const float cam[4], Cand* out, const char** why)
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
    c.lookedAt = true;
    *out = c;
    *why = "ok";
    return true;
}

// The looked-at marker read again at a pass's end and its change logged: the index, M+0x259, the category, the descriptor and
// its kind, M+0x114 (the icon), the distance. (2026-12-16 evening: for the log only; 200 lines a session.)
void UpdateLookedAt(const float cam[4], uintptr_t player)
{
    MarkerState& k = g_mk;
    Cand look;
    const char* why = "no marker manager";
    k.haveLook = k.mgr && LookedAtMarker(k.mgr, player, cam, &look, &why);
    k.lookWhy = why;
    if (k.haveLook)
        k.look = look;
    const uintptr_t M = k.haveLook ? k.look.M : 0;
    if (M == k.lookLoggedM)
        return;
    k.lookLoggedM = M;
    static int logs = 0;
    if (logs++ >= 200)
        return;
    if (k.haveLook)
    {
        uint32_t icon = 0;
        Read(M + 0x114, &icon);
        BPVR_LOG("markers: looked-at marker (mgr+0x108) #%d %s kind259 %u desc %p kind 0x%X icon 0x%X at %.0f m%s%s (M %p)", k.look.i, CatName(k.look.cat),
                 k.look.source, reinterpret_cast<void*>(k.look.desc), k.look.kind, icon, k.look.dist, k.look.area ? " (area)" : "",
                 k.look.onCompass ? ", on the game's compass" : "", reinterpret_cast<void*>(M));
    }
    else
        BPVR_LOG("markers: looked-at marker (mgr+0x108) none (%s)", why);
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

// PING DIAGNOSTICS (2026-12-17; the 12-17 09:43 session: the compass's first target after loading, #1283 "Ping", was a loot
// pickup and the second, #1284, a weapon on the ground -- both pass every field MarkerCategory reads as a ping, and the one dump
// record of a real ping predates desc+0x08 / M+0x25C; lifetime was the only difference seen, 4+ min against at most 21 s). At a
// finished pass, every Ping-shaped marker (the pass's p.pings, before the categories' filter, so with Ping off too): an
// "appeared" line for a new one (desc, desc+0x08 the data id, kind, flags M+0x25F, M+0x25C..+0x25E, the owner and its vtable,
// the distance, on the game's compass; "in the first pass" = there when the manager's first pass ran -- at load), a "gone after"
// line once it has been missing from 2 finished passes in a row. Reads only (the descriptor and owner as CheckEntry left them;
// Read is SEH-safe), 100 lines a session.
void LogPingShapes(const std::vector<Cand>& pings, unsigned long long now, bool firstPass)
{
    static int logs = 0;
    for (size_t j = 0; j < g_pingSeen.size();)
    {
        PingSeen& ps = g_pingSeen[j];
        bool still = false;
        for (const Cand& c : pings)
            if (c.M == ps.M && c.desc == ps.desc)
            {
                still = true;
                break;
            }
        if (still)
        {
            ps.missed = 0;
            ++j;
            continue;
        }
        if (++ps.missed < 2)
        {
            ++j;
            continue;
        }
        if (logs < 100)
        {
            ++logs;
            BPVR_LOG("markers: Ping-shaped marker #%d (M %p) gone after %.1f s", ps.i, reinterpret_cast<void*>(ps.M), static_cast<double>(Age(now, ps.at)) / 1000.0);
        }
        g_pingSeen.erase(g_pingSeen.begin() + static_cast<std::ptrdiff_t>(j));
    }
    for (const Cand& c : pings)
    {
        bool known = false;
        for (PingSeen& ps : g_pingSeen)
            if (ps.M == c.M && ps.desc == c.desc)
            {
                ps.i = c.i;
                known = true;
                break;
            }
        if (known || g_pingSeen.size() >= 64)
            continue;
        PingSeen ps;
        ps.M = c.M;
        ps.desc = c.desc;
        ps.at = now;
        ps.i = c.i;
        g_pingSeen.push_back(ps);
        if (logs >= 100)
            continue;
        ++logs;
        uint32_t dataId = 0;
        uint8_t m25c[3] = {};
        uintptr_t ovt = 0;
        const bool idOk = c.desc >= 0x10000 && Read(c.desc + 0x08, &dataId);
        ReadBytes(c.M + 0x25C, m25c, sizeof(m25c));
        char vt[40];
        if (c.owner < 0x10000)
            snprintf(vt, sizeof(vt), "no owner");
        else if (!Read(c.owner, &ovt))
            snprintf(vt, sizeof(vt), "not readable");
        else if (InImage(ovt))
            snprintf(vt, sizeof(vt), "GRB.exe+%llX", static_cast<unsigned long long>(ovt - Base()));
        else
            snprintf(vt, sizeof(vt), "%p", reinterpret_cast<void*>(ovt));
        char id[12];
        if (idOk)
            snprintf(id, sizeof(id), "%08X", dataId);
        else
            snprintf(id, sizeof(id), "?");
        BPVR_LOG("markers: Ping-shaped marker #%d appeared%s: desc %p id %s kind 0x%X flags %02X +0x25C %02X %02X %02X, owner %p (vtable %s), %.0f m, "
                 "game's compass %d (M %p)",
                 c.i, firstPass ? " (in the first pass: there at load)" : "", reinterpret_cast<void*>(c.desc), id, c.kind, c.flags, m25c[0], m25c[1], m25c[2],
                 reinterpret_cast<void*>(c.owner), vt, c.dist, c.onCompass ? 1 : 0, reinterpret_cast<void*>(c.M));
    }
}

bool Revalidate(Cand& t, float pos[3]); // (below: the target's re-check through the list; MarkerScanStep's missed-pass check)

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
    // (2026-12-17) a pick ends with its manager: logged once, the swipe order and the ping log's memory cleared.
    auto dropManager = [&](const char* why) {
        static int logs = 0;
        if (k.picked && logs++ < 20)
            BPVR_LOG("compass: %s -- the pick #%d %s dropped", why, k.target.i, CatName(k.target.cat));
        k.picked = false;
        k.cycle.clear();
        g_pingSeen.clear();
        k.pingMgr = 0; // (the next finished pass is "the first": there at load)
    };
    if (!Read(HostAddr(kMarkerMgrGlobal), &mgr) || mgr < 0x10000)
    {
        dropManager("no marker manager");
        k.mgr = 0;
        k.cands.clear();
        k.haveTarget = false;
        k.haveLook = false;
        return fail("no marker manager", false);
    }
    if (mgr != k.mgr)
    {
        dropManager("the marker manager changed");
        k.cands.clear();
        k.haveTarget = false;
        k.haveLook = false;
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
        memset(p.cats, 0, sizeof(p.cats));
        p.used = p.trackedElsewhere = p.dups = 0;
        p.startAt = now;
        p.ticks = 0;
        p.found.clear();
        p.pings.clear();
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
            // MARKER CATEGORIES (2026-12-16 evening; user: "We need a way to limit it to categories"): every candidate counted
            // in its category; only those in a category on (and, with "only on the game's compass", on it now) kept -- the
            // compass (every mode) and the wrist Markers page use k.cands alone.
            ++p.cats[c.cat < kCatSlots ? c.cat : kCatNoCompass];
            if (c.cat == kCatPing && p.pings.size() < 32)
                p.pings.push_back(c); // (PING DIAGNOSTICS, 2026-12-17: before the categories' filter)
            if ((c.flags & kTrackedBit) && c.source != 6 && c.source != 7)
                ++p.trackedElsewhere;
            if (!CatWanted(c.cat) || (settings::kVrHudMarkersGameCompass && !c.onCompass))
                continue;
            ++p.used;
            p.found.push_back(c);
        }
        else if (w == kWhyRecord && p.why[kWhyRecord] > 64)
            return fail("over 64 unreadable records (thrown away)", true);
    }
    p.ticks += perf::Now() - t0;
    if (p.next < count)
        return 0;
    // THE END: the array pointer once more (a reallocation throws the pass away -- a changed count doesn't); the looked-at
    // marker (logged only); the areas that are their point's; the cap; published.
    uintptr_t list2 = 0;
    if (!Read(mgr + 0xA0, &list2) || list2 != p.list)
        return fail("the list moved during the scan (thrown away)", true);
    p.active = false;
    UpdateLookedAt(cam, player);
    // PING DIAGNOSTICS (2026-12-17): the Ping-shaped markers that came and went (the manager's first finished pass: there at load).
    const bool firstPass = k.pingMgr != mgr;
    k.pingMgr = mgr;
    LogPingShapes(p.pings, now, firstPass);
    std::vector<Cand>& found = p.found;
    for (Cand& c : found)
        c.lookedAt = k.haveLook && c.M == k.look.M;
    // AN AREA SHARING ITS CENTRE WITH ITS OWN POINT (2026-12-16 evening; markers.md: the tracked #1266 and its search area #1267
    // share x / y, as the 23 mission points and their areas do): the area dropped -- an area within 1 m (x / y) of a point of
    // the same category. (Only areas loop over the list: a few dozen at most.)
    bool anyDup = false;
    for (Cand& a : found)
    {
        if (!a.area)
            continue;
        for (const Cand& b : found)
            if (!b.area && b.cat == a.cat && std::fabs(b.pos[0] - a.pos[0]) < 1.0f && std::fabs(b.pos[1] - a.pos[1]) < 1.0f)
            {
                a.dup = anyDup = true;
                ++p.dups;
                break;
            }
    }
    if (anyDup)
        found.erase(std::remove_if(found.begin(), found.end(), [](const Cand& c) { return c.dup; }), found.end());
    // THE TARGET THROUGH A MISSED PASS (2026-12-17): a compaction can move the target from the unchecked end into a slot the pass
    // has already checked, so this pass never saw it -- before, that flipped Priority's kept target, and now it would drop a
    // swiped pick ("left the candidates"). A target not in `found`: followed by its own index (Revalidate), then that entry put
    // through every filter of the pass (CheckEntry, the categories on, "only on the game's compass") -- kept with this pass's
    // reads when it passes. One the pass did see and filter out fails the same filters here, so it still leaves (category off,
    // untracked, disabled ...); one that is gone fails Revalidate.
    if (k.haveTarget)
    {
        bool inFound = false;
        for (const Cand& c : found)
            if (c.h == k.target.h && c.M == k.target.M && c.desc == k.target.desc)
            {
                inFound = true;
                break;
            }
        Cand t = k.target;
        float tpos[3] = {};
        uintptr_t entry = 0;
        Cand c;
        if (!inFound && Revalidate(t, tpos) && Read(p.list + 8 * static_cast<uintptr_t>(t.i), &entry) &&
            CheckEntry(entry, t.i, player, cam, true, &c) == kWhyOk && c.h == t.h && c.M == t.M && c.desc == t.desc && CatWanted(c.cat) &&
            (!settings::kVrHudMarkersGameCompass || c.onCompass))
        {
            c.lookedAt = k.haveLook && c.M == k.look.M;
            found.push_back(c);
            static int missedLogs = 0;
            if (missedLogs++ < 50)
                BPVR_LOG("markers: the target #%d %s was missed by this pass (moved by a compaction) -- kept: it passes its re-check", c.i, CatName(c.cat));
        }
    }
    std::sort(found.begin(), found.end(), [](const Cand& a, const Cand& b) { return a.dist < b.dist; });
    // THE CAP (review F2): the nearest kMaxCands -- but the current target (a pick or the mode's Auto; haveTarget = it passed its
    // last re-check through the list) is never cut: past the cap it takes the last place, after the nearest kMaxCands - 1 (still
    // in distance order; Next / Previous step the swipe cycle, 2026-12-17), and is not swapped for the nearest by PickTarget. (One
    // that fails this scan's own checks is gone as before.)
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
    memcpy(k.catCount, p.cats, sizeof(k.catCount));
    k.used = p.used;
    k.trackedElsewhere = p.trackedElsewhere;
    k.dups = p.dups;
    k.slices = p.slices;
    k.passMs = perf::ToMs(p.ticks);
    k.okAt = now;
    k.scanAt = now; // (the next pass 100 ms after this one finished, not back to back)
    k.why = "ok";
    return 1;
}

// Per-category counts as text (2026-12-16 evening): "Objective+ 1, Beacon+ 0, ..., no compass style 12" (+ = a category on).
void CatCountsText(char* out, size_t size, const int counts[kCatSlots])
{
    size_t at = 0;
    out[0] = 0;
    for (int c = 0; c < kCatSlots && at < size; ++c)
    {
        const int wrote = snprintf(out + at, size - at, "%s%s%s %d", c ? ", " : "", CatName(static_cast<uint8_t>(c)),
                                   CatWanted(static_cast<uint8_t>(c)) ? "+" : "", counts[c]);
        at += wrote > 0 ? static_cast<size_t>(wrote) : 0;
    }
}

// The scan line (the first finished pass, then every 60 s; the marker list): the count and capacity (the first build never
// logged them -- the open world's thousands are why its 1024 cap failed every scan), how many entries passed each filter, the
// candidates (how many on the game's compass now, how many kept), the looked-at marker, the pass's cost; (2026-12-16 evening)
// the candidates per category, those used, the tracked bit elsewhere, the areas dropped as their point's.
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
    char look[112];
    if (k.haveLook)
        snprintf(look, sizeof(look), "#%d %s kind259 %u kind 0x%X at %.0f m", k.look.i, CatName(k.look.cat), k.look.source, k.look.kind, k.look.dist);
    else
        snprintf(look, sizeof(look), "none (%s)", k.lookWhy);
    char cats[320];
    CatCountsText(cats, sizeof(cats), k.catCount);
    BPVR_LOG("markers: %s: manager %p, count %d of capacity %u (flags %u, %d pending); %d checked, passed: %s = %d candidates (%d on the game's "
             "compass now); categories (+ = on): %s; %d used (categories on%s), %d areas dropped as their point's, %d kept; tracked bit (+0x25F 0x08) "
             "on another source than 6 / 7: %d; looked-at marker (mgr+0x108) %s; %.2f ms over %d frame(s), lock busy %d/s, %d scans thrown away",
             what, reinterpret_cast<void*>(k.mgr), k.entryCount, k.cap, k.flags, k.pending, checked, passed, k.valid, k.onCompass, cats, k.used,
             settings::kVrHudMarkersGameCompass ? ", on the game's compass" : "", k.dups, static_cast<int>(k.cands.size()), k.trackedElsewhere, look,
             k.passMs, k.slices, k.busyLastSec, k.discarded);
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
    if (!Read(HostAddr(kMarkerMgrGlobal), &mgr) || mgr != g_mk.mgr || t.h < 0x10000 || !Read(t.h, &M) || M != t.M || !Read(t.h + 0xC, &tag) || tag >= 0 ||
        !Read(M + 0x1EC, &id) || !Read(mgr + 0xA8, &cw) || id < 0 || id >= static_cast<int>(cw >> 16) || !Read(mgr + 0xA0, &list) || list < 0x10000 ||
        !Read(list + 8 * static_cast<uintptr_t>(id), &entry) || entry < 0x10000 || !Read(entry, &eh) || eh != t.h || !Read(M + 0x78, &desc) ||
        desc != t.desc || !Read(M + 0x25F, &f) || (f & 3u) != 3u || !ReadBytes(M + 0x10, pos, sizeof(float) * 3))
        return false;
    t.i = id;
    return std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]) && std::fabs(pos[0]) < 30000.0f && std::fabs(pos[1]) < 30000.0f &&
           std::fabs(pos[2]) < 10000.0f;
}

// The compass target modes (settings kCompassTargetNames; values appended, never reordered): 0 Nearest, 1 Nearest, held (was
// "Picked" until 2026-12-17: picking is the swipe's now, in every mode), 2 Priority (2026-12-16 evening; was Waypoint, the
// looked-at marker mgr+0x108).
const char* ModeName(int mode) { return mode == 1 ? "Nearest, held" : mode == 2 ? "Priority" : "Nearest"; }

// THE MODE'S AUTO (2026-12-17: what the compass points at while nothing is picked by the swipe / Next / Previous). Nearest: the
// nearest candidate at least 2 m away (one closer turns the arrow around), kept until another is nearer by max(1 m, 5%).
// Nearest, held (mode 1): the target stays while it is in the list; else the nearest. (Priority with no ping / beacon /
// tracked objective: the Nearest rule.) Every mode picks from k.cands: the categories on only.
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
            BPVR_LOG("compass: target -> #%d %s kind 0x%X (+0x259 %u) at %.0f m (%s%s%s)", k.target.i, CatName(k.target.cat), k.target.kind,
                     k.target.source, k.target.dist, mode == 2 ? "Priority: no ping / beacon / objective, nearest" : ModeName(mode), why ? ", " : "",
                     why ? why : "");
    }
    k.targetMode = mode;
}

// PRIORITY (2026-12-16 evening, the default; replaces Waypoint -- mgr+0x108 was the looked-at marker, not the route; user:
// "We need a way to limit it to categories"): a ping (it lives under a minute), else the map beacon, else the tracked
// objective -- the nearest of the best rank at least 2 m away (PickTarget's rule: one at your feet turns the arrow around); the
// current target kept against another of the same rank (no flipping between two beacons / objectives); none of them (or each
// under 2 m): the Nearest rule over the categories on (PickTarget). The order is a judgment call (markers.md OPEN).
int PrioRank(const Cand& c) { return c.cat == kCatPing ? 0 : c.cat == kCatBeacon ? 1 : c.cat == kCatObjective ? 2 : 3; }

void ChooseTarget(int mode, const char* why)
{
    MarkerState& k = g_mk;
    if (mode != 2)
    {
        PickTarget(mode, why);
        return;
    }
    int best = -1;
    for (size_t i = 0; i < k.cands.size(); ++i) // (nearest first: the first of a rank is its nearest)
    {
        const Cand& c = k.cands[i];
        if (PrioRank(c) < 3 && c.dist >= 2.0f && (best < 0 || PrioRank(c) < PrioRank(k.cands[best])))
            best = static_cast<int>(i);
    }
    if (best < 0)
    {
        PickTarget(mode, why);
        return;
    }
    const int cur = k.haveTarget ? RankOf(k.target) : -1;
    if (cur >= 0 && k.cands[cur].dist >= 2.0f && PrioRank(k.cands[cur]) <= PrioRank(k.cands[best]))
        best = cur;
    const bool changed = cur != best || k.targetMode != mode; // (cur -1 = no target before)
    k.target = k.cands[best];
    k.haveTarget = true;
    k.targetMode = mode;
    if (changed)
    {
        static int logs = 0;
        if (logs++ < 300)
            BPVR_LOG("compass: target -> #%d %s kind 0x%X (+0x259 %u) at %.0f m (Priority%s%s)", k.target.i, CatName(k.target.cat), k.target.kind,
                     k.target.source, k.target.dist, why ? ", " : "", why ? why : "");
    }
}

void SetCompassNote(const char* text)
{
    if (strncmp(settings::gCompassNote, text, sizeof(settings::gCompassNote)) != 0)
        snprintf(settings::gCompassNote, sizeof(settings::gCompassNote), "%s", text);
}

// ==== THE SWIPE CYCLE (2026-12-17; user: "Please add a grip box to swipe though the markers just like our touch screen") ====
// The watch's swipe (game.cpp BodySlotsFrame -> SwipeCompass) and the dashboard's Next / Previous step one cycle, in EVERY
// mode: [Auto, marker 1 .. n]. Auto = the "Compass target" mode's own rule (ChooseTarget); a marker = a pick (k.picked), held
// until it is gone (Revalidate fails), its category is turned off or the mode is changed -- then back to Auto, logged. The order:
// CycleRank, then the distance each had when it joined (CycleEntry); taken afresh at the first step after kCycleFreshMs without
// one, otherwise each finished scan only drops the markers that are gone and inserts new ones where they sort (SyncCycle), so
// nothing jumps under the user's fingers.
constexpr unsigned long long kCycleFreshMs = 15000;
// Ping 0, Beacon 1, tracked Objective 2 (PrioRank), then 3 + the category's index (Mission, Person, Place, Service, Other).
int CycleRank(const Cand& c)
{
    const int p = PrioRank(c);
    return p < 3 ? p : 3 + static_cast<int>(c.cat);
}
// An order entry's candidate now (-1: not a candidate any more), and a marker's place in the order (-1: not in it).
int CandIndex(const CycleEntry& e)
{
    for (size_t i = 0; i < g_mk.cands.size(); ++i)
        if (g_mk.cands[i].h == e.h && g_mk.cands[i].M == e.M && g_mk.cands[i].desc == e.desc)
            return static_cast<int>(i);
    return -1;
}
int CycleIndexOf(const Cand& t)
{
    for (size_t j = 0; j < g_mk.cycle.size(); ++j)
        if (g_mk.cycle[j].h == t.h && g_mk.cycle[j].M == t.M && g_mk.cycle[j].desc == t.desc)
            return static_cast<int>(j);
    return -1;
}
// The pick ends (logged): no target until the caller's ChooseTarget -- the mode's Auto.
void DropPick(int mode, const char* why)
{
    MarkerState& k = g_mk;
    static int logs = 0;
    if (logs++ < 200)
        BPVR_LOG("compass: picked #%d %s (kind 0x%X) %s -- back to Auto (%s)", k.target.i, CatName(k.target.cat), k.target.kind, why, ModeName(mode));
    k.picked = false;
    k.haveTarget = false;
}
// The order brought up to date with k.cands: fresh = taken anew (CycleRank, then the distance now); otherwise the entries no
// longer candidates dropped and the new candidates inserted where they sort, the others left where they are. n <= kMaxCands.
void SyncCycle(bool fresh)
{
    MarkerState& k = g_mk;
    if (fresh)
        k.cycle.clear();
    else
        k.cycle.erase(std::remove_if(k.cycle.begin(), k.cycle.end(), [](const CycleEntry& e) { return CandIndex(e) < 0; }), k.cycle.end());
    for (const Cand& c : k.cands)
    {
        if (CycleIndexOf(c) >= 0)
            continue;
        CycleEntry e;
        e.h = c.h;
        e.M = c.M;
        e.desc = c.desc;
        e.rank = CycleRank(c);
        e.dist = c.dist;
        auto at = k.cycle.begin();
        while (at != k.cycle.end() && (at->rank < e.rank || (at->rank == e.rank && at->dist <= e.dist)))
            ++at;
        k.cycle.insert(at, e);
    }
}
// One step (+ next, - previous; several presses in a frame add up) from where the compass is now: Auto = place 0, a pick = its
// place in the order + 1. via: "swipe", "dashboard", "swipe + dashboard" (the log). (2026-12-17 review: from Auto with a target
// the step starts at Auto's target's place -- Next is the marker after the one the arrow shows, Previous the one before -- and a
// step that would land on Auto again goes on past it: before, the first Next from Auto re-picked cycle[0], almost always Auto's
// own target under Priority, so the arrow didn't move and only "Priority" turned into "Picked".)
void StepCycle(int step, int mode, const char* via, unsigned long long now)
{
    MarkerState& k = g_mk;
    const bool fresh = k.cycle.empty() || !k.lastStepAt || Age(now, k.lastStepAt) >= kCycleFreshMs;
    SyncCycle(fresh);
    k.lastStepAt = now;
    const int n = static_cast<int>(k.cycle.size());
    int at = 0;
    const int shownAt = k.haveTarget ? CycleIndexOf(k.target) : -1; // (the marker the arrow shows: a pick's or Auto's)
    const bool fromAuto = !k.picked;
    if (k.haveTarget && shownAt >= 0)
        at = shownAt + 1;
    const int places = n + 1;
    int to = ((at + step) % places + places) % places;
    if (fromAuto && to == 0 && n > 0 && at > 0)
        to = step > 0 ? 1 : n; // (leaving Auto: not back onto Auto -- round to the first / last marker)
    const char* dir = step > 0 ? "next" : "previous";
    static int orderLogs = 0, stepLogs = 0;
    if (fresh && orderLogs < 100)
    {
        ++orderLogs;
        char list[320] = "";
        size_t used = 0;
        for (int j = 0; j < n && j < 6 && used < sizeof(list); ++j)
        {
            const int ci = CandIndex(k.cycle[j]);
            const Cand* c = ci >= 0 ? &k.cands[ci] : nullptr;
            const int wrote = snprintf(list + used, sizeof(list) - used, "%s%s #%d %.0f m", j ? ", " : "", c ? CatName(c->cat) : "?", c ? c->i : -1,
                                       k.cycle[j].dist);
            used += wrote > 0 ? static_cast<size_t>(wrote) : 0;
        }
        BPVR_LOG("compass: swipe order (%d): %s%s", n, n ? list : "none (no markers in the categories on)", n > 6 ? ", ..." : "");
    }
    if (to == 0)
    {
        k.picked = false;
        k.haveTarget = false;
        ChooseTarget(mode, "swipe: Auto");
        if (stepLogs++ < 300)
            BPVR_LOG("compass: %s %s -> Auto (%s)%s", via, dir, ModeName(mode), n ? "" : " -- no markers in the categories on");
        return;
    }
    const int ci = CandIndex(k.cycle[to - 1]);
    if (ci < 0) // (SyncCycle just dropped every entry that isn't a candidate: a guard)
        return;
    k.target = k.cands[ci];
    k.haveTarget = k.picked = true;
    k.pickMode = k.targetMode = mode;
    if (stepLogs++ < 300)
        BPVR_LOG("compass: %s %s -> #%d %s kind 0x%X at %.0f m (picked %d/%d; Auto = %s)", via, dir, k.target.i, CatName(k.target.cat), k.target.kind,
                 k.target.dist, to, n, ModeName(mode));
}

void WriteMarkerList(unsigned long long now);

// step: the swipe's and the dashboard's Next (+) / Previous (-) since the last frame (via names who: the log).
void CompassFrame(vrhud::Snapshot& s, unsigned long long now, bool wanted, int step, const char* via, bool listButton, bool report)
{
    MarkerState& k = g_mk;
    if (step && !wanted)
    {
        static int droppedLogs = 0;
        if (droppedLogs++ < 10)
            BPVR_LOG("compass: Next / Previous (%s) dropped -- the compass is off (menu / VR HUD off / not first person)", via);
    }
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
        // (2026-12-17) a pick survives a menu or the map: Revalidate checks it on the first frame back (a failure is "gone":
        // back to Auto).
        if (!k.picked)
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
        // THE PICK (2026-12-17, THE SWIPE CYCLE): a mode change ends it; a finished scan refreshes it from the candidates -- or,
        // when it isn't one any more (MarkerScanStep keeps a target a pass merely missed), ends it: its category turned off, or
        // it is gone.
        if (k.picked && mode != k.pickMode)
            DropPick(mode, "dropped: Compass target changed");
        else if (k.picked && scanned)
        {
            const int r = RankOf(k.target);
            if (r >= 0)
                k.target = k.cands[r];
            else
            {
                Cand t = k.target;
                float tpos[3] = {};
                DropPick(mode, !CatWanted(k.target.cat) ? "left the candidates (its category is off)"
                               : !Revalidate(t, tpos)   ? "gone (failed its re-check through the list)"
                                                        : "left the candidates (its category changed, or not on the game's compass)");
            }
        }
        if (scanned && !k.cycle.empty())
            SyncCycle(false);
        if (!k.picked && (scanned || k.targetMode != mode))
            ChooseTarget(mode, k.targetMode != mode && k.targetMode >= 0 ? "mode changed" : nullptr);
        // NEXT / PREVIOUS (the watch's swipe, the dashboard's buttons): one step round [Auto, marker 1..n], in every mode.
        if (step)
            StepCycle(step, mode, via, now);
    }
    // EVERY FRAME: the target through the list, its position, into tracking space.
    float pos[3] = {};
    bool targetOk = false;
    if (wanted && k.haveTarget)
    {
        targetOk = Revalidate(k.target, pos);
        if (!targetOk)
        {
            if (k.picked)
                DropPick(mode, "gone (failed its re-check through the list)"); // (2026-12-17: a pick -> back to Auto)
            else
            {
                static int logs = 0;
                if (logs++ < 200)
                    BPVR_LOG("compass: target #%d (%s, kind 0x%X) gone (failed its re-check through the list); picking again", k.target.i,
                             CatName(k.target.cat), k.target.kind);
            }
            const int r = RankOf(k.target);
            if (r >= 0)
                k.cands.erase(k.cands.begin() + r);
            k.haveTarget = false;
            // (2026-12-16 evening: Waypoint's re-read of mgr+0x108 here removed -- it was the looked-at marker, not the route)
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
    // (2026-12-17) what the watch's mode line says on Auto: the mode, or Priority with none of its three -- the nearest.
    const char* autoName = wanted && targetOk && mode == 2 && PrioRank(k.target) == 3 ? "Priority: nearest" : ModeName(mode);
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
        // DISTANCE CHECK (2026-12-25, diagnostic; user: the binoculars said 118 m where the wrist compass said 89 m; a 403 m kill at a
        // compass 260 m; 255 m by the binoculars at a compass ~160 m -- the mod's distances run ~1.3-1.6x short). Every 3 s and at
        // each new target: the camera snapshot, the player entity (+0x20, doubles), the marker (M+0x10), its owner (+0x20), the
        // distances from the camera and from the player, and the game's own M+0x1D8 / +0x1DC read now.
        {
            static unsigned long long nextCheck = 0;
            static uintptr_t lastM = 0;
            static int checks = 0;
            const unsigned long long nowMs = GetTickCount64();
            if ((nowMs >= nextCheck || k.target.M != lastM) && checks < 400)
            {
                ++checks;
                nextCheck = nowMs + 3000;
                lastM = k.target.M;
                double pl[3] = {}, ow[3] = {};
                const uintptr_t player = game::ReadGate().localPlayer;
                const bool plOk = player && ReadBytes(player + 0x20, pl, sizeof(pl));
                const bool owOk = k.target.owner >= 0x10000 && ReadBytes(k.target.owner + 0x20, ow, sizeof(ow));
                float g3 = -1.0f, gH = -1.0f, mp[4] = {};
                Read(k.target.M + 0x1D8, &g3);
                Read(k.target.M + 0x1DC, &gH);
                ReadBytes(k.target.M + 0x10, mp, sizeof(mp));
                auto dh = [&](double ax, double ay, double bx, double by) { return std::sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by)); };
                auto d3 = [&](const double a[3], const float b[3]) {
                    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
                };
                const double camD[3] = {cam[0], cam[1], cam[2]};
                BPVR_LOG("compass distance check: target #%d %s%s | camera %.1f %.1f %.1f%s | player %s%.1f %.1f %.1f | marker M+0x10 %.1f %.1f %.1f (w %.3f) | "
                         "owner %s%.1f %.1f %.1f | from the camera: flat %.1f, 3D %.1f m | from the player: flat %.1f, 3D %.1f m | the game's "
                         "M+0x1DC %.1f / +0x1D8 %.1f | shown %.0f m%s",
                         k.target.i, CatName(k.target.cat), k.target.area ? " (area)" : "", cam[0], cam[1], cam[2], haveCam ? "" : " (NOT READ)",
                         plOk ? "" : "(not read) ", pl[0], pl[1], pl[2], mp[0], mp[1], mp[2], mp[3], owOk ? "" : "(none) ", ow[0], ow[1], ow[2],
                         dh(cam[0], cam[1], pos[0], pos[1]), d3(camD, pos), plOk ? dh(pl[0], pl[1], pos[0], pos[1]) : -1.0,
                         plOk ? d3(pl, pos) : -1.0, gH, g3, dist, k.target.area ? " (less the area's radius)" : "");
            }
        }
        const double w[3] = {pos[0], pos[1], pos[2]};
        float tp[3], tq[4];
        // (no camera snapshot: north from the target's point instead, as before -- a target always comes with north)
        if (stereo::WorldToTracking(w, noTurn, tp, tq) && (s.compass.northValid || northAt(pos)))
        {
            s.compass.valid = true;
            vrhud::RigToOpenVrVec(tp, s.compass.target);
            s.compass.distM = dist * kShownDistanceScale; // (the game's shown units)
            // LABELS (2026-12-16 evening; user: "We need a way to limit it to categories"): the category's name; the game's raw
            // kind number only for Other, still unnamed ("Other 0x2C"). (2026-12-17, THE SWIPE CYCLE) a pick adds its place in
            // the swipe order ("Ping 2/5"); Auto has no number (the mode line above it on the watch names the mode).
            char what[40];
            if (k.target.cat == kCatOther)
                snprintf(what, sizeof(what), "%s 0x%X", CatName(k.target.cat), k.target.kind);
            else
                snprintf(what, sizeof(what), "%s", CatName(k.target.cat));
            char place[24] = "";
            if (k.picked)
            {
                const int j = CycleIndexOf(k.target);
                snprintf(place, sizeof(place), " %d/%d", j >= 0 ? j + 1 : 0, static_cast<int>(k.cycle.size()));
            }
            snprintf(s.compass.label, sizeof(s.compass.label), "%s%s%s", what, place, k.target.area ? " (area)" : "");
            snprintf(note, sizeof(note), "%s: %s%s%s, %.0f m", k.picked ? "Picked" : autoName, what, place, k.target.area ? " (area)" : "",
                     dist * kShownDistanceScale);
        }
        else
            snprintf(note, sizeof(note), "%s: %s at %.0f m (no tracking placement: stereo not running)", k.picked ? "Picked" : ModeName(mode),
                     CatName(k.target.cat), dist);
    }
    else if (!k.mgr || !k.okAt)
        snprintf(note, sizeof(note), "%s", k.why);
    else if (k.cands.empty())
        snprintf(note, sizeof(note), "no markers in the categories on (%d candidates, %d in the list)", k.valid, k.entryCount);
    else
        snprintf(note, sizeof(note), "%s", mode == 1 ? "Nearest, held" : mode == 2 ? "ping, beacon, objective; else the nearest" : "nearest marker");
    if (wanted)
    {
        SetCompassNote(note);
        // (2026-12-17) the watch's mode line: "Picked" (amber) while a swiped marker is the target, else the mode's Auto.
        s.compass.picked = k.picked && targetOk;
        snprintf(s.compass.mode, sizeof(s.compass.mode), "%s", s.compass.picked ? "Picked" : autoName);
    }
    if (report)
    {
        char look[112];
        if (k.haveLook)
            snprintf(look, sizeof(look), "#%d %s kind259 %u kind 0x%X at %.0f m", k.look.i, CatName(k.look.cat), k.look.source, k.look.kind, k.look.dist);
        else
            snprintf(look, sizeof(look), "none (%s)", k.lookWhy);
        char cats[320];
        CatCountsText(cats, sizeof(cats), k.catCount);
        BPVR_LOG("hudsrc report: markers: manager %p (%s), count %d of capacity %u, %d candidates (%d used, %d kept, %d on the game's compass), last pass "
                 "%.2f ms over %d frame(s), lock busy %d/s, %d scans thrown away (%d failed in a row); categories (+ = on): %s; looked-at marker %s; "
                 "target %s #%d %s kind 0x%X (%s; picked %s, cycle %d); compass %s, north %s",
                 reinterpret_cast<void*>(k.mgr), k.why, k.entryCount, k.cap, k.valid, k.used, static_cast<int>(k.cands.size()), k.onCompass, k.passMs,
                 k.slices, k.busyLastSec, k.discarded, k.failStreak, cats, look, k.haveTarget ? "" : "none", k.haveTarget ? k.target.i : -1,
                 CatName(k.target.cat), k.target.kind, ModeName(mode), k.picked ? "yes" : "no", static_cast<int>(k.cycle.size()),
                 s.compass.valid ? note : "not valid", s.compass.northValid ? "valid" : "none");
    }
}

// WRITE MARKER LIST (Diagnostics; 2026-12-16 second pass for the open world's thousands -- the first build's list was never
// written: its scan never got past the 1024 cap): a numbered section appended to bpvr_markers.txt in the game folder (written
// on a thread of its own). It runs right after a finished pass (the lock was free), on the game thread: one walk of the whole
// list (a button press; a few ms for thousands). The manager (count, capacity, flags, pending), the looked-at marker mgr+0x108
// (raw and checked; 2026-12-16 evening: NOT the route -- see LookedAtMarker), the heading check; the entries per reason (those
// with neither a world nor a compass style are counted, not listed -- NOT the map's places, which carry styles; none in the
// Erewhon dumps) and the records with a style / an item per widget type; then one line per entry WITH a world or compass style
// (the looked-at one always), at most kListMax: LOOKED-AT, why, M+0x259 (source kind), M+0x25F (flags), M+0x114 (icon),
// M+0x1F0 (place index), the record's styles and item indices, the in-range bytes M+0x181 / +0x195 / +0x1A9 (world / compass /
// map), the kind, position, distances and owner; (2026-12-16 evening) for a candidate its category, desc+0x08 (a per-descriptor
// data id, LIKELY stable across launches: 0x40019701 the beacon) and M+0x25C..+0x25E; raw desc / M bytes and strings for the
// first kDeepLive candidates that are NOT world-map places (the first 100 by index were all places) and the looked-at one;
// summaries per source kind, per category and per descriptor. Names the kinds (enemy, loot, vehicle ...) by comparing dumps.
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
    ReadBytes(HostAddr(kCamSnapshot) + 0x20, fwd, sizeof(fwd));
    Read(HostAddr(kHudHeading), &heading);
    ReadBytes(HostAddr(kNorthAxis), north, sizeof(north));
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
    // The looked-at marker raw: p = [mgr+0x108], M = Resolve(mgr+0x108), its index M+0x1EC.
    uintptr_t lookP = 0;
    Read(mgr + 0x108, &lookP);
    const uintptr_t lookM = Resolve(mgr + 0x108);
    int lookIdx = -1;
    if (lookM >= 0x10000)
        Read(lookM + 0x1EC, &lookIdx);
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
    // (2026-12-16 evening) per category (candidates; kCatSlots: + no compass style): count, on the game's compass, nearest.
    struct CatSum
    {
        int cands = 0, onCompass = 0;
        float nearest = 1e9f;
    };
    CatSum catSums[kCatSlots] = {};
    int whyCount[kWhyCount] = {}, withStyle[kWidgetTypes] = {}, withItem[kWidgetTypes] = {};
    int listed = 0, unlisted = 0, cands = 0, deep = 0, deepSkipped = 0;
    bool lookListed = false;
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
        const bool isLook = own && i == lookIdx && r.h >= 0x10000 && Read(r.h, &M) && M == lookM;
        if (!(own && (r.style[0] != kNoStyle || r.style[1] != kNoStyle)) && !isLook)
            continue; // (counted only: neither a world nor a compass style -- not the map's places, which carry both)
        if (listed >= kListMax && !isLook)
        {
            ++unlisted;
            continue;
        }
        ++listed;
        lookListed = lookListed || isLook;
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
             i, isLook ? " LOOKED-AT" : "", w == kWhyOk ? "ok" : kWhyNames[w], reinterpret_cast<void*>(M), source, flags, icon, place, styles.c_str(), items.c_str(),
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
            // (2026-12-16 evening, markers.md "dump improvements": the category, desc+0x08 -- a per-descriptor data id that may
            // split the places and name enemy / loot types without a heap pointer -- and M+0x25C..+0x25E: +0x25E was 0x11 / 0x10 on
            // places, 0x1A on the beacon)
            uint32_t dataId = 0;
            uint8_t m25c[3] = {};
            const bool idOk = c.desc >= 0x10000 && Read(c.desc + 0x08, &dataId);
            const bool m25cOk = ReadBytes(c.M + 0x25C, m25c, sizeof(m25c));
            Addf(lines, " | cat %s", CatName(c.cat));
            if (idOk)
                Addf(lines, " | id %08X", dataId);
            else
                lines += " | id ?";
            if (m25cOk)
                Addf(lines, " | +0x25C %02X %02X %02X", m25c[0], m25c[1], m25c[2]);
            CatSum& cs = catSums[c.cat < kCatSlots ? c.cat : kCatNoCompass];
            ++cs.cands;
            cs.onCompass += c.onCompass ? 1 : 0;
            cs.nearest = std::min(cs.nearest, c.dist);
            Kind& kd = kinds[c.desc];
            ++kd.count;
            kd.nearest = std::min(kd.nearest, c.dist);
            kd.kind = c.kind;
        }
        lines += "\n";
        // DEEP, for the first kDeepLive candidates that are NOT world-map places (2026-12-16 evening: the first 100 by index were
        // all source-2 places, so nothing deep existed for people, services, the ping or the objectives) and the looked-at one
        // (review N1: up to ~500 guarded reads each, on the game thread under stereo's lock): raw desc+0x00..+0x40,
        // M+0x180..+0x1D3 and +0x258..+0x25F; strings in the desc (two levels) and its style pointers desc+0x80..+0xA8 (one
        // level), at most 6.
        if (!isLook && (w != kWhyOk || c.source == 2 || deep >= kDeepLive))
        {
            deepSkipped += w == kWhyOk ? 1 : 0;
            continue;
        }
        if (!isLook)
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
    Addf(t, "looked-at marker [mgr+0x108] (the marker the camera looks at -- NOT the route; never a target) %p -> M %p (its +0x1EC %d): %s%s\n",
         reinterpret_cast<void*>(lookP), reinterpret_cast<void*>(lookM), lookIdx, k.haveLook ? "passes the checks" : k.lookWhy,
         lookM >= 0x10000 && !lookListed ? " -- NOT at its index in the list" : "");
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
    Addf(t, "\nlisted: the %d entries with a world or compass style (%d candidates)%s", listed, cands, lookListed ? ", the LOOKED-AT one among them" : "");
    if (unlisted)
        Addf(t, " -- %d more with a style NOT listed (over %d)", unlisted, kListMax);
    t += "\ncolumns: #index [LOOKED-AT] why | M | src +0x259, flags +0x25F, icon +0x114, place +0x1F0 | styles rec+0x08 + t*4 (t 0-4, - = none) | items "
         "rec+0x1C + t*4 | in range +0x181 / +0x195 / +0x1A9 | kind desc+0x1C, desc | pos | ours horizontal / 3D vs the game's +0x1DC / +0x1D8 | ON COMPASS | "
         "area radius +0x1D4 | owner | cat (category) | id desc+0x08 | +0x25C +0x25D +0x25E\n";
    t += lines;
    if (deepSkipped)
        Addf(t, "(raw bytes / strings only for the first %d candidates that are not world-map places (+0x259 2) and the looked-at one: %d more without)\n",
             kDeepLive, deepSkipped);
    t += "per source kind +0x259 (listed / candidates / on the game's compass, nearest candidate):\n";
    for (const auto& kv : sources)
        Addf(t, "  %d: %d / %d / %d, nearest %.1f m\n", kv.first, kv.second.listed, kv.second.cands, kv.second.onCompass, kv.second.cands ? kv.second.nearest : 0.0f);
    // (2026-12-16 evening) per category: what the compass and the wrist page may use ("on" = in the categories lit).
    Addf(t, "per category (candidates / on the game's compass, nearest; \"on\" = used%s):\n",
         settings::kVrHudMarkersGameCompass ? ", and only those on the game's compass" : "");
    for (int ci = 0; ci < kCatSlots; ++ci)
        Addf(t, "  %s%s: %d / %d, nearest %.1f m\n", CatName(static_cast<uint8_t>(ci)), CatWanted(static_cast<uint8_t>(ci)) ? " (on)" : "", catSums[ci].cands,
             catSums[ci].onCompass, catSums[ci].cands ? catSums[ci].nearest : 0.0f);
    Addf(t, "per descriptor (%zu, candidates):\n", kinds.size());
    for (const auto& kv : kinds)
        Addf(t, "  desc %p kind 0x%X: %d marker(s), nearest %.1f m\n", reinterpret_cast<void*>(kv.first), kv.second.kind, kv.second.count, kv.second.nearest);
    if (k.haveTarget)
        Addf(t, "compass target: #%d %s kind 0x%X (%s%s)\n", k.target.i, CatName(k.target.cat), k.target.kind, ModeName(settings::kVrHudCompassTarget),
             k.picked ? ", picked" : "");
    AppendFileAsync(ModuleFolder() + "bpvr_markers.txt", std::move(t));
    LogScan("dump scan");
    char lookText[112];
    if (k.haveLook)
        snprintf(lookText, sizeof(lookText), "#%d %s kind259 %u kind 0x%X at %.0f m", k.look.i, CatName(k.look.cat), k.look.source, k.look.kind, k.look.dist);
    else
        snprintf(lookText, sizeof(lookText), "none (%s)", k.lookWhy);
    BPVR_LOG("markers: dump %d written: count %d of capacity %u, %d listed with a world / compass style (%d candidates), %d without a style counted; "
             "looked-at marker %s -> bpvr_markers.txt",
             dump, n, cw & 0x3FFFu, listed + unlisted, cands, whyCount[kWhyNoStyle], lookText);
    BPVR_LOG("markers: heading check: hud %.1f deg, camera atan2(x,y) %.1f deg (axis constant %.3f %.3f %.3f)", heading * 57.29578f, camDeg, north[0], north[1],
             north[2]);
    for (size_t i = 0; i < k.cands.size() && i < 3; ++i)
    {
        const Cand& c = k.cands[i];
        BPVR_LOG("markers: distance check #%d: ours %.1f m (horizontal %.1f), game +0x1D8 %.1f m (+0x1DC %.1f)", c.i, c.dist3, c.dist, c.gameDist3, c.gameDistH);
    }
    (void)now;
}

// ==== WRIST SCREEN (2026-12-16; settings.h kVrHudWrist, vrhud.h Snapshot weapon / status / markers) ====
// User: "We should also add a screen also attached to the wrist that can display other hud elements, such as current items,
// mission objectives, etc on swappable pages of the screen" (research scratchpad trace2/wrist.md with verify.md). The pages that
// can ship with what is read today; each block is filled while its page is ON (not only shown) and `live`, so a page has data the
// moment it is flipped to. NOTHING NEW IS CALLED: the weapon block is AmmoFrame's state (Frame asks AmmoFrame for it while the
// Weapon page is on -- the same reads, and its capacity call once per weapon through GameCalls), the sight / attachment modes /
// stance / speed / aim / vision are game.cpp's atomics (game::WristGameNow), the vehicle vehicle.h's, the markers the compass
// scan's candidates (Frame runs the scan while the Markers page is on). The other weapon slots' records come from the player's
// own weapon component (FindGun's path, without its busy test), so a holstered gun's still read.

// The player's weapon / inventory component: [[entity+0x90] + 8 * u16 [[entity+0xA8]+0x46]] (GRB.exe+20A70D0; game.cpp FindGun's
// path, the component count u16 +0x9A checked). It is also the inventory (wrist.md: GetInventory GRB.exe+214A000 returns it).
uintptr_t PlayerWeaponComp(uintptr_t entity)
{
    uintptr_t desc = 0, comps = 0, comp = 0;
    unsigned short idx = 0xFFFF, count = 0;
    if (!entity || !Read(entity + 0xA8, &desc) || desc < 0x10000 || !Read(desc + 0x46, &idx) || idx == 0xFFFF || !Read(entity + 0x90, &comps) ||
        comps < 0x10000 || !Read(entity + 0x9A, &count) || idx >= count || !Read(comps + 8 * static_cast<uintptr_t>(idx), &comp) || comp < 0x10000)
        return 0;
    return comp;
}

// The other weapon slots: each slot record's rounds in the gun (u8 +0x42) and reserve (u16 +0x40) as last read -- plain values,
// refreshed by the game on a shot or a reserve write (verify2 correction 8: one can lag after an equip). A new component forgets
// them.
struct SlotSeen
{
    bool seen = false;
    int loaded = 0, reserve = 0;
};
SlotSeen g_slotSeen[3];
uintptr_t g_slotSeenComp = 0;

// The game world's north (world +Y, LIKELY -- the compass's) as a tracking-space direction (OpenVR axes) at a world point: the
// same as CompassFrame's northAt, for the Status / Markers pages' facing when the compass watch is off.
bool NorthDir(const float at[3], float out[3])
{
    const float noTurn[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const double p0[3] = {at[0], at[1], at[2]}, p1[3] = {at[0], at[1] + 1.0, at[2]};
    float a[3], aq[4], b[3], bq[4];
    if (!stereo::WorldToTracking(p0, noTurn, a, aq) || !stereo::WorldToTracking(p1, noTurn, b, bq))
        return false;
    const float northRig[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    vrhud::RigToOpenVrVec(northRig, out);
    return true;
}

// After AmmoFrame and CompassFrame (Frame): the three blocks.
void WristFrame(vrhud::Snapshot& s, unsigned long long now, bool weapon, bool status, bool markers, bool report)
{
    if (!weapon && !status && !markers && !report)
        return;
    const game::WristGame g = game::WristGameNow();
    s.status.vision = g.vision; // (the Weapon page shows it too)
    // WEAPON: AmmoFrame's item (valid = a gun noted this frame), its counts / record / capacity; the sight and the attachment
    // slot modes from game.cpp (GunSystemsFrame's reads); the three slot records.
    if (weapon || report)
    {
        const AmmoState& a = g_ammo;
        auto& w = s.weapon;
        w.valid = a.item != 0;
        w.slot = a.recSlot;
        w.countsOk = a.countsOk;
        w.mag = a.mag0;
        w.chamber = a.ch0;
        w.capacity = a.capacity;
        w.reserve = a.reserve;
        w.loaded = a.loaded;
        w.reserveFed = a.reserveFed;
        w.boltPump = a.dataKnown && a.data250 != 0;
        w.sight = w.valid ? g.sight : -1;
        w.attachOk = w.valid && g.attachOk;
        memcpy(w.attach, g.attach, sizeof(w.attach));
        const uintptr_t comp = PlayerWeaponComp(game::ReadGate().localPlayer);
        if (comp != g_slotSeenComp)
        {
            for (SlotSeen& o : g_slotSeen)
                o = SlotSeen{};
            g_slotSeenComp = comp;
        }
        if (comp)
            for (int k = 0; k < 3; ++k)
            {
                uint16_t r = 0;
                uint8_t l = 0;
                if (Read(comp + kSlotRecord[k] + 0x40, &r) && Read(comp + kSlotRecord[k] + 0x42, &l) && r <= 9999)
                {
                    g_slotSeen[k].seen = true;
                    g_slotSeen[k].loaded = l;
                    g_slotSeen[k].reserve = r;
                }
            }
        for (int k = 0; k < 3; ++k)
        {
            w.others[k].seen = g_slotSeen[k].seen;
            w.others[k].loaded = g_slotSeen[k].loaded;
            w.others[k].reserve = g_slotSeen[k].reserve;
        }
    }
    // STATUS: the stance (fresh: REAL CROUCH's read, which game.cpp also runs for this page), speed / aim (the game's last push),
    // the vehicle, the camera's world position and the game's compass heading.
    float cam[4] = {};
    const bool haveCam = (status || markers || report) && ReadCamera(cam);
    if (status || report)
    {
        auto& st = s.status;
        st.stance = g.gait;
        st.speed = g.speedLevel;
        st.aim = g.aimStance;
        st.vehiclePhase = static_cast<int>(vehicle::CurrentPhase());
        st.vehicleType = static_cast<int>(vehicle::CurrentType());
        st.camValid = haveCam;
        if (haveCam)
            memcpy(st.pos, cam, sizeof(st.pos));
        float h = 0.0f;
        st.hudHeadingValid = Read(HostAddr(kHudHeading), &h) && std::isfinite(h);
        st.hudHeadingDeg = st.hudHeadingValid ? h * 57.29578f : 0.0f;
    }
    // NORTH for the pages' facing (vrhud: the headset against it) when the compass didn't set it.
    if ((status || markers) && haveCam && !s.compass.northValid && NorthDir(cam, s.compass.north))
        s.compass.northValid = true;
    // MARKERS: the nearest candidates (k.cands is nearest first; 2026-12-16 evening: the categories on only) with the compass
    // target among them -- the last row when it isn't one of the nearest -- distance and bearing from the camera now.
    if (markers || report)
    {
        const MarkerState& k = g_mk;
        auto& mk = s.markers;
        mk.scanOk = k.mgr && k.okAt;
        mk.total = static_cast<int>(k.cands.size());
        const Cand* rows[vrhud::kWristMarkers] = {};
        int n = 0;
        for (size_t i = 0; i < k.cands.size() && n < vrhud::kWristMarkers; ++i)
            rows[n++] = &k.cands[i];
        if (k.haveTarget)
        {
            bool in = false;
            for (int r = 0; r < n && !in; ++r)
                in = rows[r]->h == k.target.h && rows[r]->M == k.target.M && rows[r]->desc == k.target.desc;
            if (!in)
            {
                if (n == vrhud::kWristMarkers)
                    --n;
                rows[n++] = &k.target;
            }
        }
        mk.n = n;
        for (int r = 0; r < n; ++r)
        {
            const Cand& c = *rows[r];
            auto& m = mk.m[r];
            m.kind = c.kind;
            m.source = c.source;
            m.cat = c.cat; // (2026-12-16 evening: the page names the category; was the looked-at "nav" flag)
            m.onCompass = c.onCompass;
            m.area = c.area;
            m.target = k.haveTarget && c.h == k.target.h && c.M == k.target.M && c.desc == k.target.desc;
            m.dist = c.dist;
            m.bearingDeg = 0.0f;
            if (haveCam)
            {
                const float dx = c.pos[0] - cam[0], dy = c.pos[1] - cam[1];
                m.dist = std::sqrt(dx * dx + dy * dy);
                if (c.area)
                    m.dist = std::max(0.0f, m.dist - c.radius);
                m.bearingDeg = std::atan2(dx, dy) * 57.29578f; // (clockwise from world +Y, north)
            }
            m.dist *= kShownDistanceScale; // (2026-12-25: the game's shown units -- the markers page only displays it)
        }
    }
    if (report)
        BPVR_LOG("hudsrc report: wrist: pages weapon %d status %d markers %d; weapon %s slot %d (component %p, records %d/%d %d/%d %d/%d), sight %d, attachment "
                 "modes %s [%d %d %d %d %d %d %d %d]; stance %d speed %d aim %d vision %d, vehicle phase %d type %d; markers %s, %d rows of %d; north %s",
                 weapon ? 1 : 0, status ? 1 : 0, markers ? 1 : 0, s.weapon.valid ? "valid" : "none", s.weapon.slot, reinterpret_cast<void*>(g_slotSeenComp),
                 g_slotSeen[0].seen ? g_slotSeen[0].loaded : -1, g_slotSeen[0].seen ? g_slotSeen[0].reserve : -1, g_slotSeen[1].seen ? g_slotSeen[1].loaded : -1,
                 g_slotSeen[1].seen ? g_slotSeen[1].reserve : -1, g_slotSeen[2].seen ? g_slotSeen[2].loaded : -1, g_slotSeen[2].seen ? g_slotSeen[2].reserve : -1,
                 g.sight, g.attachOk ? "read" : "unread", g.attach[0], g.attach[1], g.attach[2], g.attach[3], g.attach[4], g.attach[5], g.attach[6], g.attach[7],
                 g.gait, g.speedLevel, g.aimStance, g.vision, s.status.vehiclePhase, s.status.vehicleType, s.markers.scanOk ? "scanned" : "not scanned",
                 s.markers.n, s.markers.total, s.compass.northValid ? "valid" : "none");
    (void)now;
}

// ==== WRITE HUD STORE (Diagnostics; 2026-12-16, wrist screen discovery) ====
// wrist.md "HUD data store as the generic source" with verify.md's correction (its record model was a different heap variable
// type): the store [[GRB.exe+5B5D628]+0x88] (HudStore: the manager's vtable checked) holds one HOLDER per property id at [store] +
// id * 8 (the holder's +8: its notification list); the value V = [holder]. V's layout follows its type, told by its VTABLE (the
// list type GRB.exe+48DC478: +8 ctx, +0x10 the entries, u32 +0x18 count >> 16; its setter allocates a NEW V per set, so V's
// address changes with each set); no name inside V. Per id 0..0xFF (about 0xCD are the game's; the ones past its table are
// whatever follows it): the holder with its first 0x20 bytes, V, V's vtable as GRB.exe+X, V's first 0x40 bytes as qwords, floats
// and ints, the strings V's pointers lead to; per vtable the ids that have it; a diff against the previous dump (the ids whose V
// moved or whose bytes changed, dword by dword). READ ONLY and lock-free: a writer active (store+0xC & 0x7FF00000) delays it a
// frame (up to 30); a value swapped during the walk is only a stale line. User session (wrist.md): dump at full health; fall
// 6-8 m and dump; bandage and dump; cycle the items and dump; track another quest and dump; open and close the map and dump.
constexpr int kStoreIds = 0x100;
struct StoreRow
{
    bool holderOk = false, vOk = false;
    uintptr_t holder = 0, V = 0, vt = 0;
    uint8_t hb[0x20] = {};
    uint8_t vb[0x40] = {};
};

// 1 written, 0 a writer is active (try again next frame), -1 failed (logged).
int WriteHudStore()
{
    static std::vector<StoreRow> prev;
    static int dumps = 0;
    const char* why = "";
    const uintptr_t store = HudStore(&why);
    uint32_t lock = 0;
    uintptr_t slots = 0;
    if (!store || !Read(store + 0xC, &lock) || !Read(store, &slots) || slots < 0x10000)
    {
        BPVR_LOG("hud store: NOT written: %s (store %p, slots %p)", store ? "the store isn't readable" : why, reinterpret_cast<void*>(store),
                 reinterpret_cast<void*>(slots));
        return -1;
    }
    if (lock & 0x7FF00000u)
        return 0;
    std::vector<StoreRow> rows(kStoreIds);
    std::vector<uintptr_t> holders(kStoreIds, 0);
    ReadBytes(slots, holders.data(), sizeof(uintptr_t) * kStoreIds); // (whole when it can; else per id below)
    for (int id = 0; id < kStoreIds; ++id)
    {
        StoreRow& r = rows[id];
        uintptr_t h = holders[id];
        if (!h)
            Read(slots + 8 * static_cast<uintptr_t>(id), &h);
        if (h < 0x10000 || !PagesReadable(h, sizeof(r.hb)) || !ReadBytes(h, r.hb, sizeof(r.hb))) // (review #3: a page check first)
            continue;
        r.holderOk = true;
        r.holder = h;
        memcpy(&r.V, r.hb, sizeof(r.V));
        if (r.V >= 0x10000 && PagesReadable(r.V, sizeof(r.vb)) && ReadBytes(r.V, r.vb, sizeof(r.vb)))
        {
            r.vOk = true;
            memcpy(&r.vt, r.vb, sizeof(r.vt));
        }
    }
    const int dump = ++dumps;
    std::string t;
    SYSTEMTIME st;
    GetLocalTime(&st);
    Addf(t, "\n=== HUD data store, dump %d (%02d:%02d:%02d): HUD manager [GRB.exe+5B5D628] +0x88 = store %p, holders [store] = %p, lock word %08X; "
            "ids 0x00..0x%02X (V = [holder]; V's type = its vtable)\n",
         dump, st.wHour, st.wMinute, st.wSecond, reinterpret_cast<void*>(store), reinterpret_cast<void*>(slots), lock, kStoreIds - 1);
    std::map<uintptr_t, std::string> byVt;
    for (int id = 0; id < kStoreIds; ++id)
    {
        const StoreRow& r = rows[id];
        if (!r.holderOk)
        {
            Addf(t, "id 0x%02X: holder not readable\n", id);
            continue;
        }
        char vt[48];
        if (!r.vOk)
            snprintf(vt, sizeof(vt), "V not readable");
        else if (InImage(r.vt))
            snprintf(vt, sizeof(vt), "V vtable GRB.exe+%llX", static_cast<unsigned long long>(r.vt - Base()));
        else
            snprintf(vt, sizeof(vt), "V +0 %llX (not in GRB.exe)", static_cast<unsigned long long>(r.vt));
        uint64_t hq[4];
        memcpy(hq, r.hb, sizeof(hq));
        Addf(t, "id 0x%02X: holder %p (%llX %llX %llX %llX), V %p, %s\n", id, reinterpret_cast<void*>(r.holder), static_cast<unsigned long long>(hq[0]),
             static_cast<unsigned long long>(hq[1]), static_cast<unsigned long long>(hq[2]), static_cast<unsigned long long>(hq[3]), reinterpret_cast<void*>(r.V), vt);
        if (!r.vOk)
            continue;
        if (InImage(r.vt))
        {
            char idText[8];
            snprintf(idText, sizeof(idText), " 0x%02X", id);
            byVt[r.vt] += idText;
        }
        uint64_t q[8];
        float f[16];
        int32_t d[16];
        memcpy(q, r.vb, sizeof(q));
        memcpy(f, r.vb, sizeof(f));
        memcpy(d, r.vb, sizeof(d));
        Addf(t, "   V qwords:");
        for (int k = 0; k < 8; ++k)
            Addf(t, " +%02X %llX", k * 8, static_cast<unsigned long long>(q[k]));
        Addf(t, "\n   V floats (+0x08..):");
        for (int k = 2; k < 16; ++k)
            Addf(t, " %.4g", f[k]);
        Addf(t, "\n   V ints (+0x08..):");
        for (int k = 2; k < 16; ++k)
            Addf(t, " %d", d[k]);
        t += "\n";
        std::string strs;
        for (int k = 1; k < 8; ++k)
        {
            char s[48];
            if (q[k] >= 0x10000 && q[k] < 0x7FF000000000ull && !(q[k] & 7) && !InImage(static_cast<uintptr_t>(q[k])) && ReadStr(static_cast<uintptr_t>(q[k]), s, sizeof(s)))
                Addf(strs, " +%02X -> '%s'", k * 8, s);
        }
        if (!strs.empty())
            Addf(t, "   strings:%s\n", strs.c_str());
    }
    t += "per V vtable (the value types):\n";
    for (const auto& v : byVt)
        Addf(t, "  GRB.exe+%llX:%s\n", static_cast<unsigned long long>(v.first - Base()), v.second.c_str());
    // THE DIFF: per id, V moved (a new value set) and / or V's dwords changed (+0x08.., as float and int).
    if (prev.size() == rows.size())
    {
        int changed = 0;
        std::string logList;
        for (int id = 0; id < kStoreIds; ++id)
        {
            const StoreRow &a = prev[id], &b = rows[id];
            if (a.holderOk != b.holderOk || a.vOk != b.vOk)
            {
                ++changed;
                Addf(t, "diff id 0x%02X: readable %d/%d -> %d/%d\n", id, a.holderOk, a.vOk, b.holderOk, b.vOk);
                continue;
            }
            if (!b.vOk)
                continue;
            std::string bytes;
            int nd = 0;
            for (int k = 2; k < 16; ++k)
            {
                uint32_t x = 0, y = 0;
                memcpy(&x, a.vb + 4 * k, 4);
                memcpy(&y, b.vb + 4 * k, 4);
                if (x == y)
                    continue;
                float fx = 0.0f, fy = 0.0f;
                memcpy(&fx, &x, 4);
                memcpy(&fy, &y, 4);
                if (nd++ < 6)
                    Addf(bytes, " +%02X %08X->%08X (%.4g->%.4g, %d->%d)", 4 * k, x, y, fx, fy, static_cast<int32_t>(x), static_cast<int32_t>(y));
            }
            if (!nd && a.V == b.V)
                continue;
            ++changed;
            Addf(t, "diff id 0x%02X:%s%s%s\n", id, a.V != b.V ? " V moved (set)" : "", bytes.c_str(), nd > 6 ? " ..." : "");
            if (changed <= 16)
                Addf(logList, "%s0x%02X%s", logList.empty() ? "" : " ", id, a.V != b.V ? "*" : "");
        }
        Addf(t, "diff vs dump %d: %d id(s) changed\n", dump - 1, changed);
        BPVR_LOG("hud store: dump %d vs %d: %d id(s) changed%s%s (* = a new value set) -> bpvr_hud_store.txt", dump, dump - 1, changed, changed ? ": " : "",
                 logList.c_str());
    }
    else
        BPVR_LOG("hud store: dump %d written -> bpvr_hud_store.txt (the first: the next press logs what changed)", dump);
    prev = rows;
    AppendFileAsync(ModuleFolder() + "bpvr_hud_store.txt", std::move(t));
    return 1;
}

// ==== WRITE INVENTORY (Diagnostics; 2026-12-16, wrist screen discovery) ====
// wrist.md "Quick items: the inventory IS the weapon component" (static reading of GRB.exe+214A000 / +214C500 / +214C2F0 /
// +214A1C0; verify: plausible): comp = PlayerWeaponComp; the item list at comp+0x24 (an 8-byte pointer at that odd offset, as
// decompiled) with its u16 count at +0x2E -- each entry a handle, item = [h] while [h+0xC] < 0; the category getter item vt+0xA0
// (8 = none) -- DECODED FROM ITS CODE BYTES, never called (read only, as the mod reads GetStance's call bytes): "B8 imm32 C3" a
// constant, "33 C0 C3" zero, "8B 41 d8 C3" / "8B 81 d32 C3" an int field, "0F B6 / 0F B7 41 d8 C3" a byte / word field; the
// d-pad cycles' test vt+0x1D8 (its bytes); the equipped item per category = byte comp+0x16D != 0 && cat < u16 comp+0x182 ->
// h = [[comp+0x178] + cat * 8]; the lock comp+0x74 (readers low 20 bits, a writer 0x7FF00000). Per item: handle, vtable GRB.exe+X,
// the category, vt+0x1D8, +0x00..+0x1F8 as qwords, the strings two pointer levels deep, and the data object Resolve(item+0xA0)
// (what the HUD's selected-item property 0xA8 points at) with its own qwords and strings. Lock-free: a writer active delays it a
// frame (up to 30); the list's pointer / count / lock re-read after the copy. Diff against the previous dump: items added /
// gone, each kept item's changed qwords, the category table. User session: dump; use a bandage; dump; cycle d-pad left / right;
// dump -- names the categories, the count field and any name string.
constexpr int kInvMaxItems = 160, kInvItemBytes = 0x200;
struct InvItem
{
    uintptr_t h = 0, item = 0, vt = 0, data = 0;
    uint8_t b[kInvItemBytes] = {};
    bool ok = false;
};

// A getter's code bytes decoded (read only): its value for this object when it is a constant or a plain field read.
bool DecodeGetter(const uint8_t* c, uintptr_t obj, char* out, size_t n, long long* value)
{
    auto field = [&](uint32_t off, int size, const char* what) {
        uint32_t v32 = 0;
        uint16_t v16 = 0;
        uint8_t v8 = 0;
        bool ok = false;
        if (size == 4)
            ok = Read(obj + off, &v32);
        else if (size == 2 && (ok = Read(obj + off, &v16)))
            v32 = v16;
        else if (size == 1 && (ok = Read(obj + off, &v8)))
            v32 = v8;
        *value = ok ? static_cast<long long>(static_cast<int32_t>(v32)) : -1;
        snprintf(out, n, "%s +0x%X = %s", what, off, ok ? std::to_string(*value).c_str() : "?");
        return ok;
    };
    if (c[0] == 0xB8 && c[5] == 0xC3)
    {
        int32_t imm = 0;
        memcpy(&imm, c + 1, 4);
        *value = imm;
        snprintf(out, n, "constant %d", imm);
        return true;
    }
    if (c[0] == 0x33 && c[1] == 0xC0 && c[2] == 0xC3)
    {
        *value = 0;
        snprintf(out, n, "constant 0");
        return true;
    }
    if (c[0] == 0x8B && c[1] == 0x41 && c[3] == 0xC3)
        return field(c[2], 4, "int field");
    if (c[0] == 0x8B && c[1] == 0x81 && c[6] == 0xC3)
    {
        uint32_t d = 0;
        memcpy(&d, c + 2, 4);
        return field(d, 4, "int field");
    }
    if (c[0] == 0x0F && (c[1] == 0xB6 || c[1] == 0xB7) && c[2] == 0x41 && c[4] == 0xC3)
        return field(c[3], c[1] == 0xB6 ? 1 : 2, c[1] == 0xB6 ? "byte field" : "word field");
    *value = -1;
    snprintf(out, n, "not decoded");
    return false;
}

// The 16 code bytes of a vtable slot's function (read only), as hex; fn = the function (0: not inside GRB.exe).
std::string CodeBytes(uintptr_t vt, uintptr_t slot, uint8_t code[16], uintptr_t* fn)
{
    *fn = 0;
    memset(code, 0, 16);
    uintptr_t f = 0;
    if (!InImage(vt) || !Read(vt + slot, &f) || !InImage(f) || !ReadBytes(f, code, 16))
        return "not readable";
    *fn = f;
    std::string s;
    Addf(s, "GRB.exe+%llX [", static_cast<unsigned long long>(f - Base()));
    for (int k = 0; k < 16; ++k)
        Addf(s, "%s%02X", k ? " " : "", code[k]);
    s += "]";
    return s;
}

// The strings an object's qwords lead to, two pointer levels deep (level 2: the first 0x40 bytes behind each level-1 pointer),
// within a time budget (a pointer-like value that isn't mapped faults once per probe: SEH, but not free).
void ObjectStrings(std::string& t, const uint8_t* bytes, int size, long long since)
{
    std::string line;
    int found = 0;
    auto ptrLike = [](uint64_t p) { return p >= 0x10000 && p < 0x7FF000000000ull && !(p & 7) && !InImage(static_cast<uintptr_t>(p)); };
    for (int o = 0; o + 8 <= size && found < 24; o += 8)
    {
        uint64_t p = 0;
        memcpy(&p, bytes + o, 8);
        if (!ptrLike(p))
            continue;
        if (perf::ToMs(perf::Now() - since) > 50.0) // (50 ms for every probe of the dump together)
        {
            line += " (cut short: the time budget)";
            break;
        }
        char s[48];
        if (ReadStr(static_cast<uintptr_t>(p), s, sizeof(s)))
        {
            Addf(line, " +%X -> '%s';", o, s);
            ++found;
            continue;
        }
        uint64_t q[8];
        if (!PagesReadable(static_cast<uintptr_t>(p), sizeof(q)) || !ReadBytes(static_cast<uintptr_t>(p), q, sizeof(q)))
            continue;
        for (int k = 0; k < 8 && found < 24; ++k)
            if (ptrLike(q[k]) && ReadStr(static_cast<uintptr_t>(q[k]), s, sizeof(s)))
            {
                Addf(line, " +%X -> +%X -> '%s';", o, k * 8, s);
                ++found;
            }
    }
    if (!line.empty())
        t += "   strings:" + line + "\n"; // (not Addf: up to 24 strings run past its 768-character buffer)
}

void QwordLines(std::string& t, const uint8_t* b, int size, const char* indent)
{
    for (int o = 0; o < size; o += 0x20)
    {
        Addf(t, "%s+%03X:", indent, o);
        for (int k = 0; k < 4 && o + 8 * k + 8 <= size; ++k)
        {
            uint64_t q = 0;
            memcpy(&q, b + o + 8 * k, 8);
            Addf(t, " %016llX", static_cast<unsigned long long>(q));
        }
        t += "\n";
    }
}

// 1 written, 0 a writer is active / the list moved (try again next frame), -1 failed (logged).
int WriteInventory()
{
    static std::map<uintptr_t, std::vector<uint8_t>> prevItems;
    static std::vector<uintptr_t> prevCats;
    static int dumps = 0;
    const uintptr_t entity = game::ReadGate().localPlayer;
    const uintptr_t comp = PlayerWeaponComp(entity);
    uint32_t lock = 0, lock2 = 0;
    uintptr_t arr = 0, arr2 = 0, compVt = 0;
    uint16_t count = 0, count2 = 0;
    if (!comp || !Read(comp, &compVt) || !Read(comp + 0x74, &lock) || !Read(comp + 0x24, &arr) || !Read(comp + 0x2E, &count))
    {
        BPVR_LOG("inventory: NOT written: no weapon / inventory component (player %p, component %p)", reinterpret_cast<void*>(entity), reinterpret_cast<void*>(comp));
        return -1;
    }
    if (lock & 0x7FF00000u)
        return 0;
    const int n = std::min<int>(count, kInvMaxItems);
    std::vector<uintptr_t> handles(static_cast<size_t>(n), 0);
    if (n && (arr < 0x10000 || !ReadBytes(arr, handles.data(), sizeof(uintptr_t) * static_cast<size_t>(n))))
    {
        BPVR_LOG("inventory: NOT written: the item list isn't readable (component %p, list +0x24 %p, count +0x2E %u)", reinterpret_cast<void*>(comp),
                 reinterpret_cast<void*>(arr), count);
        return -1;
    }
    if (!Read(comp + 0x74, &lock2) || (lock2 & 0x7FF00000u) || !Read(comp + 0x24, &arr2) || arr2 != arr || !Read(comp + 0x2E, &count2) || count2 != count)
        return 0;
    // The items (their bytes now; the strings after, within the budget).
    std::vector<InvItem> items(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
    {
        InvItem& it = items[i];
        it.h = handles[i];
        int tag = 0;
        if (it.h < 0x10000 || !Read(it.h + 0xC, &tag) || tag >= 0 || !Read(it.h, &it.item) || it.item < 0x10000 || !ReadBytes(it.item, it.b, sizeof(it.b)))
            continue;
        it.ok = true;
        memcpy(&it.vt, it.b, sizeof(it.vt));
        it.data = Resolve(it.item + 0xA0);
    }
    // The equipped item per category (comp+0x158's table).
    uint8_t catOn = 0;
    uint16_t catCount = 0;
    uintptr_t catArr = 0;
    std::vector<uintptr_t> cats;
    if (Read(comp + 0x16D, &catOn) && Read(comp + 0x182, &catCount) && Read(comp + 0x178, &catArr) && catOn && catArr >= 0x10000)
        for (int c = 0; c < std::min<int>(catCount, 32); ++c)
        {
            uintptr_t h = 0, item = 0;
            int tag = 0;
            if (Read(catArr + 8 * static_cast<uintptr_t>(c), &h) && h >= 0x10000 && Read(h + 0xC, &tag) && tag < 0)
                Read(h, &item);
            cats.push_back(item);
        }
    const int dump = ++dumps;
    const long long probesFrom = perf::Now(); // (ObjectStrings: 50 ms for every string probe of this dump)
    std::string t;
    SYSTEMTIME st;
    GetLocalTime(&st);
    Addf(t, "\n=== Inventory, dump %d (%02d:%02d:%02d): player %p, weapon / inventory component %p (vtable %s%llX), lock +0x74 %08X, item list +0x24 %p, "
            "count +0x2E %u%s\n",
         dump, st.wHour, st.wMinute, st.wSecond, reinterpret_cast<void*>(entity), reinterpret_cast<void*>(comp), InImage(compVt) ? "GRB.exe+" : "",
         static_cast<unsigned long long>(InImage(compVt) ? compVt - Base() : compVt), lock, reinterpret_cast<void*>(arr), count,
         count > kInvMaxItems ? " (only the first 160 listed)" : "");
    {
        std::vector<uint8_t> cb(0x400);
        if (ReadBytes(comp, cb.data(), cb.size()))
        {
            t += "component +0x000..+0x3F8:\n";
            QwordLines(t, cb.data(), static_cast<int>(cb.size()), "  ");
        }
    }
    Addf(t, "equipped per category (byte +0x16D %u, u16 +0x182 %u, table +0x178 %p):", catOn, catCount, reinterpret_cast<void*>(catArr));
    for (size_t c = 0; c < cats.size(); ++c)
    {
        int at = -1;
        for (int i = 0; i < n && at < 0; ++i)
            if (items[i].ok && items[i].item == cats[c])
                at = i;
        Addf(t, " [%zu] %p%s", c, reinterpret_cast<void*>(cats[c]), at >= 0 ? (" = item #" + std::to_string(at)).c_str() : "");
    }
    t += "\n";
    for (int i = 0; i < n; ++i)
    {
        const InvItem& it = items[i];
        if (!it.ok)
        {
            Addf(t, "item #%d: handle %p doesn't resolve\n", i, reinterpret_cast<void*>(it.h));
            continue;
        }
        uint8_t code[16];
        uintptr_t fn = 0;
        const std::string catBytes = CodeBytes(it.vt, 0xA0, code, &fn);
        char cat[64] = "not readable";
        long long catValue = -1;
        if (fn)
            DecodeGetter(code, it.item, cat, sizeof(cat), &catValue);
        uint8_t code2[16];
        uintptr_t fn2 = 0;
        const std::string d8Bytes = CodeBytes(it.vt, 0x1D8, code2, &fn2);
        int equippedAs = -1;
        for (size_t c = 0; c < cats.size() && equippedAs < 0; ++c)
            if (cats[c] == it.item)
                equippedAs = static_cast<int>(c);
        Addf(t, "item #%d: handle %p -> %p, vtable %s%llX%s; category (vt+0xA0) %s -> %s; vt+0x1D8 %s\n", i, reinterpret_cast<void*>(it.h),
             reinterpret_cast<void*>(it.item), InImage(it.vt) ? "GRB.exe+" : "", static_cast<unsigned long long>(InImage(it.vt) ? it.vt - Base() : it.vt),
             equippedAs >= 0 ? (", EQUIPPED as category " + std::to_string(equippedAs)).c_str() : "", catBytes.c_str(), cat, d8Bytes.c_str());
        QwordLines(t, it.b, kInvItemBytes, "   ");
        ObjectStrings(t, it.b, kInvItemBytes, probesFrom);
        if (it.data)
        {
            uint8_t db[0x80] = {};
            uintptr_t dvt = 0;
            if (ReadBytes(it.data, db, sizeof(db)))
            {
                memcpy(&dvt, db, sizeof(dvt));
                Addf(t, "   data Resolve(+0xA0) %p, vtable %s%llX:\n", reinterpret_cast<void*>(it.data), InImage(dvt) ? "GRB.exe+" : "",
                     static_cast<unsigned long long>(InImage(dvt) ? dvt - Base() : dvt));
                QwordLines(t, db, sizeof(db), "     ");
                ObjectStrings(t, db, sizeof(db), probesFrom);
            }
        }
    }
    // THE DIFF: items added / gone, each kept item's changed qwords (up to 8), the category table.
    std::string logLine;
    if (dumps > 1)
    {
        int added = 0, gone = 0, changed = 0;
        std::map<uintptr_t, bool> now;
        for (const InvItem& it : items)
            if (it.ok)
                now[it.item] = true;
        for (const auto& p : prevItems)
            if (!now.count(p.first))
            {
                ++gone;
                Addf(t, "diff: item %p gone\n", reinterpret_cast<void*>(p.first));
            }
        for (int i = 0; i < n; ++i)
        {
            const InvItem& it = items[i];
            if (!it.ok)
                continue;
            const auto p = prevItems.find(it.item);
            if (p == prevItems.end())
            {
                ++added;
                Addf(t, "diff: item #%d %p new\n", i, reinterpret_cast<void*>(it.item));
                continue;
            }
            std::string q;
            int nq = 0;
            for (int o = 0; o < kInvItemBytes; o += 8)
            {
                uint64_t a = 0, b = 0;
                memcpy(&a, p->second.data() + o, 8);
                memcpy(&b, it.b + o, 8);
                if (a != b && nq++ < 8)
                    Addf(q, " +%03X %llX->%llX", o, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
            }
            if (nq)
            {
                ++changed;
                Addf(t, "diff: item #%d %p:%s%s\n", i, reinterpret_cast<void*>(it.item), q.c_str(), nq > 8 ? " ..." : "");
            }
        }
        if (cats != prevCats)
            t += "diff: the equipped-per-category table changed\n";
        Addf(t, "diff vs dump %d: %d new, %d gone, %d changed%s\n", dump - 1, added, gone, changed, cats != prevCats ? ", the category table changed" : "");
        Addf(logLine, "; vs dump %d: %d new, %d gone, %d changed%s", dump - 1, added, gone, changed, cats != prevCats ? ", the category table changed" : "");
    }
    BPVR_LOG("inventory: dump %d written: component %p, %u items (list %p), %zu categories%s -> bpvr_inventory.txt", dump, reinterpret_cast<void*>(comp), count,
             reinterpret_cast<void*>(arr), cats.size(), logLine.c_str());
    prevItems.clear();
    for (const InvItem& it : items)
        if (it.ok)
            prevItems[it.item].assign(it.b, it.b + kInvItemBytes);
    prevCats = cats;
    AppendFileAsync(ModuleFolder() + "bpvr_inventory.txt", std::move(t));
    return 1;
}

// ==== GAME HUD OPTION ROWS (2026-12-16 evening; hudoptions.md with verify.md's corrections) ====
// User: "You can also check the game's interface settings, which lists out the hud elements available to off, dynamic, or
// always". The 19:49-19:51 dumps (Off in Erewhon, Off outside, Full outside), decoded against the game's own setters and getters:
// a row's byte +0x00 is its element's "shown" now and +0x01 its "dynamic" -- the menu's 3-way choice is shown = (choice != Off),
// dynamic = (choice == Dynamic), as the game's own settings snapshot reads it (GRB.exe+2D63BDC) -- and the five preset words +0x10
// hold what each preset sets (ApplyPreset GRB.exe+25DCB30; 0 = Full, 4 = Custom: the slot the per-element options write; presets
// 1-3 unnamed yet; no preset uses Dynamic). Rows 32 / 51 / 95 / 154 are skipped by ApplyPreset (their own options and game
// state). The row index IS the game's HUD element id (it can't name itself: no ids, no loc text in a row), so the names come
// from the user test: "HUD option watch (log)" while switching the Interface elements one at a time.
// READ ONLY: nothing is hidden, nothing is written (a later "hide the game's <element>" would call the game's own setter).
struct GameHudRow
{
    uint8_t vis = 0, dyn = 0;                 // +0x00 / +0x01: now
    uint32_t enumA = 0, enumB = 0, extra = 0; // +0x04 / +0x08 / +0x0C
    uint16_t word[5] = {};                    // +0x10: per preset L 0..4, low byte shown, high byte dynamic
    uint32_t presetExtra[5] = {};             // +0x2C: per preset 'extra'
};
struct GameHudOptions
{
    uintptr_t mgr = 0;
    uint32_t preset = 0, mid = 0, preset2 = 0; // [mgr+0x38] the current preset, [+0x3C] (2 at construction), [+0x40] the second preset
    GameHudRow rows[kHudOptionRowCount];
};

// The HUD manager's rows, decoded; raw (optional) = the 168 x 0x40 bytes as read. False: no manager now (loading) -- its
// vtable checked, its pages checked before the 10.7 KB read.
bool ReadGameHudRows(GameHudOptions* out, std::vector<uint8_t>* raw = nullptr)
{
    uintptr_t hm = 0, vt = 0;
    std::vector<uint8_t> local;
    std::vector<uint8_t>& b = raw ? *raw : local;
    b.resize(static_cast<size_t>(kHudOptionRowCount) * kHudOptionRowSize);
    if (!Read(HostAddr(kHudMgrGlobal), &hm) || hm < 0x10000 || (hm & 7) || !PagesReadable(hm, kHudOptionRows + b.size()) || !Read(hm, &vt) ||
        vt != HostAddr(kHudMgrVtable) || !ReadBytes(hm + kHudOptionRows, b.data(), b.size()))
        return false;
    out->mgr = hm;
    out->preset = out->mid = out->preset2 = 0xFFFFFFFFu;
    Read(hm + kHudMgrPreset, &out->preset);
    Read(hm + 0x3C, &out->mid);
    Read(hm + kHudMgrPreset2, &out->preset2);
    for (int r = 0; r < kHudOptionRowCount; ++r)
    {
        const uint8_t* p = b.data() + static_cast<size_t>(r) * kHudOptionRowSize;
        GameHudRow& g = out->rows[r];
        g.vis = p[kHudRowVisible];
        g.dyn = p[kHudRowDynamic];
        memcpy(&g.enumA, p + kHudRowEnumA, sizeof(g.enumA));
        memcpy(&g.enumB, p + kHudRowEnumB, sizeof(g.enumB));
        memcpy(&g.extra, p + kHudRowExtra, sizeof(g.extra));
        memcpy(g.word, p + kHudRowPresetWords, sizeof(g.word));
        memcpy(g.presetExtra, p + kHudRowPresetExtra, sizeof(g.presetExtra));
    }
    return true;
}

// The menu's words for a row's state, as the game's settings snapshot decides them: not shown = Off, else dynamic = Dynamic.
const char* HudMode(uint8_t vis, uint8_t dyn) { return !vis ? "Off" : dyn ? "Dynamic" : "Always"; }
char HudModeChar(uint16_t word) { return !(word & 0xFF) ? '-' : (word >> 8) ? 'D' : 'A'; }
const char* HudPresetName(uint32_t L) { return L == 0 ? "Full" : L == 4 ? "Custom" : L <= 3 ? "unnamed" : "?"; }
// The enum hashes' index (the game's index <-> hash tables GRB.exe+2B3D730 / +2B3D970), -1 = not one of them.
int HudEnumIndex(uint32_t h, bool b)
{
    static const uint32_t kA[4] = {0x5BFDEEE6u, 0x57E0569Eu, 0x57CD4CCDu, 0x571081CFu}; // index 0 = the default
    static const uint32_t kB[4] = {0x5FD5373Au, 0x596654E0u, 0x55794360u, 0x54D75741u}; // index 1 = the default
    for (int i = 0; i < 4; ++i)
        if ((b ? kB : kA)[i] == h)
            return i;
    return -1;
}
std::string HudEnumText(uint32_t h, bool b)
{
    const int i = HudEnumIndex(h, b);
    char s[16];
    if (i >= 0)
        snprintf(s, sizeof(s), "%d", i);
    else
        snprintf(s, sizeof(s), "?%08X", h);
    return s;
}
// What the decoder knows of a row beyond its fields (hudoptions.md; the rows that carry their own logic).
const char* HudRowNote(int r)
{
    switch (r)
    {
    case 32: return " [not in the presets; = row 95 OR row 154 (GRB.exe+25DC85B), style enums]";
    case 51:
    case 95:
    case 154: return " [not in the presets: its own option / game state]";
    case 96: return " [its own option]";
    case 118: return " [option 0 = automatic (game state)]";
    case 141:
    case 142:
    case 143: return " [its option is the extra value]";
    }
    return "";
}
// One row decoded: "row 100: Off     presets AAAA- (custom word 0000), enum A 0, enum B 1, extra 0 (per preset 0 0 0 0 0)".
std::string HudRowLine(int r, const GameHudRow& g)
{
    char pat[6];
    for (int L = 0; L < 5; ++L)
        pat[L] = HudModeChar(g.word[L]);
    pat[5] = 0;
    std::string s;
    Addf(s, "row %3d: %-7s presets %s (custom word %04X), enum A %s, enum B %s, extra %u (per preset %u %u %u %u %u)%s", r, HudMode(g.vis, g.dyn), pat, g.word[4],
         HudEnumText(g.enumA, false).c_str(), HudEnumText(g.enumB, true).c_str(), g.extra, g.presetExtra[0], g.presetExtra[1], g.presetExtra[2],
         g.presetExtra[3], g.presetExtra[4], HudRowNote(r));
    return s;
}
// One row's change between two reads, decoded ("" = none): "row 100 Off->Always (custom word 0000->0001)".
std::string HudRowChange(int r, const GameHudRow& a, const GameHudRow& b)
{
    std::string s;
    if (a.vis != b.vis || a.dyn != b.dyn)
        Addf(s, " %s->%s", HudMode(a.vis, a.dyn), HudMode(b.vis, b.dyn));
    for (int L = 0; L < 5; ++L)
        if (a.word[L] != b.word[L])
        {
            if (L == 4)
                Addf(s, " (custom word %04X->%04X)", a.word[L], b.word[L]);
            else
                Addf(s, " (preset %d word %04X->%04X)", L, a.word[L], b.word[L]);
        }
    if (a.extra != b.extra)
        Addf(s, " extra %u->%u", a.extra, b.extra);
    if (memcmp(a.presetExtra, b.presetExtra, sizeof(a.presetExtra)) != 0)
        Addf(s, " (per-preset extra %u %u %u %u %u)", b.presetExtra[0], b.presetExtra[1], b.presetExtra[2], b.presetExtra[3], b.presetExtra[4]);
    if (a.enumA != b.enumA)
        Addf(s, " enum A %s->%s", HudEnumText(a.enumA, false).c_str(), HudEnumText(b.enumA, false).c_str());
    if (a.enumB != b.enumB)
        Addf(s, " enum B %s->%s", HudEnumText(a.enumB, true).c_str(), HudEnumText(b.enumB, true).c_str());
    if (s.empty())
        return s;
    char head[16];
    snprintf(head, sizeof(head), "row %d", r);
    return head + s;
}
void HudModeCounts(const GameHudOptions& o, int* always, int* dynamic, int* off)
{
    *always = *dynamic = *off = 0;
    for (const GameHudRow& g : o.rows)
        ++*(!g.vis ? off : g.dyn ? dynamic : always);
}

// ==== WRITE HUD OPTION ROWS (Diagnostics) ====
// A numbered dump of the HUD manager's 168 per-element option rows ([GRB.exe+5B5D628]+0xC0, 0x40 bytes each) appended to
// bpvr_hud_options.txt, and the diff against the previous dump logged: turn one of the game's HUD options off between two
// dumps -> its row (for a later "Hide the game's <element>" that flips the game's own option; nothing is written now).
// (2026-12-16 evening, hudoptions.md) Each dump also has one decoded line per row (Always / Dynamic / Off now, the five presets'
// pattern, the custom word, the enums, the extra value) under a header with the presets [+0x38] / [+0x3C] / [+0x40], and the
// diff decoded too: every changed row in the file (the 19:51 dump's raw diff stopped at 12 rows), up to 12 in the log line.
void WriteHudOptions()
{
    static std::vector<uint8_t> prev;
    static GameHudOptions prevDec, cur; // (static: ~8 KB each, kept off the game thread's stack; the game thread only)
    static int dumps = 0;
    uintptr_t store = 0;
    std::vector<uint8_t> rows;
    if (!ReadGameHudRows(&cur, &rows))
    {
        uintptr_t hm = 0, vt = 0;
        if (Read(HostAddr(kHudMgrGlobal), &hm) && hm >= 0x10000 && PagesReadable(hm, 8))
            Read(hm, &vt);
        BPVR_LOG("hud options: NOT written: the HUD manager [GRB.exe+5B5D628] %p isn't readable (vtable %p, expected GRB.exe+4876A80)", reinterpret_cast<void*>(hm),
                 reinterpret_cast<void*>(vt));
        return;
    }
    const uintptr_t hm = cur.mgr;
    Read(hm + 0x88, &store);
    const int dump = ++dumps;
    std::string t;
    SYSTEMTIME st;
    GetLocalTime(&st);
    int nA = 0, nD = 0, nO = 0;
    HudModeCounts(cur, &nA, &nD, &nO);
    Addf(t, "\n=== HUD option rows, dump %d (%02d:%02d:%02d): HUD manager %p +0xC0, %d rows x 0x%X bytes; option store [+0x88] %p\n", dump, st.wHour, st.wMinute,
         st.wSecond, reinterpret_cast<void*>(hm), kHudOptionRowCount, kHudOptionRowSize, reinterpret_cast<void*>(store));
    Addf(t, "preset [+0x38] %u (%s), [+0x3C] %u, second preset [+0x40] %u; now %d Always, %d Dynamic, %d Off\n", cur.preset, HudPresetName(cur.preset), cur.mid,
         cur.preset2, nA, nD, nO);
    for (int r = 0; r < kHudOptionRowCount; ++r)
    {
        Addf(t, "row %3d (+0x%04X):", r, static_cast<unsigned>(kHudOptionRows + r * kHudOptionRowSize));
        for (int b = 0; b < kHudOptionRowSize; ++b)
            Addf(t, "%s%02X", (b % 8) ? " " : "  ", rows[static_cast<size_t>(r) * kHudOptionRowSize + b]);
        t += "\n";
    }
    t += "decoded (now: Always / Dynamic / Off; presets 0-4 = Full, 1, 2, 3, Custom: A Always, D Dynamic, - Off; enum = index, ?hash = unknown):\n";
    for (int r = 0; r < kHudOptionRowCount; ++r)
        t += HudRowLine(r, cur.rows[r]) + "\n";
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
            Addf(detail, "%srow %d%s", detail.empty() ? "" : "; ", r, bytes.c_str()); // (every row in the file)
        }
        Addf(t, "diff vs dump %d (bytes): %d row(s) changed", dump - 1, changedRows);
        t += changedRows ? ": " + detail + "\n" : std::string("\n");
        // The decoded diff: the preset, then each row's change.
        std::string dec, logDec;
        int decRows = 0;
        if (cur.preset != prevDec.preset)
            Addf(dec, "; preset %u (%s) -> %u (%s)", prevDec.preset, HudPresetName(prevDec.preset), cur.preset, HudPresetName(cur.preset));
        if (cur.preset2 != prevDec.preset2)
            Addf(dec, "; second preset [+0x40] %u -> %u", prevDec.preset2, cur.preset2);
        logDec = dec;
        for (int r = 0; r < kHudOptionRowCount; ++r)
        {
            const std::string c = HudRowChange(r, prevDec.rows[r], cur.rows[r]);
            if (c.empty())
                continue;
            dec += "; " + c;
            if (decRows++ < 12)
                logDec += "; " + c;
        }
        if (decRows > 12)
            Addf(logDec, "; +%d more row(s) in bpvr_hud_options.txt", decRows - 12);
        Addf(t, "diff vs dump %d (decoded): %d row(s)%s\n", dump - 1, decRows, dec.c_str());
        if (logDec.size() > 1800)
            logDec = logDec.substr(0, 1800) + " ...";
        BPVR_LOG("hud options: dump %d vs %d: preset %u (%s), %d row%s changed%s", dump, dump - 1, cur.preset, HudPresetName(cur.preset), decRows, decRows == 1 ? "" : "s",
                 logDec.c_str());
    }
    else
        BPVR_LOG("hud options: dump %d written (the first: the next press logs what changed): preset %u (%s), %d Always, %d Dynamic, %d Off", dump, cur.preset,
                 HudPresetName(cur.preset), nA, nD, nO);
    prev = rows;
    prevDec = cur;
    AppendFileAsync(ModuleFolder() + "bpvr_hud_options.txt", std::move(t));
}

// ==== HUD OPTION WATCH (settings::kHudOptionWatch, Diagnostics; 2026-12-16 evening, hudoptions.md (c)) ====
// So the user can name the rows: every 250 ms while on -- menus included (Frame runs behind the back menu and on menu pages:
// "hud scale: off, back menu open") -- the rows are read and compared with the last read: shown / dynamic (as Always / Dynamic /
// Off), the extra value, the five preset words, the enums and the presets [mgr+0x38] / [+0x40]. Each change is logged decoded:
// "hud options watch: preset 4 (Custom); row 100 Off->Always (custom word 0000->0001)". Switching the Interface elements one at a
// time then gives one line per element (unless the game applies them only when the page closes: then all at once). Read only;
// 600 lines a session, 16 rows a line.
void HudOptionWatch(unsigned long long now)
{
    static bool have = false, failLogged = false;
    static unsigned long long nextAt = 0;
    static int lines = 0;
    static GameHudOptions prev, cur; // (static: ~8 KB each; the game thread only)
    if (!settings::kHudOptionWatch)
    {
        have = failLogged = false;
        return;
    }
    if (now < nextAt)
        return;
    nextAt = now + 250;
    if (!ReadGameHudRows(&cur))
    {
        if (!failLogged && lines < 600)
        {
            failLogged = true;
            ++lines;
            BPVR_LOG("hud options watch: the HUD manager isn't readable now (loading?) -- watching on");
        }
        return;
    }
    failLogged = false;
    if (!have)
    {
        have = true;
        prev = cur;
        int nA = 0, nD = 0, nO = 0;
        HudModeCounts(cur, &nA, &nD, &nO);
        if (lines++ < 600)
            BPVR_LOG("hud options watch: on -- HUD manager %p, preset [+0x38] %u (%s), second preset [+0x40] %u; %d Always, %d Dynamic, %d Off of %d rows "
                     "(each change from now is logged)",
                     reinterpret_cast<void*>(cur.mgr), cur.preset, HudPresetName(cur.preset), cur.preset2, nA, nD, nO, kHudOptionRowCount);
        return;
    }
    std::string d;
    int n = 0;
    if (cur.mgr != prev.mgr)
        Addf(d, "; a new HUD manager %p (was %p)", reinterpret_cast<void*>(cur.mgr), reinterpret_cast<void*>(prev.mgr));
    if (cur.preset != prev.preset)
        Addf(d, "; preset %u (%s) -> %u (%s)", prev.preset, HudPresetName(prev.preset), cur.preset, HudPresetName(cur.preset));
    if (cur.preset2 != prev.preset2)
        Addf(d, "; second preset [+0x40] %u -> %u", prev.preset2, cur.preset2);
    for (int r = 0; r < kHudOptionRowCount; ++r)
    {
        const std::string c = HudRowChange(r, prev.rows[r], cur.rows[r]);
        if (c.empty())
            continue;
        if (n++ < 16)
            d += "; " + c;
    }
    if (n > 16)
        Addf(d, "; +%d more row(s) (press Write HUD option rows for all)", n - 16);
    prev = cur;
    if (d.empty() || lines >= 600)
        return;
    ++lines;
    if (d.size() > 1800)
        d = d.substr(0, 1800) + " ...";
    BPVR_LOG("hud options watch: preset %u (%s), %d row%s changed%s%s", cur.preset, HudPresetName(cur.preset), n, n == 1 ? "" : "s", d.c_str(),
             lines == 600 ? " (the watch's last line this session)" : "");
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

// BLOCK AUTOMATIC RELOAD ON EMPTY (2026-12-20, user: "I would like you to create a toggle blocking automatic reloads on empty"):
// reads only (Dec reads twice and checks; Resolve validates the handle), no lock, no g_ammo (Frame's alone).
bool HeldGunRounds(int* mag0, int* ch0, int* loaded)
{
    const unsigned long long now = GetTickCount64(), tick = g_gunTick.load(std::memory_order_relaxed);
    const uintptr_t item = g_gunItem.load(std::memory_order_relaxed), comp = g_gunComp.load(std::memory_order_relaxed);
    if (!item || !comp || !tick || Age(now, tick) > kFreshMs)
        return false;
    int m = 0, c = 0;
    if (!Dec(item + 0x1E8, &m) || !Dec(item + 0x198, &c))
        return false;
    int l = -1;
    for (int k = 0; k < 3 && l < 0; ++k)
        if (Resolve(comp + kSlotHandle[k]) == item)
        {
            uint8_t v = 0;
            if (Read(comp + kSlotRecord[k] + 0x42, &v))
                l = v;
        }
    *mag0 = m;
    *ch0 = c;
    *loaded = l;
    return true;
}

// PISTOL GRIP (2026-12-24; game.cpp PistolGripLog's cross-check only): the weapon component's slot whose handle is the gun NoteGun
// named in the last 150 ms -- 0 / 1 / 2 (Primary / Sidearm / Secondary, LIKELY), -1 none or stale. Reads only, like HeldGunRounds.
int HeldGunSlot()
{
    const unsigned long long now = GetTickCount64(), tick = g_gunTick.load(std::memory_order_relaxed);
    const uintptr_t item = g_gunItem.load(std::memory_order_relaxed), comp = g_gunComp.load(std::memory_order_relaxed);
    if (!item || !comp || !tick || Age(now, tick) > kFreshMs)
        return -1;
    for (int k = 0; k < 3; ++k)
        if (Resolve(comp + kSlotHandle[k]) == item)
            return k;
    return -1;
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
    // CENTRE DOT (2026-12-23, vrhud.cpp kCentreDot): Third Person or the drone / remote camera; shown in stereo, in game.
    s.centreDotMode = settings::kCentreDot && (settings::kThirdPersonMode || game::RemoteCameraOn());
    s.centreDot = s.centreDotMode && stereo && inGame;
    // TRUE AIM (2026-12-24; user: "I couldn't see where the reticle was actually resting"): in the drone / remote camera's stereo view
    // the dot marks the drone camera's forward (the game's aim), not the view centre -- stereo.cpp publishes its tracking-space pose.
    if (s.centreDotMode)
    {
        int aimMode = -1;
        s.aimMarkValid = stereo::DroneAimMarker(s.aimMarkPos, s.aimMarkRot, &aimMode);
        s.aimMarkHead = s.aimMarkValid && aimMode == 0;
    }
    // The panels can show only in stereo, in game, first person, VR HUD on (vrhud.cpp checks the same); the reads run only for
    // what can show (or a watch / a dump / the report).
    const bool live = settings::kVrHud && settings::FirstPersonFeatures() && stereo && inGame;
    const bool report = g_reportWanted.exchange(false);
    if (report)
        BPVR_LOG("hudsrc report: frame %llu: stereo %d, in game %d, first person %d, VR HUD %s; prompts %s, ammo %s (manual reload %s), compass %s", g_frame,
                 stereo ? 1 : 0, inGame ? 1 : 0, settings::FirstPersonFeatures() ? 1 : 0, settings::kVrHud ? "on" : "off", settings::kVrHudPrompts ? "on" : "off",
                 settings::kVrHudAmmo == 1 ? "on" : "off", settings::kManualReload ? "on" : "off", settings::kVrHudCompass ? "on" : "off");
    // WRIST SCREEN (2026-12-16): each page's reads while that page is on (vrhud shows it when looked at): the Weapon page asks
    // AmmoFrame for the gun's state, the Markers page runs the compass scan; WristFrame fills the three blocks after them.
    const bool wrist = live && settings::kVrHudWrist;
    // (2026-12-23, review vrhud-panels[0]) with "Screens: the game's own HUD" on, the mod's Markers page is in the game HUD cycle
    // (kVrHudGameHudPageOn[7], as the marker category rows read it -- the mod's own page rows are hidden then) and its Weapon /
    // Status pages never show. Read from kVrHudWristPageOn[2], a mod "Page: Markers" left off kept the game HUD cycle's Markers
    // page at "Scanning the markers ..." for good; the Weapon / Status reads ran for pages that mode never shows.
    const bool gameHud = settings::VrHudGameHudOn(); // (VULKAN HOST, 2026-12-31: only once its capture is ready, vkhudcap.cpp -- else the mod's own pages)
    const bool wristWeapon = wrist && !gameHud && settings::kVrHudWristPageOn[0], wristStatus = wrist && !gameHud && settings::kVrHudWristPageOn[1],
               wristMarkers = wrist && (gameHud ? settings::kVrHudGameHudPageOn[7] : settings::kVrHudWristPageOn[2]);
    PromptFrame(s, now, live && settings::kVrHudPrompts, report);
    AmmoFrame(s, now, live && ((settings::kVrHudAmmo == 1 && settings::kManualReload) || wristWeapon), report);
    // (2026-12-17) the dashboard's Next / Previous and the watch's swipe: one path (THE SWIPE CYCLE).
    const int buttons = settings::ConsumeCompassStep();
    const int swipe = g_compassSwipe.exchange(0, std::memory_order_relaxed);
    const bool listButton = settings::ConsumeMarkerListButton();
    CompassFrame(s, now, live && (settings::kVrHudCompass || wristMarkers), buttons + swipe,
                 swipe && buttons ? "swipe + dashboard" : swipe ? "swipe" : "dashboard", listButton, report);
    WristFrame(s, now, wristWeapon, wristStatus, wristMarkers, report);
    if (settings::ConsumeHudOptionsButton())
        WriteHudOptions();
    HudOptionWatch(now); // (HUD OPTION WATCH, 2026-12-16 evening: off = one setting read; every 250 ms while on, menus included)
    // WRIST SCREEN DISCOVERY (Diagnostics): the HUD store and inventory dumps -- a writer holding the store's / the component's
    // lock delays one a frame, for up to 30 frames.
    static int storePending = 0, inventoryPending = 0;
    if (settings::ConsumeHudStoreButton())
        storePending = 30;
    if (settings::ConsumeInventoryButton())
        inventoryPending = 30;
    if (storePending && WriteHudStore() != 0)
        storePending = 0;
    else if (storePending && --storePending == 0)
        BPVR_LOG("hud store: NOT written: a writer held the store for 30 frames");
    if (inventoryPending && WriteInventory() != 0)
        inventoryPending = 0;
    else if (inventoryPending && --inventoryPending == 0)
        BPVR_LOG("inventory: NOT written: the item list was busy for 30 frames");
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

void SwipeCompass(int delta)
{
    if (delta)
        g_compassSwipe.fetch_add(delta > 0 ? 1 : -1, std::memory_order_relaxed);
}

} // namespace bpvr::hudsrc
