#pragma once
// NIGHT VISION IN THE VULKAN HOST: the SPIR-V side (vknvg.h; 2026-12-30). Header-only, no Vulkan or D3D calls, so the offline check
// (src\tests\nvgtest.cpp) runs the very code the DLL does. Three parts:
//  - P1 LENS KILL (NV ONLY THROUGH THE LENSES; the verified research, scratchpad overnight\research_nvg.md DESIGN 2): a block PREPENDED to
//    the fragment entry function -- d2 = ((FragCoord.x - cx) * invSx)^2 + (FragCoord.y - cy)^2; kill outside the circle (d2 >= r^2) or
//    inside it (d2 < r^2); the original entry block is untouched and becomes the selection's merge block. Prepended, not split: an OpPhi
//    in every HDRLighting* shader names the entry block as its parent (HDRLighting_NV_ps word 4665), and a new first block keeps that
//    block, its label and its branch exactly as they were. This is DXC's own discard pattern (OpSelectionMerge + OpBranchConditional to
//    an OpKill block, scratch dxc\killtest.txt). Function-scope OpVariables of the old first block move to the new one (none in the
//    engine's lighting shaders). The circle math carries NoContraction, so the two senses compile to the same float operations and
//    agree on every pixel (the complementary pair when the lighting pipeline blends). FragCoord (+ its Input pointer type, BuiltIn
//    decoration and interface entry) and OpTypeBool are added when missing -- vkglass_spv.h's way.
//  - P2 THERMAL LOOK (DESIGN 3; DX11 nvg.cpp PatchThermalV): in a DepthRangeBlur_ThermalVertical_* shader, matched by MEANING -- the
//    OpBranchConditional on (cb_g_Frame[0][27] != 0) whose TRUE target leads to the grey look, and inside that arm the OpBranchConditional
//    on (cb_g_BlendingConsts[0][2][1] != 0) whose TRUE target computes 1 - x (black hot). The first branch's targets swapped (the grey
//    look when the game's flag is 0, which its goggles never set); the second branch's condition replaced by the first's (false in that
//    arm): white hot keeps its targets (false -> x), black hot swaps them (false -> 1 - x). No new ids, blocks or OpPhis. Exactly one
//    site of each, else nothing.
//  - Reflection: descriptor bindings, inputs / outputs and the entry name, for the runtime's "can this fragment shader stand in the NV
//    pipeline" check and the offline test's pipeline layouts.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bpvr::vknvg::spv {

constexpr uint32_t kMagic = 0x07230203u;
inline uint32_t Op(uint32_t word) { return word & 0xFFFFu; }
inline uint32_t Len(uint32_t word) { return word >> 16; }
inline uint32_t Word(uint32_t op, uint32_t len) { return (len << 16) | op; }
inline uint32_t FloatBits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
inline float BitsFloat(uint32_t u)
{
    float f;
    memcpy(&f, &u, 4);
    return f;
}

// The opcodes / enumerants used here (SPIR-V 1.0 numbering).
enum : uint32_t
{
    kOpName = 5,
    kOpLine = 8,
    kOpEntryPoint = 15,
    kOpTypeBool = 20,
    kOpTypeInt = 21,
    kOpTypeFloat = 22,
    kOpTypeVector = 23,
    kOpTypeImage = 25,
    kOpTypeSampler = 26,
    kOpTypeSampledImage = 27,
    kOpTypeArray = 28,
    kOpTypeRuntimeArray = 29,
    kOpTypeStruct = 30,
    kOpTypePointer = 32,
    kOpConstant = 43,
    kOpConstantNull = 46,
    kOpFunction = 54,
    kOpFunctionParameter = 55,
    kOpFunctionEnd = 56,
    kOpVariable = 59,
    kOpLoad = 61,
    kOpAccessChain = 65,
    kOpInBoundsAccessChain = 66,
    kOpDecorate = 71,
    kOpMemberDecorate = 72,
    kOpDecorationGroup = 73,
    kOpGroupDecorate = 74,
    kOpGroupMemberDecorate = 75,
    kOpCompositeExtract = 81,
    kOpFAdd = 129,
    kOpFSub = 131,
    kOpFMul = 133,
    kOpINotEqual = 171,
    kOpFOrdNotEqual = 182,
    kOpFUnordNotEqual = 183,
    kOpFOrdLessThan = 184,
    kOpFOrdGreaterThanEqual = 190,
    kOpLoopMerge = 246,
    kOpSelectionMerge = 247,
    kOpLabel = 248,
    kOpBranch = 249,
    kOpBranchConditional = 250,
    kOpSwitch = 251,
    kOpKill = 252,
    kOpReturn = 253,
    kOpReturnValue = 254,
    kOpUnreachable = 255,
    kOpNoLine = 317,
    kOpDecorateId = 332,
    kOpDecorateString = 5632,
    kOpMemberDecorateString = 5633,
    kDecBlock = 2,
    kDecBufferBlock = 3,
    kDecBuiltIn = 11,
    kDecLocation = 30,
    kDecIndex = 32,
    kDecBinding = 33,
    kDecDescriptorSet = 34,
    kDecNoContraction = 42,
    kBuiltInFragCoord = 15,
    kStorageUniformConstant = 0,
    kStorageInput = 1,
    kStorageUniform = 2,
    kStorageOutput = 3,
    kStorageStorageBuffer = 12,
    kModelFragment = 4,
};

