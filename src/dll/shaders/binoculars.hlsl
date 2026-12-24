// BINOCULARS (2026-12-24; binoview.cpp): one eye's region of the back buffer magnified about where that eye looks straight ahead
// (2026-12-24, user: "Get rid of the eye piece portion" -> "Magnify the whole view": no eyepiece, no dark surround). Drawn with the
// eye's region as the viewport; uv = the region's 0..1.
//   Map: uv -> the copied back buffer's uv, magnified about the centre (uv' = uv * Map.xy + Map.zw).
// Compiled offline (build_binoculars.cmd -> binoculars_ps.h); the vertex shader is scope_view's full-viewport triangle.

cbuffer Bino : register(b0)
{
    float4 Map;
    float4 Unused0;
    float4 Unused1;
    float4 Unused2;
};

Texture2D Source : register(t0);
SamplerState Linear : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

float4 PSMain(VSOut i) : SV_Target
{
    return float4(Source.SampleLevel(Linear, i.uv * Map.xy + Map.zw, 0).rgb, 1.0);
}
