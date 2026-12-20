#include "reflect.h"

#include "db.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace bpai::reflect {

namespace {

// GRB.exe's per-kind size table (+50A5EA0, u16 per kind; 0xFFFF = variable).
constexpr int kKindSize[0x1F] = {1, 1, 1, 1, 2, 2, 4, 4, 8, 8, 4, 8, 12, 16, 16, 36, 64, 8, 8, -1, 8, 8, -1, -1, -1, 4, 8, 8, 8, -1, 8};

std::string Hex8(uint32_t v)
{
    char b[12];
    snprintf(b, sizeof(b), "%08X", v);
    return b;
}

template <typename T> bool R(uintptr_t a, T* out, mem::PageCache* pc) { return mem::ReadHeap(a, out, sizeof(T), pc); }

bool IsReference(uint8_t k) { return k == 0x12 || k == 0x14 || k == 0x15 || k == 0x1E; }

} // namespace

bool ReadType(uintptr_t ti, TypeHeader* out)
{
    *out = TypeHeader{};
    if (!mem::InData(ti))
        return false;
    uint64_t props = 0, parent = 0, size = 0;
    uint32_t cls = 0;
    uint16_t count = 0;
    if (!mem::ReadImage(ti, &props) || !mem::ReadImage(ti + 0x2C, &cls) || !mem::ReadImage(ti + 0x30, &size) ||
        !mem::ReadImage(ti + 0x48, &parent) || !mem::ReadImage(ti + 0xC0, &count) || count > 4096)
        return false;
    if (count && !mem::InImage(props))
        return false;
    if (parent && !mem::InData(parent))
        return false;
    out->ti = ti;
    out->props = static_cast<uintptr_t>(props);
    out->parent = static_cast<uintptr_t>(parent);
    out->classHash = cls;
    out->size = static_cast<uint32_t>(size);
    out->count = count;
    return true;
}

bool ForEachProp(uintptr_t ti, const std::function<void(const Prop&)>& fn)
{
    int levels = 0;
    for (uintptr_t t = ti; t && levels < 32; ++levels)
    {
        TypeHeader h;
        if (!ReadType(t, &h))
            return levels > 0;
        for (uint16_t i = 0; i < h.count; ++i)
        {
            unsigned char e[0x38];
            if (!mem::ReadImage(h.props + 0x38ull * i, e, sizeof(e)))
                return false;
            uint64_t q0, q1;
            uint32_t flags, hash;
            memcpy(&q0, e, 8);
            memcpy(&q1, e + 8, 8);
            memcpy(&flags, e + 0x30, 4);
            memcpy(&hash, e + 0x34, 4);
            Prop p;
            p.owner = t;
            p.hash = hash;
            p.typeHash = static_cast<uint32_t>(q0);
            p.flags = flags;
            p.kind = static_cast<uint8_t>((q0 >> 48) & 0x3F);
            p.elemKind = static_cast<uint8_t>((q0 >> 55) & 0x3F);
            p.fixedCount = static_cast<uint32_t>((q0 >> 32) & 0x7FFF);
            p.wideElements = ((q0 >> 47) & 1) != 0;
            p.offset = static_cast<uint32_t>((q1 >> 18) & 0x3FFFF);
            p.indirect = ((q1 >> 17) & 1) != 0;
            p.subOffset = static_cast<uint32_t>((q1 >> 36) & 0x3FFF);
            p.setterOnly = (flags & 0x10) != 0 || ((flags >> 11) & 1) != 0;
            fn(p);
        }
        t = h.parent;
    }
    return true;
}

bool FindProp(uintptr_t ti, uint32_t hash, Prop* out)
{
    bool found = false;
    ForEachProp(ti, [&](const Prop& p) {
        if (!found && p.hash == hash)
        {
            *out = p;
            found = true;
        }
    });
    return found;
}

uintptr_t FieldAddress(uintptr_t base, const Prop& p, mem::PageCache* pc)
{
    if (p.setterOnly)
        return 0;
    uintptr_t a = base + p.offset;
    if (p.indirect)
    {
        uint64_t q = 0;
        if (!R(a + 8, &q, pc) || !mem::PlausibleHeapPointer(q & ~7ull))
            return 0;
        a = static_cast<uintptr_t>(q) + p.subOffset;
    }
    return a;
}

