#pragma once
// GLASS NEAR THE EYE IN THE VULKAN HOST: the SPIR-V side -- the glass shape and the patch (vkglass.h). Its own header so the offline
// check (analysis\vulkan\spvtool\glasstest.cpp) runs the very code the DLL does. No Vulkan or D3D calls.
// (2026-12-30, second version, after the first live run: "I don't think glass was affected at all". DX11's log names the game's glass:
// most windscreen / lens glass writes TWO colour outputs blended dual-source -- RT0 (ONE, SRC1_COLOR): o0 added, the scene times o1, a
// transmittance -- which the first version refused as "not exactly one output". In SPIR-V the second is Location 0 Index 1. A glass
// shader may also write a depth-type second target at Location 1 (DX11's "o1 depth"), left as it is, as DX11 does.)
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bpvr::vkglass::spv {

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

struct Shape
{
    bool ok = false;   // a fragment shader writing a float4 colour at Location 0 (Index 0), stored at least once
    bool dual = false; // it also writes a float4 at Location 0 Index 1 (dual-source: the transmittance)
    bool lit = false;  // reads the clustered lights (set 1 binding 100 or set 0 binding 12 -- DX11's t100 / cb12)
    const char* why = "";
};

// The words a patch needs, found by walking the module once. Ids 0 = not present.
struct Walk
{
    uint32_t bound = 0;
    size_t entry = 0;          // the OpEntryPoint (Fragment) instruction's word index
    size_t firstFunction = 0;  // where the globals end
    size_t lastAnnotation = 0; // the word index after the last annotation instruction (0 = none)
    uint32_t floatId = 0, v4Id = 0, boolId = 0, ptrInV4 = 0, ptrOutV4 = 0;
    uint32_t fragCoord = 0; // the FragCoord built-in input variable
    uint32_t out0 = 0;      // Location 0 (Index 0) output
    uint32_t out1 = 0;      // Location 0 Index 1 output (dual source)
    bool out0V4 = false, out1V4 = false;
    std::vector<size_t> stores0, stores1; // OpStore to out0 / out1
    int otherOutputs = 0;                 // outputs at a Location other than 0 (DX11's glass: at most one, at 1 -- its depth-type o1)
    bool otherAt1 = true;
    bool fragment = false;
    bool lit = false;
};

inline bool WalkModule(const uint32_t* w, size_t n, Walk* out)
{
    if (n < 5 || w[0] != kMagic)
        return false;
    Walk k;
    k.bound = w[3];
    std::unordered_map<uint32_t, int> loc, index, builtin, set, binding;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> vars; // id -> (pointer type, storage)
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> ptrs; // pointer type id -> (storage, pointee)
    for (size_t i = 5; i < n;)
    {
        const uint32_t op = Op(w[i]), len = Len(w[i]);
        if (!len || i + len > n)
            return false;
        const uint32_t* a = w + i + 1;
        switch (op)
        {
        case 15: // OpEntryPoint model id name... interface
            if (len >= 3 && a[0] == 4 && !k.entry)
            {
                k.entry = i;
                k.fragment = true;
            }
            break;
        case 71: // OpDecorate target decoration ...
            if (len >= 4)
            {
                if (a[1] == 30)
                    loc[a[0]] = static_cast<int>(a[2]);
                else if (a[1] == 32)
                    index[a[0]] = static_cast<int>(a[2]);
                else if (a[1] == 11)
                    builtin[a[0]] = static_cast<int>(a[2]);
                else if (a[1] == 34)
                    set[a[0]] = static_cast<int>(a[2]);
                else if (a[1] == 33)
                    binding[a[0]] = static_cast<int>(a[2]);
            }
            k.lastAnnotation = i + len;
            break;
        case 72:   // OpMemberDecorate
        case 73:   // OpDecorationGroup
        case 74:   // OpGroupDecorate
        case 75:   // OpGroupMemberDecorate
        case 332:  // OpDecorateId
        case 5632: // OpDecorateString
        case 5633: // OpMemberDecorateString
            k.lastAnnotation = i + len;
            break;
        case 20: // OpTypeBool
            if (!k.boolId)
                k.boolId = a[0];
            break;
        case 22: // OpTypeFloat result width
            if (len >= 3 && a[1] == 32 && !k.floatId)
                k.floatId = a[0];
            break;
        case 23: // OpTypeVector result component count
            if (len >= 4 && k.floatId && a[1] == k.floatId && a[2] == 4 && !k.v4Id)
                k.v4Id = a[0];
            break;
        case 32: // OpTypePointer result storage type
            if (len >= 4)
                ptrs[a[0]] = {a[1], a[2]};
            break;
        case 59: // OpVariable type result storage
            if (len >= 4)
                vars[a[1]] = {a[0], a[2]};
            break;
        case 54: // OpFunction
            if (!k.firstFunction)
                k.firstFunction = i;
            break;
        default:
            break;
        }
        i += len;
    }
    if (!k.fragment || !k.firstFunction || !k.floatId || !k.v4Id || !k.lastAnnotation)
    {
        *out = k;
        return true;
    }
    for (const auto& p : ptrs)
    {
        if (p.second.second != k.v4Id)
            continue;
        if (p.second.first == 1 && !k.ptrInV4)
            k.ptrInV4 = p.first;
        if (p.second.first == 3 && !k.ptrOutV4)
            k.ptrOutV4 = p.first;
    }
    for (const auto& v : vars)
    {
        const uint32_t id = v.first, storage = v.second.second;
        if (storage == 3 && loc.count(id) && loc[id] != 0) // Output at another Location
        {
            ++k.otherOutputs;
            k.otherAt1 = k.otherAt1 && loc[id] == 1;
        }
        if (storage == 3 && loc.count(id) && loc[id] == 0) // Output, Location 0
        {
            const bool v4 = k.ptrOutV4 && v.second.first == k.ptrOutV4;
            if (index.count(id) && index[id] == 1)
            {
                k.out1 = id;
                k.out1V4 = v4;
            }
            else
            {
                k.out0 = id;
                k.out0V4 = v4;
            }
        }
        if (storage == 1 && builtin.count(id) && builtin[id] == 15) // Input FragCoord
            k.fragCoord = id;
        if (set.count(id) && binding.count(id) && ((set[id] == 1 && binding[id] == 100) || (set[id] == 0 && binding[id] == 12)))
            k.lit = true;
    }
    for (size_t i = k.firstFunction; i < n;)
    {
        const uint32_t op = Op(w[i]), len = Len(w[i]);
        if (op == 62 && len >= 3) // OpStore pointer object
        {
            if (k.out0 && w[i + 1] == k.out0)
                k.stores0.push_back(i);
            else if (k.out1 && w[i + 1] == k.out1)
                k.stores1.push_back(i);
        }
        i += len;
    }
    *out = k;
    return true;
}

inline Shape ShapeOf(const Walk& k)
{
    Shape s;
    s.lit = k.lit;
    s.dual = k.out1 != 0;
    if (!k.fragment)
        s.why = "not a fragment shader";
    else if (!k.out0)
        s.why = "no colour output at Location 0";
    else if (k.otherOutputs > 1 || !k.otherAt1 || (k.otherOutputs == 1 && k.out1))
        s.why = "more colour outputs than glass writes"; // (DX11's shape: SV_Target0, or SV_Target0 + SV_Target1)
    else if (!k.out0V4 || (k.out1 && !k.out1V4))
        s.why = "an output isn't a float4";
    else if (k.stores0.empty())
        s.why = "no store to the output";
    else
        s.ok = true;
    return s;
}

// How the patch scales: 0 the colour whole (premultiplied / additive), 1 its alpha only (straight alpha), 2 dual source (the colour
// whole, the transmittance's rgb toward 1 = clear: t' = 1 + (t - 1) f, its alpha kept).
enum Kind
{
    kWhole = 0,
    kAlphaOnly = 1,
    kDual = 2,
};

// The patched module: before each store to a scaled output, f = keep + (1 - keep) * saturate((1 / FragCoord.w - dist) * 10). FragCoord
// added (with its pointer type, decoration and interface entry) when missing.
inline bool Patch(const std::vector<uint32_t>& in, float dist, float keep, int kind, std::vector<uint32_t>* out)
{
    Walk k;
    if (!WalkModule(in.data(), in.size(), &k) || !ShapeOf(k).ok)
        return false;
    if ((kind == kDual) != (k.out1 != 0))
        return false; // (a dual-source blend needs the shader's Index 1 output, and the other way round)
    uint32_t next = k.bound;
    auto id = [&]() { return next++; };
    std::vector<uint32_t> annotations, globals;
    uint32_t boolId = k.boolId, ptrInV4 = k.ptrInV4, fragCoord = k.fragCoord;
    if (!boolId)
    {
        boolId = id();
        globals.insert(globals.end(), {Word(20, 2), boolId});
    }
    bool newFragCoord = false;
    if (!fragCoord)
    {
        if (!ptrInV4)
        {
            ptrInV4 = id();
            globals.insert(globals.end(), {Word(32, 4), ptrInV4, 1u, k.v4Id});
        }
        fragCoord = id();
        globals.insert(globals.end(), {Word(59, 4), ptrInV4, fragCoord, 1u});
        annotations.insert(annotations.end(), {Word(71, 4), fragCoord, 11u, 15u}); // OpDecorate FragCoord BuiltIn FragCoord
        newFragCoord = true;
    }
    const uint32_t c0 = id(), c1 = id(), cDist = id(), cInvEdge = id(), cKeep = id(), cOneMinusKeep = id(), c1v4 = id();
    globals.insert(globals.end(), {Word(43, 4), k.floatId, c0, FloatBits(0.0f)});
    globals.insert(globals.end(), {Word(43, 4), k.floatId, c1, FloatBits(1.0f)});
    globals.insert(globals.end(), {Word(43, 4), k.floatId, cDist, FloatBits(dist)});
    globals.insert(globals.end(), {Word(43, 4), k.floatId, cInvEdge, FloatBits(10.0f)});
    globals.insert(globals.end(), {Word(43, 4), k.floatId, cKeep, FloatBits(keep)});
    globals.insert(globals.end(), {Word(43, 4), k.floatId, cOneMinusKeep, FloatBits(1.0f - keep)});
    globals.insert(globals.end(), {Word(44, 7), k.v4Id, c1v4, c1, c1, c1, c1}); // OpConstantComposite (1, 1, 1, 1)
    std::vector<uint32_t>& o = *out;
    o.clear();
    o.reserve(in.size() + 96 + (k.stores0.size() + k.stores1.size()) * 64);
    // f, computed where it is needed (a store's block: no dominance question across blocks)
    auto emitF = [&]() {
        const uint32_t fc = id(), wv = id(), depth = id(), t0 = id(), t1 = id(), lt = id(), t2 = id(), gt = id(), s = id(), t3 = id(), f = id();
        o.insert(o.end(), {Word(61, 4), k.v4Id, fc, fragCoord});            // OpLoad
        o.insert(o.end(), {Word(81, 5), k.floatId, wv, fc, 3u});             // OpCompositeExtract .w
        o.insert(o.end(), {Word(136, 5), k.floatId, depth, c1, wv});        // OpFDiv 1 / w
        o.insert(o.end(), {Word(131, 5), k.floatId, t0, depth, cDist});     // OpFSub
        o.insert(o.end(), {Word(133, 5), k.floatId, t1, t0, cInvEdge});     // OpFMul
        o.insert(o.end(), {Word(184, 5), boolId, lt, t1, c0});              // OpFOrdLessThan
        o.insert(o.end(), {Word(169, 6), k.floatId, t2, lt, c0, t1});       // OpSelect
        o.insert(o.end(), {Word(186, 5), boolId, gt, t2, c1});              // OpFOrdGreaterThan
        o.insert(o.end(), {Word(169, 6), k.floatId, s, gt, c1, t2});        // OpSelect
        o.insert(o.end(), {Word(133, 5), k.floatId, t3, cOneMinusKeep, s}); // OpFMul
        o.insert(o.end(), {Word(129, 5), k.floatId, f, cKeep, t3});         // OpFAdd
        return f;
    };
    size_t s0 = 0, s1 = 0;
    for (size_t i = 0; i < in.size();)
    {
        if (i < 5)
        {
            o.push_back(in[i]);
            ++i;
            continue;
        }
        if (i == k.lastAnnotation)
            o.insert(o.end(), annotations.begin(), annotations.end());
        if (i == k.firstFunction)
            o.insert(o.end(), globals.begin(), globals.end());
        const uint32_t len = Len(in[i]);
        if (i == k.entry && newFragCoord)
        {
            o.push_back(Word(Op(in[i]), len + 1));
            o.insert(o.end(), in.begin() + i + 1, in.begin() + i + len);
            o.push_back(fragCoord);
            i += len;
            continue;
        }
        const bool at0 = s0 < k.stores0.size() && i == k.stores0[s0];
        const bool at1 = s1 < k.stores1.size() && i == k.stores1[s1];
        if (at0 || at1)
        {
            if (at0)
                ++s0;
            else
                ++s1;
            const uint32_t value = in[i + 2];
            const uint32_t f = emitF();
            uint32_t result = 0;
            if (at1) // the transmittance (dual source): rgb toward 1 by f, alpha kept
            {
                const uint32_t d = id(), m = id(), r = id(), a = id();
                result = id();
                o.insert(o.end(), {Word(131, 5), k.v4Id, d, value, c1v4});      // OpFSub t - 1
                o.insert(o.end(), {Word(142, 5), k.v4Id, m, d, f});             // OpVectorTimesScalar
                o.insert(o.end(), {Word(129, 5), k.v4Id, r, c1v4, m});          // OpFAdd 1 + ...
                o.insert(o.end(), {Word(81, 5), k.floatId, a, value, 3u});      // OpCompositeExtract .w
                o.insert(o.end(), {Word(82, 6), k.v4Id, result, a, r, 3u});     // OpCompositeInsert .w back
            }
            else if (kind == kAlphaOnly)
            {
                const uint32_t a = id(), na = id();
                result = id();
                o.insert(o.end(), {Word(81, 5), k.floatId, a, value, 3u});      // OpCompositeExtract .w
                o.insert(o.end(), {Word(133, 5), k.floatId, na, a, f});         // OpFMul
                o.insert(o.end(), {Word(82, 6), k.v4Id, result, na, value, 3u}); // OpCompositeInsert
            }
            else
            {
                result = id();
                o.insert(o.end(), {Word(142, 5), k.v4Id, result, value, f});    // OpVectorTimesScalar
            }
            o.push_back(Word(62, len));
            o.push_back(in[i + 1]);
            o.push_back(result);
            for (uint32_t extra = 3; extra < len; ++extra) // (memory access operands, if any)
                o.push_back(in[i + extra]);
            i += len;
            continue;
        }
        o.insert(o.end(), in.begin() + i, in.begin() + i + len);
        i += len;
    }
    o[3] = next; // the new bound
    Walk check;
    return WalkModule(o.data(), o.size(), &check) && ShapeOf(check).ok && check.stores0.size() == k.stores0.size() &&
           check.stores1.size() == k.stores1.size() && check.fragCoord != 0;
}

} // namespace bpvr::vkglass::spv
