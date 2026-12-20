// FRAME SYNTHESIS (fs.cpp, 2026-12-19; user: "So motion smoothing doesn't say disabled, it says not supported. So I would first see
// if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis"). The mod's own frames for
// the headset frames that get no new game image (fs.h). Compiled offline (build_fs.cmd -> fs_*_cs.h), so the DLL needs no
// d3dcompiler. Conventions (fs.cpp, the spec's section 3):
//  - eye e is the half x in [e * halfW, (e + 1) * halfW) of a W x H texture; eye-half uv: u right, v down, 0..1 over the half;
//  - a camera-local direction (x right, y forward, z up) has tangents tx = x / y, ty = z / y; the eye's tangents Tan = (hl, hr,
//    vb, vt), up-positive, span the WHOLE half (also above a row trim): tx = lerp(hl, hr, u), ty = lerp(vt, vb, v);
//  - the aux depth (half res, both eyes side by side): EW2 = (halfW + 1) / 2 texels per eye row, AH = (H + 1) / 2 rows; texel
//    (ax, ay) of eye e at x = e * EW2 + ax covers the eye's pixels 2ax..2ax+1 x 2ay..2ay+1. Its value: the NEAREST linear view
//    depth of the 2x2 (m), negative when a pixel of it wrote velocity (the TAA's t14 != 0 -- skinned / moving: the player's own
//    gun, hands and body when near), 0 = no data (above the trim, the sky, no valid depth). The R8G8B8A8_UNORM fallback (a
//    shared R32_FLOAT the worker device couldn't open) carries the same float's 4 bytes: byte i = (asuint(v) >> 8i) & 255.
//  - FsCaptureCS / FsCapturePackedCS (the GAME device, recorded right after the game's TAA draw on its context, every state put
//    back): one eye's aux half from the TAA's own t14 / t15.
//  - FsUnpackPackedCS (the WORKER device): the packed aux back to R32_FLOAT.
//  - FsSynthCS (the WORKER device): the synthesized frame, both eyes (z = eye).
//  - FsAlphaStatsCS (the WORKER device, M0's one-shot): the back buffer's alpha (the HUD mask's hypothesis), counted.

// ======================================================================================================================
// ---- FsCaptureCS / FsCapturePackedCS ----
cbuffer FsCapture : register(b0)
{
    uint4 Dst;  // x eye * EW2 (the eye's first aux column), y EW2, z AH, w eye
    uint4 Src;  // x the end column (halfW untrimmed), y H, z k = H - FullRes.y (the rows above the TAA's rectangle), w the first
                // column (2026-12-20, COLUMN TRIM: a column-trimmed view's rectangle is columns w..x of the half; 0, halfW untrimmed)
    float4 Low; // x LowRes.x / FullRes.x, y LowRes.y / FullRes.y, z LowRes.x, w LowRes.y
};

Texture2D<float4> CapMotion : register(t0); // the TAA's t14: 2 x (previous - current) UV; 0 where nothing wrote one
Texture2D<float4> CapDepth : register(t1);  // the TAA's t15: LINEAR view depth in metres (.x)
RWTexture2D<float> CapOut : register(u0);              // R32_FLOAT
RWTexture2D<unorm float4> CapOutPacked : register(u0); // R8G8B8A8_UNORM (bit-cast, above)

