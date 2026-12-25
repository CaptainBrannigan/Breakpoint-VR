// SCOPE VIEW (2026-12-09, scopeview.cpp; ported from the MOHW mod's scope_lens.hlsl): one eye's half of the back buffer
// gets the optic's window -- a disc on the gun as that eye sees it -- and inside it either a holographic red dot or the
// eye's own picture magnified, with a crosshair. Drawn with the half as the viewport; uv = the half's 0..1.
//   Window: st = Inverse * (uv - Centre); inside while |st| <= 1 (the disc's projected axes, any roll).
//   Picture: uv' = uv * Map.xy + Map.zw -- the half's uv to the copied back buffer's uv, magnified about the zero point.
//   Reticle.xy = where this eye sees the zero point (the half's uv); .z = the dot's radius in uv x; .w = 1 holographic,
//   2 magnified. Params.x = the half's width / height in pixels (uv y per uv x for a round mark).
//   SCOPE TUBE (magnified): a second disc, the objective lens up the barrel (Centre2 / Inverse2, Params.y = 1); the
//   picture fades out where it doesn't cover -- the scope shadow when the eye is off the scope's axis.
// Compiled offline (build_scope_view.cmd -> scope_view_vs.h / scope_view_ps.h), so the DLL needs no d3dcompiler.

cbuffer Scope : register(b0)
{
    float4 Map;
    float4 Centre;  // xy = the window's centre (uv)
    float4 Inverse; // the 2x2 inverse of the window's projected axes: row 0 = xy, row 1 = zw
    float4 Reticle;
    float4 Params;  // x = uv y per uv x for a round mark (half width / half height in pixels); y = 1: the objective below
    float4 Centre2;  // SCOPE TUBE: the objective lens's disc as this eye sees it (magnified; Params.y = 1)
    float4 Inverse2;
    float4 Extra;    // GAME RETICLE: x = brightness (Params.z = 1: the game's reticle in t1, Params.w = its half width in uv x)
};

Texture2D Source : register(t0);
Texture2D ReticleTex : register(t1); // GAME RETICLE: the game's own reticle (additive glow on black)
SamplerState Linear : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

// One triangle covering the viewport: no vertex buffer.
VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = uv;
    return o;
}


// GAME RETICLE (2026-12-13): the game's reticle texture centred on the zero point, Params.w = its half width in uv x;
// rgb = the glow (the game draws it additive), gamma-encoded for the back buffer. 0 outside it.
float3 GameReticle(float2 uv)
{
    float2 q = (uv - Reticle.xy) / float2(Params.w, Params.w * Params.x);
    if (abs(q.x) > 1.0 || abs(q.y) > 1.0)
        return float3(0.0, 0.0, 0.0);
    // (2026-12-23, user: "The reticles are upside down". The game's reticle material textures are stored bottom-up -- the dumped
    // t32 of a magnifier reticle, bpvr_layer_2/3_t32, has its drop dots ABOVE the centre ticks -- and the game's quad flips them
    // upright. Sampled top-down here they were drawn upside down: v is flipped.)
    float3 t = ReticleTex.SampleLevel(Linear, float2(q.x, -q.y) * 0.5 + 0.5, 0).rgb * Extra.x;
    return pow(saturate(t), 1.0 / 2.2);
}
float4 PSMain(VSOut i) : SV_Target
{
    float2 d = i.uv - Centre.xy;
    float2 st = float2(dot(Inverse.xy, d), dot(Inverse.zw, d));
    float r2 = dot(st, st);
    clip(1.0 - r2);
    if (Reticle.w < 1.5)
    {
        if (Params.z > 0.5)
        {
            // GAME RETICLE, holographic: its glow over the scene (alpha = its brightest channel: rgb + scene * (1 - a))
            float3 g = GameReticle(i.uv);
            float ga = max(g.r, max(g.g, g.b));
            clip(ga - 0.004);
            return float4(g / max(ga, 1e-3), ga);
        }
        // HOLOGRAPHIC: a glowing red dot on the zero point, blended over the scene, only inside the window.
        float2 q = (i.uv - Reticle.xy) / float2(Reticle.z, Reticle.z * Params.x);
        float r = length(q);
        float pixel = max(fwidth(i.uv.x) / Reticle.z, 1e-4);
        float core = saturate((1.0 - r) / pixel + 0.5);
        float glow = 0.35 * saturate(1.0 - (r - 1.0) / 1.5);
        float a = max(core, glow * glow);
        clip(a - 0.004);
        float3 c = lerp(float3(1.0, 0.08, 0.04), float3(1.0, 0.7, 0.62), saturate(1.0 - r * 1.8) * core);
        return float4(c, a);
    }
    // MAGNIFIED: the eye's own picture about the zero point, a dark rim, a duplex crosshair on the zero point (in the
    // window's own units: its radius = 1).
    float3 c = Source.SampleLevel(Linear, i.uv * Map.xy + Map.zw, 0).rgb;
    c *= saturate((1.0 - r2) * 6.0);
    if (Params.y > 0.5)
    {
        // SCOPE TUBE: only where the objective lines up too -- the scope shadow off its axis, with a soft edge.
        float2 d2 = i.uv - Centre2.xy;
        float2 st2 = float2(dot(Inverse2.xy, d2), dot(Inverse2.zw, d2));
        c *= saturate((1.0 - dot(st2, st2)) * 8.0);
    }
    float2 rd = i.uv - Reticle.xy;
    float2 p = float2(dot(Inverse.xy, rd), dot(Inverse.zw, rd));
    float pixel = length(float2(dot(Inverse.xy, float2(fwidth(i.uv.x), 0.0)), dot(Inverse.zw, float2(fwidth(i.uv.x), 0.0))));
    float fine = max(0.008, pixel * 0.75);
    float heavy = max(0.035, pixel * 1.5);
    float2 a = abs(p);
    bool hair = a.x < fine || a.y < fine;
    bool post = (a.y < heavy && a.x > 0.4) || (a.x < heavy && a.y > 0.4);
    if (Params.z > 0.5)
        return float4(saturate(c + GameReticle(i.uv)), 1.0); // GAME RETICLE, magnified: added to the picture
    if (hair || post)
        c = float3(0.0, 0.0, 0.0);
    return float4(c, 1.0);
}

