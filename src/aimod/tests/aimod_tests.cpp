// Offline tests for the GRB AI Tuner engine pieces that don't need the game: the Judy reader (synthetic tries laid out
// the way GRB.exe+10DE60 reads them, with the game's own leaf value-offset table bytes), the reflection walk on
// synthetic TypeInfos / objects, field paths, value conversions, the write guard, settings and the catalogue.
// Build + run: src\aimod\tests\build_tests.ps1

#include "../catalogue.h"
#include "../db.h"
#include "../mem.h"
#include "../reflect.h"
#include "../settings.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace bpai;

namespace {

int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            ++g_pass;                                                                                                  \
        else                                                                                                           \
        {                                                                                                              \
            ++g_fail;                                                                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
        }                                                                                                              \
    } while (0)

// GRB.exe+455EA18, 0x140 bytes (from the analysed dump).
const uint8_t kTables[0x140] = {
    0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x02, 0x03, 0x03,
    0x03, 0x03, 0x03, 0x03, 0x03, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a,
    0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x01, 0x02, 0x02, 0x02, 0x03, 0x03, 0x03, 0x04, 0x04, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09,
    0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x0d, 0x12, 0x12, 0x12, 0x12, 0x12, 0x12, 0x12, 0x12, 0x12, 0x12, 0x12, 0x12, 0x00,
    0x00, 0x01, 0x01, 0x02, 0x02, 0x04, 0x04, 0x04, 0x05, 0x05, 0x05, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x10, 0x10,
    0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x15, 0x15, 0x15, 0x15, 0x15, 0x15, 0x15, 0x15, 0x15, 0x15, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x02, 0x02, 0x02, 0x03, 0x04, 0x04, 0x06, 0x06, 0x06, 0x09, 0x09, 0x09, 0x09, 0x09, 0x0c, 0x0c, 0x0c, 0x0c, 0x0c, 0x12, 0x12, 0x12, 0x12,
    0x12, 0x12, 0x12, 0x12, 0x12, 0x19, 0x19, 0x19, 0x19, 0x19, 0x19, 0x19, 0x19, 0x19, 0x19, 0x19, 0x00, 0x01, 0x03, 0x03, 0x03, 0x05, 0x05, 0x06,
    0x06, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0e, 0x0e, 0x0e, 0x0e, 0x0e, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x1b, 0x1b, 0x1b, 0x1b, 0x1b,
    0x1b, 0x1b, 0x1b, 0x1b, 0x1b, 0x00, 0x00, 0x00, 0x00, 0x01, 0x03, 0x03, 0x05, 0x05, 0x07, 0x07, 0x07, 0x0b, 0x0b, 0x0b, 0x0b, 0x0f, 0x0f, 0x0f,
    0x0f, 0x0f, 0x16, 0x16, 0x16, 0x16, 0x16, 0x16, 0x16, 0x16, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x02, 0x03, 0x04, 0x06, 0x06, 0x08, 0x08, 0x0c, 0x0c, 0x0c, 0x0c, 0x10, 0x10, 0x10, 0x10, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
};