int KindSize(uint8_t kind) { return kind < 0x1F ? kKindSize[kind] : -1; }
bool IsScalar(uint8_t k) { return k <= 0x0A || k == 0x11 || k == 0x19; }
bool IsEditableScalar(uint8_t k) { return k <= 0x0A || k == 0x19; }
int VectorComponents(uint8_t k)
{
    switch (k)
    {
    case 0x0B: return 2;
    case 0x0C: return 3;
    case 0x0D: return 4;
    case 0x0E: return 4;
    case 0x0F: return 9;
    case 0x10: return 16;
    default: return 0;
    }
}
bool IsStruct(uint8_t k) { return k == 0x13 || k == 0x16; }
bool IsArray(uint8_t k) { return k == 0x17 || k == 0x18 || k == 0x1D; }

const char* KindName(uint8_t k)
{
    static const char* const kNames[0x1F] = {"bool", "u8", "i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64", "float",
                                             "vec2", "vec3", "vec4", "quat", "mat3", "mat4", "hash64", "ref", "struct", "ptr",
                                             "ptr", "struct", "array[]", "array", "enum", "x1A", "x1B", "handle", "dynarray", "ref"};
    return k < 0x1F ? kNames[k] : "?";
}

int ElementSize(const Prop& p, mem::PageCache* pc)
{
    const uint8_t ek = p.elemKind;
    if (p.wideElements && ek < 0x1F && ((0x507C0000u >> ek) & 1))
        return 0x60;
    const int s = KindSize(ek);
    if (s > 0)
        return s;
    if (IsStruct(ek))
    {
        const uintptr_t sti = db::TypeByHash(p.typeHash, pc);
        TypeHeader h;
        return sti && ReadType(sti, &h) && h.size > 0 && h.size < 0x100000 ? static_cast<int>(h.size) : -1;
    }
    if (ek == 0x1D)
        return 0xC;
    if (ek == 0x18)
        return 0x10;
    return -1;
}

bool ArrayInfo(uintptr_t fieldAddr, const Prop& p, uintptr_t* data, uint32_t* count, mem::PageCache* pc)
{
    *data = 0;
    *count = 0;
    if (!fieldAddr)
        return false;
    if (p.kind == 0x17)
    {
        *data = fieldAddr;
        *count = p.fixedCount;
        return true;
    }
    uint64_t ptr = 0;
    uint32_t n = 0;
    if (p.kind == 0x18)
    {
        if (!R(fieldAddr, &ptr, pc) || !R(fieldAddr + 8, &n, pc))
            return false;
    }
    else if (p.kind == 0x1D)
    {
        uint16_t n16 = 0;
        if (!R(fieldAddr, &ptr, pc) || !R(fieldAddr + 0xA, &n16, pc))
            return false;
        n = n16;
    }
    else
        return false;
    if (n > 100000 || (n && (ptr < 0x10000 || ptr >= 0x00007FFFFFFF0000ull)))
        return false;
    *data = static_cast<uintptr_t>(ptr);
    *count = n;
    return true;
}

bool ReadRaw(uintptr_t addr, uint8_t kind, uint64_t* raw, mem::PageCache* pc)
{
    *raw = 0;
    const int s = KindSize(kind);
    if (s <= 0 || s > 8 || !addr)
        return false;
    return mem::ReadHeap(addr, raw, static_cast<size_t>(s), pc);
}

double RawToDouble(uint8_t kind, uint64_t raw)
{
    switch (kind)
    {
    case 0x00: return (raw & 0xFF) ? 1.0 : 0.0;
    case 0x01:
    case 0x03: return static_cast<double>(static_cast<uint8_t>(raw));
    case 0x02: return static_cast<double>(static_cast<int8_t>(raw));
    case 0x04: return static_cast<double>(static_cast<int16_t>(raw));
    case 0x05: return static_cast<double>(static_cast<uint16_t>(raw));
    case 0x06:
    case 0x19: return static_cast<double>(static_cast<int32_t>(raw));
    case 0x07: return static_cast<double>(static_cast<uint32_t>(raw));
    case 0x08: return static_cast<double>(static_cast<int64_t>(raw));
    case 0x09:
    case 0x11: return static_cast<double>(raw);
    case 0x0A:
    {
        float f;
        const uint32_t u = static_cast<uint32_t>(raw);
        memcpy(&f, &u, 4);
        return f;
    }
    default: return 0.0;
    }
}

