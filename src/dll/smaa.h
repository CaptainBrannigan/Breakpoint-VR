#pragma once
// SMAA (settings::kSmaa; smaa.cpp): SMAA 1x on each eye half rendered this frame, at Present before the sharpening.

#include "vr_runtime.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace bpvr::smaa {

void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp);

} // namespace bpvr::smaa
