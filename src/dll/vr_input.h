#pragma once
// SteamVR Input -> a virtual XInput pad, as in the MOHW mod: one SteamVR action per pad button, the game decides what
// each does. Default Touch layout: A/B/X/Y 1:1, stick clicks, the D-pad on double presses (X left, Y up, B right,
// A down), Start on a long Y, the weapon hand's trigger RT and the other hand's LT, thumbrest double tap = LB (left) /
// RB (right). Back is an action with no default binding. The manifest and per-controller default bindings are written
// next to the DLL at connect, so everything can be rebound in SteamVR's binding UI.

namespace vr {
class IVRInput;
class IVRSystem;
class IVRRenderModels;
}

namespace bpvr::vrinput {

bool Init(::vr::IVRInput* input, ::vr::IVRSystem* system); // worker thread, after VR_Init
void Update();                                          // worker thread, right after WaitGetPoses
void Shutdown();                                        // worker thread, before VR_Shutdown: the pad goes idle
// (VR HUD report, 2026-12-16) the render models, for the controller models' component lists; worker thread, after Init.
void SetRenderModels(::vr::IVRRenderModels* models);

// VR HUD (vrhud.cpp, 2026-12-16): which controller physically has the pad button the game sees as gameBit (an
// XINPUT_GAMEPAD_* bit): the mirror for a left-handed gun (Update: A<->X, B<->Y, the stick clicks, the bumpers, with
// settings::gWeaponHand == 0 && kMirrorControls) undone, then the hand from the default binding (the bumpers: that hand's
// thumbrest / grip double tap). hand: 0 left, 1 right; label: the physical button's name ("A", "X", "RS", "2xY" for a
// double press, ...; a static string). False for a button on no hand (Start, Back) or an unknown bit. Any thread.
bool PadButtonHand(unsigned short gameBit, int* hand, const char** label);
// (2026-12-16, prompts from the game's own bindings -- hudsrc.cpp PadForAction) LT / RT have no XINPUT_GAMEPAD bit: these two
// pseudo bits stand for them in the VR HUD only (never sent to the game; the pad's 0x0400 / 0x0800 are unused). PadButtonHand
// takes them: LT = the off hand's trigger, RT = the gun hand's (Update's own rule, no mirror swap), labels "LT" / "RT".
constexpr unsigned short kPadBitLT = 0x0400, kPadBitRT = 0x0800;
// VR HUD report ("Write VR HUD report"): any thread asks (lock-free); the next ServiceReport() (the worker -- IVRInput stays on
// its thread) logs every pad action's origins (device, render model component) and each controller model's components.
void RequestOriginsReport();
// Worker thread, AFTER the frame's Submit (review L6 2026-12-16: the report's many IPC calls -- GetActionOrigins, the origins'
// device info and names, the models' components -- then cost no frame): writes the report if one was asked.
void ServiceReport();

// ONE ANALOG TRIGGER (2026-12-24): a trigger counts as pulled past this (XInput's XINPUT_GAMEPAD_TRIGGER_THRESHOLD, as the game).
constexpr unsigned char kTriggerOn = 30;
struct PadState
{
    unsigned short buttons = 0; // XINPUT_GAMEPAD_* bits
    unsigned char leftTrigger = 0, rightTrigger = 0; // the pull, 0..255 (2026-12-24: analog everywhere; was the click's 0 / 255)
    float moveX = 0, moveY = 0, turnX = 0, turnY = 0; // -1..1
    // ANALOG VEHICLE THROTTLE (2026-12-24, settings.h kVehicleAnalogTriggers): the same two triggers' pull, 0..1 (LT / RT as above:
    // the gun hand's trigger is RT). From the TriggerPull actions; a hand whose pull action isn't bound (custom SteamVR bindings
    // made before them) gives its click as 0 / 1 and its *Analog flag false. Only the vehicle's triggers use these (hooks.cpp).
    float leftTriggerPull = 0, rightTriggerPull = 0;
    bool leftTriggerAnalog = false, rightTriggerAnalog = false;
};
// Any thread (the XInput hook). False while there's no SteamVR Input.
bool GetPad(PadState* out);

bool ConsumeRecenter();
// Any thread: the grip held (with its hysteresis), 0 left, 1 right (two-handed grip).
bool GripDown(int hand);
// WEAPON FEEL (2026-12-24, weaponfeel.cpp): any thread -- a vibration on that hand's controller (0 left, 1 right): seconds, Hz,
// amplitude 0..1. legacy: IVRSystem::TriggerHapticPulse (one short pulse, the amplitude as its length) instead of the SteamVR Input
// vibration action (/actions/main/out/HapticLeft / HapticRight, bound to /user/hand/<side>/output/haptic in the default bindings).
// Queued; the worker's next Update sends it (a request not sent yet is replaced by a stronger one). Counts for the log: HapticStats.
void Haptic(int hand, float seconds, float frequency, float amplitude, bool legacy);
void HapticStats(long long* sent, long long* failed, int* lastError);

} // namespace bpvr::vrinput