inline bool IsAnnotation(uint32_t op)
{
    return op == kOpDecorate || op == kOpMemberDecorate || op == kOpDecorationGroup || op == kOpGroupDecorate || op == kOpGroupMemberDecorate ||
           op == kOpDecorateId || op == kOpDecorateString || op == kOpMemberDecorateString;
}

// A literal string at a (at most maxWords words): its text and how many words it took (0 = not terminated inside them).
inline std::string StringAt(const uint32_t* a, uint32_t maxWords, uint32_t* used)
{
    std::string s;
    *used = 0;
    for (uint32_t k = 0; k < maxWords; ++k)
    {
        const uint32_t w = a[k];
        for (int b = 0; b < 4; ++b)
        {
            const char c = static_cast<char>((w >> (8 * b)) & 0xFF);
            if (!c)
            {
                *used = k + 1;
                return s;
            }
            s.push_back(c);
        }
    }
    return s;
}

// ---- the facts P1 needs, one walk ----
struct Facts
{
    const char* why = "";
    uint32_t bound = 0;
    int fragmentEntries = 0;
    size_t entryPoint = 0; // the (Fragment) OpEntryPoint's word index
    uint32_t entryFn = 0;
    std::string entryName;
    std::vector<uint32_t> iface; // its interface ids
    size_t lastAnnotation = 0;   // the word index right after the last annotation instruction
    size_t firstFunction = 0;    // the first OpFunction's word index (where the globals end)
    size_t entryFnAt = 0, entryLabelAt = 0;
    bool oddBeforeLabel = false;      // an instruction other than OpFunctionParameter / OpLine / OpNoLine before the first label
    std::vector<size_t> firstBlockVars; // OpVariable instructions in the entry function's first block
    uint32_t floatId = 0, v4Id = 0, boolId = 0, ptrInV4 = 0;
    uint32_t fragCoord = 0;
    bool fragCoordInIface = false;
};

