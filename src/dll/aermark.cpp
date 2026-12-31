#include "aermark.h"

#include "game.h"
#include "hudeye.h"
#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "vkhudeye.h" // (2026-12-30: the Vulkan host's HUD per eye -- the shift the markers take back out there)

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

// AER WORLD MARKERS (2026-12-17; static research: scratchpad wf6/aerhud, analysis/aerhud_mk1..3.txt, aerhud_vtD.txt,
// aerhud_consts*.txt, hud_mk2/mk6/mk7.txt, proj_builder.txt; user: in AER "World markers do not" IPD offset).
// THE GAME'S MARKER UPDATE (every step read in the decompiles):
//  - The marker manager [GRB.exe+5B5D700] keeps one handle per HUD widget type at +0xB0 + t*8 (5 types; 0 = the 3D world
//    markers). The widget registers itself: GRB.exe+3446410 makes a handle for the widget object and GRB.exe+25C4DA0 stores
//    it under the widget's type (widget +0x18).
//  - The 3D marker widget: class vtable GRB.exe+4A0C7B8 and its subclass GRB.exe+4A107A8 (61 slots each, 0x2B0 bytes, a
//    second interface at +0xE0; dtor GRB.exe+34166F0). Slot 37 (+0x128, GRB.exe+344AF80) -> the item loop GRB.exe+344BE90 ->
//    per marker GRB.exe+345D960, which fills a scratch item INSIDE the widget at +0x130 (the marker at +0x130, its clip at
//    +0x138, its style at +0x140), sets item +0x74 / +0x78 (widget +0x1A4 / +0x1A8) to a default, calls slot 53 (+0x1A8) =
//    GRB.exe+345F670 (widget, item) and then the clip's slot +0x90, which takes the position.
//  - GRB.exe+345F670: GetActiveCamera (GRB.exe+10C27F0) -> GRB.exe+612E50 (or the edge-clamped GRB.exe+6128D0, which ends in
//    +612E50 too) projects the marker's world position with the view's pose (+0x130) and projection (+0x790), divides by w,
//    then GRB.exe+B16320 turns the NDC into stage units; rounded to 0.1 and stored at item +0x74 / +0x78. Early returns leave
//    the default in place.
//  - The projection block (builder GRB.exe+60BAE0, symmetric part GRB.exe+609E20, multiply GRB.exe+1C4600): row vectors,
//    rows +0x20 / +0x30 / +0x40 floats, the translation row as doubles at +0x00; +0x40 / +0x44 = the view's off-centre
//    (view +0x48 / +0x4C -- what stereo.cpp writes per eye in AER), +0x4C = -1 (w = -z). So NDC x = sx * tan - offX and
//    y = sy * tan - offY: the same point through a CENTRED projection of the same span is x + offX, y + offY.
//  - GRB.exe+B16320: aspect = view +0xCC / +0xD0 (16 / 9 without a camera), f = aspect * 0.5625 (GRB.exe+45E533C); f <= 1:
//    y /= f, else x *= f; stage x = (x + 1) * 960, y = 540 - y * 540 (GRB.exe+46493DC / +46493D8: a 1920 x 1080 stage).
// THE FIX: our slot 53 calls the game's, then -- only if it wrote a new position (the default would still be there after an
// early return) and the projection didn't change during the call -- moves the position by the projection's own off-centre
// in stage units, minus the HUD offsets the HUD per eye adds. The HUD per eye then moves the draw by -off-centre of the
// eye it draws (and the HUD offsets): in each eye the marker lands at its true direction (HUD depth "Infinity"; with "HUD
// distance" it converges there like the rest of the HUD). Eye-independent: whichever eye's projection the game used. The
// marker's NDC for the eye drawn: x_true = sx * tan - off_N; the game gave x_used = sx * tan - off_used; we store
// x_used + off_used - 0.02 * HudOffsetX; the HUD shift adds 2 * fracX_N = -off_N + 0.02 * HudOffsetX (+ the IPD term at "HUD
// distance"): x_true. Vertically the same with + 0.02 * HudOffsetY (the shift is down-positive).
// RULES: heap data only -- the widget's vtable pointer (our copy of its class table, slot 53 ours) and the item's two floats
// the game just wrote. The game's tables are read, never written; the original slot is called exactly where the game called
// it (no new call into game code). Written from the game thread's frame callback only.
// TWO VIEWS WITH THE ROW TRIM (2026-12-18, user: "Trim it next"; stereo.cpp's row trim, hudeye's shared shift). Each view then
// renders only its eye's rows: its projection's vertical off-centre is off[1] = (vt + vb) / (vt - vb) (~ -0.19 on Quest 3,
// horizontally centred: off[0] = 0), and hudeye moves every draw into the shared UI target up by -off[1] / 2 of the image (+
// the HUD offsets) to put the HUD back where it was. The markers are such draws, so they would land that much (~13 deg) above
// their targets; the same correction as in AER takes it back out (sy = +k/2 rows in stage units) -- so the hooks are in with
// the row trim's setting too, and act while hudeye::TwoViewShifting.
// (2026-12-18, the review) In two views the correction goes with the row trim's setting alone, not "AER: correct world
// markers per eye": the lift it cancels is always on with the trim (hudeye), so one row can't be off without the other.
// settings::kAerMarkerFix keeps its meaning: the AER correction.
// VULKAN HOST (2026-12-30; user: "Port all the features to vulkan"; vkhudeye.h): GRB_vulkan.exe has a HUD per eye now (vkhudeye.cpp, the
// HUD passes' viewport / scissor moved at record time), so the AER correction comes on there too -- in AER only (two views there draw
// one shared HUD: nothing is shifted, the trims' correction stays off) and only while every detour vkhudeye needs is on
// (vkhudeye::Ready). Without it the markers, Phoenix draws in the same passes, would land the shift (~ +/-351 px, -301 px at 2900x3104)
// off their targets. The same route as in GRB.exe: statically checked in GRB_vulkan.exe (scratchpad research_hud.md) -- slot 53 of both
// marker class tables (vk+4A27BB0 / vk+4A2BBA0) holds vk+347F300 = HostAddr(0x345F670), which stores item +0x74 / +0x78
// (vk+347F872 / +347F878); GetActiveCamera vk+10E3560 reads the same fields; the projection at view +0x790, the stage constants 0.5625
// / 960 / 540. AerShifting / DroneShiftNdc are vkhudeye's there (the drone part computed for the newest frame update, on demand).

