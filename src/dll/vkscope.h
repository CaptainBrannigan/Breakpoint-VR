#pragma once
// SCOPE RENDER IN THE VULKAN HOST (feature/vulkan, 2026-12-30; user: "Try the hidden window"). GRB_vulkan.exe never renders an off-screen
// output: its output lister keeps an off-screen output only when vtable slot 8 says so, and the Vulkan class's slot 8 (vk+2D2530) is
// `!slot24()` = "has a window" (FUNCTION_MAP.md, "Off-screen outputs never render in GRB_vulkan.exe"). So there our scope output O3 is a
// WINDOW output -- CreateOutput's second argument is the window handle (vk+2B51DB stores it at +0x9A0; non-zero = the window list) -- on a
// hidden window of ours, N x N. The engine makes a surface and a swapchain for it (the window branch of the output ctor vk+2B5150), renders
// our scope view into the swapchain image and presents it with its other window outputs. At that present (vkhost.cpp) the image is copied
// into a texture shared with the SteamVR worker's D3D11 device (KMT handle, keyed mutex, as the hand-off slots), paired with the scope
// camera of the frame it was rendered in -- the host's render pose lag is 0, so the last frame update's (stereo.cpp NoteFrame). The worker
// (vr_runtime.cpp DrawScopeOnPairVk) takes it at key 1 into a texture of its own, and scopeview.cpp draws it inside the optic's window
// through scoperender::ForStamp, as in GRB.exe.
//
// What else has to know the window (each a filter, else the mod treats it as the game's):
//  - vkhost.cpp's surface-caps detour (the output ctor's caps call names "the game's surface"): the call made inside our CreateOutput
//    (Creating) names the scope surface instead, which is answered with the real caps from then on;
//  - vkhost.cpp's swapchain create (IMMEDIATE / MAILBOX for the hidden window -- a FIFO queue on a window that is never composed could
//    stall the game's acquire -- and TRANSFER_SRC), destroy and present detours;
//  - hooks.cpp's engine window-size filter (the per-frame window check vk+2DD970 would be told a scaled size and recreate the swapchain);
//  - stereo.cpp's "other outputs" test (a second window output steps stereo down).

#include "scoperender.h"
#include "vkshared.h"

#include <windows.h>

struct ID3D11Device;

namespace bpvr::vkscope {

// Game thread (stereo.cpp CreateO3): the hidden window, made once a session at N x N client pixels on a thread of its own (with a message
// loop). Later calls return it whatever N they pass (its size is the session's). nullptr = could not be made (logged).
HWND Window(int sizePx);
int WindowSize();          // its client size (0: none)
bool IsScopeWindow(HWND hwnd);

// Game thread, around our CreateOutput call: the caps call inside it is the scope surface's.
void SetCreating(bool on);
bool Creating();           // this thread
void NoteSurface(VkSurfaceKHR surface);
VkSurfaceKHR Surface();
// (2026-12-30, first live run: the game crashed in its own vkQueueSubmit on the very frame O3 was made -- the window output joined that
// frame's graph without an acquired image, index -1.) vkhost.cpp's acquire detour: an engine acquire on our window's swapchain. stereo.cpp
// keeps O3 out of the graph (its HWND field 0: Vulkan slot 8 lists window outputs only) until one comes after the frame it was made in.
void NoteAcquire(uint32_t index, int result);
long long Acquires(); // count this session
// vkhost.cpp's acquire detour, the GAME's window swapchain: its stack and its distance from the frame update, logged (where the engine
// sets a window output up each frame).
void LogGameAcquire(int result);

// The scope camera of a frame (vr_runtime.h ScopeStamp's sr* fields).
struct Meta
{
    bool rendered = false; // our scope view rendered this frame (not skipped)
    unsigned episode = 0, index = 0;
    double pos[3] = {};
    float axes[9] = {};
    float tan = 0.0f;
    // (2026-12-30, the top band: our view renders the top-left band x band pixels of the game's own frame -- 0 = not this frame)
    int band = 0;
    int bandX = 0, bandY = 0; // its top-left pixel in the frame
};
// Game thread (stereo.cpp ScopeRenderFrameLocked / SkipScopeViewLocked), every frame update: this frame's.
void NoteFrame(const Meta& m);
// Present thread (vkhost.cpp, the scope swapchain's present): the last frame update's.
Meta CurrentFrame();

// Present thread: the shared texture (slot device, keyed mutex) imported into the game's VkDevice at the scope swapchain's format and
// extent; remade when they change. False: none (logged once).
struct ShareVk
{
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};
bool EnsureShareVk(const vkhost::DeviceInfo& dev, VkFormat format, VkExtent2D extent, ShareVk* out);
// Present thread, around the copy's vkQueueSubmit (key 0 -> 1): the meta goes with the image only when the submit went in. The worker's
// read of it after AcquireSync(1) waits for this section, so it never sees the previous image's meta for this image.
void BeginSubmit();
void EndSubmit(bool submitted, const Meta& m);
// Present thread: counts for the 10 s line.
void NotePresent(bool rendered, int outcome); // outcome: 0 copied, 1 not rendered, 2 no share / objects, 3 refused (key held), 4 error
// The corner test square (settings.h kVkScopeCornerTest): game thread, each frame update -- n x n at (x, y) of the frame, 0 = off; the
// present thread (vkhost.cpp HandOver) paints it magenta into the game's frame before the hand-off copies it.
void SetCornerTest(int n, int x, int y);
// SCOPE CAPTURE (2026-12-30; FUNCTION_MAP "Vulkan: the frame's present copy is the LAST view's"): our scope view is first on the main
// output and its finished image is copied out of the game's own command buffer (vkcore.cpp) right before the HUD pass draws into it.
// Game thread, each frame update: NextFrame (a new frame: one capture allowed), SetCaptureSize (our view's side when it renders this
// frame, else 0). Recording threads: CaptureSize, TakeCapture (true once a frame -- that thread records the copy; then Captured(n)).
// Present thread: CapturedSize -- the side captured since the last frame update (0: none).
// THE MAIN VIEW'S PICTURE BACK (2026-12-30): with our view last on the main output, the frame's present copy draws OUR finished image
// over the window. The game thread says while our view is on the output (SetMainFix); vkcore.cpp notes the main view's finished image
// (its HUD pass's colour attachment, the output's size) as its command buffer is submitted (NoteMainFinal); vkhost.cpp HandOver blits it
// over the window image at the present.
// MEMORY RECYCLING (vkcore.cpp, 2026-12-30): the game thread says each frame update whether our scope output is live; Recycle() stays
// true 3 s after it last was (frames already recorded with it, the pool settling back).
void SetRecycleWanted(bool on);
bool Recycle();
void SetMainFix(bool on);
bool MainFix();
void NoteMainFinal(uint64_t image, int layout, uint32_t w, uint32_t h);
bool MainFinal(uint64_t* image, int* layout, uint32_t* w, uint32_t* h);
void NextCaptureFrame();
void SetCaptureSize(int n);
int CaptureSize();
bool TakeCapture();
void NoteCaptured(int n);
int CapturedSize();
bool CornerTest(int* n, int* x, int* y);

// SteamVR worker thread (vr_runtime.cpp DrawScopeOnPairVk), once a pass before drawing: a new image taken at key 1 into the worker's own
// double buffer. Then scoperender::ForStamp's Vulkan answer and its count.
void WorkerPoll(ID3D11Device* device);
bool ForStamp(const vr::FrameStamp& stamp, scoperender::Shown* out);
void NoteDrawn(bool fromScopeImage);
bool Active(); // a scope swapchain image has been shared this session

} // namespace bpvr::vkscope
