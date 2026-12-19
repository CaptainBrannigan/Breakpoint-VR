// GRB AI Tuner in-game menu: one textured quad (the menu bitmap, or the pointer) drawn over the back buffer at Present.
// Compiled by build.ps1 (fxc, when the Windows SDK has it) into overlay_vs.h / overlay_ps.h; the headers are kept in the
// repository so the mod builds without fxc too.
cbuffer Quad : register(b0)
{
    float4 rect;   // x0, y0, x1, y1 in clip space
    float4 uv;     // u0, v0, u1, v1
    float4 params; // x: opacity, y: 1 = use the texture's alpha (the pointer), z: output encoding, w: HDR paper white (nits)
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);

struct VsOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VsOut VSMain(uint id : SV_VertexID)
{
    // A 4-vertex triangle strip: (0,0) (1,0) (0,1) (1,1).
    const float2 c = float2(id & 1, id >> 1);
    VsOut o;
    o.pos = float4(lerp(rect.x, rect.z, c.x), lerp(rect.y, rect.w, c.y), 0.0, 1.0);
    o.uv = lerp(uv.xy, uv.zw, c);
    return o;
}

float3 SrgbToLinear(float3 c)
{
    c = saturate(c);
    return c <= 0.04045 ? c / 12.92 : pow(max((c + 0.055) / 1.055, 0.0), 2.4);
}

// Rec.709 linear (1 = paper white) -> Rec.2020 PQ (HDR10).
float3 ToPq(float3 lin709, float paperWhite)
{
    const float3x3 m = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
    const float3 y = max(mul(m, lin709) * (paperWhite / 10000.0), 0.0);
    const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float3 p = pow(y, m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

float4 PSMain(VsOut i) : SV_Target
{
    const float4 t = tex.Sample(samp, i.uv);
    const float a = (params.y > 0.5 ? t.a : 1.0) * params.x;
    float3 c = t.rgb;
    if (params.z > 2.5)
        c = ToPq(SrgbToLinear(c), params.w);       // 3: HDR10 (10-bit back buffer on an HDR display)
    else if (params.z > 1.5)
        c = SrgbToLinear(c) * (params.w / 80.0);   // 2: scRGB (16-bit float back buffer)
    else if (params.z > 0.5)
        c = SrgbToLinear(c);                       // 1: an sRGB back buffer encodes it again
    return float4(c, a);
}