bool DoubleToRaw(uint8_t kind, double v, uint64_t* raw)
{
    if (!std::isfinite(v))
        return false;
    const double r = std::floor(v + 0.5);
    auto inRange = [&](double lo, double hi) { return r >= lo && r <= hi; };
    switch (kind)
    {
    case 0x00: *raw = v != 0.0 ? 1 : 0; return true;
    case 0x01:
    case 0x03: if (!inRange(0, 255)) return false; *raw = static_cast<uint8_t>(r); return true;
    case 0x02: if (!inRange(-128, 127)) return false; *raw = static_cast<uint8_t>(static_cast<int8_t>(r)); return true;
    case 0x04: if (!inRange(-32768, 32767)) return false; *raw = static_cast<uint16_t>(static_cast<int16_t>(r)); return true;
    case 0x05: if (!inRange(0, 65535)) return false; *raw = static_cast<uint16_t>(r); return true;
    case 0x06:
    case 0x19:
        if (!inRange(-2147483648.0, 2147483647.0)) return false;
        *raw = static_cast<uint32_t>(static_cast<int32_t>(r));
        return true;
    case 0x07: if (!inRange(0, 4294967295.0)) return false; *raw = static_cast<uint32_t>(r); return true;
    case 0x08: if (!inRange(-9.0e18, 9.0e18)) return false; *raw = static_cast<uint64_t>(static_cast<int64_t>(r)); return true;
    case 0x09: if (!inRange(0, 1.8e19)) return false; *raw = static_cast<uint64_t>(r); return true;
    case 0x0A:
    {
        if (std::fabs(v) > 3.0e38)
            return false;
        const float f = static_cast<float>(v);
        uint32_t u;
        memcpy(&u, &f, 4);
        *raw = u;
        return true;
    }
    default: return false;
    }
}

std::string FormatValue(uint8_t kind, uint64_t raw)
{
    char b[64];
    if (kind == 0x00)
        return (raw & 0xFF) ? "true" : "false";
    if (kind == 0x0A)
        snprintf(b, sizeof(b), "%.6g", RawToDouble(kind, raw));
    else if (kind == 0x11)
        snprintf(b, sizeof(b), "0x%016llX", static_cast<unsigned long long>(raw));
    else if (kind == 0x08)
        snprintf(b, sizeof(b), "%lld", static_cast<long long>(raw));
    else if (kind == 0x09)
        snprintf(b, sizeof(b), "%llu", static_cast<unsigned long long>(raw));
    else
        snprintf(b, sizeof(b), "%.0f", RawToDouble(kind, raw));
    return b;
}

bool ParsePath(const std::string& path, std::vector<std::pair<uint32_t, int>>* segs)
{
    segs->clear();
    size_t i = 0;
    while (i < path.size())
    {
        if (i + 8 > path.size())
            return false;
        uint32_t h = 0;
        for (size_t k = 0; k < 8; ++k)
        {
            const char c = path[i + k];
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
            if (d < 0)
                return false;
            h = (h << 4) | static_cast<uint32_t>(d);
        }
        i += 8;
        int index = -1;
        if (i < path.size() && path[i] == '[')
        {
            const size_t close = path.find(']', i);
            if (close == std::string::npos || close == i + 1 || close - i > 8)
                return false;
            index = 0;
            for (size_t k = i + 1; k < close; ++k)
            {
                if (path[k] < '0' || path[k] > '9')
                    return false;
                index = index * 10 + (path[k] - '0');
            }
            i = close + 1;
        }
        segs->emplace_back(h, index);
        // 2026-12-20: "HASH[i][j]" = component j of element i of an array of vectors (e.g. a formation's vec2 slots):
        // the second index is a segment of its own with hash 0.
        if (index >= 0 && i < path.size() && path[i] == '[')
        {
            const size_t close = path.find(']', i);
            if (close == std::string::npos || close == i + 1 || close - i > 3)
                return false;
            int comp = 0;
            for (size_t k = i + 1; k < close; ++k)
            {
                if (path[k] < '0' || path[k] > '9')
                    return false;
                comp = comp * 10 + (path[k] - '0');
            }
            segs->emplace_back(0u, comp);
            i = close + 1;
        }
        if (i == path.size())
            break;
        if (path[i] != '.')
            return false;
        ++i;
        if (i == path.size())
            return false;
    }
    return !segs->empty() && segs->size() <= 8;
}

