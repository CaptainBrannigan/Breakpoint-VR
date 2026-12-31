#pragma once
// The SteamVR connection. openvr_api.dll is loaded dynamically (never linked: protected games object to unusual
// imports in a dxgi.dll). One worker thread owns every OpenVR call: it connects while VR is wanted (and vrserver.exe is
// running), runs WaitGetPoses + SteamVR Input + Submit in a loop on its own D3D11 device, and shuts down when VR is no
// longer wanted, so menus go back to the desktop / SteamVR's own view.
//
// Frames reach it through shared keyed-mutex textures (three hand-off slots): Present copies the back buffer into a
// free slot and never waits; the worker submits the newest finished one, both eyes from the one texture with bounds.

#include <cstdint>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace bpvr::vkhost {
struct PublishContext; // vkshared.h (VULKAN HOST: the Vulkan types stay out of this header)
struct DeviceInfo;
}

namespace bpvr::vr {

void Start();                  // once, from the DLL's init thread
void SetWanted(bool wanted);   // any thread
bool IsConnected();
// RESOLUTION FROM STEAMVR'S REQUEST (2026-12-23; user: "make resolution based on the requested SteamVR resolution" ... "It would
// be easiest to understand if we leave render scale at 1 and simply use steamvr's resolution slider to dictate per eye size").
// WantForResolution: the swap chain's creation (hooks.cpp) asks for the connection before the first Present, so SteamVR's
// per-eye size can be read in time. RecommendedEyeSize: GetRecommendedRenderTargetSize as last read (its resolution slider
// included), false until connected once. SetSizedEyeSize: the per-eye size the swap chain was latched at (0 x 0 = the
// fallback); the worker compares SteamVR's size with it every 2 s and puts "restart to apply" in settings::gResolutionNote.
void WantForResolution();
bool RecommendedEyeSize(uint32_t* w, uint32_t* h);
void SetSizedEyeSize(uint32_t w, uint32_t h);
// (VULKAN HOST, re-review 2026-12-30) The latched size no longer in use -- the eye-sized buffer withdrawn (hooks.cpp
// VulkanBufferSizeWithdrawn): the 2 s check stops, so it can't replace the withdrawal's note with a "restart to apply" for a size
// this session doesn't use.
void ClearSizedEyeSize();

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
// ONE POSE SAMPLE PER GAME FRAME (2026-12-30; settings::kPoseOneSample): the game's frame callback begins (true: the game thread is this
// one) and ends (false: the next game frame's reads start). The game thread's reads in one frame then get one head + hands sample.
void FramePoseCallback(bool begin);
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
// LENS-HIDDEN CORNER (2026-12-30): SteamVR's hidden-area mesh of both eyes on a kHiddenGrid x kHiddenGrid cell grid over an eye's image
// (row-major from the top-left; 1 = hidden in BOTH eyes). False: no mesh yet / none. With version: copied only when it changed since.
constexpr int kHiddenGrid = 256;
bool HiddenBothCells(std::vector<unsigned char>* cells, int* version);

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
    // SCOPE RENDER (2026-12-24; settings::kScopeRender; user: "would adding a render call at a low resolution keep the performance
    // hit down while giving us enough resolution to magnify long distances?"; stereo.cpp ScopeRenderFrameLocked fills these after
    // ScopeForStamp): this frame's sight camera -- from srPos toward the zero point, the eye's up (no roll against the eye: the
    // world through a scope stays upright, only the reticle turns with the gun) -- whether our scope view (O3) renders it this
    // frame, and its square half-tangent. scoperender.cpp adopts the image captured for a frame with srRendered; scopeview.cpp maps
    // the window onto the image last adopted, reprojected from its camera to this frame's (every 2nd frame, a late capture).
    bool srLive = false;      // the scope render is in force this frame (a magnified optic up, O3 live)
    bool srRendered = false;  // the scope view renders this frame (not skipped)
    unsigned srEpisode = 0;   // the aiming episode (a new one at each start: an image from an older one is never shown)
    unsigned srIndex = 0;     // the rendered frames of this episode so far, this one included when srRendered
    double srPos[3] = {};     // the sight camera's position (world)
    float srAxes[9] = {};     // its right, forward, up (world)
    float srTan = 0.0f;       // its half field (tangent; square)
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
    // FRAME SYNTHESIS (fs.h, 2026-12-19; user: "So motion smoothing doesn't say disabled, it says not supported. So I would first
    // see if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis"). stereo.cpp fills
    // these at the frame callback; PublishEyes merges in the AER pair's left eye; PublishFrame sets fsAuxValid; the worker
    // (fs.cpp) reads them. Times are perf::Now() ticks (QueryPerformanceCounter), on the same clock as the worker's.
    long long fsTime = 0;           // the frame callback that built this stamp; 0 = the no-head stamp (not usable)
    long long fsEyeRotTime[2] = {}; // per eye: the callback whose view ROTATION (B * headset) that eye was rendered with --
                                    // AER: the pair's left frame for both eyes (the right eye reuses the left's rotation)
    long long fsEyePosTime[2] = {}; // per eye: the callback whose eye POSITION that eye was rendered with
    double fsCentre[2][3] = {};     // per eye: camPos[e] less that eye's own offset turned with the view = the eyes' centre
                                    // (world, rig axes, m) -- its change over time is the camera's translation
    uint64_t fsHeadSeq = 0;         // HeadSample::sequence of the head sample in `head` (AER: the pair's left sample)
    uint32_t fsFlags = 0;           // kFsFlag* below (AER: the pair's two frames OR'd)
    float fsTrimTop = 0.0f;         // two-view ROW TRIM: rows above each eye's rendered rectangle / the texture height (k / H)
    float fsTrimCols[2][2] = {{0.0f, 1.0f}, {0.0f, 1.0f}}; // (2026-12-20) two-view COLUMN TRIM: per eye, the columns its view renders
                                                            // as fractions of its half, first .. end (0, 1 = all)
    bool fsAuxValid = false;        // PublishFrame: this slot's aux texture holds both eyes' depth for this image (left at key 1)
    bool fsHaveScopeLeft = false;   // AER: fsScopeLeft is the left frame's optic (PublishEyes)
    ScopeStamp fsScopeLeft;         // AER: the optic as the pair's left frame had it (eye 0); two-view: unused (scope = both)
    // FRAME-SEQUENTIAL (2026-12-19; user: "Build it so the split screen call path is completely disabled and we get two render targets,
    // one for each eye, at the game's native 4k resolution"; stereo.cpp SetupFrameSeqLocked)
    bool fullFrame = false;      // this frame's one eye fills the whole back buffer (no halves)
    bool twoTextures = false;    // a published pair: the slot's texture = the left eye, its second texture = the right eye, each whole
    float eyeHead[2][3][4] = {}; // twoTextures: each eye's render pose (the pair's: today both = the left frame's head)
    // FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; user: "For frame sequential can you easily add both eyes rendered in the
    // same frame? That was my original intention"; settings::kStereoMethod 3): this frame holds BOTH eyes -- the back buffer the left
    // eye whole (fullFrame), our second output's image the right eye whole -- from one pose (eye stays -1: not one eye a frame).
    // hooks.cpp runs the Present-side passes for each eye (BeginBothEyes swaps the right eye in), PublishEyes hands both over.
    bool bothEyes = false;
};

