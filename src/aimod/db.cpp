#include "db.h"

#include "log.h"

#include <windows.h>
#include <intrin.h>

#include <cstdio>
#include <cstring>
#ifdef BPAI_TESTS
#include <unordered_map>
#endif

namespace bpai::db {

namespace {

// The Judy leaf value-offset tables (GRB.exe+455EA18, 0x200 bytes): for a leaf with pop0+1 keys, the value area
// starts table[pop0] qwords into the leaf. One table per key width (1-7 bytes) plus the root-level leaf (8 bytes).
uint8_t g_tables[0x200];
bool g_tablesOk = false;
constexpr size_t kLeafTab[8] = {0, 0x01, 0x11, 0x49, 0x79, 0xA9, 0xD1, 0xF9}; // GRB+455EA19, EA29, EA61, EA91, EAC1, EAE9, EB11
constexpr size_t kLeafWTab = 0x121;                                           // GRB+455EB39

uint64_t DcdMask(int state)
{
    // The key bytes a node at this state must share with its path (bytes state..6; byte 7 is the root's digit).
    return state >= 7 ? 0 : (0x00FFFFFFFFFFFFFFull & ~((1ull << (8 * state)) - 1));
}

template <typename T> bool R(uintptr_t a, T* out, mem::PageCache* pc) { return mem::ReadHeap(a, out, sizeof(T), pc); }

int Popcount32(uint32_t v) { return static_cast<int>(__popcnt(v)); }
int Popcount64(uint64_t v) { return static_cast<int>(__popcnt64(v)); }

uint64_t PackedKey(const uint8_t* p, int bytes)
{
    uint64_t k = 0;
    for (int i = bytes - 1; i >= 0; --i)
        k = (k << 8) | p[i];
    return k;
}

#ifdef BPAI_TESTS
std::unordered_map<uint64_t, uintptr_t>& TestObjects()
{
    static std::unordered_map<uint64_t, uintptr_t> m;
    return m;
}
std::unordered_map<uint32_t, uintptr_t>& TestTypes()
{
    static std::unordered_map<uint32_t, uintptr_t> m;
    return m;
}
#endif

} // namespace

bool VerifyBuild(char* note, size_t noteSize)
{
    struct Sig
    {
        const char* name;
        uintptr_t rva;
        unsigned char bytes[8];
    };
    static const Sig kSigs[] = {
        {"DB lookup", 0x223480, {0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83}},
        {"Judy get", 0x10DE60, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C}},
        {"handle lookup", 0x222680, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74}},
        {"LGE field writer", 0x22FA00, {0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x53, 0x57}},
        {"DBSoldierConfig TypeInfo getter", 0x1F8D330, {0x48, 0x8B, 0x05, 0x89, 0x47, 0x4E, 0x03, 0xC3}},
        {"Judy leaf tables", kJudyTables, {0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02}},
        {"Judy root leaf table", kJudyTables + 0x120, {0x00, 0x02, 0x03, 0x04, 0x06, 0x06, 0x08, 0x08}},
    };
    if (!mem::InitImage())
    {
        snprintf(note, noteSize, "GRB.exe's headers are unreadable");
        return false;
    }
    if (mem::SizeOfImage() != kAnalysedSizeOfImage)
    {
        snprintf(note, noteSize, "GRB.exe SizeOfImage 0x%X, analysed build 0x%X (game updated?)", mem::SizeOfImage(),
                 kAnalysedSizeOfImage);
        return false;
    }
    for (const Sig& s : kSigs)
    {
        unsigned char live[8] = {};
        if (!mem::ReadImage(mem::Base() + s.rva, live, sizeof(live)) || memcmp(live, s.bytes, sizeof(live)) != 0)
        {
            snprintf(note, noteSize, "%s at GRB.exe+%IX: %02X %02X %02X %02X %02X %02X %02X %02X", s.name, s.rva, live[0], live[1],
                     live[2], live[3], live[4], live[5], live[6], live[7]);
            return false;
        }
    }
    if (!mem::ReadImage(mem::Base() + kJudyTables, g_tables, sizeof(g_tables)))
    {
        snprintf(note, noteSize, "Judy tables unreadable");
        return false;
    }
    g_tablesOk = true;
    snprintf(note, noteSize, "build check OK");
    return true;
}