// Aux texel a of this eye: the nearest valid depth of its (up to) 4 pixels, negative when any of them wrote velocity. The TAA's
// textures hold its rendered rectangle at their top-left (LowRes of FullRes; DLAA: equal), FullRes = the eye's rendered rows
// [k, H) -- so eye pixel (x, y) is the TAA's (x, y - k), and its low-res texel the integer one the TAA itself works with.
float CaptureValue(uint2 a)
{
    float best = 1e30;
    bool any = false, moving = false;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        const uint x = a.x * 2 + (i & 1), y = a.y * 2 + (i >> 1);
        if (x >= Src.x || x < Src.w || y >= Src.y || y < Src.z)
            continue;
        const int2 lo = min(int2(floor((float(x - Src.w) + 0.5) * Low.x), floor((float(y - Src.z) + 0.5) * Low.y)), int2(Low.zw) - 1);
        const float d = CapDepth.Load(int3(lo, 0)).x;
        if (d > 1e-4 && d < 1e30)
        {
            const float2 m = CapMotion.Load(int3(lo, 0)).xy;
            moving = moving || dot(m, m) != 0.0;
            best = min(best, d);
            any = true;
        }
    }
    return any ? (moving ? -best : best) : 0.0;
}

[numthreads(8, 8, 1)]
void FsCaptureCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Dst.y || id.y >= Dst.z)
        return;
    CapOut[uint2(Dst.x + id.x, id.y)] = CaptureValue(id.xy);
}

float4 PackFloat(float v)
{
    const uint u = asuint(v);
    return float4(float(u & 255u), float((u >> 8) & 255u), float((u >> 16) & 255u), float(u >> 24)) / 255.0;
}

[numthreads(8, 8, 1)]
void FsCapturePackedCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= Dst.y || id.y >= Dst.z)
        return;
    CapOutPacked[uint2(Dst.x + id.x, id.y)] = PackFloat(CaptureValue(id.xy));
}

// ======================================================================================================================
// ---- FsUnpackPackedCS ----
cbuffer FsUnpack : register(b0)
{
    uint4 USize; // x AW, y AH
};

Texture2D<float4> Packed : register(t0);  // the slot's aux (R8G8B8A8_UNORM, bit-cast)
RWTexture2D<float> Unpacked : register(u0); // the worker's own R32_FLOAT copy

[numthreads(8, 8, 1)]
void FsUnpackPackedCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= USize.x || id.y >= USize.y)
        return;
    const uint4 b = uint4(round(saturate(Packed.Load(int3(id.xy, 0))) * 255.0));
    Unpacked[id.xy] = asfloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24));
}

// ======================================================================================================================
// ---- FsSynthCS ----
// Per output pixel of eye z (the spec's 3.5 / 3.6): held layers first (the HUD by the back buffer's alpha, the optic's window,
// the player's own moving pixels nearer than FsRigDepthM -- they move with the camera under stick turn and walking, so the
// same screen place is exact for them); the world: the target camera's ray turned into the source camera by M (rotation only:
// exact for any turn, no depth needed), then for the eye's translation (Dp) the surface it sees, searched near to far against
// the half-res depth (Translate, below; 2026-12-19 review: was 3 fixed-point steps); sampled bilinearly from WORLD pixels only;
// under 0.1 px the source pixel exactly (DLAA's sharpness on still areas); a world sample that finds no world pixel (it lands on
// the gun / HUD) takes the FARTHER world pixel along the motion, and a ray whose surface is hidden in the source (a world
// disocclusion) the background beside the edge it went behind (background-biased: the gun / a near object is never smeared into
// the scene); outside the rendered frame: clamped to its edge.
cbuffer FsSynth : register(b0)
{
    uint4 SizeI;        // x W, y H, z halfW, w EW2
    uint4 Flags;        // x HUD mask on, y debug view 0..4, z count the pixels this time, w AH
    float4 Params;      // x FsRigDepthM, y exact-copy px (0.1), z ahead fraction (the tint), w FAR (1e4 m)
    float4 Tan[2];      // per eye: hl, hr, vb, vt
    float4 Rows[2];     // per eye: x k (rows above the rendered rectangle), y warp this eye (1) / copy (0), z translation on
    float4 M0[2];       // per eye: the rows of M = R^T dB R (a target-camera direction -> the source camera's), xyz
    float4 M1[2];
    float4 M2[2];
    float4 Dp[2];       // per eye: the target eye's position in SOURCE camera axes (m)
    float4 ScopeC[2];   // per eye: xy the optic's centre (eye uv), z on, w the |st|^2 limit
    float4 ScopeInv[2]; // per eye: eye uv offset -> st, rows xy / zw
    float4 Cols[2];     // (2026-12-20, COLUMN TRIM) per eye: x the first column its view renders, y the end column (0, halfW = all)
};