// FRAME SYNTHESIS: FrameStamp::fsFlags bits (stereo.cpp, per frame callback).
constexpr uint32_t kFsFlagScene = 1;             // a scene view (cutscene / conversation camera) or the scene double's eyes
constexpr uint32_t kFsFlagRecenter = 2;          // this callback recentred
constexpr uint32_t kFsFlagVehicle = 4;           // vehicle::CurrentPhase() == Seated
constexpr uint32_t kFsFlagTeleport = 8;          // the player's position chain broke (new entity, gap) or jumped > 25 m/s
constexpr uint32_t kFsFlagVehicleTransition = 16; // vehicle::CurrentPhase() == Boarding or Leaving
constexpr uint32_t kFsFlagThirdPerson = 32;       // the Third Person profile (!settings::FirstPersonFeatures(); 2026-12-19 review: with
                                                  // kFsFlagVehicle, every moving pixel is held -- the player's own character / vehicle
                                                  // moves with the camera at any depth)

// Present thread. Copies the back buffer (both eyes side by side) into a hand-off slot with its stamp. Never waits.
void PublishFrame(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer,
                  const FrameStamp& stamp);

// FRAME-SEQUENTIAL (2026-12-19): Present thread. A finished pair of whole-frame eye images into a hand-off slot as two keyed textures
// (left, right; same size and format), with its stamp (twoTextures set here). Never waits.
void PublishFramePair(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* left, ID3D11Texture2D* right,
                      const FrameStamp& stamp);

// Present thread. Both-eye frames go straight to PublishFrame; an alternating-eye frame's fresh half is collected into
// a pair texture, published once its pair's right eye arrives. (FRAME-SEQUENTIAL: a full-frame eye is copied whole into its own
// texture; a pair goes to PublishFramePair.)
void PublishEyes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer,
                 const FrameStamp& stamp);

// True once per press of the Recenter action.
bool ConsumeRecenter();

