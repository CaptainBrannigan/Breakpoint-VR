#include "dxbc.h"

#include <windows.h>

#include <cstring>

// DXBC SHADER BYTECODE READING (dxbc.h; 2026-12-18). Why: VRS: ALPHA-TESTED AT FULL RATE (vrs.cpp) has to know which of the
// game's pixel shaders discard or write depth / coverage, and TAA HISTORY IN MOTION (nvg.cpp) where the TAA's 0.025 motion
// literal is, both from the bytecode the game hands to CreatePixelShader -- and (2026-12-18) the PREVIOUS-CAMERA SHADER SCAN
// (nvg.cpp) which vertex / pixel / compute shaders read cb_g_Pass's previous camera (READS CB ROWS, below). What:
//  - the container: "DXBC", a 16-byte checksum, version, total size (@24), chunk count (@28), the chunk offsets (@32); each
//    chunk = FourCC, size, data. The program chunk SHEX (SM5) / SHDR (SM4): a version token, a length token (dwords, both
//    included), then the instructions;
//  - an instruction: opcode = token & 0x7FF, length in dwords = (token >> 24) & 0x7F (the opcode token included) -- except
//    custom data (opcode 0x35: immediate constant buffers, comments) and the D3D11 declarations whose length field is 0
//    (function tables, interfaces), whose length is the next dword. Bit 31 = extended opcode tokens follow (inside the
//    length: they never change it);
//  - an operand (instructions only; declarations and custom data are skipped whole): token bits 0-1 the component count (0 /
//    1 / 4 / N), 12-19 its type (4 = a 32-bit immediate, 5 = 64-bit), 20-21 the index dimension, 22-30 three 3-bit index
//    representations (0 imm32, 1 imm64, 2 relative = another operand, 3 imm32 + relative, 4 imm64 + relative), bit 31 extended
//    operand tokens follow. An immediate's values follow its token (and extended tokens) directly; interface_call (opcode
//    120) has its function index dword before its operand.
//  - discard_z / discard_nz = opcode 13. Depth / coverage outputs: dcl_output (opcode 101) of operand type 12 (oDepth), 38
//    (oDepthGE), 39 (oDepthLE), 15 (oMask); or an output signature element (OSGN: 24-byte elements, the system value @+8;
//    OSG5 28 / OSG1 32 bytes, @+12) with D3D_NAME_DEPTH 65, COVERAGE 66, DEPTH_GREATER_EQUAL 67, DEPTH_LESS_EQUAL 68.
// How verified: a test build of this file (scratchpad, not shipped) over analysis\shaders_all (every engine pixel shader
// with its disassembly) and the 600 saved material shaders in bpvr_thermal\ -- see FUNCTION_MAP.md "Stereo clarity".

