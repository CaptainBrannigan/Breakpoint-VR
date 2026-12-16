#pragma once
// The SteamVR connection. openvr_api.dll is loaded dynamically (never linked: protected games object to unusual
// imports in a dxgi.dll). One worker thread owns every OpenVR call: it connects while VR is wanted (and vrserver.exe is
// running), runs WaitGetPoses + SteamVR Input + Submit in a loop on its own D3D11 device, and shuts down when VR is no
// longer wanted, so menus go back to the desktop / SteamVR's own view.
//
// Frames reach it through shared keyed-mutex textures (three hand-off slots): Present copies the back buffer into a
// free slot and never waits; the worker submits the newest finished one, both eyes from the one texture with bounds.

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace bpvr::vr {

void Start();                  // once, from the DLL's init thread
void SetWanted(bool wanted);   // any thread
bool IsConnected();

// Newest head pose from WaitGetPoses, SteamVR tracking space (column-major 3x4).
struct HeadSample
{
    bool valid = false;
    float m[3][4] = {};
    uint64_t sequence = 0;
};
bool LatestHead(HeadSample* out);
// Both controllers (left, right) from the same sample, device pose, SteamVR tracking space. True if either is valid.
bool LatestHands(HeadSample out[2]);
// HANDS AT THE SOLVE (2026-12-16): the head and both controllers of the newest sample, under one lock (never mixed).
bool LatestHeadAndHands(HeadSample* head, HeadSample hands[2]);
// CONTROLLER TIP: the render model's "tip" in the controller's own frame (OpenVR axes: x right, y up, z back; m).
bool ControllerTip(int side, float out[3]);
// CONTROLLER BASE: the render model's "base" (its bottom end), same frame. False when the model has none.
bool ControllerBase(int side, float out[3]);

// Each eye's projection tangents (left/right/top/bottom, top < 0) and eye-to-head transform.
struct EyeInfo
{
    float tanLeft = -1, tanRight = 1, tanTop = -1, tanBottom = 1;
    float eyeToHead[3][4] = {};
};
bool GetEyes(EyeInfo out[2]);

// SCOPE VIEW (game.cpp ScopeForStamp -> scopeview.cpp, 2026-12-09): the optic's window and zero for one frame, in the
// game world (the rig's Z-up axes). type 0 = none, 1 = holographic (a dot on the zero, no magnification), 2 = magnified
// (the eye's own picture around the zero, magnified, with a crosshair). The window = a disc: centre lens, radius
// lensRadius (m) in the plane of lensRight / lensUp. zero = the point the reticle sits on (the shot line at the zero
// range, the windage / elevation applied).
struct ScopeStamp
{
    int type = 0;
    float mag = 1.0f;
    double lens[3] = {};
    float lensRight[3] = {}, lensUp[3] = {};
    float lensRadius = 0.0f;
    // SCOPE TUBE (magnified, 2026-12-09, user: "can we use parallax so the window doesn't appear to always be facing the
    // camera"): the objective lens, tube m ahead of the window along lensFwd (0 = none), same radius: the picture shows
    // only where both discs overlap as the eye sees them -- off the scope's axis its front ring cuts in (the scope shadow).
    float lensFwd[3] = {};
    float tube = 0.0f;
    double zero[3] = {};
    float dotMoa = 2.0f;
    // GAME RETICLE: the game's reticle view for this optic + mode (0 = none: the dot / crosshair), its width in degrees, gain
    uintptr_t reticleView = 0;
    float reticleDeg = 0.0f, reticleGain = 1.0f;
};

// What one frame is. stereo: the back buffer holds both eyes side by side, each rendered with its exact frustum;
// otherwise a flat frame (menus, loading), shown on a screen in the headset. valid: head = the pose it was rendered
// with (submitted with the frame so SteamVR reprojects from it).
struct FrameStamp
{
    bool valid = false;
    bool stereo = false;
    float head[3][4] = {};
    // Per axis, a centred frustum's tangent half-extent (the worker crops each eye's exact tangents out of it), or 0
    // when that axis already is the eye's exact frustum (submitted whole).
    float tanHalfH = 0.0f, tanHalfV = 0.0f;
    // The right eye's viewport height as a fraction of the texture (kSeparateTaaHistory: 2 rows shorter).
    float rightHeight = 1.0f;
    // Alternating eye (stereo.cpp ALTERNATING EYE): the one eye this frame rendered (0 left, 1 right; -1 both) and the
    // pair it belongs to (both eyes of a pair share one head pose).
    int eye = -1;
    uint64_t pairId = 0;
    // Which half of the back buffer holds that eye (-1: its own half; 0: the left half, where the main view renders).
    int sourceHalf = -1;
    // SCOPE VIEW (scopeview.cpp, 2026-12-09): each eye's camera as its view got it this frame -- world position, rows
    // right / forward / up -- and the frustum its half renders (hl, hr, vb, vt in tangents, up-positive); camValid only
    // for the eye(s) rendered this frame. scope: the optic as the game thread had it for this frame.
    bool camValid[2] = {};
    double camPos[2][3] = {};
    float camAxes[2][9] = {};
    float camTan[2][4] = {};
    ScopeStamp scope;
    // FRAME LAYOUT (stereo.cpp, 2026-12-14): flat, the part of the back buffer the headset's screen shows, from its
    // top-left corner (fractions; 1, 1 = all) -- this frame's own (FLAT AT WINDOW SIZE: the window's region). skip: the
    // frame isn't shown (the headset keeps the last one).
    float screenU = 1.0f, screenV = 1.0f;
    bool skip = false;
};

// Present thread. Copies the back buffer (both eyes side by side) into a hand-off slot with its stamp. Never waits.
void PublishFrame(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer,
                  const FrameStamp& stamp);

// Present thread. Both-eye frames go straight to PublishFrame; an alternating-eye frame's fresh half is collected into
// a pair texture, published once its pair's right eye arrives.
void PublishEyes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer,
                 const FrameStamp& stamp);

// True once per press of the Recenter action.
bool ConsumeRecenter();

} // namespace bpvr::vr
