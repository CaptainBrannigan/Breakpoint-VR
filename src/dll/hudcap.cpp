// GAME HUD SCREENS (hudcap.h). 2026-12-23, user: "We need to find the actual hud object and use those panels to populate our wrist
// screen, not what we're currently doing" (the first build re-drew every HUD draw into a copy of the UI target and cropped guessed
// zones out of it: "it leaves bad aliasing and visible boxes"). Rebuilt the same day on the Phoenix HUD census (FUNCTION_MAP.md
// "The census, read" / "Per-element HUD replay"): each element of the game's HUD is replayed on its own into the wrist panel,
// at the panel's resolution, from the game's own draws. The zone crops, the read-backs and the copy-back hiding are gone.
//
// THREADS / LOCKS (every mutex here is a leaf except g_panelMutex, which may be taken with nothing else held; g_pubMutex,
// g_vbMutex, g_learnMutex, g_cbMutex, g_rsMutex, g_frameMutex are never held together)
//  - the game thread (GameFrame): the HUD manager's cores (reads only, SEH-guarded game::Read), g_pub / page rects published
//    under g_pubMutex, learn requests answered into g_vbs under g_vbMutex.
//  - the recording threads (hudeye.cpp's DrawIndexed detour: OnHudDraw before the game's draw, Replay after it; suntiles.cpp's
//    UpdateSubresource: OnUpdate): the runs (thread-local), the panel's passes (g_panelMutex), D3D calls on the caller's own
//    context inside a dlss::Guard (every other detour lets them straight through).
//  - the Present thread (OnPresent): the immediate context's resolve / copy / ClearView into the shared texture (its keyed
//    mutex), g_frame published under g_frameMutex, notes, logs, the release after 5 s off.
//  - vrhud.cpp's thread: Want / WheelOpen / LatestFrame (atomics, g_frameMutex).
//  - (2026-12-31, VULKAN HUD CAPTURE; user: "Port it") GRB_vulkan.exe: none of the Direct3D 11 entry points run; vkhudcap.cpp's
//    recording call-outs call VkHudDraw / VkPlan / VkNotePass (thread-local runs, g_matchMutex / g_pubMutex / the leaf
//    g_vkPrevMutex, g_vkMapMutex) and its present detour VkPresent / VkPublish (g_frameMutex) -- the section near the file's end.

#include "hudcap.h"

#include "dlss.h"
#include "game.h"
#include "hooks.h" // (2026-12-23: the pad's RB, to learn the RB menu)
#include "log.h"
#include "nvg.h" // (2026-12-23, review hud-render[5]: the Phoenix_ shader names, to learn the pixel constants)
#include "settings.h"