Texture2D<float4> Colour : register(t0);   // the held slot (or the freeze copy): both eyes, W x H
Texture2D<float> AuxDepth : register(t1);  // the aux depth (above), AW x AH
RWTexture2D<unorm float4> Output : register(u0);
RWByteAddressBuffer Counters : register(u1); // 8 outcomes: world exact, world warped, rig held, HUD held, scope held,
                                             // hole filled, hole unfilled, out of frame

static const uint kWorld = 0;
static const uint kRig = 1;
static const uint kHud = 2;
static const uint kScope = 3;

groupshared uint g_outcomes[8];

float4 LoadColour(uint e, int2 p)
{
    return Colour.Load(int3(int(e * SizeI.z) + p.x, p.y, 0));
}

// The aux texel under eye pixel p, raw.
float AuxRaw(uint e, int2 p)
{
    const int2 a = clamp(p >> 1, int2(0, 0), int2(int(SizeI.w) - 1, int(Flags.w) - 1));
    return AuxDepth.Load(int3(int(e * SizeI.w) + a.x, a.y, 0));
}

// Depth(uv): the source depth (m) at eye uv, point sampled; FAR where there's no data (the sky) or a rig texel (held: the world
// behind it is taken as far for the parallax).
float DepthAt(uint e, float2 uv)
{
    const int2 a = clamp(int2(floor(uv.x * float(SizeI.z) * 0.5), floor(uv.y * float(SizeI.y) * 0.5)), int2(0, 0),
                         int2(int(SizeI.w) - 1, int(Flags.w) - 1));
    const float v = AuxDepth.Load(int3(int(e * SizeI.w) + a.x, a.y, 0));
    if (v == 0.0 || (v < 0.0 && -v < Params.x))
        return Params.w;
    return abs(v);
}

// The class of source pixel p (eye-local) with alpha a: the first match of HUD, SCOPE, RIG, else WORLD.
uint ClassOf(uint e, int2 p, float a)
{
    if (Flags.x != 0 && a > 0.5 / 255.0)
        return kHud;
    if (ScopeC[e].z != 0.0)
    {
        const float2 d = (float2(p) + 0.5) / float2(SizeI.z, SizeI.y) - ScopeC[e].xy;
        const float2 st = float2(dot(ScopeInv[e].xy, d), dot(ScopeInv[e].zw, d));
        if (dot(st, st) <= ScopeC[e].w)
            return kScope;
    }
    const float v = AuxRaw(e, p);
    if (v < 0.0 && -v < Params.x)
        return kRig;
    return kWorld;
}

// A source-camera point / direction to eye uv (scopeview.cpp Project).
float2 ToUv(uint e, float3 X)
{
    const float4 t = Tan[e];
    return float2((X.x / X.y - t.x) / (t.y - t.x), (t.w - X.z / X.y) / (t.w - t.z));
}

