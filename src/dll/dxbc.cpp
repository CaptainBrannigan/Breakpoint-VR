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

} // namespace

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