namespace bpvr::dxbc {
namespace {

constexpr uint32_t kCustomData = 0x35, kDiscard = 13, kDclOutput = 101, kInterfaceCall = 120;

uint32_t U32(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

// The program's tokens (read through memcpy: the game's buffer needn't be 4-byte aligned).
struct Program
{
    const uint8_t* d = nullptr; // the chunk's data: token 0 = the version
    size_t count = 0;           // tokens, the two header tokens included
    uint32_t At(size_t i) const { return U32(d + 4 * i); }
};

// The chunk with this FourCC (data, size); false = none or a malformed container.
bool Chunk(const uint8_t* b, size_t size, const char* fourcc, const uint8_t** data, uint32_t* dataSize)
{
    if (!b || size < 32 || memcmp(b, "DXBC", 4) != 0)
        return false;
    const uint32_t total = U32(b + 24);
    if (total < 32 || total > size)
        return false;
    const uint32_t chunks = U32(b + 28);
    if (chunks > 64 || 32ull + 4ull * chunks > total)
        return false;
    for (uint32_t i = 0; i < chunks; ++i)
    {
        const uint32_t off = U32(b + 32 + 4 * i);
        if (off + 8ull > total)
            return false;
        const uint32_t sz = U32(b + off + 4);
        if (off + 8ull + sz > total)
            return false;
        if (memcmp(b + off, fourcc, 4) == 0)
        {
            *data = b + off + 8;
            *dataSize = sz;
            return true;
        }
    }
    return false;
}

bool ProgramOf(const uint8_t* b, size_t size, Program* p)
{
    const uint8_t* d = nullptr;
    uint32_t sz = 0;
    if (!Chunk(b, size, "SHEX", &d, &sz) && !Chunk(b, size, "SHDR", &d, &sz))
        return false;
    if (sz < 8)
        return false;
    const size_t len = U32(d + 4), have = sz / 4;
    p->d = d;
    p->count = len < have ? len : have;
    return p->count >= 2;
}

// The instruction at token i: its opcode and length (dwords); false = malformed.
bool Instruction(const Program& p, size_t i, uint32_t* op, size_t* len)
{
    const uint32_t tok = p.At(i);
    *op = tok & 0x7FF;
    *len = (tok >> 24) & 0x7F;
    if (*op == kCustomData || *len == 0)
    {
        if (i + 1 >= p.count)
            return false;
        *len = p.At(i + 1);
    }
    return *len != 0 && i + *len <= p.count;
}

bool IsDeclaration(uint32_t op)
{
    return op == kCustomData || (op >= 88 && op <= 106) /* D3D10 dcl_* */ || (op >= 113 && op <= 116) /* hs phases */ ||
           (op >= 143 && op <= 162) /* D3D11 dcl_* */ || op == 206 /* dcl_gs_instance_count */;
}

struct Hits
{
    uint32_t value = 0;
    size_t* offsets = nullptr;
    int cap = 0, count = 0;
    size_t base = 0; // the program chunk's byte offset in the bytecode
};

// One operand at *i (with its extended tokens and indices), never past end.
bool Operand(const Program& p, size_t end, size_t* i, Hits* h, int depth)
{
    if (depth > 4 || *i >= end)
        return false;
    const uint32_t tok = p.At((*i)++);
    for (bool ext = (tok >> 31) != 0; ext;)
    {
        if (*i >= end)
            return false;
        ext = (p.At((*i)++) >> 31) != 0;
    }
    const uint32_t comps = tok & 3, type = (tok >> 12) & 0xFF, dim = (tok >> 20) & 3;
    if (type == 4 || type == 5)
    {
        if (comps == 3)
            return false;
        size_t n = comps == 0 ? 0 : comps == 1 ? 1 : 4;
        if (type == 5)
            n *= 2;
        if (*i + n > end)
            return false;
        if (type == 4)
            for (size_t k = 0; k < n; ++k)
                if (p.At(*i + k) == h->value)
                {
                    if (h->offsets && h->count < h->cap)
                        h->offsets[h->count] = h->base + 4 * (*i + k);
                    ++h->count;
                }
        *i += n;
        return true;
    }
    for (uint32_t k = 0; k < dim; ++k)
    {
        const uint32_t rep = (tok >> (22 + 3 * k)) & 7;
        if (rep == 0 || rep == 3)
            *i += 1;
        else if (rep == 1 || rep == 4)
            *i += 2;
        else if (rep != 2)
            return false;
        if (*i > end)
            return false;
        if (rep >= 2 && !Operand(p, end, i, h, depth + 1))
            return false;
    }
    return true;
}

int FindImmediateRaw(const uint8_t* b, size_t size, uint32_t value, size_t* offsets, int cap)
{
    Program p;
    if (!ProgramOf(b, size, &p))
        return -1;
    Hits h;
    h.value = value;
    h.offsets = offsets;
    h.cap = cap;
    h.base = static_cast<size_t>(p.d - b);
    for (size_t i = 2; i < p.count;)
    {
        uint32_t op = 0;
        size_t len = 0;
        if (!Instruction(p, i, &op, &len))
            return -1;
        if (!IsDeclaration(op))
        {
            const size_t end = i + len;
            size_t j = i + 1;
            for (bool ext = (p.At(i) >> 31) != 0; ext;) // (extended opcode tokens)
            {
                if (j >= end)
                    return -1;
                ext = (p.At(j++) >> 31) != 0;
            }
            if (op == kInterfaceCall)
                ++j; // (the function index)
            while (j < end)
                if (!Operand(p, end, &j, &h, 0))
                    return -1;
            if (j != end)
                return -1;
        }
        i += len;
    }
    return h.count;
}

// The output signature's system values: depth / coverage written.
void SignatureOutputs(const uint8_t* b, size_t size, PsFeatures* f)
{
    struct Kind
    {
        const char* fourcc;
        uint32_t stride, sysvalAt;
    };
    static const Kind kKinds[3] = {{"OSGN", 24, 8}, {"OSG5", 28, 12}, {"OSG1", 32, 12}};
    for (const Kind& k : kKinds)
    {
        const uint8_t* d = nullptr;
        uint32_t sz = 0;
        if (!Chunk(b, size, k.fourcc, &d, &sz) || sz < 8)
            continue;
        const uint32_t n = U32(d);
        for (uint32_t e = 0; e < n && 8ull + (e + 1ull) * k.stride <= sz; ++e)
        {
            const uint32_t sv = U32(d + 8 + e * k.stride + k.sysvalAt);
            if (sv == 65 || sv == 67 || sv == 68)
                f->depthOut = true;
            else if (sv == 66)
                f->coverageOut = true;
        }
    }
}

void ReadPsRaw(const uint8_t* b, size_t size, PsFeatures* f)
{
    Program p;
    if (!ProgramOf(b, size, &p))
        return;
    for (size_t i = 2; i < p.count;)
    {
        uint32_t op = 0;
        size_t len = 0;
        if (!Instruction(p, i, &op, &len))
            return; // (parsed stays false)
        if (op == kDiscard)
            f->discard = true;
        else if (op == kDclOutput && len >= 2)
        {
            const uint32_t type = (p.At(i + 1) >> 12) & 0xFF;
            if (type == 12 || type == 38 || type == 39)
                f->depthOut = true;
            else if (type == 15)
                f->coverageOut = true;
        }
        i += len;
    }
    SignatureOutputs(b, size, f);
    f->parsed = true;
}

// READS CB ROWS (2026-12-18; diagnostic D of the AER same-eye motion vectors build -- nvg.cpp's previous-camera shader scan;
// user: "Fix them next", after "the hands and gun are a bit shimmery ... like they aren't always there" in AER with motion
// vectors ignored). What:
//  - a constant buffer operand: type 8 with two indices, the register (cb#: an immediate in SM5.0) and the row (an immediate,
//    a register, or an immediate + a register -- the immediate is then the base row of a register-indexed array);
//  - (outputs: vertex shaders) whether a value read from those rows reaches an output: one forward walk of the instructions
//    keeping, per temp register component, whether it holds such a value. Operand 0 is the destination (operands 0-1 for imul,
//    sincos, udiv, umul, uaddc, usubb, swapc; none for flow control, discard, label, nop, emit / cut, interface calls, sync);
//    a destination's written components take it when any component a source reads (its swizzle / select / mask) holds it,
//    and lose it on a write without. Branches are joined: the state at if / switch / loop is kept, else and each case start
//    again from it, endif / endswitch / endloop take the union of the ways (an if without else: of the if's end and its
//    start; nesting deeper than 8: writes stop clearing until it closes). Indexable temps (x#) by array, never cleared. Best
//    effort: outputs by register (not component), no loop fixpoint, no break / continue / ret paths, subroutines in line.
//    (Without the join -- writes inside a branch never clearing -- registers the compiler reuses inside if blocks stayed
//    marked: 464 forge vertex shaders "wrote SV_Position from the previous camera".);
//  - the output signature (OSGN 24-byte elements: name offset @0, system value @8, register @16; OSG5 28 / OSG1 32 bytes: @4,
//    @12, @20; the name offset from the chunk's data): the registers with a TEXCOORD element, and SV_Position (system value 1).
// How verified (2026-12-18, a scratch test build of this file, not shipped, cb2 rows 4, 5, 32-39, 53): the forge extraction's
// 10,512 unique vertex shaders -- 2,304 read the rows, file for file the ones the disassembly shows (1,940 + 364), every one
// into a TEXCOORD, none into SV_Position; its 7,011 pixel shaders: 0; analysis\shaders_all's 2,423 engine shaders: 148 vertex
// shaders (the disassembly's 26 + 38 + 84), 0 pixel / compute / hull / domain / geometry; nothing unreadable. The walk keeps
// ~5 KB on the stack (the open blocks' states).
constexpr uint32_t kTypeTemp = 0, kTypeOutput = 2, kTypeIndexable = 3, kTypeImm32 = 4, kTypeImm64 = 5, kTypeCb = 8;

struct Carry
{
    uint8_t temp[256] = {}; // r0-r255: the components holding a value read from the rows
    uint8_t tempHigh = 0;   // r256 and up, together (never cleared)
    void Join(const Carry& o)
    {
        for (int k = 0; k < 256; ++k)
            temp[k] = static_cast<uint8_t>(temp[k] | o.temp[k]);
        tempHigh = static_cast<uint8_t>(tempHigh | o.tempHigh);
    }
};

struct Block
{
    uint32_t op = 0;     // 31 if, 48 loop, 76 switch
    Carry entry;         // the state at its start (else / each case start again from it)
    Carry ways;          // the ways already walked (if: the if way at else; switch: the cases before), joined
    bool haveWays = false;
};

constexpr int kMaxBlocks = 8;

struct RowWalk
{
    Program p;
    uint32_t slot = 0;
    uint64_t rows[64] = {};                      // bit r: row r wanted (rows 0-4095)
    bool flow = false;                           // follow the values to the outputs
    uint32_t texcoordRegs = 0, positionRegs = 0; // output registers o0-o31 with a TEXCOORD / SV_Position element
    Carry now;                                   // the temps at this instruction
    uint64_t indexable = 0;                      // x0-x63 holding one (any element)
    bool indexableHigh = false;                  // x64 and up
    Block blocks[kMaxBlocks];                    // the open if / loop / switch blocks
    int depth = 0;                               // (how many are open, at most kMaxBlocks)
    int overflow = 0;                            // open blocks past kMaxBlocks (innermost): writes don't clear meanwhile
    CbRowReads* out = nullptr;
};

struct RowOperand
{
    uint32_t type = 0, comps = 0, mode = 0, bits = 0, dim = 0; // the token's type, component count, selection mode, bits 4-11, indices
    uint32_t imm[3] = {};                                      // each index's immediate part
    bool rel[3] = {};                                          // each index has a register part
    bool carries = false;                                      // reads the rows (itself, or through a register index)
};

bool RowWanted(const RowWalk& w, uint32_t row)
{
    return row < 4096 && ((w.rows[row >> 6] >> (row & 63)) & 1) != 0;
}

// The components a source operand reads / a destination writes (bits 0-3 = x-w).
unsigned ReadComponents(const RowOperand& o)
{
    if (o.comps == 0)
        return 0;
    if (o.comps != 2) // (one component)
        return 0xF;
    if (o.mode == 0) // (a mask)
        return (o.bits & 0xF) ? (o.bits & 0xF) : 0xF;
    if (o.mode == 1) // (a swizzle)
    {
        unsigned m = 0;
        for (int k = 0; k < 4; ++k)
            m |= 1u << ((o.bits >> (2 * k)) & 3);
        return m;
    }
    return 1u << (o.bits & 3); // (select one)
}

unsigned WriteComponents(const RowOperand& o)
{
    if (o.comps == 0)
        return 0;
    if (o.comps != 2)
        return 1;
    return o.mode == 0 ? (o.bits & 0xF) : 0xF;
}

bool RowSourceCarries(const RowWalk& w, const RowOperand& o)
{
    if (o.carries)
        return true;
    if (o.type == kTypeTemp && o.dim == 1 && !o.rel[0])
        return ((o.imm[0] < 256 ? w.now.temp[o.imm[0]] : w.now.tempHigh) & ReadComponents(o)) != 0;
    if (o.type == kTypeIndexable && o.dim >= 1 && !o.rel[0])
        return o.imm[0] < 64 ? ((w.indexable >> o.imm[0]) & 1) != 0 : w.indexableHigh;
    return false;
}

// One operand at *i (with its extended tokens and indices), never past end; the reads of the rows counted.
bool RowOperandAt(RowWalk& w, size_t end, size_t* i, RowOperand* o, int depth)
{
    if (depth > 4 || *i >= end)
        return false;
    const uint32_t tok = w.p.At((*i)++);
    for (bool ext = (tok >> 31) != 0; ext;)
    {
        if (*i >= end)
            return false;
        ext = (w.p.At((*i)++) >> 31) != 0;
    }
    o->comps = tok & 3;
    o->mode = (tok >> 2) & 3;
    o->bits = (tok >> 4) & 0xFF;
    o->type = (tok >> 12) & 0xFF;
    o->dim = (tok >> 20) & 3;
    if (o->type == kTypeImm32 || o->type == kTypeImm64)
    {
        if (o->comps == 3)
            return false;
        size_t n = o->comps == 0 ? 0 : o->comps == 1 ? 1 : 4;
        if (o->type == kTypeImm64)
            n *= 2;
        if (*i + n > end)
            return false;
        *i += n;
        o->dim = 0; // (an immediate has no indices)
        return true;
    }
    for (uint32_t k = 0; k < o->dim; ++k)
    {
        const uint32_t rep = (tok >> (22 + 3 * k)) & 7;
        if (rep == 0 || rep == 3)
        {
            if (*i >= end)
                return false;
            o->imm[k] = w.p.At((*i)++);
        }
        else if (rep == 1 || rep == 4)
        {
            if (*i + 2 > end)
                return false;
            o->imm[k] = ~0u; // (a 64-bit index: never one of the rows / registers looked at)
            *i += 2;
        }
        else if (rep != 2)
            return false;
        if (rep >= 2)
        {
            o->rel[k] = true;
            RowOperand r;
            if (!RowOperandAt(w, end, i, &r, depth + 1))
                return false;
            if (RowSourceCarries(w, r))
                o->carries = true;
        }
    }
    if (o->type == kTypeCb && o->dim == 2 && !o->rel[0] && o->imm[0] == w.slot)
    {
        if (RowWanted(w, o->imm[1]))
        {
            ++w.out->reads;
            o->carries = true;
        }
        else if (o->rel[1])
            ++w.out->dynamic;
    }
    return true;
}

bool NoDestination(uint32_t op)
{
    switch (op)
    {
    case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 13: // break(c), call(c), case, continue(c), cut, default, discard
    case 18: case 19: case 20: case 21: case 22: case 23: case 31: case 44: case 48:  // else, emit(thencut), endif, endloop, endswitch, if, label, loop
    case 58: case 62: case 63: case 76: case 117: case 118: case 119: case 120: case 190: // nop, ret(c), switch, the _stream emits / cut, interface_call, sync
        return true;
    default:
        return false;
    }
}

bool TwoDestinations(uint32_t op)
{
    return op == 38 || op == 77 || op == 78 || op == 81 || op == 132 || op == 133 || op == 142; // imul, sincos, udiv, umul, uaddc, usubb, swapc
}

// The branches (after the instruction's own operands): the state kept at a block's start, each way started again from it,
// the ways joined at its end.
void RowBlocks(RowWalk& w, uint32_t op)
{
    const bool opens = op == 31 || op == 48 || op == 76;                     // if, loop, switch
    const bool closes = op == 21 || op == 22 || op == 23;                    // endif, endloop, endswitch
    const bool way = op == 18 || op == 6 || op == 10;                        // else, case, default
    if (!opens && !closes && !way)
        return;
    if (w.overflow > 0) // (inside a block past kMaxBlocks: only its nesting followed)
    {
        if (opens)
            ++w.overflow;
        else if (closes)
            --w.overflow;
        return;
    }
    if (opens)
    {
        if (w.depth >= kMaxBlocks)
        {
            w.overflow = 1;
            return;
        }
        Block& b = w.blocks[w.depth++];
        b.op = op;
        b.entry = w.now;
        b.ways = Carry{};
        b.haveWays = false;
        return;
    }
    if (w.depth <= 0)
        return; // (unbalanced: nothing to join)
    Block& b = w.blocks[w.depth - 1];
    if (way)
    {
        if ((op == 18) != (b.op == 31) || b.op == 48) // (else only in an if, case / default only in a switch)
            return;
        if (b.haveWays)
            b.ways.Join(w.now);
        else
            b.ways = w.now;
        b.haveWays = true;
        w.now = b.entry;
        return;
    }
    // endif: the way walked last + the if way (at else) or, without else, the start; endswitch: every case + the start (no
    // case taken); endloop: the last pass + the start (no pass).
    if (b.haveWays && b.op != 48)
        w.now.Join(b.ways);
    if (!(b.op == 31 && b.haveWays))
        w.now.Join(b.entry);
    --w.depth;
}

// One instruction's operands (ops[0..n)): the values read from the rows followed into its destinations.
void RowFlow(RowWalk& w, uint32_t op, const RowOperand* ops, int n)
{
    const int dests = NoDestination(op) ? 0 : TwoDestinations(op) ? 2 : 1;
    bool carried = false;
    for (int k = dests; k < n; ++k)
        if (RowSourceCarries(w, ops[k]))
            carried = true;
    for (int k = 0; k < dests && k < n; ++k)
    {
        const RowOperand& d = ops[k];
        if (d.type == kTypeTemp && d.dim == 1 && !d.rel[0])
        {
            uint8_t& t = d.imm[0] < 256 ? w.now.temp[d.imm[0]] : w.now.tempHigh;
            const unsigned m = WriteComponents(d);
            if (carried)
                t = static_cast<uint8_t>(t | m);
            else if (w.overflow == 0 && d.imm[0] < 256)
                t = static_cast<uint8_t>(t & ~m);
        }
        else if (d.type == kTypeIndexable && carried)
        {
            if (d.dim >= 1 && !d.rel[0] && d.imm[0] < 64)
                w.indexable |= 1ull << d.imm[0];
            else
                w.indexableHigh = true;
        }
        else if (d.type == kTypeOutput && carried)
        {
            const uint32_t regs = (d.dim != 1 || d.rel[0]) ? ~0u : d.imm[0] < 32 ? 1u << d.imm[0] : 0u;
            if (regs & w.texcoordRegs)
                w.out->texcoordFrom = true;
            if (regs & w.positionRegs)
                w.out->positionFrom = true;
        }
    }
    RowBlocks(w, op);
}

// The output registers (o0-o31) with a TEXCOORD element / with SV_Position.
void OutputRegisters(const uint8_t* b, size_t size, uint32_t* texcoord, uint32_t* position)
{
    struct Kind
    {
        const char* fourcc;
        uint32_t stride, nameAt, sysvalAt, regAt;
    };
    static const Kind kKinds[3] = {{"OSGN", 24, 0, 8, 16}, {"OSG5", 28, 4, 12, 20}, {"OSG1", 32, 4, 12, 20}};
    static const char kTexcoord[] = "TEXCOORD";
    for (const Kind& k : kKinds)
    {
        const uint8_t* d = nullptr;
        uint32_t sz = 0;
        if (!Chunk(b, size, k.fourcc, &d, &sz) || sz < 8)
            continue;
        const uint32_t n = U32(d);
        for (uint32_t e = 0; e < n && 8ull + (e + 1ull) * k.stride <= sz; ++e)
        {
            const uint8_t* el = d + 8 + e * k.stride;
            const uint32_t nameAt = U32(el + k.nameAt), sv = U32(el + k.sysvalAt), reg = U32(el + k.regAt);
            if (reg >= 32)
                continue;
            if (sv == 1)
                *position |= 1u << reg;
            bool tex = nameAt + 9ull <= sz;
            for (int c = 0; tex && c < 8; ++c)
            {
                char ch = static_cast<char>(d[nameAt + c]);
                if (ch >= 'a' && ch <= 'z')
                    ch = static_cast<char>(ch - 'a' + 'A');
                tex = ch == kTexcoord[c];
            }
            if (tex && d[nameAt + 8] == 0)
                *texcoord |= 1u << reg;
        }
    }
}

void ReadRowsRaw(const uint8_t* b, size_t size, uint32_t slot, const uint32_t* rows, int rowCount, bool flow, CbRowReads* out)
{
    RowWalk w;
    if (!rows || rowCount <= 0 || !ProgramOf(b, size, &w.p))
        return;
    w.slot = slot;
    w.flow = flow;
    w.out = out;
    for (int k = 0; k < rowCount; ++k)
        if (rows[k] < 4096)
            w.rows[rows[k] >> 6] |= 1ull << (rows[k] & 63);
    if (flow)
        OutputRegisters(b, size, &w.texcoordRegs, &w.positionRegs);
    for (size_t i = 2; i < w.p.count;)
    {
        uint32_t op = 0;
        size_t len = 0;
        if (!Instruction(w.p, i, &op, &len))
            return; // (parsed stays false)
        if (!IsDeclaration(op))
        {
            const size_t end = i + len;
            size_t j = i + 1;
            for (bool ext = (w.p.At(i) >> 31) != 0; ext;) // (extended opcode tokens)
            {
                if (j >= end)
                    return;
                ext = (w.p.At(j++) >> 31) != 0;
            }
            if (op == kInterfaceCall)
                ++j; // (the function index)
            RowOperand ops[8];
            int n = 0;
            while (j < end)
            {
                RowOperand o;
                if (!RowOperandAt(w, end, &j, &o, 0))
                    return;
                if (n < 8)
                    ops[n++] = o;
            }
            if (j != end)
                return;
            if (flow)
                RowFlow(w, op, ops, n);
        }
        i += len;
    }
    out->parsed = true;
}

// CB NAME AT (2026-12-18, user: "Fix both now"; dxbc.h CbNameAt). Why: diagnostic D counted every shader reading cb2's rows as
// a cb_g_Pass reader, but a compute shader's cb2 can be any constant buffer -- its k = 0 pass (no pixel / compute shader reads
// the previous camera) failed on two compute shaders (CS 522FF70E73B43AF4 15188 B, CS B89143F39F838C22 16324 B, session
// 16:05-16:15) without saying what their cb2 is. What: the reflection chunk RDEF (absent when the shader was stripped):
// constant buffer count @0 and offset @4, resource binding count @8 and offset @12 (from the chunk's data), the target version
// @16 (minor byte, major byte); each binding 32 bytes (40 for 5.1 targets: + space and id) -- name offset @0 (from the chunk's
// data), input type @4 (0 = D3D_SIT_CBUFFER), bind point @20, bind count @24. The constant buffer whose bind range holds
// `slot`; its name is the cbuffer's. Bounds-checked against the chunk (CbNameAt runs it under a fault guard).
int CbNameRaw(const uint8_t* b, size_t size, uint32_t slot, char* name, size_t cap)
{
    const uint8_t* d = nullptr;
    uint32_t sz = 0;
    if (!Chunk(b, size, "RDEF", &d, &sz) || sz < 28)
        return -1;
    const uint32_t count = U32(d + 8), at = U32(d + 12);
    const uint32_t minor = d[16], major = d[17];
    const uint32_t stride = (major > 5 || (major == 5 && minor >= 1)) ? 40 : 32;
    if (count > 4096)
        return -1;
    for (uint32_t e = 0; e < count; ++e)
    {
        const uint64_t el = static_cast<uint64_t>(at) + static_cast<uint64_t>(e) * stride;
        if (el + 32 > sz)
            return -1;
        const uint8_t* p = d + el;
        const uint32_t nameAt = U32(p), type = U32(p + 4), bind = U32(p + 20), n = U32(p + 24);
        if (type != 0 || slot < bind || slot - bind >= (n ? n : 1u))
            continue;
        if (nameAt >= sz)
            return -1;
        size_t k = 0;
        for (; k + 1 < cap && nameAt + k < sz && d[nameAt + k]; ++k)
        {
            const uint8_t ch = d[nameAt + k];
            name[k] = ch >= 32 && ch < 127 ? static_cast<char>(ch) : '?';
        }
        name[k] = 0;
        return 1;
    }
    return 0;
}

// GLASS NEAR THE EYE (2026-12-24; dxbc.h ReadGlass / MakeGlassCopy; glass.cpp). User: "Also try to see if you can narrow down
// the glass shader for things like the optics, sunglasses, etc. If we can either hide that pass or make it more transparent we
// don't have to worry about hiding the optic mesh to see through its". Why: the optic's see-through glass is cleared today by
// its LOD 0 distance (game.cpp SCOPE GLASS), which hides too much on some optics. What (the read):
//  - signatures: ISGN 24-byte elements (system value @8, register @16, rw mask byte @21; SV_Position = 1); OSGN the same
//    layout (SV_Target: system value 0 and the name "SV_Target" in the binary signature, 64 accepted too): exactly {SV_Target0}
//    or {SV_Target0, SV_Target1}. OSG5 / OSG1 / ISG1: not handled (no candidate);
//  - declarations: dcl_temps (104), dcl_input_ps_siv (100) of SV_Position's register (its operand's mask: .w bit 7), dcl_output
//    (101) masks, dcl_resource / _raw / _structured (88 / 161 / 162) of t100 or dcl_constantbuffer (89) of cb12 = lit;
//  - instructions: every destination operand of type output (2) -- 1-D, an immediate register only (else not patchable); an
//    output anywhere else (a source, inside an index) = not patchable; `and` into o1 = the depth-type second target; ret (62)
//    kept, retc (63) / label / call / callc / interface_call = not patchable (an epilogue before every ret must end the program).
// What (the copy): the program's tokens copied with (1) SV_Position's dcl widened to .w, (2) dcl_temps + 1 (hide) / + 3 (fade)
// -- or a dcl_temps inserted before the first instruction, (3) hide: `lt rA.x, vP.wwww, l(dist)` + `discard_nz rA.x` before the
// first instruction (the pixel is dropped from every target: any blend mode); fade: the output destinations retyped to temps
// (operand type bits 12-19 -> 0, register -> the new temp; same size, masks kept) and before every ret
//    mad_sat rF.x, vP.wwww, l(10), l(-10 dist)    -> s = saturate((depth - dist) / 0.1 m)
//    mad rF.x, rF.x, l(1 - keep), l(keep)          -> f
//    mul o0.<mask>, rT0.xyzw, rF.xxxx           (kind 2, straight alpha: mov o0.<mask & xyz>, rT0.xyzw; mul o0.w, rT0.wwww, rF.xxxx)
//    (colour o1) mad rF.y, rF.x, l(-1), l(1); mad o1.<mask & xyz>, rT1.xyzw, rF.xxxx, rF.yyyy; mov o1.w, rT1.wwww
// then the program chunk's length token, its chunk size, the total size (@24), the later chunks' offsets and SV_Position's ISGN rw
// mask (.w used) put right. Tokens: lt 0x07000031, discard_nz 0x0304000D (test bit 18), mad 0x09000032 (_sat bit 13: 0x09002032),
// mul 0x07000038, mov 0x05000036, dcl_temps 0x02000068; operands temp dest mask m 0x00100002 | m << 4, temp swizzle s 0x00100006 |
// s << 4 (xxxx 0x00100006, yyyy 0x00100556, wwww 0x00100FF6, xyzw 0x00100E46), input .wwww 0x00101FF6, output dest 0x00102002 |
// m << 4, temp select .x 0x0010000A, scalar immediate 0x00004001 + value (the thermal patch's tokens decode the same way).
// How verified: offline, a scratch build of this file over the forge extraction's 7,011 material pixel shaders -- see
// FUNCTION_MAP.md "Glass near the eye".
constexpr uint32_t kOpAnd = 1, kOpCall = 4, kOpCallc = 5, kOpLabel = 44, kOpRet = 62, kOpRetc = 63, kOpDclResource = 88, kOpDclCb = 89,
                   kOpDclInputPsSiv = 100, kOpDclTemps = 104, kOpDclResRaw = 161, kOpDclResStruct = 162;
constexpr uint32_t kTypeInput = 1, kTypeResource = 7;

struct GlassOut
{
    size_t tok = 0, idx = 0; // token index of the operand token / of its register dword
    uint32_t reg = 0;
};

struct GlassWalk
{
    Program p;
    size_t progOff = 0;    // byte offset of the program chunk's data in the container
    size_t chunkHdr = 0;   // byte offset of the program chunk's header (FourCC, size)
    size_t firstInstr = 0; // token index of the first instruction (0 = none)
    size_t dclTemps = 0;   // token index of dcl_temps (0 = none)
    size_t posOperand = 0; // token index of SV_Position's dcl operand token (0 = none)
    size_t posRwAt = 0;    // byte offset of SV_Position's ISGN rw mask byte (0 = none)
    std::vector<size_t> rets;
    std::vector<GlassOut> outs;
    GlassInfo info;
};

bool GlassSignatures(const uint8_t* b, size_t size, GlassWalk* w)
{
    const uint8_t* d = nullptr;
    uint32_t sz = 0;
    if (Chunk(b, size, "ISGN", &d, &sz) && sz >= 8)
    {
        const uint32_t n = U32(d);
        for (uint32_t e = 0; e < n && 8ull + (e + 1ull) * 24 <= sz; ++e)
        {
            const uint8_t* el = d + 8 + e * 24;
            if (U32(el + 8) == 1)
            {
                w->info.posReg = static_cast<int>(U32(el + 16));
                w->posRwAt = static_cast<size_t>(el + 21 - b);
                break;
            }
        }
    }
    if (!Chunk(b, size, "OSGN", &d, &sz) || sz < 8)
        return false;
    const uint32_t n = U32(d);
    if (n < 1 || n > 2 || 8ull + n * 24ull > sz)
        return true; // (targetsOk stays false)
    unsigned regs = 0;
    static const char kTarget[] = "SV_TARGET";
    for (uint32_t e = 0; e < n; ++e)
    {
        const uint8_t* el = d + 8 + e * 24;
        const uint32_t nameAt = U32(el), sv = U32(el + 8), reg = U32(el + 16);
        // (the binary signature stores SV_Target with system value 0 -- 64 is the reflection API's -- so by its name)
        bool target = sv == 64;
        if (sv == 0 && nameAt + 10ull <= sz)
        {
            target = d[nameAt + 9] == 0;
            for (int c = 0; target && c < 9; ++c)
            {
                char ch = static_cast<char>(d[nameAt + c]);
                if (ch >= 'a' && ch <= 'z')
                    ch = static_cast<char>(ch - 'a' + 'A');
                target = ch == kTarget[c];
            }
        }
        if (!target || reg > 1)
            return true;
        regs |= 1u << reg;
    }
    w->info.targetsOk = (n == 1 && regs == 1) || (n == 2 && regs == 3);
    w->info.targets = static_cast<int>(n);
    return true;
}

// One operand at *i: its token's and first index's positions; an output operand inside an index sets *nestedOut.
struct GlassOperand
{
    size_t tok = 0, idx0 = 0;
    uint32_t type = 0, dim = 0, rep0 = 0;
};
bool GlassOperandAt(const Program& p, size_t end, size_t* i, GlassOperand* o, bool* nestedOut, int depth)
{
    if (depth > 4 || *i >= end)
        return false;
    o->tok = *i;
    const uint32_t tok = p.At((*i)++);
    for (bool ext = (tok >> 31) != 0; ext;)
    {
        if (*i >= end)
            return false;
        ext = (p.At((*i)++) >> 31) != 0;
    }
    const uint32_t comps = tok & 3;
    o->type = (tok >> 12) & 0xFF;
    o->dim = (tok >> 20) & 3;
    if (o->type == kTypeImm32 || o->type == kTypeImm64)
    {
        if (comps == 3)
            return false;
        size_t n = comps == 0 ? 0 : comps == 1 ? 1 : 4;
        if (o->type == kTypeImm64)
            n *= 2;
        if (*i + n > end)
            return false;
        *i += n;
        o->dim = 0;
        return true;
    }
    for (uint32_t k = 0; k < o->dim; ++k)
    {
        const uint32_t rep = (tok >> (22 + 3 * k)) & 7;
        if (k == 0)
        {
            o->rep0 = rep;
            o->idx0 = *i;
        }
        if (rep == 0 || rep == 3)
            *i += 1;
        else if (rep == 1 || rep == 4)
            *i += 2;
        else if (rep != 2)
            return false;
        if (*i > end)
            return false;
        if (rep >= 2)
        {
            GlassOperand r;
            if (!GlassOperandAt(p, end, i, &r, nestedOut, depth + 1))
                return false;
            if (r.type == kTypeOutput)
                *nestedOut = true;
        }
    }
    return true;
}

// A declaration's first operand: its token (and where it is) and its first index (an immediate); false = none.
bool DclOperand(const Program& p, size_t i, size_t len, uint32_t* tok, size_t* tokAt, uint32_t* index)
{
    size_t j = i + 1;
    const size_t end = i + len;
    if (j >= end)
        return false;
    *tokAt = j;
    *tok = p.At(j++);
    for (bool ext = (*tok >> 31) != 0; ext;)
    {
        if (j >= end)
            return false;
        ext = (p.At(j++) >> 31) != 0;
    }
    const uint32_t dim = (*tok >> 20) & 3, rep = (*tok >> 22) & 7;
    if (dim < 1 || rep != 0 || j >= end)
        return false;
    *index = p.At(j);
    return true;
}

void GlassWalkRaw(const uint8_t* b, size_t size, GlassWalk* w)
{
    GlassInfo& g = w->info;
    const uint8_t* d = nullptr;
    uint32_t sz = 0;
    if (!b || size < 32 || memcmp(b, "DXBC", 4) != 0)
    {
        g.why = "not a DXBC container";
        return;
    }
    g.stripped = !Chunk(b, size, "RDEF", &d, &sz);
    if (!GlassSignatures(b, size, w))
    {
        g.why = "no OSGN output signature";
        return;
    }
    if (!ProgramOf(b, size, &w->p))
    {
        g.why = "no program chunk";
        return;
    }
    w->progOff = static_cast<size_t>(w->p.d - b);
    w->chunkHdr = w->progOff - 8;
    if ((w->p.At(0) >> 16) != 0)
    {
        g.why = "not a pixel shader";
        return;
    }
    const char* bad = nullptr;
    for (size_t i = 2; i < w->p.count;)
    {
        uint32_t op = 0;
        size_t len = 0;
        if (!Instruction(w->p, i, &op, &len))
        {
            g.why = "an instruction couldn't be walked";
            return;
        }
        if (IsDeclaration(op))
        {
            uint32_t tok = 0, index = 0;
            size_t at = 0;
            if (op == kOpDclTemps && len >= 2)
            {
                w->dclTemps = i;
                g.temps = w->p.At(i + 1);
            }
            else if (op != kCustomData && DclOperand(w->p, i, len, &tok, &at, &index))
            {
                const uint32_t type = (tok >> 12) & 0xFF;
                if (op == kOpDclInputPsSiv && type == kTypeInput && g.posReg >= 0 && index == static_cast<uint32_t>(g.posReg))
                {
                    if ((tok & 3) == 2 && ((tok >> 2) & 3) == 0) // (4 components, a mask)
                    {
                        w->posOperand = at;
                        g.posDeclared = true;
                        g.posW = ((tok >> 7) & 1) != 0;
                    }
                }
                else if (op == kDclOutput && type == kTypeOutput)
                {
                    const unsigned mask = (tok & 3) == 2 && ((tok >> 2) & 3) == 0 ? (tok >> 4) & 0xF : 0xF;
                    if (index == 0)
                        g.o0Mask = mask;
                    else if (index == 1)
                        g.o1Mask = mask;
                }
                else if ((op == kOpDclResource || op == kOpDclResRaw || op == kOpDclResStruct) && type == kTypeResource && index == 100)
                    g.lit = true;
                else if (op == kOpDclCb && type == kTypeCb && index == 12)
                    g.lit = true;
            }
        }
        else
        {
            if (!w->firstInstr)
                w->firstInstr = i;
            if (op == kOpRet)
                w->rets.push_back(i);
            else if (op == kOpRetc)
                bad = "a conditional return (retc)";
            else if (op == kOpLabel || op == kOpCall || op == kOpCallc || op == kInterfaceCall)
                bad = "subroutines / interfaces";
            const size_t end = i + len;
            size_t j = i + 1;
            for (bool ext = (w->p.At(i) >> 31) != 0; ext;) // (extended opcode tokens)
            {
                if (j >= end)
                {
                    g.why = "an instruction couldn't be walked";
                    return;
                }
                ext = (w->p.At(j++) >> 31) != 0;
            }
            if (op == kInterfaceCall)
                ++j; // (the function index)
            const int dests = NoDestination(op) ? 0 : TwoDestinations(op) ? 2 : 1;
            for (int k = 0; j < end; ++k)
            {
                GlassOperand o;
                bool nested = false;
                if (!GlassOperandAt(w->p, end, &j, &o, &nested, 0))
                {
                    g.why = "an operand couldn't be walked";
                    return;
                }
                if (nested)
                    bad = "an output inside an operand's index";
                if (o.type != kTypeOutput)
                    continue;
                if (k >= dests)
                    bad = "an output read as a source";
                else if (o.dim != 1 || o.rep0 != 0)
                    bad = "an indexed output write";
                else
                {
                    GlassOut r;
                    r.tok = o.tok;
                    r.idx = o.idx0;
                    r.reg = w->p.At(o.idx0);
                    if (r.reg > 1)
                        bad = "a write to an output past o1";
                    if (r.reg == 1 && op == kOpAnd)
                        g.o1Depth = true;
                    w->outs.push_back(r);
                }
            }
            if (j != end)
            {
                g.why = "an instruction's operands don't fill it";
                return;
            }
        }
        i += len;
    }
    g.parsed = true;
    if (bad)
        g.why = bad;
    else if (!g.targetsOk)
        g.why = "outputs aren't SV_Target0 (+ SV_Target1) only";
    else if (g.posReg < 0)
        g.why = "no SV_Position input";
    else if (!g.posDeclared)
        g.why = "SV_Position not declared";
    else if (w->rets.empty() || !w->firstInstr)
        g.why = "no ret";
    else if (g.temps + 3 > 4096)
        g.why = "no temps left";
    else if (!g.o0Mask || (g.targets == 2 && !g.o1Mask))
        g.why = "an output not declared";
    else
        g.patchable = true;
}

GlassInfo ReadGlassRaw(const uint8_t* b, size_t size)
{
    GlassWalk w;
    GlassWalkRaw(b, size, &w);
    return w.info;
}

uint32_t FloatBits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

// THERMAL: COOL YOUR OWN BODY (2026-12-24; dxbc.h ReadThermalOwn / MakeThermalOwnCopy; thermalown.cpp). User: "Thermal: the
// player's own heat glow ... go ahead". Why: in thermal the player's own arms, gun and gear glow white right in front of the
// eyes. Research (offline, analysis\thermal_*: thermal_movc.csv / thermal_families.csv over the 600 collected material shaders,
// thermal_patch\ThermalOwnHeat.cs = this patch as a C# prototype, run through D3D11 CreatePixelShader and fxc /dumpbin on all
// 521 it applies to -- all created): the G-buffer material shaders write heat into albedo red through ONE
// `movc o0.<xyz>, cb1[82].zzzz, rH, rAlbedo` (cb_g_Frame m_ThermalVision @1320); the heat value comes from the material's own
// cb3, so nothing tells the player's body from anyone else's -- except the pixel's linear view depth, SV_Position.w (as GLASS
// NEAR THE EYE). What (the read): ISGN's SV_Position (system value 1: register, rw mask byte @21); dcl_temps (104), the first
// input dcl (95..100), the first dcl_output (101) and its distinct o# registers (5 / 6 = the G-buffer), SV_Position's
// dcl_input_ps_siv (100: a mask operand -- .w is bit 7); every instruction's length; the heat movc's operands walked (the heat
// operand's and the albedo operand's lengths -- extended / relative-indexed operands copied whole). Tokens (as glass's):
// mad_sat 0x09002032, mad 0x09000032, mov 0x00000036 | len << 24, mul 0x07000038; temp dest .x 0x00100012, temp mask m 0x00100002 |
// m << 4, temp select .x 0x0010000A, temp xyzw 0x00100E46, input .wwww 0x00101FF6, scalar immediate 0x00004001 + value; the
// inserted SV_Position dcl: 0x04002064 (dcl_input_ps_siv linear noperspective) 0x00101082 (v#.w) P 1 (position); dcl_temps
// 0x02000068 n.
constexpr uint32_t kOpMovc = 0x37, kHeatFlagSwizzle = 0x00208AA6u /* cb#[#].zzzz */, kHeatFlagSelect = 0x0020802Au /* cb#[#].z */;

struct ThermalWalk
{
    Program p;
    size_t progOff = 0, chunkHdr = 0;
    size_t firstInstr = 0, dclTemps = 0, posOperand = 0, firstInputDcl = 0, firstOutputDcl = 0;
    size_t posRwAt = 0; // byte offset of SV_Position's ISGN rw mask byte (0 = none)
    uint32_t temps = 0;
    std::vector<size_t> sites; // token index of each heat movc
    ThermalOwnInfo info;
};

// A heat movc's operands: the heat operand at i + 6 .. *s1End, the albedo operand *s1End .. i + len. false = doesn't fill it.
bool HeatMovcOperands(const Program& p, size_t i, size_t len, size_t* s1End)
{
    const size_t end = i + len;
    size_t j = i + 6;
    GlassOperand o;
    bool nested = false;
    if (!GlassOperandAt(p, end, &j, &o, &nested, 0))
        return false;
    *s1End = j;
    if (j >= end || !GlassOperandAt(p, end, &j, &o, &nested, 0))
        return false;
    return j == end;
}

void ThermalWalkRaw(const uint8_t* b, size_t size, ThermalWalk* w)
{
    ThermalOwnInfo& t = w->info;
    if (!b || size < 32 || memcmp(b, "DXBC", 4) != 0)
    {
        t.why = "not a DXBC container";
        return;
    }
    const uint8_t* d = nullptr;
    uint32_t sz = 0;
    if (Chunk(b, size, "ISGN", &d, &sz) && sz >= 8)
    {
        const uint32_t n = U32(d);
        for (uint32_t e = 0; e < n && 8ull + (e + 1ull) * 24 <= sz; ++e)
        {
            const uint8_t* el = d + 8 + e * 24;
            if (U32(el + 8) == 1)
            {
                t.posReg = static_cast<int>(U32(el + 16));
                w->posRwAt = static_cast<size_t>(el + 21 - b);
                break;
            }
        }
    }
    if (!ProgramOf(b, size, &w->p))
    {
        t.why = "no program chunk";
        return;
    }
    w->progOff = static_cast<size_t>(w->p.d - b);
    w->chunkHdr = w->progOff - 8;
    if ((w->p.At(0) >> 16) != 0)
    {
        t.why = "not a pixel shader";
        return;
    }
    unsigned long long outRegs = 0;
    const char* bad = nullptr;
    for (size_t i = 2; i < w->p.count;)
    {
        uint32_t op = 0;
        size_t len = 0;
        if (!Instruction(w->p, i, &op, &len))
        {
            t.why = "an instruction couldn't be walked";
            return;
        }
        if (IsDeclaration(op))
        {
            if (op >= 95 && op <= 100 && !w->firstInputDcl)
                w->firstInputDcl = i;
            if (op == kDclOutput && !w->firstOutputDcl)
                w->firstOutputDcl = i;
            uint32_t tok = 0, index = 0;
            size_t at = 0;
            if (op == kOpDclTemps && len >= 2)
            {
                w->dclTemps = i;
                w->temps = w->p.At(i + 1);
            }
            else if (op != kCustomData && DclOperand(w->p, i, len, &tok, &at, &index))
            {
                const uint32_t type = (tok >> 12) & 0xFF;
                if (op == kOpDclInputPsSiv && type == kTypeInput && t.posReg >= 0 && index == static_cast<uint32_t>(t.posReg))
                {
                    if ((tok & 3) == 2 && ((tok >> 2) & 3) == 0) // (4 components, a mask)
                    {
                        w->posOperand = at;
                        t.posDeclared = true;
                    }
                    else
                        bad = "SV_Position's declaration isn't a mask";
                }
                else if (op == kDclOutput && type == kTypeOutput && index < 64)
                    outRegs |= 1ull << index;
            }
        }
        else
        {
            if (!w->firstInstr)
                w->firstInstr = i;
            if (op == kOpMovc && (w->p.At(i) >> 31) == 0 && len >= 7)
            {
                const uint32_t d0 = w->p.At(i + 1);
                const bool o0 = ((d0 >> 12) & 0xFF) == kTypeOutput && ((d0 >> 20) & 3) == 1 && ((d0 >> 22) & 7) == 0 && (d0 >> 31) == 0 &&
                                (d0 & 3) == 2 && ((d0 >> 2) & 3) == 0 && ((d0 >> 4) & 1) != 0 && w->p.At(i + 2) == 0;
                const uint32_t s0 = w->p.At(i + 3);
                const bool flag = (s0 == kHeatFlagSwizzle || s0 == kHeatFlagSelect) && w->p.At(i + 4) == 1 && w->p.At(i + 5) == 82;
                if (o0 && flag)
                {
                    const uint32_t s1Type = (w->p.At(i + 6) >> 12) & 0xFF;
                    if (s1Type != kTypeImm32 && s1Type != kTypeImm64) // (an immediate heat -- the forward shaders' l(0): nothing to scale)
                    {
                        size_t s1End = 0;
                        if (HeatMovcOperands(w->p, i, len, &s1End))
                            w->sites.push_back(i);
                        else
                            bad = "a heat movc's operands couldn't be walked";
                    }
                }
            }
        }
        i += len;
    }
    t.parsed = true;
    for (unsigned long long m = outRegs; m; m &= m - 1)
        ++t.targets;
    t.sites = static_cast<int>(w->sites.size());
    t.candidate = (t.targets == 5 || t.targets == 6) && t.sites > 0;
    if (!t.candidate)
        t.why = t.sites ? "not a G-buffer shader (5-6 targets)" : "no heat movc";
    else if (bad)
        t.why = bad;
    else if (t.posReg < 0)
        t.why = "no SV_Position input";
    else if (!w->firstInstr)
        t.why = "no instructions";
    else if (w->temps + 2 > 4096)
        t.why = "no temps left";
    else
        t.patchable = true;
}

ThermalOwnInfo ReadThermalOwnRaw(const uint8_t* b, size_t size)
{
    ThermalWalk w;
    ThermalWalkRaw(b, size, &w);
    return w.info;
}

} // namespace

bool MakeGlassCopy(const void* code, size_t size, int kind, float dist, float keep, std::vector<uint8_t>* out, const char** why)
{
    const char* dummy = nullptr;
    if (!why)
        why = &dummy;
    *why = "";
    if (!out || !code || kind < 0 || kind > 5 || !(dist > 0.0f && dist < 1000.0f) || !(keep >= 0.0f && keep <= 1.0f))
    {
        *why = "bad arguments";
        return false;
    }
    const uint8_t* b = static_cast<const uint8_t*>(code);
    GlassWalk w;
    GlassWalkRaw(b, size, &w);
    if (!w.info.patchable)
    {
        *why = w.info.why;
        return false;
    }
    // (2: straight alpha -- only o0.w scaled, 2026-12-24; 3 / 4 = 1 / 2 with a colour o1 scaled like o0, not lerped toward 1 --
    // 2026-12-24 review: target 1 blended as target 0)
    // (5, 2026-12-24 live: "faded did not [work]": a multiplicative target 0 -- dest x o0, a transmittance -- is faded toward clear:
    // o0 lerped toward 1 by f, as the colour o1 below)
    const bool fade = kind >= 1, alphaOnly = kind == 2 || kind == 4, o1Scale = kind == 3 || kind == 4, o0TowardClear = kind == 5;
    if (alphaOnly && !(w.info.o0Mask & 8u))
    {
        *why = "o0.w isn't written (a straight-alpha fade needs it)";
        return false;
    }
    const bool o1Colour = fade && w.info.targets == 2 && !w.info.o1Depth;
    if (o1Scale && !o1Colour)
    {
        *why = "no colour o1 to scale";
        return false;
    }
    if (o1Scale && alphaOnly && !(w.info.o1Mask & 8u))
    {
        *why = "o1.w isn't written (a straight-alpha fade of target 1 needs it)";
        return false;
    }
    const uint32_t base = w.info.temps, t0 = base, t1 = base + 1, tf = base + 2, ta = base;
    const uint32_t newTemps = base + (fade ? 3u : 1u), vreg = static_cast<uint32_t>(w.info.posReg);
    std::vector<uint32_t> src(w.p.count);
    for (size_t i = 0; i < w.p.count; ++i)
        src[i] = w.p.At(i);
    src[w.posOperand] |= 0x80u; // (SV_Position's dcl: .w)
    if (w.dclTemps)
        src[w.dclTemps + 1] = newTemps;
    if (fade)
        for (const GlassOut& r : w.outs)
        {
            if (r.reg == 1 && !o1Colour)
                continue; // (the depth-type second target: left)
            src[r.tok] &= ~(0xFFu << 12); // (output -> temp)
            src[r.idx] = r.reg == 0 ? t0 : t1;
        }
    std::vector<uint32_t> pro, epi;
    if (!w.dclTemps)
        pro.insert(pro.end(), {0x02000068u, newTemps});
    if (!fade)
    {
        pro.insert(pro.end(), {0x07000031u, 0x00100012u, ta, 0x00101FF6u, vreg, 0x00004001u, FloatBits(dist)}); // lt rA.x, vP.w, l(dist)
        pro.insert(pro.end(), {0x0304000Du, 0x0010000Au, ta});                                                  // discard_nz rA.x
    }
    else
    {
        const float ramp = 0.1f;
        epi.insert(epi.end(), {0x09002032u, 0x00100012u, tf, 0x00101FF6u, vreg, 0x00004001u, FloatBits(1.0f / ramp), 0x00004001u,
                               FloatBits(-dist / ramp)}); // mad_sat rF.x, vP.w, l(10), l(-10 dist)
        epi.insert(epi.end(), {0x09000032u, 0x00100012u, tf, 0x00100006u, tf, 0x00004001u, FloatBits(1.0f - keep), 0x00004001u,
                               FloatBits(keep)}); // mad rF.x, rF.x, l(1 - keep), l(keep)
        if (o0TowardClear)
        {
            epi.insert(epi.end(), {0x09000032u, 0x00100022u, tf, 0x00100006u, tf, 0x00004001u, FloatBits(-1.0f), 0x00004001u,
                                   FloatBits(1.0f)}); // mad rF.y, rF.x, l(-1), l(1)
            epi.insert(epi.end(), {0x09000032u, 0x00102002u | (w.info.o0Mask << 4), 0u, 0x00100E46u, t0, 0x00100006u, tf, 0x00100556u,
                                   tf}); // mad o0, rT0, rF.x, rF.y
        }
        else if (!alphaOnly)
            epi.insert(epi.end(), {0x07000038u, 0x00102002u | (w.info.o0Mask << 4), 0u, 0x00100E46u, t0, 0x00100006u, tf}); // mul o0, rT0, rF.x
        else
        {
            if (const unsigned rgb = w.info.o0Mask & 7u)
                epi.insert(epi.end(), {0x05000036u, 0x00102002u | (rgb << 4), 0u, 0x00100E46u, t0}); // mov o0.xyz, rT0
            epi.insert(epi.end(), {0x07000038u, 0x00102082u, 0u, 0x00100FF6u, t0, 0x00100006u, tf}); // mul o0.w, rT0.w, rF.x
        }
        if (o1Scale && !alphaOnly)
            epi.insert(epi.end(), {0x07000038u, 0x00102002u | (w.info.o1Mask << 4), 1u, 0x00100E46u, t1, 0x00100006u, tf}); // mul o1, rT1, rF.x
        else if (o1Scale)
        {
            if (const unsigned rgb = w.info.o1Mask & 7u)
                epi.insert(epi.end(), {0x05000036u, 0x00102002u | (rgb << 4), 1u, 0x00100E46u, t1}); // mov o1.xyz, rT1
            epi.insert(epi.end(), {0x07000038u, 0x00102082u, 1u, 0x00100FF6u, t1, 0x00100006u, tf}); // mul o1.w, rT1.w, rF.x
        }
        else if (o1Colour)
        {
            epi.insert(epi.end(), {0x09000032u, 0x00100022u, tf, 0x00100006u, tf, 0x00004001u, FloatBits(-1.0f), 0x00004001u,
                                   FloatBits(1.0f)}); // mad rF.y, rF.x, l(-1), l(1)
            if (const unsigned rgb = w.info.o1Mask & 7u)
                epi.insert(epi.end(), {0x09000032u, 0x00102002u | (rgb << 4), 1u, 0x00100E46u, t1, 0x00100006u, tf, 0x00100556u,
                                       tf}); // mad o1.xyz, rT1, rF.x, rF.y
            if (w.info.o1Mask & 8u)
                epi.insert(epi.end(), {0x05000036u, 0x00102082u, 1u, 0x00100FF6u, t1}); // mov o1.w, rT1.w
        }
    }
    std::vector<uint32_t> dst;
    dst.reserve(src.size() + pro.size() + epi.size() * w.rets.size());
    size_t ri = 0;
    for (size_t i = 0; i < src.size(); ++i)
    {
        if (i == w.firstInstr)
            dst.insert(dst.end(), pro.begin(), pro.end());
        if (fade && ri < w.rets.size() && w.rets[ri] == i)
        {
            dst.insert(dst.end(), epi.begin(), epi.end());
            ++ri;
        }
        dst.push_back(src[i]);
    }
    dst[1] = static_cast<uint32_t>(dst.size());
    const size_t add = 4 * (dst.size() - src.size());
    const uint32_t total = U32(b + 24), chunkSize = U32(b + w.chunkHdr + 4);
    const size_t progEnd = w.progOff + 4 * w.p.count, chunkEnd = w.progOff + chunkSize;
    if (chunkEnd > total || progEnd > chunkEnd || total + add > 0x7FFFFFFFull)
    {
        *why = "the program chunk's size doesn't add up";
        return false;
    }
    out->assign(b, b + w.progOff);
    const size_t at = out->size();
    out->resize(at + 4 * dst.size());
    memcpy(out->data() + at, dst.data(), 4 * dst.size());
    out->insert(out->end(), b + progEnd, b + total); // (the chunk's tail, then the later chunks)
    auto put = [&](size_t off, uint32_t v) { memcpy(out->data() + off, &v, 4); };
    put(24, static_cast<uint32_t>(total + add));
    put(w.chunkHdr + 4, static_cast<uint32_t>(chunkSize + add));
    const uint32_t chunks = U32(b + 28);
    for (uint32_t c = 0; c < chunks; ++c)
    {
        const uint32_t off = U32(b + 32 + 4 * c);
        if (off > w.chunkHdr)
            put(32 + 4 * c, static_cast<uint32_t>(off + add));
    }
    if (w.posRwAt)
        (*out)[w.posRwAt < w.chunkHdr ? w.posRwAt : w.posRwAt + add] |= 0x08; // (SV_Position's .w read)
    return true;
}

// THERMAL: COOL YOUR OWN BODY (2026-12-24): the copy -- the C# prototype's patch (analysis\thermal_patch\ThermalOwnHeat.cs), token
// for token.
bool MakeThermalOwnCopy(const void* code, size_t size, float dist, float ramp, float keep, std::vector<uint8_t>* out, const char** why)
{
    const char* dummy = nullptr;
    if (!why)
        why = &dummy;
    *why = "";
    if (!out || !code || !(dist > 0.0f && dist < 1000.0f) || !(ramp > 0.001f && ramp < 100.0f) || !(keep >= 0.0f && keep <= 1.0f))
    {
        *why = "bad arguments";
        return false;
    }
    const uint8_t* b = static_cast<const uint8_t*>(code);
    ThermalWalk w;
    ThermalWalkRaw(b, size, &w);
    if (!w.info.patchable)
    {
        *why = w.info.why;
        return false;
    }
    const uint32_t T = w.temps, F = w.temps + 1, P = static_cast<uint32_t>(w.info.posReg);
    std::vector<uint32_t> src(w.p.count);
    for (size_t i = 0; i < w.p.count; ++i)
        src[i] = w.p.At(i);
    if (w.posOperand)
        src[w.posOperand] |= 0x80u; // (SV_Position's dcl: .w)
    if (w.dclTemps)
        src[w.dclTemps + 1] = w.temps + 2;
    // (no SV_Position dcl: one inserted before the first input dcl, else the first output dcl, else the first instruction)
    const size_t posAt = w.posOperand ? 0 : w.firstInputDcl ? w.firstInputDcl : w.firstOutputDcl ? w.firstOutputDcl : w.firstInstr;
    std::vector<uint32_t> dst;
    dst.reserve(src.size() + 8 + 32 * w.sites.size());
    dst.push_back(src[0]);
    dst.push_back(src[1]);
    size_t si = 0;
    for (size_t i = 2; i < src.size();)
    {
        uint32_t op = 0;
        size_t len = 0;
        if (!Instruction(w.p, i, &op, &len))
        {
            *why = "an instruction couldn't be walked";
            return false;
        }
        if (i == w.firstInstr && !w.dclTemps)
            dst.insert(dst.end(), {0x02000068u, 2u}); // dcl_temps 2
        if (posAt && i == posAt)
            dst.insert(dst.end(), {0x04002064u, 0x00101082u, P, 1u}); // dcl_input_ps_siv linear noperspective vP.w, position
        if (si < w.sites.size() && w.sites[si] == i)
        {
            ++si;
            size_t s1End = 0;
            if (!HeatMovcOperands(w.p, i, len, &s1End))
            {
                *why = "a heat movc's operands couldn't be walked";
                return false;
            }
            const size_t s1Len = s1End - (i + 6), s2Len = i + len - s1End;
            const uint32_t mask = (src[i + 1] >> 4) & 0xF;
            dst.insert(dst.end(), {0x09002032u, 0x00100012u, F, 0x00101FF6u, P, 0x00004001u, FloatBits(1.0f / ramp), 0x00004001u,
                                   FloatBits(-dist / ramp)}); // mad_sat rF.x, vP.wwww, l(1 / ramp), l(-dist / ramp)
            dst.insert(dst.end(), {0x09000032u, 0x00100012u, F, 0x0010000Au, F, 0x00004001u, FloatBits(1.0f - keep), 0x00004001u,
                                   FloatBits(keep)}); // mad rF.x, rF.x, l(1 - keep), l(keep)
            dst.push_back(0x00000036u | (static_cast<uint32_t>(3 + s1Len) << 24)); // mov rT.<mask>, <the heat operand as is>
            dst.push_back(0x00100002u | (mask << 4));
            dst.push_back(T);
            dst.insert(dst.end(), src.begin() + static_cast<std::ptrdiff_t>(i + 6), src.begin() + static_cast<std::ptrdiff_t>(s1End));
            dst.insert(dst.end(), {0x07000038u, 0x00100012u, T, 0x0010000Au, T, 0x0010000Au, F}); // mul rT.x, rT.x, rF.x
            const uint32_t newLen = static_cast<uint32_t>(6 + 2 + s2Len);  // movc o0.<mask>, cb1[82].z, rT.xyzw, <the albedo operand>
            dst.push_back((src[i] & ~(0x7Fu << 24)) | (newLen << 24));
            dst.insert(dst.end(), src.begin() + static_cast<std::ptrdiff_t>(i + 1), src.begin() + static_cast<std::ptrdiff_t>(i + 6));
            dst.insert(dst.end(), {0x00100E46u, T});
            dst.insert(dst.end(), src.begin() + static_cast<std::ptrdiff_t>(s1End), src.begin() + static_cast<std::ptrdiff_t>(i + len));
        }
        else
            dst.insert(dst.end(), src.begin() + static_cast<std::ptrdiff_t>(i), src.begin() + static_cast<std::ptrdiff_t>(i + len));
        i += len;
    }
    if (si != w.sites.size())
    {
        *why = "a heat movc wasn't reached";
        return false;
    }
    dst[1] = static_cast<uint32_t>(dst.size());
    const size_t add = 4 * (dst.size() - src.size());
    const uint32_t total = U32(b + 24), chunkSize = U32(b + w.chunkHdr + 4);
    const size_t progEnd = w.progOff + 4 * w.p.count, chunkEnd = w.progOff + chunkSize;
    if (chunkEnd > total || progEnd > chunkEnd || total + add > 0x7FFFFFFFull)
    {
        *why = "the program chunk's size doesn't add up";
        return false;
    }
    out->assign(b, b + w.progOff);
    const size_t at = out->size();
    out->resize(at + 4 * dst.size());
    memcpy(out->data() + at, dst.data(), 4 * dst.size());
    out->insert(out->end(), b + progEnd, b + total); // (the chunk's tail, then the later chunks)
    auto put = [&](size_t off, uint32_t v) { memcpy(out->data() + off, &v, 4); };
    put(24, static_cast<uint32_t>(total + add));
    put(w.chunkHdr + 4, static_cast<uint32_t>(chunkSize + add));
    const uint32_t chunks = U32(b + 28);
    for (uint32_t c = 0; c < chunks; ++c)
    {
        const uint32_t off = U32(b + 32 + 4 * c);
        if (off > w.chunkHdr)
            put(32 + 4 * c, static_cast<uint32_t>(off + add));
    }
    if (w.posRwAt)
        (*out)[w.posRwAt < w.chunkHdr ? w.posRwAt : w.posRwAt + add] |= 0x08; // (SV_Position's .w read)
    return true;
}

ThermalOwnInfo ReadThermalOwn(const void* code, size_t size)
{
    ThermalOwnInfo t;
    __try
    {
        t = ReadThermalOwnRaw(static_cast<const uint8_t*>(code), size);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        t = ThermalOwnInfo{};
        t.why = "unreadable";
    }
    return t;
}

GlassInfo ReadGlass(const void* code, size_t size)
{
    GlassInfo g;
    __try
    {
        g = ReadGlassRaw(static_cast<const uint8_t*>(code), size);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        g = GlassInfo{};
        g.why = "unreadable";
    }
    return g;
}

PsFeatures ReadPsFeatures(const void* code, size_t size)
{
    PsFeatures f;
    __try
    {
        ReadPsRaw(static_cast<const uint8_t*>(code), size, &f);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        f = PsFeatures{};
    }
    return f;
}

int FindImmediate32(const void* code, size_t size, uint32_t value, size_t* offsets, int cap)
{
    __try
    {
        return FindImmediateRaw(static_cast<const uint8_t*>(code), size, value, offsets, cap);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
}

CbRowReads ReadsCbRows(const void* code, size_t size, uint32_t slot, const uint32_t* rows, int rowCount, bool outputs)
{
    CbRowReads r;
    __try
    {
        ReadRowsRaw(static_cast<const uint8_t*>(code), size, slot, rows, rowCount, outputs, &r);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        r = CbRowReads{};
    }
    return r;
}

int CbNameAt(const void* code, size_t size, uint32_t slot, char* name, size_t cap)
{
    if (!name || cap == 0)
        return -1;
    name[0] = 0;
    __try
    {
        return CbNameRaw(static_cast<const uint8_t*>(code), size, slot, name, cap);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        name[0] = 0;
        return -1;
    }
}

} // namespace bpvr::dxbc