// ---- the translation: which source surface the target ray sees (2026-12-19 review fix) ----
// (FRAME SYNTHESIS review, 2026-12-19; user: "So motion smoothing doesn't say disabled, it says not supported. So I would first see
// if we can support motion smoothing for steamvr, and if not then go ahead and create frame synthesis".) The spec's 3 fixed-point
// steps started at the rotation-only (infinitely far) position: a target pixel that starts on the background settles there even
// where a near object should now cover it, and one that starts on the near object swings between it and the background (2-cycle)
// and ends on it -- so near silhouettes kept the background's parallax (a crate 1 m away, strafing 7 cm: its edge moved ~5 px
// instead of ~48 px; a 43 px band missing on the leading side, its texture repeated on the trailing side), and a disocclusion
// never reached the hole fill. Now the ray is searched NEAR to FAR. Along it, X = Dp + lambda dS (source camera axes), the eye uv
// is linear in w = 1 / X.y (the inverse source z-depth): uv(w) = uv(inf) + w g -- so steps in w are even steps in pixels.
//  - the march: w from 1 / max(kMarchNear, Dp.y + kMarchNear) down to 0, about every kMarchStepPx pixels (at most kMarchSteps),
//    plus a probe at w = 1 / (the depth the ray is over) when that comes before the next step (an edge's last pixels are never
//    stepped over). The ray is "behind" at w when w * depth(uv(w)) <= 1; off the source frame nothing is known (in front).
//  - the first in front -> behind step is bisected (kBisect). If the surface behind is met inside that bracket (2%: the half-res
//    depth's stair steps), it is the hit; otherwise the ray went behind an EDGE (something nearer than the ray there) and the march
//    goes on: it may come out in front of something farther and hit that.
//  - no hit: the far end's fixed-point steps (the old way), kept when they settle on a surface (wz ~ 1); else OCCLUDED -- what the
//    target sees is hidden in the source: filled from the edge's far side (the background beside the silhouette, along +g).
//  - a surface nearer than the march's start (a wall at arm's reach): the fixed-point steps from there.
// Checked in a CPU model of these steps against ray-traced scenes (crate / pole / ground / side wall / near wall, strafe /
// forward / back / 0.22 m, with and without a turn): visible pixels within 0.1 px except at most a ~2 px band at silhouettes
// (the old steps: hundreds of pixels per row off by up to the full parallax), 90-100% of disoccluded pixels found. ~18 depth
// loads per moving world pixel (the old steps: 4).
static const float kMarchNear = 0.4;   // m (source z-depth): the march's near end
static const float kMarchStepPx = 6.0; // px between the march's steps
static const int kMarchSteps = 12;     // at most
static const int kBisect = 4;
static const float kHitTol = 0.02;     // the surface behind the step met within 2% of the bracket: a hit, not an edge

// The source surface's depth at eye uv, FAR off the source frame (nothing is known there: the ray counts as in front).
float SurfaceAt(uint e, float2 uv)
{
    return all(uv >= 0.0) && all(uv <= 1.0) ? DepthAt(e, uv) : Params.w;
}

