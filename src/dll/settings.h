#pragma once
// Settings: live values, edited in the SteamVR dashboard tab ("Breakpoint VR") and saved to bpvr_settings.ini next to
// the DLL on every change (the ini only stores what the tab sets -- no ini-only settings). Laid out by column:
//   LEFT   - technical (rendering, timing, gates, diagnostics)
//   CENTRE - body and IK
//   RIGHT  - weapon profiles and settings that change the game while playing
// Plain values read on several threads; a torn read can't happen for these sizes on x64.

namespace bpvr::settings {

// ---- LEFT: technical ----
inline bool kStereo = true;                // engine two-view stereo (off: the game flat on the headset screen)
inline float kRenderScale = 1.5f;          // render buffer vs window (windowed); the dashboard value, used from the next launch
inline float gActiveRenderScale = 1.5f;    // the scale in effect: kRenderScale as loaded at startup (live changes broke the
                                           // engine's sizes: wrong eye offset, slow; 2026-11-25)
inline int kProjectionMode = 0;            // 0 centred + crop; 1 off-centre up/down only (both eyes share it, so the
                                           // right eye stays inside the left eye's occlusion buffer); 2 off-centre both
                                           // axes (live 2026-11-25: right eye's outer edge occlusion-culled)
inline bool kAlternatingEye = false;       // alternating-eye rendering: one eye per frame (the other view skipped, view
                                           // +0x92), pairs sharing one head pose published together (stereo.cpp)
inline bool kGpuOcclusion = true;          // the game's GPU occlusion culling; off: while stereo runs, its culling shaders
                                           // are swapped for their no-occlusion twins (cull.cpp; AER pop-in test)
inline bool kWideGameCamera = false;       // NOT in the dashboard (concluded test): the game camera's FOV kept at least the
                                           // headset's (+15 deg). Live 2026-11-25: applied 125 deg, terrain/AO band unchanged
inline bool kSubmitWithPose = true;        // stamp each frame with the head pose it was rendered for
inline int kRenderPoseLagFrames = 1;       // frames between the game's frame callback and the Present that shows it
inline float kGateOnSeconds = 1.0f;        // player camera active this long before stereo starts
inline float kGateOffSeconds = 1.5f;       // and inactive this long before it stops
inline int kLoadingAfterMs = 250;          // camera / frame stopped this long = loading (flat screen)
inline float kMenuStereoDelay = 1.5f;     // s after a back menu closes before stereo returns (its effects fade out first)
inline bool kFlatOnMenuPage = true;        // flat while any menu page is up (shop, bivouac, NPC dialog; game.h MENU PAGES)
inline float kFrameCallbackFallbackSeconds = 3.0f; // frame callback never ran: drive the views from Present after this
inline bool kSecondViewFirstInit = true;   // give the second view the scene renderer's first-time setup (pause-menu crash)
inline bool kSecondViewPrimary = false;    // mark the second view primary like the main one (desaturation test)
inline int kTaaJitter = 0;                 // TAA's sub-pixel camera jitter: 0 the game's, 1 off in the right eye, 2 off in
                                           // both (the 1-2 px shake; TAA still blends frames without it). View +0x97.
inline bool kTaaPerEyeHistory = true;      // each eye its own TAA history, previous camera and ping-pong in the game's one
                                           // TAA object (taa.cpp); off: the eyes share it as the game does
inline bool kSeparateTaaHistory = false;   // right eye 2 px shorter: the first ghost workaround. Superseded by
                                           // kTaaPerEyeHistory (live 2026-11-25: off works); at stereo start
// Game effects the in-game menu can't switch off (game.h GAME EFFECTS). On = the game's own setting, off = forced off.
inline bool kAntiAliasing = true;          // off: the AA flag, Temporal Injection and the TAA jitter, all off
inline bool kReflections = true;           // screen-space reflections (the menu's lowest quality still has them on)
inline bool kLensFlare = false;            // lens flare (not in the menu)
inline bool kGlobalIllumination = true;    // global illumination (not in the menu; off = 0, logged presets show its scale)
inline bool kVolumetricFog = true;         // volumetric fog (the menu's lowest still has it): off = 0
inline bool kScreenSpaceShadows = true;    // screen-space shadows (live: the right eye got them wrong, dark patches)
inline float kGameSupersampling = 1.5f;    // the game's own supersampling beyond its 50-100% slider, via GRB.ini at launch

// ---- CENTRE: body and IK ----
inline bool kFirstPerson = true;           // eyes at the player's head (game camera until the skeleton is found)
inline int kHeadBone = -1;                 // -1: the auto head point (centroid of the head cluster, logged); else this bone
inline float kEyeForward = 0.05f;          // m from the head point toward where the view faces (horizontal)
inline float kEyeUp = 0.0f;                // m up from the head point
inline bool kPositionalHead = true;        // head movement moves the camera (relative to the recentre point)
inline bool kLeftHanded = false;           // weapon hand: RT on this hand's trigger, LT on the other
inline int kIkRenderTest = 0;              // IK groundwork: 0 off; 1 raise the global pose 0.3 m; 2 raise the local pose's
                                           // root 0.3 m -- does the rendered body (and the gun) follow what the DLL writes?

// ---- RIGHT: weapons and in-game ----
inline bool kThumbrestBumpers = true;      // thumbrest double tap = LB (left) / RB (right)
inline bool kGripDoubleTapBumpers = true;  // grip double tap = LB / RB, only on controllers without a thumbrest
inline bool kBothRestsStart = true;        // both thumbrests held together = Start
inline float kBothRestsSeconds = 0.6f;     // how long
inline float kStickFullDeflection = 0.92f; // VR stick travel that counts as full
// Draw walker (drawwalk.cpp): hides the game's draws by number to find which one renders something.
inline int kDrawWalkMode = 0;              // 0 off, 1 hide unit N, 2 hide N and after, 3 hide before N
inline int kDrawWalkHundreds = 0;          // N = hundreds x 100 + ones
inline int kDrawWalkOnes = 0;
inline int kDrawWalkSlotMode = 0;          // indirect draws by GPU batch slot (args offset / size): 0 off, 1 hide B, 2 B on, 3 before B
inline int kDrawWalkSlotHundreds = 0;      // B = hundreds x 100 + ones
inline int kDrawWalkSlotOnes = 0;
// AER tests (stereo.cpp): each switches off one alternating-eye-only difference, to isolate the AER pop-in.
inline bool kAerTestSameEye = false;       // the left eye on both frames of a pair (no sideways swing of the main view)
inline bool kAerTestSecondView = false;    // the second view keeps rendering the right eye (not skipped)

// ---- The table the dashboard tab draws ----
enum class Column
{
    Technical,
    Body,
    Weapons,
};
enum class Kind
{
    Toggle,
    Int,
    Float,
    Button, // an action, no value
};
struct Entry
{
    const char* key;   // ini key
    const char* group; // heading in its column
    const char* label;
    Column column;
    Kind kind;
    void* value;       // bool* / int* / float*; Button: unused
    float min, max, step;
    int decimals;
    const char* unit;
    const char* note;  // shown dimmed after the value, or nullptr
};
int EntryCount();
const Entry& EntryAt(int i);
float ValueOf(const Entry& e);
// Steps a setting (toggles flip) and saves the ini. Buttons run their action.
void Adjust(int i, int steps);
void Load(); // once at start, before anything reads a setting
// DllMain, before the game reads its own GRB.ini: writes kGameSupersampling (read straight from bpvr_settings.ini) into
// [Quality And Performance] Supersampling -- the menu only goes to 100%. 1.00 leaves a value <= 1 alone (the game's own).
void PatchGameIni();
const char* PatchGameIniNote(); // what PatchGameIni did, for the log (it can't log itself)

// Button actions, consumed by whoever handles them.
bool ConsumeRecenterButton();
bool ConsumeFindSkeletonButton();

} // namespace bpvr::settings