// TWO IMAGES (2026-12-19; user: "Get started on the stereo branch, I'll worry about the performance comparisons"; earlier: "a
// generic addition of a second render call stereo, so that we can see if the game will perform better at 4k with 2 render calls
// than 1 call at 8k"; spec twoout/spec.md)
// Game thread (stereo.cpp): our second output's final image (AddRef'd here, the previous released; nullptr = none). Makes the hold
// texture (same desc, DEFAULT, no bind flags) on the image's device.
void SetSecondImage(ID3D11Texture2D* image);
// Any thread: the vtable of an ID3D11Texture2D on the game's device (the back buffer's / a hand-off slot's), 0 until a Present saw one.
uintptr_t Texture2DVtable();
// The immediate context's thread, between command lists (prof.cpp, at the switch from the second output's lists to the main
// output's): the image copied into the hold texture -- this frame's right eye, before anything can redraw it.
void CaptureSecondImage(ID3D11DeviceContext* immediate);
// Present thread (hooks.cpp OnPresent, every Present): a pending one-time image check of our second output's right eye stepped
// (frame-sequential both eyes per frame). (2026-12-20, merged to master: replaces two images' ComposeSecondImage, removed with it.)
void SecondImageCheckStep(ID3D11DeviceContext* context);
// Game thread (stereo.cpp frame update; 2026-12-19 review): non-zero once both-eyes frames can't get a right eye from our second
// output -- 1 none for 30 frames in a row, 2 not the back buffer's size / format -- and cleared. stereo.cpp then falls back to
// frame-sequential one eye a frame for the session (the frames until then aren't shown).
int TakeSecondImageUnusable();
// FRAME-SEQUENTIAL (2026-12-19 review: no fallback when the right-eye textures are missing): game thread (stereo.cpp frame update);
// non-zero once the right-eye hand-off textures failed -- 1 not made on the game's device, 2 not opened on the worker's -- and
// cleared. stereo.cpp then goes flat with an error line (frame-sequential off until the method is changed). (VULKAN HOST, verify round
// 2026-12-30, vr_runtime review F4: 3 = the Vulkan hand-off can't be used -- no slot device on the game's GPU, the slot or right-eye
// imports, the AER eye image, no D3D11 slot format for the swapchain's VkFormat (the game's HDR) -- each named by the error line before.)
int TakeFrameSeqUnusable();
// FRAME-SEQUENTIAL, BOTH EYES PER FRAME (2026-12-20; FrameStamp::bothEyes): Present thread (hooks.cpp OnPresent, after the left
// eye's SMAA / sharpening / optic window): the back buffer -- the left eye, finished -- kept in the left eye's own texture, then our
// second output's image (the hold captured at the switch, else the image itself; the same machinery as two images) copied over the
// whole back buffer, so the same passes run for the right eye and PublishEyes hands both over. True for any other stamp. False = no
// usable right eye this frame (not found yet, another device's, not the back buffer's size / format): the back buffer is left as
// the left eye and the frame isn't shown; after 30 such frames in a row TakeSecondImageUnusable says so (stereo.cpp then sets up
// frame-sequential one eye a frame for the session).
bool BeginBothEyes(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const FrameStamp& stamp);

// ---- VULKAN HOST (GRB_vulkan.exe; feature/vulkan, 2026-12-30; analysis\vulkan\handoff.md design (A)) ----
// The worker side above is unchanged; these are the game side's Vulkan twins. The hand-off slots are made by the same ClaimSlotLocked
// on a mod-owned D3D11 "slot device" on the game's GPU (the DXGI adapter with the Vulkan device's LUID), imported into the game's
// VkDevice (KMT handles, dedicated allocations) and written by copies recorded into the present detour's command buffer.
// vkhost.cpp's vkQueuePresentKHR detour (the game's present thread, inside its graphics-queue lock), when hooks::VulkanFrameBegin hands
// the frame over: PublishEyes' decision tree -- a frame-sequential eye into the AER eye image, a matched pair into one slot's two
// textures (with the window copy-back of the left eye when the swapchain has TRANSFER_DST), a flat or two-view frame into one slot --
// recorded into ctx.cb; ctx.keyed lists the slot memories written (the submit acquires them at key 0 and releases them to key 1). True =
// something was recorded. Never waits, but for the hook's own fences before a remake of the slot imports or the eye image (verify round,
// 2026-12-30: every live swapchain's -- vkhost::WaitAllHookFences). (verify round, e2e defect 1: a pair's two keys are brought to 0 from
// the slot device before it is recorded -- AcquireSync with timeout 0, no wait.) Stereo
// method 3 (both eyes a frame) has no Vulkan twin yet: its frames count as frames without a right eye (BeginBothEyes' 30-frame rule),
// so stereo.cpp falls back to one eye a frame through TakeSecondImageUnusable.
bool PublishEyesVk(vkhost::PublishContext& ctx, const FrameStamp& stamp);
// Right after that submit (submitted = it went in), or instead of it (false): the slot claimed this frame goes Published (its keys
// released to 1 by the submit) or back to Free, and the eye image's new content counts only now -- the end of PublishFrame /
// PublishFramePair. A no-op when nothing was claimed. (verify round, 2026-12-30: after a submit that didn't go in, a slot texture that
// answers neither key from the slot device is held by the Vulkan side -- that slot stays out of the rotation until the next remake.)
void CommitPublishVk(bool submitted);
// The hand-off's Vulkan objects (the slot imports, the AER eye image) freed; the caller has waited for the hook's submits. (Nothing
// calls it today: the game never destroys its device -- entry_interception.md 2.2.)
void ReleaseVulkan(const vkhost::DeviceInfo& dev);

} // namespace bpvr::vr
