#pragma once
// VR SHARPENING (settings::kVrSharpen; sharpen.cpp): a contrast-adaptive sharpen of each eye half rendered this frame,
// at Present before the frame goes to SteamVR.

#include "vr_runtime.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace bpvr::sharpen {

void Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* backBuffer, const vr::FrameStamp& stamp);

} // namespace bpvr::sharpen
