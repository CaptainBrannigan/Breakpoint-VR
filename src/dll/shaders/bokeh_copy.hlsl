// DEPTH OF FIELD IN SCENES (hudeye.cpp BokehDraw, 2026-12-17): drawn in place of the game's last bokeh pass (BokehBlur2),
// with the game's own vertex shader, viewport and target: the sharp scene (the BokehDOFWeight pass's t1) at the same pixel.
// BokehBlur2's alpha is always 1/16 (its disassembly: o0 = (sum / weight) * 0.0625), so the copy writes that too -- the
// same as the blur would for a zero circle of confusion.
Texture2D<float4> g_src : register(t0);

float4 PSMain(float4 p : SV_Position) : SV_Target
{
    return float4(g_src.Load(int3(p.xy, 0)).rgb, 0.0625);
}