// SCOPE RENDER (2026-12-24; user: "would adding a render call at a low resolution keep the performance hit down while giving us
// enough resolution to magnify long distances?"; scopeview.cpp, scoperender.cpp): the magnified window as PSMain draws it, but the
// picture is our scope view's own image (Source = it, rendered along the sight line at the optic's narrow field) instead of the eye's
// pixels magnified. The map is a full 2x2 (the window's roll against the image, the eye's perspective at the zero point, and the
// reprojection from the camera the image was rendered with to this frame's sight line), linearised at the zero point:
//   uv' = (dot(Map.xy, p), dot(Map.zw, p)) + Extra.zw, p = uv - Reticle.xy.
// Everything else (the window, the tube shadow, the reticle) exactly as PSMain's magnified branch. Only bound for magnified optics.
// Compiled to scope_view_render_ps.h (build_scope_view.cmd); PSMain and its header are unchanged.
float4 PSScopeRender(VSOut i) : SV_Target
{
    float2 d = i.uv - Centre.xy;
    float2 st = float2(dot(Inverse.xy, d), dot(Inverse.zw, d));
    float r2 = dot(st, st);
    clip(1.0 - r2);
    float2 rd = i.uv - Reticle.xy;
    float2 src = float2(dot(Map.xy, rd), dot(Map.zw, rd)) + Extra.zw;
    float3 c = Source.SampleLevel(Linear, src, 0).rgb;
    c *= saturate((1.0 - r2) * 6.0);
    if (Params.y > 0.5)
    {
        float2 d2 = i.uv - Centre2.xy;
        float2 st2 = float2(dot(Inverse2.xy, d2), dot(Inverse2.zw, d2));
        c *= saturate((1.0 - dot(st2, st2)) * 8.0);
    }
    float2 p = float2(dot(Inverse.xy, rd), dot(Inverse.zw, rd));
    float pixel = length(float2(dot(Inverse.xy, float2(fwidth(i.uv.x), 0.0)), dot(Inverse.zw, float2(fwidth(i.uv.x), 0.0))));
    float fine = max(0.008, pixel * 0.75);
    float heavy = max(0.035, pixel * 1.5);
    float2 a = abs(p);
    bool hair = a.x < fine || a.y < fine;
    bool post = (a.y < heavy && a.x > 0.4) || (a.x < heavy && a.y > 0.4);
    if (Params.z > 0.5)
        return float4(saturate(c + GameReticle(i.uv)), 1.0);
    if (hair || post)
        c = float3(0.0, 0.0, 0.0);
    return float4(c, 1.0);
}