bool IsOwnedPointer(const Prop& p, uint8_t kind) { return (kind == 0x14 || kind == 0x15) && (p.flags & 0x200) != 0; }

namespace {

// 2026-12-20 (proposal E3): an object pointer the record OWNS (kind 0x14 / 0x15 with property flag 0x200, e.g. the
// leader settings' embedded cover search EB8BCAEE or the follow settings' distance bands DEAFFA31[i]) is followed:
// the path continues in the sub-object, typed by its own vtable's TypeInfo getter. Read every time a path is resolved,
// so a restore re-resolves through the pointer and a sub-object the game replaced is "moved", never written.
bool HopOwned(uintptr_t ptrAddr, uintptr_t* base, uintptr_t* type, mem::PageCache* pc)
{
    uint64_t q = 0;
    if (!R(ptrAddr, &q, pc) || !q)
        return false;
    db::ObjectInfo info;
    if (!db::InspectType(static_cast<uintptr_t>(q), &info, pc))
        return false;
    *base = static_cast<uintptr_t>(q);
    *type = info.typeInfo;
    return true;
}

// arrayCount: when given, a path whose last segment is an array member without an index resolves to that array's
// element count (no leaf).
bool ResolveImpl(uintptr_t obj, uintptr_t ti, const std::string& path, Leaf* out, std::string* error, mem::PageCache* pc,
                 uint32_t* arrayCount)
{
    *out = Leaf{};
    std::vector<std::pair<uint32_t, int>> segs;
    auto fail = [&](const char* why) {
        if (error)
            *error = why;
        return false;
    };
    if (!ParsePath(path, &segs))
        return fail("bad field path");
    uintptr_t base = obj, type = ti;
    for (size_t s = 0; s < segs.size(); ++s)
    {
        const bool last = s + 1 == segs.size();
        Prop p;
        if (!segs[s].first || !type || !FindProp(type, segs[s].first, &p))
            return fail("field not in this class");
        if (p.setterOnly)
            return fail("field is set through a setter (read-only)");
        const uintptr_t addr = FieldAddress(base, p, pc);
        if (!addr)
            return fail("field address unreadable");
        out->lastHash = p.hash;
        out->containerTi = type;
        out->containerBase = base;
        const int index = segs[s].second;
        if (index < 0)
        {
            if (IsScalar(p.kind))
            {
                if (!last)
                    return fail("path continues past a value");
                out->address = addr;
                out->kind = p.kind;
                out->editable = IsEditableScalar(p.kind);
                return true;
            }
            if (IsStruct(p.kind) && !last)
            {
                base = addr;
                type = db::TypeByHash(p.typeHash, pc);
                continue;
            }
            if (IsOwnedPointer(p, p.kind) && !last)
            {
                if (!HopOwned(addr, &base, &type, pc))
                    return fail("owned sub-object missing or unreadable");
                continue;
            }
            if (arrayCount && last && IsArray(p.kind))
            {
                uintptr_t data = 0;
                if (!ArrayInfo(addr, p, &data, arrayCount, pc))
                    return fail("array unreadable");
                return true;
            }
            return fail("not a value field (needs an index or a sub-field)");
        }
        if (const int comps = VectorComponents(p.kind))
        {
            if (!last || index >= comps)
                return fail("component index out of range");
            out->address = addr + 4ull * index;
            out->kind = 0x0A;
            out->editable = true;
            return true;
        }
        if (!IsArray(p.kind))
            return fail("index on a field that is not an array");
        uintptr_t data = 0;
        uint32_t count = 0;
        if (!ArrayInfo(addr, p, &data, &count, pc) || static_cast<uint32_t>(index) >= count)
            return fail("array index out of range");
        const int es = ElementSize(p, pc);
        if (es <= 0)
            return fail("array element size unknown");
        const uintptr_t elem = data + static_cast<uintptr_t>(es) * index;
        if (IsScalar(p.elemKind))
        {
            if (!last)
                return fail("path continues past a value");
            out->address = elem;
            out->kind = p.elemKind;
            out->editable = IsEditableScalar(p.elemKind);
            return true;
        }
        if (IsStruct(p.elemKind) && !last)
        {
            base = elem;
            type = db::TypeByHash(p.typeHash, pc);
            continue;
        }
        if (const int ecomps = VectorComponents(p.elemKind))
        {
            // "HASH[i][j]": component j of vector element i (the hash-0 segment ParsePath makes for the second index)
            if (s + 2 != segs.size() || segs[s + 1].first != 0 || segs[s + 1].second >= ecomps)
                return fail("component index out of range");
            out->address = elem + 4ull * segs[s + 1].second;
            out->kind = 0x0A;
            out->editable = true;
            return true;
        }
        if (IsOwnedPointer(p, p.elemKind) && es == 8 && !last)
        {
            if (!HopOwned(elem, &base, &type, pc))
                return fail("owned sub-object missing or unreadable");
            continue;
        }
        return fail("array element is not a value");
    }
    return fail("incomplete path");
}

} // namespace