#include <d3d11_1.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bpvr::hudcap {
namespace {

using game::Base;
using game::HostAddr;
using game::Read;
using game::ReadBytes;

constexpr uintptr_t kHudMgrGlobal = 0x5B5D628; // the HUD manager (FUNCTION_MAP.md "Phoenix HUD census")
// THE LOOT POPUP (2026-12-23, LOOT POPUP RELABELLED; user: "the rb menu doesn't appear on the page, and right stick isn't consumed
// while it's open. But right stick is consumed when an item popup appears on the wrist screen, and stays consumed until it goes
// away"). Census presses 5 / 6 ("RB wheel open") added only HUD slot #0/5 -- rows of 642 x 112 px above the d-pad -- but the
// census button needs the SteamVR dashboard, which takes the input from the game: the RB wheel had closed by then, and #0/5 is the
// LOOT / ITEM PICKUP POPUP. It pops up over the current page while drawn ("Loot popup pops up on the screen"; user, same day: "I do
// like [it] appearing as the current page until it's done so we should keep that") and is otherwise a Prompts element (bottom
// centre: the game's transient prompts -- its box wanders with its row count, so by position it would land on Weapon / Top right
// / nobody's page). It never releases the right stick.
constexpr int kLootGroup = 0, kLootIdx = 5;
// THE RB MENU: LEARNT, never guessed (the old "#0/5 or a group-0 element in the middle band" rule is gone). An element that STARTS
// drawing within 0.3 s of an RB press (the pad's RB alone, not LB+RB) and STOPS within 0.3 s of its release, on 2 presses, is
// learnt ("game hud: learnt the RB menu = #g/e"); up to 4 (the item wheel and the teammate orders wheel may be two), kept for
// the session (not saved). Until then no element is the RB menu: no right-stick release, the RB menu page shows a note.
// (2026-12-23, RB WHEEL DETECTION: now only the FALLBACK, for when the game's input contexts can't be read -- below. Widened: the
// wheel opens ~345 ms into an RB hold (the hold threshold) and its play time runs ~1 s past the release, so the old 300 / 300 ms
// windows could never take it.)
constexpr long long kRbStartEarlyMs = 50, kRbStartLateMs = 600, kRbStopEarlyMs = 100, kRbStopLateMs = 1200;
constexpr int kRbHitsToLearn = 2, kMaxWheels = 4;
// RB WHEEL DETECTION (2026-12-23; user: "RB Menu is still not appearing on the wrist screen"). Static (analysis\rbw_ctxpush.txt,
// rbw_wheelfns.txt, rbw_statevt.txt; FUNCTION_MAP.md "Investigate phone trace, RB wheel detection"): the RB wheel is one game state
// object (vtable GRB.exe+4A2B918; Enter GRB.exe+351C1A0, Update GRB.exe+3538F30, Exit GRB.exe+3521C20). Enter pushes input context
// 0x32 (item wheel) or 0x33 / 0x34 (team orders), Y swaps them, Exit pops all three -- and no other code pushes or pops them (all
// 77 Activate / 117 Deactivate callers read). So "a wheel context pushed" (game::InputContextsPushed, each game frame, reads only)
// IS the wheel open, frame-exact: the RB menu page / pop-up and the right-stick release follow it, whether the game HUD is captured
// or not. Its picture: the wheel's movie is NOT in the HUD manager's groups (HudEntries) but in the Phoenix manager's list
// [GRB.exe+5A52388]+0x5C (u16 count +0x66; handle -> object when int [h+0xC] < 0) -- the "#P/i" entries here, read only for their
// play time unless they are the wheel. The wheel's entry per mode = the one whose play time STARTS moving within -0.2..+0.7 s of the
// context push (centred on the stage first), checked again at each push.
constexpr uintptr_t kPhxMgrGlobal = 0x5A52388;
constexpr int kPhxGroup = 100; // (GEnt / GState group of a Phoenix-list-only entry: label "#P/i")
constexpr int kCtxItems = 0x32, kCtxOrdersA = 0x33, kCtxOrdersB = 0x34;
constexpr unsigned long long kCtxStaleMs = 500, kWheelRecheckMs = 1000;
constexpr long long kWheelLearnFromMs = -200, kWheelLearnToMs = 700;
constexpr unsigned short kPadLb = 0x0100, kPadRb = 0x0200; // (XINPUT_GAMEPAD_LEFT_SHOULDER / RIGHT_SHOULDER)
constexpr unsigned long long kLiveMs = 500, kShrinkMs = 3000, kFullScanMs = 100, kWheelOpenMs = 250, kVerifyMs = 1000, kEntriesMs = 2000,
                             kLogMs = 10000, kReleaseMs = 5000, kVbForgetMs = 10000, kElemLogMs = 2000;
constexpr long long kPassGapUs = 3000; // a pass's runs are recorded in one burst; a member after a longer gap starts a new pass
constexpr float kPadPx = 6.0f, kMinScale = 0.25f, kMaxScale = 8.0f;
constexpr int kMargin = 8, kDots = 22; // the panel's content area: kMargin all round, kDots more at the bottom (vrhud's old layout)
constexpr unsigned kMaxCmds = 4096, kMaxIdx = 1u << 20, kMaxVtx = 1u << 18;
const float kPlate[4] = {10.0f / 255.0f, 12.0f / 255.0f, 16.0f / 255.0f, 1.0f}; // the wrist screen's dark plate
constexpr uint64_t kFnv0 = 1469598103934665603ull, kFnvP = 1099511628211ull;

uint64_t HashStep(uint64_t h, unsigned count, unsigned start, int base)
{
    const uint32_t v[3] = {count, start, static_cast<uint32_t>(base)};
    const unsigned char* b = reinterpret_cast<const unsigned char*>(v);
    for (int i = 0; i < 12; ++i)
        h = (h ^ b[i]) * kFnvP;
    return h;
}
// (2026-12-23, RB MENU PAGE: the RB menu is settings page 8 -- the same value as kPageWheel; Markers 7)
static_assert(kPageMarkers == 7 && kPageWheel == settings::kGameHudPages - 1, "hudcap::Page and settings::kGameHudPageNames must agree");
const char* PageName(int p)
{
    if (p >= 0 && p < settings::kGameHudPages)
        return settings::kGameHudPageNames[p];
    return p == kPageLoot ? "Loot popup" : "no page";
}
bool RegionPage(int p) { return p >= 0 && p < kPageWhole; } // (the pages an element belongs to by where it sits)
// (2026-12-23, LOOT POPUP RELABELLED) An element's place: the RB menu (learnt), the loot popup (#0/5: its pop-up page, and Prompts
// / Whole HUD as a region element), or its region page.
int RolePage(bool wheel, bool loot, int page) { return wheel ? kPageWheel : loot ? kPageLoot : page; }
// Left out of the eyes: the RB menu with its pop-up or its page on; the loot popup with its pop-up on (else as a Prompts element);
// a region element with its page on. All under "Hide those parts in the view".
bool HideElem(bool wheel, bool loot, int page)
{
    if (!settings::kVrHudGameHudHide)
        return false;
    // (2026-12-23 re-check; user: "RB Menu is still not appearing on the wrist screen") the RB menu's rule only while the wheel is
    // up (WheelUp): a wrongly learnt element is never left out of the eyes while the wheel is closed -- it falls through to its
    // loot / region rule (the real wheel's ~1 s close animation then shows as the game draws it)
    if (wheel && WheelUp())
        return settings::kVrHudGameHudWheel || settings::kVrHudGameHudPageOn[kPageWheel];
    if (loot && settings::kVrHudGameHudLoot)
        return true;
    return RegionPage(page) && settings::kVrHudGameHudPageOn[page];
}
// A member of the page the screen shows (want).
bool MemberOf(int want, bool wheel, bool loot, int page)
{
    if (want < 0)
        return false;
    if (wheel && WheelUp()) // (2026-12-23 re-check: the RB menu page only while the wheel is up; closed, its region page as any element)
        return want == kPageWheel;
    if (loot && want == kPageLoot)
        return true;
    return want == page || (want == kPageWhole && RegionPage(page));
}
long long NowUs()
{
    static const long long freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart ? f.QuadPart : 1;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart / freq * 1000000 + (t.QuadPart % freq) * 1000000 / freq;
}

// ---------------------------------------------------------------- shared state (atomics)
std::atomic<bool> g_active{false};
std::atomic<unsigned> g_epoch{0};
std::atomic<int> g_wantPage{-1};
std::atomic<int> g_decor{0}; // pageAt | pageCount << 8 | border << 16
std::atomic<unsigned long long> g_wheelAt{0}; // (2026-12-23: stamped whenever the RB menu draws; WheelOpen adds the setting)
std::atomic<unsigned long long> g_lootAt{0};  // (2026-12-23, LOOT POPUP RELABELLED: stamped whenever the loot popup draws)
// (2026-12-23, the RB menu LEARNT: GameFrame's list, the game thread's; these for the other threads) the learnt elements packed
// as (group + 2) << 16 | idx, 0 = none.
std::atomic<int> g_wheelIds[kMaxWheels];      // (static storage: zero)
std::atomic<int> g_wheelCount{0};
// (2026-12-23, RB WHEEL DETECTION) the game's wheel state from its input contexts (GameFrame, every game frame): g_ctxMode 0 closed,
// 1 item wheel (0x32), 2 team orders (0x33 / 0x34); g_ctxAt when last read (older than 0.5 s, or never: not known -- the fallbacks
// decide). g_ctxWheelIds[mode]: the element learnt to draw it, packed as g_wheelIds (0 = not seen yet).
std::atomic<int> g_ctxMode{0};
std::atomic<unsigned long long> g_ctxAt{0};
std::atomic<int> g_ctxWheelIds[3]; // (static storage: zero)
// (2026-12-23, EMPTY PAGES; user: "Compass was always black") when each page last had a live element (GameFrame); PageLive
constexpr unsigned long long kPageHoldMs = 1500;
std::atomic<unsigned long long> g_pageLiveAt[kPages]; // (static storage: zero)
std::atomic<unsigned long long> g_activeSince{0};     // (the first 1.5 s after the capture starts every page counts as live)
std::atomic<unsigned> g_uiW{0}, g_uiH{0};
std::atomic<bool> g_resetGame{false};
// the Phoenix pixel constants (singletons; compared only): LearnCb's references -- (2026-12-23, review hud-render[5]) re-checked
// every 256th matched draw (g_cbTick), let go by ReleaseAll or a re-learn
std::atomic<ID3D11Resource*> g_cb6{nullptr}, g_cb9{nullptr};
std::atomic<unsigned> g_cbTick{0};
std::atomic<long long> g_uiDraws{0}, g_runs{0}, g_runsKnown{0}, g_replayed{0}, g_hidden{0}, g_passes{0}, g_skipViews{0}, g_notWhole{0},
    g_patched6{0}, g_patched9{0}, g_noShadow{0}, g_publishes{0}, g_busy{0};

// ---------------------------------------------------------------- the game side's published elements (g_pubMutex)
struct Elem
{
    uintptr_t core = 0;
    int group = 0, idx = 0;
    int page = -1;
    bool wheel = false;
    bool loot = false; // (2026-12-23, LOOT POPUP RELABELLED: #0/5)
    bool boxOk = false;
    float box[4] = {};
    uint64_t hash[2] = {kFnv0, kFnv0};
    unsigned n[2] = {};
    bool hashOk = false;
};
std::mutex g_pubMutex;
std::vector<Elem> g_pub; // the LIVE elements

// ---------------------------------------------------------------- FIRST-DRAW MATCHING (2026-12-25)
// User: "try the render thread first draw hud matching". The buffer search showed the game hands its HUD vertex buffers out of a
// shared pool (the same buffer later for another element; one element through six buffers in 0.4 s), so a run's buffer is known
// only after the game thread's answer -- the frames before it draw in the view (the ~120 pops of 11:46-12:22). Here the game
// thread publishes every live element's draw steps (both of its render lists: the one being built and the one drawn), and a run
// whose buffer is unknown is followed draw by draw against them: a draw is left out of the eyes while every list it still matches
// is an element hidden there (and at least one does). A run of a movie not in the lists (none match) is drawn as before.
struct Step
{
    uint32_t count = 0, start = 0;
    int32_t base = 0;
};
struct MatchList
{
    uintptr_t core = 0;
    bool hide = false;
    std::vector<Step> steps;
};
struct MatchSet
{
    std::vector<MatchList> lists; // at most 64 (a run's candidates are one 64-bit mask)
};
std::mutex g_matchMutex;
std::shared_ptr<const MatchSet> g_match; // (swapped by the game thread each frame; a run holds its own reference)
std::atomic<long long> g_firstHidden{0}, g_firstRuns{0}, g_firstMixed{0};
float g_pageRect[kPages][4] = {};
bool g_pageRectOk[kPages] = {};

// ---------------------------------------------------------------- the runs' buffers -> elements (g_vbMutex)
struct VbEntry
{
    ID3D11Resource* vb = nullptr; // compared only
    ID3D11Resource* ib = nullptr;
    uintptr_t core = 0; // 0: not known
    unsigned long long seen = 0, nextSubmit = 0;
    int tries = 0, misses = 0;
};
std::mutex g_vbMutex;
std::vector<VbEntry> g_vbs;

// ---------------------------------------------------------------- learn / verify requests (g_learnMutex)
struct LearnReq
{
    ID3D11Resource* vb = nullptr;
    ID3D11Resource* ib = nullptr;
    uint64_t hash = kFnv0;
    unsigned n = 0;
};
std::mutex g_learnMutex;
std::vector<LearnReq> g_learn;
std::atomic<bool> g_learnPending{false};

// ---------------------------------------------------------------- the panel (g_panelMutex)
struct Mapping
{
    float vx = 0, vy = 0, vw = 0, vh = 0, s = 1;
    D3D11_RECT sc{};
    float rect[4] = {};
};
struct PanelRes
{
    ID3D11Device* dev = nullptr; // compared only
    ID3D11Texture2D* tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Texture2D* ds = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11Buffer* cb6 = nullptr; // our copies of the pixel constants (64 / 512 bytes)
    ID3D11Buffer* cb9 = nullptr;
    unsigned samples = 0;
    // the pass
    int passPage = -1;
    unsigned passEpoch = 0, skipEpoch = ~0u;
    // (2026-12-23, review hud-render[2]) the contexts found recording another view in skipEpoch (compared only): their runs are
    // skipped, every other context keeps joining -- was one global skip for every context. passCtx: the context that started the
    // pass; drawnBy[i]: the context that drew drawn[i] (compared only).
    std::vector<ID3D11DeviceContext*> skipCtx;
    ID3D11DeviceContext* passCtx = nullptr;
    long long lastStartUs = 0;
    std::vector<uintptr_t> drawn;
    std::vector<ID3D11DeviceContext*> drawnBy;
    Mapping map;
    void Release()
    {
        for (IUnknown* u : {static_cast<IUnknown*>(dsv), static_cast<IUnknown*>(ds), static_cast<IUnknown*>(rtv), static_cast<IUnknown*>(tex),
                            static_cast<IUnknown*>(cb6), static_cast<IUnknown*>(cb9)})
            if (u)
                u->Release();
        *this = PanelRes{};
    }
};
std::mutex g_panelMutex;
PanelRes g_panel;
// (2026-12-23, review hud-render[4]; g_panelMutex) bumped whenever the panel is re-made or let go: a run replays only into the
// panel it started on (Replay takes the panel's references per draw)
unsigned long long g_panelGen = 0;
std::atomic<int> g_panelFails{0};

// ---------------------------------------------------------------- the pixel constants' CPU copies
struct CbShadow
{
    ID3D11DeviceContext* ctx = nullptr;
    unsigned char b6[64] = {}, b9[512] = {};
    bool ok6 = false, ok9 = false;
};
thread_local CbShadow t_cb[4];
thread_local int t_cbNext = 0;
std::mutex g_cbMutex; // the last write from any context (a fallback)
CbShadow g_cbAny;

// ---------------------------------------------------------------- the rasterizer's scissor twins (g_rsMutex)
std::mutex g_rsMutex;
std::vector<std::pair<ID3D11RasterizerState*, ID3D11RasterizerState*>> g_rsVar; // (key AddRef'd: its address stays its own)

// ---------------------------------------------------------------- the run (per recording thread)
struct Run
{
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Resource* vb = nullptr;
    ID3D11Resource* ib = nullptr;
    uint64_t hash = kFnv0;
    unsigned n = 0;
    uintptr_t core = 0;
    bool submit = false, replay = false, hide = false;
    // (2026-12-25, FIRST-DRAW MATCHING) a run whose buffer is unknown: the published lists it still matches, draw by draw (bit i =
    // match->lists[i]); probe = being followed
    std::shared_ptr<const MatchSet> match;
    uint64_t cand = 0;
    bool probe = false, firstHid = false;
    Mapping map;
    // (2026-12-23, review hud-render[4]) the panel generation the run replays into. The run holds no reference any more: it held
    // the panel's views, both constant buffers and the context's ID3D11DeviceContext1 until its thread's next HUD draw -- with the
    // screen off that never came (ReleaseAll's 5 s release left the panel alive) and a thread that ended leaked them. Replay takes
    // them for its own draw.
    unsigned long long panelGen = 0;
};
thread_local Run t_run;

// ---------------------------------------------------------------- the frame for vrhud (Present thread; g_frameMutex)
struct Shared
{
    ID3D11Device* dev = nullptr; // compared only
    ID3D11Texture2D* tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    IDXGIKeyedMutex* km = nullptr;
    HANDLE handle = nullptr;
    void Release()
    {
        if (km)
            km->Release();
        if (rtv)
            rtv->Release();
        if (tex)
            tex->Release();
        *this = Shared{};
    }
};
Shared g_shared; // (Present thread only)
std::mutex g_frameMutex;
Frame g_frame;

// ================================================================ the game side (the game thread only)
struct GEnt
{
    int group; // -1 = the group by handle (+0x28)
    unsigned idx;
    uintptr_t entry;
};
// The HUD manager's entries (phoenixcensus.cpp's walk): groups +0x10 (u16 count +0x1A), the group by handle +0x28; a group's
// entries +0x3C (u16 count +0x46).
std::vector<GEnt> HudEntries()
{
    std::vector<GEnt> out;
    uintptr_t hm = 0;
    if (!Read(HostAddr(kHudMgrGlobal), &hm) || !hm)
        return out;
    std::vector<std::pair<int, uintptr_t>> groups;
    uintptr_t gl = 0, g = 0;
    unsigned short ng = 0;
    if (Read(hm + 0x10, &gl) && gl && Read(hm + 0x1A, &ng) && ng < 64)
        for (unsigned k = 0; k < ng; ++k)
            if (Read(gl + 8 * static_cast<uintptr_t>(k), &g) && g)
                groups.push_back({static_cast<int>(k), g});
    {
        uintptr_t h = 0, p = 0;
        int tag = 0;
        if (Read(hm + 0x28, &h) && h && Read(h + 0x18, &p) && p && Read(p + 0xC, &tag) && tag < 0 && Read(p, &g) && g)
        {
            bool dup = false;
            for (const auto& x : groups)
                dup |= x.second == g;
            if (!dup)
                groups.push_back({-1, g});
        }
    }
    for (const auto& grp : groups)
    {
        uintptr_t el = 0;
        unsigned short ne = 0;
        if (!Read(grp.second + 0x3C, &el) || !el || !Read(grp.second + 0x46, &ne) || ne > 256)
            continue;
        for (unsigned k = 0; k < ne; ++k)
        {
            uintptr_t e = 0;
            if (Read(el + 8 * static_cast<uintptr_t>(k), &e) && e)
            {
                bool dup = false;
                for (const GEnt& o : out)
                    dup |= o.entry == e;
                if (!dup)
                    out.push_back({grp.first, k, e});
            }
        }
    }
    return out;
}
// (2026-12-23, RB WHEEL DETECTION) The Phoenix manager's movie list [GRB.exe+5A52388]+0x5C (u16 count +0x66, <= 512; a handle's
// object = [h] when int [h+0xC] < 0 -- game.cpp UiEntries' walk) appended to `ents`: the entries not already there (the HUD
// manager's), as group kPhxGroup ("#P/i", i = the list index). The RB wheel's movie is one of them.
void AddPhoenixEntries(std::vector<GEnt>& ents)
{
    uintptr_t mgr = 0, list = 0;
    unsigned short count = 0;
    if (!Read(HostAddr(kPhxMgrGlobal), &mgr) || mgr < 0x10000 || !Read(mgr + 0x5C, &list) || !list || !Read(mgr + 0x66, &count) || count > 512)
        return;
    const size_t hud = ents.size();
    for (unsigned i = 0; i < count; ++i)
    {
        uintptr_t h = 0, obj = 0;
        int tag = 0;
        if (!Read(list + 8 * static_cast<uintptr_t>(i), &h) || h < 0x10000 || !Read(h + 0xC, &tag) || tag >= 0 || !Read(h, &obj) || obj < 0x10000)
            continue;
        bool dup = false;
        for (size_t k = 0; k < ents.size() && !dup; ++k)
            dup = ents[k].entry == obj;
        if (!dup)
            ents.push_back({kPhxGroup, i, obj});
    }
    static int logs = 0;
    if (logs++ < 3)
        BPVR_LOG("game hud: the Phoenix manager's list has %u movies, %zu of them not HUD-manager elements (\"#P/i\": read for the RB wheel)", count,
                 ents.size() - hud);
}

// One render list (the core's renderer at core+0x88: [+0x140] / [+0x148]): commands [+0x10] (0x98 each, count +0x88), u16
// indices [+0x28] (count +0x84), vertices [+0x40] (0x18: float3 position in UI-target pixels first; count +0x80). Command:
// +0x84 index count, +0x8C base vertex, +0x90 start index. The hash over the drawn commands (index count > 0) in order; the
// box over their vertices, without a command whose own box covers more than `fullArea` (a full-target dimmer).
struct ListRead
{
    uint64_t hash = kFnv0;
    unsigned n = 0;
    bool boxOk = false;
    float box[4] = {FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX};
};
bool ReadList(uintptr_t list, bool wantBox, bool wantHash, float fullArea, ListRead* out, std::vector<Step>* steps = nullptr)
{
    if (steps)
        steps->clear(); // (FIRST-DRAW MATCHING: the drawn commands' steps, in order -- the hash's inputs)
    if (!list)
        return false;
    uintptr_t cmdPtr = 0, idxPtr = 0, vtxPtr = 0;
    unsigned nV = 0, nI = 0, nC = 0;
    if (!Read(list + 0x10, &cmdPtr) || !Read(list + 0x28, &idxPtr) || !Read(list + 0x40, &vtxPtr) || !Read(list + 0x80, &nV) || !Read(list + 0x84, &nI) ||
        !Read(list + 0x88, &nC))
        return false;
    if (!nC)
        return true;
    if (!cmdPtr || nC > kMaxCmds)
        return false;
    static std::vector<unsigned char> cmds; // (the game thread only)
    static std::vector<uint16_t> idx;
    static std::vector<float> vtx;
    cmds.resize(static_cast<size_t>(nC) * 0x98);
    if (!ReadBytes(cmdPtr, cmds.data(), cmds.size()))
        return false;
    if (wantBox)
    {
        wantBox = idxPtr && vtxPtr && nI && nV && nI <= kMaxIdx && nV <= kMaxVtx;
        if (wantBox)
        {
            idx.resize(nI);
            vtx.resize(static_cast<size_t>(nV) * 6);
            wantBox = ReadBytes(idxPtr, idx.data(), idx.size() * 2) && ReadBytes(vtxPtr, vtx.data(), vtx.size() * 4);
        }
    }
    for (unsigned i = 0; i < nC; ++i)
    {
        const unsigned char* c = cmds.data() + static_cast<size_t>(i) * 0x98;
        uint32_t count = 0, start = 0;
        int base = 0;
        memcpy(&count, c + 0x84, 4);
        memcpy(&base, c + 0x8C, 4);
        memcpy(&start, c + 0x90, 4);
        if (!count)
            continue;
        if (wantHash)
            out->hash = HashStep(out->hash, count, start, base);
        if (steps)
            steps->push_back(Step{count, start, base});
        ++out->n;
        if (!wantBox || static_cast<unsigned long long>(start) + count > nI)
            continue;
        float mn[2] = {FLT_MAX, FLT_MAX}, mx[2] = {-FLT_MAX, -FLT_MAX};
        bool any = false;
        for (uint32_t k = start; k < start + count; ++k)
        {
            const long long v = static_cast<long long>(idx[k]) + base;
            if (v < 0 || v >= static_cast<long long>(nV))
                continue;
            const float* p = vtx.data() + static_cast<size_t>(v) * 6;
            if (!std::isfinite(p[0]) || !std::isfinite(p[1]))
                continue;
            mn[0] = std::min(mn[0], p[0]);
            mn[1] = std::min(mn[1], p[1]);
            mx[0] = std::max(mx[0], p[0]);
            mx[1] = std::max(mx[1], p[1]);
            any = true;
        }
        if (!any || (fullArea > 0.0f && (mx[0] - mn[0]) * (mx[1] - mn[1]) > fullArea))
            continue;
        out->box[0] = std::min(out->box[0], mn[0]);
        out->box[1] = std::min(out->box[1], mn[1]);
        out->box[2] = std::max(out->box[2], mx[0]);
        out->box[3] = std::max(out->box[3], mx[1]);
        out->boxOk = true;
    }
    return true;
}

// Where an element sits on its stage (the core's 16:9 rect, +0x328 / +0x318): its page, and whether it is in the middle band.
int PageOf(const float box[4], const float stage[4], bool* middle)
{
    *middle = false;
    if (stage[2] <= 1.0f || stage[3] <= 1.0f)
        return -1;
    const float fx = (0.5f * (box[0] + box[2]) - stage[0]) / stage[2], fy = (0.5f * (box[1] + box[3]) - stage[1]) / stage[3];
    if (fy > 0.67f)
        return fx < 0.33f ? kPageStatus : fx > 0.67f ? kPageWeapon : kPagePrompts;
    *middle = fy >= 0.33f;
    if (fx < 0.33f)
        return kPageTopLeft;
    if (fx > 0.67f)
        return kPageTopRight;
    return fy < 0.33f ? kPageCompass : -1; // (the middle of the screen: nobody's page -- the crosshair's place)
}

struct GState
{
    uintptr_t entry = 0, core = 0;
    int group = 0, idx = 0;
    long long t390 = 0;
    unsigned long long liveAt = 0;
    bool live = false;
    int page = -1;
    bool wheel = false;
    bool loot = false; // (2026-12-23, LOOT POPUP RELABELLED: #0/5)
    bool boxOk = false;
    float box[4] = {};
    float stage[4] = {};
    uint64_t hash[2] = {kFnv0, kFnv0};
    unsigned n[2] = {};
    bool hashOk = false;
    unsigned cmds = 0;
    // (2026-12-23, the RB menu LEARNT) drawing = live with a box of commands; the current / last drawing episode (GetTickCount64)
    bool drawing = false;
    unsigned long long drawFrom = 0, drawLast = 0;
    // (2026-12-23, RB WHEEL DETECTION) phx: a Phoenix-list-only entry (group kPhxGroup; never a region page's, only ever the wheel);
    // liveFrom: when its play time last started moving after being still (> 0.5 s)
    bool phx = false;
    unsigned long long liveFrom = 0;
    // (2026-12-25, FIRST-DRAW MATCHING) both render lists' draw steps, read every frame while live
    std::vector<Step> steps[2];
    bool stepsOk[2] = {};
};
struct PageRect
{
    float cur[4] = {};
    bool ok = false;
    unsigned long long smallerSince = 0;
};

void LabelOf(const GState& s, char* out, size_t n)
{
    if (s.group < 0)
        snprintf(out, n, "#H/%d", s.idx);
    else if (s.group == kPhxGroup) // (2026-12-23, RB WHEEL DETECTION: the Phoenix list's)
        snprintf(out, n, "#P/%d", s.idx);
    else
        snprintf(out, n, "#%d/%d", s.group, s.idx);
}

// Each page's rect: grows at once, shrinks only after 3 s of being smaller (the screen doesn't breathe with an animation).
void UpdatePageRect(PageRect& r, bool any, const float u[4], unsigned long long now)
{
    if (!any)
    {
        r.ok = false;
        r.smallerSince = 0;
        return;
    }
    const float t[4] = {u[0] - kPadPx, u[1] - kPadPx, u[2] + kPadPx, u[3] + kPadPx};
    if (!r.ok)
    {
        memcpy(r.cur, t, sizeof(t));
        r.ok = true;
        r.smallerSince = 0;
        return;
    }
    if (t[0] < r.cur[0] || t[1] < r.cur[1] || t[2] > r.cur[2] || t[3] > r.cur[3])
    {
        r.cur[0] = std::min(r.cur[0], t[0]);
        r.cur[1] = std::min(r.cur[1], t[1]);
        r.cur[2] = std::max(r.cur[2], t[2]);
        r.cur[3] = std::max(r.cur[3], t[3]);
    }
    const bool smaller = t[0] > r.cur[0] + 4.0f || t[1] > r.cur[1] + 4.0f || t[2] < r.cur[2] - 4.0f || t[3] < r.cur[3] - 4.0f;
    if (!smaller)
        r.smallerSince = 0;
    else if (!r.smallerSince)
        r.smallerSince = now;
    else if (now - r.smallerSince >= kShrinkMs)
    {
        memcpy(r.cur, t, sizeof(t));
        r.smallerSince = 0;
    }
}

// ---------------------------------------------------------------- THE RB MENU, LEARNT (2026-12-23; the game thread only)
// User: "the rb menu doesn't appear on the page, and right stick isn't consumed while it's open" -- the element the census called the
// RB menu (#0/5) was the loot popup. The RB menu is learnt from the pad instead: the RB presses the game was given (hooks.cpp's
// LastPadButtons: RB without LB -- LB+RB is another binding) against each element's drawing episodes (live, with a box of commands).
struct RbPress
{
    unsigned long long press = 0, release = 0;
    bool clean = false; // RB alone the whole time (LB never down with it)
};
RbPress g_rbNow;     // the press held now (press 0: none)
RbPress g_rbDone[4]; // the last released presses, newest first
std::unordered_map<int, int> g_rbHits; // element id -> RB presses it matched
std::vector<int> g_wheelList;          // the learnt ids (g_wheelIds / g_wheelCount publish them)
int ElemId(int group, int idx) { return ((group + 2) << 16) | (idx & 0xFFFF); }
bool IsWheel(int group, int idx) { return std::find(g_wheelList.begin(), g_wheelList.end(), ElemId(group, idx)) != g_wheelList.end(); }
// (2026-12-23 re-check; user: "RB Menu is still not appearing on the wrist screen") the RB-press list is the fallback for when the
// game's wheel state can't be read. Once the state has been readable for 10 s on end it decides alone: whatever the list learnt
// (maybe while the input manager was briefly unreadable, maybe wrongly) is cleared, with its hit counts -- learnt again only if the
// state becomes unreadable again. (GameFrame also ignores IsWheel while the state is readable.)
constexpr unsigned long long kRbListClearMs = 10000;
void ForgetRbListWhenKnown(unsigned long long now, bool stateKnown)
{
    static unsigned long long knownSince = 0;
    if (!stateKnown)
    {
        knownSince = 0;
        return;
    }
    if (!knownSince)
        knownSince = now;
    if (now - knownSince < kRbListClearMs || (g_wheelList.empty() && g_rbHits.empty()))
        return;
    static int logs = 0;
    if (!g_wheelList.empty() && logs++ < 10)
        BPVR_LOG("game hud: the game's RB wheel state has been readable for %.0f s -- the %zu element(s) learnt from RB presses are forgotten (the "
                 "game's state decides)",
                 kRbListClearMs / 1000.0, g_wheelList.size());
    g_wheelCount.store(0, std::memory_order_relaxed); // (the other threads read the count first)
    for (std::atomic<int>& id : g_wheelIds)
        id.store(0, std::memory_order_relaxed);
    g_wheelList.clear();
    g_rbHits.clear();
}
void RbPoll(unsigned long long now)
{
    const unsigned short b = hooks::LastPadButtons();
    const bool rb = (b & kPadRb) != 0, lb = (b & kPadLb) != 0;
    if (rb && !g_rbNow.press)
    {
        g_rbNow.press = now;
        g_rbNow.clean = !lb;
    }
    else if (rb && lb)
        g_rbNow.clean = false;
    if (!rb && g_rbNow.press)
    {
        g_rbNow.release = now;
        for (int k = 3; k > 0; --k)
            g_rbDone[k] = g_rbDone[k - 1];
        g_rbDone[0] = g_rbNow;
        g_rbNow = RbPress{};
    }
}
int CtxModeNow(); // (below)
// An element's drawing episode ended (from = its first scan drawing, end = its last): matched against the released RB presses.
void EpisodeEnded(const GState& s, unsigned long long from, unsigned long long end)
{
    if (!from || !end || s.wheel || s.phx || IsWheel(s.group, s.idx)) // (2026-12-23: a context-learnt wheel / a Phoenix-list entry: not here)
        return;
    // (2026-12-23 review: the fallback only -- while the game's wheel state is readable it decides, and a wrong guess here (an
    // element popping up after a short RB tap) would hide that HUD element for the session)
    if (CtxModeNow() >= 0)
        return;
    static int logs = 0;
    for (const RbPress& p : g_rbDone)
    {
        if (!p.press || !p.release || !p.clean)
            continue;
        const long long ds = static_cast<long long>(from) - static_cast<long long>(p.press);
        const long long de = static_cast<long long>(end) - static_cast<long long>(p.release);
        if (ds < -kRbStartEarlyMs || ds > kRbStartLateMs || de < -kRbStopEarlyMs || de > kRbStopLateMs)
            continue;
        char label[24];
        LabelOf(s, label, sizeof(label));
        const int id = ElemId(s.group, s.idx), hits = ++g_rbHits[id];
        if (logs++ < 40)
            BPVR_LOG("game hud: element %s drew with an RB press (from %+.2f s after the press to %+.2f s after the release) -- %d of %d to learn it "
                     "as the RB menu",
                     label, ds / 1000.0, de / 1000.0, hits, kRbHitsToLearn);
        if (hits >= kRbHitsToLearn && static_cast<int>(g_wheelList.size()) < kMaxWheels)
        {
            const int k = static_cast<int>(g_wheelList.size());
            g_wheelList.push_back(id);
            g_wheelIds[k].store(id, std::memory_order_relaxed);
            g_wheelCount.store(k + 1, std::memory_order_relaxed);
            BPVR_LOG("game hud: learnt the RB menu = %s (%d RB presses; kept for this session: it pops up on the screen and the right stick goes to "
                     "the game while it draws)",
                     label, hits);
        }
        return; // (one press an episode)
    }
}

// ---------------------------------------------------------------- RB WHEEL DETECTION (2026-12-23; the game thread only)
// User: "RB Menu is still not appearing on the wrist screen". The 20:25 session's RB presses opened the wheel (its movie went LIVE
// ~0.345 s into each hold) but the learning above never fired: the movie isn't in HudEntries' list, and the timing windows were
// too tight. Now the game's own wheel state decides (the input contexts its state object pushes), and the movie that starts
// playing with a push is learnt as that mode's picture.
struct CtxPush
{
    unsigned long long at = 0; // when this mode was entered (0: never)
    bool captured = false;     // hudcap was capturing then (the elements' play times were being read)
    bool evaluated = false, checked = false;
    bool swapped = false;      // (2026-12-23 review) a Y swap: entered from the other mode (its movie may be playing already)
};
CtxPush g_ctxPush[3];
uintptr_t g_ctxWheelEntry[3] = {}; // the learnt element's entry per mode (1 item wheel, 2 team orders); published as g_ctxWheelIds
bool g_rewalk = false;             // re-read the entry lists at once (a push)
unsigned long long g_ctxClosedAt = 0; // (2026-12-23 re-check) when the wheel last closed (all three contexts popped; 0: not since a push)
// (2026-12-23 re-check) the real wheel's play time runs ~1 s past the close: a learnt element whose play time still moves 2 s after
// the close isn't the wheel -- forgotten (learnt again at the next push)
constexpr unsigned long long kWheelClosedLiveMs = 2000;
const char* CtxModeName(int m) { return m == 1 ? "item wheel" : m == 2 ? "team orders" : "closed"; }
// The game's wheel state as last read (-1: not known -- never read, or not for 0.5 s).
int CtxModeNow()
{
    const unsigned long long at = g_ctxAt.load(std::memory_order_relaxed), t = GetTickCount64();
    if (!at || (t > at && t - at > kCtxStaleMs))
        return -1;
    return g_ctxMode.load(std::memory_order_relaxed);
}
// Each game frame (captured or not): the pushed contexts -> g_ctxMode / g_ctxAt; each change logged with its time.
void ReadWheelContexts(unsigned long long now)
{
    static int logs = 0, failLogs = 0;
    static unsigned long long openAt = 0;
    int ids[64], layers[64];
    const int n = game::InputContextsPushed(ids, layers, 64);
    if (n == -2)
        return; // (busy: the last value kept -- 0.5 s of busy reads and it counts as not known)
    if (n < 0)
    {
        if (failLogs++ < 1)
            BPVR_LOG("game hud: RB wheel: the game's input manager can't be read -- the RB wheel is told by the fallbacks (learnt from RB presses / RB "
                     "held)");
        return;
    }
    int mode = 0, ctx = 0;
    for (int k = 0; k < n; ++k) // (bottom layer first: the top-most wheel context wins)
        if (ids[k] == kCtxItems || ids[k] == kCtxOrdersA || ids[k] == kCtxOrdersB)
        {
            mode = ids[k] == kCtxItems ? 1 : 2;
            ctx = ids[k];
        }
    const int was = g_ctxMode.exchange(mode, std::memory_order_relaxed);
    g_ctxAt.store(now, std::memory_order_relaxed);
    if (mode == was)
        return;
    if (mode > 0)
    {
        CtxPush& p = g_ctxPush[mode];
        p = CtxPush{};
        p.at = now;
        p.captured = g_active.load(std::memory_order_relaxed);
        p.swapped = was > 0;
        g_rewalk = true;
        if (!was)
            openAt = now;
        g_ctxClosedAt = 0;
    }
    else if (was > 0)
        g_ctxClosedAt = now; // (2026-12-23 re-check: WheelLearnStep's closed-and-still-live test)
    if (logs++ < 300)
    {
        if (mode > 0)
        {
            char held[48] = "RB not held";
            if (g_rbNow.press)
                snprintf(held, sizeof(held), "RB held %.2f s%s", (now - g_rbNow.press) / 1000.0, g_rbNow.clean ? "" : " (with LB)");
            BPVR_LOG("game hud: RB wheel OPEN -- %s (game input context 0x%X pushed%s; %s; game HUD %s)", CtxModeName(mode), ctx, was ? ", swapped" : "",
                     held, g_active.load(std::memory_order_relaxed) ? "captured" : "not captured: no picture, the right stick still goes to the game");
        }
        else
            BPVR_LOG("game hud: RB wheel CLOSED (contexts 0x32-0x34 popped; open %.2f s)", openAt ? (now - openAt) / 1000.0 : 0.0);
    }
}
// An element's box (its commands' vertices, full-target commands left out), command count and stage, read now.
bool ReadElemNow(uintptr_t core, float fullArea, float box[4], unsigned* cmds, float stage[4])
{
    uintptr_t l[2] = {};
    Read(core + 0x88 + 0x140, &l[0]);
    Read(core + 0x88 + 0x148, &l[1]);
    box[0] = box[1] = FLT_MAX;
    box[2] = box[3] = -FLT_MAX;
    *cmds = 0;
    bool ok = false;
    for (int k = 0; k < 2; ++k)
    {
        ListRead lr;
        if (!ReadList(l[k], true, false, fullArea, &lr))
            continue;
        *cmds = std::max(*cmds, lr.n);
        if (lr.boxOk)
        {
            box[0] = std::min(box[0], lr.box[0]);
            box[1] = std::min(box[1], lr.box[1]);
            box[2] = std::max(box[2], lr.box[2]);
            box[3] = std::max(box[3], lr.box[3]);
            ok = true;
        }
    }
    int pos[2] = {}, size[2] = {};
    ReadBytes(core + 0x328, pos, sizeof(pos));
    ReadBytes(core + 0x318, size, sizeof(size));
    stage[0] = static_cast<float>(pos[0]);
    stage[1] = static_cast<float>(pos[1]);
    stage[2] = static_cast<float>(size[0]);
    stage[3] = static_cast<float>(size[1]);
    return ok && *cmds > 0;
}
void PublishCtxWheel(int mode, const GState* s)
{
    g_ctxWheelEntry[mode] = s ? s->entry : 0;
    g_ctxWheelIds[mode].store(s ? ElemId(s->group, s->idx) : 0, std::memory_order_relaxed);
}
// After GameFrame's element pass (captured only): the open mode's element -- learnt 0.7 s after its push (the element whose play
// time started moving within -0.2..+0.7 s of it: Phoenix-list-only ones first, then centred on the stage, then the nearest the
// centre), checked once 1 s after each push (not live: forgotten, learnt again).
// (2026-12-23 review) After a push, the entry lists are read again every ~100 ms until its learning step has run (+0.7 s), not only
// on the push frame: a movie the game links a frame or more late is still a candidate.
constexpr unsigned long long kWheelRewalkMs = 100;
bool WheelRewalkWanted(unsigned long long now)
{
    for (int m = 1; m <= 2; ++m)
    {
        const CtxPush& p = g_ctxPush[m];
        if (p.at && p.captured && !p.evaluated && !g_ctxWheelEntry[m] && now <= p.at + static_cast<unsigned long long>(kWheelLearnToMs))
            return true;
    }
    return false;
}
void WheelLearnStep(std::unordered_map<uintptr_t, GState>& st, const std::vector<GEnt>& ents, unsigned long long now, float fullArea)
{
    static int logs = 0;
    // (2026-12-23 review: a learnt element is kept by its entry while the entry is in the lists -- its player at +0x48 may be null
    // while the wheel is closed, which drops it from `st` only; forgotten when the entry itself is gone)
    for (int m = 1; m <= 2; ++m)
        if (g_ctxWheelEntry[m] &&
            std::find_if(ents.begin(), ents.end(), [m](const GEnt& ge) { return ge.entry == g_ctxWheelEntry[m]; }) == ents.end())
        {
            if (logs++ < 60)
                BPVR_LOG("game hud: RB wheel (%s): its element is gone from the lists -- learnt again at the next push", CtxModeName(m));
            PublishCtxWheel(m, nullptr);
        }
    const int mode = CtxModeNow();
    // (2026-12-23 re-check) closed: a mode's learnt element whose play time still moves more than 2 s after the close isn't the
    // wheel (the real one stops ~1 s past it) -- forgotten at once, learnt again at the next push
    if (mode == 0 && g_ctxClosedAt && now >= g_ctxClosedAt + kWheelClosedLiveMs)
        for (int m = 1; m <= 2; ++m)
        {
            if (!g_ctxWheelEntry[m])
                continue;
            const auto it = st.find(g_ctxWheelEntry[m]);
            if (it == st.end() || !it->second.live || it->second.liveAt < g_ctxClosedAt + kWheelClosedLiveMs)
                continue;
            char label[24];
            LabelOf(it->second, label, sizeof(label));
            if (logs++ < 60)
                BPVR_LOG("game hud: RB wheel (%s): its element %s is still playing %.2f s after the wheel closed -- not the wheel, forgotten (learnt "
                         "again at the next push)",
                         CtxModeName(m), label, (static_cast<long long>(it->second.liveAt) - static_cast<long long>(g_ctxClosedAt)) / 1000.0);
            PublishCtxWheel(m, nullptr);
            it->second.wheel = false; // (this frame's pages too; GameFrame recomputes it from the entries next frame)
        }
    if (mode < 1 || mode > 2)
        return;
    CtxPush& p = g_ctxPush[mode];
    if (!p.at || !p.captured)
        return;
    if (g_ctxWheelEntry[mode])
    {
        if (!p.checked && now >= p.at + kWheelRecheckMs)
        {
            p.checked = true;
            const auto it = st.find(g_ctxWheelEntry[mode]);
            char label[24] = "-";
            if (it != st.end())
                LabelOf(it->second, label, sizeof(label));
            if (it != st.end() && it->second.live)
            {
                if (logs++ < 60)
                    BPVR_LOG("game hud: RB wheel (%s): its element %s is live (play time started %+.2f s from the push, %u cmds)", CtxModeName(mode), label,
                             it->second.liveFrom ? (static_cast<long long>(it->second.liveFrom) - static_cast<long long>(p.at)) / 1000.0 : 0.0,
                             it->second.cmds);
            }
            else
            {
                if (logs++ < 60)
                    BPVR_LOG("game hud: RB wheel (%s): its element %s did NOT go live within 1 s of the push -- forgotten, learnt again", CtxModeName(mode),
                             label);
                PublishCtxWheel(mode, nullptr);
                p.evaluated = false;
            }
        }
        if (g_ctxWheelEntry[mode])
            return;
    }
    if (p.evaluated || now < p.at + static_cast<unsigned long long>(kWheelLearnToMs))
        return;
    p.evaluated = true;
    struct Cand
    {
        GState* s;
        long long dt;
        unsigned cmds;
        bool centred;
        float dist;
        float box[4];
        bool other; // (2026-12-23 review) the other mode's learnt element
    };
    std::vector<Cand> c;
    const uintptr_t otherEntry = g_ctxWheelEntry[3 - mode];
    for (auto& kv : st)
    {
        GState& s = kv.second;
        if (!s.live || !s.liveFrom || s.loot)
            continue;
        // (2026-12-23 review) the other mode's learnt element stays a candidate (items and team orders may share one movie), and
        // after a Y swap it counts even though its play time started before this push (already playing); left out below when
        // another candidate exists.
        const bool other = otherEntry && s.entry == otherEntry;
        const long long dt = static_cast<long long>(s.liveFrom) - static_cast<long long>(p.at);
        if ((dt < kWheelLearnFromMs || dt > kWheelLearnToMs) && !(other && p.swapped))
            continue;
        Cand k{&s, dt, 0, false, 2.0f, {}, other};
        float stage[4];
        if (!ReadElemNow(s.core, fullArea, k.box, &k.cmds, stage))
            continue;
        if (stage[2] > 1.0f && stage[3] > 1.0f)
        {
            const float fx = (0.5f * (k.box[0] + k.box[2]) - stage[0]) / stage[2], fy = (0.5f * (k.box[1] + k.box[3]) - stage[1]) / stage[3];
            k.centred = std::fabs(fx - 0.5f) < 0.25f && std::fabs(fy - 0.5f) < 0.3f;
            k.dist = std::hypot(fx - 0.5f, fy - 0.5f);
        }
        c.push_back(k);
    }
    // (2026-12-23 review) the other mode's element only when it is the only candidate (a shared movie)
    if (c.size() > 1)
        c.erase(std::remove_if(c.begin(), c.end(), [](const Cand& k) { return k.other; }), c.end());
    std::sort(c.begin(), c.end(), [](const Cand& a, const Cand& b) {
        if (a.s->phx != b.s->phx)
            return a.s->phx;
        if (a.centred != b.centred)
            return a.centred;
        return a.dist < b.dist;
    });
    std::string list;
    for (size_t i = 0; i < c.size() && i < 8; ++i)
    {
        char label[24], t[160];
        LabelOf(*c[i].s, label, sizeof(label));
        snprintf(t, sizeof(t), " | %s %+.2f s, %u cmds, %.0f,%.0f %.0fx%.0f%s", label, c[i].dt / 1000.0, c[i].cmds, c[i].box[0], c[i].box[1],
                 c[i].box[2] - c[i].box[0], c[i].box[3] - c[i].box[1], c[i].centred ? " centred" : "");
        list += t;
    }
    if (c.empty())
    {
        if (logs++ < 60)
            BPVR_LOG("game hud: RB wheel (%s): no element's play time started within -0.2..+0.7 s of the push -- its picture not learnt (again at the "
                     "next push)",
                     CtxModeName(mode));
        return;
    }
    char label[24];
    LabelOf(*c[0].s, label, sizeof(label));
    PublishCtxWheel(mode, c[0].s);
    c[0].s->wheel = true;
    if (logs++ < 60)
        BPVR_LOG("game hud: learnt the RB wheel (%s) = %s (%zu candidate(s), first taken:%s)", CtxModeName(mode), label, c.size(), list.c_str());
    // (its draw runs: the buffers not matched to an element yet are asked about again at once -- their 30 quick tries may be spent)
    std::lock_guard<std::mutex> lock(g_vbMutex);
    for (VbEntry& e : g_vbs)
        if (!e.core)
        {
            e.tries = 0;
            e.nextSubmit = 0;
        }
}
// BUFFER PATH SEARCH (2026-12-25, diagnostic; user: "Can we not find the hud elements more statically, in code rather than buffer?").
// A run's vertex buffer is learnt a frame or more after it first draws (the game thread's answer), so an element whose text changes --
// the game re-makes its buffer -- shows in the view for those frames. If the element's own data points at its D3D buffer, the game
// thread can publish element -> buffer before the render thread draws it. Each time a run is matched, the qwords reachable from the
// core (0x600 bytes), its render list [core+0x1C8] and partner [core+0x1D0] (0x200 each) and one / two pointer levels below them are
// searched for the buffer's address; each distinct path is logged. Reads only, the game thread, at match events (~2 a minute).
bool HeapPtr(uint64_t p) { return p >= 0x10000 && p < 0x00007FF000000000ull && (p & 7) == 0; }
void FindBufferPath(uintptr_t core, const void* vb, const char* label)
{
    static std::vector<std::string> paths; // (the game thread only)
    static std::vector<int> hits;
    static int searches = 0, misses = 0;
    const uint64_t want = reinterpret_cast<uint64_t>(vb);
    if (!core || !want || searches >= 400)
        return;
    ++searches;
    struct Root
    {
        const char* name;
        uintptr_t at;
        size_t bytes;
        int depth;
    };
    uintptr_t list = 0, partner = 0;
    Read(core + 0x1C8, &list);
    Read(core + 0x1D0, &partner);
    const Root roots[3] = {{"core", core, 0x600, 1}, {"list [core+0x1C8]", list, 0x200, 2}, {"partner [core+0x1D0]", partner, 0x200, 2}};
    std::vector<std::string> found;
    uint64_t a[0xC0], b[0x40], c[0x20];
    for (const Root& r : roots)
    {
        if (!HeapPtr(r.at) || !ReadBytes(r.at, a, r.bytes))
            continue;
        const size_t na = r.bytes / 8;
        for (size_t i = 0; i < na; ++i)
        {
            char path[160];
            if (a[i] == want)
            {
                snprintf(path, sizeof(path), "%s+0x%zX", r.name, i * 8);
                found.emplace_back(path);
                continue;
            }
            if (!HeapPtr(a[i]) || !ReadBytes(a[i], b, sizeof(b)))
                continue;
            for (size_t j = 0; j < 0x40; ++j)
            {
                if (b[j] == want)
                {
                    snprintf(path, sizeof(path), "[%s+0x%zX]+0x%zX", r.name, i * 8, j * 8);
                    found.emplace_back(path);
                    continue;
                }
                if (r.depth < 2 || !HeapPtr(b[j]) || !ReadBytes(b[j], c, sizeof(c)))
                    continue;
                for (size_t k = 0; k < 0x20; ++k)
                    if (c[k] == want)
                    {
                        snprintf(path, sizeof(path), "[[%s+0x%zX]+0x%zX]+0x%zX", r.name, i * 8, j * 8, k * 8);
                        found.emplace_back(path);
                    }
            }
        }
    }
    if (found.empty())
    {
        if (misses++ < 30)
            BPVR_LOG("game hud: buffer path search: %s's buffer %p NOT reachable from its core %p (list %p, partner %p; depth 2) [%d searches]", label, vb,
                     reinterpret_cast<void*>(core), reinterpret_cast<void*>(list), reinterpret_cast<void*>(partner), searches);
        return;
    }
    std::string all;
    for (const std::string& f : found)
    {
        size_t idx = 0;
        while (idx < paths.size() && paths[idx] != f)
            ++idx;
        if (idx == paths.size())
        {
            paths.push_back(f);
            hits.push_back(0);
        }
        ++hits[idx];
        all += all.empty() ? "" : ", ";
        all += f + " (x" + std::to_string(hits[idx]) + ")";
    }
    static int logs = 0;
    if (logs++ < 80)
        BPVR_LOG("game hud: buffer path search: %s's buffer %p found at %s [%d searches, %d not found]", label, vb, all.c_str(), searches, misses);
}

void Answer(const std::vector<LearnReq>& reqs, const std::unordered_map<uintptr_t, GState>& st)
{
    static int logs = 0, ambiguous = 0; // (the game thread only)
    for (const LearnReq& q : reqs)
    {
        std::vector<const GState*> m;
        for (const auto& kv : st)
        {
            const GState& s = kv.second;
            if (!s.live || !s.hashOk)
                continue;
            if ((s.hash[0] == q.hash && s.n[0] == q.n) || (s.hash[1] == q.hash && s.n[1] == q.n))
                m.push_back(&s);
        }
        char label[24] = "-";
        if (m.size() == 1)
            LabelOf(*m[0], label, sizeof(label));
        std::lock_guard<std::mutex> lock(g_vbMutex);
        for (VbEntry& e : g_vbs)
        {
            if (e.vb != q.vb || e.ib != q.ib)
                continue;
            bool still = false;
            for (const GState* s : m)
                still |= s->core == e.core;
            if (e.core && still)
                e.misses = 0;
            else if (m.size() == 1)
            {
                if (logs++ < 120)
                    BPVR_LOG("game hud: draw run (vertex buffer %p, %u draws) = HUD element %s (%s)%s", static_cast<void*>(q.vb), q.n, label,
                             PageName(RolePage(m[0]->wheel, m[0]->loot, m[0]->page)), e.core ? " -- REMAPPED (it was another element)" : "");
                e.core = m[0]->core;
                e.misses = 0;
                FindBufferPath(e.core, q.vb, label);
            }
            else if (e.core && m.empty())
            {
                // (its element still has a list of the run's length: its text changed between the run and this read -- not a miss)
                bool sameLength = false;
                for (const auto& kv : st)
                    if (kv.second.core == e.core && kv.second.hashOk)
                        sameLength = kv.second.n[0] == q.n || kv.second.n[1] == q.n;
                if (!sameLength && ++e.misses >= 5)
                {
                    if (logs++ < 120)
                        BPVR_LOG("game hud: draw run (vertex buffer %p) no longer matches its element (5 checks) -- forgotten", static_cast<void*>(q.vb));
                    e.core = 0;
                    e.misses = 0;
                    e.tries = 0;
                }
            }
            else if (!e.core && m.size() > 1 && ambiguous++ < 20)
                BPVR_LOG("game hud: draw run (vertex buffer %p, %u draws) matches %zu HUD elements -- not taken", static_cast<void*>(q.vb), q.n, m.size());
            break;
        }
    }
}

// ================================================================ the panel (recording threads)
unsigned WantedSamples(ID3D11Device* dev)
{
    if (!settings::kVrHudGameHudMsaa)
        return 1;
    UINT q1 = 0, q2 = 0;
    if (SUCCEEDED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &q1)) && q1 &&
        SUCCEEDED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_D24_UNORM_S8_UINT, 4, &q2)) && q2)
        return 4;
    return 1;
}
// (under g_panelMutex)
bool MakePanel(ID3D11Device* dev, unsigned samples)
{
    g_panel.Release();
    ++g_panelGen; // (2026-12-23, review hud-render[4]: runs of the old panel stop replaying)
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kPanelW;
    d.Height = kPanelH;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = samples;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &g_panel.tex)) && g_panel.tex && SUCCEEDED(dev->CreateRenderTargetView(g_panel.tex, nullptr, &g_panel.rtv)) &&
              g_panel.rtv;
    if (ok)
    {
        d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &g_panel.ds)) && g_panel.ds && SUCCEEDED(dev->CreateDepthStencilView(g_panel.ds, nullptr, &g_panel.dsv)) &&
             g_panel.dsv;
    }
    for (int k = 0; ok && k < 2; ++k)
    {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = k ? 512u : 64u;
        b.Usage = D3D11_USAGE_DEFAULT;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ok = SUCCEEDED(dev->CreateBuffer(&b, nullptr, k ? &g_panel.cb9 : &g_panel.cb6)) && (k ? g_panel.cb9 : g_panel.cb6);
    }
    if (!ok)
    {
        g_panel.Release();
        if (g_panelFails.fetch_add(1) < 3)
            BPVR_ERROR("game hud: the %dx%d panel (%u samples) NOT made -- no game HUD screen%s", kPanelW, kPanelH, samples,
                       g_panelFails.load() >= 3 ? " (no more tries this session)" : "");
        return false;
    }
    g_panel.dev = dev;
    g_panel.samples = samples;
    static int logs = 0;
    if (logs++ < 20)
        BPVR_LOG("game hud: panel %dx%d made (%u sample%s, D24S8 stencil)", kPanelW, kPanelH, samples, samples > 1 ? "s" : "");
    return true;
}

