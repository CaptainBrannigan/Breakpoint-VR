// System-DLL hooks only (no game code is patched): XInput (the game's own xinput1_3.dll) for the virtual pad, and
// IDXGISwapChain::Present (found through a throwaway swap chain) for the gate and the frame hand-off.
// VULKAN HOST (feature/vulkan, 2026-12-30; analysis/vulkan/module_gating.md, render_size.md; settings.h VulkanHost): in
// GRB_vulkan.exe nothing DXGI / Direct3D 11 is hooked here (no dummy device, no Present, no swap-chain hooks, no d3d11 installer):
// vkhost.cpp's vulkan-1.dll detours drive the frame and call back into this file -- VulkanFrameBegin / VulkanFrameEnd from the
// vkQueuePresentKHR detour (the engine-level part of the Present hook below, and the frame timing), VulkanBufferSize from the
// surface-caps detour (the same buffer-size latch as the DXGI swap chain's). XInput, the engine's window-size filter (its own return
// address there, the same latched size) and the SteamVR worker are as in GRB.exe. (verify round, 2026-12-30: the filter goes in on the
// game's thread at its first vkCreateInstance, InstallEngineWindowFilterEarly, and no eye-sized surface is reported without it.)

#include "hooks.h"

#include "game.h"
#include "vkhost.h" // (VULKAN HOST: SizeLatched, for the engine's window-size filter)

#include "readback.h"
#include "rendersize.h"
#include "scopeview.h"
#include "binoview.h" // BINOCULARS (2026-12-24)
#include "scoperender.h" // (SCOPE RENDER, 2026-12-24: the scope image adopted once a Present)
#include "sharpen.h"
#include "smaa.h"
#include "hudeye.h"
#include "nvg.h"
#include "gradelog.h"
#include "vehicle.h"
#include "suntiles.h"
#include "phoenixcensus.h" // (PHOENIX HUD CENSUS, 2026-12-23)
#include "hudcap.h" // (2026-12-23: the RB menu takes the right stick)
#include "culltrace.h"
#include "nvgcut.h"
#include "vrs.h"
#include "glass.h" // (GLASS NEAR THE EYE, 2026-12-24)
#include "thermalown.h" // (THERMAL: COOL YOUR OWN BODY, 2026-12-24)
#include "perf.h"
#include "prof.h" // (GPU TIME PER VIEW, 2026-12-19: the Present-side timestamps; TWO IMAGES: the right eye's compose)

#include "log.h"
#include "settings.h"
#include "stereo.h"
#include "texrecycle.h" // (DX11 TEXTURE RECYCLING, 2026-12-30: its Present step)
#include "featurebank.h" // (PER-VIEW FEATURE BANKS, 2026-12-30: its Present step, the creation-stack tally)
#include "vr_input.h"
#include "vr_runtime.h"

#include "../../third_party/minhook/include/MinHook.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <Xinput.h>
#include <intrin.h>

#include "dlss.h" // (DLSS / DLAA, 2026-12-18: its Present-side work)
#include "vkscope.h" // (VULKAN HOST, 2026-12-30: the engine window-size filter leaves our hidden scope window alone)

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>
#include <mutex>
#include <thread>

