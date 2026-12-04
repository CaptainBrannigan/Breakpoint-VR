#pragma once
// SteamVR Input -> a virtual XInput pad, as in the MOHW mod: one SteamVR action per pad button, the game decides what
// each does. Default Touch layout: A/B/X/Y 1:1, stick clicks, the D-pad on double presses (X left, Y up, B right,
// A down), Start on a long Y, the weapon hand's trigger RT and the other hand's LT, thumbrest double tap = LB (left) /
// RB (right). Back is an action with no default binding. The manifest and per-controller default bindings are written
// next to the DLL at connect, so everything can be rebound in SteamVR's binding UI.

namespace vr {
class IVRInput;
class IVRSystem;
}

namespace bpvr::vrinput {

bool Init(::vr::IVRInput* input, ::vr::IVRSystem* system); // worker thread, after VR_Init
void Update();                                          // worker thread, right after WaitGetPoses
void Shutdown();                                        // worker thread, before VR_Shutdown: the pad goes idle

struct PadState
{
    unsigned short buttons = 0; // XINPUT_GAMEPAD_* bits
    unsigned char leftTrigger = 0, rightTrigger = 0;
    float moveX = 0, moveY = 0, turnX = 0, turnY = 0; // -1..1
};
// Any thread (the XInput hook). False while there's no SteamVR Input.
bool GetPad(PadState* out);

bool ConsumeRecenter();
// Any thread: the grip held (with its hysteresis), 0 left, 1 right (two-handed grip).
bool GripDown(int hand);

} // namespace bpvr::vrinput
