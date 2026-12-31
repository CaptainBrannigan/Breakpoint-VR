#pragma once
// NVG LENS CUT IN THE VULKAN HOST: the SPIR-V side (vknvgcut.h; 2026-12-31; user: "start the nvg work"). Header-only, no Vulkan calls.
// The goggles' kill twins reuse vknvg_spv.h's P1 prologue (PatchLensKill, kill INSIDE the circle) on:
//  - the game's own fragment shader with EarlyFragmentTests stripped (StripEarlyTests): with early tests the depth / stencil writes of a
//    killed fragment would still land, and the hole would keep the goggles' depth -- the world behind them failing its depth test;
//  - for a depth-only goggle pipeline (no fragment stage), a generated fragment shader that only reads FragCoord (KillBaseModule): the
//    prologue makes it kill inside the circle, so the goggles' depth isn't written there either.
#include "vknvg_spv.h"

#include <cstdint>
#include <vector>

namespace bpvr::vknvgcut::spv {

using namespace bpvr::vknvg::spv;

constexpr uint32_t kOpCapability = 17, kOpMemoryModel = 14, kOpExecutionMode = 16, kOpTypeVoid = 19, kOpTypeFunction = 33;
constexpr uint32_t kModeEarlyFragmentTests = 9, kModeOriginUpperLeft = 7;

// The module without its OpExecutionMode <fn> EarlyFragmentTests (nothing else changes: no instruction refers to it). removed = how many.
inline std::vector<uint32_t> StripEarlyTests(const std::vector<uint32_t>& in, int* removed)
{
    *removed = 0;
    if (in.size() < 5 || in[0] != kMagic)
        return in;
    std::vector<uint32_t> o(in.begin(), in.begin() + 5);
    o.reserve(in.size());
    for (size_t i = 5; i < in.size();)
    {
        const uint32_t op = Op(in[i]), len = Len(in[i]);
        if (!len || i + len > in.size())
            return in; // (malformed: left as it was -- PatchLensKill refuses it)
        if (op == kOpExecutionMode && len >= 3 && in[i + 2] == kModeEarlyFragmentTests)
        {
            ++*removed;
            i += len;
            continue;
        }
        o.insert(o.end(), in.begin() + i, in.begin() + i + len);
        i += len;
    }
    return o;
}

// The module's first entry point's execution model (4 = Fragment, 0 = Vertex), 99 if none / not SPIR-V. Walks only the header part.
inline uint32_t ExecutionModel(const uint32_t* w, size_t n)
{
    if (n < 5 || w[0] != kMagic)
        return 99;
    for (size_t i = 5; i < n;)
    {
        const uint32_t op = Op(w[i]), len = Len(w[i]);
        if (!len || i + len > n)
            return 99;
        if (op == kOpEntryPoint && len >= 2)
            return w[i + 1];
        if (op == kOpFunction)
            return 99;
        i += len;
    }
    return 99;
}

// A fragment shader with no outputs that declares FragCoord and returns: P4's base (PatchLensKill turns it into "kill inside the circle").
//   OpCapability Shader; OpMemoryModel Logical GLSL450; OpEntryPoint Fragment %1 "main" %2; OpExecutionMode %1 OriginUpperLeft;
//   OpDecorate %2 BuiltIn FragCoord; %3 void; %4 fn void; %5 float; %6 v4; %7 ptr Input v4; %2 var Input; %1 = fn; %8 label; return.
inline std::vector<uint32_t> KillBaseModule()
{
    return {kMagic, 0x00010000u, 0u, 9u, 0u,
            Word(kOpCapability, 2), 1u,
            Word(kOpMemoryModel, 3), 0u, 1u,
            Word(kOpEntryPoint, 6), kModelFragment, 1u, 0x6E69616Du /* "main" */, 0u, 2u,
            Word(kOpExecutionMode, 3), 1u, kModeOriginUpperLeft,
            Word(kOpDecorate, 4), 2u, kDecBuiltIn, kBuiltInFragCoord,
            Word(kOpTypeVoid, 2), 3u,
            Word(kOpTypeFunction, 3), 4u, 3u,
            Word(kOpTypeFloat, 3), 5u, 32u,
            Word(kOpTypeVector, 4), 6u, 5u, 4u,
            Word(kOpTypePointer, 4), 7u, kStorageInput, 6u,
            Word(kOpVariable, 4), 7u, 2u, kStorageInput,
            Word(kOpFunction, 5), 3u, 1u, 0u, 4u,
            Word(kOpLabel, 2), 8u,
            Word(kOpReturn, 1),
            Word(kOpFunctionEnd, 1)};
}

// The goggles' kill twin's fragment words: the game's fragment shader (or, null, the generated base) killed inside circle c.
inline bool GoggleKill(const std::vector<uint32_t>* fragment, const Circle& c, std::vector<uint32_t>* out, int* earlyStripped, const char** why)
{
    *earlyStripped = 0;
    if (!fragment)
        return PatchLensKill(KillBaseModule(), c, kKillInside, out, why);
    return PatchLensKill(StripEarlyTests(*fragment, earlyStripped), c, kKillInside, out, why);
}

} // namespace bpvr::vknvgcut::spv