// Heap blocks for the synthetic tries (16-byte aligned, zeroed, never freed during the test).
uint64_t* Block(size_t qwords)
{
    void* p = VirtualAlloc(nullptr, qwords * 8 + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    return static_cast<uint64_t*>(p);
}

void SetJp(uint64_t* jp, uint64_t addr, uint64_t dcdPop, uint8_t type)
{
    jp[0] = addr;
    jp[1] = (dcdPop & 0x00FFFFFFFFFFFFFFull) | (static_cast<uint64_t>(type) << 56);
}

void TestJudyLeafW()
{
    // Root-level leaf (tag 1): pop0 2, keys at qwords 1..3, values from table[0x121 + 2] = 4.
    uint64_t* leaf = Block(16);
    leaf[0] = 2;
    leaf[1] = 0x100;
    leaf[2] = 0x2000000001ull;
    leaf[3] = 0x300000000000ull;
    CHECK(kTables[0x121 + 2] == 4);
    leaf[4] = 0xAAA;
    leaf[5] = 0xBBB;
    leaf[6] = 0xCCC;
    const uint64_t root = reinterpret_cast<uint64_t>(leaf) | 1;
    mem::PageCache pc;
    uintptr_t s = db::JudyGetSlot(root, 0x2000000001ull, &pc);
    CHECK(s && *reinterpret_cast<uint64_t*>(s) == 0xBBB);
    s = db::JudyGetSlot(root, 0x300000000000ull, &pc);
    CHECK(s && *reinterpret_cast<uint64_t*>(s) == 0xCCC);
    CHECK(db::JudyGetSlot(root, 0x2000000002ull, &pc) == 0);
    CHECK(db::JudyGetSlot(root, 0x50, &pc) == 0);
    CHECK(db::JudyGetSlot(reinterpret_cast<uint64_t>(leaf) | 5, 0x100, &pc) == 0); // unknown tag
}

void TestJudyBranches()
{
    // key bytes: b7=0 (root BranchL), b6=0 (BranchB, state 7), b5 = digit of a BranchU (state 6), then per digit:
    //  1: Leaf4 with three keys     2: Leaf3     3: IMMED_1_03     4: IMMED_01     5: LeafB1     6: Leaf7
    const uint64_t K1 = 0x000001BC67BF6D98ull, K1b = 0x000001BC67BF6DA0ull, K1n = 0x000001BC67BF6D99ull;
    const uint64_t K2 = 0x000002AA00001234ull;
    const uint64_t K3 = 0x0000030000000020ull;
    const uint64_t K4 = 0x0000041122334455ull;
    const uint64_t K5 = 0x0000050000000041ull;
    const uint64_t K6 = 0x000006F1E2D3C4B5ull;

    uint64_t* jpm = Block(4);  // {pop0, top JP}
    uint64_t* bl = Block(16);  // BranchL node: {n, expanse[7]}, jp[7]
    uint64_t* bb = Block(16);  // BranchB: 8 sub-expanses {u32 bitmap, jp array}
    uint64_t* bbj = Block(4);  // BranchB's jp array
    uint64_t* bu = Block(512); // BranchU: 256 JPs

    SetJp(jpm + 1, reinterpret_cast<uint64_t>(bl), 0, 0x15);          // root BranchL
    reinterpret_cast<uint8_t*>(bl)[0] = 1;                             // one JP
    reinterpret_cast<uint8_t*>(bl)[1] = 0x00;                          // digit b7 = 0
    SetJp(bl + 1, reinterpret_cast<uint64_t>(bb), 0, 0x1B);           // -> BranchB state 7
    reinterpret_cast<uint32_t*>(bb)[0] = 1u << 0;                      // sub-expanse 0: digit b6 = 0
    bb[1] = reinterpret_cast<uint64_t>(bbj);
    SetJp(bbj, reinterpret_cast<uint64_t>(bu), K1 & 0x00FF000000000000ull, 0x21); // BranchU state 6 (DCD byte 6)

    // digit 1: Leaf4 (state 5 below), keys low 4 bytes, pop0 2 -> values at qword table[0x79 + 2] = 2
    uint64_t* l4 = Block(8);
    const uint32_t keys4[3] = {0x67BF6D90u, 0x67BF6D98u, 0x67BF6DA0u};
    memcpy(l4, keys4, sizeof(keys4));
    CHECK(kTables[0x79 + 2] == 2);
    l4[2] = 0x1110;
    l4[3] = 0x1111;
    l4[4] = 0x1112;
    SetJp(bu + 2 * 1, reinterpret_cast<uint64_t>(l4), (K1 & 0x00FFFFFF00000000ull) | 2, 0x27);

    // digit 2: Leaf3 (3-byte keys packed little-endian), pop0 1 -> values at table[0x49 + 1]
    uint64_t* l3 = Block(8);
    uint8_t* l3b = reinterpret_cast<uint8_t*>(l3);
    l3b[0] = 0x00, l3b[1] = 0x10, l3b[2] = 0x00; // 0x001000
    l3b[3] = 0x34, l3b[4] = 0x12, l3b[5] = 0x00; // 0x001234
    const int off3 = kTables[0x49 + 1];
    l3[off3 + 0] = 0x2220;
    l3[off3 + 1] = 0x2221;
    SetJp(bu + 2 * 2, reinterpret_cast<uint64_t>(l3), (K2 & 0x00FFFFFFFF000000ull) | 1, 0x26);

    // digit 3: IMMED_1_03 (type 0x34): 1-byte keys 0x10 0x20 0x30 in the JP, values in a block
    uint64_t* iv = Block(4);
    iv[0] = 0x3330, iv[1] = 0x3331, iv[2] = 0x3332;
    bu[2 * 3] = reinterpret_cast<uint64_t>(iv);
    bu[2 * 3 + 1] = 0x10ull | (0x20ull << 8) | (0x30ull << 16) | (0x34ull << 56);

    // digit 4: IMMED_01 (type 0x2C): the whole key in the JP, the value in its first word
    SetJp(bu + 2 * 4, 0x4444, K4, 0x2C);

    // digit 5: LeafB1 (type 0x2B): bitmap leaf of byte 0
    uint64_t* lb = Block(8);
    uint64_t* lbv = Block(4);
    lb[2] = 1ull << (0x41 & 63); // sub-expanse 1 (0x40-0x7F)
    lb[3] = reinterpret_cast<uint64_t>(lbv);
    lbv[0] = 0x5550;
    SetJp(bu + 2 * 5, reinterpret_cast<uint64_t>(lb), K5 & 0x00FFFFFFFFFFFF00ull, 0x2B);

    // digit 6: Leaf7 (type 0x2A), pop0 0 -> values at table[0xF9 + 0]
    uint64_t* l7 = Block(8);
    const uint64_t k7 = K6 & 0x00FFFFFFFFFFFFFFull;
    memcpy(l7, &k7, 7);
    l7[kTables[0xF9]] = 0x6660;
    SetJp(bu + 2 * 6, reinterpret_cast<uint64_t>(l7), 0, 0x2A);

    const uint64_t root = reinterpret_cast<uint64_t>(jpm) | 3;
    mem::PageCache pc;
    auto get = [&](uint64_t key) -> uint64_t {
        const uintptr_t s = db::JudyGetSlot(root, key, &pc);
        return s ? *reinterpret_cast<uint64_t*>(s) : 0;
    };
    CHECK(get(K1) == 0x1111);
    CHECK(get(K1b) == 0x1112);
    CHECK(get(K1n) == 0);
    CHECK(get(K2) == 0x2221);
    CHECK(get(K3) == 0x3331);
    CHECK(get(K4) == 0x4444);
    CHECK(get(K5) == 0x5550);
    CHECK(get(K6) == 0x6660);
    CHECK(get(0x0000070000000000ull) == 0);   // empty BranchU slot (type 0)
    CHECK(get(0x0100010000000000ull) == 0);   // root digit not in the BranchL
    CHECK(get(0x0001010000000000ull) == 0);   // BranchB bit not set
    CHECK(get(0x000001BD67BF6D98ull) == 0);   // Leaf4 DCD mismatch (byte 4)
    CHECK(get(0x0000041122334456ull) == 0);   // IMMED_01 mismatch
    CHECK(get(0x0000050000000042ull) == 0);   // LeafB1 bit not set

    // The root BranchU shortcut (type 0x23) and a BranchU at state 7 (0x22).
    uint64_t* jpm2 = Block(4);
    uint64_t* ru = Block(512);
    uint64_t* u7 = Block(512);
    SetJp(jpm2 + 1, reinterpret_cast<uint64_t>(ru), 0, 0x23);
    SetJp(ru + 2 * 0, reinterpret_cast<uint64_t>(u7), 0, 0x22);
    SetJp(u7 + 2 * 1, 0x7777, 0x0001020304050607ull, 0x2C);
    const uint64_t root2 = reinterpret_cast<uint64_t>(jpm2) | 3;
    const uintptr_t s2 = db::JudyGetSlot(root2, 0x0001020304050607ull, &pc);
    CHECK(s2 && *reinterpret_cast<uint64_t*>(s2) == 0x7777);
    CHECK(db::JudyGetSlot(root2, 0x0001020304050608ull, &pc) == 0);
    CHECK(db::JudyGetSlot(0, 1, &pc) == 0);
}

// ---- reflection on synthetic types ----

struct FakeTypeInfo
{
    uint8_t bytes[0xD0];
};
FakeTypeInfo g_parentTi{}, g_ti{};
unsigned char g_parentProps[0x38 * 1];
unsigned char g_props[0x38 * 7];
const void* volatile g_tiPtr = nullptr;

extern "C" __declspec(noinline) const void* FakeGetTypeInfo() { return g_tiPtr; }
extern "C" __declspec(noinline) void FakeNop() {}
const void* const kFakeVtable[8] = {
    reinterpret_cast<const void*>(&FakeNop), reinterpret_cast<const void*>(&FakeNop), reinterpret_cast<const void*>(&FakeNop),
    reinterpret_cast<const void*>(&FakeNop), reinterpret_cast<const void*>(&FakeNop), reinterpret_cast<const void*>(&FakeGetTypeInfo),
    reinterpret_cast<const void*>(&FakeNop), reinterpret_cast<const void*>(&FakeNop)};

void MakeProp(unsigned char* e, uint32_t hash, uint8_t kind, uint8_t ek, uint32_t off, uint32_t fixedCount, uint32_t flags)
{
    const uint64_t q0 = (static_cast<uint64_t>(kind) << 48) | (static_cast<uint64_t>(ek) << 55) | (static_cast<uint64_t>(fixedCount) << 32);
    const uint64_t q1 = (static_cast<uint64_t>(off) << 18) | kind;
    memcpy(e, &q0, 8);
    memcpy(e + 8, &q1, 8);
    memcpy(e + 0x30, &flags, 4);
    memcpy(e + 0x34, &hash, 4);
}

void SetType(FakeTypeInfo& t, const void* props, uint16_t count, uint32_t cls, uint64_t size, const void* parent)
{
    const uint64_t p = reinterpret_cast<uint64_t>(props), par = reinterpret_cast<uint64_t>(parent);
    memcpy(t.bytes + 0x00, &p, 8);
    memcpy(t.bytes + 0x2C, &cls, 4);
    memcpy(t.bytes + 0x30, &size, 8);
    memcpy(t.bytes + 0x48, &par, 8);
    memcpy(t.bytes + 0xC0, &count, 2);
}

void TestReflection()
{
    CHECK(mem::InitImage());
    // Parent: a bool at +0x10. Class: TeleportDistance float +0x18, bool +0x1C, float[4] +0x20, dynamic float array +0x30,
    // int +0x40, vec3 +0x44, a setter-only field.
    MakeProp(g_parentProps, 0x11111111, 0x00, 0, 0x10, 0, 0x02000001);
    SetType(g_parentTi, g_parentProps, 1, 0x3ACD0B62, 0x18, nullptr);
    MakeProp(g_props + 0x38 * 0, 0x0CCD405F, 0x0A, 0, 0x18, 0, 0x02000001);
    MakeProp(g_props + 0x38 * 1, 0xFFCE24B0, 0x00, 0, 0x1C, 0, 0x02000001);
    MakeProp(g_props + 0x38 * 2, 0xE817ECA5, 0x17, 0x0A, 0x20, 4, 0x02000001);
    MakeProp(g_props + 0x38 * 3, 0xE8F170D2, 0x1D, 0x0A, 0x30, 0, 0x02000001);
    MakeProp(g_props + 0x38 * 4, 0x22222222, 0x06, 0, 0x40, 0, 0x02000001);
    MakeProp(g_props + 0x38 * 5, 0x33333333, 0x0C, 0, 0x44, 0, 0x02000001);
    MakeProp(g_props + 0x38 * 6, 0x44444444, 0x0A, 0, 0x50, 0, 0x02000011); // flags & 0x10: setter only
    SetType(g_ti, g_props, 7, 0xBD3987FB, 0x58, &g_parentTi);
    g_tiPtr = &g_ti;

    CHECK(mem::InConstData(reinterpret_cast<uintptr_t>(kFakeVtable)));
    CHECK(mem::InCode(reinterpret_cast<uintptr_t>(&FakeGetTypeInfo)));
    CHECK(mem::InData(reinterpret_cast<uintptr_t>(&g_ti)));
    const unsigned char* code = reinterpret_cast<const unsigned char*>(&FakeGetTypeInfo);
    const bool movRet = code[0] == 0x48 && code[1] == 0x8B && code[2] == 0x05 && code[7] == 0xC3;
    if (!movRet)
        printf("note: the compiler didn't emit 'mov rax,[rip+x]; ret' for the fake getter: Inspect checks skipped\n");

    uint64_t* obj = Block(16);
    obj[0] = reinterpret_cast<uint64_t>(kFakeVtable);
    float tele = 15.0f;
    memcpy(reinterpret_cast<char*>(obj) + 0x18, &tele, 4);
    reinterpret_cast<uint8_t*>(obj)[0x1C] = 1;
    const float arr[4] = {50, 51, 52, 53};
    memcpy(reinterpret_cast<char*>(obj) + 0x20, arr, sizeof(arr));
    float* dyn = reinterpret_cast<float*>(Block(4));
    dyn[0] = 101, dyn[1] = 102, dyn[2] = 103;
    const uint64_t dynPtr = reinterpret_cast<uint64_t>(dyn);
    const uint32_t dynCount = 3u << 16;
    memcpy(reinterpret_cast<char*>(obj) + 0x30, &dynPtr, 8);
    memcpy(reinterpret_cast<char*>(obj) + 0x38, &dynCount, 4);
    const int32_t iv = -7;
    memcpy(reinterpret_cast<char*>(obj) + 0x40, &iv, 4);
    const float v3[3] = {1, 2, 3};
    memcpy(reinterpret_cast<char*>(obj) + 0x44, v3, sizeof(v3));

    mem::PageCache pc;
    if (movRet)
    {
        db::ObjectInfo info;
        CHECK(db::Inspect(reinterpret_cast<uintptr_t>(obj), &info, &pc));
        CHECK(info.classHash == 0xBD3987FB);
        CHECK(info.typeInfo == reinterpret_cast<uintptr_t>(&g_ti));
        CHECK(info.vtable == reinterpret_cast<uintptr_t>(kFakeVtable));
    }
    const uintptr_t ti = reinterpret_cast<uintptr_t>(&g_ti);
    reflect::Prop p;
    CHECK(reflect::FindProp(ti, 0x11111111, &p) && p.offset == 0x10 && p.owner == reinterpret_cast<uintptr_t>(&g_parentTi));
    CHECK(reflect::FindProp(ti, 0x44444444, &p) && p.setterOnly);
    CHECK(reflect::FindProp(ti, 0xE817ECA5, &p) && p.kind == 0x17 && p.elemKind == 0x0A && p.fixedCount == 4);

    std::vector<reflect::FieldRow> rows;
    CHECK(reflect::Enumerate(reinterpret_cast<uintptr_t>(obj), ti, &rows, &pc));
    int leaves = 0, editable = 0;
    for (const auto& r : rows)
    {
        leaves += r.leaf ? 1 : 0;
        editable += r.editable ? 1 : 0;
    }
    // leaves: parent bool, float, bool, 4 + 3 array elements, int, 3 vector components = 14
    CHECK(leaves == 14);
    CHECK(editable == 14);
    CHECK(rows.size() == 14 + 3 + 1); // + headers (fixed array, dynamic array, vec3) + the setter-only row
    CHECK(rows.front().hash == 0x11111111); // sorted by offset: the parent's field first

    reflect::Leaf leaf;
    std::string err;
    CHECK(reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "0CCD405F", &leaf, &err, &pc));
    CHECK(leaf.address == reinterpret_cast<uintptr_t>(obj) + 0x18 && leaf.kind == 0x0A && leaf.editable);
    CHECK(reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "e817eca5[3]", &leaf, &err, &pc));
    CHECK(leaf.address == reinterpret_cast<uintptr_t>(obj) + 0x2C);
    CHECK(reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "E8F170D2[2]", &leaf, &err, &pc));
    CHECK(leaf.address == reinterpret_cast<uintptr_t>(dyn) + 8);
    CHECK(!reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "E8F170D2[3]", &leaf, &err, &pc)); // out of range
    CHECK(reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "33333333[2]", &leaf, &err, &pc));
    CHECK(leaf.address == reinterpret_cast<uintptr_t>(obj) + 0x4C && leaf.kind == 0x0A);
    CHECK(!reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "44444444", &leaf, &err, &pc)); // setter only
    CHECK(!reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "DEADBEEF", &leaf, &err, &pc));
    CHECK(!reflect::Resolve(reinterpret_cast<uintptr_t>(obj), ti, "0CCD405F[0]", &leaf, &err, &pc));

    // Values and the write guard.
    uint64_t raw = 0;
    CHECK(reflect::ReadRaw(reinterpret_cast<uintptr_t>(obj) + 0x40, 0x06, &raw, &pc) && reflect::RawToDouble(0x06, raw) == -7.0);
    CHECK(reflect::DoubleToRaw(0x0A, 20.0, &raw));
    CHECK(mem::WriteHeap(reinterpret_cast<uintptr_t>(obj) + 0x18, &raw, 4));
    float now = 0;
    memcpy(&now, reinterpret_cast<char*>(obj) + 0x18, 4);
    CHECK(now == 20.0f);
    CHECK(!mem::WriteHeap(reinterpret_cast<uintptr_t>(&g_ti), &raw, 4));      // inside the exe image: refused
    CHECK(!mem::WriteHeap(reinterpret_cast<uintptr_t>(kFakeVtable), &raw, 4)); // read-only image data: refused
    void* ro = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READONLY);
    CHECK(!mem::WriteHeap(reinterpret_cast<uintptr_t>(ro), &raw, 4));         // read-only heap page: refused
    CHECK(!mem::WriteHeap(0x1000, &raw, 4));
    uint64_t dummy;
    CHECK(!mem::ReadHeap(0x10, &dummy, 8, &pc));
}

