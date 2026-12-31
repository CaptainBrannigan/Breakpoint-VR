#pragma once
// NIGHT VISION (nvg.cpp, 2026-12-10). The game's night vision is a variant of its HDR lighting pass: the pixel shader
// HDRLighting_NV (thermal: HDRLighting_THERMAL), whose bytecode the game takes from shadercontainer_engine_win64_f.dll's
// exports sg_HDRLighting_NV_ps / g_HDRLighting_NV_ps_size (registered by GRB.exe+79CE70, table slot 0x1CC; THERMAL
// 0x1CE). The device's CreatePixelShader is watched from the first swap chain on: the shader made from that bytecode is
// kept, and its use (hudeye.cpp's PSSetShader hook) says night vision is on this frame.
// (NVG TUBES, a darkening outside a round tube per eye, removed 2026-12-10 -- user: "Get rid of the darkening".)

#include "vr_runtime.h"

#include <cstddef>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11PixelShader;
struct ID3D11ComputeShader;
struct IUnknown;

namespace bpvr::nvg {

void WatchDevice(IUnknown* device);        // from the swap chain's creation: hooks CreatePixelShader (once)
// PREVIOUS-CAMERA SHADER SCAN (2026-12-18; diagnostic D of the AER same-eye motion vectors build): WatchDevice also hooks
// CreateVertexShader (device slot 12, read only); every vertex / pixel / compute shader made is read once for cb_g_Pass's
// previous-camera rows (dxbc::ReadsCbRows), Frame() logs the counts every 30 s while they change.
void OnPixelShader(ID3D11PixelShader* ps); // every PSSetShader (any thread)
ID3D11PixelShader* ThermalModeShader(ID3D11PixelShader* ps); // THERMAL MODES: the white / black hot copy to bind instead (null = none)
// TAA HISTORY IN MOTION (2026-12-18; settings::kTaaMotionHistory): the patched copy of a TAA pixel shader (its 0.025 motion
// weight halved / quartered) to bind instead, null = bind the game's (setting 0, not a TAA shader, or no copy made).
ID3D11PixelShader* TaaHistoryShader(ID3D11PixelShader* ps);
// (GLASS NEAR THE EYE, 2026-12-24) The DXBC container's checksum of data[0..n) written to out (bytes 4..19 of a container: the
// caller passes data + 4 to rewrite it in place). Any thread.
void ContainerChecksum(const unsigned char* data, size_t n, unsigned char out[16]);
// SSBC AO: EYE'S FRUSTUM (2026-12-18, the row trim; settings::kSsbcFix). The game's SSBC_ComputeAO_cs rebuilds view positions
// for a centred frustum; a patched copy of its bytecode carries the off-centre term. PrepareSsbc: the game thread (stereo.cpp's
// frame update), every frame, with the frusta {hl, hr, vb, vt} (tangents, up-positive) the views render this frame -- makes the
// missing copies (through the original CreateComputeShader on the game's device; cheap once they exist). SsbcShader: every
// CSSetShader (culltrace.cpp), any thread -- the copy to bind in place of the game's SSBC object for the frustum rendering
// now (stereo::ViewFrustum), null = bind the game's (setting off, not SSBC, a centred frustum, no copy).
void PrepareSsbc(const float frusta[][4], int count);
// (2026-12-20, COLUMN TRIM) view: -1 at the bind; 0 / 1 at the Dispatch (culltrace.cpp names it from the bound cb_g_Pass). At the
// bind, *perView (optional) set = two views whose frusta differ: bind the game's object, decide at the Dispatch.
ID3D11ComputeShader* SsbcShader(ID3D11ComputeShader* gameShader, int view = -1, bool* perView = nullptr);
// The game's SSBC_ComputeAO_cs object (any of them).
bool IsSsbc(ID3D11ComputeShader* cs);
bool NightVisionOn();                     // the NV shader ran in the last 0.25 s
bool ThermalOn();
// LIGHTING PASS (2026-12-11): the HDR lighting variant a pixel shader is (-1 = none), and a draw with it (hudeye.cpp's draw
// hooks): logged per frame and once per variant per 10 s with its state.
int LightingVariant(ID3D11PixelShader* ps);
unsigned long long ShaderId(void* ps);          // SHADER IDS: a pixel shader's bytecode checksum (first 8 bytes), 0 = not seen made
void OnLightingDraw(ID3D11DeviceContext* c, int variant, unsigned count, char kind);
// CONVERSATION BLUR SHADERS: true = skip this draw (one of the depth range blur's pixel shaders, the setting off).
bool SkipBlurDraw(ID3D11DeviceContext* c, ID3D11PixelShader* ps, unsigned count, char kind);
// SHADER NAMES (2026-12-17): the shader container's export name of an engine pixel shader ("TextureMulColor_ps"; several names
// with one id: the first + " (+N)"), "" when it isn't one or the names aren't read. Any thread.
const char* ShaderIdName(unsigned long long id);
const char* ShaderName(void* ps);
bool ShaderNamesReady();
// DEPTH OF FIELD IN SCENES (2026-12-17; hudeye.cpp BokehDraw): the game's bokeh DoF pass a pixel shader is -- 1 BokehDOFWeight,
// 2 BokehBlur1AB(_HQ), 3 BokehBlur2(_HQ); 0 none.
int BokehStage(void* ps);
bool IsLensVariant(int variant);              // NV ONLY THROUGH THE LENSES: an NV / thermal lighting variant
ID3D11PixelShader* NormalFor(int variant);    // the normal variant to draw around the lenses (the last the game used)
// NIGHT VISION IN THE VULKAN HOST (2026-12-30; vknvg.h): the same choice as a variant index (-1 out of range) -- the family's last normal
// variant, the vignette-off plain twin only in GRB.exe (Vignette is a Direct3D 11-only row in the Vulkan host).
int NormalVariant(int variant);
// vknvg.cpp's vkCmdBindPipeline call-out, any thread: a lighting pipeline of this variant bound -- the NV / thermal ticks (NightVisionOn /
// ThermalOn), the family's last normal variant, the per-frame counts. No gradelog (it reads a D3D11 context).
void NoteLightingVariantVk(int variant);
// The variant of a Vulkan container shader name ("HDRLighting_NV_ps"), -1 when it isn't one; a variant's name (no "_ps"), null out of range.
int LightingVariantByName(const char* shaderName);
const char* LightingVariantName(int variant);
// The Vulkan host's present (vknvg::Frame): Frame()'s night-vision lines without its Direct3D 11 parts.
void FrameVk();
void OnComputeShader(void* cs);               // THERMAL HEAT SHADERS: every CSSetShader
bool IsFillVariant(int variant);              // THERMAL COLOUR FILL: a normal scene lighting variant
ID3D11PixelShader* ThermalFor(int variant);   // its thermal counterpart
// VIGNETTE (2026-12-17; settings::kVignette off): the plain twin to bind in place of a vignette tone map variant
// (HDRLighting_VIG -> HDRLighting, ..._VIG_LUT -> ..._LUT), null = bind the game's (on, not a vignette variant, or no twin made).
ID3D11PixelShader* NoVignetteShader(ID3D11PixelShader* ps);
// GAME SHARPENING SHADERS (gradelog.cpp): which of the game's sharpening compute shaders cs is (-1 none), and its name.
int SharpenShader(void* cs);
const char* SharpenName(int index);
void OnDpad(unsigned short button);        // the pad's d-pad pressed (the game's NVG toggle): logged with the result
void Frame();                              // at Present: the d-pad log
// BUTTON TRACE: the traced button the game sees (held back 0.5 s per press).
unsigned short TracedButton(); // the XInput bit being traced (dashboard Diagnostics "Trace a button"), 0 = none
bool TracedButtonOut(bool real); // what the game sees of it (held back 0.5 s per press)
int TraceStage();                 // 0 idle, 1 held back (the game hasn't seen it), 2 let through
unsigned long long TraceStageMs(); // since the stage began
unsigned TracePresses();          // presses traced so far

} // namespace bpvr::nvg
