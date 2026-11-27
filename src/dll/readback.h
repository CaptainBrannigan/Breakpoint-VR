#pragma once
// GPU READBACKS (readback.cpp): the AER pop-in fix. The game reads some GPU results back with Map(READ,
// DO_NOT_WAIT); while kWaitForGpuReadbacks is on, those Maps wait for the GPU instead of coming back "still drawing".

struct ID3D11DeviceContext;

namespace bpvr::readback {

// At hook install, with a dummy device's immediate context: hooks Map (its code is d3d11's, shared with the game's).
void Install(ID3D11DeviceContext* immediate);

// Present thread: a detail-level line every 60 s (how many readbacks waited, and for how long).
void OnPresent();

} // namespace bpvr::readback
