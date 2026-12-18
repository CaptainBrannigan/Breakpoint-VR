#pragma once
// NIGHT VISION (nvg.cpp, 2026-12-10). The game's night vision is a variant of its HDR lighting pass: the pixel shader
// HDRLighting_NV (thermal: HDRLighting_THERMAL), whose bytecode the game takes from shadercontainer_engine_win64_f.dll's
// exports sg_HDRLighting_NV_ps / g_HDRLighting_NV_ps_size (registered by GRB.exe+79CE70, table slot 0x1CC; THERMAL
// 0x1CE). The device's CreatePixelShader is watched from the first swap chain on: the shader made from that bytecode is
// kept, and its use (hudeye.cpp's PSSetShader hook) says night vision is on this frame.
// (NVG TUBES, a darkening outside a round tube per eye, removed 2026-12-10 -- user: "Get rid of the darkening".)

#include "vr_runtime.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11PixelShader;
struct IUnknown;

namespace bpvr::nvg {

void WatchDevice(IUnknown* device);        // from the swap chain's creation: hooks CreatePixelShader (once)
void OnPixelShader(ID3D11PixelShader* ps); // every PSSetShader (any thread)
ID3D11PixelShader* ThermalModeShader(ID3D11PixelShader* ps); // THERMAL MODES: the white / black hot copy to bind instead (null = none)
bool NightVisionOn();                      // the NV shader ran in the last 0.25 s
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
void OnComputeShader(void* cs);               // THERMAL HEAT SHADERS: every CSSetShader
bool IsFillVariant(int variant);              // THERMAL COLOUR FILL: a normal scene lighting variant
ID3D11PixelShader* ThermalFor(int variant);   // its thermal counterpart
void OnDpad(unsigned short button);        // the pad's d-pad pressed (the game's NVG toggle): logged with the result
void Frame();                              // at Present: the d-pad log
// BUTTON TRACE: the traced button the game sees (held back 0.5 s per press).
unsigned short TracedButton(); // the XInput bit being traced (dashboard Diagnostics "Trace a button"), 0 = none
bool TracedButtonOut(bool real); // what the game sees of it (held back 0.5 s per press)
int TraceStage();                 // 0 idle, 1 held back (the game hasn't seen it), 2 let through
unsigned long long TraceStageMs(); // since the stage began
unsigned TracePresses();          // presses traced so far

} // namespace bpvr::nvg