namespace bpvr::hooks {
namespace {

// ---- XInput: controller 0 = the VR controllers (added to a real pad's input) ----
// Controller 0 is reported connected from the start, idle until SteamVR Input runs: a game may only look for pads
// early, and the first test showed no reaction at all once VR started. Hooked in every XInput DLL that loads
// (xinput1_3 in the game folder, xinput1_4, xinput9_1_0), including the undocumented XInputGetStateEx (ordinal 100) that
// many games read instead of XInputGetState.
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputGetCapabilitiesFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
constexpr int kXInputDlls = 3;
const char* const kXInputDllNames[kXInputDlls] = {"xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll"};
XInputGetStateFn g_getState[kXInputDlls] = {};
XInputGetStateFn g_getStateEx[kXInputDlls] = {};
XInputGetCapabilitiesFn g_getCaps[kXInputDlls] = {};
std::atomic<long long> g_stateCalls[kXInputDlls][2] = {}; // [dll][0 = GetState, 1 = GetStateEx], user 0 only
std::atomic<unsigned short> g_lastButtons{0};

SHORT ToThumb(float v)
{
    v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
    return static_cast<SHORT>(std::lround(v * 32767.0f));
}

DWORD AddVrPad(DWORD user, XINPUT_STATE* state, DWORD result)
{
    if (user != 0 || !state)
        return result;
    if (result != ERROR_SUCCESS)
    {
        memset(state, 0, sizeof(*state));
        result = ERROR_SUCCESS;
    }
    vrinput::PadState vr;
    if (!vrinput::GetPad(&vr))
        return result;
    XINPUT_GAMEPAD& pad = state->Gamepad;
    const float full = settings::kStickFullDeflection;
    auto apply = [full](float x, float y, SHORT* outX, SHORT* outY) {
        float len = std::sqrt(x * x + y * y);
        if (len <= 0.05f)
            return;
        float scale = len / full > 1.0f ? 1.0f / len : 1.0f / full;
        *outX = ToThumb(x * scale);
        *outY = ToThumb(y * scale);
    };
    // UPPER BODY LEAN (game.cpp / stereo.cpp): leaning past the input radius adds to the left stick in that direction.
    float moveX = vr.moveX, moveY = vr.moveY, leanX = 0.0f, leanY = 0.0f;
    // (VEHICLES, 2026-12-10: in a seat, or flying the drone, the left stick is the vehicle's -- not turned to the head,
    // and no lean / Body Follows walking added to it.)
    // VEHICLE STATE AGE (2026-12-15, review SL-3; vehicle.cpp): the vehicle state is only updated inside a stereo frame with a
    // head pose, while this poll runs flat too -- a state older than 0.5 s (stereo off, a flat cutscene, the head pose lost)
    // is read as not in a vehicle here, gInVehicle (game.cpp's attachment check, the same frame code) included.
    const bool vehicleCurrent = vehicle::StateCurrent();
    const bool inVehicle = vehicleCurrent && (vehicle::Seated() || vehicle::CurrentType() == vehicle::Type::Drone);
    if (!inVehicle)
        game::MoveStick(&moveX, &moveY); // MOVEMENT FOLLOWS THE HEAD: forward = where the head looks (the lean is already)
    const float ownX = moveX, ownY = moveY; // (your own stick, before the lean / Body Follows input: the skip below)
    const bool haveLean = !inVehicle && game::LeanStick(&leanX, &leanY);
    if (haveLean)
    {
        moveX += leanX;
        moveY += leanY;
        const float len = std::sqrt(moveX * moveX + moveY * moveY);
        if (len > 1.0f)
        {
            moveX /= len;
            moveY /= len;
        }
    }
    // MOVE STICK DEAD ZONE SKIP (settings.h kMoveStickGameDeadzone, 2026-12-14 evening; user: small movements and backing
    // up feel heavy; the inertia review: a sustained 0.12-0.16 move stick was ignored by the game, and Body Follows' 0.17
    // stuck under it). On foot, the summed move vector (your stick + the lean / Body Follows input above) past our own dead
    // zone starts at the game's dead zone G and is full at the full deflection, the direction kept -- so every push past
    // our dead zone reaches the game. Not the turn stick (apply, below); not in a vehicle (inVehicle, or the game thread's
    // attachment check gInVehicle: the vehicle's sticks have their own dead zone in vehicle.cpp). 0 = off: the old linear
    // stick (apply).
    // (2026-12-14 late, the review of it:
    //  - MOVE STICK DEAD ZONE (settings.h kMoveStickDeadzone): our dead zone is a setting, radial, and the same one Body
    //    Follows' "your stick" test uses (stereo.cpp) -- it was a fixed 0.08 here against |x| or |y| > 0.1 there, so a small
    //    push walked the body while Body Follows still added its input to it;
    //  - LEAN TO MOVE (Positional movement 1) unchanged: the lean's input is not remapped -- only your stick is, the lean's
    //    input added to it as before (linear, full at the full deflection); the lean alone, your stick inside the dead
    //    zone, is the old path exactly. Body Follows' input (Positional movement 2) is still summed with your stick and
    //    remapped: its input past the dead zone has to clear the game's. Which one LeanStick carries is Positional movement's
    //    (stereo.cpp publishes the lean-to-move input only in 1, the follow's only in 2);
    //  - not while a menu page is open (game::MenuPageId() != 0, the map too; -1, the page manager not found yet, counts
    //    as one): there small pushes and drift would arrive as G -- the old linear stick instead;
    //  - BODY FACES MOVEMENT (game::NoteMoveInput) gets the vector the game gets when the skip is on, so a small push the
    //    remap carries past the game's dead zone turns the body too -- it was given the vector before the remap.)
    const float skipG = std::fmin(std::fmax(settings::kMoveStickGameDeadzone, 0.0f), 0.5f);
    const float ourDz = std::fmin(std::fmax(settings::kMoveStickDeadzone, 0.02f), 0.3f);
    {
        static float loggedG = -1.0f, loggedDz = -1.0f;
        static int gLogs = 0;
        if ((skipG != loggedG || (skipG > 0.0f && ourDz != loggedDz)) && gLogs < 50)
        {
            ++gLogs;
            loggedG = skipG;
            loggedDz = ourDz;
            if (skipG > 0.0f)
                BPVR_LOG("move stick: the game's dead zone skipped -- on foot, past %.2f (radial) the move stick starts at %.2f, full at %.2f (your "
                         "stick and Body Follows' input; not Lean to move's lean input, not the turn stick, not in a vehicle or a menu)",
                         ourDz, skipG, full);
            else
                BPVR_LOG("move stick: the game's dead zone skip off (the linear stick, 0.05 dead zone, full at %.2f)", full);
        }
    }
    const bool skip = skipG > 0.0f && !inVehicle && !(settings::gInVehicle && vehicleCurrent) && game::MenuPageId() == 0;
    if (skip)
    {
        // A vector past our dead zone, remapped: length G + (1 - G) x (len - dz) / (full - dz), the direction kept.
        // dz: our dead zone (the user's stick), or 0 for Body Follows' own input alone (review 2026-12-14 night: it has no
        // drift, and its least input -- FollowMinInput, 0.1 -- under a raised dead zone left every follow stuck).
        auto remap = [skipG, full](float x, float y, float dz, float* ox, float* oy) {
            const float len = std::sqrt(x * x + y * y);
            if (len <= dz || len < 1e-4f)
                return false;
            const float t = std::fmin(1.0f, (len - dz) / std::fmax(0.01f, full - dz));
            const float out = skipG + (1.0f - skipG) * t;
            *ox = x / len * out;
            *oy = y / len * out;
            return true;
        };
        float gx = 0.0f, gy = 0.0f;
        if (!(haveLean && settings::kPositionalMove == 1))
        {
            // (your stick + Body Follows' input, summed above; the follow's input alone -- your stick inside the dead zone --
            // gets no dead zone of ours)
            const bool ownIdle = std::sqrt(ownX * ownX + ownY * ownY) <= ourDz;
            const bool followAlone = haveLean && ownIdle;
            if (remap(followAlone ? leanX : moveX, followAlone ? leanY : moveY, followAlone ? 0.0f : ourDz, &gx, &gy))
            {
                pad.sThumbLX = ToThumb(gx);
                pad.sThumbLY = ToThumb(gy);
            }
        }
        else if (remap(ownX, ownY, ourDz, &gx, &gy)) // LEAN TO MOVE: your stick remapped, the lean's input added as before
        {
            gx += leanX / full;
            gy += leanY / full;
            const float len = std::sqrt(gx * gx + gy * gy);
            if (len > 1.0f)
            {
                gx /= len;
                gy /= len;
            }
            pad.sThumbLX = ToThumb(gx);
            pad.sThumbLY = ToThumb(gy);
        }
        else
            apply(moveX, moveY, &pad.sThumbLX, &pad.sThumbLY); // (the lean alone: as before)
        game::NoteMoveInput(pad.sThumbLX / 32767.0f, pad.sThumbLY / 32767.0f); // BODY FACES MOVEMENT: what the game gets
    }
    else
    {
        apply(moveX, moveY, &pad.sThumbLX, &pad.sThumbLY);
        game::NoteMoveInput(moveX, moveY); // BODY FACES MOVEMENT (Body faces 3): the way the player moves
    }
    // CAMERA STEER (stereo.cpp): the game camera turned to the head by the right stick; else the player's turn stick.
    float steerX = 0.0f, steerY = 0.0f;
    // (2026-12-23, user: "While this menu is up, it uses right stick input. But our pitch is locked, so when this menu is open we need
    // to unlock the right stick entirely until it closes") The RB menu drawn: the player's right stick goes to the game whole.
    // (2026-12-23 later, user: "right stick is consumed when an item popup appears ... and stays consumed until it goes away": the
    // element taken for the RB menu was the loot popup. WheelDrawn is now only the RB menu LEARNT from RB presses -- hudcap.cpp.)
    // (2026-12-23, review stereo-input[3]: WheelDrawn needs hudcap capturing the game HUD -- VR HUD, wrist screen, "Screens: the game's
    // own HUD", a first-person profile -- so with any of those off, or in Third Person, the steer kept driving the RB menu's stick.
    // stereo::RbMenuHasStick: WheelDrawn while hudcap captures, else RB held without LB on foot -- the same test pauses the steer's
    // live checks and the turn stick there.)
    // (2026-12-23, RB WHEEL DETECTION; user: "RB Menu is still not appearing on the wrist screen": RbMenuHasStick now follows the game's
    // own wheel state first -- its input contexts 0x32 / 0x33 / 0x34 pushed, hudcap::WheelUp -- captured or not.)
    int dronePass = 0;
    if (stereo::RbMenuHasStick())
        apply(vr.turnX, vr.turnY, &pad.sThumbRX, &pad.sThumbRY);
    else if (stereo::DroneSteer(&steerX, &steerY, &dronePass))
    {
        // DRONE STEER (stereo.cpp, 2026-12-24; user: "head look moves view and ui in the drone view, but not the aim"): the drone
        // camera turned to where you look -- both axes (the Third Person pitch rule above is on-foot's); an axis the game holds is
        // your own stick (dronePass). Your stick turns the view base there, so it still adds through the steer.
        SHORT ownX = 0, ownY = 0;
        apply(vr.turnX, vr.turnY, &ownX, &ownY);
        pad.sThumbRX = (dronePass & 1) ? ownX : ToThumb(steerX);
        pad.sThumbRY = (dronePass & 2) ? ownY : ToThumb(steerY);
    }
    else if (stereo::CameraSteer(&steerX, &steerY))
    {
        pad.sThumbRX = ToThumb(steerX);
        if (settings::kThirdPersonMode)
        {
            // THIRD PERSON PITCH (2026-12-23, user: "Third person shouldn't have pitch input from headlook, only controller"):
            // the steer leaves the pitch alone there -- the player's own right stick y passes through.
            SHORT unusedX = 0;
            apply(0.0f, vr.turnY, &unusedX, &pad.sThumbRY);
        }
        else
            pad.sThumbRY = ToThumb(steerY);
    }
    else
        apply(vr.turnX, vr.turnY, &pad.sThumbRX, &pad.sThumbRY);
    pad.wButtons |= vr.buttons;
    pad.wButtons |= game::SlotPadButtons(); // BODY SLOTS: a held slot's action
    // REAL CROUCH (game.cpp, First Person Head Bone): your own B noted first (a tap waits for it to be up 0.3 s, and a stance
    // change right after it is yours: no taps against it), then the game's crouch tapped while a real crouch / stand asks for
    // it. A bit ORed here is always the game's B (Mirrored controls swap B / Y inside vr_input, before this). Not in a vehicle.
    game::NoteUserCrouchButton((pad.wButtons & XINPUT_GAMEPAD_B) != 0);
    if (!inVehicle && game::RealCrouchPress())
        pad.wButtons |= XINPUT_GAMEPAD_B;
    // ANALOG VEHICLE THROTTLE (vehicle.cpp TriggerBytes, 2026-12-24; user: "are our triggers being utilized as a variable input when
    // driving, or is it 0 or 100 input? If it's just being used as a button press please fix that"): in a driven vehicle (the seat
    // or the drone, not a passenger seat) the triggers are the analog pull shaped by the vehicle profile; else -- on foot, a
    // passenger, the profile's analog triggers off -- on / off as before.
    unsigned char vrLt = vr.leftTrigger, vrRt = vr.rightTrigger;
    if (inVehicle)
        vehicle::TriggerBytes(vr.leftTriggerPull, vr.rightTriggerPull, vr.leftTriggerAnalog, vr.rightTriggerAnalog, &vrLt, &vrRt);
    if (vrLt > pad.bLeftTrigger)
        pad.bLeftTrigger = vrLt;
    if (vrRt > pad.bRightTrigger)
        pad.bRightTrigger = vrRt;
    // ADS FROM ALIGNMENT (game.cpp): an eye lined up with the gun's sights holds LT (the game's ADS).
    // (Not with the SHOOTER STANCE: the graph gets the shooter stance instead, game.cpp CustomAdsActive.)
    // (Not in a vehicle: LT / RT are the brake / throttle there.)
    // ATTACHMENT ACTIONS (game.cpp, 2026-12-15 batch 3, verify2 attachgrip 4): an attachment switch outside the game's ADS holds LT
    // briefly ("Aim briefly to switch") -- its own OR: the Shooter Stance (on by default) must not mask it.
    if (!inVehicle && ((game::AdsWanted() && !settings::ShooterStanceOn()) || game::AttachHoldsLt()))
        pad.bLeftTrigger = 0xFF;
    // MANUAL RELOAD (game.cpp): no firing with the magazine out; the game's reload tapped when it's pulled.
    if (!inVehicle)
    {
        bool reloadPress = false;
        if (game::ManualReloadPad(&reloadPress))
            pad.bRightTrigger = 0;
        if (reloadPress)
            pad.wButtons |= XINPUT_GAMEPAD_X;
        // BLOCK AUTOMATIC RELOAD ON EMPTY (game.cpp, 2026-12-20): the trigger held back while the gun in the hands is empty
        // (the game reads it there as a reload); X still reloads.
        if (game::AutoReloadHoldTrigger(pad.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD, (pad.wButtons & XINPUT_GAMEPAD_X) != 0))
            pad.bRightTrigger = 0;
    }
    // VEHICLES (vehicle.cpp): a held steering wheel / handlebars / flight stick sets the sticks (and the collective the
    // triggers) over the above.
    vehicle::ApplyPad(&pad);
    // ANALOG VEHICLE THROTTLE (vehicle.cpp PulseTriggers, 2026-12-24): the pulse fallback on the final triggers (the profile's
    // "Triggers: pulse"; nothing unless TriggerBytes shaped them this poll), and the sent values for the logs / the throttle probe.
    vehicle::PulseTriggers(&pad);
    // SHOULDER SIDE (game.cpp): each RB press is noted, so a side change without one shows as automatic.
    {
        static bool lastRb = false;
        const bool rb = (pad.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) != 0;
        if (rb && !lastRb)
            game::RbPressed();
        lastRb = rb;
    }
    // BUTTON TRACE (nvg.cpp + game.cpp, diagnostics): the traced button (d-pad right = NVG, RB = shoulder swap) held back
    // 0.5 s per press while memory is snapshotted around it.
    if (const unsigned short traced = nvg::TracedButton())
    {
        if (nvg::TracedButtonOut((pad.wButtons & traced) != 0))
            pad.wButtons |= traced;
        else
            pad.wButtons &= static_cast<unsigned short>(~traced);
    }
    // NIGHT VISION (nvg.cpp): a d-pad press is logged with what it did to the game's night vision (the NVG toggle).
    {
        static unsigned short lastDpad = 0;
        const unsigned short dpad = pad.wButtons & 0x000F;
        if (const unsigned short pressed = dpad & ~lastDpad)
            nvg::OnDpad(static_cast<unsigned short>(pressed & (0u - pressed))); // (the lowest one)
        lastDpad = dpad;
    }
    // Consumers skip a packet number they've seen: bump it whenever what we report changes.
    static XINPUT_GAMEPAD last{};
    static DWORD extra = 0;
    if (memcmp(&pad, &last, sizeof(pad)) != 0)
    {
        last = pad;
        ++extra;
    }
    state->dwPacketNumber += extra;
    g_lastButtons.store(pad.wButtons, std::memory_order_relaxed);
    game::SetMoveStick(pad.sThumbLX / 32767.0f, pad.sThumbLY / 32767.0f); // CUSTOM MOVE SPEEDS: the direction blend
    return result;
}

template <int N> DWORD WINAPI HookedGetState(DWORD user, XINPUT_STATE* state)
{
    if (user == 0)
        g_stateCalls[N][0].fetch_add(1, std::memory_order_relaxed);
    return AddVrPad(user, state, g_getState[N](user, state));
}

template <int N> DWORD WINAPI HookedGetStateEx(DWORD user, XINPUT_STATE* state)
{
    if (user == 0)
        g_stateCalls[N][1].fetch_add(1, std::memory_order_relaxed);
    return AddVrPad(user, state, g_getStateEx[N](user, state));
}

template <int N> DWORD WINAPI HookedGetCaps(DWORD user, DWORD flags, XINPUT_CAPABILITIES* caps)
{
    DWORD result = g_getCaps[N](user, flags, caps);
    if (user != 0 || !caps || result == ERROR_SUCCESS)
        return result;
    memset(caps, 0, sizeof(*caps));
    caps->Type = XINPUT_DEVTYPE_GAMEPAD;
    caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->Gamepad.wButtons = 0xF3FF;
    caps->Gamepad.bLeftTrigger = caps->Gamepad.bRightTrigger = 0xFF;
    caps->Gamepad.sThumbLX = caps->Gamepad.sThumbLY = caps->Gamepad.sThumbRX = caps->Gamepad.sThumbRY = static_cast<SHORT>(0xFFC0);
    return ERROR_SUCCESS;
}

// XInputGetKeystroke: button press / release events, which some games read for menus instead of the state. The VR
// pad's button changes are queued as events for pad 0 and handed out before the real pad's.
using XInputGetKeystrokeFn = DWORD(WINAPI*)(DWORD, DWORD, PXINPUT_KEYSTROKE);
XInputGetKeystrokeFn g_getKeystroke[kXInputDlls] = {};
std::atomic<long long> g_keystrokeCalls[kXInputDlls] = {};

struct KeystrokeQueue
{
    std::mutex mutex;
    WORD lastButtons = 0;
    XINPUT_KEYSTROKE events[32];
    int head = 0, count = 0;
} g_keystrokes;

void QueueVrKeystrokesLocked()
{
    struct Map
    {
        WORD mask, vk;
    };
    static const Map kMap[] = {
        {XINPUT_GAMEPAD_A, VK_PAD_A}, {XINPUT_GAMEPAD_B, VK_PAD_B}, {XINPUT_GAMEPAD_X, VK_PAD_X}, {XINPUT_GAMEPAD_Y, VK_PAD_Y},
        {XINPUT_GAMEPAD_RIGHT_SHOULDER, VK_PAD_RSHOULDER}, {XINPUT_GAMEPAD_LEFT_SHOULDER, VK_PAD_LSHOULDER},
        {XINPUT_GAMEPAD_DPAD_UP, VK_PAD_DPAD_UP}, {XINPUT_GAMEPAD_DPAD_DOWN, VK_PAD_DPAD_DOWN},
        {XINPUT_GAMEPAD_DPAD_LEFT, VK_PAD_DPAD_LEFT}, {XINPUT_GAMEPAD_DPAD_RIGHT, VK_PAD_DPAD_RIGHT},
        {XINPUT_GAMEPAD_START, VK_PAD_START}, {XINPUT_GAMEPAD_BACK, VK_PAD_BACK},
        {XINPUT_GAMEPAD_LEFT_THUMB, VK_PAD_LTHUMB_PRESS}, {XINPUT_GAMEPAD_RIGHT_THUMB, VK_PAD_RTHUMB_PRESS},
    };
    vrinput::PadState vr;
    WORD now = vrinput::GetPad(&vr) ? vr.buttons : 0;
    WORD changed = now ^ g_keystrokes.lastButtons;
    g_keystrokes.lastButtons = now;
    for (const Map& m : kMap)
        if ((changed & m.mask) && g_keystrokes.count < 32)
        {
            XINPUT_KEYSTROKE& k = g_keystrokes.events[(g_keystrokes.head + g_keystrokes.count++) % 32];
            k = XINPUT_KEYSTROKE{};
            k.VirtualKey = m.vk;
            k.Flags = (now & m.mask) ? XINPUT_KEYSTROKE_KEYDOWN : XINPUT_KEYSTROKE_KEYUP;
            k.UserIndex = 0;
        }
}

template <int N> DWORD WINAPI HookedGetKeystroke(DWORD user, DWORD reserved, PXINPUT_KEYSTROKE keystroke)
{
    g_keystrokeCalls[N].fetch_add(1, std::memory_order_relaxed);
    if (keystroke && (user == 0 || user == XUSER_INDEX_ANY))
    {
        std::lock_guard<std::mutex> lock(g_keystrokes.mutex);
        QueueVrKeystrokesLocked();
        if (g_keystrokes.count > 0)
        {
            *keystroke = g_keystrokes.events[g_keystrokes.head];
            g_keystrokes.head = (g_keystrokes.head + 1) % 32;
            --g_keystrokes.count;
            return ERROR_SUCCESS;
        }
    }
    return g_getKeystroke[N](user, reserved, keystroke);
}

// HOOK BATCHES (2026-12-15, review SL-10; log: InitThread 19:21:17.92 -> the CreateSwapChain hook 19:21:23.12, ~35 ms per
// hook -- 11 XInput hooks took 18.000 -> 18.355). Each MH_EnableHook takes a snapshot of every thread on the system and
// suspends the game's threads while it patches one target, so every hook here froze the game once during its boot. This
// file's hooks are now created at once (MH_CreateHook: the original is set then) and queued, and each batch is enabled in
// one pass (MH_QueueEnableHook + one MH_ApplyQueued: one freeze). MH_ApplyQueued only touches hooks whose queued state
// differs from their enabled state, so the other files' installers (enabled one by one, as before) are never affected;
// if the pass fails part way, the batch falls back to enabling each hook alone. The per-hook log lines are as before.
struct HookBatch
{
    static constexpr int kMax = 32;
    void* target[kMax] = {};
    char label[kMax][112] = {};
    bool ok[kMax] = {};
    int count = 0;