// The source uv the target ray dS (source camera axes, from the target eye at Dp) sees; uvInf = its rotation-only uv. occluded:
// hidden in the source -- the return is the edge's uv, fillDir (pixels) points to its far side, edgeZ = the edge's depth.
float2 Translate(uint e, float3 dS, float2 uvInf, float2 size, out bool occluded, out float edgeZ, out float2 fillDir)
{
    occluded = false;
    edgeZ = 0.0;
    fillDir = float2(1.0, 0.0);
    const float3 dp = Dp[e].xyz;
    const float4 t = Tan[e];
    const float2 g = float2((dp.x - dp.y * dS.x / dS.y) / (t.y - t.x), -(dp.z - dp.y * dS.z / dS.y) / (t.w - t.z)); // d uv / d w
    const float2 gPx = g * size;
    const float wMax = 1.0 / max(kMarchNear, dp.y + kMarchNear);
    const float lenPx = wMax * length(gPx);
    if (lenPx < 0.05)
        return uvInf; // (no parallax worth a step)
    const int n = clamp(int(ceil(lenPx / kMarchStepPx)), 1, kMarchSteps);
    const float wLim = 1.0 / max(0.05, dp.y + 0.05); // (the fixed-point steps: X.y >= 5 cm, in front of the target eye)
    float wF = wMax; // the last point found in front of the surface, and that surface's depth
    float zF = SurfaceAt(e, uvInf + wMax * g);
    if (wF * zF <= 1.0)
    {
        float wN = wMax;
        [unroll]
        for (int j = 0; j < 3; ++j)
            wN = min(1.0 / DepthAt(e, uvInf + wN * g), wLim);
        return uvInf + wN * g;
    }
    bool front = true;
    float wHit = -1.0, wEdge = 0.0;
    int i = 0;
    [loop]
    for (int it = 0; it < 2 * kMarchSteps + 2 && i < n; ++it)
    {
        float w = wMax * float(n - (i + 1)) / float(n);
        if (front && 1.0 / zF > w)
            w = 1.0 / zF; // (the probe)
        else
            ++i;
        bool behind = true; // (w = 0: infinitely far, behind everything)
        float z = Params.w;
        if (w > 0.0)
        {
            z = SurfaceAt(e, uvInf + w * g);
            behind = w * z <= 1.0;
        }
        if (!behind)
        {
            wF = w;
            zF = z;
            front = true;
            continue;
        }
        if (!front)
            continue; // (still behind the last edge)
        front = false;
        float wA = wF, wB = w;
        [unroll]
        for (int j = 0; j < kBisect; ++j)
        {
            const float wm = 0.5 * (wA + wB);
            if (wm * SurfaceAt(e, uvInf + wm * g) <= 1.0)
                wB = wm;
            else
                wA = wm;
        }
        const float zB = DepthAt(e, uvInf + wB * g);
        if (wA * zB * (1.0 + kHitTol) >= 1.0)
        {
            wHit = clamp(1.0 / zB, wB, wA);
            break;
        }
        wEdge = wB;
        edgeZ = zB;
    }
    if (wHit >= 0.0)
        return uvInf + wHit * g;
    float wE = min(1.0 / DepthAt(e, uvInf), wLim);
    [unroll]
    for (int k = 0; k < 2; ++k)
        wE = min(1.0 / DepthAt(e, uvInf + wE * g), wLim);
    const float wz = wE * DepthAt(e, uvInf + wE * g);
    if (wz * (1.0 + kHitTol) >= 1.0 && wz <= 1.0 + kHitTol)
        return uvInf + wE * g;
    occluded = true;
    const float gl = length(gPx);
    fillDir = gl > 1e-6 ? gPx / gl : float2(1.0, 0.0);
    return uvInf + wEdge * g;
}