inline bool Analyze(const std::vector<uint32_t>& w, Facts* out)
{
    Facts f;
    if (w.size() < 5 || w[0] != kMagic)
    {
        f.why = "not SPIR-V";
        *out = f;
        return false;
    }
    f.bound = w[3];
    std::unordered_set<uint32_t> fragCoordDecorated;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> ptrs; // pointer type -> (storage, pointee)
    std::vector<std::pair<uint32_t, uint32_t>> inputVars;            // (id, pointer type)
    uint32_t curFn = 0;
    bool entryLabelSeen = false, inFirstBlock = false;
    for (size_t i = 5; i < w.size();)
    {
        const uint32_t op = Op(w[i]), len = Len(w[i]);
        if (!len || i + len > w.size())
        {
            f.why = "a bad instruction length";
            *out = f;
            return false;
        }
        const uint32_t* a = w.data() + i + 1;
        if (IsAnnotation(op))
        {
            f.lastAnnotation = i + len;
            if (op == kOpDecorate && len >= 4 && a[1] == kDecBuiltIn && a[2] == kBuiltInFragCoord)
                fragCoordDecorated.insert(a[0]);
        }
        switch (op)
        {
        case kOpEntryPoint:
            if (len >= 4 && a[0] == kModelFragment)
            {
                ++f.fragmentEntries;
                f.entryPoint = i;
                f.entryFn = a[1];
                uint32_t used = 0;
                f.entryName = StringAt(a + 2, len - 3, &used);
                f.iface.clear();
                for (uint32_t k = 2 + used; used && k < len - 1; ++k)
                    f.iface.push_back(a[k]);
            }
            break;
        case kOpTypeBool:
            if (!f.boolId)
                f.boolId = a[0];
            break;
        case kOpTypeFloat:
            if (len >= 3 && a[1] == 32 && !f.floatId)
                f.floatId = a[0];
            break;
        case kOpTypeVector:
            if (len >= 4 && f.floatId && a[1] == f.floatId && a[2] == 4 && !f.v4Id)
                f.v4Id = a[0];
            break;
        case kOpTypePointer:
            if (len >= 4)
                ptrs[a[0]] = {a[1], a[2]};
            break;
        case kOpVariable:
            if (len >= 4)
            {
                if (!f.firstFunction)
                {
                    if (a[2] == kStorageInput)
                        inputVars.push_back({a[1], a[0]});
                }
                else if (inFirstBlock)
                    f.firstBlockVars.push_back(i);
            }
            break;
        case kOpFunction:
            if (len >= 5)
            {
                if (!f.firstFunction)
                    f.firstFunction = i;
                curFn = a[1];
                if (curFn == f.entryFn)
                    f.entryFnAt = i;
                inFirstBlock = false;
            }
            break;
        case kOpLabel:
            inFirstBlock = false;
            if (curFn && curFn == f.entryFn && !entryLabelSeen)
            {
                entryLabelSeen = true;
                inFirstBlock = true;
                f.entryLabelAt = i;
            }
            break;
        case kOpFunctionEnd:
            curFn = 0;
            inFirstBlock = false;
            break;
        default:
            if (curFn && curFn == f.entryFn && !entryLabelSeen && op != kOpFunctionParameter && op != kOpLine && op != kOpNoLine)
                f.oddBeforeLabel = true;
            break;
        }
        i += len;
    }
    for (const auto& p : ptrs)
        if (p.second.first == kStorageInput && p.second.second == f.v4Id && f.v4Id && !f.ptrInV4)
            f.ptrInV4 = p.first;
    for (const auto& v : inputVars)
    {
        auto p = ptrs.find(v.second);
        if (p != ptrs.end() && p->second.second == f.v4Id && f.v4Id && fragCoordDecorated.count(v.first))
        {
            f.fragCoord = v.first;
            break;
        }
    }
    if (f.fragCoord)
        f.fragCoordInIface = std::find(f.iface.begin(), f.iface.end(), f.fragCoord) != f.iface.end();
    *out = f;
    return true;
}

// ---- P1: the lens kill ----
struct Circle
{
    float cx = 0.0f, cy = 0.0f; // the centre, framebuffer pixels (FragCoord's: pixel centres at .5)
    float r2 = 0.0f;            // the radius squared (pixels, vertical)
    float invSx = 1.0f;         // 1 / the circle's width per its height (a full-frame eye: round in angle, DX11 CirclePSA's shape.x)
};
constexpr int kKillOutside = 0; // the NV twin: drawn only inside the circle
constexpr int kKillInside = 1;  // the normal twin of the complementary pair: drawn only outside it