    // Created now, enabled at Apply. False if it couldn't be created (logged).
    bool Add(void* t, void* detour, void** original, const char* name)
    {
        if (!t)
            return false;
        MH_STATUS s = MH_CreateHook(t, detour, original);
        if (s == MH_OK && count >= kMax)
            s = MH_EnableHook(t); // (more than a batch holds: on its own, as before)
        else if (s == MH_OK)
        {
            s = MH_QueueEnableHook(t);
            if (s == MH_OK)
            {
                target[count] = t;
                strncpy_s(label[count], sizeof(label[count]), name, _TRUNCATE);
                ok[count] = false;
                ++count;
                return true;
            }
        }
        BPVR_LOG("%s hook @ %p: %s", name, t, MH_StatusToString(s));
        return s == MH_OK;
    }

    // One pass for every queued hook. True if all of them are enabled.
    bool Apply(const char* what)
    {
        if (!count)
            return true;
        LARGE_INTEGER f{}, a{}, b{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        const MH_STATUS s = MH_ApplyQueued();
        QueryPerformanceCounter(&b);
        bool all = true;
        for (int i = 0; i < count; ++i)
        {
            MH_STATUS one = s;
            if (s != MH_OK)
            {
                one = MH_EnableHook(target[i]); // (the fallback: one by one)
                if (one == MH_ERROR_ENABLED)
                    one = MH_OK; // (the pass had got to it)
            }
            ok[i] = one == MH_OK;
            all = all && ok[i];
            BPVR_LOG("%s hook @ %p: %s", label[i], target[i], MH_StatusToString(one));
        }
        BPVR_LOG("hooks: %s -- %d enabled in one pass, %.1f ms (%s)", what, count, f.QuadPart ? (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart : 0.0,
                 s == MH_OK ? "MH_OK" : "the pass failed: enabled one by one instead");
        count = 0;
        return all;
    }
};
HookBatch g_batch; // (InitThread only)

bool HookExport(HMODULE module, const char* label, const char* name, void* detour, void** original)
{
    void* target = reinterpret_cast<void*>(GetProcAddress(module, name));
    if (!target)
        return false;
    return g_batch.Add(target, detour, original, label); // (HOOK BATCHES: enabled by InstallXInput)
}

template <int N> bool HookXInputDll()
{
    // xinput1_3 resolves to the game folder's copy (the one the game uses); the others are system DLLs.
    HMODULE x = LoadLibraryA(kXInputDllNames[N]);
    if (!x)
        return false;
    char path[MAX_PATH] = {};
    GetModuleFileNameA(x, path, MAX_PATH);
    BPVR_LOG("XInput: %s", path);
    std::string base = kXInputDllNames[N];
    bool ok = HookExport(x, (base + " XInputGetState").c_str(), "XInputGetState", reinterpret_cast<void*>(&HookedGetState<N>),
                         reinterpret_cast<void**>(&g_getState[N]));
    HookExport(x, (base + " XInputGetStateEx (#100)").c_str(), reinterpret_cast<const char*>(100),
               reinterpret_cast<void*>(&HookedGetStateEx<N>), reinterpret_cast<void**>(&g_getStateEx[N]));
    HookExport(x, (base + " XInputGetCapabilities").c_str(), "XInputGetCapabilities", reinterpret_cast<void*>(&HookedGetCaps<N>),
               reinterpret_cast<void**>(&g_getCaps[N]));
    HookExport(x, (base + " XInputGetKeystroke").c_str(), "XInputGetKeystroke", reinterpret_cast<void*>(&HookedGetKeystroke<N>),
               reinterpret_cast<void**>(&g_getKeystroke[N]));
    return ok;
}

bool InstallXInput()
{
    bool any = HookXInputDll<0>();
    any = HookXInputDll<1>() || any;
    any = HookXInputDll<2>() || any;
    if (!g_batch.Apply("XInput")) // (HOOK BATCHES: the three DLLs' hooks in one pass)
        BPVR_ERROR("XInput: not every hook could be enabled (above)");
    if (!any)
        BPVR_ERROR("no XInput DLL could be hooked: no virtual pad");
    return any;
}

void LogXInputUse()
{
    static unsigned long long next = 0;
    unsigned long long now = GetTickCount64();
    if (now < next)
        return;
    next = now + 10000;
    char line[256];
    int len = snprintf(line, sizeof(line), "XInput reads of pad 0 so far:");
    for (int i = 0; i < kXInputDlls; ++i)
        len += snprintf(line + len, sizeof(line) - len, " %s %lld/%lld/%lld", kXInputDllNames[i], g_stateCalls[i][0].load(),
                        g_stateCalls[i][1].load(), g_keystrokeCalls[i].load());
    BPVR_DETAIL("%s (GetState/GetStateEx/GetKeystroke)", line);
}

// ---- Present ----
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFn g_present = nullptr;
bool g_frameStereo = false; // (FRAME TIMING: stereo ran this frame)
std::atomic<bool> g_swapChainWindowed{true}; // exclusive fullscreen keeps the real size (its buffer isn't enlarged)

// TV CLEAR (2026-12-14, user: "on one death in the menu it had an old image of where I had just been looking on the tv
// screen where the menu wasn't visible"). Flat at window size (stereo.cpp) draws only the top-left 1 / render scale of
// the back buffer, and nothing ever redrew the rest, so the window -- it shows the whole buffer -- kept the last
// full-size frame around the menu for as long as the menu was up (at a death: the view at that moment). After the
// headset's copy of the frame, the rest of the buffer is cleared to black. Only for a flat frame laid out that way
// (the frame's own layout: never a stereo frame, never a loading screen drawn across the window).
void ClearOutsideScreen(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, float u, float v)
{
    static bool unavailable = false;
    if (unavailable)
        return;
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) || !c1)
    {
        unavailable = true;
        BPVR_LOG("tv clear: no ID3D11DeviceContext1 -- the window keeps the old picture around the flat screen");
        return;
    }
    ID3D11RenderTargetView* rtv = nullptr;
    if (FAILED(device->CreateRenderTargetView(backBuffer, nullptr, &rtv)) || !rtv)
    {
        c1->Release();
        unavailable = true;
        BPVR_LOG("tv clear: no render target view on the back buffer -- the window keeps the old picture around the flat screen");
        return;
    }
    D3D11_TEXTURE2D_DESC desc;
    backBuffer->GetDesc(&desc);
    const LONG w = std::lround(desc.Width * u), h = std::lround(desc.Height * v);
    const D3D11_RECT rects[2] = {{w, 0, static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height)}, {0, h, w, static_cast<LONG>(desc.Height)}};
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    c1->ClearView(rtv, black, rects, 2);
    rtv->Release();
    c1->Release();
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        BPVR_LOG("tv clear: the back buffer outside the flat screen's %ldx%ld is cleared while flat", w, h);
    }
}

// ---- TEXTURE CHURN (2026-12-30; user: "let's copy the recycling to dx11") ----
// In GRB_vulkan.exe our scope view made the engine's size-keyed render-target pool recreate both views' targets every frame (~1,600
// memory allocations / 66 GB per 10 s until recycled). Whether GRB.exe does the same: ID3D11Device::CreateTexture2D (vtable slot 5, in
// d3d11.dll -- a system DLL, as the Present hook) counted, render / depth targets apart, a line every 10 s while any are made. (The mod's
// own few textures are counted too.)
// (2026-12-30, live: nvg.cpp already hooks CreateTexture2D -- a second hook there is MH_ERROR_ALREADY_CREATED; its detour counts here)
std::atomic<long long> g_tex2dCalls{0}, g_tex2dTargets{0}, g_tex2dTargetPixels{0};