uintptr_t JudyGetSlot(uint64_t root, uint64_t key, mem::PageCache* pc)
{
    if (!g_tablesOk || root == 0)
        return 0;
    const uint64_t tag = root & 7;
    if (tag == 1)
    {
        // Root-level leaf: [pop0][keys...][values...]
        const uintptr_t leaf = root & ~7ull;
        uint64_t pop0 = 0;
        if (!R(leaf, &pop0, pc) || pop0 >= 64 || kLeafWTab + pop0 >= sizeof(g_tables))
            return 0;
        uint64_t keys[64];
        const size_t n = static_cast<size_t>(pop0) + 1;
        if (!mem::ReadHeap(leaf + 8, keys, n * 8, pc))
            return 0;
        for (size_t i = 0; i < n; ++i)
        {
            if (keys[i] == key)
                return leaf + 8 * (g_tables[kLeafWTab + pop0] + i);
            if (keys[i] > key)
                return 0;
        }
        return 0;
    }
    if (tag != 3)
        return 0;
    uintptr_t jp = (root & ~7ull) + 8;
    for (int depth = 0; depth < 24; ++depth)
    {
        uint64_t w[2];
        if (!mem::ReadHeap(jp, w, sizeof(w), pc))
            return 0;
        const uint8_t type = static_cast<uint8_t>(w[1] >> 56);
        const uintptr_t addr = w[0] & ~7ull;
        if (type >= 0x08 && type <= 0x0E)
            return 0; // null JP
        if (type >= 0x0F && type <= 0x23)
        {
            // Branches: linear (L), bitmap (B), uncompressed (U); states 2..7 then the root (8).
            const int family = (type - 0x0F) / 7; // 0 L, 1 B, 2 U
            const int state = (type - 0x0F) % 7 + 2;
            if (state <= 6 && ((w[1] ^ key) & DcdMask(state)))
                return 0;
            const uint8_t digit = static_cast<uint8_t>(key >> (8 * (state - 1)));
            if (family == 0)
            {
                uint8_t node[8];
                if (!mem::ReadHeap(addr, node, sizeof(node), pc))
                    return 0;
                const int n = node[0];
                if (n < 1 || n > 7)
                    return 0;
                int found = -1;
                for (int i = 0; i < n; ++i)
                    if (node[1 + i] == digit)
                    {
                        found = i;
                        break;
                    }
                if (found < 0)
                    return 0;
                jp = addr + 8 + 16 * static_cast<uintptr_t>(found);
            }
            else if (family == 1)
            {
                const uintptr_t sub = addr + static_cast<uintptr_t>(digit >> 5) * 16;
                uint32_t bitmap = 0;
                uint64_t jps = 0;
                if (!R(sub, &bitmap, pc) || !R(sub + 8, &jps, pc))
                    return 0;
                const uint32_t bit = 1u << (digit & 31);
                if (!(bitmap & bit))
                    return 0;
                jp = (jps & ~7ull) + 16 * static_cast<uintptr_t>(Popcount32(bitmap & (bit - 1)));
            }
            else
                jp = addr + 16 * static_cast<uintptr_t>(digit);
            continue;
        }
        if (type >= 0x24 && type <= 0x2A)
        {
            // Leaf1..Leaf7: pop0+1 keys of `bytes` bytes each, packed little-endian, then the values.
            const int bytes = type - 0x23;
            if ((w[1] ^ key) & DcdMask(bytes))
                return 0;
            const size_t pop0 = static_cast<size_t>(w[1] & 0xFF), n = pop0 + 1;
            if (kLeafTab[bytes] + pop0 >= sizeof(g_tables))
                return 0;
            uint8_t keys[256 * 7];
            if (!mem::ReadHeap(addr, keys, n * bytes, pc))
                return 0;
            const uint64_t want = key & ((1ull << (8 * bytes)) - 1);
            for (size_t i = 0; i < n; ++i)
            {
                const uint64_t k = PackedKey(keys + i * bytes, bytes);
                if (k == want)
                    return addr + 8 * (g_tables[kLeafTab[bytes] + pop0] + i);
                if (k > want)
                    return 0;
            }
            return 0;
        }
        if (type == 0x2B)
        {
            // Bitmap leaf of 1-byte keys: 4 sub-expanses {u64 bitmap, values}.
            if ((w[1] ^ key) & DcdMask(1))
                return 0;
            const uintptr_t sub = addr + static_cast<uintptr_t>((key & 0xFF) >> 6) * 16;
            uint64_t bitmap = 0, values = 0;
            if (!R(sub, &bitmap, pc) || !R(sub + 8, &values, pc))
                return 0;
            const uint64_t bit = 1ull << (key & 63);
            if (!(bitmap & bit))
                return 0;
            return (values & ~7ull) + 8 * static_cast<uintptr_t>(Popcount64(bitmap & (bit - 1)));
        }
        if (type >= 0x2C && type <= 0x32)
        {
            // One key held in the JP itself; the value is the JP's first word.
            return ((w[1] ^ key) & 0x00FFFFFFFFFFFFFFull) ? 0 : jp;
        }
        if (type >= 0x33 && type <= 0x3B)
        {
            // Immediate keys in the JP's second word: 2-7 one-byte keys, 2-3 two-byte keys, or 2 three-byte keys.
            int bytes, n;
            if (type <= 0x38)
                bytes = 1, n = type - 0x31;
            else if (type <= 0x3A)
                bytes = 2, n = type - 0x37;
            else
                bytes = 3, n = 2;
            const uint8_t* keys = reinterpret_cast<const uint8_t*>(&w[1]);
            const uint64_t want = key & ((1ull << (8 * bytes)) - 1);
            for (int i = 0; i < n; ++i)
            {
                const uint64_t k = PackedKey(keys + i * bytes, bytes);
                if (k == want)
                    return addr + 8 * static_cast<uintptr_t>(i);
                if (k > want)
                    return 0;
            }
            return 0;
        }
        return 0; // a type the game's lookup doesn't handle either
    }
    return 0;
}