namespace bpvr::aermark {
namespace {

// (VULKAN HOST, above) the HUD per eye of this host: vkhudeye's in GRB_vulkan.exe, hudeye's in GRB.exe
bool HostAerShifting() { return settings::VulkanHost() ? vkhudeye::AerShifting() : hudeye::AerShifting(); }
void HostDroneShiftNdc(float out[2])
{
    if (settings::VulkanHost())
        vkhudeye::DroneShiftNdc(out);
    else
        hudeye::DroneShiftNdc(out);
}

using namespace bpvr::game;

constexpr uintptr_t kMarkerMgrGlobal = 0x5B5D700; // [ ] = the HUD marker manager (hudsrc.cpp kMarkerMgrGlobal)
constexpr uintptr_t kMgrWidgetHandles = 0xB0;     // + t * 8: the widget handle per type
constexpr int kWidgetTypes = 5;
constexpr uintptr_t kWidgetVt[2] = {0x4A0C7B8, 0x4A107A8}; // the 3D marker widget's class and its subclass
constexpr uintptr_t kMarkerUpdate = 0x345F670;             // slot 53 in both
constexpr int kSlots = 61;     // (the static dump's bounds: the next class's table starts right after both)
constexpr int kCopySlots = 64; // copied: the 61 and 3 qwords past them, as they are (in case a bound was one short)
constexpr int kSlotMarker = 53;
constexpr uintptr_t kWidgetTypeOff = 0x18, kWidgetSize = 0x2B0;
constexpr uintptr_t kItemPos = 0x74; // float x, y (stage units)
// GetActiveCamera (GRB.exe+10C27F0), read the same way: camera manager [GRB.exe+5A65B68], mode +0x5C: 1 -> [[GRB.exe+5A61578]
// +0x68] (when that global is set), 2 -> +0xE8, 3..5 -> +0x178, otherwise the default view [GRB.exe+5A65B78].
constexpr uintptr_t kCamMgrGlobal = 0x5A65B68, kCamSysGlobal = 0x5A61578, kDefaultViewGlobal = 0x5A65B78;
constexpr uintptr_t kViewProjOff = 0x790 + 0x40; // the projection block's off-centre floats (x, y)
constexpr uintptr_t kViewPixels = 0xCC;          // the view's pixel size (w, h floats)
constexpr uintptr_t kViewSize = 0xAE8;

using MarkerFn = void (*)(uintptr_t, uintptr_t);

// Our copies of the two class tables: [0] the qword before the table (copied with it, as taa.cpp does), [1..61] the slots
// (and 3 more qwords).
uintptr_t g_table[2][1 + kCopySlots] = {};
MarkerFn g_orig[2] = {};
std::atomic<int> g_ready{0}; // 0 not built yet, 1 built, -1 this game build differs: never hooked

struct Hooked
{
    uintptr_t obj = 0;
    int cls = -1, type = -1;
};
Hooked g_hooked[kWidgetTypes]; // (game thread only)

std::atomic<long long> g_calls{0}, g_moved{0}, g_kept{0}, g_raced{0}, g_noCamera{0}, g_passed{0};
std::atomic<float> g_lastOff[2] = {}, g_lastShift[2] = {};
std::atomic<uintptr_t> g_checkedView{0}, g_lastView{0};

// GRB.exe's image span (its PE header's SizeOfImage, read once): every slot of a class table points inside it.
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

// [a, a + n) committed and plainly readable (hudsrc.cpp PagesReadable's rule: a pointer that may be junk is checked before it
// is followed -- an SEH-caught guard-page fault would clear another thread's stack guard).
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

// A handle (the game's usual record: object at [p], valid while the int at p+0xC is negative; hudsrc.cpp Resolve).
uintptr_t Resolve(uintptr_t at)
{
    uintptr_t p = 0, o = 0;
    int f = 0;
    if (!Read(at, &p) || p < 0x10000 || !Read(p + 0xC, &f) || f >= 0 || !Read(p, &o))
        return 0;
    return o;
}

uintptr_t ActiveCamera()
{
    uintptr_t mgr = 0, v = 0;
    int mode = 0;
    if (!Read(HostAddr(kCamMgrGlobal), &mgr) || mgr < 0x10000 || !Read(mgr + 0x5C, &mode))
        return 0;
    if (mode == 1)
    {
        uintptr_t sys = 0;
        if (Read(HostAddr(kCamSysGlobal), &sys) && sys)
            return Read(sys + 0x68, &v) ? v : 0;
    }
    else if (mode == 2)
        return Read(mgr + 0xE8, &v) ? v : 0;
    else if (mode >= 3 && mode <= 5)
        return Read(mgr + 0x178, &v) ? v : 0;
    return Read(HostAddr(kDefaultViewGlobal), &v) ? v : 0;
}

// The camera view's pages checked once per view pointer (a VirtualQuery only when it changes).
bool ViewReadable(uintptr_t v)
{
    if (v < 0x10000)
        return false;
    if (g_checkedView.load(std::memory_order_relaxed) == v)
        return true;
    if (!PagesReadable(v, kViewSize))
        return false;
    g_checkedView.store(v, std::memory_order_relaxed);
    return true;
}

// The game's marker update, then the position moved (see THE FIX above). item = the widget's scratch item (live: the game
// just passed it).
void Corrected(MarkerFn orig, uintptr_t self, uintptr_t item)
{
    float before[2];
    memcpy(before, reinterpret_cast<const void*>(item + kItemPos), sizeof(before));
    const uintptr_t cam = ActiveCamera();
    float offBefore[2] = {};
    const bool haveCam = cam && ViewReadable(cam) && ReadBytes(cam + kViewProjOff, offBefore, sizeof(offBefore));
    orig(self, item);
    g_calls.fetch_add(1, std::memory_order_relaxed);
    float after[2];
    memcpy(after, reinterpret_cast<const void*>(item + kItemPos), sizeof(after));
    if (memcmp(before, after, sizeof(after)) == 0)
    {
        g_kept.fetch_add(1, std::memory_order_relaxed); // (no new position: an early return left the default)
        return;
    }
    if (!haveCam)
    {
        g_noCamera.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    float off[2] = {};
    if (ActiveCamera() != cam || !ReadBytes(cam + kViewProjOff, off, sizeof(off)) || memcmp(off, offBefore, sizeof(off)) != 0)
    {
        g_raced.fetch_add(1, std::memory_order_relaxed); // (the projection changed during the update: which one was used isn't known)
        return;
    }
    if (!std::isfinite(after[0]) || !std::isfinite(after[1]) || !std::isfinite(off[0]) || !std::isfinite(off[1]) || std::fabs(off[0]) > 1.0f ||
        std::fabs(off[1]) > 1.0f)
    {
        g_noCamera.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    float px[2] = {};
    ReadBytes(cam + kViewPixels, px, sizeof(px));
    const float aspect = px[0] >= 1.0f && px[1] >= 1.0f ? px[0] / px[1] : 16.0f / 9.0f;
    const float f = aspect * 0.5625f;
    // NDC (x right, y up): the projection's off-centre, the HUD per eye's offsets taken back out (it adds kHudOffsetX % of the
    // width = 0.02 * kHudOffsetX in NDC, and kHudOffsetY % of the height downward).
    // (2026-12-24, TRUE AIM: in the drone the HUD per eye also moves the HUD's centre onto the drone camera's forward -- right / up by
    // droneNdc -- so that comes back out too: the markers stay on their targets)
    float droneNdc[2] = {};
    if (HostAerShifting()) // (2026-12-30: the host's HUD per eye -- vkhudeye's in the Vulkan host)
        HostDroneShiftNdc(droneNdc);
    const float dx = off[0] - settings::kHudOffsetX * 0.02f - droneNdc[0];
    const float dy = off[1] + settings::kHudOffsetY * 0.02f - droneNdc[1];
    // into stage units as GRB.exe+B16320 maps NDC (y down)
    const float sx = dx * 960.0f * (f > 1.0f ? f : 1.0f);
    const float sy = -(f <= 1.0f ? dy / f : dy) * 540.0f;
    const float out[2] = {std::round((after[0] + sx) * 10.0f) * 0.1f, std::round((after[1] + sy) * 10.0f) * 0.1f}; // (the game's 0.1 grid)
    memcpy(reinterpret_cast<void*>(item + kItemPos), out, sizeof(out));
    g_moved.fetch_add(1, std::memory_order_relaxed);
    g_lastOff[0].store(off[0], std::memory_order_relaxed);
    g_lastOff[1].store(off[1], std::memory_order_relaxed);
    g_lastShift[0].store(sx, std::memory_order_relaxed);
    g_lastShift[1].store(sy, std::memory_order_relaxed);
    g_lastView.store(cam, std::memory_order_relaxed);
}

template <int K>
void MarkerHook(uintptr_t self, uintptr_t item)
{
    const MarkerFn orig = g_orig[K];
    // Only while it is needed: the setting on and the HUD per eye shifting the HUD in AER (which also means stereo, AER, a
    // UI target) -- or (ROW TRIM, 2026-12-18) hudeye's two-view shared shift on (the trim's own setting: header). Otherwise the
    // game's update exactly as without us.
    // (2026-12-30: AER's shift from the host's HUD per eye -- vkhudeye's in the Vulkan host, where hudeye's two-view shift never runs)
    if (!item || !((settings::kAerMarkerFix && HostAerShifting()) || hudeye::TwoViewShifting()))
    {
        g_passed.fetch_add(1, std::memory_order_relaxed);
        orig(self, item);
        return;
    }
    Corrected(orig, self, item);
}

// Our copies of the two class tables, slot 53 ours. Once; a table that isn't what the static research found (another game
// build) turns the fix off for the session.
bool Ready()
{
    const int r = g_ready.load(std::memory_order_relaxed);
    if (r)
        return r > 0;
    bool ok = true;
    uintptr_t slot53[2] = {};
    for (int k = 0; k < 2 && ok; ++k)
    {
        ok = ReadBytes(HostAddr(kWidgetVt[k]) - sizeof(uintptr_t), g_table[k], sizeof(g_table[k]));
        slot53[k] = g_table[k][1 + kSlotMarker];
        ok = ok && slot53[k] == HostAddr(kMarkerUpdate);
        for (int i = 1; ok && i <= kSlots; ++i)
            ok = InImage(g_table[k][i]);
    }
    if (!ok)
    {
        g_ready.store(-1);
        BPVR_LOG("AER markers: the marker widget's class tables don't match this game build (slot 53: %p / %p, expected GRB.exe+%llX): the marker "
                 "fix stays off",
                 reinterpret_cast<void*>(slot53[0]), reinterpret_cast<void*>(slot53[1]), static_cast<unsigned long long>(kMarkerUpdate));
        return false;
    }
    g_orig[0] = reinterpret_cast<MarkerFn>(g_table[0][1 + kSlotMarker]);
    g_orig[1] = reinterpret_cast<MarkerFn>(g_table[1][1 + kSlotMarker]);
    g_table[0][1 + kSlotMarker] = reinterpret_cast<uintptr_t>(&MarkerHook<0>);
    g_table[1][1 + kSlotMarker] = reinterpret_cast<uintptr_t>(&MarkerHook<1>);
    g_ready.store(1);
    return true;
}

uintptr_t Ours(int cls) { return reinterpret_cast<uintptr_t>(&g_table[cls][1]); }

std::atomic<int> g_hookLogs{0};
void HookLog(const char* fmt, uintptr_t obj, int type, int cls, const char* why)
{
    if (g_hookLogs.fetch_add(1, std::memory_order_relaxed) < 40)
        BPVR_LOG(fmt, reinterpret_cast<void*>(obj), type, static_cast<unsigned long long>(kWidgetVt[cls < 0 ? 0 : cls]), why);
}

// The registered widgets: a new one of the marker classes gets our table; one we hooked that is no longer registered is
// forgotten (never written again).
int Scan(const char** why)
{
    uintptr_t mgr = 0;
    if (!Read(HostAddr(kMarkerMgrGlobal), &mgr) || mgr < 0x10000)
    {
        *why = "no marker manager";
        return 0;
    }
    int hooked = 0;
    for (int t = 0; t < kWidgetTypes; ++t)
    {
        const uintptr_t w = Resolve(mgr + kMgrWidgetHandles + static_cast<uintptr_t>(t) * 8);
        Hooked& h = g_hooked[t];
        if (h.obj && h.obj != w)
        {
            HookLog("AER markers: widget %p (type %d, class GRB.exe+%llX) no longer registered: forgotten (%s)", h.obj, h.type, h.cls,
                    w ? "another widget took its place" : "none in its place");
            h = Hooked{};
        }
        if (!w)
            continue;
        uintptr_t vt = 0;
        if (!Read(w, &vt))
            continue;
        int ours = -1, game = -1;
        for (int k = 0; k < 2; ++k)
        {
            if (vt == Ours(k))
                ours = k;
            if (vt == HostAddr(kWidgetVt[k]))
                game = k;
        }
        if (ours >= 0)
        {
            h.obj = w;
            h.cls = ours;
            h.type = t;
            ++hooked;
            continue;
        }
        if (h.obj == w)
            h = Hooked{}; // (ours once, the game's own table back: made again in place)
        if (game < 0)
            continue; // (another widget class: the compass, the map, ...)
        int type = -1;
        if (!Read(w + kWidgetTypeOff, &type) || type != t || !PagesReadable(w, kWidgetSize))
        {
            static int told = 0;
            if (told++ < 5)
                BPVR_LOG("AER markers: widget %p of the marker class under type %d not hooked (its type field %d, or its memory isn't plainly readable)",
                         reinterpret_cast<void*>(w), t, type);
            continue;
        }
        if (Write<uintptr_t>(w, Ours(game)))
        {
            h.obj = w;
            h.cls = game;
            h.type = t;
            ++hooked;
            HookLog("AER markers: widget %p (type %d, class GRB.exe+%llX) hooked: its marker update (slot 53, GRB.exe+345F670) runs through ours%s",
                    w, t, game, "");
        }
    }
    if (!hooked)
        *why = "waiting for the marker widget";
    return hooked;
}

// Every widget we hooked that is still registered and still carries our table gets the game's own table back.
void UnhookAll(const char* why)
{
    uintptr_t mgr = 0;
    const bool haveMgr = Read(HostAddr(kMarkerMgrGlobal), &mgr) && mgr >= 0x10000;
    for (Hooked& h : g_hooked)
    {
        if (!h.obj)
            continue;
        uintptr_t vt = 0;
        if (haveMgr && Resolve(mgr + kMgrWidgetHandles + static_cast<uintptr_t>(h.type) * 8) == h.obj && Read(h.obj, &vt) && vt == Ours(h.cls) &&
            Write<uintptr_t>(h.obj, HostAddr(kWidgetVt[h.cls])))
            HookLog("AER markers: widget %p (type %d, class GRB.exe+%llX) has the game's own table back (%s)", h.obj, h.type, h.cls, why);
        h = Hooked{};
    }
}

bool AnyHooked()
{
    for (const Hooked& h : g_hooked)
        if (h.obj)
            return true;
    return false;
}

} // namespace

void Frame(bool stereoUp)
{
    static unsigned long long frames = 0, nextLog = 0;
    static int statLines = 0;
    static const char* why = "waiting for stereo";
    static int hooked = 0;           // (the last scan's count)
    static long long movedLast = -1; // (the last 10 s window's count, for the note; -1 = none finished yet)
    ++frames;
    const unsigned long long now = GetTickCount64();
    // On while the setting and AER are on (with AER off nothing is hooked: the widget keeps the game's own table). Hooked only
    // with stereo up; kept through a menu (the hook is inert there: the HUD per eye doesn't shift).
    // (ROW TRIM, 2026-12-18) or the row trim's setting (AER off: two views, where the trim applies): hooked the same way, inert
    // while hudeye's shared shift is off (the trim not in force, no UI target yet). (The review: in two views the trim's
    // setting alone -- the header.)
    const bool aerOn = settings::AerOn();
    // (2026-12-20, COLUMN TRIM) or the column trim's: with "Both eyes" the main view's projection is off-centre across too (off[0]
    // = (hr + hl) / (hr - hl)), and hudeye puts the layout's centre back on the half's centre per view -- the same correction takes
    // the marker's horizontal off-centre out (Corrected: dx = off[0] - ...); "Right eye" leaves the main view centred (off[0] 0).
    // VULKAN HOST (feature/vulkan 2026-12-30; module_gating.md 2.4, settings.h VulkanHost): the correction undoes the HUD per eye's shift
    // for the world markers. (2026-12-30, HUD PER EYE IN THE VULKAN HOST -- the header's VULKAN HOST note: the Vulkan host has one now,
    // vkhudeye.cpp, so the fix comes on there in AER, keyed to vkhudeye::Ready() -- every detour it needs on.) Still masked there: two
    // views (nothing shifted: one shared HUD, no row-trim lift) and a session where vkhudeye isn't ready (no shift to undo: the markers
    // are right in each eye as they are -- their projection is the eye's own). The settings are kept, never written.
    const bool vulkan = settings::VulkanHost();
    const bool vulkanMasked = vulkan && (!aerOn || !vkhudeye::Ready());
    const bool want = aerOn ? (settings::kAerMarkerFix && !vulkanMasked) : (!vulkan && (settings::kTrimRows || settings::kTrimColumns > 0));
    if (!want)
    {
        if (AnyHooked())
            UnhookAll(vulkanMasked ? (aerOn ? "the Vulkan HUD per eye isn't available this session" : "the Vulkan build: AER only")
                      : aerOn      ? "\"AER: correct world markers per eye\" off"
                                   : "two views without the row trim");
        hooked = 0;
        movedLast = -1;
        snprintf(settings::gAerMarkerNote, sizeof(settings::gAerMarkerNote), "%s",
                 vulkanMasked ? (aerOn ? "off: the Vulkan HUD per eye is off this session (log)" : "AER only (Vulkan build)")
                 : aerOn      ? "off"
                              : "AER only (two views: with the row trim)");
        return;
    }
    if (!Ready())
    {
        snprintf(settings::gAerMarkerNote, sizeof(settings::gAerMarkerNote), "not this game build: off");
        return;
    }
    if (stereoUp && (frames % 15 == 0 || !hooked))
    {
        why = "";
        hooked = Scan(&why);
    }
    else if (!stereoUp && !hooked)
        why = "waiting for stereo";
    if (frames % 15 == 0)
    {
        // (ROW TRIM, 2026-12-18: the two-view shared shift counts as the HUD shifting too)
        const bool twoView = hudeye::TwoViewShifting();
        if (!hooked)
            snprintf(settings::gAerMarkerNote, sizeof(settings::gAerMarkerNote), "%s", why);
        else if (!HostAerShifting() && !twoView) // (2026-12-30: the host's HUD per eye)
            snprintf(settings::gAerMarkerNote, sizeof(settings::gAerMarkerNote), "%s",
                     settings::AerOn() ? "hooked; acts while \"HUD placed per eye\" shifts" : "hooked; acts while the row trim's HUD shift is on");
        else if (movedLast < 0)
            snprintf(settings::gAerMarkerNote, sizeof(settings::gAerMarkerNote), "%s", twoView ? "on (two views, row trim)" : "on");
        else
            snprintf(settings::gAerMarkerNote, sizeof(settings::gAerMarkerNote), "on%s: %lld marker positions moved (10 s)", twoView ? " (row trim)" : "",
                     movedLast);
    }
    if (now < nextLog)
        return;
    nextLog = now + 10000;
    const long long calls = g_calls.exchange(0), moved = g_moved.exchange(0), kept = g_kept.exchange(0), raced = g_raced.exchange(0),
                    noCam = g_noCamera.exchange(0), passed = g_passed.exchange(0);
    movedLast = hooked ? moved : -1;
    if (!hooked || (!calls && !passed))
        return;
    // The view the markers were projected with against stereo's main view (the AER eye view): another camera (a scope, a
    // scripted camera) still gets its own off-centre taken out, but the HUD shift is the main view's -- said once.
    uintptr_t mainView = 0, second = 0;
    stereo::Views(&mainView, &second);
    const uintptr_t lastView = g_lastView.load(std::memory_order_relaxed);
    static int otherViewLogs = 0;
    if (moved && lastView && mainView && lastView != mainView && otherViewLogs++ < 5)
        BPVR_LOG("AER markers: the game's active camera view %p is not stereo's main view %p -- markers corrected with its own off-centre",
                 reinterpret_cast<void*>(lastView), reinterpret_cast<void*>(mainView));
    ++statLines;
    BPVR_LOG_AT(statLines <= 30 ? LogLevel::Event : LogLevel::Detail,
                "AER markers (10 s): %lld marker updates through our slot, %lld moved (last off-centre %+.4f %+.4f -> %+.1f %+.1f stage units), %lld kept "
                "(no new position), %lld left (the projection changed during the update), %lld without a camera; %lld passed straight through "
                "(the HUD not shifted: neither AER's per-eye shift nor the row trim's)%s",
                calls, moved, g_lastOff[0].load(), g_lastOff[1].load(), g_lastShift[0].load(), g_lastShift[1].load(), kept, raced, noCam, passed,
                hudeye::TwoViewShifting() ? " -- two views, row trim" : "");
}

} // namespace bpvr::aermark