void TexChurnFrame(ID3D11Device*)
{
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (!next)
        next = now + 10000;
    else if (now >= next)
    {
        next = now + 10000;
        const long long calls = g_tex2dCalls.exchange(0), targets = g_tex2dTargets.exchange(0), px = g_tex2dTargetPixels.exchange(0);
        static int lines = 0;
        if (calls && lines++ < 300)
            BPVR_LOG("texture churn (10 s): CreateTexture2D %lld calls, %lld of them render / depth / UAV targets (%.1f Mpx in all)", calls, targets,
                     px / 1e6);
    }
}

void OnPresent(IDXGISwapChain* swapChain)
{
    readback::OnPresent();
    suntiles::OnPresent();
    phoenixcensus::OnPresent(); // PHOENIX HUD CENSUS (2026-12-23): the button and the frame steps
    culltrace::Frame(); // CULLING TRACE: the button and the frame steps
    nvgcut::Frame();    // NVG LENS CUT: the frame counter, the 5 s log
    vrs::Frame();       // VARIABLE-RATE SHADING: the note and the 10 s log
    glass::Frame();     // GLASS NEAR THE EYE (2026-12-24): the note and the 5 s log
    thermalown::Frame(); // THERMAL: COOL YOUR OWN BODY (2026-12-24): on / off, the note and the 5 s log
    game::SetInPresent(true); // (SLOT GAME ACTIONS, game.cpp: a FrameUpdate the fallback drives from here queues no game action)
    stereo::OnPresent();
    game::SetInPresent(false);
    nvg::Frame(); // NIGHT VISION: the d-pad log
    gradelog::Frame(swapChain); // COLOUR AND GRAIN LOG: the tone map / sharpening constants, every 5 s
    LogXInputUse();
    vr::FrameStamp stamp; // flat unless stereo is running
    g_frameStereo = false;
    if (!vr::IsConnected())
        return;
    stereo::StampForPresent(&stamp);
    stereo::CheckAerPresent(); // AER PRESENT CHECK (2026-12-30): log only -- DX11's verified lag as the Vulkan host's calibration
    g_frameStereo = stamp.stereo; // (FRAME TIMING: only while stereo runs)
    readback::TerrainFrame(stamp.stereo); // TERRAIN TILE COUNTERS: sampled each frame, a line every 5 s while stereo runs
    ID3D11Device* device = nullptr;
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) &&
        SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer))))
    {
        TexChurnFrame(device); // (TEXTURE CHURN: the game's CreateTexture2D counted, a line every 10 s)
        texrecycle::Frame();   // (DX11 TEXTURE RECYCLING: off -> let go; its 10 s line)
        featurebank::Frame(reinterpret_cast<uintptr_t>(device)); // (PER-VIEW FEATURE BANKS: install / uninstall request, its 10 s lines)
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        // (2026-12-20, merged to master: two images' compose of the right half removed with the method; only the both-eyes image
        // check is stepped here.)
        vr::SecondImageCheckStep(context);
        prof::Mark(context, prof::kMarkCompose); // (GPU TIME PER VIEW, prof.h 2026-12-19: the Present-side segments)
        // SCOPE RENDER (2026-12-24; scoperender.h): this Present's capture of our scope output's image adopted for the stamp (or dropped)
        // once, before the optic's window is drawn for either eye
        scoperender::OnPresent(context, stamp);
        // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the
        // same frame? That was my original intention"; vr_runtime.cpp BeginBothEyes): the back buffer is the left eye whole -- its
        // passes run as for a frame-sequential left eye; then the right eye from our second output goes over the back buffer and the
        // same passes run for it; PublishEyes hands both over and puts the left eye back for the window. No usable right eye: the
        // frame isn't shown. (Every other stamp: the passes once, as before.)
        vr::FrameStamp passStamp = stamp;
        if (stamp.bothEyes)
            passStamp.eye = 0;
        smaa::Draw(device, context, backBuffer, passStamp); // SMAA: before the sharpening
        sharpen::Draw(device, context, backBuffer, passStamp); // VR SHARPENING: before the optic's window

        scopeview::Draw(device, context, backBuffer, passStamp); // SCOPE VIEW: the optic's window into the eye half / halves
        binoview::Draw(device, context, backBuffer, passStamp);  // BINOCULARS (2026-12-24): the eyepieces while the game's binoculars are up
        if (stamp.bothEyes && !stamp.skip)
        {
            if (vr::BeginBothEyes(device, context, backBuffer, stamp))
            {
                passStamp.eye = 1;
                smaa::Draw(device, context, backBuffer, passStamp);
                sharpen::Draw(device, context, backBuffer, passStamp);
                scopeview::Draw(device, context, backBuffer, passStamp);
                binoview::Draw(device, context, backBuffer, passStamp);
            }
            else
                stamp.skip = true;
        }
        prof::Mark(context, prof::kMarkPasses);
        if (!stamp.skip) // (FRAME LAYOUT: a frame that isn't shown -- the headset keeps the last one)
            vr::PublishEyes(device, context, backBuffer, stamp); // pairs alternating-eye frames, else as is
        prof::Mark(context, prof::kMarkPublish);
        if (context && !stamp.stereo && !stamp.skip && (stamp.screenU < 0.999f || stamp.screenV < 0.999f))
            ClearOutsideScreen(device, context, backBuffer, stamp.screenU, stamp.screenV); // (TV CLEAR, after the headset's copy)
        if (context)
            context->Release();
    }
    if (backBuffer)
        backBuffer->Release();
    if (device)
        device->Release();
}

// FRAME TIMING (perf.h): the game's frame interval measured at each Present, the time the real Present blocked, and every
// 5 s one line with the mod's own time per frame and how long each new image stayed up in the headset.
long long g_presentCallStart = 0, g_presentCallEnd = 0;
void FrameTiming(long long tEnter)
{
    static long long lastEnter = 0, windowStart = 0, blockTicks = 0;
    static int frames = 0;
    static double sum = 0.0, sumSq = 0.0, maxMs = 0.0;
    static double intervals[1024];
    blockTicks += g_presentCallEnd - g_presentCallStart;
    if (lastEnter)
    {
        const double ms = perf::ToMs(tEnter - lastEnter);
        if (ms < 1000.0) // (not across a pause / load)
        {
            if (frames < 1024)
                intervals[frames] = ms;
            ++frames;
            sum += ms;
            sumSq += ms * ms;
            maxMs = std::fmax(maxMs, ms);
        }
    }
    lastEnter = tEnter;
    if (!windowStart)
        windowStart = tEnter;
    if (perf::ToMs(tEnter - windowStart) < 5000.0)
        return;
    const double secs = perf::ToMs(tEnter - windowStart) / 1000.0;
    double mod[perf::kBucketCount];
    for (int b = 0; b < perf::kBucketCount; ++b)
        mod[b] = perf::ToMs(perf::g_ticks[b].exchange(0, std::memory_order_relaxed));
    int held[6];
    for (int i = 0; i < 6; ++i)
        held[i] = perf::g_held[i].exchange(0, std::memory_order_relaxed);
    if (frames > 0 && settings::kLogFrameTiming && g_frameStereo)
    {
        const double avg = sum / frames, sd = std::sqrt(std::fmax(0.0, sumSq / frames - avg * avg));
        int slow = 0;
        for (int i = 0; i < frames && i < 1024; ++i)
            if (intervals[i] > 1.5 * avg)
                ++slow;
        double modTotal = 0.0;
        for (int b = 0; b < perf::kBucketCount; ++b)
            modTotal += mod[b];
        char parts[256] = "";
        size_t used = 0;
        for (int b = 0; b < perf::kBucketCount && used < sizeof(parts); ++b)
            used += static_cast<size_t>(snprintf(parts + used, sizeof(parts) - used, "%s%s %.2f", b ? ", " : "", perf::kBucketNames[b], mod[b] / frames));
        static int lines = 0;
        // (VULKAN HOST, 2026-12-30: the same line from VulkanFrameEnd, marked "Vulkan" -- "the real Present" is vkQueuePresentKHR there,
        // and "present-side" is VulkanFrameBegin's engine-level part plus vkhost.cpp's hand-off; for the DX11 / Vulkan comparison)
        if (lines++ < 2000)
            BPVR_LOG("frame timing (%.1f s, AER %s%s): %.1f fps, frame %.1f ms avg / %.1f max, spread %.1f ms, %d of %d over 1.5x the average; "
                     "the real Present blocked %.1f ms a frame; the mod %.2f ms a frame (%s); each new image stayed up 1/2/3/4/5+ headset "
                     "frames: %d/%d/%d/%d/%d",
                     secs, settings::AerOn() ? "on" : "off", settings::VulkanHost() ? ", Vulkan" : "", frames / secs, avg, maxMs, sd, slow, frames,
                     perf::ToMs(blockTicks) / frames, modTotal / frames, parts, held[1], held[2], held[3], held[4], held[5]);
        snprintf(settings::gFrameTimingNote, sizeof(settings::gFrameTimingNote), "%.0f fps, %.1f ms spread, mod %.2f ms", frames / secs, sd,
                 modTotal / frames);
    }
    windowStart = tEnter;
    frames = 0;
    sum = sumSq = maxMs = 0.0;
    blockTicks = 0;
}

// MAX FRAMES QUEUED AHEAD (settings.h kMaxFrameLatency, 2026-12-14 evening; the terrain virtual texture analysis, its
// verdict's option 3): IDXGIDevice1::SetMaximumFrameLatency on the game's device, at its Present (D3D / DXGI calls only).
// The device's value before we first set one is the game's own (logged once per device; DXGI's default is 3); 0 puts it
// back. Looked at again when the swap chain, its buffer size (a ResizeBuffers) or the setting changes, and every 5 s
// otherwise: a value the game set over ours is taken as its new own value and ours set again. The game's swap chain is
// the blt model (swap effect 0, log 19:22), where the device's value applies (a flip-model waitable swap chain would
// ignore it). Logged at each change, 50 lines a session.
void FrameLatency(IDXGISwapChain* swapChain, UINT width, UINT height)
{
    static const void* lastChain = nullptr;  // (identities only: no reference is kept)
    static const void* lastDevice = nullptr;
    static UINT lastW = 0, lastH = 0, gameValue = 0, ours = 0; // ours: the value we set on this device, 0 = none in force
    static int lastWant = -1, lines = 0;
    static unsigned long long nextCheck = 0;
    // (review 2026-12-14 night: only while SteamVR is connected -- the flat game and a mod-off baseline keep the game's own
    // queue; 0 restores it.)
    const int want = !vr::IsConnected() ? 0 : settings::kMaxFrameLatency < 0 ? 0 : settings::kMaxFrameLatency > 3 ? 3 : settings::kMaxFrameLatency;
    const unsigned long long now = GetTickCount64();
    if (swapChain == lastChain && width == lastW && height == lastH && want == lastWant && now < nextCheck)
        return;
    nextCheck = now + 5000;
    lastChain = swapChain;
    lastW = width;
    lastH = height;
    const bool wantChanged = want != lastWant;
    lastWant = want;
    IDXGIDevice1* device = nullptr;
    if (FAILED(swapChain->GetDevice(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&device))) || !device)
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            BPVR_LOG("frame latency: the swap chain's device has no IDXGIDevice1 -- the game's own frame queue stays");
            snprintf(settings::gFrameLatencyNote, sizeof(settings::gFrameLatencyNote), "unavailable (no IDXGIDevice1)");
        }
        return;
    }
    UINT current = 0;
    if (FAILED(device->GetMaximumFrameLatency(&current)))
        current = 0;
    if (device != lastDevice)
    {
        lastDevice = device;
        gameValue = current;
        ours = 0;
        if (lines++ < 50)
            BPVR_LOG("frame latency: the game's device %p queues up to %u frames ahead (its own maximum frame latency)",
                     static_cast<void*>(device), current);
    }
    else if (ours && current != ours)
    {
        if (lines++ < 50)
            BPVR_LOG("frame latency: the game set its maximum frame latency to %u over our %u -- taken as its own, ours set again",
                     current, ours);
        gameValue = current;
        ours = 0;
    }
    else if (!ours && current != gameValue)
    {
        if (lines++ < 50)
            BPVR_LOG("frame latency: the game changed its maximum frame latency %u -> %u", gameValue, current);
        gameValue = current;
    }
    const UINT target = want > 0 ? static_cast<UINT>(want) : gameValue;
    if (target && current != target)
    {
        const HRESULT hr = device->SetMaximumFrameLatency(target);
        if (SUCCEEDED(hr))
        {
            if (lines++ < 50)
                BPVR_LOG("frame latency: maximum frames queued ahead %u -> %u (%s)", current, target,
                         want > 0 ? "the dashboard's" : "the game's own, restored");
            current = target;
            ours = want > 0 ? target : 0;
        }
        else if (lines++ < 50)
            BPVR_LOG("frame latency: SetMaximumFrameLatency(%u) failed (0x%08lX) -- %u stays", target, static_cast<unsigned long>(hr), current);
    }
    else
    {
        ours = want > 0 ? target : 0; // (already the value wanted)
        if (wantChanged && lines++ < 50)
            BPVR_LOG("frame latency: maximum frames queued ahead %u (%s; already in force)", current,
                     want > 0 ? "the dashboard's" : "the game's own");
    }
    device->Release();
    settings::gFrameLatencyNow = static_cast<int>(current);
    settings::gFrameLatencyGame = static_cast<int>(gameValue);
    snprintf(settings::gFrameLatencyNote, sizeof(settings::gFrameLatencyNote), "now %u (the game's %u); 1 costs fps", current, gameValue);
}

