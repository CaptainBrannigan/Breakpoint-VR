#pragma once
// AO: THE EYE'S FRUSTUM IN THE VULKAN HOST -- the SPIR-V side (vkao.h). Its own header so the offline check
// (analysis\vulkan\spvtool\glasstest.cpp) runs the very code the DLL does. No Vulkan calls.
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace bpvr::vkao::spv {

inline uint32_t Op(uint32_t word) { return word & 0xFFFFu; }
inline uint32_t Len(uint32_t word) { return word >> 16; }
inline uint32_t Word(uint32_t op, uint32_t len) { return (len << 16) | op; }

// SSBC_ComputeAO_cs with its ndc offset (-1, 1) replaced by (x, y): the float2 OpConstantComposite (-1, 1) is used by exactly two
// OpFAdd, each adding it to an OpFMul by the float2 composite (2, -2) (the centre pixel's and the samples' ndc = uv * (2, -2) + (-1, 1)).
// Anything else: false (no twin -- the game's AO stays). why gets the reason.
inline bool PatchSsbc(const std::vector<uint32_t>& in, float x, float y, std::vector<uint32_t>* out, const char** why)
{
    *why = "";
    const size_t n = in.size();
    if (n < 5 || in[0] != 0x07230203u)
    {
        *why = "not SPIR-V";
        return false;
    }
    uint32_t floatId = 0, v2Id = 0;
    std::unordered_map<uint32_t, float> fconst;
    std::unordered_map<uint32_t, uint32_t> fmulBy; // FMul result -> its v2 constant operand
    size_t compositeAt = 0;
    uint32_t offset = 0, scale = 0; // the (-1, 1) and (2, -2) composites
    for (size_t i = 5; i < n;)
    {
        const uint32_t op = Op(in[i]), len = Len(in[i]);
        if (!len || i + len > n)
        {
            *why = "a broken instruction stream";
            return false;
        }
        const uint32_t* a = in.data() + i + 1;
        if (op == 22 && len >= 3 && a[1] == 32 && !floatId)
            floatId = a[0];
        else if (op == 23 && len >= 4 && floatId && a[1] == floatId && a[2] == 2 && !v2Id)
            v2Id = a[0];
        else if (op == 43 && len == 4 && floatId && a[0] == floatId)
        {
            float f;
            memcpy(&f, &a[2], 4);
            fconst[a[1]] = f;
        }
        else if (op == 44 && len == 5 && v2Id && a[0] == v2Id && fconst.count(a[2]) && fconst.count(a[3]))
        {
            const float c0 = fconst[a[2]], c1 = fconst[a[3]];
            if (c0 == -1.0f && c1 == 1.0f)
            {
                if (offset)
                {
                    *why = "two (-1, 1) constants";
                    return false;
                }
                offset = a[1];
                compositeAt = i;
            }
            else if (c0 == 2.0f && c1 == -2.0f)
                scale = a[1];
        }
        i += len;
    }
    if (!offset || !scale)
    {
        *why = "no (-1, 1) / (2, -2) constants";
        return false;
    }
    int adds = 0;
    for (size_t i = compositeAt + Len(in[compositeAt]); i < n;)
    {
        const uint32_t op = Op(in[i]), len = Len(in[i]);
        const uint32_t* a = in.data() + i + 1;
        if (op == 133 && len == 5) // OpFMul type result a b
        {
            if (a[3] == scale)
                fmulBy[a[1]] = a[3];
            else if (a[2] == scale)
                fmulBy[a[1]] = a[2];
        }
        bool uses = false;
        for (uint32_t k = 0; k + 1 < len; ++k)
            uses |= a[k] == offset;
        if (uses)
        {
            if (op == 129 && len == 5 && ((a[3] == offset && fmulBy.count(a[2])) || (a[2] == offset && fmulBy.count(a[3]))))
                ++adds;
            else
            {
                *why = "the (-1, 1) constant has another use";
                return false;
            }
        }
        i += len;
    }
    if (adds != 2)
    {
        *why = adds < 2 ? "fewer than the two ndc sites" : "more than the two ndc sites";
        return false;
    }
    // two new float constants right before the composite, which then names them
    const uint32_t nx = in[3], ny = in[3] + 1;
    std::vector<uint32_t>& o = *out;
    o.assign(in.begin(), in.begin() + compositeAt);
    uint32_t bx, by;
    memcpy(&bx, &x, 4);
    memcpy(&by, &y, 4);
    o.insert(o.end(), {Word(43, 4), floatId, nx, bx});
    o.insert(o.end(), {Word(43, 4), floatId, ny, by});
    o.insert(o.end(), {Word(44, 5), v2Id, offset, nx, ny});
    o.insert(o.end(), in.begin() + compositeAt + Len(in[compositeAt]), in.end());
    o[3] = in[3] + 2;
    return true;
}

// SUN TILES: THE EYE'S FRUSTUM (2026-12-30; DX11 suntiles.cpp). DeferredLightingTilingGenRectList_cs builds each tile's view direction as
// cb_g_TileClassificationConsts.<common>.tileIDToTileFrustum: dir = .xy + .zw * (tile + 0.5). The game fills .xy for a CENTRED frustum;
// the eye's wants (hl, -vt). In SPIR-V (analysis\vulkan\spvtool\tiles.txt): OpAccessChain cb [0][0][2] -> OpLoad v4 -> OpVectorShuffle
// v2 0 1 (the .xy; another shuffle 2 3 is the .zw). The patch: three globals before the first OpFunction -- OpConstant x, y and an
// OpConstantComposite v2 (x, y) -- and that one shuffle made an OpCopyObject of the composite. Exactly one such shuffle, else false.
inline bool PatchSunTiles(const std::vector<uint32_t>& in, float x, float y, std::vector<uint32_t>* out, const char** why)
{
    *why = "";
    const size_t n = in.size();
    if (n < 5 || in[0] != 0x07230203u)
    {
        *why = "not SPIR-V";
        return false;
    }
    std::unordered_map<uint32_t, bool> intType;
    std::unordered_map<uint32_t, uint32_t> intConst; // id -> value
    std::unordered_map<uint32_t, bool> chains;       // OpAccessChain results with indices (0, 0, 2)
    std::unordered_map<uint32_t, bool> loads;        // OpLoad results of those
    uint32_t floatId = 0;
    size_t firstFunction = 0, shuffleAt = 0;
    int shuffles = 0;
    for (size_t i = 5; i < n;)
    {
        const uint32_t op = Op(in[i]), len = Len(in[i]);
        if (!len || i + len > n)
        {
            *why = "a broken instruction stream";
            return false;
        }
        const uint32_t* a = in.data() + i + 1;
        if (op == 21 && len == 4 && a[1] == 32)
            intType[a[0]] = true;
        else if (op == 22 && len == 3 && a[1] == 32 && !floatId)
            floatId = a[0];
        else if (op == 43 && len == 4 && intType.count(a[0]))
            intConst[a[1]] = a[2];
        else if (op == 54 && !firstFunction)
            firstFunction = i;
        else if (op == 65 && len == 7) // OpAccessChain type result base i0 i1 i2
        {
            auto v = [&](uint32_t id, uint32_t want) { auto it = intConst.find(id); return it != intConst.end() && it->second == want; };
            if (v(a[3], 0) && v(a[4], 0) && v(a[5], 2))
                chains[a[1]] = true;
        }
        else if (op == 61 && len >= 4 && chains.count(a[2])) // OpLoad type result pointer
            loads[a[1]] = true;
        else if (op == 79 && len == 7 && loads.count(a[2]) && a[3] == a[2] && a[4] == 0 && a[5] == 1) // OpVectorShuffle type result v v 0 1
        {
            ++shuffles;
            shuffleAt = i;
        }
        i += len;
    }
    if (!floatId || !firstFunction)
    {
        *why = "no float type / no function";
        return false;
    }
    if (shuffles != 1)
    {
        *why = shuffles ? "more than one .xy of the tile frustum" : "no .xy of the tile frustum ([0][0][2] load, shuffle 0 1)";
        return false;
    }
    const uint32_t v2 = in[shuffleAt + 1], result = in[shuffleAt + 2];
    const uint32_t nx = in[3], ny = in[3] + 1, nc = in[3] + 2;
    uint32_t bx, by;
    memcpy(&bx, &x, 4);
    memcpy(&by, &y, 4);
    std::vector<uint32_t>& o = *out;
    o.assign(in.begin(), in.begin() + firstFunction);
    o.insert(o.end(), {Word(43, 4), floatId, nx, bx});
    o.insert(o.end(), {Word(43, 4), floatId, ny, by});
    o.insert(o.end(), {Word(44, 5), v2, nc, nx, ny});
    o.insert(o.end(), in.begin() + firstFunction, in.begin() + shuffleAt);
    o.insert(o.end(), {Word(83, 4), v2, result, nc}); // OpCopyObject
    o.insert(o.end(), in.begin() + shuffleAt + 7, in.end());
    o[3] = in[3] + 3;
    return true;
}

} // namespace bpvr::vkao::spv