inline bool PatchLensKill(const std::vector<uint32_t>& in, const Circle& c, int sense, std::vector<uint32_t>* out, const char** why)
{
    const char* dummy = "";
    if (!why)
        why = &dummy;
    *why = "";
    out->clear();
    Facts f;
    if (!Analyze(in, &f))
    {
        *why = f.why;
        return false;
    }
    if (f.fragmentEntries != 1)
        *why = f.fragmentEntries ? "more than one fragment entry point" : "not a fragment shader";
    else if (!f.entryFnAt || !f.entryLabelAt)
        *why = "the entry function's first block wasn't found";
    else if (f.oddBeforeLabel)
        *why = "something other than parameters before the entry function's first label";
    else if (!f.floatId || !f.v4Id)
        *why = "no float / float4 type";
    else if (!f.lastAnnotation || !f.firstFunction || f.lastAnnotation > f.firstFunction)
        *why = "no annotation section before the functions";
    else if (!std::isfinite(c.cx) || !std::isfinite(c.cy) || !std::isfinite(c.r2) || !std::isfinite(c.invSx) || !(c.r2 >= 0.0f) || !(c.invSx > 0.0f))
        *why = "the circle's numbers aren't usable";
    if (*why[0])
        return false;
    uint32_t next = f.bound;
    auto id = [&]() { return next++; };
    std::vector<uint32_t> annotations, globals, block;
    uint32_t boolId = f.boolId, ptrInV4 = f.ptrInV4, fragCoord = f.fragCoord;
    bool addIface = fragCoord && !f.fragCoordInIface;
    if (!boolId)
    {
        boolId = id();
        globals.insert(globals.end(), {Word(kOpTypeBool, 2), boolId});
    }
    if (!fragCoord)
    {
        if (!ptrInV4)
        {
            ptrInV4 = id();
            globals.insert(globals.end(), {Word(kOpTypePointer, 4), ptrInV4, kStorageInput, f.v4Id});
        }
        fragCoord = id();
        globals.insert(globals.end(), {Word(kOpVariable, 4), ptrInV4, fragCoord, kStorageInput});
        annotations.insert(annotations.end(), {Word(kOpDecorate, 4), fragCoord, kDecBuiltIn, kBuiltInFragCoord});
        addIface = true;
    }
    const uint32_t cCx = id(), cCy = id(), cR2 = id(), cInvSx = id();
    globals.insert(globals.end(), {Word(kOpConstant, 4), f.floatId, cCx, FloatBits(c.cx)});
    globals.insert(globals.end(), {Word(kOpConstant, 4), f.floatId, cCy, FloatBits(c.cy)});
    globals.insert(globals.end(), {Word(kOpConstant, 4), f.floatId, cR2, FloatBits(c.r2)});
    globals.insert(globals.end(), {Word(kOpConstant, 4), f.floatId, cInvSx, FloatBits(c.invSx)});
    const uint32_t lE = id(), fc = id(), x = id(), y = id(), dx0 = id(), dx = id(), dy = id(), dxx = id(), dyy = id(), d2 = id(), k = id(), lK = id();
    for (uint32_t t : {dx0, dx, dy, dxx, dyy, d2})
        annotations.insert(annotations.end(), {Word(kOpDecorate, 3), t, kDecNoContraction});
    const uint32_t l0 = in[f.entryLabelAt + 1]; // the old first block: now the selection's merge block
    block.insert(block.end(), {Word(kOpLabel, 2), lE});
    for (size_t v : f.firstBlockVars) // (function-scope variables belong to the first block)
        block.insert(block.end(), in.begin() + v, in.begin() + v + Len(in[v]));
    block.insert(block.end(), {Word(kOpLoad, 4), f.v4Id, fc, fragCoord});
    block.insert(block.end(), {Word(kOpCompositeExtract, 5), f.floatId, x, fc, 0u});
    block.insert(block.end(), {Word(kOpCompositeExtract, 5), f.floatId, y, fc, 1u});
    block.insert(block.end(), {Word(kOpFSub, 5), f.floatId, dx0, x, cCx});
    block.insert(block.end(), {Word(kOpFMul, 5), f.floatId, dx, dx0, cInvSx});
    block.insert(block.end(), {Word(kOpFSub, 5), f.floatId, dy, y, cCy});
    block.insert(block.end(), {Word(kOpFMul, 5), f.floatId, dxx, dx, dx});
    block.insert(block.end(), {Word(kOpFMul, 5), f.floatId, dyy, dy, dy});
    block.insert(block.end(), {Word(kOpFAdd, 5), f.floatId, d2, dxx, dyy});
    block.insert(block.end(), {Word(sense == kKillInside ? kOpFOrdLessThan : kOpFOrdGreaterThanEqual, 5), boolId, k, d2, cR2});
    block.insert(block.end(), {Word(kOpSelectionMerge, 3), l0, 0u});
    block.insert(block.end(), {Word(kOpBranchConditional, 4), k, lK, l0});
    block.insert(block.end(), {Word(kOpLabel, 2), lK});
    block.push_back(Word(kOpKill, 1));
    std::vector<uint32_t>& o = *out;
    o.reserve(in.size() + annotations.size() + globals.size() + block.size() + 2);
    o.insert(o.end(), in.begin(), in.begin() + 5);
    size_t nextVar = 0;
    for (size_t i = 5; i < in.size();)
    {
        const uint32_t len = Len(in[i]);
        if (i == f.lastAnnotation)
            o.insert(o.end(), annotations.begin(), annotations.end());
        if (i == f.firstFunction)
            o.insert(o.end(), globals.begin(), globals.end());
        if (i == f.entryLabelAt)
            o.insert(o.end(), block.begin(), block.end()); // (then the old first label, as it was)
        if (nextVar < f.firstBlockVars.size() && i == f.firstBlockVars[nextVar])
        {
            ++nextVar; // (moved into the new first block)
            i += len;
            continue;
        }
        if (i == f.entryPoint && addIface)
        {
            o.push_back(Word(Op(in[i]), len + 1));
            o.insert(o.end(), in.begin() + i + 1, in.begin() + i + len);
            o.push_back(fragCoord);
            i += len;
            continue;
        }
        o.insert(o.end(), in.begin() + i, in.begin() + i + len);
        i += len;
    }
    o[3] = next;
    // the check: the module walks, its fragment entry's first block is the new one, FragCoord is found and in the interface
    Facts g;
    if (!Analyze(o, &g) || g.fragmentEntries != 1 || !g.entryLabelAt || o[g.entryLabelAt + 1] != lE || g.fragCoord != fragCoord ||
        !g.fragCoordInIface || g.firstBlockVars.size() != f.firstBlockVars.size())
    {
        *why = "the patched module didn't check out";
        o.clear();
        return false;
    }
    return true;
}