HRESULT HookedPresentBody(IDXGISwapChain* swapChain, UINT sync, UINT flags)
{
    DXGI_SWAP_CHAIN_DESC d{};
    swapChain->GetDesc(&d);
    static UINT lastW = 0, lastH = 0;
    if (d.BufferDesc.Width != lastW || d.BufferDesc.Height != lastH)
    {
        lastW = d.BufferDesc.Width;
        lastH = d.BufferDesc.Height;
        RECT client{};
        GetClientRect(d.OutputWindow, &client);
        BPVR_LOG("Present: buffer %ux%u format %d, window %ldx%ld, %s, swap effect %d", lastW, lastH, d.BufferDesc.Format,
                 client.right, client.bottom, d.Windowed ? "windowed" : "fullscreen", d.SwapEffect);
    }
    g_swapChainWindowed.store(d.Windowed != FALSE);
    stereo::NoteBackBuffer(d.BufferDesc.Width, d.BufferDesc.Height);
    rendersize::OnPresent(d.BufferDesc.Width, d.BufferDesc.Height);
    if (!(flags & DXGI_PRESENT_TEST))
    {
        perf::Scope work(perf::kPresentWork); // (FRAME TIMING: the HUD per eye and everything in OnPresent)
        FrameLatency(swapChain, d.BufferDesc.Width, d.BufferDesc.Height); // MAX FRAMES QUEUED AHEAD (VR or not)
        // HUD PER EYE: the back buffer (compared by pointer only; the reference is dropped at once) and this frame's shift.
        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) && back)
        {
            hudeye::OnPresent(back, d.BufferDesc.Width, d.BufferDesc.Height);
            back->Release();
        }
        // GPU TIME PER VIEW (prof.h, 2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance
        // comparisons"): timestamps at the start of the mod's Present-side work, before the real Present and right after it (the
        // frame closed, earlier frames read back without waiting, the next opened; the 10 s "gpu time" lines).
        prof::OnPresentStart(swapChain);
        OnPresent(swapChain);
    }
    if (!(flags & DXGI_PRESENT_TEST))
        prof::OnPresentModDone(swapChain);
    g_presentCallStart = perf::Now();
    const HRESULT hr = g_present(swapChain, sync, flags);
    g_presentCallEnd = perf::Now();
    if (!(flags & DXGI_PRESENT_TEST))
        prof::OnPresentEnd(swapChain);
    // DLSS / DLAA (2026-12-18; dlss.cpp, settings::kDlss): right after the real Present returned, before the game goes on --
    // NGX's set-up and shut-down (on this, the immediate context's thread), the 10 s log and the note, and DLSS proper's
    // render-scale writes (heap data only): the game's dynamic-resolution update (GRB.exe+622900) runs on this thread after
    // the swap chain's Present returns, so what is written here decides the next frame's factor. Not for a test present (no
    // frame). Cheap when the setting is off (nothing initialised: a shut-down once, after it was on).
    if (!(flags & DXGI_PRESENT_TEST))
    {
        perf::Scope work(perf::kPresentWork); // (FRAME TIMING: counted with the mod's present-side work)
        dlss::OnPresent(swapChain);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* swapChain, UINT sync, UINT flags)
{
    const long long tEnter = perf::Now();
    const HRESULT hr = HookedPresentBody(swapChain, sync, flags);
    if (!(flags & DXGI_PRESENT_TEST))
        FrameTiming(tEnter);
    return hr;
}

// ---- A swap chain buffer at SteamVR's per-eye size, not the window's (windowed only; 2026-12-23, before: kRenderScale) ----
// Only a request for the window's own size (or 0 = "the window's size") is enlarged, so a buffer that is already
// enlarged is never enlarged again. Windows scales the larger buffer down into the window for the desktop.
using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
CreateSwapChainFn g_createSwapChain = nullptr;
CreateSwapChainForHwndFn g_createSwapChainForHwnd = nullptr;
ResizeBuffersFn g_resizeBuffers = nullptr;

// RESOLUTION FROM STEAMVR'S REQUEST (2026-12-23; user: "We need the render scale to account for the current monitor resolution, as
// not everyone has 4k monitors" ... "make resolution based on the requested SteamVR resolution" ... "It would be easiest to
// understand if we leave render scale at 1 and simply use steamvr's resolution slider to dictate per eye size"; settings.h).
// The buffer's ABSOLUTE size is chosen once, at the first request for the window's size (the swap chain's creation, game thread),
// and latched for the session -- every later call (ResizeBuffers, the engine's window-size call) gets the same size; a restart
// applies a new SteamVR slider value (live resizes broke the engine's sizes, 2026-11-25):
//  - SteamVR's recommended per-eye size E (vr_runtime.cpp; VR is wanted early for it, and this waits up to 6 s): two views
//    2 x Ew by Eh, frame-sequential Ew by Eh. Even pixel counts; a side over D3D11's 16384 scales both down (the aspect kept).
//  - not known in time (SteamVR not running, slow to connect): the old way -- the window x Render scale (frame-sequential:
//    width x scale / 2, height x scale), the same 16384 limit. Here the latched thing is the per-axis scale (as before), so a
//    second window -- or a window-size change -- gets its own window x scale.
// Then settings::gBufScaleX / Y = the buffer's size over the window's client size, per axis (the consumers' view of it).
std::mutex g_sizeMutex;
bool g_sizeLatched = false;                  // (under g_sizeMutex)
bool g_sizeFallback = false;                 // (written once under g_sizeMutex, before g_sizeLatched's readers use it)
float g_fallbackSX = 1.0f, g_fallbackSY = 1.0f; // (fallback: the latched per-axis scale)
std::atomic<UINT> g_latchW{0}, g_latchH{0};  // the buffer's size for the window below
std::atomic<UINT> g_scaleWinW{0}, g_scaleWinH{0}; // the window client size gBufScaleX / Y are against
double g_vrW = 0.0, g_vrH = 0.0;              // (SteamVR's: the wanted buffer size, written once like g_sizeFallback)
// (VULKAN HOST, verify round 2026-12-30: written under g_sizeMutex by VulkanBufferSizeWithdrawn -- the window's own size from then on)
std::atomic<bool> g_sizeWithdrawn{false};

// w x h made a valid back buffer: a side over D3D11's 16384 scales both down (the aspect kept; logged once), even pixel counts;
// nothing usable -> the window's own size.
void FitBuffer(double w, double h, UINT cw, UINT ch, UINT* bw, UINT* bh)
{
    if (w > 16384.0 || h > 16384.0)
    {
        const double k = 16384.0 / (w > h ? w : h);
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            BPVR_LOG("resolution: %.0fx%.0f is over D3D11's 16384 px per side: x%.3f on both axes", w, h, k);
        }
        w *= k;
        h *= k;
    }
    *bw = static_cast<UINT>(w + 0.5) & ~1u;
    *bh = static_cast<UINT>(h + 0.5) & ~1u;
    if (*bw > 16384)
        *bw = 16384;
    if (*bh > 16384)
        *bh = 16384;
    if (*bw < 2 || *bh < 2)
    {
        *bw = cw;
        *bh = ch;
    }
}

// The size's source, chosen on the first call (under g_sizeMutex). cw x ch = the window's client size now.
void LatchBufferSize(UINT cw, UINT ch)
{
    std::lock_guard<std::mutex> lock(g_sizeMutex);
    if (g_sizeLatched)
        return;
    // (VULKAN HOST, re-review 2026-12-30: a withdrawal that came first -- another thread, between VulkanBufferSize's check and here -- stays
    // in force: no latch, no note, no sized eye size for the worker's 2 s check. Never set in GRB.exe.)
    if (g_sizeWithdrawn.load())
        return;
    g_sizeLatched = true;
    const bool fseq = settings::FrameSeqWanted();
    uint32_t ew = 0, eh = 0;
    vr::WantForResolution();
    const unsigned long long t0 = GetTickCount64();
    while (!vr::RecommendedEyeSize(&ew, &eh) && GetTickCount64() - t0 < 6000)
        Sleep(50);
    const unsigned long long waited = GetTickCount64() - t0;
    if (ew && eh)
    {
        g_vrW = fseq ? ew : 2u * ew;
        g_vrH = eh;
        UINT bw = 0, bh = 0;
        FitBuffer(g_vrW, g_vrH, cw, ch, &bw, &bh);
        const UINT pw = fseq ? bw : bw / 2; // per eye
        BPVR_LOG("resolution: SteamVR recommends %ux%u per eye (after %llu ms); x1 -> back buffer %ux%u (per eye %ux%u, %s) on a %ux%u window",
                 ew, eh, waited, bw, bh, pw, bh, fseq ? "frame-sequential: one eye a buffer" : "two views side by side", cw, ch);
        snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote), "%ux%u per eye (SteamVR's resolution; restart after changing it)",
                 pw, bh);
        vr::SetSizedEyeSize(ew, eh); // (after the note: the worker's own note follows it)
        return;
    }
    g_sizeFallback = true;
    const float s = settings::kRenderScale > 0.1f ? settings::kRenderScale : 1.0f;
    g_fallbackSX = fseq ? s * 0.5f : s;
    g_fallbackSY = s;
    UINT bw = 0, bh = 0;
    FitBuffer(cw * static_cast<double>(g_fallbackSX), ch * static_cast<double>(g_fallbackSY), cw, ch, &bw, &bh);
    const UINT pw = fseq ? bw : bw / 2;
    BPVR_LOG("resolution: SteamVR's size not known at swap-chain creation (waited %llu ms): window x RenderScale used -- %ux%u window "
             "x%.2f%s -> back buffer %ux%u (per eye %ux%u). Start SteamVR before the game for its size.",
             waited, cw, ch, s, fseq ? " (frame-sequential: width x scale / 2)" : "", bw, bh, pw, bh);
    snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote),
             "%ux%u per eye: FALLBACK (SteamVR not ready at launch) -- start SteamVR first", pw, bh);
    vr::SetSizedEyeSize(0, 0); // (after the note, as above)
}