void TestValues()
{
    uint64_t raw = 0;
    CHECK(reflect::DoubleToRaw(0x00, 2.0, &raw) && raw == 1);
    CHECK(reflect::DoubleToRaw(0x02, -128, &raw) && reflect::RawToDouble(0x02, raw) == -128);
    CHECK(!reflect::DoubleToRaw(0x01, 256, &raw));
    CHECK(!reflect::DoubleToRaw(0x0A, NAN, &raw));
    CHECK(reflect::DoubleToRaw(0x19, 3, &raw) && raw == 3);
    CHECK(reflect::DoubleToRaw(0x07, 4294967295.0, &raw) && raw == 0xFFFFFFFFull);
    CHECK(reflect::FormatValue(0x0A, 0x41700000) == "15");
    CHECK(reflect::FormatValue(0x00, 0) == "false");
    std::vector<std::pair<uint32_t, int>> segs;
    CHECK(reflect::ParsePath("88588E15[0].37D0E5B8", &segs) && segs.size() == 2 && segs[0].second == 0 && segs[1].first == 0x37D0E5B8);
    CHECK(!reflect::ParsePath("88588E15[", &segs));
    CHECK(!reflect::ParsePath("88588E1", &segs));
    CHECK(!reflect::ParsePath("88588E15.", &segs));
    CHECK(!reflect::ParsePath("", &segs));
}

