// NVG LENS CUT (nvgcut.cpp, 2026-12-11 v3): the GPU's count of clears per eye-sized stencil depth target this frame. The
// game records its passes on several threads at once, so the CPU can't tell which view a recorded draw belongs to; the
// GPU runs them in order. TickCS runs right after every clear of an eye target (slot = that target's, b0), ResetCS at
// Present; CircleVS (nvg_cut.hlsl) reads its own target's count to pick the eye: n-th of K clears a frame -> eye
// (n - 1) * 2 / K. (v3.1, 17:03 log: 14..18 clears a frame over 2-3 targets -- one count per target, not one for all.)

RWBuffer<uint> clears : register(u0);
cbuffer Tick : register(b0)
{
    uint slot;
    uint3 pad;
};

[numthreads(1, 1, 1)]
void TickCS()
{
    clears[slot] = clears[slot] + 1;
}

[numthreads(16, 1, 1)] // (0-7: the eye targets' clears; 8: the goggle slots moved -- nvg_cut.hlsl)
void ResetCS(uint3 id : SV_DispatchThreadID)
{
    clears[id.x] = 0;
}
