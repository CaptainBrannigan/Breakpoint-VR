#pragma once
// GAME HUD SCREENS (hudcap.cpp). 2026-12-23, user: "replace the current screens (except markers) with the ingame hud screens,
// including the rb wheel screens for useables and teammate orders"; then (same day, on the first build's crops): "The screen
// shows our hud but because you're ripping it out of the actual hud, it leaves bad aliasing and visible boxes. We need to find
// the actual hud object and use those panels to populate our wrist screen, not what we're currently doing."
//
// PER-ELEMENT REPLAY (2026-12-23, rebuilt on the Phoenix HUD census; FUNCTION_MAP.md "The census, read", "Per-element HUD
// replay"). Each HUD element is
// one Phoenix movie (a HUD-manager entry's core) whose render list the game draws as one run of indexed draws into the UI target,
// from that core's OWN dynamic vertex buffer, start index / base vertex restarting at 0. So:
//  - GAME THREAD (GameFrame): the HUD manager's cores -- which are LIVE (play time moving), each one's box (its commands' vertices,
//    UI-target pixels, full-target commands left out), its page (where its box sits on its 16:9 stage: bottom right = Weapon,
//    bottom left = Status, top left / middle left = Top left, ...), the RB menu (2026-12-23: LEARNT from RB presses; #0/5 is the
//    loot popup), each page's rect (the union of its live members' boxes; grows at once, shrinks after 3 s) and, on request, each
//    core's command-sequence hash (index count, start, base) -- published under a leaf lock. Reads only.
//  - RECORDING THREADS (hudeye.cpp's DrawIndexed detour, OnHudDraw / Replay): a UI-target draw over the whole target is split into
//    runs (start = base = 0, or another vertex buffer); a run's vertex + index buffer pair is matched ONCE to a core (the run's
//    hash against the cores' published hashes; re-checked every second) and from then on is that element. A run of an element
//    of the page the wrist screen shows (or the RB menu while it draws) is drawn a second time into the mod's panel texture
//    (1024 x 576, 4x MSAA, its own D24S8 stencil), cleared to the screen's dark plate at each pass: the element's rect scaled
//    into the panel by the viewport (x = ox - rx s, ...; scissor = the panel's content area), with copies of the pixel shader's
//    distance-field constants (edge width / s: crisp text at any size) and soft-mask rows (remapped into the panel's pixels).
//    The game's own shaders, blend and textures: the panel looks like the game's HUD, at the panel's resolution.
//    HIDE IN THE VIEW: the original draws of elements whose page is on (and the RB menu's) are skipped in the eyes.
//  - PRESENT THREAD (OnPresent): the panel resolved into a keyed-mutex shared texture, the page dots / grab border drawn with
//    ClearView, handed to vrhud.cpp's own device (LatestFrame) -- no CPU read-back.
// No game call, no hook on game code, no write into GRB.exe's image; D3D11 through the hooks the mod already has.

#include <windows.h>
#include <cstddef>
#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct D3D11_BOX;