void TestCatalogue()
{
    CHECK(catalogue::Count() > 1000);
    const int i = catalogue::Find(0x000001BC67BF6D98ull);
    CHECK(i >= 0 && strcmp(catalogue::At(i).name, "DBAIFollowConfig_Teammate") == 0);
    CHECK(i >= 0 && strcmp(catalogue::At(i).section, "Teammates") == 0 && catalogue::At(i).staticTeamUsers > 0);
    CHECK(catalogue::NameOf(0x0CCD405F) && strcmp(catalogue::NameOf(0x0CCD405F), "TeleportDistance") == 0);
    CHECK(catalogue::NameOf(0xBD3987FB) && strcmp(catalogue::NameOf(0xBD3987FB), "DBAIFollowConfig") == 0);
    CHECK(catalogue::PathLabel("E817ECA5[3]") == "SuspiciousThreshold[3]");
    CHECK(catalogue::PathLabel("12345678[12345678]").find("[12345678]") != std::string::npos);
    const int root = catalogue::Find(0x0000002FD45568CDull);
    CHECK(root >= 0 && catalogue::IsTeammateRoot(catalogue::At(root)));
    for (uint32_t h : {0xE817ECA5u, 0xE8F170D2u, 0x23A37A00u, 0x1FAE4559u, 0x8B8E8A9Cu, 0x3446C27Du})
        CHECK(catalogue::NameOf(h) != nullptr);
}