bool Resolve(uintptr_t obj, uintptr_t ti, const std::string& path, Leaf* out, std::string* error, mem::PageCache* pc)
{
    return ResolveImpl(obj, ti, path, out, error, pc, nullptr);
}

bool ArrayCount(uintptr_t obj, uintptr_t ti, const std::string& path, uint32_t* count, mem::PageCache* pc)
{
    Leaf leaf;
    *count = 0;
    return ResolveImpl(obj, ti, path, &leaf, nullptr, pc, count) && leaf.address == 0;
}

namespace {

void Walk(uintptr_t base, uintptr_t ti, const std::string& prefix, int depth, std::vector<FieldRow>* rows, mem::PageCache* pc)
{
    std::vector<Prop> props;
    ForEachProp(ti, [&](const Prop& p) { props.push_back(p); });
    std::stable_sort(props.begin(), props.end(), [](const Prop& a, const Prop& b) {
        if (a.setterOnly != b.setterOnly)
            return !a.setterOnly;
        return a.offset < b.offset;
    });
    for (const Prop& p : props)
    {
        if (static_cast<int>(rows->size()) >= kMaxFields)
            return;
        const std::string path = prefix.empty() ? Hex8(p.hash) : prefix + "." + Hex8(p.hash);
        FieldRow row;
        row.path = path;
        row.hash = p.hash;
        row.depth = depth;
        row.kind = p.kind;
        row.flags = p.flags;
        if (p.setterOnly)
        {
            rows->push_back(row);
            continue;
        }
        const uintptr_t addr = FieldAddress(base, p, pc);
        row.address = addr;
        if (!addr)
        {
            rows->push_back(row);
            continue;
        }
        if (IsScalar(p.kind))
        {
            row.leaf = true;
            row.editable = IsEditableScalar(p.kind);
            rows->push_back(row);
        }
        else if (const int comps = VectorComponents(p.kind))
        {
            row.count = comps;
            rows->push_back(row); // header
            for (int i = 0; i < comps; ++i)
            {
                FieldRow c;
                c.path = path + "[" + std::to_string(i) + "]";
                c.hash = p.hash;
                c.index = i;
                c.depth = depth + 1;
                c.kind = 0x0A;
                c.leaf = true;
                c.editable = true;
                c.address = addr + 4ull * i;
                c.flags = p.flags;
                rows->push_back(c);
            }
        }
        else if (IsArray(p.kind))
        {
            uintptr_t data = 0;
            uint32_t count = 0;
            ArrayInfo(addr, p, &data, &count, pc);
            row.count = count;
            rows->push_back(row); // header
            const int es = ElementSize(p, pc);
            if (es <= 0)
                continue;
            const uint32_t shown = std::min<uint32_t>(count, kMaxElements);
            for (uint32_t i = 0; i < shown && static_cast<int>(rows->size()) < kMaxFields; ++i)
            {
                const uintptr_t elem = data + static_cast<uintptr_t>(es) * i;
                const std::string epath = path + "[" + std::to_string(i) + "]";
                FieldRow e;
                e.path = epath;
                e.hash = p.hash;
                e.index = static_cast<int>(i);
                e.depth = depth + 1;
                e.kind = p.elemKind;
                e.address = elem;
                e.flags = p.flags;
                if (IsScalar(p.elemKind))
                {
                    e.leaf = true;
                    e.editable = IsEditableScalar(p.elemKind);
                    rows->push_back(e);
                }
                else if (IsStruct(p.elemKind))
                {
                    rows->push_back(e);
                    if (depth + 1 < kMaxDepth)
                        if (const uintptr_t sti = db::TypeByHash(p.typeHash, pc))
                            Walk(elem, sti, epath, depth + 2, rows, pc);
                }
                else if (p.elemKind == 0x1C)
                {
                    uint64_t h = 0;
                    if (R(elem, &h, pc))
                        db::ReadHandle(static_cast<uintptr_t>(h), &e.target, &e.targetId, pc);
                    rows->push_back(e);
                }
                else if (const int ecomps = VectorComponents(p.elemKind))
                {
                    // (2026-12-20) the components of a vector element: "HASH[i][j]"
                    e.count = static_cast<uint32_t>(ecomps);
                    rows->push_back(e);
                    for (int j = 0; j < ecomps && static_cast<int>(rows->size()) < kMaxFields; ++j)
                    {
                        FieldRow c;
                        c.path = epath + "[" + std::to_string(j) + "]";
                        c.hash = p.hash;
                        c.index = j;
                        c.depth = depth + 2;
                        c.kind = 0x0A;
                        c.leaf = true;
                        c.editable = true;
                        c.address = elem + 4ull * j;
                        c.flags = p.flags;
                        rows->push_back(c);
                    }
                }
                else if (IsOwnedPointer(p, p.elemKind) && es == 8)
                {
                    // (2026-12-20) a sub-object the record owns: its fields under it
                    uint64_t t = 0;
                    if (R(elem, &t, pc))
                        e.target = static_cast<uintptr_t>(t);
                    rows->push_back(e);
                    uintptr_t b = 0, ty = 0;
                    if (depth + 1 < kMaxDepth && HopOwned(elem, &b, &ty, pc))
                        Walk(b, ty, epath, depth + 2, rows, pc);
                }
                else if (IsReference(p.elemKind))
                {
                    uint64_t t = 0;
                    if (R(elem, &t, pc))
                        e.target = static_cast<uintptr_t>(t);
                    rows->push_back(e);
                }
                else
                    rows->push_back(e);
            }
        }
        else if (IsStruct(p.kind))
        {
            rows->push_back(row);
            if (depth < kMaxDepth)
                if (const uintptr_t sti = db::TypeByHash(p.typeHash, pc))
                    Walk(addr, sti, path, depth + 1, rows, pc);
        }
        else if (p.kind == 0x1C)
        {
            uint64_t h = 0;
            if (R(addr, &h, pc))
                db::ReadHandle(static_cast<uintptr_t>(h), &row.target, &row.targetId, pc);
            rows->push_back(row);
        }
        else if (IsReference(p.kind))
        {
            uint64_t t = 0;
            if (R(addr, &t, pc))
                row.target = static_cast<uintptr_t>(t);
            rows->push_back(row);
            uintptr_t b = 0, ty = 0;
            if (IsOwnedPointer(p, p.kind) && depth < kMaxDepth && HopOwned(addr, &b, &ty, pc))
                Walk(b, ty, path, depth + 1, rows, pc); // (2026-12-20) a sub-object the record owns
        }
        else
            rows->push_back(row);
    }
}

} // namespace

bool Enumerate(uintptr_t obj, uintptr_t ti, std::vector<FieldRow>* out, mem::PageCache* pc)
{
    out->clear();
    if (!obj || !ti)
        return false;
    Walk(obj, ti, std::string(), 0, out, pc);
    return true;
}

} // namespace bpai::reflect
