#pragma once
// The engine's reflection, read as data (layout from the analysed binary; the game's LGE field writer GRB.exe+22FA00
// walks it the same way):
//   TypeInfo: +0x00 property array (0x38-byte entries), +0x2C class hash, +0x30 size, +0x48 parent TypeInfo,
//             +0xC0 u16 property count.
//   Property: q0 (+0x00): low 32 bits = member type hash, bits 32-46 = fixed array count, bit 47 = 0x60-byte element
//             flag, bits 48-53 = kind, bits 55-60 = element kind; q1 (+0x08): offset = (q1 >> 18) & 0x3FFFF, bit 17 =
//             indirect (the field is at [obj + offset + 8] + ((q1 >> 36) & 0x3FFF)); +0x18 setter; +0x30 flags
//             (0x10 or bit 11 = written through a setter: no direct address, read-only here); +0x34 property hash.
// Kinds (GRB.exe's size table at +50A5EA0): 0 bool, 1-3 8-bit ints, 4-5 16-bit, 6-7 32-bit, 8-9 64-bit, 0x0A float,
// 0x0B-0x0E vec2 / vec3 / vec4 / quaternion, 0x0F 3x3 and 0x10 4x4 float matrices, 0x11 64-bit hash, 0x12 / 0x1E
// counted object reference, 0x13 / 0x16 embedded struct (size from its own TypeInfo), 0x14 / 0x15 object pointer,
// 0x17 fixed array, 0x18 array {data, u32 count}, 0x19 enum (32-bit), 0x1A / 0x1B 64-bit, 0x1C handle record pointer,
// 0x1D dynamic array {data, u32 count << 16 | flags}.
// Field paths: "HASH" or "HASH[i]" segments joined by '.', e.g. "E817ECA5[3]" (array element / vector component) or
// "88588E15[0].37D0E5B8" (a field of an embedded struct in an array).

#include "mem.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bpai::reflect {

struct Prop
{
    uintptr_t owner = 0; // TypeInfo the property belongs to (the class or a parent)
    uint32_t hash = 0, typeHash = 0, flags = 0;
    uint8_t kind = 0, elemKind = 0;
    uint32_t offset = 0, subOffset = 0;
    bool indirect = false;
    bool setterOnly = false; // no direct address (written through a setter by the game): read-only here
    uint32_t fixedCount = 0;  // kind 0x17
    bool wideElements = false; // q0 bit 47
};

struct TypeHeader
{
    uintptr_t ti = 0, parent = 0, props = 0;
    uint32_t classHash = 0, size = 0;
    uint16_t count = 0;
};
bool ReadType(uintptr_t ti, TypeHeader* out);

// Every property of a class and its parents (the class's own first, then each parent's).
bool ForEachProp(uintptr_t ti, const std::function<void(const Prop&)>& fn);
bool FindProp(uintptr_t ti, uint32_t hash, Prop* out);

// Field address on an object (0 for a setter-only field).
uintptr_t FieldAddress(uintptr_t base, const Prop& p, mem::PageCache* pages);

// Sizes and categories.
int KindSize(uint8_t kind);           // -1: variable (struct / array)
bool IsScalar(uint8_t kind);           // a single number: 0-0x0A, 0x11, 0x19
bool IsEditableScalar(uint8_t kind);   // scalars the mod may write: 0-0x0A, 0x19
int VectorComponents(uint8_t kind);    // 0x0B-0x10: 2/3/4/4/9/16 floats; else 0
bool IsStruct(uint8_t kind);           // 0x13 / 0x16
bool IsArray(uint8_t kind);            // 0x17 / 0x18 / 0x1D
const char* KindName(uint8_t kind);
int ElementSize(const Prop& p, mem::PageCache* pages); // -1 unknown
// Array element count and data address (0 count if unreadable).
bool ArrayInfo(uintptr_t fieldAddr, const Prop& p, uintptr_t* data, uint32_t* count, mem::PageCache* pages);

// Raw scalar values (up to 8 bytes) and conversions.
bool ReadRaw(uintptr_t addr, uint8_t kind, uint64_t* raw, mem::PageCache* pages);
double RawToDouble(uint8_t kind, uint64_t raw);
bool DoubleToRaw(uint8_t kind, double value, uint64_t* raw); // false: not representable (NaN, out of range)
std::string FormatValue(uint8_t kind, uint64_t raw);

// A resolved field path: the leaf's address and kind (a vector component or float matrix element resolves as float).
struct Leaf
{
    uintptr_t address = 0;
    uint8_t kind = 0;
    bool editable = false;
    uint32_t lastHash = 0;
    uintptr_t containerTi = 0; // the TypeInfo the last property was found in (for sibling lookups)
    uintptr_t containerBase = 0;
};
bool ParsePath(const std::string& path, std::vector<std::pair<uint32_t, int>>* segs); // index -1 = none
bool Resolve(uintptr_t obj, uintptr_t ti, const std::string& path, Leaf* out, std::string* error, mem::PageCache* pages);
// 2026-12-20: paths also go through object pointers the record owns (kind 0x14 / 0x15 with property flag 0x200: the
// path continues in the sub-object, typed by its vtable) and into vector elements of arrays ("HASH[i][j]").
bool IsOwnedPointer(const Prop& p, uint8_t kind);
// The element count of the array a path ends at ("HASH", "HASH[i].HASH", through owned pointers too); false if the path
// doesn't end at an array.
bool ArrayCount(uintptr_t obj, uintptr_t ti, const std::string& path, uint32_t* count, mem::PageCache* pages);

// Every field of an object, flattened: scalars, vector components, array elements (first kMaxElements), embedded
// struct members (kMaxDepth levels), and read-only rows for references / handles / unsupported kinds.
constexpr int kMaxElements = 64;
constexpr int kMaxDepth = 3;
constexpr int kMaxFields = 4096;
struct FieldRow
{
    std::string path;     // "HASH[i].HASH"
    uint32_t hash = 0;    // the last property's hash
    int index = -1;       // its element / component index
    int depth = 0;
    uint8_t kind = 0;     // the leaf kind (float for components), or the container's kind for a header row
    bool leaf = false;    // a value row (else a header / reference row)
    bool editable = false;
    uintptr_t address = 0;
    uint32_t count = 0;   // arrays: element count
    uintptr_t target = 0; // references / handles: the object pointed to (0 = none / not loaded)
    uint64_t targetId = 0; // handles: the referenced id
    uint32_t flags = 0;
};
bool Enumerate(uintptr_t obj, uintptr_t ti, std::vector<FieldRow>* out, mem::PageCache* pages);

} // namespace bpai::reflect