// The element rect into the panel's content area, aspect kept: UI pixel p -> panel pixel o + (p - r) s, by the viewport alone
// (Phoenix's ViewProj maps the UI target's pixels onto the viewport). D3D11's viewport bounds: TopLeft >= -32768, TopLeft + size
// <= 32767 -- s is held under both.
bool MakeMapping(const float rect[4], unsigned uiW, unsigned uiH, Mapping* m)
{
    const float rw = rect[2] - rect[0], rh = rect[3] - rect[1];
    if (rw < 2.0f || rh < 2.0f || !uiW || !uiH)
        return false;
    const float cx0 = static_cast<float>(kMargin), cy0 = static_cast<float>(kMargin);
    const float cw = static_cast<float>(kPanelW - 2 * kMargin), ch = static_cast<float>(kPanelH - 2 * kMargin - kDots);
    float s = std::clamp(std::min(cw / rw, ch / rh), kMinScale, kMaxScale);
    s = std::min(s, 32000.0f / std::max(1.0f, rect[0]));
    s = std::min(s, (32767.0f - static_cast<float>(kPanelW)) / std::max(1.0f, static_cast<float>(uiW) - rect[0]));
    // (2026-12-23, review hud-render[3]) and the same bounds for Y: only X was held, so a small element on a UI target taller than
    // about 4700 px (SteamVR's resolution slider high) gave TopLeftY + Height past 32767 -- an invalid viewport, the element lost
    s = std::min(s, 32000.0f / std::max(1.0f, rect[1]));
    s = std::min(s, (32767.0f - static_cast<float>(kPanelH)) / std::max(1.0f, static_cast<float>(uiH) - rect[1]));
    const float ox = cx0 + 0.5f * (cw - rw * s), oy = cy0 + 0.5f * (ch - rh * s);
    m->s = s;
    m->vx = ox - rect[0] * s;
    m->vy = oy - rect[1] * s;
    m->vw = static_cast<float>(uiW) * s;
    m->vh = static_cast<float>(uiH) * s;
    m->sc = D3D11_RECT{kMargin, kMargin, kPanelW - kMargin, kPanelH - kMargin - kDots};
    memcpy(m->rect, rect, sizeof(m->rect));
    return true;
}