namespace bpvr::hudcap {

// The panel (= vrhud.cpp kSpecs[kGameHud]): 16:9, the content area inside a margin, the page dots under it.
constexpr int kPanelW = 1024, kPanelH = 576;
// Pages: settings::kGameHudPageNames' 0..6 (the game's elements by where they sit), 7 = the mod's Markers page (vrhud's own
// panel), kPageWheel = the RB menu (items / team orders) -- shown while the game draws it; (2026-12-23, RB MENU PAGE; user: "The
// selection wheel did not appear as a selectable panel in the settings") also settings page 8, the same value.
enum Page : int
{
    kPageWeapon = 0, // bottom right: the weapon / ammo line + the d-pad quick items
    kPageStatus,     // bottom left: health bar, stamina gauge, stance
    kPageTopLeft,    // top / middle left: the objective tracker
    kPageCompass,    // top centre
    kPageTopRight,   // top / middle right
    kPagePrompts,    // bottom centre
    kPageWhole,      // every element of the pages above
    kPageMarkers,    // (the mod's, vrhud's kWrist panel)
    kPageWheel,      // the RB menu
    // (2026-12-23, LOOT POPUP; user: "I do like [the loot popup] appearing as the current page until it's done so we should keep that,
    // and the rb wheel can do the same") NOT a settings page: the loot / item pickup popup (element #0/5 -- the census's "RB menu"
    // guess was this), shown over the current page while the game draws it ("Loot popup pops up on the screen").
    kPageLoot,
    kPages
};

bool Active(); // one atomic read (decided at Present)

// ---- hudeye.cpp's DrawIndexed detour (recording threads): an indexed draw into the UI target (w x h) whose game viewport is the
// whole target, BEFORE the game's draw. Returns kHudSkip (don't draw it in the eyes) and / or kHudReplay (call Replay after).
enum : unsigned
{
    kHudSkip = 1u,
    kHudReplay = 2u,
};
unsigned OnHudDraw(ID3D11DeviceContext* c, unsigned uiW, unsigned uiH, unsigned count, unsigned start, int base);
void Replay(ID3D11DeviceContext* c, unsigned count, unsigned start, int base); // (takes its own dlss::Guard)
void NoteNotWhole(); // (a UI-target draw whose viewport isn't the whole target: counted only)

// ---- suntiles.cpp's UpdateSubresource detour: the Phoenix pixel constants' CPU copies (cb6 / cb9), while active.
void OnUpdate(ID3D11DeviceContext* c, ID3D11Resource* dst, const D3D11_BOX* box, const void* src);

// ---- stereo.cpp's frame callback (the game thread, no lock of ours held), every game frame.
void GameFrame();

// ---- the Present thread (hudeye::OnPresent): the frame for vrhud, notes, logs.
void OnPresent(ID3D11Resource* backBuffer, bool hudInGame, unsigned epoch);

// ---- VULKAN HUD CAPTURE (2026-12-31; user: "Port it"; analysis\vulkan\hudcap_design.md sections 3.1-3.7) -- the Vulkan host's
// entry points (vkhudcap.cpp; GRB_vulkan.exe only), API-free: the same game side (GameFrame's published elements, their draw steps,
// the page rects, the RB menu / loot popup roles) decides what is hidden and what goes into the panel; vkhudcap.cpp records the
// redraw into the game's own HUD command buffer and hands the panel over at the present. What differs from Direct3D 11: the game
// re-makes every HUD vertex / index buffer each frame there (DISCARD onto pooled VkBuffers), so nothing is keyed by buffer -- a
// run is matched by its draw steps alone: draw by draw while it records (VkHudDraw: first-draw matching plus last frame's element
// at the same run index as the prior) and whole at the command buffer's end (VkPlan: each run's hash against the elements'). The
// panel image there is 2x the 1024 x 576 panel (2x2 supersampled; the hand-off blit averages it down).
//
// Recording threads (vkhudcap.cpp's vkCmdDrawIndexed call-out): one Phoenix draw of the HUD pass whose game viewport is the whole
// target (uiW x uiH = the HUD pass's render area). The run split is the caller's: run = the run's number in the command buffer
// (0..), k = this draw's number in the run (0..), draws with count 0 never come here. True = leave the draw out of the eyes.
bool VkHudDraw(uint64_t cb, unsigned run, unsigned k, unsigned uiW, unsigned uiH, unsigned count, unsigned start, int base);
// The Vulkan viewport limits (VkPhysicalDeviceLimits maxViewportDimensions[0 / 1], viewportBoundsRange[0 / 1]).
struct VkLimits
{
    float maxW = 4096, maxH = 4096, boundsMin = -8192, boundsMax = 8191;
};
// The wanted page's mapping into the 2x panel (2048 x 1152): viewport (vx, vy, vw, vh) = the whole UI target scaled by s so the
// page rect lands centred in the content area; sc = the scissor (x, y, w, h) = the content area; rect = the page rect (UI pixels).
struct VkMap
{
    int page = -1;
    float vx = 0, vy = 0, vw = 0, vh = 0, s = 1;
    int sc[4] = {};
    float rect[4] = {};
};
// One recorded draw step of the HUD pass (count > 0 only), with its run's number.
struct VkStep
{
    uint32_t count = 0, start = 0;
    int32_t base = 0;
    uint32_t run = 0;
};
// Recording thread, vkEndCommandBuffer of a command buffer that recorded HUD draws: its Phoenix HUD draws' steps in record order
// (runs numbered 0..runs-1, count > 0 only). Each run is matched to a live element by its WHOLE step list (hash + count against the
// game side's published lists, both k). member[run] = 1 for the runs to draw into the panel. out = the wanted page's mapping.
// Returns how many runs are members (0 = no redraw). Also: the RB wheel / loot pop-up stamps, the run -> element memory for the
// next frame's prediction (VkHudDraw), the one-time diagnostic dump, counters.
int VkPlan(uint64_t cb, const VkStep* steps, size_t n, unsigned runs, unsigned uiW, unsigned uiH, const VkLimits& lim,
           uint8_t* member /* runs entries */, VkMap* out);
// The redraw of out.page went into the command buffer (vkhudcap.cpp, after recording it): the freshness test at present.
void VkNotePass(int page);
// What the present wants handed over: page -1 = nothing (the capture off / the screen hidden); fresh = a redraw of that page went
// in within the last 4 presents (else the plate alone); decor = Want's packing (page dots, grab border) for DecorRects.
struct VkFrameWant
{
    int page = -1;
    bool fresh = false;
    unsigned decor = 0;
};
// Present thread (vkhudcap::OnPresent): the frame boundary -- OnPresent's API-free half for the Vulkan host (Active, the 5 s
// release of the game side, the dashboard note, the 10 s log). ready = vkhudcap.cpp's capture can run (its detours, functions,
// resources).
void VkPresent(bool hudInGame, unsigned epoch, bool ready, VkFrameWant* out);
// After the hand-off submit went in: the frame for vrhud (LatestFrame). handle = the shared texture (the same one every time).
void VkPublish(HANDLE handle, int page, bool empty);
// One rectangle of the panel's decoration, in 1x panel pixels (kPanelW x kPanelH; right / bottom exclusive), its colour (alpha 1).
struct DecorRect
{
    int l = 0, t = 0, r = 0, b = 0;
    float rgb[3] = {};
};
// The page dots / RB-menu amber bar / grab border for page + decor (g_decor's packing), in 1x panel pixels. Returns the count
// (at most max; 37 always fit). Both hosts draw exactly these (Direct3D 11: ClearView).
int DecorRects(int page, unsigned decor, DecorRect* out, int max);

// ---- vrhud.cpp's thread ----
// The page the screen shows now (-1: none / hidden -- nothing replayed) and its decoration (page dots, grab border 0..4, the RB
// menu's amber bar instead of the dots).
void Want(int page, int pageAt, int pageCount, int border);
bool WheelOpen(); // the RB menu element drew in the last 250 ms (and "RB menu pops up on the screen" is on)
bool WheelDrawn(); // (2026-12-23, RB MENU PAGE) the RB menu element drew in the last 250 ms ("RB menu pops up on the screen" on or off)
// RB WHEEL DETECTION (2026-12-23; user: "RB Menu is still not appearing on the wrist screen"). The game's own wheel state: its state
// object (vtable GRB.exe+4A2B918) pushes input context 0x32 (item wheel) or 0x33 / 0x34 (team orders) while open, and nothing else
// pushes them -- read each game frame (GameFrame, game::InputContextsPushed; reads only). While that is readable (read in the last
// 0.5 s) it alone decides WheelUp / WheelDrawn / WheelOpen (frame-exact, open = pushed); else the learnt element's draws (above /
// below) as before. Its PICTURE is the element whose play time starts with a push (a Phoenix-list movie, "#P/i", not in the HUD
// manager's groups), learnt per mode at its first push while the game HUD is captured.
bool WheelUp();          // the wheel is open: the game's state, else the learnt element drew in the last 250 ms (captured) -- any thread
// (2026-12-23 re-check) ... in that fallback only while RB is held without LB (a wrongly learnt element that keeps drawing can't
// hold the right stick). A learnt element is the RB menu -- hidden from the eyes, on the RB menu page, off its region page -- only
// while WheelUp; closed, it is any other element. The RB-press list is ignored while the state is readable and cleared after 10 s
// of it; a state-learnt element still playing 2 s after the close is forgotten.
bool WheelStateKnown();  // the game's wheel state is readable now (the right stick follows it alone: stereo::RbMenuHasStick)
int WheelMode();         // 0 closed / not known, 1 item wheel, 2 team orders
// (2026-12-23 review) the wheel is open by the game's state (captured) but the open mode's picture isn't learnt yet: vrhud shows the
// RB menu note page ("learning the RB wheel ...") instead of a blank game HUD plate
bool WheelLearning();
// (WheelDrawn = captured && WheelUp; WheelOpen = "RB menu pops up on the screen" && WheelDrawn)
// (2026-12-23, LOOT POPUP RELABELLED; user: "the rb menu doesn't appear on the page, and right stick isn't consumed while it's open.
// But right stick is consumed when an item popup appears on the wrist screen") Element #0/5 is the LOOT POPUP, not the RB menu. The
// RB menu is LEARNT: an element that starts drawing within 0.3 s of an RB press (not LB+RB) and stops within 0.3 s of its release,
// twice (session only). Until then WheelDrawn / WheelOpen are false (no right-stick release) and the RB menu page shows a note.
bool WheelKnown(); // (2026-12-23: also true while the game's wheel state is readable)
void WheelLabel(char* out, size_t n); // "#g/e[, #g/e]" or "not identified yet"; (2026-12-23) by state: "items #P/i, orders ?"
bool LootDrawn(); // the loot popup (#0/5) drew in the last 250 ms
bool LootOpen();  // ... and "Loot popup pops up on the screen" is on (it shows over the current page; the right stick stays ours)
// (2026-12-23, EMPTY PAGES; user: "Compass was always black") the page has a live element now or had one in the last 1.5 s
// (Markers: always; the RB menu page: its element live; Whole HUD: any region page's). False while the game HUD isn't captured.
bool PageLive(int page);
struct Frame
{
    HANDLE handle = nullptr;      // the shared texture (kPanelW x kPanelH RGBA8, keyed mutex: acquire 1, release 0)
    unsigned long long seq = 0;   // new frames only (2026-12-23, review vrhud-panels[2]: never reset, not even by the 5 s release)
    int page = -1;
    bool empty = true;            // no element of that page drew (the plate only)
};
bool LatestFrame(Frame* out); // false: nothing published yet

} // namespace bpvr::hudcap