// The swap chain's size for a request for the window's size: the latched size, and gBufScaleX / Y against this window.
bool ScaleToWindow(HWND hwnd, UINT* w, UINT* h, const char* what)
{
    RECT client{};
    if (!GetClientRect(hwnd, &client) || client.right <= 0 || client.bottom <= 0)
        return false;
    const UINT cw = static_cast<UINT>(client.right), ch = static_cast<UINT>(client.bottom);
    const bool windowSize = (*w == 0 && *h == 0) || (*w == cw && *h == ch);
    if (!windowSize)
    {
        BPVR_LOG("%s %ux%u: not the window's size (%ux%u), left as is", what, *w, *h, cw, ch);
        return false;
    }
    LatchBufferSize(cw, ch);
    UINT sw = 0, sh = 0;
    if (g_sizeFallback)
        FitBuffer(cw * static_cast<double>(g_fallbackSX), ch * static_cast<double>(g_fallbackSY), cw, ch, &sw, &sh);
    else
        FitBuffer(g_vrW, g_vrH, cw, ch, &sw, &sh);
    if (sw < 2 || sh < 2)
        return false;
    g_latchW.store(sw);
    g_latchH.store(sh);
    // (the window-size call below reads these: scales first, then the window they are against)
    settings::gBufScaleX = static_cast<float>(sw) / static_cast<float>(cw);
    settings::gBufScaleY = static_cast<float>(sh) / static_cast<float>(ch);
    g_scaleWinW.store(cw);
    g_scaleWinH.store(ch);
    BPVR_LOG("%s: %ux%u window -> %ux%u buffer (x%.3f wide, x%.3f tall)", what, cw, ch, sw, sh, settings::gBufScaleX, settings::gBufScaleY);
    if (sw == cw && sh == ch && *w == cw && *h == ch)
        return false; // (already the window's size: the request as it is)
    *w = sw;
    *h = sh;
    return true;
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                                IDXGISwapChain** out)
{
    nvg::WatchDevice(device); // NIGHT VISION: the game's shaders as they're made
    if (desc && desc->Windowed && desc->OutputWindow)
    {
        DXGI_SWAP_CHAIN_DESC copy = *desc;
        if (ScaleToWindow(copy.OutputWindow, &copy.BufferDesc.Width, &copy.BufferDesc.Height, "CreateSwapChain"))
            return g_createSwapChain(factory, device, &copy, out);
    }
    return g_createSwapChain(factory, device, desc, out);
}

HRESULT STDMETHODCALLTYPE HookedCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
                                                       const DXGI_SWAP_CHAIN_DESC1* desc,
                                                       const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                                                       IDXGIOutput* output, IDXGISwapChain1** out)
{
    nvg::WatchDevice(device); // NIGHT VISION
    if (desc && (!fullscreen || fullscreen->Windowed))
    {
        DXGI_SWAP_CHAIN_DESC1 copy = *desc;
        if (ScaleToWindow(hwnd, &copy.Width, &copy.Height, "CreateSwapChainForHwnd"))
        {
            copy.Scaling = DXGI_SCALING_STRETCH;
            return g_createSwapChainForHwnd(factory, device, hwnd, &copy, fullscreen, output, out);
        }
    }
    return g_createSwapChainForHwnd(factory, device, hwnd, desc, fullscreen, output, out);
}

HRESULT STDMETHODCALLTYPE HookedResizeBuffers(IDXGISwapChain* swapChain, UINT count, UINT w, UINT h, DXGI_FORMAT format,
                                              UINT flags)
{
    BOOL fullscreen = FALSE;
    swapChain->GetFullscreenState(&fullscreen, nullptr);
    DXGI_SWAP_CHAIN_DESC d{};
    if (!fullscreen && SUCCEEDED(swapChain->GetDesc(&d)))
        ScaleToWindow(d.OutputWindow, &w, &h, "ResizeBuffers");
    return g_resizeBuffers(swapChain, count, w, h, format, flags);
}

// THE ENGINE'S WINDOW SIZE (2026-11-24, third test: buffer 5712x2928, but the engine reset its main output to the
// 3808x1952 window every frame and drew into the buffer's top-left). Its per-frame output check (GRB.exe+2BAD80)
// reads the window rectangle through GRB.exe+76C5F0, an imported call (slot GRB.exe+4526E58) returning to
// GRB.exe+76C611. That one call -- and no other caller -- is told the scaled size, so the engine sizes its output,
// views and UI to the buffer.
using GetRectFn = BOOL(WINAPI*)(HWND, LPRECT);
GetRectFn g_getWindowRectFn = nullptr;
constexpr uintptr_t kWindowRectImport = 0x4526E58;
constexpr uintptr_t kWindowRectReturn = 0x76C611;

BOOL WINAPI HookedEngineWindowRect(HWND hwnd, LPRECT rect)
{
    BOOL ok = g_getWindowRectFn(hwnd, rect);
    // (SCOPE RENDER IN THE VULKAN HOST, vkscope.h, 2026-12-30: our hidden window's output gets its real size -- scaled, the engine's
    // per-frame check vk+2DD970 would differ from the output every frame and recreate its swapchain)
    if (vkscope::IsScopeWindow(hwnd))
        return ok;
    // (RESOLUTION FROM STEAMVR'S REQUEST, 2026-12-23: only once the size is latched -- before the swap chain is made the engine is
    // told the window's own size, and its per-frame check follows the buffer from the next frame. The window the scales are against
    // gets the latched size exactly (no float round trip); another size, scaled per axis as before.)
    // (VULKAN HOST, feature/vulkan 2026-12-30; render_size.md 1.2 / 1.6 / 3.2 step 1: in GRB_vulkan.exe the call is vk+2DD9BB, inline in
    // the per-frame window-size check vk+2DD970, returning to vk+2DD9C1 (the table's twin of GRB.exe+76C611). There it sizes nothing:
    // the engine takes its output and swapchain size from the surface caps, and this rect only decides whether it re-reads them -- an
    // exact compare with its output's size; any difference flushes the render contexts, re-reads the caps and recreates the swapchain.
    // So the condition there is the caps answer in force (vkhost::SizeLatched: vkhost.cpp's caps detour reports VulkanBufferSize's
    // size, below) instead of DXGI's windowed state, and both answers are the same latched size: never a difference. Before the caps
    // answer is in force the engine is told the real rect, as before the swap chain in GRB.exe.)
    const bool sizeInForce = settings::VulkanHost() ? vkhost::SizeLatched() : g_swapChainWindowed.load();
    if (ok && rect && settings::BufResized() && sizeInForce && reinterpret_cast<uintptr_t>(_ReturnAddress()) == game::HostAddr(kWindowRectReturn))
    {
        const LONG w = rect->right - rect->left, h = rect->bottom - rect->top;
        if (w > 0 && h > 0)
        {
            const bool same = static_cast<UINT>(w) == g_scaleWinW.load() && static_cast<UINT>(h) == g_scaleWinH.load();
            rect->right = rect->left + static_cast<LONG>(same ? g_latchW.load() : static_cast<UINT>(w * settings::gBufScaleX + 0.5f) & ~1u);
            rect->bottom = rect->top + static_cast<LONG>(same ? g_latchH.load() : static_cast<UINT>(h * settings::gBufScaleY + 0.5f) & ~1u);
        }
    }
    return ok;
}

// (verify round, 2026-12-30, integration_review.md D2: true = the hook was created and queued in `batch` -- enabled only by the
// caller's batch.Apply, whose answer the Vulkan host keeps as g_engineRectOn. GRB.exe: g_batch with the swap chain's hooks, as before.)
bool InstallEngineWindowRectHook(HookBatch& batch)
{
    // (VULKAN HOST, 2026-12-30: the import slot vk+4544E60 and the return address vk+2DD9C1 there -- HostAddr / HostRva; the logs name
    // the running exe's RVAs, GRB.exe's as before)
    void* target = nullptr;
    __try
    {
        target = *reinterpret_cast<void* const*>(game::HostAddr(kWindowRectImport));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        target = nullptr;
    }
    HMODULE user32 = GetModuleHandleA("user32.dll");
    const char* name = target == reinterpret_cast<void*>(GetProcAddress(user32, "GetClientRect"))   ? "GetClientRect"
                       : target == reinterpret_cast<void*>(GetProcAddress(user32, "GetWindowRect")) ? "GetWindowRect"
                                                                                                    : nullptr;
    if (!name)
    {
        BPVR_LOG("engine window-size import (%s+%IX) is %p: not GetClientRect / GetWindowRect, not hooked", settings::VulkanHost() ? "GRB_vulkan.exe" : "GRB.exe",
                 game::HostRva(kWindowRectImport), target);
        return false;
    }
    // (HOOK BATCHES: queued, enabled with the swap chain's hooks.)
    char label[112];
    snprintf(label, sizeof(label), "engine window size: %s (scaled only for the call returning to %s+%IX)", name,
             settings::VulkanHost() ? "GRB_vulkan.exe" : "GRB.exe", game::HostRva(kWindowRectReturn));
    return batch.Add(target, reinterpret_cast<void*>(&HookedEngineWindowRect), reinterpret_cast<void**>(&g_getWindowRectFn), label);
}

// ---- VULKAN HOST: the eye-sized surface only with the engine's window-size filter in force (verify round, 2026-12-30) ----
// (integration_review.md D2: the caps detour's eye-sized extent and this filter's answer must be the same size -- vk+2DD970 compares
// them exactly, and one without the other is a flush, a caps re-read and a swapchain recreation EVERY frame (render_size.md 1.6). Shown
// in the review's stand-in vk_capsnoslot: "engine window-size import ... not hooked", then the caps still answered 1280x1440 while
// GetClientRect from vk+2DD9C1 got 1280x720. The Vulkan InstallAll used to ignore whether the filter went in.) So the filter's state is
// kept (g_engineRectOn = queued && its own pass applied), VulkanBufferSize refuses the eye size without it, and the filter goes in on
// the GAME's thread at its first vkCreateInstance (dllmain.cpp StartVulkanHost -> InstallEngineWindowFilterEarly: MinHook initialised by
// vkhost::InstallEarly in DllMain, the game's import slots filled -- it is calling vkCreateInstance through them), before its device and
// window exist; the init thread's InstallAll no longer installs it in this host. One retry, at the game's first caps call (the first
// eye-size decision), only if the slot didn't hold GetClientRect / GetWindowRect at the first attempt: the first vkCreateInstance may
// be another module's (vkhost.cpp runs the init at ANY caller's), before the protector has filled the game's slots.
std::atomic<bool> g_engineRectOn{false};
std::mutex g_engineRectMutex;     // the attempts (the game's thread at its first vkCreateInstance, the caps thread's retry)
HookBatch g_engineRectBatch;      // (under g_engineRectMutex -- never g_batch, the init thread's)
bool g_engineRectQueued = false;  // (under g_engineRectMutex) an attempt created the hook: a retry would only meet ALREADY_CREATED
bool g_engineRectRetried = false; // (under g_engineRectMutex) the caps call's one retry was made