// The fill-time curves are catalogued (one hop from the visual detection configs), in the right sections, with users
// counted through the configs; the escorted allies' autofollow configs are not teammates'.
void TestCurveCatalogue()
{
    const int team = catalogue::Find(0x00000140E706A6B3ull); // Teammate_DetectionSpeed
    CHECK(team >= 0 && catalogue::At(team).classHash == 0x0165AE97 && strcmp(catalogue::At(team).section, "Teammates") == 0);
    CHECK(team >= 0 && strcmp(catalogue::At(team).group, "Detection curves") == 0 && catalogue::At(team).staticTeamUsers > 0 &&
          catalogue::At(team).staticOtherUsers == 0);
    const int enemy = catalogue::Find(0x0000017E9F8EDBBDull); // MinimumTimeToFill_Idle_GXPU
    CHECK(enemy >= 0 && strcmp(catalogue::At(enemy).section, "Enemies") == 0 && strcmp(catalogue::At(enemy).group, "Visual detection curves") == 0);
    CHECK(enemy >= 0 && catalogue::At(enemy).staticTeamUsers == 0 && catalogue::At(enemy).staticOtherUsers > 0);
    CHECK(catalogue::Find(0x0000017E9F8EDBC2ull) >= 0); // MaximumTimeToFill_Idle_GXPU
    int autofollowInTeam = 0, autofollow = 0;
    for (int i = 0; i < catalogue::Count(); ++i)
        if (strstr(catalogue::At(i).name, "Autofollow") && catalogue::At(i).classHash == 0xBD3987FB)
        {
            ++autofollow;
            autofollowInTeam += strcmp(catalogue::At(i).section, "Teammates") == 0 ? 1 : 0;
        }
    CHECK(autofollow == 5 && autofollowInTeam == 0);
    // The curve's names (coherent CRC32 matches, reviewed): its point struct and members, its range, the config's slots.
    CHECK(catalogue::PathLabel("17E626E4[2].80D9E6AC[1]") == "17E626E4[2].pos[1]");
    CHECK(catalogue::PathLabel("17E626E4[0].E770E959[1]") == "17E626E4[0].previousTangent[1]");
    for (uint32_t h : {0xEFF1719Cu, 0x4B41D04Bu, 0x46C7AF14u, 0x544C4B7Bu, 0x689BCFFEu, 0x28D4B788u, 0x2C50D324u})
        CHECK(catalogue::NameOf(h) != nullptr);
}