// ---- P2: the thermal look ----
constexpr int kThermalWhite = 1, kThermalBlack = 2; // settings::kThermalMode's values

struct ThermalSites
{
    const char* why = "";
    size_t site1 = 0, site2 = 0; // the two OpBranchConditional instructions
    uint32_t cond1 = 0;
};

inline bool FindThermalSites(const std::vector<uint32_t>& w, ThermalSites* out)
{
    ThermalSites s;
    if (w.size() < 5 || w[0] != kMagic)
    {
        s.why = "not SPIR-V";
        *out = s;
        return false;
    }
    std::unordered_set<uint32_t> frameVars, blendVars, intTypes, floatTypes;
    std::unordered_map<uint32_t, uint32_t> intVal, floatBits;
    std::unordered_set<uint32_t> nulls;
    std::unordered_set<uint32_t> p1, p2, l1, l2, c1, c2;
    struct Site
    {
        size_t at;
        uint32_t block, cond, t, f, merge;
    };
    std::vector<Site> sites1, sites2;
    std::unordered_map<uint32_t, std::vector<uint32_t>> succ;
    std::unordered_set<uint32_t> oneMinusBlocks; // blocks with an OpFSub (1.0, x)
    uint32_t cur = 0, lastMerge = 0;
    size_t lastMergeAt = 0;
    auto zero = [&](uint32_t id) { return (intVal.count(id) && intVal[id] == 0) || (floatBits.count(id) && (floatBits[id] & 0x7FFFFFFFu) == 0) || nulls.count(id); };
    for (size_t i = 5; i < w.size();)
    {
        const uint32_t op = Op(w[i]), len = Len(w[i]);
        if (!len || i + len > w.size())
        {
            s.why = "a bad instruction length";
            *out = s;
            return false;
        }
        const uint32_t* a = w.data() + i + 1;
        switch (op)
        {
        case kOpName:
            if (len >= 3)
            {
                uint32_t used = 0;
                const std::string n = StringAt(a + 1, len - 2, &used);
                if (n == "cb_g_Frame")
                    frameVars.insert(a[0]);
                else if (n == "cb_g_BlendingConsts")
                    blendVars.insert(a[0]);
            }
            break;
        case kOpTypeInt:
            if (len >= 4 && a[1] == 32)
                intTypes.insert(a[0]);
            break;
        case kOpTypeFloat:
            if (len >= 3 && a[1] == 32)
                floatTypes.insert(a[0]);
            break;
        case kOpConstant:
            if (len == 4 && intTypes.count(a[0]))
                intVal[a[1]] = a[2];
            else if (len == 4 && floatTypes.count(a[0]))
                floatBits[a[1]] = a[2];
            break;
        case kOpConstantNull:
            if (len >= 3)
                nulls.insert(a[1]);
            break;
        case kOpAccessChain:
        case kOpInBoundsAccessChain:
            if (len >= 4)
            {
                std::vector<uint32_t> idx;
                bool known = true;
                for (uint32_t k = 3; k < len - 1; ++k)
                {
                    auto it = intVal.find(a[k]);
                    if (it == intVal.end())
                    {
                        known = false;
                        break;
                    }
                    idx.push_back(it->second);
                }
                if (known && frameVars.count(a[2]) && idx == std::vector<uint32_t>{0u, 27u})
                    p1.insert(a[1]);
                if (known && blendVars.count(a[2]) && idx == std::vector<uint32_t>{0u, 2u, 1u})
                    p2.insert(a[1]);
            }
            break;
        case kOpLoad:
            if (len >= 4)
            {
                if (p1.count(a[2]))
                    l1.insert(a[1]);
                if (p2.count(a[2]))
                    l2.insert(a[1]);
            }
            break;
        case kOpINotEqual:
        case kOpFOrdNotEqual:
        case kOpFUnordNotEqual:
            if (len >= 5)
            {
                if ((l1.count(a[2]) && zero(a[3])) || (l1.count(a[3]) && zero(a[2])))
                    c1.insert(a[1]);
                if ((l2.count(a[2]) && zero(a[3])) || (l2.count(a[3]) && zero(a[2])))
                    c2.insert(a[1]);
            }
            break;
        case kOpFSub:
            if (len >= 5 && floatBits.count(a[2]) && BitsFloat(floatBits[a[2]]) == 1.0f && cur)
                oneMinusBlocks.insert(cur);
            break;
        case kOpLabel:
            cur = a[0];
            break;
        case kOpSelectionMerge:
            lastMerge = a[0];
            lastMergeAt = i + len;
            break;
        case kOpBranch:
            succ[cur] = {a[0]};
            break;
        case kOpBranchConditional:
            if (len >= 4)
            {
                succ[cur] = {a[1], a[2]};
                const uint32_t merge = lastMergeAt == i ? lastMerge : 0; // (its OpSelectionMerge right before it)
                if (c1.count(a[0]))
                    sites1.push_back(Site{i, cur, a[0], a[1], a[2], merge});
                if (c2.count(a[0]))
                    sites2.push_back(Site{i, cur, a[0], a[1], a[2], merge});
            }
            break;
        case kOpSwitch:
            if (len >= 3)
            {
                std::vector<uint32_t> t{a[1]};
                for (uint32_t k = 2; k + 1 < len - 1; k += 2) // (32-bit selectors: literal, label pairs)
                    t.push_back(a[k + 1]);
                succ[cur] = t;
            }
            break;
        default:
            break;
        }
        i += len;
    }
    if (frameVars.empty() || blendVars.empty())
        s.why = "no cb_g_Frame / cb_g_BlendingConsts";
    else if (sites1.size() != 1)
        s.why = sites1.empty() ? "no branch on cb_g_Frame[0][27] != 0" : "more than one branch on cb_g_Frame[0][27] != 0";
    else if (sites2.size() != 1)
        s.why = sites2.empty() ? "no branch on cb_g_BlendingConsts[0][2][1] != 0" : "more than one branch on cb_g_BlendingConsts[0][2][1] != 0";
    else if (!sites1[0].merge || !sites2[0].merge)
        s.why = "a branch without its OpSelectionMerge";
    else if (Len(w[sites1[0].at]) != 4 || Len(w[sites2[0].at]) != 4)
        s.why = "a branch with weights";
    if (s.why[0])
    {
        *out = s;
        return false;
    }
    // the meaning: the BlendingConsts branch inside the first branch's TRUE arm (reachable from its true target before its merge),
    // not in its FALSE arm; its own TRUE target computes 1 - x
    auto reach = [&](uint32_t from, uint32_t stop) {
        std::unordered_set<uint32_t> seen;
        std::vector<uint32_t> todo{from};
        while (!todo.empty())
        {
            const uint32_t b = todo.back();
            todo.pop_back();
            if (b == stop || !seen.insert(b).second)
                continue;
            auto it = succ.find(b);
            if (it != succ.end())
                for (uint32_t n : it->second)
                    todo.push_back(n);
        }
        return seen;
    };
    const Site& a1 = sites1[0];
    const Site& a2 = sites2[0];
    if (!reach(a1.t, a1.merge).count(a2.block))
        s.why = "the BlendingConsts branch isn't in the grey (true) arm";
    else if (reach(a1.f, a1.merge).count(a2.block))
        s.why = "the BlendingConsts branch is reachable from the palette (false) arm too";
    else if (!oneMinusBlocks.count(a2.t))
        s.why = "the BlendingConsts branch's true target doesn't compute 1 - x";
    if (s.why[0])
    {
        *out = s;
        return false;
    }
    s.site1 = a1.at;
    s.site2 = a2.at;
    s.cond1 = a1.cond;
    *out = s;
    return true;
}