void TryEngineWindowFilterLocked(const char* when)
{
    const bool queued = InstallEngineWindowRectHook(g_engineRectBatch);
    g_engineRectQueued = g_engineRectQueued || queued;
    const bool on = queued && g_engineRectBatch.Apply("engine window size (Vulkan: the eye-sized surface)");
    g_engineRectOn.store(on);
    BPVR_LOG("engine window-size filter (Vulkan host, %s): %s", when,
             on       ? "in force -- the eye-sized surface may be reported"
             : queued ? "NOT in force (the hook could not be enabled, above): the game keeps the window's size"
                      : "NOT in force (not hooked, above): no eye-sized surface while it isn't");
}

// (HOOK BATCHES: queued; enabled by the caller's g_batch.Apply.)
bool HookAt(void* target, void* detour, void** original, const char* name)
{
    if (!target)
        return false;
    return g_batch.Add(target, detour, original, name);
}

bool InstallPresent()
{
    // A throwaway device + swap chain on a hidden window, only to find Present's address in dxgi.dll.
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "bpvr_dummy";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA(wc.lpszClassName, "", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 64;
    sd.BufferDesc.Height = 64;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                               &sd, &sc, &dev, nullptr, &ctx);
    void* present = nullptr;
    void* resizeBuffers = nullptr;
    void* createSwapChain = nullptr;
    void* createSwapChainForHwnd = nullptr;
    if (SUCCEEDED(hr) && sc)
    {
        present = (*reinterpret_cast<void***>(sc))[8];
        resizeBuffers = (*reinterpret_cast<void***>(sc))[13];
        // The factory's swap chain creation: IDXGIFactory slot 10, IDXGIFactory2 slot 15.
        IDXGIDevice* dxgiDevice = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory* factory = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&factory))))
        {
            createSwapChain = (*reinterpret_cast<void***>(factory))[10];
            IDXGIFactory2* factory2 = nullptr;
            if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory2))))
            {
                createSwapChainForHwnd = (*reinterpret_cast<void***>(factory2))[15];
                factory2->Release();
            }
        }
        if (factory)
            factory->Release();
        if (adapter)
            adapter->Release();
        if (dxgiDevice)
            dxgiDevice->Release();
    }
    // HOOK BATCHES (above) -- the order (2026-12-15, review SL-10: the swap-chain hooks used to land last, ~5 s after the
    // game's first DXGI call, so a swap chain made in that window would have missed the render scale for the session):
    //  1. the swap chain's creation / resize and the engine's window size (render scale), in one pass;
    //  2. the night vision's shader creation hooks (before the game makes its engine shaders);
    //  3. the other d3d11 hooks (readback, render size, HUD per eye, sun tiles, culling trace) -- they enable their own;
    //  4. Present last, in a pass of its own: as before, nothing presents through us before every installer has run.
    // (RESOLUTION FROM STEAMVR'S REQUEST, 2026-12-23: always -- the size is only known when the swap chain is made, and SteamVR's
    // eye size is rarely the window's. Before: only with a render scale over 1 loaded.)
    {
        HookAt(resizeBuffers, reinterpret_cast<void*>(&HookedResizeBuffers), reinterpret_cast<void**>(&g_resizeBuffers), "ResizeBuffers");
        HookAt(createSwapChain, reinterpret_cast<void*>(&HookedCreateSwapChain), reinterpret_cast<void**>(&g_createSwapChain),
               "CreateSwapChain");
        HookAt(createSwapChainForHwnd, reinterpret_cast<void*>(&HookedCreateSwapChainForHwnd),
               reinterpret_cast<void**>(&g_createSwapChainForHwnd), "CreateSwapChainForHwnd");
        InstallEngineWindowRectHook(g_batch);
        g_batch.Apply("swap chain size (render scale)");
    }
    if (dev)
        nvg::WatchDevice(dev); // NIGHT VISION: CreatePixelShader hooked now, before the game makes its device and engine shaders
                               // (2026-12-11: at the swap chain was too late -- the lighting shaders were already made)
    if (ctx && dev)
    {
        readback::Install(ctx);        // Map's code is d3d11's, shared with the game's device (the AER pop-in fix)
        rendersize::Install(dev, ctx); // OMSetRenderTargets: the scene's real render size, logged when it changes
        hudeye::Install(dev, ctx);     // HUD PER EYE: viewport / scissor / draw calls (the HUD moved per eye in stereo)
        suntiles::Install(dev, ctx);   // Unmap / UpdateSubresource: the sun tile classification constants (mode 2 fix)
        culltrace::Install(dev, ctx);  // CULLING TRACE: CS bindings, Dispatch, buffer copies (only work while a trace runs)
    }
    if (ctx)
        ctx->Release();
    if (sc)
        sc->Release();
    if (dev)
        dev->Release();
    DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, wc.hInstance);
    if (!present)
    {
        BPVR_ERROR("dummy swap chain FAILED (hr=0x%08lX): no Present hook", hr);
        return false;
    }
    bool presentOk = g_batch.Add(present, reinterpret_cast<void*>(&HookedPresent), reinterpret_cast<void**>(&g_present), "Present");
    presentOk = g_batch.Apply("Present") && presentOk;
    return presentOk;
}

} // namespace

void InstallAll()
{
    // (VULKAN HOST: vkhost::InstallEarly initialised MinHook in DllMain -- ALREADY_INITIALIZED is the expected answer there)
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED)
    {
        BPVR_LOG("MH_Initialize: %s", MH_StatusToString(s));
        return;
    }
    InstallXInput();
    if (settings::VulkanHost())
    {
        // VULKAN HOST (feature/vulkan 2026-12-30; module_gating.md 2.1 / 2.2, render_size.md 3.2 step 1): never InstallPresent there --
        // no throwaway D3D11 device and swap chain (they would load d3d11.dll at once, and with it the game folder's dxgi.dll as its
        // import), no DXGI swap-chain / Present hook, no d3d11 installer (night vision, read-backs, render size, HUD per eye, sun tiles,
        // culling trace): every per-draw module stays unreachable. vkhost.cpp's vulkan-1.dll detours (installed in DllMain) drive the
        // frame. The engine's window-size filter (the import slot vk+4544E60 checked as GetClientRect, the answer only for the call
        // returning to vk+2DD9C1) is NOT installed here any more (verify round, 2026-12-30, integration_review.md D2): it went in on the
        // game's thread at its first vkCreateInstance (InstallEngineWindowFilterEarly, before this thread was started), so it is in
        // force before the device and the window exist. (MinHook's queued pass leaves vkhost's enabled hooks alone: their queued state
        // is their enabled state.)
        // (verify round, D6: the line says what that attempt achieved -- it used to name the filter even right after "not hooked")
        const bool filterOn = g_engineRectOn.load();
        BPVR_LOG("hooks (Vulkan host): XInput%s; no DXGI / Direct3D 11 hooks -- the frames come from vkhost.cpp's vulkan-1.dll detours (the "
                 "game's Vulkan device %s)",
                 filterOn ? " and the engine's window-size filter (in force since the game's first vkCreateInstance)"
                          : "; the engine's window-size filter is NOT in force yet (above; one more try at the game's first caps call -- "
                            "without it the game keeps the window's size)",
                 vkhost::Active() ? "already known" : "not made yet");
    }
    else
        InstallPresent();
    vr::Start();
}

unsigned short LastPadButtons() { return g_lastButtons.load(std::memory_order_relaxed); }

// ---- VULKAN HOST (feature/vulkan, 2026-12-30; hooks.h; module_gating.md 4.2, render_size.md 3.2) -- called by vkhost.cpp ----

// The vkQueuePresentKHR detour, the game's present thread (inside the game's graphics-queue lock, vk+620B5E8), the game's own window
// swapchain, before the real present: what HookedPresentBody / OnPresent do per frame in GRB.exe minus every Direct3D 11 / DXGI part
// (the size-change log, NoteBackBuffer, the mod's present-side scope, the gate in stereo::OnPresent, the XInput log, the stamp).
// Dropped with the Direct3D 11 layer (module_gating.md 1.1): FrameLatency (IDXGIDevice1 -- no Vulkan twin), hudeye / prof / readback's
// Map-hook parts (the GPU readback waits, the terrain readback hold and its trace) / suntiles / census / culling trace / NVG cut / VRS /
// glass / thermal own / night vision / colour log, SMAA / sharpening / scope view / binoculars' Draw, both-eyes frames (Stereo runs as
// AER there), the TV clear, DLSS. (TERRAIN TILE COUNTERS IN VULKAN, 2026-12-30: readback::OnPresent and readback::TerrainFrame DO run
// here -- the terrain tile counters and the refresh button's step; GRB_vulkan.exe's VT reads can't fail, readback.cpp.) The hand-off
// itself is vkhost.cpp's (vr::PublishEyesVk with *stamp) when this returns true.
bool VulkanFrameBegin(uint32_t width, uint32_t height, vr::FrameStamp* stamp, long long* tEnter)
{
    const long long t = perf::Now();
    if (tEnter)
        *tEnter = t;
    {
        // (as HookedPresentBody's buffer line; the window = the client size the buffer's scales are against: VulkanBufferSize)
        static uint32_t lastW = 0, lastH = 0;
        static int lines = 0;
        if ((width != lastW || height != lastH) && lines < 50)
        {
            ++lines;
            lastW = width;
            lastH = height;
            // (verify round, 2026-12-30: and the withdrawn answer, VulkanBufferSizeWithdrawn -- vkhost.cpp's latch may still read true)
            // (re-review 2026-12-30: the window's size is only known here with a latched buffer -- without one, no window size is printed,
            // rather than 0x0 or a guess)
            const UINT ww = g_scaleWinW.load(), wh = g_scaleWinH.load();
            const char* const why = g_sizeWithdrawn.load()  ? "the eye-sized buffer withdrawn: the window's own"
                                    : vkhost::SizeLatched() ? "the latched buffer, reported as the surface's extent: scaled into the window"
                                                            : "no buffer size latched: the window's own";
            if (ww && wh)
                BPVR_LOG("Present (Vulkan): swapchain %ux%u, window %ux%u (%s)", width, height, ww, wh, why);
            else
                BPVR_LOG("Present (Vulkan): swapchain %ux%u (%s)", width, height, why);
        }
    }
    stereo::NoteBackBuffer(width, height);
    perf::Scope work(perf::kPresentWork); // (FRAME TIMING: vkhost.cpp counts its hand-off in the same bucket)
    // TERRAIN TILE COUNTERS IN VULKAN (2026-12-30; readback.cpp, research_terrain.md design D): first, as OnPresent does in GRB.exe --
    // the refresh button and its watch (the row stays hidden in this host until the user OKs its byte write into GRB_vulkan.exe's
    // .edata); the 60 s AER-wait line never fires here (no Map hook). Inside the game's queue lock: a flag exchange and a tick count a
    // frame (the byte is read only while a refresh is pending).
    readback::OnPresent();
    game::SetInPresent(true); // (SLOT GAME ACTIONS, game.cpp: a FrameUpdate the fallback drives from here queues no game action)
    stereo::OnPresent();
    game::SetInPresent(false);
    LogXInputUse();
    vr::FrameStamp local;
    vr::FrameStamp& s = stamp ? *stamp : local;
    s = vr::FrameStamp{}; // flat unless stereo is running
    g_frameStereo = false;
    if (!vr::IsConnected())
        return false;
    stereo::StampForPresent(&s);
    stereo::CheckAerPresent(); // AER PRESENT CHECK (2026-12-30): which update the presented frame was set up for (log only)
    g_frameStereo = s.stereo; // (FRAME TIMING: only while stereo runs)
    // TERRAIN TILE COUNTERS IN VULKAN (2026-12-30; readback.cpp; user, 2026-12-15: "terrain still is needing to be loaded via menu
    // in/out"): sampled each frame (7 guarded reads of the game's globals), a "terrain tiles (Vulkan; ...)" line every 5 s while
    // stereo runs, with "Log frame timing" -- as GRB.exe's OnPresent, after the stamp, VR connected. No hold / trace in this host.
    readback::TerrainFrame(s.stereo);
    return !s.skip; // (FRAME LAYOUT: a frame that isn't shown -- the headset keeps the last one)
}