// A member run of the shown page starts: join the panel's pass, start a new one (cleared: the plate, stencil 0), or -- a second
// view's pass in the same Present -- skip it (one view per Present).
// (2026-12-23, review hud-render[2]) THE SKIP IS THE REPEATING CONTEXT'S ONLY: a repeat of an element already in the pass, in the
// pass's own Present, marks the context it came from as recording another view (its runs are skipped for the rest of that
// Present); every other context keeps joining. The context that started the pass is marked only when it repeats an element it
// drew itself (its own next view); its repeat of an element another context drew first leaves out that one run. One global skip
// let a second view recorded at the same time on another deferred context cancel the rest of the first view's pass (the panel
// kept only what came before the overlap). Still one replay per element per Present.
bool StartMember(Run& r, ID3D11DeviceContext* c, uintptr_t core, int page, const float rect[4], bool rectOk, unsigned uiW, unsigned uiH)
{
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    if (!dev)
        return false;
    const unsigned samples = WantedSamples(dev);
    std::lock_guard<std::mutex> lock(g_panelMutex);
    if (!g_panel.tex || g_panel.dev != dev || g_panel.samples != samples)
    {
        if (g_panelFails.load(std::memory_order_relaxed) >= 3 || !MakePanel(dev, samples))
        {
            dev->Release();
            return false;
        }
    }
    dev->Release();
    const unsigned epoch = g_epoch.load(std::memory_order_relaxed);
    const long long tus = NowUs();
    const bool gap = tus - g_panel.lastStartUs > kPassGapUs;
    g_panel.lastStartUs = tus;
    if (g_panel.skipEpoch == epoch && g_panel.passPage == page &&
        std::find(g_panel.skipCtx.begin(), g_panel.skipCtx.end(), c) != g_panel.skipCtx.end()) // (2026-12-23, review hud-render[2]: this context only)
    {
        g_skipViews.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto at = std::find(g_panel.drawn.begin(), g_panel.drawn.end(), core);
    const bool repeat = at != g_panel.drawn.end();
    // (a new pass: another page, an element drawn twice, or -- an element new to the page drawn first in a frame -- a gap in the
    // recording since the last member with a Present in between)
    if (page == g_panel.passPage && !repeat && !(gap && epoch != g_panel.passEpoch))
    {
        g_panel.drawn.push_back(core); // (joins the pass)
        g_panel.drawnBy.push_back(c);  // (2026-12-23, review hud-render[2])
    }
    else
    {
        if (page == g_panel.passPage && g_panel.passEpoch == epoch)
        {
            // (a second view in this Present -- a repeat: its runs aren't drawn again. 2026-12-23, review hud-render[2]: only this context's;
            // the pass's other contexts keep joining, and the context that started the pass, repeating an element another context
            // drew first, only leaves this run out. Not in skipCtx yet: a listed context returned above.)
            const size_t k = static_cast<size_t>(at - g_panel.drawn.begin());
            const bool otherFirst = c == g_panel.passCtx && k < g_panel.drawnBy.size() && g_panel.drawnBy[k] != c;
            if (!otherFirst)
            {
                if (g_panel.skipEpoch != epoch)
                {
                    g_panel.skipEpoch = epoch;
                    g_panel.skipCtx.clear();
                }
                g_panel.skipCtx.push_back(c);
            }
            g_skipViews.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        Mapping m;
        if (!rectOk || !MakeMapping(rect, uiW, uiH, &m))
            return false;
        c->ClearRenderTargetView(g_panel.rtv, kPlate);
        c->ClearDepthStencilView(g_panel.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
        g_panel.passPage = page;
        g_panel.passEpoch = epoch;
        g_panel.skipEpoch = ~0u;
        g_panel.skipCtx.clear(); // (2026-12-23, review hud-render[2]: the pass is this context's)
        g_panel.passCtx = c;
        g_panel.drawn.assign(1, core);
        g_panel.drawnBy.assign(1, c);
        g_panel.map = m;
        g_passes.fetch_add(1, std::memory_order_relaxed);
    }
    r.map = g_panel.map;
    r.panelGen = g_panelGen; // (2026-12-23, review hud-render[4]: no references kept by the run -- Replay takes them per draw)
    return true;
}

// A run ends: its hash goes to the game thread when its buffers are unknown (throttled) or due a check.
void EndRun(Run& r)
{
    if (r.submit && r.vb && r.n)
    {
        std::lock_guard<std::mutex> lock(g_learnMutex);
        bool dup = false;
        for (LearnReq& q : g_learn)
            if (q.vb == r.vb && q.ib == r.ib)
            {
                q.hash = r.hash;
                q.n = r.n;
                dup = true;
            }
        if (!dup && g_learn.size() < 32)
            g_learn.push_back({r.vb, r.ib, r.hash, r.n});
        g_learnPending.store(true, std::memory_order_relaxed);
    }
    r = Run{}; // (2026-12-23, review hud-render[4]: a run holds no references to let go)
}

void BeginRun(Run& r, ID3D11DeviceContext* c, ID3D11Resource* vb, unsigned uiW, unsigned uiH)
{
    r.ctx = c;
    r.vb = vb;
    if (!vb)
        return;
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOff = 0;
    c->IAGetIndexBuffer(&ib, &ibFmt, &ibOff);
    if (ib)
        ib->Release(); // (compared only; bound, so alive)
    r.ib = ib;
    g_runs.fetch_add(1, std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    uintptr_t core = 0;
    {
        std::lock_guard<std::mutex> lock(g_vbMutex);
        VbEntry* e = nullptr;
        for (VbEntry& q : g_vbs)
            if (q.vb == vb && q.ib == r.ib)
                e = &q;
        if (!e)
        {
            // (a slot not seen for 10 s is free; else the oldest one goes)
            VbEntry* slot = nullptr;
            for (VbEntry& q : g_vbs)
                if (now - q.seen > kVbForgetMs && (!slot || q.seen < slot->seen))
                    slot = &q;
            if (!slot && g_vbs.size() < 64)
            {
                g_vbs.push_back(VbEntry{});
                slot = &g_vbs.back();
            }
            if (!slot)
            {
                slot = &g_vbs[0];
                for (VbEntry& q : g_vbs)
                    if (q.seen < slot->seen)
                        slot = &q;
            }
            *slot = VbEntry{};
            slot->vb = vb;
            slot->ib = r.ib;
            e = slot;
        }
        e->seen = now;
        core = e->core;
        if (now >= e->nextSubmit)
        {
            r.submit = true;
            e->nextSubmit = now + (core ? kVerifyMs : e->tries < 30 ? 100 : 2000);
            if (!core)
                ++e->tries;
        }
    }
    if (!core)
    {
        // FIRST-DRAW MATCHING (2026-12-25): followed against the published lists from its first draw (OnHudDraw)
        if (settings::kVrHudGameHudHide && settings::kVrHudGameHudFirstDraw)
        {
            {
                std::lock_guard<std::mutex> lock(g_matchMutex);
                r.match = g_match;
            }
            const size_t n = r.match ? std::min<size_t>(r.match->lists.size(), 64) : 0;
            r.cand = n >= 64 ? ~0ull : (1ull << n) - 1ull;
            r.probe = n > 0;
            if (r.probe)
                g_firstRuns.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    g_runsKnown.fetch_add(1, std::memory_order_relaxed);
    r.core = core;
    int page = -1;
    bool wheel = false, loot = false, found = false, rectOk = false;
    float rect[4] = {};
    const int want = g_wantPage.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_pubMutex);
        for (const Elem& el : g_pub)
            if (el.core == core)
            {
                page = el.page;
                wheel = el.wheel;
                loot = el.loot;
                found = true;
                break;
            }
        if (want >= 0 && want < kPages && g_pageRectOk[want])
        {
            rectOk = true;
            memcpy(rect, g_pageRect[want], sizeof(rect));
        }
    }
    if (!found)
        return; // (its element isn't live on the game side right now: drawn as the game draws it)
    // HIDE IN THE VIEW: the pages turned on (the region pages; "Whole HUD" only shows) and the RB menu (shown automatically, or
    // -- 2026-12-23, RB MENU PAGE -- its page turned on); (2026-12-23, LOOT POPUP RELABELLED) the loot popup with its pop-up on
    // (2026-12-23 re-check: stamped before HideElem / MemberOf -- their RB menu rule asks WheelUp, which in the fallback is this stamp)
    if (wheel)
        g_wheelAt.store(now, std::memory_order_relaxed); // (2026-12-23: whatever the setting -- WheelOpen adds it, WheelDrawn doesn't)
    r.hide = HideElem(wheel, loot, page);
    if (loot)
        g_lootAt.store(now, std::memory_order_relaxed); // (LootOpen adds the setting)
    const bool member = MemberOf(want, wheel, loot, page);
    if (member)
        r.replay = StartMember(r, c, core, want, rect, rectOk, uiW, uiH);
}

// The pixel constants written last on this context (else on any).
bool ShadowOf(ID3D11DeviceContext* c, bool nine, unsigned char* out)
{
    for (const CbShadow& s : t_cb)
        if (s.ctx == c && (nine ? s.ok9 : s.ok6))
        {
            memcpy(out, nine ? s.b9 : s.b6, nine ? 512 : 64);
            return true;
        }
    std::lock_guard<std::mutex> lock(g_cbMutex);
    if (!(nine ? g_cbAny.ok9 : g_cbAny.ok6))
        return false;
    memcpy(out, nine ? g_cbAny.b9 : g_cbAny.b6, nine ? 512 : 64);
    return true;
}
// The Phoenix pixel constant buffers are singletons (census: one object each for every draw): taken from a matched HUD element's
// draw's slots 6 / 9, by size (64 / 512 bytes).
// (2026-12-23, review hud-render[5]) HELD, AND LET GO WITH THE PANEL: the learnt buffer is AddRef'd (as the scissor twins' keys
// are), so its address can't be taken by another buffer while it is compared -- OnUpdate's fixed 64 / 512-byte copy can't over-read
// a smaller buffer at a reused address -- and ReleaseAll lets both go, so they are learnt again when the capture is back (a buffer
// the game re-made meanwhile is found). Two threads learning at once: one keeps its reference.
// (2026-12-23, review hud-render[5], finished: hudeye.cpp softmask::Learn's safety) ONLY FROM A Phoenix_ PIXEL SHADER's draw
// (nvg::ShaderName of the bound shader; by size alone only while the shader names aren't read yet), and RE-CHECKED every 256th
// matched draw (OnHudDraw, g_cbTick): a bound buffer other than the learnt one that passes the same tests replaces it -- the game
// re-made it, or a size-only learn took another system's buffer -- the new one AddRef'd and swapped in (compare-exchange from the
// old one: a thread that lost the race lets its own go), the old one let go, one log line per change (re-learns: 16). The CPU copies
// (CbShadow) stay: the last contents the game wrote into its Phoenix constants, until it writes the new buffer.
// The bound pixel shader, asked once per check (*state -1 until then): 1 a Phoenix_ one, 2 not known (the names aren't read yet:
// the size alone decides), 0 another. (The real binding: PsDetour's copies -- TAA, thermal, vignette -- replace no Phoenix shader.)
bool PhoenixPs(ID3D11DeviceContext* c, int* state)
{
    if (*state < 0)
    {
        *state = 2;
        if (nvg::ShaderNamesReady())
        {
            ID3D11PixelShader* ps = nullptr;
            c->PSGetShader(&ps, nullptr, nullptr);
            *state = ps && strncmp(nvg::ShaderName(ps), "Phoenix_", 8) == 0 ? 1 : 0;
            if (ps)
                ps->Release();
        }
    }
    return *state > 0;
}
void LearnCb(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT size, std::atomic<ID3D11Resource*>& slot, int* ps)
{
    ID3D11Resource* const old = slot.load(std::memory_order_acquire);
    if (!b || static_cast<ID3D11Resource*>(b) == old)
        return;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    if (d.ByteWidth != size || !(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || !PhoenixPs(c, ps))
        return;
    b->AddRef();
    ID3D11Resource* expect = old;
    if (!slot.compare_exchange_strong(expect, b, std::memory_order_acq_rel, std::memory_order_relaxed))
    {
        b->Release(); // (another thread learnt / swapped it first)
        return;
    }
    const char* how = *ps == 1 ? "a Phoenix_ pixel shader's draw" : "by size: the shader names aren't read yet";
    if (!old)
        BPVR_LOG("game hud: the Phoenix pixel constants cb%d = %p (%u bytes; %s)", size == 64 ? 6 : 9, static_cast<void*>(b), size, how);
    else
    {
        static std::atomic<int> relearnLogs{0};
        const int n = relearnLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 16)
            BPVR_LOG("game hud: the Phoenix pixel constants cb%d RE-LEARNT: %p -> %p (%u bytes; %s) -- the game re-made it, or the one learnt "
                     "wasn't the Phoenix buffer%s",
                     size == 64 ? 6 : 9, static_cast<void*>(old), static_cast<void*>(b), size, how, n == 15 ? " (the last re-learn logged)" : "");
        old->Release(); // (the slot's reference on the old one: the swap took it)
    }
}
// A matched HUD element's draw: its slots 6 / 9 checked against the learnt buffers (OnHudDraw: every such draw until both are
// known, then every 256th).
void LearnCbs(ID3D11DeviceContext* c)
{
    ID3D11Buffer* b[4] = {};
    c->PSGetConstantBuffers(6, 4, b);
    int ps = -1; // (PhoenixPs: asked at most once, only when a slot holds a candidate)
    LearnCb(c, b[0], 64, g_cb6, &ps);
    LearnCb(c, b[3], 512, g_cb9, &ps);
    for (ID3D11Buffer* x : b)
        if (x)
            x->Release();
}

ID3D11RasterizerState* ScissorTwin(ID3D11DeviceContext* c, ID3D11RasterizerState* rs)
{
    std::lock_guard<std::mutex> lock(g_rsMutex);
    for (const auto& kv : g_rsVar)
        if (kv.first == rs)
            return kv.second;
    if (g_rsVar.size() >= 32)
        return nullptr;
    D3D11_RASTERIZER_DESC d{};
    if (rs)
        rs->GetDesc(&d);
    else
    {
        d.FillMode = D3D11_FILL_SOLID;
        d.CullMode = D3D11_CULL_BACK;
        d.DepthClipEnable = TRUE;
    }
    d.ScissorEnable = TRUE;
    ID3D11Device* dev = nullptr;
    c->GetDevice(&dev);
    ID3D11RasterizerState* twin = nullptr;
    if (dev)
    {
        if (FAILED(dev->CreateRasterizerState(&d, &twin)))
            twin = nullptr;
        dev->Release();
    }
    if (!twin)
        return nullptr;
    if (rs)
        rs->AddRef();
    g_rsVar.push_back({rs, twin});
    return twin;
}

void ReleaseRsTwins()
{
    std::lock_guard<std::mutex> lock(g_rsMutex);
    for (auto& kv : g_rsVar)
    {
        if (kv.first)
            kv.first->Release();
        if (kv.second)
            kv.second->Release();
    }
    g_rsVar.clear();
}

// ================================================================ the frame for vrhud (Present thread)
bool MakeShared(ID3D11Device* dev)
{
    g_shared.Release();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = kPanelW;
    d.Height = kPanelH;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    IDXGIResource* dr = nullptr;
    bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &g_shared.tex)) && g_shared.tex &&
              SUCCEEDED(dev->CreateRenderTargetView(g_shared.tex, nullptr, &g_shared.rtv)) && g_shared.rtv &&
              SUCCEEDED(g_shared.tex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&g_shared.km))) && g_shared.km &&
              SUCCEEDED(g_shared.tex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&dr))) && dr &&
              SUCCEEDED(dr->GetSharedHandle(&g_shared.handle)) && g_shared.handle;
    if (dr)
        dr->Release();
    if (!ok)
    {
        g_shared.Release();
        static int fails = 0;
        if (fails++ < 3)
            BPVR_ERROR("game hud: the shared %dx%d texture for the screen NOT made", kPanelW, kPanelH);
        return false;
    }
    g_shared.dev = dev;
    BPVR_LOG("game hud: shared texture %dx%d (keyed mutex) for the screen, handle %p", kPanelW, kPanelH, g_shared.handle);
    return true;
}

