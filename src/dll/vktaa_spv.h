#pragma once
// TAA HISTORY IN MOTION, the SPIR-V patch (vktaa.h; 2026-12-30). The game's TemporalAA_*_ps weight the current frame by
// m = pow(min(0.025 * |motion px|, 1), 0.8) (nvg.cpp's DX11 notes). In the Vulkan container (analysis\vulkan\spvtool\taascan.exe, all 18
// TemporalAA_*_ps) the 0.025 is one OpConstant %float 0x3CCCCCCD used by exactly ONE instruction, an OpFMul -- the motion weight (other
// words equal to its id are OpMemberName / OpMemberDecorate literals, not uses). The patch: a new OpConstant %float right after it, scaled
// (0.5 = history 2x longer, 0.25 = 4x), and that OpFMul's operand pointed at it; bound + 1. Anything else = not patched (why says).
// Header-only (the offline tool includes it).

#include <cstdint>
#include <cstring>
#include <vector>

namespace bpvr::vktaa::spv {

constexpr uint32_t kMotionLiteral = 0x3CCCCCCDu; // 0.025f

inline bool PatchMotion(const std::vector<uint32_t>& in, float scale, std::vector<uint32_t>* out, const char** why)
{
    const char* dummy = nullptr;
    if (!why)
        why = &dummy;
    *why = "";
    const size_t n = in.size();
    if (n < 5 || in[0] != 0x07230203u)
    {
        *why = "not SPIR-V";
        return false;
    }
    // pass 1: float types, the 0.025 constants (and where), id uses by real instructions (OpFMul counted per constant)
    std::vector<uint32_t> floatTypes;
    struct Lit
    {
        uint32_t id = 0;
        size_t at = 0;
    };
    std::vector<Lit> lits;
    for (size_t i = 5; i < n;)
    {
        const uint32_t op = in[i] & 0xFFFF, len = in[i] >> 16;
        if (!len || i + len > n)
        {
            *why = "a bad instruction length";
            return false;
        }
        if (op == 22 && len == 3 && in[i + 2] == 32)
            floatTypes.push_back(in[i + 1]);
        if (op == 43 && len == 4 && in[i + 3] == kMotionLiteral)
            for (uint32_t t : floatTypes)
                if (in[i + 1] == t)
                    lits.push_back(Lit{in[i + 2], i});
        i += len;
    }
    if (lits.size() != 1)
    {
        *why = lits.empty() ? "no 0.025 float constant" : "more than one 0.025 float constant";
        return false;
    }
    const uint32_t id = lits[0].id;
    // the uses: every instruction past the types / constants section that names the id as an operand, except the name / decoration
    // instructions (whose literals may equal it): OpName 5, OpMemberName 6, OpDecorate 71, OpMemberDecorate 72, OpString 7, OpLine 8,
    // OpExtInstImport 11, OpEntryPoint 15, OpExecutionMode 16, OpSource 3, OpSourceExtension 4, OpCapability 17, OpExtension 10
    size_t fmulAt = 0, fmulOperand = 0;
    int uses = 0;
    for (size_t i = 5; i < n;)
    {
        const uint32_t op = in[i] & 0xFFFF, len = in[i] >> 16;
        const bool meta = op == 3 || op == 4 || op == 5 || op == 6 || op == 7 || op == 8 || op == 10 || op == 11 || op == 15 || op == 16 || op == 17 ||
                          op == 71 || op == 72;
        if (!meta && i != lits[0].at)
            for (uint32_t k = 1; k < len; ++k)
                if (in[i + k] == id)
                {
                    ++uses;
                    if (op == 133 && (k == 3 || k == 4)) // OpFMul result-type result a b
                    {
                        fmulAt = i;
                        fmulOperand = k;
                    }
                }
        i += len;
    }
    if (uses != 1 || !fmulAt)
    {
        *why = uses != 1 ? "the 0.025 constant isn't used exactly once" : "its one use isn't an OpFMul";
        return false;
    }
    const uint32_t newId = in[3];
    float f = 0.025f * scale;
    uint32_t bits = 0;
    memcpy(&bits, &f, 4);
    out->clear();
    out->reserve(n + 4);
    for (size_t i = 0; i < n;)
    {
        const uint32_t len = i < 5 ? 1 : in[i] >> 16;
        for (uint32_t k = 0; k < len; ++k)
            out->push_back(in[i + k]);
        if (i == lits[0].at)
        {
            out->push_back((4u << 16) | 43u); // OpConstant %float %new bits
            out->push_back(in[i + 1]);
            out->push_back(newId);
            out->push_back(bits);
        }
        i += len;
    }
    (*out)[3] = newId + 1;
    // the OpFMul's operand: its position moved by the 4 inserted words (it lies after the constant)
    const size_t shifted = fmulAt + (fmulAt > lits[0].at ? 4 : 0) + fmulOperand;
    if (shifted >= out->size() || (*out)[shifted] != id)
    {
        *why = "the OpFMul operand moved unexpectedly";
        out->clear();
        return false;
    }
    (*out)[shifted] = newId;
    return true;
}

} // namespace bpvr::vktaa::spv
