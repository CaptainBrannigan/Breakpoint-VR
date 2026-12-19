// VR SHARPENING (2026-12-10, sharpen.cpp): AMD FidelityFX CAS's contrast-adaptive sharpen (the 5-tap form), on one eye's
// half of a copy of the back buffer, drawn into that half. Samples are clamped to the half so the eyes don't bleed into
// each other at the seam.
//   Params.xy = one texel (uv), Params.z = the sharpening (0..1), Params.w = the most a pixel may change (0 = no limit);
//   Half.xy = the half's uv min / max in x; Half.z = 1: keep the source alpha (FRAME SYNTHESIS, 2026-12-19), else alpha 1.
// Compiled offline (build_sharpen.cmd -> sharpen_vs.h / sharpen_ps.h).

cbuffer Sharpen : register(b0)
{
    float4 Params;
    float4 Half;
};

Texture2D Source : register(t0);
SamplerState Point : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

// One triangle over the viewport (the half); uv = the half's 0..1.
VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}

float3 Tap(float2 uv)
{
    uv.x = clamp(uv.x, Half.x, Half.y);
    uv.y = saturate(uv.y);
    return Source.SampleLevel(Point, uv, 0).rgb;
}

float4 PSMain(VSOut i) : SV_Target
{
    float2 uv = i.pos.xy * Params.xy; // (this pixel's centre in the whole back buffer)
    float3 c = Tap(uv);
    float3 n = Tap(uv + float2(0.0, -Params.y));
    float3 s = Tap(uv + float2(0.0, Params.y));
    float3 w = Tap(uv + float2(-Params.x, 0.0));
    float3 e = Tap(uv + float2(Params.x, 0.0));
    float3 mn = min(c, min(min(n, s), min(w, e)));
    float3 mx = max(c, max(max(n, s), max(w, e)));
    float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-4)));
    float peak = -1.0 / lerp(8.0, 5.0, saturate(Params.z));
    float3 wt = amp * peak;
    float3 r = (c + (n + s + w + e) * wt) / (1.0 + 4.0 * wt);
    // (2026-12-10, user: sharpening "does add shimmer to grass") Each pixel changes by at most Params.w (0 = no limit):
    // the fine, flickering detail can't be pushed far, broader edges still sharpen.
    if (Params.w > 0.0)
        r = c + clamp(r - c, -Params.w, Params.w);
    // (FRAME SYNTHESIS, 2026-12-19: Half.z = 1 keeps the back buffer's alpha -- the synthesis's HUD mask; else 1 as before)
    float a = Half.z > 0.5 ? Source.SampleLevel(Point, float2(clamp(uv.x, Half.x, Half.y), saturate(uv.y)), 0).a : 1.0;
    return float4(saturate(r), a);
}