// The page dots (or the RB menu's amber bar) and the grab border, as vrhud's old composed panel had them.
// (2026-12-31, VULKAN HUD CAPTURE; user: "Port it") The geometry and colours are worked out once here, for both hosts: Decorate
// (Direct3D 11: ClearView) and hudcap.h DecorRects (vkhudcap.cpp: vkCmdClearAttachments, coordinates doubled) -- so the two can
// never drift. grp[i] = the ClearView call rect i belongs to (Decorate's calls, in order: the bar; or the off dots, then the
// current dot; then the four border edges), so Decorate issues exactly the calls it always did. 37 rects at most.
constexpr int kDecorMax = 37;
int DecorRectsGrouped(int page, unsigned decor, DecorRect* out, int* grp, int max)
{
    int n = 0, g = 0;
    auto put = [&](int l, int t, int r, int b, const float* rgb) {
        if (n >= max)
            return;
        out[n].l = l;
        out[n].t = t;
        out[n].r = r;
        out[n].b = b;
        out[n].rgb[0] = rgb[0];
        out[n].rgb[1] = rgb[1];
        out[n].rgb[2] = rgb[2];
        grp[n] = g;
        ++n;
    };
    const int pageAt = static_cast<int>(decor & 0xFF), pageCount = static_cast<int>((decor >> 8) & 0xFF), border = static_cast<int>((decor >> 16) & 0xFF);
    const int dy = kPanelH - kMargin - kDots / 2 - 4;
    if (page == kPageWheel || page == kPageLoot) // (2026-12-23: the pop-ups -- the RB menu, the loot popup -- the amber bar)
    {
        const float amber[3] = {1.0f, 176.0f / 255.0f, 32.0f / 255.0f};
        put(kPanelW / 2 - 60, dy, kPanelW / 2 + 60, dy + 8, amber);
        ++g;
    }
    else if (pageCount > 1)
    {
        const int span = 18, x0 = kPanelW / 2 - (pageCount * span) / 2;
        const float on[3] = {235.0f / 255.0f, 238.0f / 255.0f, 242.0f / 255.0f}, off[3] = {70.0f / 255.0f, 74.0f / 255.0f, 80.0f / 255.0f};
        int dots = 0;
        for (int k = 0; k < pageCount && dots < 32; ++k)
            if (k != pageAt)
            {
                put(x0 + k * span + 5, dy, x0 + k * span + 13, dy + 8, off);
                ++dots;
            }
        if (dots)
            ++g;
        if (pageAt >= 0 && pageAt < pageCount)
        {
            put(x0 + pageAt * span + 5, dy, x0 + pageAt * span + 13, dy + 8, on);
            ++g;
        }
    }
    if (border > 0)
    {
        static const float colours[5][3] = {{0, 0, 0},
                                            {1.0f, 176.0f / 255.0f, 32.0f / 255.0f},
                                            {70.0f / 255.0f, 230.0f / 255.0f, 90.0f / 255.0f},
                                            {80.0f / 255.0f, 160.0f / 255.0f, 1.0f},
                                            {90.0f / 255.0f, 94.0f / 255.0f, 100.0f / 255.0f}};
        const int b = std::clamp(border, 1, 4), t = border == 4 ? 2 : 6;
        put(0, 0, kPanelW, t, colours[b]);
        put(0, kPanelH - t, kPanelW, kPanelH, colours[b]);
        put(0, t, t, kPanelH - t, colours[b]);
        put(kPanelW - t, t, kPanelW, kPanelH - t, colours[b]);
        ++g;
    }
    return n;
}
void Decorate(ID3D11DeviceContext1* c1, ID3D11RenderTargetView* rtv, int page, int decor)
{
    if (!c1 || !rtv)
        return;
    // (2026-12-31, VULKAN HUD CAPTURE: DecorRectsGrouped's rects, one ClearView per group -- the same calls, in the same order)
    DecorRect r[kDecorMax];
    int grp[kDecorMax];
    const int n = DecorRectsGrouped(page, static_cast<unsigned>(decor), r, grp, kDecorMax);
    for (int i = 0; i < n;)
    {
        D3D11_RECT rects[kDecorMax];
        UINT m = 0;
        const int g = grp[i];
        const float colour[4] = {r[i].rgb[0], r[i].rgb[1], r[i].rgb[2], 1.0f};
        for (; i < n && grp[i] == g; ++i)
            rects[m++] = D3D11_RECT{r[i].l, r[i].t, r[i].r, r[i].b};
        c1->ClearView(rtv, colour, rects, m);
    }
}

void PublishFrame(ID3D11Resource* backBuffer, unsigned epoch)
{
    const int want = g_wantPage.load(std::memory_order_relaxed);
    if (want < 0 || !backBuffer)
        return;
    ID3D11Device* dev = nullptr;
    backBuffer->GetDevice(&dev);
    if (!dev)
        return;
    ID3D11DeviceContext* imm = nullptr;
    dev->GetImmediateContext(&imm);
    if (!imm)
    {
        dev->Release();
        return;
    }
    {
        dlss::Guard guard; // (our own work: every detour lets it straight through)
        if ((g_shared.tex && g_shared.dev == dev) || MakeShared(dev))
        {
            // (key 0: ours to write; vrhud's copy gives it back. Not free yet = vrhud hasn't taken the last frame: none this Present)
            if (g_shared.km->AcquireSync(0, 0) == S_OK)
            {
                ID3D11Texture2D* tex = nullptr;
                unsigned samples = 1, passEpoch = 0;
                int passPage = -1;
                {
                    std::lock_guard<std::mutex> lock(g_panelMutex);
                    if (g_panel.tex && g_panel.dev == dev)
                    {
                        tex = g_panel.tex;
                        tex->AddRef();
                        samples = g_panel.samples;
                        passPage = g_panel.passPage;
                        passEpoch = g_panel.passEpoch;
                    }
                }
                // (a pass of this page in the last few Presents; else the plate alone: nothing of that page is drawn now)
                const bool fresh = tex && passPage == want && epoch - passEpoch <= 4u;
                if (fresh && samples > 1)
                    imm->ResolveSubresource(g_shared.tex, 0, tex, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
                else if (fresh)
                    imm->CopyResource(g_shared.tex, tex);
                else
                    imm->ClearRenderTargetView(g_shared.rtv, kPlate);
                if (tex)
                    tex->Release();
                ID3D11DeviceContext1* c1 = nullptr;
                if (SUCCEEDED(imm->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) && c1)
                {
                    Decorate(c1, g_shared.rtv, want, g_decor.load(std::memory_order_relaxed));
                    c1->Release();
                }
                g_shared.km->ReleaseSync(1);
                {
                    std::lock_guard<std::mutex> lock(g_frameMutex);
                    g_frame.handle = g_shared.handle;
                    ++g_frame.seq;
                    g_frame.page = want;
                    g_frame.empty = !fresh;
                }
                g_publishes.fetch_add(1, std::memory_order_relaxed);
            }
            else
                g_busy.fetch_add(1, std::memory_order_relaxed);
        }
    }
    imm->Release();
    dev->Release();
}

void ReleaseAll()
{
    {
        std::lock_guard<std::mutex> lock(g_panelMutex);
        g_panel.Release();
        ++g_panelGen; // (2026-12-23, review hud-render[4]: a run started before can't replay into a later panel)
    }
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        // (2026-12-23, review vrhud-panels[2]) the frame number carries on: reset to 0, the new texture's first frame (seq 1) could
        // match the key vrhud kept ("G|1") -- never taken, so the keyed mutex stayed at 1 and the screen froze on the old picture
        const unsigned long long seq = g_frame.seq;
        g_frame = Frame{};
        g_frame.seq = seq;
    }
    g_shared.Release();
    ReleaseRsTwins();
    // (2026-12-23, review hud-render[5]) the learnt Phoenix constants (held by LearnCb) let go: learnt again when the capture is back
    for (std::atomic<ID3D11Resource*>* slot : {&g_cb6, &g_cb9})
        if (ID3D11Resource* b = slot->exchange(nullptr, std::memory_order_acq_rel))
            b->Release();
    {
        std::lock_guard<std::mutex> lock(g_pubMutex);
        g_pub.clear();
        for (bool& b : g_pageRectOk)
            b = false;
    }
    g_resetGame.store(true, std::memory_order_relaxed);
}

// ================================================================ VULKAN HUD CAPTURE (2026-12-31; user: "Port it")
// The Vulkan host's half (hudcap.h VkHudDraw / VkPlan / VkNotePass / VkPresent / VkPublish; analysis\vulkan\hudcap_design.md 3.x),
// on the same game side as Direct3D 11's. What can't carry over: there the game DISCARD-renames every HUD vertex / index buffer
// onto pooled VkBuffers each frame (a new handle every frame, handed to other elements 2 presents later), so the run -> element
// learning (VbEntry, LearnReq, Answer, FindBufferPath) never runs -- a run is matched by its draw steps alone, every frame.
// LOCKS: g_vkPrevMutex and g_vkMapMutex are leaves, never held with each other or with g_pubMutex / g_matchMutex / g_frameMutex.
constexpr int kVkSs = 2; // the Vulkan panel image is kVkSs x the panel each way (2x2 supersampling, averaged by the hand-off blit)
constexpr unsigned long long kVkDumpAfterMs = 20000;
// the run -> element memory for the next frame's prediction (VkPlan writes it, VkHudDraw reads one entry at a run's first draw):
// the matched core per run index of the last planned HUD command buffer, 0 = unmatched / ambiguous
std::mutex g_vkPrevMutex;
std::vector<uintptr_t> g_vkPrev;
// the freshness test (VkNotePass -> VkPresent): (epoch << 32) | (page + 1) of the last redraw recorded, 0 = none. One word, so a
// page and its epoch are always read together.
std::atomic<unsigned long long> g_vkPass{0};
// the last plan's mapping and matched-run count (the note / the 10 s log only)
std::mutex g_vkMapMutex;
VkMap g_vkLastMap;
std::atomic<int> g_vkLastMatched{0};
std::atomic<bool> g_vkDumped{false};
std::atomic<long long> g_vkPredHidden{0}, g_vkPlans{0}, g_vkRunsMatched{0}, g_vkRunsAmbiguous{0}, g_vkRunsUnmatched{0}, g_vkRepeats{0},
    g_vkMembers{0}, g_vkPasses{0}, g_vkMapFails{0}, g_vkNoRect{0}, g_vkLateRuns{0}, g_vkRunsKept{0};

// The run being recorded (per recording thread): first-draw matching as OnHudDraw's probe, plus the prediction.
struct VkRun
{
    uint64_t cb = 0;
    unsigned run = 0;
    bool valid = false, dead = false; // dead: not followed (its first draw wasn't k 0 here)
    std::shared_ptr<const MatchSet> match;
    uint64_t cand = 0;
    bool probe = false, firstHid = false;
    uintptr_t pred = 0; // the core VkPlan matched to this run index last time (0: not known)
};
thread_local VkRun t_vkRun;

// "#g/i" for a published element (LabelOf's, for an Elem).
void LabelOfId(int group, int idx, char* out, size_t n)
{
    if (group < 0)
        snprintf(out, n, "#H/%d", idx);
    else if (group == kPhxGroup)
        snprintf(out, n, "#P/%d", idx);
    else
        snprintf(out, n, "#%d/%d", group, idx);
}

// MakeMapping for the Vulkan panel: the content area at 2x (x0 = y0 = 16, 2016 x 1076: Direct3D 11's 8 / 1008 x 538 doubled, the
// 22-px dot strip doubled), s held under the device's viewport limits -- shrunk by 0.9 until they hold (40 tries), else no mapping.
// (Direct3D 11's MakeMapping, with its own bounds, is unchanged.)
bool MakeMappingVk(const float rect[4], unsigned uiW, unsigned uiH, const VkLimits& lim, VkMap* m)
{
    const float rw = rect[2] - rect[0], rh = rect[3] - rect[1];
    if (!(rw >= 2.0f) || !(rh >= 2.0f) || !uiW || !uiH)
        return false;
    const int x0 = kMargin * kVkSs, y0 = kMargin * kVkSs;
    const int cwi = kPanelW * kVkSs - 2 * x0, chi = kPanelH * kVkSs - 2 * y0 - kDots * kVkSs;
    const float cw = static_cast<float>(cwi), ch = static_cast<float>(chi);
    float s = std::clamp(std::min(cw / rw, ch / rh), kMinScale * kVkSs, kMaxScale * kVkSs);
    for (int tries = 0; tries < 40; ++tries, s *= 0.9f)
    {
        const float ox = static_cast<float>(x0) + 0.5f * (cw - rw * s), oy = static_cast<float>(y0) + 0.5f * (ch - rh * s);
        const float vx = ox - rect[0] * s, vy = oy - rect[1] * s, vw = static_cast<float>(uiW) * s, vh = static_cast<float>(uiH) * s;
        if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vw) || !std::isfinite(vh))
            return false;
        if (vw > lim.maxW || vh > lim.maxH || vx < lim.boundsMin || vy < lim.boundsMin || vx + vw > lim.boundsMax || vy + vh > lim.boundsMax)
            continue;
        m->s = s;
        m->vx = vx;
        m->vy = vy;
        m->vw = vw;
        m->vh = vh;
        m->sc[0] = x0;
        m->sc[1] = y0;
        m->sc[2] = cwi;
        m->sc[3] = chi;
        memcpy(m->rect, rect, sizeof(m->rect));
        return true;
    }
    return false;
}

// The 5 s release of the Vulkan host: ReleaseAll's API-free part (vkhudcap.cpp's Vulkan objects stay for the session -- game command
// buffers may still reference them). g_frame differs from ReleaseAll on purpose: its handle, seq and the keyed mutex stay, only
// page -> -1 (and empty). The Vulkan shared texture is the same one for the whole session; reset to "no frame", vrhud would stop
// reading it, and a frame it hadn't taken yet would leave the keyed mutex at key 1 for good (our acquire of key 0 refused at every
// present after). Page -1 never matches vrhud's page, so it gives that frame back unread (DropShared) and shows nothing of it.
void ReleaseVkGameSide()
{
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        g_frame.page = -1;
        g_frame.empty = true;
    }
    {
        std::lock_guard<std::mutex> lock(g_pubMutex);
        g_pub.clear();
        for (bool& b : g_pageRectOk)
            b = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_vkPrevMutex);
        g_vkPrev.clear();
    }
    g_vkPass.store(0, std::memory_order_relaxed);
    g_resetGame.store(true, std::memory_order_relaxed);
}

} // namespace

// ================================================================ the interface (hudcap.h)
bool Active() { return g_active.load(std::memory_order_relaxed); }
bool WheelOpen() { return settings::kVrHudGameHudWheel && WheelDrawn(); }
// (2026-12-23, RB WHEEL DETECTION; hudcap.h) the game's wheel state (its input contexts) when known, else the learnt element's draws
bool WheelUp()
{
    const int mode = CtxModeNow();
    if (mode >= 0)
        return mode > 0;
    // (2026-12-23 re-check) the fallback (the game's state not readable) only while RB is held without LB, as the game gets it: an
    // element wrongly learnt from RB presses that keeps drawing can't keep the right stick released (or itself hidden / on the RB
    // menu page) once RB is let go -- the wheel is open only while RB is held
    const unsigned short b = hooks::LastPadButtons();
    if ((b & kPadRb) == 0 || (b & kPadLb) != 0)
        return false;
    const unsigned long long at = g_wheelAt.load(std::memory_order_relaxed);
    return g_active.load(std::memory_order_relaxed) && at && GetTickCount64() - at < kWheelOpenMs;
}
bool WheelStateKnown() { return CtxModeNow() >= 0; }
int WheelMode() { return std::max(0, CtxModeNow()); }
// (2026-12-23 review; hudcap.h) open by the game's state, captured, and the open mode's element not learnt yet
bool WheelLearning()
{
    const int mode = CtxModeNow();
    return mode > 0 && mode < 3 && g_active.load(std::memory_order_relaxed) && !g_ctxWheelIds[mode].load(std::memory_order_relaxed);
}
bool WheelDrawn() { return g_active.load(std::memory_order_relaxed) && WheelUp(); }
// (2026-12-23, LOOT POPUP RELABELLED / the RB menu LEARNT; hudcap.h) (2026-12-23, RB WHEEL DETECTION: or the game's state readable)
bool WheelKnown() { return WheelStateKnown() || g_wheelCount.load(std::memory_order_relaxed) > 0; }
void WheelLabel(char* out, size_t n)
{
    if (!out || !n)
        return;
    out[0] = 0;
    // (2026-12-23, RB WHEEL DETECTION) by the game's state: each mode's learnt element, "?" until its first push while captured
    if (WheelStateKnown())
    {
        char m[3][24] = {"", "?", "?"};
        for (int k = 1; k <= 2; ++k)
        {
            const int id = g_ctxWheelIds[k].load(std::memory_order_relaxed);
            if (!id)
                continue;
            const int group = (id >> 16) - 2, idx = id & 0xFFFF;
            if (group == kPhxGroup)
                snprintf(m[k], sizeof(m[k]), "#P/%d", idx);
            else if (group < 0)
                snprintf(m[k], sizeof(m[k]), "#H/%d", idx);
            else
                snprintf(m[k], sizeof(m[k]), "#%d/%d", group, idx);
        }
        snprintf(out, n, "items %s, orders %s", m[1], m[2]);
        return;
    }
    const int count = std::min(g_wheelCount.load(std::memory_order_relaxed), kMaxWheels);
    if (!count)
    {
        snprintf(out, n, "not identified yet");
        return;
    }
    size_t at = 0;
    for (int k = 0; k < count && at + 1 < n; ++k)
    {
        const int id = g_wheelIds[k].load(std::memory_order_relaxed);
        const int group = (id >> 16) - 2, idx = id & 0xFFFF;
        const int w = group < 0 ? snprintf(out + at, n - at, "%s#H/%d", k ? ", " : "", idx) : snprintf(out + at, n - at, "%s#%d/%d", k ? ", " : "", group, idx);
        if (w < 0)
            break;
        at = std::min(n - 1, at + static_cast<size_t>(w));
    }
}
bool LootDrawn()
{
    const unsigned long long at = g_lootAt.load(std::memory_order_relaxed);
    return g_active.load(std::memory_order_relaxed) && at && GetTickCount64() - at < kWheelOpenMs;
}
bool LootOpen() { return settings::kVrHudGameHudLoot && LootDrawn(); }
bool PageLive(int page)
{
    if (page == kPageMarkers)
        return true;
    if (page < 0 || page >= kPages || !g_active.load(std::memory_order_relaxed))
        return false;
    const unsigned long long now = GetTickCount64(), at = g_pageLiveAt[page].load(std::memory_order_relaxed);
    if (now - g_activeSince.load(std::memory_order_relaxed) < kPageHoldMs)
        return true; // (the element table is being read for the first time)
    return at && now - at <= kPageHoldMs;
}
void Want(int page, int pageAt, int pageCount, int border)
{
    g_wantPage.store(page >= 0 && page < kPages && page != kPageMarkers ? page : -1, std::memory_order_relaxed);
    g_decor.store((std::clamp(pageAt, 0, 255)) | (std::clamp(pageCount, 0, 255) << 8) | (std::clamp(border, 0, 4) << 16), std::memory_order_relaxed);
}
bool LatestFrame(Frame* out)
{
    if (!out)
        return false;
    std::lock_guard<std::mutex> lock(g_frameMutex);
    if (!g_frame.handle)
        return false;
    *out = g_frame;
    return true;
}
void NoteNotWhole() { g_notWhole.fetch_add(1, std::memory_order_relaxed); }