// Reads check their pages first: an unreadable page is a plain false, never an exception (which every vectored handler
// in the game -- the protection's, the VR mod's crash log -- would see).
LONG g_faults = 0;
LONG CALLBACK CountFaults(EXCEPTION_POINTERS* e)
{
    const DWORD c = e->ExceptionRecord->ExceptionCode;
    if (c == EXCEPTION_ACCESS_VIOLATION || c == STATUS_GUARD_PAGE_VIOLATION)
        InterlockedIncrement(&g_faults);
    return EXCEPTION_CONTINUE_SEARCH;
}
alignas(4096) unsigned char g_imagePages[3 * 4096] = {1};

void TestPageChecks()
{
    CHECK(mem::InitImage());
    void* veh = AddVectoredExceptionHandler(1, CountFaults);
    // An image page made no-access (as the protection's may be while it unpacks), never read before.
    unsigned char* page = g_imagePages + 4096;
    DWORD old = 0;
    CHECK(mem::InImage(reinterpret_cast<uintptr_t>(page)) && VirtualProtect(page, 4096, PAGE_NOACCESS, &old));
    uint64_t v = 0;
    const LONG before = g_faults;
    CHECK(!mem::ReadImage(reinterpret_cast<uintptr_t>(page), &v, sizeof(v)));
    CHECK(!mem::ReadImage(reinterpret_cast<uintptr_t>(page) - 4, &v, sizeof(v))); // (straddling into it)
    CHECK(!mem::Read(reinterpret_cast<uintptr_t>(page), &v, sizeof(v)));
    // A heap guard page.
    unsigned char* guard = static_cast<unsigned char*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_GUARD));
    CHECK(!mem::Read(reinterpret_cast<uintptr_t>(guard), &v, sizeof(v)));
    CHECK(!mem::ReadHeap(reinterpret_cast<uintptr_t>(guard), &v, sizeof(v), nullptr));
    CHECK(g_faults == before); // no exception raised by any of them
    // Readable again: read (and remembered) normally.
    DWORD unused = 0;
    CHECK(VirtualProtect(page, 4096, old, &unused));
    page[0] = 0x5A;
    unsigned char b = 0;
    CHECK(mem::ReadImage(reinterpret_cast<uintptr_t>(page), &b, 1) && b == 0x5A);
    CHECK(g_faults == before);
    RemoveVectoredExceptionHandler(veh);
    // Hook detection on our own functions' first bytes.
    unsigned char* code = static_cast<unsigned char*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    const unsigned char plain[12] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x90, 0x90};
    memcpy(code, plain, 12);
    CHECK(!mem::CodeLooksHooked(code));
    code[0] = 0xE9; // jmp rel32 (MinHook)
    CHECK(mem::CodeLooksHooked(code));
    code[0] = 0xFF, code[1] = 0x25; // jmp [rip]
    CHECK(mem::CodeLooksHooked(code));
    code[0] = 0x48, code[1] = 0xB8, code[10] = 0xFF, code[11] = 0xE0; // mov rax, imm64; jmp rax
    CHECK(mem::CodeLooksHooked(code));
    CHECK(!mem::CodeLooksHooked(nullptr));
}