[numthreads(8, 8, 1)]
void FsSynthCS(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    if (gi < 8)
        g_outcomes[gi] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint e = id.z;
    const uint halfW = SizeI.z, H = SizeI.y;
    const uint dbg = Flags.y;
    int outcome = -1;
    if (id.x < halfW && id.y < H)
    {
        const int2 p = int2(id.xy);
        const float4 src = LoadColour(e, p);
        float4 c = src;
        const int k = int(Rows[e].x);
        const int c0 = int(Cols[e].x), c1 = int(Cols[e].y); // (COLUMN TRIM: the rendered columns; outside, the source pixel as above k)
        if (p.y >= k && p.x >= c0 && p.x < c1 && Rows[e].y != 0.0)
        {
            const uint cls = ClassOf(e, p, src.a);
            if (cls != kWorld)
            {
                // Held: the source pixel, exact.
                outcome = cls == kRig ? 2 : (cls == kHud ? 3 : 4);
                if (dbg == 1)
                    c.rgb = cls == kRig ? lerp(src.rgb, float3(1.0, 0.0, 0.0), 0.5) : (cls == kHud ? float3(0.0, 1.0, 0.0) : float3(0.0, 0.0, 1.0));
            }
            else
            {
                const float2 size = float2(float(halfW), float(H));
                const float2 centre = float2(p) + 0.5;
                const float2 uvT = centre / size;
                const float4 t = Tan[e];
                const float3 dT = float3(lerp(t.x, t.y, uvT.x), 1.0, lerp(t.w, t.z, uvT.y));
                // Rotation-only inverse.
                const float3 dS = float3(dot(M0[e].xyz, dT), dot(M1[e].xyz, dT), dot(M2[e].xyz, dT));
                bool oof = dS.y < 0.01;
                float2 uvS = uvT;
                bool occluded = false;  // (the translation: what the target sees is hidden in the source)
                float edgeZ = 0.0;
                float2 fillDir = float2(1.0, 0.0);
                if (!oof)
                {
                    uvS = ToUv(e, dS);
                    if (Rows[e].z != 0.0)
                        uvS = Translate(e, dS, uvS, size, occluded, edgeZ, fillDir); // (above: the near-to-far march)
                }
                // The rendered rectangle (pixel centres): outside it (a frustum edge the turn reveals) clamped to its edge.
                const float2 lo = float2(float(c0) + 0.5, float(k) + 0.5), hi = float2(float(c1) - 0.5, size.y - 0.5);
                const float2 sRaw = uvS * size;
                const float2 sPx = clamp(sRaw, lo, hi);
                oof = oof || any(sPx != sRaw);
                const float2 disp = sPx - centre;
                bool hole = false;
                if (!occluded && !oof && dot(disp, disp) < Params.y * Params.y)
                    outcome = 0; // under 0.1 px: the source pixel, exact
                else
                {
                    // Bilinear over the 4 taps, WORLD taps only, the weights renormalised (not for an occluded ray: a hole).
                    float4 acc = float4(0.0, 0.0, 0.0, 0.0);
                    float wsum = 0.0;
                    if (!occluded)
                    {
                        const float2 f = sPx - 0.5;
                        const int2 b = int2(floor(f));
                        const float2 w = f - float2(b);
                        [unroll]
                        for (int j = 0; j < 4; ++j)
                        {
                            const int2 q = clamp(b + int2(j & 1, j >> 1), int2(c0, k), int2(c1 - 1, int(H) - 1));
                            const float4 qc = LoadColour(e, q);
                            if (ClassOf(e, q, qc.a) == kWorld)
                            {
                                const float wt = ((j & 1) ? w.x : 1.0 - w.x) * ((j >> 1) ? w.y : 1.0 - w.y);
                                acc += qc * wt;
                                wsum += wt;
                            }
                        }
                    }
                    if (!occluded && wsum >= 1e-3)
                    {
                        c = acc / wsum;
                        outcome = oof ? 7 : 1;
                    }
                    else
                    {
                        // A hole (steps of 2 px = one aux texel, at most 32 each way, each way stopping at the rendered rectangle's
                        // edge). The sample landed on the rig / HUD / optic: the farther of the first WORLD pixels along +- the
                        // motion. An occluded ray (2026-12-19 review): from its edge, the far side first (fillDir) -- the first WORLD
                        // pixel behind the edge's surface (the background beside the silhouette); the other way only if none.
                        hole = true;
                        const float len = length(disp);
                        const float2 dir = occluded ? fillDir : (len >= 0.5 ? disp / len : float2(1.0, 0.0));
                        const float minZ = occluded ? edgeZ * 1.05 : 0.0;
                        float bestZ = -1.0;
                        float4 best = src;
                        bool found = false;
                        [unroll]
                        for (int s = 0; s < 2; ++s)
                        {
                            if (occluded && found)
                                break;
                            const float2 stepPx = dir * (s == 0 ? 2.0 : -2.0);
                            float2 q = sPx;
                            [loop]
                            for (int n = 0; n < 32; ++n)
                            {
                                q += stepPx;
                                if (any(q < lo) || any(q > hi))
                                    break;
                                const int2 qi = int2(floor(q));
                                const float4 qc = LoadColour(e, qi);
                                if (ClassOf(e, qi, qc.a) == kWorld)
                                {
                                    const float z = DepthAt(e, q / size);
                                    if (z > minZ)
                                    {
                                        if (z > bestZ)
                                        {
                                            bestZ = z;
                                            best = qc;
                                        }
                                        found = true;
                                        break;
                                    }
                                }
                            }
                        }
                        c = found ? best : src; // (none: the source pixel -- an unfilled hole)
                        outcome = oof ? 7 : (found ? 5 : 6);
                        if (dbg == 1)
                            c.rgb = found ? float3(1.0, 0.0, 1.0) : float3(1.0, 1.0, 1.0);
                    }
                }
                if (dbg == 1 && oof && !hole)
                    c.rgb = lerp(c.rgb, float3(1.0, 1.0, 0.0), 0.5);
                if (dbg == 2)
                    c.rgb = lerp(c.rgb, float3(0.5 + disp.x / 64.0, 0.5 + disp.y / 64.0, hole ? 1.0 : 0.0), 0.6);
            }
        }
        if (dbg == 3 || dbg == 4)
            c.rgb *= lerp(float3(1.0, 1.0, 1.0), float3(1.0, 0.8, 0.55), Params.z);
        c.a = src.a; // (the source pixel's alpha)
        Output[uint2(e * halfW + id.x, id.y)] = c;
    }
    if (Flags.z != 0 && outcome >= 0)
        InterlockedAdd(g_outcomes[outcome], 1u);
    GroupMemoryBarrierWithGroupSync();
    if (Flags.z != 0 && gi < 8 && g_outcomes[gi] != 0)
        Counters.InterlockedAdd(gi * 4, g_outcomes[gi]);
}

