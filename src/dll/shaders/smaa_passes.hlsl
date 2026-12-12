// SMAA 1x (2026-12-10, user: "I guess it's worth trying SMAA"; smaa.cpp): the reference SMAA (third_party/smaa,
// MIT, Jorge Jimenez et al.) in its three passes, on one eye's half of a copy of the back buffer at a time:
//   1 luma edge detection          colour -> edges (RG8, cleared to 0 first)
//   2 blending weight calculation  edges + area + search textures -> weights (RGBA8, cleared first)
//   3 neighbourhood blending       colour + weights -> the back buffer
// Each pass is one triangle over the viewport (the half); texcoords are mapped to that half of the whole texture
// (HalfRange.xy = its u range), and SMAA_RT_METRICS is the whole texture's.
// Compiled offline (build_smaa.cmd -> smaa_*.h): vs_5_0 / ps_5_0.

cbuffer SmaaConstants : register(b0)
{
    float4 RtMetrics; // 1 / width, 1 / height, width, height
    float4 HalfRange; // x = u at the half's left edge, y = at its right edge
};

#define SMAA_RT_METRICS RtMetrics
#define SMAA_PRESET_HIGH
#define SMAA_CUSTOM_SL 1
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
#define SMAATexture2DMS2(tex) Texture2DMS<float4, 2> tex
#define SMAALoad(tex, pos, sample) tex.Load(pos, sample)
#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)

#include "../third_party/smaa/SMAA.hlsl"

Texture2D colorTex : register(t0);
Texture2D edgesTex : register(t1);
Texture2D areaTex : register(t2);
Texture2D searchTex : register(t3);
Texture2D blendTex : register(t4);

// The triangle over the viewport; texcoord in the half's part of the whole texture.
void Corner(uint id, out float4 pos, out float2 texcoord)
{
    float2 uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    texcoord = float2(lerp(HalfRange.x, HalfRange.y, uv.x), uv.y);
}

struct EdgeOut
{
    float4 pos : SV_Position;
    float2 texcoord : TEXCOORD0;
    float4 offset[3] : TEXCOORD1;
};

EdgeOut EdgeVS(uint id : SV_VertexID)
{
    EdgeOut o;
    Corner(id, o.pos, o.texcoord);
    SMAAEdgeDetectionVS(o.texcoord, o.offset);
    return o;
}

float4 EdgePS(EdgeOut i) : SV_Target
{
    return float4(SMAALumaEdgeDetectionPS(i.texcoord, i.offset, colorTex), 0.0, 0.0);
}

struct WeightOut
{
    float4 pos : SV_Position;
    float2 texcoord : TEXCOORD0;
    float2 pixcoord : TEXCOORD1;
    float4 offset[3] : TEXCOORD2;
};

WeightOut WeightVS(uint id : SV_VertexID)
{
    WeightOut o;
    Corner(id, o.pos, o.texcoord);
    SMAABlendingWeightCalculationVS(o.texcoord, o.pixcoord, o.offset);
    return o;
}

float4 WeightPS(WeightOut i) : SV_Target
{
    return SMAABlendingWeightCalculationPS(i.texcoord, i.pixcoord, i.offset, edgesTex, areaTex, searchTex, float4(0.0, 0.0, 0.0, 0.0));
}

struct BlendOut
{
    float4 pos : SV_Position;
    float2 texcoord : TEXCOORD0;
    float4 offset : TEXCOORD1;
};

BlendOut BlendVS(uint id : SV_VertexID)
{
    BlendOut o;
    Corner(id, o.pos, o.texcoord);
    SMAANeighborhoodBlendingVS(o.texcoord, o.offset);
    return o;
}

float4 BlendPS(BlendOut i) : SV_Target
{
    return SMAANeighborhoodBlendingPS(i.texcoord, i.offset, colorTex, blendTex);
}