unsigned OnHudDraw(ID3D11DeviceContext* c, unsigned uiW, unsigned uiH, unsigned count, unsigned start, int base)
{
    if (!c || !g_active.load(std::memory_order_relaxed))
        return 0;
    g_uiDraws.fetch_add(1, std::memory_order_relaxed);
    if (g_uiW.load(std::memory_order_relaxed) != uiW)
        g_uiW.store(uiW, std::memory_order_relaxed);
    if (g_uiH.load(std::memory_order_relaxed) != uiH)
        g_uiH.store(uiH, std::memory_order_relaxed);
    ID3D11Buffer* vb = nullptr;
    UINT stride = 0, off = 0;
    c->IAGetVertexBuffers(0, 1, &vb, &stride, &off);
    if (vb)
        vb->Release(); // (compared only; bound, so alive)
    Run& r = t_run;
    if (r.ctx != c || r.vb != vb || (start == 0 && base == 0))
    {
        EndRun(r);
        BeginRun(r, c, vb, uiW, uiH);
    }
    // (the pixel constants' buffers from a draw of a matched HUD element -- a Phoenix draw: their writes are copied from then on.
    // Every such draw until both are known, then -- 2026-12-23, review hud-render[5] -- every 256th, in case the game re-made them:
    // LearnCb, with softmask::Learn's Phoenix_ shader test)
    if (r.core && (!g_cb6.load(std::memory_order_relaxed) || !g_cb9.load(std::memory_order_relaxed) ||
                   (g_cbTick.fetch_add(1, std::memory_order_relaxed) & 255u) == 0))
        LearnCbs(c);
    // FIRST-DRAW MATCHING (2026-12-25): this draw (index r.n) against each list the run still matches; left out of the eyes while
    // every one left is a hidden element's. (One that diverges is dropped; none left = not a published movie: drawn.)
    bool firstHide = false;
    if (r.probe && r.cand && r.match)
    {
        const size_t k = r.n;
        bool allHide = true;
        uint64_t keep = 0;
        const size_t n = std::min<size_t>(r.match->lists.size(), 64);
        for (size_t i = 0; i < n; ++i)
        {
            if (!(r.cand >> i & 1ull))
                continue;
            const MatchList& m = r.match->lists[i];
            if (k >= m.steps.size())
                continue;
            const Step& s = m.steps[k];
            if (s.count != count || s.start != start || s.base != base)
                continue;
            keep |= 1ull << i;
            allHide &= m.hide;
        }
        r.cand = keep;
        firstHide = keep && allHide;
        if (keep && !allHide && r.firstHid)
            g_firstMixed.fetch_add(1, std::memory_order_relaxed); // (hidden earlier in the run, then a shown list still matched)
        r.firstHid |= firstHide;
    }
    r.hash = HashStep(r.hash, count, start, base);
    ++r.n;
    unsigned flags = 0;
    if (r.hide || firstHide)
    {
        flags |= kHudSkip;
        g_hidden.fetch_add(1, std::memory_order_relaxed);
        if (firstHide)
            g_firstHidden.fetch_add(1, std::memory_order_relaxed);
    }
    if (r.replay)
        flags |= kHudReplay;
    return flags;
}

void Replay(ID3D11DeviceContext* c, unsigned count, unsigned start, int base)
{
    Run& r = t_run;
    if (!r.replay || r.ctx != c)
        return;
    // (2026-12-23, review hud-render[4]) THE PANEL'S REFERENCES FOR THIS DRAW ONLY: its views and our constant buffers AddRef'd under
    // the lock while the panel is still the one the run started on (g_panelGen), the context's ID3D11DeviceContext1 queried here,
    // all let go at the end (the recorded list keeps its own). A run held them until its thread's next HUD draw, so a screen turned
    // off kept the panel alive past ReleaseAll's 5 s release.
    ID3D11RenderTargetView* prtv = nullptr;
    ID3D11DepthStencilView* pdsv = nullptr;
    ID3D11Buffer* pcb6 = nullptr;
    ID3D11Buffer* pcb9 = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_panelMutex);
        if (g_panelGen != r.panelGen || !g_panel.rtv || !g_panel.dsv || !g_panel.cb6 || !g_panel.cb9)
        {
            r.replay = false; // (re-made or let go since the run started: the rest of the run isn't replayed)
            return;
        }
        prtv = g_panel.rtv;
        pdsv = g_panel.dsv;
        pcb6 = g_panel.cb6;
        pcb9 = g_panel.cb9;
        prtv->AddRef();
        pdsv->AddRef();
        pcb6->AddRef();
        pcb9->AddRef();
    }
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(c->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))))
        c1 = nullptr;
    dlss::Guard guard; // (every detour lets these calls straight through; hudeye's context record keeps the game's state)
    // what the game has bound
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&nvp, vps);
    D3D11_RECT scs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nsc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetScissorRects(&nsc, scs);
    ID3D11RasterizerState* rs = nullptr;
    c->RSGetState(&rs);
    ID3D11Buffer* g6 = nullptr;
    ID3D11Buffer* g9 = nullptr;
    UINT f6 = 0, n6 = 0, f9 = 0, n9 = 0;
    if (c1)
    {
        c1->PSGetConstantBuffers1(6, 1, &g6, &f6, &n6);
        c1->PSGetConstantBuffers1(9, 1, &g9, &f9, &n9);
    }
    else
    {
        c->PSGetConstantBuffers(6, 1, &g6);
        c->PSGetConstantBuffers(9, 1, &g9);
    }
    const float s = r.map.s;
    // DISTANCE-FIELD TEXT (cb6 = Phoenix_DistanceFieldConstantBuffer; [3].x the edge, [3].y its width in distance units, a
    // smoothstep over x -+ y/2): magnified s times, the same width would blur over s times the pixels -- y / s keeps the game's
    // edge in panel pixels (crisp at any size; wider when shrunk).
    bool p6 = false, p9 = false;
    // (2026-12-23, review hud-render[5]: only a bind from the buffer's start -- the copies are whole-buffer writes; the census saw
    // no offset bind, which would have been patched with the wrong constants)
    if (g6 && f6 == 0 && static_cast<ID3D11Resource*>(g6) == g_cb6.load(std::memory_order_relaxed))
    {
        alignas(16) unsigned char b[64];
        if (ShadowOf(c, false, b))
        {
            float* f = reinterpret_cast<float*>(b);
            f[13] /= s;
            c->UpdateSubresource(pcb6, 0, nullptr, b, 0, 0);
            ID3D11Buffer* o = pcb6;
            c->PSSetConstantBuffers(6, 1, &o);
            p6 = true;
            g_patched6.fetch_add(1, std::memory_order_relaxed);
        }
        else
            g_noShadow.fetch_add(1, std::memory_order_relaxed);
    }
    // SOFT MASKS (cb9 = SoftMaskParams0..3[8]; Params0 / Params1 row i: (a, b, c) . (SV_Position.x, .y, 1) = the mask's u / v, in
    // the target's pixels): our pixel p' = v + s p, so each row becomes (a / s, b / s, c - (a vx + b vy) / s). All 8 rows (the
    // count, cb8, isn't needed: rows past it are unused). Params2 / 3 work on the mask's own u / v: unchanged.
    if (g9 && f9 == 0 && static_cast<ID3D11Resource*>(g9) == g_cb9.load(std::memory_order_relaxed)) // (2026-12-23, review hud-render[5]: as cb6)
    {
        alignas(16) unsigned char b[512];
        if (ShadowOf(c, true, b))
        {
            float* f = reinterpret_cast<float*>(b);
            for (int row = 0; row < 16; ++row)
            {
                float* q = f + 4 * row;
                const float a = q[0], bb = q[1], cc = q[2];
                q[0] = a / s;
                q[1] = bb / s;
                q[2] = cc - (a * r.map.vx + bb * r.map.vy) / s;
            }
            c->UpdateSubresource(pcb9, 0, nullptr, b, 0, 0);
            ID3D11Buffer* o = pcb9;
            c->PSSetConstantBuffers(9, 1, &o);
            p9 = true;
            g_patched9.fetch_add(1, std::memory_order_relaxed);
        }
        else
            g_noShadow.fetch_add(1, std::memory_order_relaxed);
    }
    // ours: the panel, its stencil (the game's AlphaStencil masks replay into it), the element rect scaled into the content area
    c->OMSetRenderTargets(1, &prtv, pdsv);
    D3D11_VIEWPORT v{};
    v.TopLeftX = r.map.vx;
    v.TopLeftY = r.map.vy;
    v.Width = r.map.vw;
    v.Height = r.map.vh;
    v.MinDepth = nvp ? vps[0].MinDepth : 0.0f;
    v.MaxDepth = nvp ? vps[0].MaxDepth : 1.0f;
    c->RSSetViewports(1, &v);
    c->RSSetScissorRects(1, &r.map.sc);
    ID3D11RasterizerState* twin = ScissorTwin(c, rs);
    if (twin)
        c->RSSetState(twin);
    c->DrawIndexed(count, start, base);
    g_replayed.fetch_add(1, std::memory_order_relaxed);
    // the game's state back
    UINT n = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (rtv[i])
            n = i + 1;
    c->OMSetRenderTargets(n, n ? rtv : nullptr, dsv);
    c->RSSetViewports(nvp, nvp ? vps : nullptr);
    c->RSSetScissorRects(nsc, nsc ? scs : nullptr);
    if (twin)
        c->RSSetState(rs);
    if (p6)
    {
        if (c1)
            c1->PSSetConstantBuffers1(6, 1, &g6, &f6, &n6);
        else
            c->PSSetConstantBuffers(6, 1, &g6);
    }
    if (p9)
    {
        if (c1)
            c1->PSSetConstantBuffers1(9, 1, &g9, &f9, &n9);
        else
            c->PSSetConstantBuffers(9, 1, &g9);
    }
    for (ID3D11RenderTargetView* x : rtv)
        if (x)
            x->Release();
    for (IUnknown* u : {static_cast<IUnknown*>(dsv), static_cast<IUnknown*>(rs), static_cast<IUnknown*>(g6), static_cast<IUnknown*>(g9)})
        if (u)
            u->Release();
    // (2026-12-23, review hud-render[4]: this draw's own references)
    for (IUnknown* u : {static_cast<IUnknown*>(prtv), static_cast<IUnknown*>(pdsv), static_cast<IUnknown*>(pcb6), static_cast<IUnknown*>(pcb9),
                        static_cast<IUnknown*>(c1)})
        if (u)
            u->Release();
}

void OnUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, const D3D11_BOX* box, const void* src)
{
    if (!dst || !src || !g_active.load(std::memory_order_relaxed))
        return;
    const bool six = dst == g_cb6.load(std::memory_order_relaxed);
    const bool nine = !six && dst == g_cb9.load(std::memory_order_relaxed);
    if (!six && !nine)
        return;
    const UINT size = six ? 64u : 512u;
    if (box && (box->left != 0 || box->right < size)) // (only whole writes: the census saw nothing else)
        return;
    CbShadow* s = nullptr;
    for (CbShadow& q : t_cb)
        if (q.ctx == c)
            s = &q;
    if (!s)
    {
        s = &t_cb[t_cbNext];
        t_cbNext = (t_cbNext + 1) % 4;
        *s = CbShadow{};
        s->ctx = c;
    }
    memcpy(six ? s->b6 : s->b9, src, size);
    (six ? s->ok6 : s->ok9) = true;
    std::lock_guard<std::mutex> lock(g_cbMutex);
    memcpy(six ? g_cbAny.b6 : g_cbAny.b9, src, size);
    (six ? g_cbAny.ok6 : g_cbAny.ok9) = true;
}