bool TablesReady()
{
    uint64_t root = 0;
    return g_tablesOk && mem::ReadImage(mem::Base() + kDbTable, &root) && root != 0 && ((root & 7) == 1 || (root & 7) == 3);
}

uintptr_t FindObject(uint64_t id, mem::PageCache* pc)
{
#ifdef BPAI_TESTS
    {
        auto it = TestObjects().find(id);
        if (it != TestObjects().end())
            return it->second;
    }
#endif
    if (!g_tablesOk || id == 0)
        return 0;
    const uintptr_t table = mem::Base() + kDbTable;
    // 1. The short list.
    uint64_t list = 0;
    uint16_t count = 0;
    if (mem::ReadImage(table + 0x18, &list) && mem::ReadImage(table + 0x22, &count) && list && count && count <= 4096)
    {
        for (uint16_t i = 0; i < count; ++i)
        {
            uint64_t pair[2];
            if (!mem::ReadHeap(list + 16ull * i, pair, sizeof(pair), pc))
                break;
            if (pair[0] == id && pair[1])
                return static_cast<uintptr_t>(pair[1]);
        }
    }
    // 2. The handle registry.
    uint64_t hroot = 0;
    if (mem::ReadImage(mem::Base() + kHandleRegistry + 0x100, &hroot) && hroot)
    {
        if (const uintptr_t slot = JudyGetSlot(hroot, id, pc))
        {
            uint64_t h = 0, obj = 0;
            if (R(slot, &h, pc) && mem::PlausibleHeapPointer(h) && R(h, &obj, pc) && obj)
                return static_cast<uintptr_t>(obj);
        }
    }
    // 3. The main id map.
    uint64_t root = 0;
    if (!mem::ReadImage(table, &root) || !root)
        return 0;
    const uintptr_t slot = JudyGetSlot(root, id, pc);
    uint64_t obj = 0;
    return slot && R(slot, &obj, pc) ? static_cast<uintptr_t>(obj) : 0;
}

uint64_t ObjectId(uintptr_t obj, mem::PageCache* pc)
{
    if (!g_tablesOk || !mem::PlausibleHeapPointer(obj))
        return 0;
    const uintptr_t table = mem::Base() + kDbTable;
    uint64_t list = 0;
    uint16_t count = 0;
    if (mem::ReadImage(table + 0x18, &list) && mem::ReadImage(table + 0x22, &count) && list && count && count <= 4096)
    {
        for (uint16_t i = 0; i < count; ++i)
        {
            uint64_t pair[2];
            if (!mem::ReadHeap(list + 16ull * i, pair, sizeof(pair), pc))
                break;
            if (pair[1] == obj)
                return pair[0];
        }
    }
    uint32_t flags = 0;
    if (!R(obj + 8, &flags, pc))
        return 0;
    const uint32_t index = flags & 0xFFFFF;
    if (((flags >> 30) & 1) && index != 0)
    {
        // The object's handle record: chunk (index-1)>>14, entry (index-1)&0x3FFF, 0x18 bytes {object, counts, id}.
        const uint32_t i = index - 1;
        uint64_t chunks = 0, chunk = 0, rec[3] = {};
        if (!mem::ReadImage(mem::Base() + kHandleChunks, &chunks) || !mem::PlausibleHeapPointer(chunks) ||
            !R(chunks + 16ull * (i >> 14), &chunk, pc) || !mem::PlausibleHeapPointer(chunk) ||
            !mem::ReadHeap(chunk + 0x18ull * (i & 0x3FFF), rec, sizeof(rec), pc) || rec[0] != obj)
            return 0;
        return rec[2];
    }
    uint64_t root = 0;
    if (!mem::ReadImage(table + 8, &root) || !root)
        return 0;
    const uintptr_t slot = JudyGetSlot(root, obj, pc);
    uint64_t id = 0;
    return slot && R(slot, &id, pc) ? id : 0;
}

