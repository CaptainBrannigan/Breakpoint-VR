// DLSS / DLAA (2026-12-18; dlss.cpp; user: "have another task implementing DLSS, turned off by default" / "also try implementing
// DLAA separate, to see which has a better effect"). The mod's two passes around NVIDIA's DLSS evaluate, per eye:
//  - MotionCS: DLSS's super resolution takes no camera, so it needs a motion vector for EVERY render pixel, and hardware depth.
//    The game's TAA (TemporalAA_ColorBoxYCoCg_Clamp_ps; analysis\shaders_all\TemporalAA_ColorBoxYCoCg_Clamp_ps.asm, cited below
//    as "asm N") builds its motion itself: t14 where an object wrote one, else the camera's reprojection through its
//    ReprojectionMatrix at the depth t15 -- LINEAR view depth, which it turns back into device Z with cb_g_Pass clipZToViewZ.
//    This is that maths at each render pixel (the integer low-res texel the TAA works with), without the TAA's 3x3
//    closest-depth dilation (DLSS dilates render-resolution vectors itself; guide s3.6.2): its own texel's depth decides the sky
//    test and the camera path, where the TAA takes the 3x3's closest one.
//  - CopyVS / CopyPS: DLSS's output (a UAV texture of the mod's: NGX writes nothing else) drawn into the TAA's RT0 -- rgb = DLSS,
//    a = t13's alpha at the TAA's centre low-res texel (the tone map's near-moving-object mask; the TAA passes it on as o0.w,
//    asm 760 / 976). Gate.x = 0: the pixel is discarded, RT0 keeps the game's TAA image (a run DLSS wasn't evaluated for).
// Compiled offline (build_dlss.cmd -> dlss_mv_cs.h / dlss_copy_vs.h / dlss_copy_ps.h), so the DLL needs no d3dcompiler.

// ---- MotionCS ----
cbuffer DlssMotion : register(b0)
{
    float4 Taa[12];      // the run's cb_g_TemporalAA_Constants (the TAA's cb5) as the game uploaded it, register by register:
                         // [0] [1] [3] ReprojectionMatrix rows x / y / w, [6] LowResSize .xy / LowResSizeInv .zw,
                         // [10] MaxViewDepthParams, [11].w NoMotionVector (a uint)
    float4 ClipZToViewZ; // cb_g_Pass reverseProjParams.clipZToViewZ @320 (the TAA's cb2[20]) from the same thread's upload
    float4 Stretch;      // (2026-12-20, DLSS IN AER: STRETCH OBJECT MOTION, settings.h) .x the factor for an object's own motion
                         // (0 = off), .y the dead zone in render px
};

Texture2D<float4> Motion : register(t0); // the TAA's t14: 2 x (previous - current) UV, +y down; 0 where no object wrote one
Texture2D<float4> Depth : register(t1);  // the TAA's t15: linear view depth
RWTexture2D<float2> MvOut : register(u0);   // R16G16_FLOAT: render pixels, current -> previous (DLSS's current + MV = previous)
RWTexture2D<float> DepthOut : register(u1); // R32_FLOAT: device Z

// The camera's motion at texel t (UV units, +y down) with device depth z -- asm 560-573 (the sky's asm 508-521 is the same).
float2 CameraMotion(uint2 t, float z)
{
    float4 cur;
    cur.xy = float2(t) * Taa[6].zw;                                  // asm 560-561: itof, x LowResSizeInv (the texel's corner)
    cur.xy = cur.xy * float2(2.0, -2.0) + float2(-1.0, 1.0);        // asm 562: to NDC
    cur.z = z;                                                       // asm 563-566
    cur.w = 1.0;                                                     // asm 567
    float2 prev = float2(dot(cur, Taa[0]), dot(cur, Taa[1]));        // asm 568-569
    prev /= dot(cur, Taa[3]);                                        // asm 570-571
    return (prev - cur.xy) * float2(0.5, -0.5);                      // asm 572-573
}

[numthreads(8, 8, 1)]
void MotionCS(uint3 id : SV_DispatchThreadID)
{
    const uint2 size = uint2(Taa[6].xy); // LowResSize: the rendered top-left rectangle of the full-size textures
    if (id.x >= size.x || id.y >= size.y)
        return;
    const int3 p = int3(id.xy, 0);
    const float d = Depth.Load(p).x;
    // asm 563-566 (and 511-514): device Z = (cz.y - cz.x d) / (cz.z d - cz.w)
    const float z = (ClipZToViewZ.y - ClipZToViewZ.x * d) / (ClipZToViewZ.z * d - ClipZToViewZ.w);
    const float2 camera = CameraMotion(id.xy, z);
    float2 motion;
    if (d >= Taa[10].x / Taa[10].z) // asm 505-506: the sky (beyond MaxViewDepthParams.x / .z) takes the camera's motion only
        motion = camera;
    else
    {
        const float2 m = Motion.Load(p).xy;           // asm 556
        motion = dot(m, m) != 0.0 ? m * 0.5 : camera; // asm 557-559, 574: the object's motion where one was written
        // AER: the object's own part spans one game frame, the eye's history two -- stretch it (not the 1e-5 'no motion' value).
        if (Stretch.x > 0.0 && max(abs(m.x), abs(m.y)) > 1.2e-5)
        {
            const float2 own = motion - camera;
            if (length(own * Taa[6].xy) > Stretch.y)
                motion = camera + own * Stretch.x;
        }
        if (asuint(Taa[11].w) != 0)                   // asm 630: NoMotionVector -- the TAA itself then reprojects nothing
            motion = float2(0.0, 0.0);
    }
    MvOut[id.xy] = motion * Taa[6].xy; // UV -> render pixels (DLSS's MVLowRes, scale 1)
    DepthOut[id.xy] = saturate(z);
}

// ---- CopyVS / CopyPS ----
cbuffer DlssCopy : register(b0)
{
    float4 Sizes; // .xy the run's FullResSizeInv (cb5 @88), .zw its LowResSize (@96)
    uint4 Gate;   // .x 1: DLSS's output for this run is in Output; 0: leave RT0 as the TAA wrote it
};

Texture2D<float4> Output : register(t0); // DLSS's output, full res
Texture2D<float4> Color : register(t1);  // the TAA's t13 (the tone map's image, low-res texels)

// One triangle over the viewport (the TAA's: {0, 0, full res}).
float4 CopyVS(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 CopyPS(float4 p : SV_Position) : SV_Target
{
    if (Gate.x == 0)
        discard;
    int2 lo = int2(p.xy * Sizes.xy * Sizes.zw);     // asm 441-443: SV_Position x FullResSizeInv x LowResSize, ftoi
    lo = clamp(lo, int2(0, 0), int2(Sizes.zw) - 1); // asm 740-741, 757-758: clamped to 0 .. LowResSize - 1
    return float4(Output.Load(int3(p.xy, 0)).rgb, Color.Load(int3(lo, 0)).a); // asm 760 / 976: the centre texel's alpha
}