void GameFrame()
{
    // (the game thread only)
    static std::vector<GEnt> ents;
    static unsigned long long entsAt = 0, nextFull = 0, elemLogAt = 0;
    static std::unordered_map<uintptr_t, GState> st; // by entry
    static PageRect pr[kPages];
    static std::string lastSig;
    static int elemLogs = 0;
    if (g_resetGame.exchange(false, std::memory_order_relaxed))
    {
        ents.clear();
        st.clear();
        for (PageRect& p : pr)
            p = PageRect{};
        lastSig.clear();
    }
    const unsigned long long now = GetTickCount64();
    // (2026-12-23, RB WHEEL DETECTION: the RB presses and the game's wheel state every frame, captured or not -- the right-stick
    // release follows the wheel's input contexts even with the game HUD screen off)
    RbPoll(now); // (2026-12-23, the RB menu LEARNT)
    ReadWheelContexts(now);
    const bool stateKnown = CtxModeNow() >= 0;
    ForgetRbListWhenKnown(now, stateKnown); // (2026-12-23 re-check: the RB-press list cleared once the game's state is read 10 s)
    const bool wheelUp = WheelUp();         // (2026-12-23 re-check: the RB menu role -- its page, its hiding -- only while up)
    if (!g_active.load(std::memory_order_relaxed))
        return;
    if (ents.empty() || now - entsAt >= kEntriesMs || g_rewalk || (now - entsAt >= kWheelRewalkMs && WheelRewalkWanted(now)))
    {
        ents = HudEntries();
        AddPhoenixEntries(ents); // (2026-12-23, RB WHEEL DETECTION: the Phoenix list's movies, "#P/i"; again at once at a wheel push)
        entsAt = now;
        g_rewalk = false;
    }
    const bool full = now >= nextFull;
    if (full)
        nextFull = now + kFullScanMs;
    std::vector<LearnReq> reqs;
    if (g_learnPending.exchange(false, std::memory_order_relaxed))
    {
        std::lock_guard<std::mutex> lock(g_learnMutex);
        reqs.swap(g_learn);
    }
    // (2026-12-31, VULKAN HUD CAPTURE; user: "Port it") the Vulkan host matches every HUD run by its hash every frame (VkPlan: the
    // game re-makes its buffers each frame there, nothing to learn once) -- every live element's hashes are read each frame
    const bool hashNow = !reqs.empty() || settings::VulkanHost();
    const int want = g_wantPage.load(std::memory_order_relaxed);
    const float uiW = static_cast<float>(g_uiW.load(std::memory_order_relaxed)), uiH = static_cast<float>(g_uiH.load(std::memory_order_relaxed));
    const float fullArea = uiW > 0.0f && uiH > 0.0f ? 0.8f * uiW * uiH : 0.0f;
    std::vector<uintptr_t> present;
    for (const GEnt& ge : ents)
    {
        uintptr_t player = 0, core = 0;
        if (!Read(ge.entry + 0x48, &player) || !player || !Read(player + 8, &core) || !core)
            continue;
        present.push_back(ge.entry);
        GState& s = st[ge.entry];
        if (s.core != core)
        {
            s = GState{};
            s.entry = ge.entry;
            s.core = core;
        }
        s.group = ge.group;
        s.idx = static_cast<int>(ge.idx);
        // (2026-12-23, LOOT POPUP RELABELLED: #0/5 is the loot popup; the RB menu only once learnt)
        // (2026-12-23, RB WHEEL DETECTION: or the element learnt from the wheel's input-context pushes; phx = a Phoenix-list-only entry)
        s.phx = ge.group == kPhxGroup;
        // (2026-12-23 re-check) the RB-press list (the fallback) only while the game's wheel state is NOT readable -- an element learnt
        // there earlier mustn't stay the wheel once the game's own state decides
        s.wheel = (!stateKnown && IsWheel(s.group, s.idx)) || (ge.entry == g_ctxWheelEntry[1] || ge.entry == g_ctxWheelEntry[2]);
        // (2026-12-23 re-check: the RB menu's role only while the wheel is up -- closed, a learnt element is what it was before)
        s.loot = !(s.wheel && wheelUp) && !s.phx && s.group == kLootGroup && s.idx == kLootIdx;
        long long t = 0;
        if (Read(core + 0x390, &t) && t != s.t390)
        {
            if (s.t390 || s.liveAt)
            {
                if (!s.liveAt || now - s.liveAt > kLiveMs)
                    s.liveFrom = now; // (2026-12-23, RB WHEEL DETECTION: its play time started moving -- the wheel learning's clock)
                s.liveAt = now;
            }
            s.t390 = t;
        }
        s.live = s.liveAt && now - s.liveAt <= kLiveMs; // (LIVE: its play time moves -- the census: the drawn ones are LIVE with commands)
        if (s.phx && !s.wheel)
        {
            // (2026-12-23, RB WHEEL DETECTION) a Phoenix-list-only movie that isn't the wheel: its play time only (the wheel learning's
            // candidates are read there) -- never a page's, never matched to a draw run
            s.boxOk = s.hashOk = s.drawing = false;
            s.page = -1;
            s.cmds = 0;
            // (2026-12-25, FIRST-DRAW MATCHING: a live one's steps too, published as never hidden -- a run that could be it is drawn)
            s.stepsOk[0] = s.stepsOk[1] = false;
            // (2026-12-31, VULKAN HUD CAPTURE: first-draw matching is the only hide there -- always on, VkHudDraw)
            if (s.live && settings::kVrHudGameHudHide && (settings::kVrHudGameHudFirstDraw || settings::VulkanHost()))
            {
                uintptr_t pl[2] = {};
                Read(core + 0x88 + 0x140, &pl[0]);
                Read(core + 0x88 + 0x148, &pl[1]);
                for (int k = 0; k < 2; ++k)
                {
                    ListRead lr;
                    s.stepsOk[k] = ReadList(pl[k], false, false, fullArea, &lr, &s.steps[k]);
                }
            }
            continue;
        }
        if (!s.live)
        {
            s.boxOk = s.hashOk = false;
            if (s.drawing) // (its episode ended when its play time last moved)
            {
                s.drawing = false;
                EpisodeEnded(s, s.drawFrom, s.liveAt >= s.drawFrom ? std::min(s.liveAt, s.drawLast) : s.drawLast);
            }
            continue;
        }
        int pos[2] = {}, size[2] = {};
        ReadBytes(core + 0x328, pos, sizeof(pos));
        ReadBytes(core + 0x318, size, sizeof(size));
        s.stage[0] = static_cast<float>(pos[0]);
        s.stage[1] = static_cast<float>(pos[1]);
        s.stage[2] = static_cast<float>(size[0]);
        s.stage[3] = static_cast<float>(size[1]);
        // its box every frame while its page is shown (or it is the RB menu / the loot popup), else each 0.1 s; the hashes when asked
        const bool shown = MemberOf(want, s.wheel, s.loot, s.page);
        const bool wantBox = full || shown || s.wheel || s.loot || s.page < 0;
        // (FIRST-DRAW MATCHING, 2026-12-25: the steps every frame -- a list re-made this frame is the one drawn next)
        // (2026-12-31, VULKAN HUD CAPTURE: always in the Vulkan host -- first-draw matching is its only hide, VkHudDraw)
        const bool stepsNow = settings::kVrHudGameHudHide && (settings::kVrHudGameHudFirstDraw || settings::VulkanHost());
        s.stepsOk[0] = s.stepsOk[1] = false;
        if (!wantBox && !hashNow && !stepsNow)
            continue;
        uintptr_t l[2] = {};
        Read(core + 0x88 + 0x140, &l[0]);
        Read(core + 0x88 + 0x148, &l[1]);
        float box[4] = {FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX};
        bool boxOk = false, hashOk = hashNow;
        unsigned cmds = 0;
        for (int k = 0; k < 2; ++k)
        {
            ListRead lr;
            if (!ReadList(l[k], wantBox, hashNow, fullArea, &lr, stepsNow ? &s.steps[k] : nullptr))
            {
                hashOk = false;
                continue;
            }
            s.stepsOk[k] = stepsNow;
            if (hashNow)
            {
                s.hash[k] = lr.hash;
                s.n[k] = lr.n;
            }
            cmds = std::max(cmds, lr.n);
            if (lr.boxOk)
            {
                box[0] = std::min(box[0], lr.box[0]);
                box[1] = std::min(box[1], lr.box[1]);
                box[2] = std::max(box[2], lr.box[2]);
                box[3] = std::max(box[3], lr.box[3]);
                boxOk = true;
            }
        }
        if (hashNow)
            s.hashOk = hashOk;
        if (wantBox)
        {
            s.cmds = cmds;
            s.boxOk = boxOk;
            if (boxOk)
            {
                memcpy(s.box, box, sizeof(box));
                bool middle = false;
                const int at = PageOf(box, s.stage, &middle);
                s.page = s.loot ? static_cast<int>(kPagePrompts) : at; // (2026-12-23: the loot popup is a Prompts element)
            }
            // (2026-12-23, the RB menu LEARNT) its drawing episodes
            const bool drawing = boxOk && cmds > 0;
            if (drawing && !s.drawing)
                s.drawFrom = now;
            if (drawing)
                s.drawLast = now;
            else if (s.drawing)
                EpisodeEnded(s, s.drawFrom, s.drawLast);
            s.drawing = drawing;
        }
    }
    // (entries gone from the HUD manager)
    for (auto it = st.begin(); it != st.end();)
        it = std::find(present.begin(), present.end(), it->first) == present.end() ? st.erase(it) : std::next(it);
    WheelLearnStep(st, ents, now, fullArea); // (2026-12-23, RB WHEEL DETECTION: the open mode's element, learnt / re-checked)
    if (hashNow)
        Answer(reqs, st);
    // THE PAGES' RECTS: each page's live members' boxes together ("Whole HUD": the region pages' members)
    float u[kPages][4];
    bool any[kPages] = {};
    for (int p = 0; p < kPages; ++p)
    {
        u[p][0] = u[p][1] = FLT_MAX;
        u[p][2] = u[p][3] = -FLT_MAX;
    }
    auto add = [&](int p, const float* b) {
        u[p][0] = std::min(u[p][0], b[0]);
        u[p][1] = std::min(u[p][1], b[1]);
        u[p][2] = std::max(u[p][2], b[2]);
        u[p][3] = std::max(u[p][3], b[3]);
        any[p] = true;
    };
    std::vector<Elem> pub;
    // FIRST-DRAW MATCHING (2026-12-25): every live movie's lists with whether it is hidden in the eyes -- the hidden ones first, so
    // a set over 64 lists drops shown ones (logged), never a hidden one's.
    auto match = std::make_shared<MatchSet>();
    std::vector<MatchList> shownLists;
    // (2026-12-25; user: "The rb menu appears in my eyes before being pulled to the screen" -- live 19:44:42, its first open of the
    // session: learnt 0.7 s after the push, drawn in the eyes until then; later opens were hidden at once, 929 draws.) WHILE A MODE'S
    // WHEEL IS STILL BEING LEARNT: a Phoenix-list movie whose play time started from 0.2 s before the push on, within 1.5 s of it,
    // is hidden as the wheel would be (the learning then names one; the others go back to the game's drawing).
    const int ctxMode = CtxModeNow();
    const bool wheelLearning = (ctxMode == 1 || ctxMode == 2) && !g_ctxWheelEntry[ctxMode] && g_ctxPush[ctxMode].at &&
                               now <= g_ctxPush[ctxMode].at + 1500 && settings::kVrHudGameHudHide &&
                               (settings::kVrHudGameHudWheel || settings::kVrHudGameHudPageOn[kPageWheel]);
    for (const auto& kv : st)
    {
        const GState& s = kv.second;
        if (!s.live)
            continue;
        const bool asWheel = s.wheel && wheelUp;
        bool hide = !(s.phx && !asWheel) && HideElem(s.wheel, s.loot, s.page);
        if (!hide && wheelLearning && s.phx && s.liveFrom + 200 >= g_ctxPush[ctxMode].at)
            hide = true;
        for (int k = 0; k < 2; ++k)
            if (s.stepsOk[k] && !s.steps[k].empty())
                (hide ? match->lists : shownLists).push_back(MatchList{s.core, hide, s.steps[k]});
    }
    {
        static int capLogs = 0;
        const size_t total = match->lists.size() + shownLists.size();
        for (MatchList& m : shownLists)
            if (match->lists.size() < 64)
                match->lists.push_back(std::move(m));
        if (total > 64 && capLogs++ < 10)
            BPVR_LOG("game hud: first-draw matching: %zu live lists, only 64 kept (the hidden ones first) -- a run of a left-out one may be "
                     "hidden for its first draws", total);
    }
    {
        std::lock_guard<std::mutex> lock(g_matchMutex);
        g_match = std::move(match);
    }
    for (const auto& kv : st)
    {
        const GState& s = kv.second;
        // (2026-12-23, RB WHEEL DETECTION: a Phoenix-list-only movie only as the wheel) (2026-12-23 re-check: and only while the wheel
        // is up -- closed, it has no page and the game draws it as it likes)
        const bool asWheel = s.wheel && wheelUp;
        if (!s.live || (s.phx && !asWheel))
            continue;
        if (s.boxOk)
        {
            if (asWheel) // (2026-12-23 re-check: closed, a learnt element is on its region page as any other)
                add(kPageWheel, s.box);
            else
            {
                if (s.loot)
                    add(kPageLoot, s.box); // (2026-12-23: its pop-up page; and Prompts / Whole HUD below)
                if (RegionPage(s.page))
                {
                    add(s.page, s.box);
                    add(kPageWhole, s.box);
                }
            }
        }
        Elem e;
        e.core = s.core;
        e.group = s.group;
        e.idx = s.idx;
        e.page = s.page;
        e.wheel = s.wheel;
        e.loot = s.loot;
        e.boxOk = s.boxOk;
        memcpy(e.box, s.box, sizeof(e.box));
        e.hash[0] = s.hash[0];
        e.hash[1] = s.hash[1];
        e.n[0] = s.n[0];
        e.n[1] = s.n[1];
        e.hashOk = s.hashOk;
        pub.push_back(e);
    }
    for (int p = 0; p < kPages; ++p)
        if (p != kPageMarkers)
        {
            UpdatePageRect(pr[p], any[p], u[p], now);
            if (any[p])
                g_pageLiveAt[p].store(now, std::memory_order_relaxed); // (2026-12-23, EMPTY PAGES: PageLive)
        }
    {
        std::lock_guard<std::mutex> lock(g_pubMutex);
        g_pub.swap(pub);
        for (int p = 0; p < kPages; ++p)
        {
            g_pageRectOk[p] = pr[p].ok;
            memcpy(g_pageRect[p], pr[p].cur, sizeof(pr[p].cur));
        }
    }
    // WHICH ELEMENTS FEED EACH PAGE (2026-12-23, EMPTY PAGES; user: "Compass was always black. I'm not sure which that is"): the first
    // time a page has live members, and again when its member set changes -- 4 lines a page a session ("Whole HUD": the region
    // pages' members; Markers: the mod's own, never fed). Checked on the full scans (every 0.1 s).
    if (full)
    {
        static std::string feedSig[kPages];
        static int feedLogs[kPages] = {};
        for (int p = 0; p < kPages; ++p)
        {
            if (p == kPageMarkers || !any[p] || feedLogs[p] >= 4)
                continue;
            std::vector<const GState*> m;
            for (const auto& kv : st)
            {
                const GState& s = kv.second;
                if (!s.live || !s.boxOk || (s.phx && !(s.wheel && wheelUp)))
                    continue;
                const bool asWheel = s.wheel && wheelUp; // (2026-12-23 re-check: as the pages above)
                if (p == kPageWheel ? asWheel : p == kPageLoot ? s.loot : !asWheel && (s.page == p || (p == kPageWhole && RegionPage(s.page))))
                    m.push_back(&s);
            }
            std::sort(m.begin(), m.end(), [](const GState* a, const GState* b) { return a->group != b->group ? a->group < b->group : a->idx < b->idx; });
            std::string sig;
            for (const GState* s : m)
            {
                char label[24];
                LabelOf(*s, label, sizeof(label));
                if (!sig.empty())
                    sig += ", ";
                sig += label;
            }
            if (sig.empty() || sig == feedSig[p])
                continue;
            feedSig[p] = sig;
            ++feedLogs[p];
            BPVR_LOG("game hud: page \"%s\" is fed by %zu element(s): %s", PageName(p), m.size(), sig.c_str());
        }
    }
    // THE ELEMENT TABLE (log): at a change of the live elements / their pages, every 2 s at most, 80 lines a session
    if (now - elemLogAt >= kElemLogMs && elemLogs < 80)
    {
        std::vector<const GState*> live;
        for (const auto& kv : st)
            if (kv.second.live && kv.second.cmds)
                live.push_back(&kv.second);
        std::sort(live.begin(), live.end(), [](const GState* a, const GState* b) { return a->group != b->group ? a->group < b->group : a->idx < b->idx; });
        std::string sig;
        for (const GState* s : live)
        {
            char t[40];
            snprintf(t, sizeof(t), "%d/%d:%d%d;", s->group, s->idx, RolePage(s->wheel, s->loot, s->page), s->boxOk ? 1 : 0);
            sig += t;
        }
        if (sig != lastSig)
        {
            lastSig = sig;
            elemLogAt = now;
            ++elemLogs;
            std::string out;
            char t[220];
            snprintf(t, sizeof(t), "game hud: %zu live HUD elements with draw commands (UI target %.0fx%.0f)", live.size(), uiW, uiH);
            out = t;
            for (const GState* s : live)
            {
                char label[24];
                LabelOf(*s, label, sizeof(label));
                if (s->boxOk)
                    snprintf(t, sizeof(t), " | %s %u cmds: %.0f,%.0f %.0fx%.0f on stage %.0f,%.0f %.0fx%.0f -> %s", label, s->cmds, s->box[0], s->box[1],
                             s->box[2] - s->box[0], s->box[3] - s->box[1], s->stage[0], s->stage[1], s->stage[2], s->stage[3],
                             PageName(RolePage(s->wheel, s->loot, s->page)));
                else
                    snprintf(t, sizeof(t), " | %s %u cmds: no box", label, s->cmds);
                out += t;
            }
            BPVR_LOG("%s", out.c_str());
        }
    }
}

