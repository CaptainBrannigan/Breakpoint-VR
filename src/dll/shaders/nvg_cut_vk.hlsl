// NVG LENS CUT IN THE VULKAN HOST (vknvgcut.cpp, 2026-12-31; user: "start the nvg work"). The DX11 SlotsCS (nvg_cut.hlsl) for Vulkan,
// plus the learning's gather. The game's args buffers are storage TEXEL buffers (its culling shaders write g_BatchRenderIndirect as
// RWBuffer<uint>), so both are read / written through R32_UINT texel views; aux is our own host-visible storage buffer.
// Compiled to SPIR-V 1.0 by build_nvg_cut_vk.cmd into ..\vknvgcut_cs_spv.h (committed).

[[vk::binding(0, 0)]] [[vk::image_format("r32ui")]] RWBuffer<uint> gameArgs;
[[vk::binding(1, 0)]] [[vk::image_format("r32ui")]] RWBuffer<uint> ours; // the mirror (SlotsCS) / the learning readback (GatherCS)
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> aux;                      // parts + counters (SlotsCS) / the gather list (GatherCS)

struct Push
{
    uint count;  // slots (SlotsCS) / list entries (GatherCS)
    uint a;      // parts (SlotsCS) / list base in aux (GatherCS)
    uint b;      // parts base in aux, 2 words each (SlotsCS) / readback base slot (GatherCS)
    uint c;      // stride in words (SlotsCS)
    uint d;      // phase in words (SlotsCS)
    uint e;      // counter index in aux (SlotsCS)
    uint f;      // the stamps' first word in the mirror, one per slot past the game's own words (SlotsCS)
    uint g;      // this command buffer's stamp (SlotsCS)
};
[[vk::push_constant]] Push pc;

// Every slot s (pc.d + s * pc.c words): one of the goggles' parts (index count, start index) with instances -> copied into the mirror,
// its instance count zeroed in the game's; one with 0 instances -> moved already by THIS command buffer's earlier pass (its stamp: the
// mirror kept) or culled (the mirror's slot emptied -- DX11 kept it, drawing stale args with another frame's first instance); any other ->
// the mirror's slot empty. Every slot is written or knowingly kept, so the mirror never holds args the game didn't write this frame.
[numthreads(64, 1, 1)]
void SlotsCS(uint3 id : SV_DispatchThreadID)
{
    const uint s = id.x;
    if (s >= pc.count)
        return;
    const uint b = pc.d + s * pc.c;
    const uint count = gameArgs[b];
    const uint instances = gameArgs[b + 1];
    const uint start = gameArgs[b + 2];
    bool match = false;
    for (uint i = 0; i < pc.a; ++i)
        match = match || (aux[pc.b + 2 * i] == count && aux[pc.b + 2 * i + 1] == start);
    if (!match || count == 0)
    {
        ours[b] = 0;
        ours[b + 1] = 0;
        return;
    }
    if (instances == 0)
    {
        if (ours[pc.f + s] != pc.g)
        {
            ours[b] = 0;
            ours[b + 1] = 0;
        }
        return;
    }
    ours[pc.f + s] = pc.g;
    ours[b] = count;
    ours[b + 1] = instances;
    ours[b + 2] = start;
    ours[b + 3] = gameArgs[b + 3];
    ours[b + 4] = gameArgs[b + 4];
    gameArgs[b + 1] = 0;
    uint was;
    InterlockedAdd(aux[pc.e], 1, was);
}

// Learning: list entry i (a slot's first word in the game's buffer) -> readback slot pc.b + i (5 words).
[numthreads(64, 1, 1)]
void GatherCS(uint3 id : SV_DispatchThreadID)
{
    const uint i = id.x;
    if (i >= pc.count)
        return;
    const uint src = aux[pc.a + i];
    const uint dst = (pc.b + i) * 5;
    [unroll] for (uint k = 0; k < 5; ++k)
        ours[dst + k] = gameArgs[src + k];
}
