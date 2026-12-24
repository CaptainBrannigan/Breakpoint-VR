// BINOCULARS (2026-12-24; binoview.cpp): one eye's region of the back buffer gets the binocular view -- an eyepiece (or two
// overlapping ones, the figure eight) centred where the eye looks straight ahead, holding this eye's own picture magnified about
// that centre, and the rest darkened. Drawn with the eye's region as the viewport; uv = the region's 0..1.
//   Map: uv -> the copied back buffer's uv, magnified about the centre (uv' = uv * Map.xy + Map.zw).
//   Centre.xy = the eyepiece's centre (uv), .z = its radius in uv x, .w = uv y per uv x (round in angle).
//   Params.x = the figure eight's half separation (in radii; 0 = one round eyepiece), .y = outside darkness (0..1).
// Compiled offline (build_binoculars.cmd -> binoculars_ps.h); the vertex shader is scope_view's full-viewport triangle.

cbuffer Bino : register(b0)
{
    float4 Map;
    float4 Centre;
    float4 Params;
    float4 Unused;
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
    float2 q = (i.uv - Centre.xy) / float2(Centre.z, Centre.z * Centre.w);
    float s = Params.x;
    // the distance to the nearer eyepiece's centre, in radii
    float r = min(length(q - float2(s, 0.0)), length(q + float2(s, 0.0)));
    float pixel = max(fwidth(q.x), 1e-4);
    float inside = saturate((1.0 - r) / max(pixel * 1.5, 0.004));
    float3 c = Source.SampleLevel(Linear, i.uv * Map.xy + Map.zw, 0).rgb;
    c *= saturate((1.0 - r * r) * 5.0); // the eyepiece's dark rim
    float a = lerp(Params.y, 1.0, inside);
    clip(a - 0.002);
    // blended (src alpha): src * a = the picture where inside, black elsewhere
    return float4(c * inside / max(a, 1e-3), a);
}
