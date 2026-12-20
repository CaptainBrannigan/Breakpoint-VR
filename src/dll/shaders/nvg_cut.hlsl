// NVG LENS CUT (nvgcut.cpp, 2026-12-11). Holes at the lenses in the goggles' own draws, inside the game's render.
// SlotsCS: after the game's GPU culling, every 20-byte DrawIndexedInstanced args slot whose (index count, start index)
// is one of the goggles' learnt parts is copied into our args buffer and its instance count zeroed in the game's;
// every other slot is zeroed in ours. Idempotent (a slot already moved this frame has instance count 0 in the game's).
// CircleVS / CirclePS: a quad around the lens writing the stencil bit inside the lens circle (pixels outside are
// discarded); the goggles are then drawn again from our args with a stencil test that rejects that bit.

RWBuffer<uint> gameArgs : register(u0);
RWBuffer<uint> ourArgs : register(u1);
// (2026-12-11, stale parts: the user's NVGs stopped being cut after gear changes in the menu -- the goggles' mesh is
// streamed back in elsewhere in the index buffer) element 8 counts the slots moved this frame; read back by nvgcut.cpp.
RWBuffer<uint> counts : register(u2);
cbuffer Parts : register(b0)
{
    uint slotCount;
    uint partCount;
    uint2 pad;
    uint4 parts[32]; // x index count, y start index
};

[numthreads(64, 1, 1)]
void SlotsCS(uint3 id : SV_DispatchThreadID)
{
    const uint s = id.x;
    if (s >= slotCount)
        return;
    const uint b = s * 5;
    const uint count = gameArgs[b];
    const uint instances = gameArgs[b + 1];
    const uint start = gameArgs[b + 2];
    bool match = false;
    for (uint i = 0; i < partCount; ++i)
        match = match || (parts[i].x == count && parts[i].y == start);
    if (!match || count == 0)
    {
        ourArgs[b] = 0;
        ourArgs[b + 1] = 0;
        return;
    }
    if (instances == 0)
        return; // moved already this frame
    ourArgs[b] = count;
    ourArgs[b + 1] = instances;
    ourArgs[b + 2] = start;
    ourArgs[b + 3] = gameArgs[b + 3];
    ourArgs[b + 4] = gameArgs[b + 4];
    gameArgs[b + 1] = 0;
    InterlockedAdd(counts[8], 1);
}

// (v3, 15:49: the circle is a quad around the lens, not a full-viewport triangle; its eye is picked on the GPU from the
// view counter -- nvg_cut_tick.hlsl -- because the CPU records both views' draws on several threads at once.)
cbuffer Circle : register(b13)
{
    float4 vp;    // the viewport when the circle was written: x, y, width, height (pixels)
                  // (2026-12-18, row trim: with two views trimmed, the eye's virtual full-half frame -- nvgcut.cpp CircleFrame --
                  // also the rasterizer's viewport for the circle's draw; comment only, the compiled headers are unchanged)
    float4 lensL; // x, y offset (% of the view from its centre, + = right / up), radius (% of the view height), on
    float4 lensR;
    float4 mode;  // x: the eye if known (alternating eye), -1 = from the view counter; y: swap the eyes; z: this target's clears a
                  // frame; w: its counter slot (0-7)
    float4 cols;  // (2026-12-20, COLUMN TRIM; user: "Trim the right eye's unused columns inside two-view ... build this") per eye,
                  // the eye's virtual full-half frame across: its left edge and width as fractions of vp's width (.xy the left
                  // eye's, .zw the right's; 0, 1 = vp itself) -- a column-trimmed view's viewport is only the columns it renders
};
Buffer<uint> viewClears : register(t127);

struct CircleV
{
    float4 pos : SV_Position;
    nointerpolation float3 circle : CIRCLE; // centre (pixels), radius
};

static const float2 kCorner[6] = {float2(-1, -1), float2(1, -1), float2(-1, 1), float2(-1, 1), float2(1, -1), float2(1, 1)};

CircleV CircleVS(uint id : SV_VertexID)
{
    int eye = 0;
    if (mode.x >= 0)
        eye = (int)mode.x;
    else
    {
        const uint n = viewClears[min((uint)mode.w, 7u)];
        const uint k = max((uint)mode.z, 1u);
        eye = n == 0 ? 0 : (int)min(1u, ((n - 1) * 2) / k);
    }
    const float2 frameX = eye == 0 ? cols.xy : cols.zw; // (COLUMN TRIM: the view's own frame -- before the lens swap)
    if (mode.y > 0.5)
        eye = 1 - eye;
    const float4 lens = eye == 0 ? lensL : lensR;
    const float r = lens.w > 0.5 ? lens.z * 0.01 * vp.w : 0;
    const float2 c = float2(vp.x + vp.z * (frameX.x + frameX.y * (0.5 + lens.x * 0.01)), vp.y + vp.w * (0.5 - lens.y * 0.01));
    const float2 p = c + kCorner[id % 6] * (r + 1);
    CircleV o;
    o.pos = float4((p.x - vp.x) / vp.z * 2 - 1, 1 - (p.y - vp.y) / vp.w * 2, 0, 1);
    o.circle = float3(c, r);
    return o;
}

void CirclePS(CircleV i)
{
    const float2 d = i.pos.xy - i.circle.xy;
    clip(i.circle.z * i.circle.z - dot(d, d) - 0.0001);
}