// ======================================================================================================================
// ---- FsAlphaStatsCS ----
// M0 (once per connection): every 4th pixel in x and y of each eye's rendered rows, its 8-bit alpha counted as 0 / 255 / other,
// inside and outside the HUD box, and its non-zero share in a 4x4 grid over the eye half. u0 (76 uints): [e*6 + region*3 +
// class] (region 0 in the box, 1 outside), [12 + e*16 + cell] samples, [44 + e*16 + cell] non-zero alpha (rows top to bottom).
cbuffer FsAlpha : register(b0)
{
    uint4 ASize;   // x halfW, y H, z k, w stride (4)
    float4 Box[2]; // per eye: the HUD box in eye uv: u0, v0, u1, v1
};

Texture2D<float4> AlphaSource : register(t0);
RWByteAddressBuffer AlphaStats : register(u0);

groupshared uint g_alpha[76];

[numthreads(8, 8, 1)]
void FsAlphaStatsCS(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    for (uint i = gi; i < 76; i += 64)
        g_alpha[i] = 0;
    GroupMemoryBarrierWithGroupSync();
    const uint e = id.z;
    const uint x = id.x * ASize.w, y = ASize.z + id.y * ASize.w;
    if (x < ASize.x && y < ASize.y)
    {
        const float a = AlphaSource.Load(int3(int(e * ASize.x + x), int(y), 0)).a;
        const uint a8 = uint(round(saturate(a) * 255.0));
        const uint cls = a8 == 0 ? 0 : (a8 == 255 ? 1 : 2);
        const float2 uv = (float2(x, y) + 0.5) / float2(ASize.x, ASize.y);
        const float4 b = Box[e];
        const uint region = (uv.x >= b.x && uv.x <= b.z && uv.y >= b.y && uv.y <= b.w) ? 0 : 1;
        InterlockedAdd(g_alpha[e * 6 + region * 3 + cls], 1u);
        const uint cell = min(uint(uv.y * 4.0), 3u) * 4 + min(uint(uv.x * 4.0), 3u);
        InterlockedAdd(g_alpha[12 + e * 16 + cell], 1u);
        if (a8 != 0)
            InterlockedAdd(g_alpha[44 + e * 16 + cell], 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint j = gi; j < 76; j += 64)
        if (g_alpha[j] != 0)
            AlphaStats.InterlockedAdd(j * 4, g_alpha[j]);
}