// Right after the real vkQueuePresentKHR (same thread): its timing into the frame timing's "the real Present blocked", then the 5 s
// line, as HookedPresent does after the real Present.
void VulkanFrameEnd(long long tEnter, long long presentStart, long long presentEnd)
{
    g_presentCallStart = presentStart;
    g_presentCallEnd = presentEnd;
    FrameTiming(tEnter);
}

// The surface-caps detour at the engine's three caps calls (vk+2B5337 window-output ctor, vk+2DDAC0 per-frame check, vk+2D67FA
// swapchain re-check): ScaleToWindow without the HWND -- "the window" is the surface's real currentExtent, which on Win32 always equals
// the client size (render_size.md 2.2: current = min = max). The first call latches the session's size (LatchBufferSize: SteamVR's
// per-eye size, waiting up to 6 s; else window x RenderScale), on the engine's render-init thread as the DXGI swap chain's creation
// did; every call then answers that size (FitBuffer's limits: D3D11's 16384, even counts -- the hand-off slots are D3D11 textures)
// and sets gBufScaleX / Y and the window the engine's window-size filter compares with, so that filter answers exactly this size
// for this window (an exact float compare in vk+2DD970: one pixel off and the engine recreates its swapchain every frame).
// (verify round, 2026-12-30) Refused -- false, the window's own size, nothing latched or stored -- for exclusive fullscreen (D4), without
// the window-size filter in force (D2), and for the rest of the session once vkhost.cpp withdrew an answer (D3, VulkanBufferSizeWithdrawn).
namespace {
// (D2) The one retry at the game's first caps call: only if no attempt created the hook (the slot held neither GetClientRect nor
// GetWindowRect then); one that created it but couldn't enable it isn't retried.
void RetryEngineWindowFilter()
{
    std::lock_guard<std::mutex> lock(g_engineRectMutex);
    if (g_engineRectOn.load() || g_engineRectQueued || g_engineRectRetried)
        return;
    g_engineRectRetried = true;
    TryEngineWindowFilterLocked("retried at the game's first caps call");
}
} // namespace

bool VulkanBufferSize(uint32_t realW, uint32_t realH, uint32_t* w, uint32_t* h)
{
    if (!w || !h || !realW || !realH)
        return false; // (0 x 0: minimised -- the engine's own handling, the caps as they are)
    // (verify round, 2026-12-30, integration_review.md D4) EXCLUSIVE FULLSCREEN keeps the window's size, as in DX11 (ScaleToWindow runs
    // for windowed swap chains only; the filter needs g_swapChainWindowed): GRB.ini [Display Settings] WindowMode as the game reads it
    // at launch (settings::gGameWindowMode, PatchGameIni; 2 = exclusive fullscreen -- vk+77B8E0's WS_POPUP + TOPMOST, the game's own
    // default). An eye-sized extent there would reach an exclusive-fullscreen swapchain with our STRETCH scaling in front of the game's
    // VkSurfaceFullScreenExclusiveInfoEXT: untested (render_size.md: the mod needs borderless or windowed, as in DX11), and a refused
    // one is D3's OUT_OF_DATE loop. (A switch in the game's menu during the session is vkhost.cpp's to catch.)
    if (settings::gGameWindowMode == 2)
    {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
        {
            BPVR_ERROR("Vulkan host: GRB.ini WindowMode=2 (exclusive fullscreen) at launch: the game renders at the window's %ux%u, as in DX11 "
                       "-- use borderless or windowed for the eye-sized buffer (the game's display settings, or the dashboard's game "
                       "graphics baseline), then restart",
                       realW, realH);
            snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote),
                     "the window's size: exclusive fullscreen -- use borderless or windowed for SteamVR's eye size");
        }
        return false;
    }
    // (verify round, D2) Never without the engine's window-size filter in force: the caps would report the eye size while
    // GetClientRect from vk+2DD9C1 reports the window's, and the engine would recreate its swapchain every frame. The caps then stay
    // real and the game renders at the window's size -- the same fallback as "present scaling isn't usable" (vkhost.cpp).
    if (!g_engineRectOn.load())
        RetryEngineWindowFilter();
    if (!g_engineRectOn.load())
    {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
        {
            BPVR_ERROR("Vulkan host: the engine's window-size filter isn't in force (the 'engine window-size filter' lines before): the game "
                       "renders at the window's %ux%u, not SteamVR's eye size -- an eye-sized surface without the filter would make the "
                       "engine recreate its swapchain every frame",
                       realW, realH);
            snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote),
                     "the window's size: the engine's window-size filter isn't in force (see bpvr.log)");
        }
        return false;
    }
    if (g_sizeWithdrawn.load())
        return false; // (verify round, D3: withdrawn for the session -- logged once by VulkanBufferSizeWithdrawn)
    const UINT cw = realW, ch = realH;
    LatchBufferSize(cw, ch);
    std::lock_guard<std::mutex> lock(g_sizeMutex); // (the latch's values, and one bookkeeping at a time)
    if (g_sizeWithdrawn.load())
        return false; // (withdrawn meanwhile, another thread: nothing stored)
    UINT sw = 0, sh = 0;
    if (g_sizeFallback)
        FitBuffer(cw * static_cast<double>(g_fallbackSX), ch * static_cast<double>(g_fallbackSY), cw, ch, &sw, &sh);
    else
        FitBuffer(g_vrW, g_vrH, cw, ch, &sw, &sh);
    if (sw < 2 || sh < 2)
        return false;
    g_latchW.store(sw);
    g_latchH.store(sh);
    // (the window-size filter reads these: scales first, then the window they are against -- as ScaleToWindow)
    settings::gBufScaleX = static_cast<float>(sw) / static_cast<float>(cw);
    settings::gBufScaleY = static_cast<float>(sh) / static_cast<float>(ch);
    g_scaleWinW.store(cw);
    g_scaleWinH.store(ch);
    static UINT loggedCw = 0, loggedCh = 0, loggedSw = 0, loggedSh = 0;
    static int lines = 0;
    if ((cw != loggedCw || ch != loggedCh || sw != loggedSw || sh != loggedSh) && lines < 20)
    {
        ++lines;
        loggedCw = cw;
        loggedCh = ch;
        loggedSw = sw;
        loggedSh = sh;
        BPVR_LOG("Vulkan surface: %ux%u window -> %ux%u buffer (x%.3f wide, x%.3f tall)%s", cw, ch, sw, sh, settings::gBufScaleX, settings::gBufScaleY,
                 sw == cw && sh == ch ? ": the window's own size" : ": the surface's current / min / max extent, the swapchain scaled into the window");
    }
    *w = sw;
    *h = sh;
    return true;
}

// (verify round, 2026-12-30, integration_review.md D3 / vkhost_review.md 1 + 3: vkhost.cpp refused an answer VulkanBufferSize had given --
// outside the surface's scaled extent, the scaled swapchain refused, a storm of OUT_OF_DATE. Before, the stores stayed: BufResized()
// true for a window-sized buffer (stereo.cpp sized the flat view for a scaling that wasn't there) and the filter kept answering the
// eye size.) gBufScaleX / Y back to 1 -- the filter tests BufResized() first, so it passes the real rect for every window -- and no
// window the scales are against; then every later VulkanBufferSize answers false: the engine settles at the window's own size for the
// session (a restart tries again). The latch itself (g_latchW / H, SteamVR's eye size) stays, unused. Idempotent; logged once.
void VulkanBufferSizeWithdrawn()
{
    {
        std::lock_guard<std::mutex> lock(g_sizeMutex);
        g_sizeWithdrawn.store(true);
        settings::gBufScaleX = 1.0f;
        settings::gBufScaleY = 1.0f;
        g_scaleWinW.store(0);
        g_scaleWinH.store(0);
    }
    vr::ClearSizedEyeSize(); // (re-review 2026-12-30: the worker's 2 s resolution check stops -- it would overwrite the note below)
    // (an event line: vkhost.cpp's RevokeEyeSize writes the ERROR line with the reason, right after this call)
    static std::atomic<bool> logged{false};
    if (logged.exchange(true))
        return;
    BPVR_LOG("Vulkan surface: the eye-sized buffer withdrawn -- buffer scales x1 / x1, the engine's window-size filter passes the real size: the "
             "window's own size for the rest of the session (vkhost.cpp's error line says why; restart the game to retry)");
    snprintf(settings::gResolutionNote, sizeof(settings::gResolutionNote),
             "the window's size: the eye-sized buffer was withdrawn this session (see bpvr.log)");
}

// (verify round, 2026-12-30, D2) The Vulkan host's filter state (g_engineRectOn: queued && its own pass applied). GRB.exe: not tracked
// (false) -- its filter goes in with the swap chain's hooks (InstallPresent) and nothing there asks.
bool EngineWindowFilterOn() { return g_engineRectOn.load(); }

// (verify round, 2026-12-30, D2) dllmain.cpp StartVulkanHost, the game's thread at its first vkCreateInstance (before the real one), before
// the init thread starts: the filter in a pass of its own (g_engineRectBatch), in force before the device and the window exist. Once.
void InstallEngineWindowFilterEarly(bool fromInstance)
{
    if (!settings::VulkanHost())
        return; // (GRB.exe: with the swap chain's hooks, as before)
    // (vkhost::InstallEarly initialised MinHook in DllMain -- ALREADY_INITIALIZED is the expected answer)
    const MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED)
    {
        BPVR_ERROR("engine window-size filter (Vulkan host): MH_Initialize %s -- not installed", MH_StatusToString(s));
        return;
    }
    std::lock_guard<std::mutex> lock(g_engineRectMutex);
    if (g_engineRectOn.load() || g_engineRectQueued)
        return;
    TryEngineWindowFilterLocked(fromInstance ? "at the game's first vkCreateInstance, on its thread"
                                             : "at the game's first DirectInput8Create (late start), on its thread");
}

void CountCreateTexture2D(const void* descv)
{
    const auto* desc = static_cast<const D3D11_TEXTURE2D_DESC*>(descv);
    g_tex2dCalls.fetch_add(1, std::memory_order_relaxed);
    if (desc && (desc->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)))
    {
        g_tex2dTargets.fetch_add(1, std::memory_order_relaxed);
        g_tex2dTargetPixels.fetch_add(static_cast<long long>(desc->Width) * desc->Height * (desc->ArraySize ? desc->ArraySize : 1),
                                      std::memory_order_relaxed);
        // (PER-VIEW FEATURE BANKS, featurebank.h, 2026-12-30: the target's creation stack while its setting is on and the scope output
        // live -- who still rebuilds per view; usage = the bind flags. Otherwise one relaxed load.)
        featurebank::NoteCreation(desc->Width, desc->Height, desc->ArraySize, static_cast<uint32_t>(desc->Format), desc->BindFlags);
    }
}

} // namespace bpvr::hooks