void OnPresent(ID3D11Resource* backBuffer, bool hudInGame, unsigned epoch)
{
    g_epoch.store(epoch, std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    const bool want = settings::kVrHud && settings::kVrHudWrist && settings::kVrHudGameHud && hudInGame && settings::FirstPersonFeatures();
    if (want && !g_active.load(std::memory_order_relaxed))
        g_activeSince.store(now, std::memory_order_relaxed); // (2026-12-23, EMPTY PAGES: PageLive's grace)
    g_active.store(want, std::memory_order_relaxed);
    static unsigned long long offSince = 0;
    static bool released = true;
    if (!want)
    {
        if (!offSince)
            offSince = now;
        // (5 s off: the panel, the shared texture and the element table let go -- a menu or a scene keeps them for when the HUD is back)
        if (now - offSince >= kReleaseMs && !released)
        {
            ReleaseAll();
            released = true;
        }
        snprintf(settings::gGameHudNote, sizeof(settings::gGameHudNote), "%s",
                 !settings::kVrHudGameHud ? "off: the mod's pages" : !hudInGame ? "waiting for the in-game HUD" : "first person only");
        return;
    }
    offSince = 0;
    released = false;
    PublishFrame(backBuffer, epoch);

    // THE NOTE (each second) and THE LOG (10 s)
    static unsigned long long noteAt = 0, logAt = 0;
    static long long lastUi = 0;
    if (now >= noteAt)
    {
        noteAt = now + 1000;
        const long long ui = g_uiDraws.load(std::memory_order_relaxed);
        const bool drawing = ui != lastUi;
        lastUi = ui;
        int live = 0, known = 0, hidden = 0;
        {
            std::lock_guard<std::mutex> lock(g_pubMutex);
            live = static_cast<int>(g_pub.size());
            for (const Elem& e : g_pub)
                if (HideElem(e.wheel, e.loot, e.page))
                    ++hidden;
        }
        {
            std::lock_guard<std::mutex> lock(g_vbMutex);
            for (const VbEntry& e : g_vbs)
                known += e.core && now - e.seen < 2000 ? 1 : 0;
        }
        float s = 0.0f;
        unsigned samples = 0;
        {
            std::lock_guard<std::mutex> lock(g_panelMutex);
            s = g_panel.map.s;
            samples = g_panel.samples;
        }
        const int page = g_wantPage.load(std::memory_order_relaxed);
        char scale[32] = "";
        if (page >= 0 && s > 0.0f)
            snprintf(scale, sizeof(scale), " x%.2f%s", s, samples > 1 ? " 4x AA" : "");
        if (!drawing)
            snprintf(settings::gGameHudNote, sizeof(settings::gGameHudNote), "waiting for the HUD's draws (needs \"HUD placed per eye\": its UI target)");
        else
        {
            // (2026-12-23: and the RB menu's identity -- learnt from RB presses)
            char wheel[40];
            WheelLabel(wheel, sizeof(wheel));
            snprintf(settings::gGameHudNote, sizeof(settings::gGameHudNote), "%d live elements, %d draw runs known; %s%s; %d hidden in the view%s; RB menu %s",
                     live, known, page >= 0 ? PageName(page) : "screen hidden", scale, hidden,
                     WheelOpen() ? "; RB MENU" : LootOpen() ? "; LOOT POPUP" : "", wheel);
        }
    }
    if (now >= logAt)
    {
        const bool first = logAt == 0;
        logAt = now + kLogMs;
        static int lines = 0;
        if (!first && lines++ < 120)
        {
            Mapping m;
            int passPage = -1;
            unsigned samples = 0;
            {
                std::lock_guard<std::mutex> lock(g_panelMutex);
                m = g_panel.map;
                passPage = g_panel.passPage;
                samples = g_panel.samples;
            }
            BPVR_LOG("game hud (10 s): %lld UI draws (%lld not over the whole target), %lld runs (%lld of known elements); %lld draws replayed in %lld "
                     "passes (%lld second-view runs skipped), %lld hidden in the view; constants patched: text %lld, masks %lld, no copy %lld; screen "
                     "page %s, last pass %s rect %.0f,%.0f %.0fx%.0f x%.2f (%u samples); %lld frames to the screen (%lld waits on it)",
                     g_uiDraws.exchange(0), g_notWhole.exchange(0), g_runs.exchange(0), g_runsKnown.exchange(0), g_replayed.exchange(0),
                     g_passes.exchange(0), g_skipViews.exchange(0), g_hidden.exchange(0), g_patched6.exchange(0), g_patched9.exchange(0),
                     g_noShadow.exchange(0), PageName(g_wantPage.load()), PageName(passPage), m.rect[0], m.rect[1], m.rect[2] - m.rect[0],
                     m.rect[3] - m.rect[1], m.s, samples, g_publishes.exchange(0), g_busy.exchange(0));
            // (2026-12-25, FIRST-DRAW MATCHING)
            BPVR_LOG("game hud (10 s): first-draw matching: %lld runs of unknown buffers followed, %lld draws hidden before their buffer was "
                     "known, %lld runs where a shown movie matched after a hidden draw",
                     g_firstRuns.exchange(0), g_firstHidden.exchange(0), g_firstMixed.exchange(0));
            lastUi = 0;
        }
    }
}

// ================================================================ VULKAN HUD CAPTURE (2026-12-31; user: "Port it"; hudcap.h)
// THE RECORD-TIME HIDE (recording threads). FIRST-DRAW MATCHING exactly as OnHudDraw's probe (the same Step compare, the same
// narrowing, the same 64-list cap), plus a PRIOR: in the Vulkan host every run is "unknown" (its buffer is new each frame), so
// without one the first draws of a hidden element would show every frame while its first steps still match a shown element's
// (most elements start with a 6-index quad at 0 / 0). HUD runs come in a stable order frame to frame, so last frame's element at
// the same run index (VkPlan's g_vkPrev) is a strong prior; it counts only while that element's own list still matches the draws,
// so a wrong guess costs at most a few draws of one frame when elements appear / disappear.
bool VkHudDraw(uint64_t cb, unsigned run, unsigned k, unsigned uiW, unsigned uiH, unsigned count, unsigned start, int base)
{
    if (!g_active.load(std::memory_order_relaxed))
        return false;
    g_uiDraws.fetch_add(1, std::memory_order_relaxed);
    // (GameFrame's fullArea -- the full-target dimmers left out of the boxes -- needs the UI target's size, as OnHudDraw stores it)
    if (g_uiW.load(std::memory_order_relaxed) != uiW)
        g_uiW.store(uiW, std::memory_order_relaxed);
    if (g_uiH.load(std::memory_order_relaxed) != uiH)
        g_uiH.store(uiH, std::memory_order_relaxed);
    if (!settings::kVrHudGameHudHide)
        return false;
    VkRun& r = t_vkRun;
    if (k == 0 || !r.valid || r.cb != cb || r.run != run)
    {
        r = VkRun{};
        r.cb = cb;
        r.run = run;
        r.valid = true;
        if (k != 0)
        {
            // (the run's first draw wasn't seen here -- another thread's, or a command buffer recorded interleaved: not followed)
            r.dead = true;
            g_vkLateRuns.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        g_runs.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(g_matchMutex);
            r.match = g_match;
        }
        {
            std::lock_guard<std::mutex> lock(g_vkPrevMutex);
            r.pred = run < g_vkPrev.size() ? g_vkPrev[run] : 0;
        }
        const size_t n = r.match ? std::min<size_t>(r.match->lists.size(), 64) : 0;
        r.cand = n >= 64 ? ~0ull : (1ull << n) - 1ull;
        r.probe = n > 0;
        if (r.probe)
            g_firstRuns.fetch_add(1, std::memory_order_relaxed);
    }
    if (r.dead || !r.probe || !r.cand || !r.match)
        return false;
    // this draw (index k) against each list the run still matches; one that diverges is dropped
    bool allHide = true, predKept = false, predHide = false;
    uint64_t keep = 0;
    const size_t n = std::min<size_t>(r.match->lists.size(), 64);
    for (size_t i = 0; i < n; ++i)
    {
        if (!(r.cand >> i & 1ull))
            continue;
        const MatchList& m = r.match->lists[i];
        if (k >= m.steps.size())
            continue;
        const Step& s = m.steps[k];
        if (s.count != count || s.start != start || s.base != base)
            continue;
        keep |= 1ull << i;
        allHide &= m.hide;
        if (r.pred && m.core == r.pred)
        {
            predKept = true;
            predHide = m.hide;
        }
    }
    r.cand = keep;
    const bool firstHide = keep && allHide;
    const bool hide = keep && (allHide || (predKept && predHide));
    if (keep && !hide && r.firstHid)
        g_firstMixed.fetch_add(1, std::memory_order_relaxed); // (hidden earlier in the run, then a shown list still matched)
    r.firstHid |= hide;
    if (hide)
    {
        g_hidden.fetch_add(1, std::memory_order_relaxed);
        (firstHide ? g_firstHidden : g_vkPredHidden).fetch_add(1, std::memory_order_relaxed);
    }
    return hide;
}

// WHICH RUNS GO INTO THE PANEL (recording thread, the HUD command buffer's vkEndCommandBuffer): each run matched whole -- its hash
// and step count against every live element's two lists (as Direct3D 11's Answer does for a learnt buffer, here every frame).
int VkPlan(uint64_t cb, const VkStep* steps, size_t n, unsigned runs, unsigned uiW, unsigned uiH, const VkLimits& lim, uint8_t* member, VkMap* out)
{
    if (member && runs)
        memset(member, 0, runs);
    if (out)
        *out = VkMap{};
    if (!g_active.load(std::memory_order_relaxed) || !steps || !n || !runs || !member || !out)
        return 0;
    g_vkPlans.fetch_add(1, std::memory_order_relaxed);
    // each run's hash over its steps in order (count > 0 only -- as ReadList), its step count and first 3 steps (the dump)
    struct RunInfo
    {
        uint64_t hash = kFnv0;
        unsigned n = 0;
        Step first[3] = {};
        int elem = -1;     // index into pub (matched), -1 none
        int cands = 0;     // distinct cores matching (> 1 and not one role page: ambiguous)
        int via = 0;       // bit 0: matched list k = 0, bit 1: k = 1
        bool repeat = false;
        bool kept = false; // ambiguous, taken as last frame's element at this run's place
    };
    thread_local std::vector<RunInfo> info;
    thread_local std::vector<Elem> pub;
    thread_local std::vector<uintptr_t> prev;
    thread_local std::vector<uintptr_t> last;
    info.assign(runs, RunInfo{});
    {
        // (2026-12-31, the logic review: last plan's run -> element memory, the ambiguous runs' tie-break below)
        std::lock_guard<std::mutex> lock(g_vkPrevMutex);
        last.assign(g_vkPrev.begin(), g_vkPrev.end());
    }
    for (size_t i = 0; i < n; ++i)
    {
        const VkStep& s = steps[i];
        if (s.run >= runs || !s.count)
            continue;
        RunInfo& ri = info[s.run];
        ri.hash = HashStep(ri.hash, s.count, s.start, s.base);
        if (ri.n < 3)
            ri.first[ri.n] = Step{s.count, s.start, s.base};
        ++ri.n;
    }
    const int want = g_wantPage.load(std::memory_order_relaxed);
    bool rectOk = false;
    float rect[4] = {};
    {
        std::lock_guard<std::mutex> lock(g_pubMutex); // (a copy: the matching runs outside the lock)
        pub.assign(g_pub.begin(), g_pub.end());
        if (want >= 0 && want < kPages && g_pageRectOk[want])
        {
            rectOk = true;
            memcpy(rect, g_pageRect[want], sizeof(rect));
        }
    }
    // match: the elements (live -- g_pub holds only those -- with their hashes read) with (hash[k], n[k]) == the run's, either k.
    // Distinct cores: one -> matched; several, all on one role page -> the first; else ambiguous. None -> unmatched (drawn as the game
    // draws it, never into the panel). A core matched twice in one command buffer: only its first run is a member (a second view --
    // Direct3D 11's StartMember "repeat" rule); the later one still names it for the prediction (hidden in every view).
    int matched = 0, ambiguous = 0, unmatched = 0, repeats = 0, kept = 0;
    prev.assign(runs, 0);
    for (unsigned r = 0; r < runs; ++r)
    {
        RunInfo& ri = info[r];
        if (!ri.n)
        {
            ++unmatched;
            continue;
        }
        int first = -1, role = -2;
        bool oneRole = true;
        uintptr_t cores[8] = {};
        int nc = 0;
        const uintptr_t lastCore = r < last.size() ? last[r] : 0;
        int lastElem = -1, lastVia = 0;
        for (size_t e = 0; e < pub.size(); ++e)
        {
            const Elem& el = pub[e];
            if (!el.hashOk)
                continue;
            const bool k0 = el.hash[0] == ri.hash && el.n[0] == ri.n, k1 = el.hash[1] == ri.hash && el.n[1] == ri.n;
            if (!k0 && !k1)
                continue;
            if (lastCore && el.core == lastCore && lastElem < 0)
            {
                lastElem = static_cast<int>(e);
                lastVia = (k0 ? 1 : 0) | (k1 ? 2 : 0);
            }
            bool dup = false;
            for (int c = 0; c < nc && !dup; ++c)
                dup = cores[c] == el.core;
            if (dup)
                continue;
            if (nc < 8)
                cores[nc] = el.core;
            ++nc;
            const int rp = RolePage(el.wheel, el.loot, el.page);
            if (first < 0)
            {
                first = static_cast<int>(e);
                role = rp;
                ri.via = (k0 ? 1 : 0) | (k1 ? 2 : 0);
            }
            else if (rp != role)
                oneRole = false;
        }
        ri.cands = nc;
        if (first < 0)
        {
            ++unmatched;
            continue;
        }
        if (nc > 1 && !oneRole)
        {
            // (2026-12-31, the logic review: two live elements with the same step list on different pages -- e.g. one 6-index quad each
            // -- stayed ambiguous every frame, so a hidden one was drawn in the eyes and never reached the panel; Direct3D 11 keeps the
            // element it learnt at an unambiguous moment. Here: last plan's element at this run's place, when it is one of the
            // candidates and no earlier run of this buffer took it, is kept -- runs come in a stable order frame to frame. Still
            // ambiguous from the start, it stays so (the dump's "ambiguous" lines say how often).)
            bool taken = lastElem < 0;
            for (unsigned q = 0; q < r && !taken; ++q)
                taken = info[q].elem >= 0 && pub[info[q].elem].core == lastCore;
            if (taken)
            {
                ++ambiguous;
                continue;
            }
            first = lastElem;
            ri.via = lastVia;
            ri.kept = true;
            ++kept;
        }
        ri.elem = first;
        ++matched;
        prev[r] = pub[first].core;
        for (unsigned q = 0; q < r && !ri.repeat; ++q)
            ri.repeat = info[q].elem >= 0 && pub[info[q].elem].core == pub[first].core;
        if (ri.repeat)
            ++repeats;
    }
    // the RB menu / loot popup stamps (BeginRun's, only while matched; before MemberOf / HideElem: WheelUp's fallback is this stamp)
    {
        const unsigned long long now = GetTickCount64(); // (WheelUp / LootDrawn compare with GetTickCount64)
        bool wheel = false, loot = false;
        for (const RunInfo& ri : info)
            if (ri.elem >= 0)
            {
                wheel |= pub[ri.elem].wheel;
                loot |= pub[ri.elem].loot;
            }
        if (wheel)
            g_wheelAt.store(now, std::memory_order_relaxed);
        if (loot)
            g_lootAt.store(now, std::memory_order_relaxed);
    }
    // the prediction's memory for the next frame (every run, member or not)
    {
        std::lock_guard<std::mutex> lock(g_vkPrevMutex);
        g_vkPrev.swap(prev);
    }
    int members = 0;
    for (unsigned r = 0; r < runs; ++r)
    {
        const RunInfo& ri = info[r];
        if (ri.elem < 0 || ri.repeat)
            continue;
        const Elem& el = pub[ri.elem];
        if (MemberOf(want, el.wheel, el.loot, el.page))
        {
            member[r] = 1;
            ++members;
        }
    }
    g_vkRunsMatched.fetch_add(matched, std::memory_order_relaxed);
    g_vkRunsAmbiguous.fetch_add(ambiguous, std::memory_order_relaxed);
    g_vkRunsKept.fetch_add(kept, std::memory_order_relaxed);
    g_vkRunsUnmatched.fetch_add(unmatched, std::memory_order_relaxed);
    g_vkRepeats.fetch_add(repeats, std::memory_order_relaxed);
    g_vkLastMatched.store(matched, std::memory_order_relaxed);
    // THE ONE-TIME DIAGNOSTIC DUMP (the first live test must settle the matching): once a session, the first plan 20 s or more into
    // the capture -- the runs against the elements, and which of an element's two lists the Vulkan command buffer draws
    const unsigned long long since = g_activeSince.load(std::memory_order_relaxed);
    if (since && GetTickCount64() - since >= kVkDumpAfterMs && !g_vkDumped.load(std::memory_order_relaxed) && !g_vkDumped.exchange(true))
    {
        int via0 = 0, via1 = 0, viaBoth = 0;
        for (const RunInfo& ri : info)
            if (ri.elem >= 0)
                (ri.via == 3 ? viaBoth : ri.via == 1 ? via0 : via1) += 1;
        BPVR_LOG("game hud (Vulkan, once): HUD command buffer 0x%llX: %u runs (%zu draws), UI target %ux%u, %zu live elements; runs matched %d, "
                 "ambiguous %d, unmatched %d, repeats %d -- matched by list k=0 (renderer +0x140) %d, k=1 (+0x148) %d, both %d; screen page %s, "
                 "%d member run(s)",
                 static_cast<unsigned long long>(cb), runs, n, uiW, uiH, pub.size(), matched, ambiguous, unmatched, repeats, via0, via1, viaBoth,
                 PageName(want), members);
        const unsigned shown = std::min(runs, 48u);
        for (unsigned r = 0; r < shown; ++r)
        {
            const RunInfo& ri = info[r];
            char who[128];
            if (ri.elem >= 0)
            {
                const Elem& el = pub[ri.elem];
                char label[24];
                LabelOfId(el.group, el.idx, label, sizeof(label));
                snprintf(who, sizeof(who), "%s (%s%s%s, k%s)", label, PageName(RolePage(el.wheel, el.loot, el.page)), ri.repeat ? ", repeat" : "",
                         ri.kept ? ", ambiguous: last frame's" : ri.cands > 1 ? ", several on one page" : "",
                         ri.via == 3 ? "0+1" : ri.via == 1 ? "0" : "1");
            }
            else if (ri.cands > 1)
                snprintf(who, sizeof(who), "ambiguous (%d cores)", ri.cands);
            else
                snprintf(who, sizeof(who), "none");
            char st[3][40] = {"-", "-", "-"};
            for (unsigned q = 0; q < 3 && q < ri.n; ++q)
                snprintf(st[q], sizeof(st[q]), "%u/%u/%d", ri.first[q].count, ri.first[q].start, ri.first[q].base);
            BPVR_LOG("game hud (Vulkan, once):   run %u: %u draws, hash %016llX, steps %s %s %s -> %s, member %d", r, ri.n,
                     static_cast<unsigned long long>(ri.hash), st[0], st[1], st[2], who, member[r]);
        }
        if (shown < runs)
            BPVR_LOG("game hud (Vulkan, once):   (%u more runs not listed)", runs - shown);
        const size_t elems = std::min<size_t>(pub.size(), 28);
        for (size_t e = 0; e < elems; ++e)
        {
            const Elem& el = pub[e];
            char label[24];
            LabelOfId(el.group, el.idx, label, sizeof(label));
            BPVR_LOG("game hud (Vulkan, once):   element %s core %p: page %s%s%s, k0 %016llX/%u, k1 %016llX/%u, hashes %s", label,
                     reinterpret_cast<void*>(el.core), PageName(el.page), el.wheel ? ", RB menu" : "", el.loot ? ", loot popup" : "",
                     static_cast<unsigned long long>(el.hash[0]), el.n[0], static_cast<unsigned long long>(el.hash[1]), el.n[1],
                     el.hashOk ? "read" : "NOT read");
        }
        if (elems < pub.size())
            BPVR_LOG("game hud (Vulkan, once):   (%zu more elements not listed)", pub.size() - elems);
    }
    if (!members)
        return 0;
    VkMap m;
    if (!rectOk)
    {
        g_vkNoRect.fetch_add(1, std::memory_order_relaxed);
        memset(member, 0, runs);
        return 0;
    }
    if (!MakeMappingVk(rect, uiW, uiH, lim, &m))
    {
        g_vkMapFails.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<int> logs{0};
        if (logs.fetch_add(1, std::memory_order_relaxed) < 10)
            BPVR_LOG("game hud (Vulkan): page %s's rect %.0f,%.0f %.0fx%.0f on a %ux%u UI target can't be mapped into the panel within the "
                     "device's viewport limits (max %.0fx%.0f, bounds %.0f..%.0f) -- not drawn into the screen",
                     PageName(want), rect[0], rect[1], rect[2] - rect[0], rect[3] - rect[1], uiW, uiH, lim.maxW, lim.maxH, lim.boundsMin, lim.boundsMax);
        memset(member, 0, runs);
        return 0;
    }
    m.page = want;
    *out = m;
    {
        std::lock_guard<std::mutex> lock(g_vkMapMutex);
        g_vkLastMap = m;
    }
    g_vkMembers.fetch_add(members, std::memory_order_relaxed);
    return members;
}

void VkNotePass(int page)
{
    if (page < 0)
        return;
    const unsigned long long epoch = g_epoch.load(std::memory_order_relaxed);
    g_vkPass.store(epoch << 32 | static_cast<unsigned long long>(static_cast<unsigned>(page + 1)), std::memory_order_relaxed);
    g_vkPasses.fetch_add(1, std::memory_order_relaxed);
}

int DecorRects(int page, unsigned decor, DecorRect* out, int max)
{
    if (!out || max <= 0)
        return 0;
    DecorRect r[kDecorMax];
    int grp[kDecorMax];
    const int n = std::min(DecorRectsGrouped(page, decor, r, grp, kDecorMax), max);
    for (int i = 0; i < n; ++i)
        out[i] = r[i];
    return n;
}

void VkPublish(HANDLE handle, int page, bool empty)
{
    {
        std::lock_guard<std::mutex> lock(g_frameMutex);
        g_frame.handle = handle;
        ++g_frame.seq;
        g_frame.page = page;
        g_frame.empty = empty;
    }
    g_publishes.fetch_add(1, std::memory_order_relaxed);
}

// THE FRAME BOUNDARY (the present thread): OnPresent's API-free half -- the same gate (with the capture's readiness), the 5 s
// release of the game side, the note and the 10 s log, in Vulkan words; vkhudcap.cpp does the hand-off with what `out` asks for.
void VkPresent(bool hudInGame, unsigned epoch, bool ready, VkFrameWant* out)
{
    if (out)
        *out = VkFrameWant{};
    g_epoch.store(epoch, std::memory_order_relaxed);
    const unsigned long long now = GetTickCount64();
    const bool want = settings::kVrHud && settings::kVrHudWrist && settings::VrHudGameHudOn() && hudInGame && settings::FirstPersonFeatures() && ready;
    if (want && !g_active.load(std::memory_order_relaxed))
        g_activeSince.store(now, std::memory_order_relaxed); // (PageLive's grace; the one-time dump's clock)
    g_active.store(want, std::memory_order_relaxed);
    static unsigned long long offSince = 0;
    static bool released = true;
    if (!want)
    {
        if (!offSince)
            offSince = now;
        // (5 s off: the game side let go -- ReleaseVkGameSide; the Vulkan objects stay, game command buffers may still use them)
        if (now - offSince >= kReleaseMs && !released)
        {
            ReleaseVkGameSide();
            released = true;
        }
        snprintf(settings::gGameHudNote, sizeof(settings::gGameHudNote), "%s",
                 !settings::kVrHudGameHud ? "off: the mod's pages"
                 : !ready                 ? "not available: the Vulkan HUD capture isn't ready (see the log) -- the mod's pages"
                 : !hudInGame             ? "waiting for the in-game HUD"
                                          : "first person only");
        return;
    }
    offSince = 0;
    released = false;
    if (out)
    {
        const int page = g_wantPage.load(std::memory_order_relaxed);
        out->page = page >= 0 && page < kPages ? page : -1;
        const unsigned long long pass = g_vkPass.load(std::memory_order_relaxed);
        const int passPage = static_cast<int>(pass & 0xFFFFFFFFull) - 1;
        const unsigned passEpoch = static_cast<unsigned>(pass >> 32);
        // (a redraw of this page in the last few presents; else the plate alone: nothing of that page is drawn now)
        out->fresh = out->page >= 0 && pass && passPage == out->page && epoch - passEpoch <= 4u;
        out->decor = static_cast<unsigned>(g_decor.load(std::memory_order_relaxed));
    }

    // THE NOTE (each second) and THE LOG (10 s)
    static unsigned long long noteAt = 0, logAt = 0;
    static long long lastUi = 0;
    if (now >= noteAt)
    {
        noteAt = now + 1000;
        const long long ui = g_uiDraws.load(std::memory_order_relaxed);
        const bool drawing = ui != lastUi;
        lastUi = ui;
        int live = 0, hidden = 0;
        {
            std::lock_guard<std::mutex> lock(g_pubMutex);
            live = static_cast<int>(g_pub.size());
            for (const Elem& e : g_pub)
                if (HideElem(e.wheel, e.loot, e.page))
                    ++hidden;
        }
        float s = 0.0f;
        {
            std::lock_guard<std::mutex> lock(g_vkMapMutex);
            s = g_vkLastMap.s / static_cast<float>(kVkSs); // (the 1x panel's scale, as Direct3D 11's note shows it)
        }
        const int page = g_wantPage.load(std::memory_order_relaxed);
        char scale[32] = "";
        if (page >= 0 && s > 0.0f)
            snprintf(scale, sizeof(scale), " x%.2f 2x2 SS", s);
        if (!drawing)
            snprintf(settings::gGameHudNote, sizeof(settings::gGameHudNote), "waiting for the HUD pass");
        else
        {
            char wheel[40];
            WheelLabel(wheel, sizeof(wheel));
            snprintf(settings::gGameHudNote, sizeof(settings::gGameHudNote), "%d live elements, %d draw runs matched; %s%s; %d hidden in the view%s; RB menu %s",
                     live, g_vkLastMatched.load(std::memory_order_relaxed), page >= 0 ? PageName(page) : "screen hidden", scale, hidden,
                     WheelOpen() ? "; RB MENU" : LootOpen() ? "; LOOT POPUP" : "", wheel);
        }
    }
    if (now >= logAt)
    {
        const bool first = logAt == 0;
        logAt = now + kLogMs;
        static int lines = 0;
        if (!first && lines++ < 120)
        {
            VkMap m;
            {
                std::lock_guard<std::mutex> lock(g_vkMapMutex);
                m = g_vkLastMap;
            }
            BPVR_LOG("game hud (10 s, Vulkan): %lld HUD draws, %lld runs (%lld followed by first-draw matching; %lld not: their first draw "
                     "unseen here), %lld draws hidden in the view (%lld by first-draw matching alone, %lld only thanks to last frame's element at "
                     "the run's place), %lld runs where a shown movie matched after a hidden draw",
                     g_uiDraws.exchange(0), g_runs.exchange(0), g_firstRuns.exchange(0), g_vkLateRuns.exchange(0), g_hidden.exchange(0),
                     g_firstHidden.exchange(0), g_vkPredHidden.exchange(0), g_firstMixed.exchange(0));
            BPVR_LOG("game hud (10 s, Vulkan): %lld HUD command buffers planned: runs matched %lld (of them ambiguous, kept as last frame's "
                     "%lld), ambiguous %lld, unmatched %lld, repeats (a second view) %lld; %lld member runs, %lld redraws recorded (%lld without a "
                     "page rect, %lld mapping fails); screen page %s, last mapping %s rect %.0f,%.0f %.0fx%.0f x%.2f (2x panel); %lld frames to the "
                     "screen",
                     g_vkPlans.exchange(0), g_vkRunsMatched.exchange(0), g_vkRunsKept.exchange(0), g_vkRunsAmbiguous.exchange(0), g_vkRunsUnmatched.exchange(0),
                     g_vkRepeats.exchange(0), g_vkMembers.exchange(0), g_vkPasses.exchange(0), g_vkNoRect.exchange(0), g_vkMapFails.exchange(0),
                     PageName(g_wantPage.load()), PageName(m.page), m.rect[0], m.rect[1], m.rect[2] - m.rect[0], m.rect[3] - m.rect[1], m.s,
                     g_publishes.exchange(0));
            lastUi = 0;
        }
    }
}

} // namespace bpvr::hudcap