inline bool PatchThermalLook(const std::vector<uint32_t>& in, int mode, std::vector<uint32_t>* out, const char** why)
{
    const char* dummy = "";
    if (!why)
        why = &dummy;
    *why = "";
    out->clear();
    if (mode != kThermalWhite && mode != kThermalBlack)
    {
        *why = "not a thermal look";
        return false;
    }
    ThermalSites s;
    if (!FindThermalSites(in, &s))
    {
        *why = s.why;
        return false;
    }
    *out = in;
    std::vector<uint32_t>& o = *out;
    std::swap(o[s.site1 + 2], o[s.site1 + 3]); // grey when the game's flag is 0
    o[s.site2 + 1] = s.cond1;                  // false in the grey arm
    if (mode == kThermalBlack)
        std::swap(o[s.site2 + 2], o[s.site2 + 3]); // false -> 1 - x
    return true;
}

// ---- reflection ----
struct Resource
{
    uint32_t set = 0, binding = 0;
    int type = -1; // a VkDescriptorType value (0 sampler, 1 combined, 2 sampled image, 3 storage image, 4 / 5 uniform / storage texel
                   // buffer, 6 uniform buffer, 7 storage buffer), -1 not recognised
    uint32_t count = 1;
};
struct Io
{
    uint32_t location = 0, comps = 0;
    bool isFloat = false;
};
struct Reflection
{
    uint32_t model = 99; // the (first) entry point's execution model
    std::string entryName;
    std::vector<Resource> resources;
    std::vector<Io> inputs, outputs; // Location-decorated (not built-ins)
};