bool Inspect(uintptr_t obj, ObjectInfo* out, mem::PageCache* pc)
{
    if (!InspectType(obj, out, pc))
        return false;
    out->id = ObjectId(obj, pc);
    return true;
}

bool InspectType(uintptr_t obj, ObjectInfo* out, mem::PageCache* pc)
{
    *out = ObjectInfo{};
    uint64_t vt = 0, getter = 0;
    if (!mem::PlausibleHeapPointer(obj) || !R(obj, &vt, pc) || (vt & 7) || !mem::InConstData(vt) ||
        !mem::ReadImage(vt + 0x28, &getter) || !mem::InCode(getter))
        return false;
    unsigned char code[8];
    if (!mem::ReadImage(getter, code, sizeof(code)) || code[0] != 0x48 || code[2] != 0x05 || code[7] != 0xC3)
        return false;
    int32_t rel = 0;
    memcpy(&rel, code + 3, 4);
    const uintptr_t target = static_cast<uintptr_t>(getter) + 7 + rel;
    uint64_t ti = 0;
    if (code[1] == 0x8B) // mov rax, [rip+x]: the TypeInfo pointer is in a global
    {
        if (!mem::InData(target) || !mem::ReadImage(target, &ti))
            return false;
    }
    else if (code[1] == 0x8D) // lea rax, [rip+x]: the TypeInfo itself
        ti = target;
    else
        return false;
    uint32_t cls = 0;
    uint16_t props = 0;
    if (!mem::InData(ti) || !mem::ReadImage(ti + 0x2C, &cls) || !mem::ReadImage(ti + 0xC0, &props) || props > 4096)
        return false;
    out->vtable = static_cast<uintptr_t>(vt);
    out->typeInfo = static_cast<uintptr_t>(ti);
    out->classHash = cls;
    return true;
}

bool Validate(uintptr_t obj, uint64_t expectedId, uint32_t expectedClass, ObjectInfo* out, bool* idUnknown, mem::PageCache* pc)
{
    if (!Inspect(obj, out, pc) || out->classHash != expectedClass)
        return false;
    if (idUnknown)
        *idUnknown = out->id == 0;
    return out->id == 0 || out->id == expectedId;
}

uintptr_t TypeByHash(uint32_t hash, mem::PageCache* pc)
{
#ifdef BPAI_TESTS
    {
        auto it = TestTypes().find(hash);
        if (it != TestTypes().end())
            return it->second;
    }
#endif
    uint64_t root = 0;
    if (!hash || !mem::ReadImage(mem::Base() + kTypeByHash, &root) || !root)
        return 0;
    const uintptr_t slot = JudyGetSlot(root, hash, pc);
    uint64_t ti = 0;
    uint32_t cls = 0;
    if (!slot || !R(slot, &ti, pc) || !mem::InData(ti) || !mem::ReadImage(ti + 0x2C, &cls) || cls != hash)
        return 0;
    return static_cast<uintptr_t>(ti);
}

uintptr_t NullHandle() { return mem::Base() + kNullHandle; }

#ifdef BPAI_TESTS
void SetTablesForTest(const uint8_t* bytes, size_t size)
{
    memset(g_tables, 0, sizeof(g_tables));
    memcpy(g_tables, bytes, size < sizeof(g_tables) ? size : sizeof(g_tables));
    g_tablesOk = true;
}
void SetObjectForTest(uint64_t id, uintptr_t obj) { TestObjects()[id] = obj; }
void SetTypeForTest(uint32_t hash, uintptr_t ti) { TestTypes()[hash] = ti; }
#endif

bool ReadHandle(uintptr_t handle, uintptr_t* obj, uint64_t* id, mem::PageCache* pc)
{
    *obj = 0;
    *id = 0;
    if (handle == NullHandle())
        return true;
    uint64_t rec[3];
    if (!mem::PlausibleHeapPointer(handle) || !mem::ReadHeap(handle, rec, sizeof(rec), pc))
        return false;
    const int32_t flags = static_cast<int32_t>(rec[1] >> 32);
    *obj = flags < 0 ? static_cast<uintptr_t>(rec[0]) : 0;
    *id = rec[2];
    return true;
}

} // namespace bpai::db