void TestScaleLimits()
{
    settings::Data d;
    d.scales["enemyaimtime"] = 10.0;
    d.scales["TEAMMATEDETECTIONSPEED"] = 0.5;
    d.scales["Unknown"] = 2.0;
    d.scales["EnemyDetectionSpeed"] = 1.0;
    std::vector<settings::ScaleLimit> limits = {{"EnemyAimTime", 0.1, 4.0}, {"TeammateDetectionSpeed", 0.25, 4.0}, {"EnemyDetectionSpeed", 0.25, 4.0}};
    std::vector<std::string> notes;
    settings::NormalizeScales(&d, limits, &notes);
    CHECK(d.scales.size() == 2);
    CHECK(d.scales.count("EnemyAimTime") && d.scales.at("EnemyAimTime") == 4.0);
    CHECK(d.scales.count("TeammateDetectionSpeed") && d.scales.at("TeammateDetectionSpeed") == 0.5);
    CHECK(notes.size() >= 3); // clamped, unknown, two renamed
}

void TestSettings()
{
    unsigned vk, mods;
    CHECK(settings::ParseHotkey("Ctrl+F10", &vk, &mods) && vk == VK_F10 && mods == 1);
    CHECK(settings::ParseHotkey("ctrl+shift+insert", &vk, &mods) && vk == VK_INSERT && mods == 3);
    CHECK(settings::FormatHotkey(VK_F10, 1) == "Ctrl+F10");
    CHECK(!settings::ParseHotkey("Hyper+F1", &vk, &mods));
    // Round trip through the real file name in this exe's folder (the tests run from src\aimod\build\tests).
    settings::Data d;
    d.enabled = true;
    d.hotkey = "Alt+F7";
    d.scales["EnemyAimTime"] = 0.5;
    d.overrides.push_back({0x000001BC67BF6D98ull, "0CCD405F", 20.0});
    d.overrides.push_back({0x0000007F18D6B789ull, "88588E15[2].37D0E5B8", -1.25});
    // (2026-12-20) Behaviour profiles: [Behaviour] and [Profile: <name>] sections, in the given layout's order
    d.activeProfile = "Assault pair";
    d.profileHotkey = "None";
    d.profiles.push_back({"Assault pair", {{"ClearedHotReturn", 40.0}, {"CombatSpacing", 0.6}, {"FutureKey", 2.0}}});
    d.profiles.push_back({"Close support", {{"ClearedHotRadius", 15.0}}});
    const std::vector<settings::ProfileLine> layout = {{"CombatSpacing", "Teammates - Positioning", "Spacing in combat"},
                                                       {"ClearedHotReturn", "Cleared hot", "Cleared hot: bring teammates back"}};
    CHECK(settings::Save(d, [](uint64_t, const std::string& p) { return catalogue::PathLabel(p); }, &layout));
    std::string note;
    const settings::Data e = settings::Load(&note);
    CHECK(e.enabled && e.hotkey == "Alt+F7" && e.scales.count("EnemyAimTime") && e.scales.at("EnemyAimTime") == 0.5);
    CHECK(e.overrides.size() == 2 && e.overrides[1].path == "88588E15[2].37D0E5B8" && e.overrides[1].value == -1.25);
    CHECK(e.activeProfile == "Assault pair" && e.profileHotkey == "None" && e.profiles.size() == 2);
    CHECK(e.profiles.size() == 2 && e.profiles[0].name == "Assault pair" && e.profiles[0].values.size() == 3 &&
          e.profiles[0].values.at("ClearedHotReturn") == 40.0 && e.profiles[0].values.at("FutureKey") == 2.0 &&
          e.profiles[1].name == "Close support" && e.profiles[1].values.at("ClearedHotRadius") == 15.0);
    DeleteFileA(settings::Path().c_str());
}

} // namespace

int main()
{
    db::SetTablesForTest(kTables, sizeof(kTables));
    TestJudyLeafW();
    TestJudyBranches();
    TestReflection();
    TestValues();
    TestCatalogue();
    TestCurveCatalogue();
    TestPageChecks();
    TestScaleLimits();
    TestSettings();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