inline bool Reflect(const std::vector<uint32_t>& w, Reflection* out)
{
    Reflection r;
    if (w.size() < 5 || w[0] != kMagic)
        return false;
    std::unordered_map<uint32_t, uint32_t> set, binding, location, intVal;
    std::unordered_set<uint32_t> block, bufferBlock, builtin, floats, ints;
    struct Type
    {
        uint32_t op = 0, a = 0, b = 0, c = 0; // image: a dim, b sampled; array: a element, b length id; vector: a component, b count; pointer: a storage, b pointee
    };
    std::unordered_map<uint32_t, Type> types;
    std::vector<std::pair<uint32_t, uint32_t>> vars; // (id, pointer type) with their storage in types
    std::unordered_map<uint32_t, uint32_t> varStorage;
    for (size_t i = 5; i < w.size();)
    {
        const uint32_t op = Op(w[i]), len = Len(w[i]);
        if (!len || i + len > w.size())
            return false;
        const uint32_t* a = w.data() + i + 1;
        switch (op)
        {
        case kOpEntryPoint:
            if (r.model == 99 && len >= 4)
            {
                r.model = a[0];
                uint32_t used = 0;
                r.entryName = StringAt(a + 2, len - 3, &used);
            }
            break;
        case kOpDecorate:
            if (len >= 3)
            {
                if (a[1] == kDecBlock)
                    block.insert(a[0]);
                else if (a[1] == kDecBufferBlock)
                    bufferBlock.insert(a[0]);
                else if (len >= 4 && a[1] == kDecDescriptorSet)
                    set[a[0]] = a[2];
                else if (len >= 4 && a[1] == kDecBinding)
                    binding[a[0]] = a[2];
                else if (len >= 4 && a[1] == kDecLocation)
                    location[a[0]] = a[2];
                else if (a[1] == kDecBuiltIn)
                    builtin.insert(a[0]);
            }
            break;
        case kOpTypeFloat:
            floats.insert(a[0]);
            types[a[0]] = Type{op};
            break;
        case kOpTypeInt:
            ints.insert(a[0]);
            types[a[0]] = Type{op};
            break;
        case kOpTypeVector:
            if (len >= 4)
                types[a[0]] = Type{op, a[1], a[2]};
            break;
        case kOpTypeImage:
            if (len >= 9)
                types[a[0]] = Type{op, a[2], a[6]};
            break;
        case kOpTypeSampler:
        case kOpTypeSampledImage:
        case kOpTypeStruct:
        case kOpTypeRuntimeArray:
            types[a[0]] = Type{op, len >= 3 ? a[1] : 0u};
            break;
        case kOpTypeArray:
            if (len >= 4)
                types[a[0]] = Type{op, a[1], a[2]};
            break;
        case kOpTypePointer:
            if (len >= 4)
                types[a[0]] = Type{op, a[1], a[2]};
            break;
        case kOpConstant:
            if (len == 4)
                intVal[a[1]] = a[2];
            break;
        case kOpVariable:
            if (len >= 4 && a[2] != 7) // (not Function storage)
            {
                vars.push_back({a[1], a[0]});
                varStorage[a[1]] = a[2];
            }
            break;
        default:
            break;
        }
        i += len;
    }
    for (const auto& v : vars)
    {
        auto pt = types.find(v.second);
        if (pt == types.end() || pt->second.op != kOpTypePointer)
            continue;
        const uint32_t storage = varStorage[v.first];
        uint32_t pointee = pt->second.b;
        if (set.count(v.first) && binding.count(v.first))
        {
            Resource res;
            res.set = set[v.first];
            res.binding = binding[v.first];
            auto t = types.find(pointee);
            if (t != types.end() && t->second.op == kOpTypeArray)
            {
                res.count = intVal.count(t->second.b) ? intVal[t->second.b] : 1u;
                pointee = t->second.a;
                t = types.find(pointee);
            }
            if (t != types.end())
            {
                const Type& ty = t->second;
                if (ty.op == kOpTypeSampler)
                    res.type = 0;
                else if (ty.op == kOpTypeSampledImage)
                    res.type = 1;
                else if (ty.op == kOpTypeImage)
                    res.type = ty.a == 5 ? (ty.b == 2 ? 5 : 4) : (ty.b == 2 ? 3 : 2);
                else if (ty.op == kOpTypeStruct)
                    res.type = storage == kStorageStorageBuffer || bufferBlock.count(pointee) ? 7 : 6;
            }
            r.resources.push_back(res);
        }
        else if ((storage == kStorageInput || storage == kStorageOutput) && location.count(v.first) && !builtin.count(v.first))
        {
            Io io;
            io.location = location[v.first];
            auto t = types.find(pointee);
            if (t != types.end() && t->second.op == kOpTypeVector)
            {
                io.comps = t->second.b;
                io.isFloat = floats.count(t->second.a) != 0;
            }
            else if (t != types.end())
            {
                io.comps = 1;
                io.isFloat = t->second.op == kOpTypeFloat;
            }
            (storage == kStorageInput ? r.inputs : r.outputs).push_back(io);
        }
    }
    *out = r;
    return true;
}

inline std::string EntryName(const std::vector<uint32_t>& w)
{
    Reflection r;
    return Reflect(w, &r) ? r.entryName : std::string();
}

// Can fragment shader `stand` replace `own` in a pipeline made for `own` (its layout, its vertex shader, its render pass)? Every
// descriptor `stand` declares is declared by `own` with the same set / binding / type / count (so the pipeline layout has it and the
// game's bound sets were written for it), every input it reads `own` reads too (the vertex shader writes it), and it writes the same
// Location-0 output. false + why when not.
inline bool CanStandIn(const std::vector<uint32_t>& stand, const std::vector<uint32_t>& own, const char** why)
{
    const char* dummy = "";
    if (!why)
        why = &dummy;
    *why = "";
    Reflection s, o;
    if (!Reflect(stand, &s) || !Reflect(own, &o))
    {
        *why = "not SPIR-V";
        return false;
    }
    if (s.model != kModelFragment || o.model != kModelFragment)
    {
        *why = "not fragment shaders";
        return false;
    }
    for (const Resource& r : s.resources)
    {
        bool found = false;
        for (const Resource& q : o.resources)
            found = found || (q.set == r.set && q.binding == r.binding && q.type == r.type && q.count == r.count);
        if (!found || r.type < 0)
        {
            *why = "a descriptor the NV shader doesn't declare (a LUT?)";
            return false;
        }
    }
    for (const Io& i : s.inputs)
    {
        bool found = false;
        for (const Io& q : o.inputs)
            found = found || (q.location == i.location && q.comps >= i.comps && q.isFloat == i.isFloat);
        if (!found)
        {
            *why = "an input the NV shader doesn't read";
            return false;
        }
    }
    bool out0 = false;
    for (const Io& q : s.outputs)
        out0 = out0 || q.location == 0;
    if (!out0 || s.outputs.size() != o.outputs.size())
    {
        *why = "different colour outputs";
        return false;
    }
    return true;
}

} // namespace bpvr::vknvg::spv
