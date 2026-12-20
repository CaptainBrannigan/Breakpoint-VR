#pragma once
// The game's data objects (DB records), found by their 64-bit object id WITHOUT calling the game: the id tables are
// read as data, the way the game's own lookup GRB.exe+223480 walks them (decompiled; see NOTES.md "DB lookup"):
//   1. the short list at table+0x18 (u16 count at +0x22) of {id, object} pairs;
//   2. the handle registry GRB.exe+50A5F40: its id map at +0x100 -> handle record -> object;
//   3. the main id map at table+0 (table = GRB.exe+5968470) -> object.
// The id maps are Judy arrays (64-bit keys); JudyGet below is a read-only port of the game's lookup GRB.exe+10DE60.
// Everything is read without the game's lock (GRB.exe+50A5FF8), so every read is page-checked and guarded and every
// result is validated: an object must have a vtable in GRB.exe's read-only data whose TypeInfo getter (vtable slot 5,
// "mov rax,[rip+x]; ret") gives a TypeInfo with the expected class hash, and the game's own object -> id mapping
// (GRB.exe+2225C0: handle index in object+8, id at handle record +0x10) must give the id back.

#include "mem.h"

#include <cstdint>

namespace bpai::db {

// GRB.exe RVAs (the analysed build, SizeOfImage 0x2038E000).
constexpr uintptr_t kDbTable = 0x5968470;         // +0 Judy id->object, +8 Judy object->id, +0x18 short list, +0x22 count
constexpr uintptr_t kHandleRegistry = 0x50A5F40;  // +0x100 Judy id->handle record
constexpr uintptr_t kHandleChunks = 0x50A6028;    // pointer to the handle chunk array (16-byte entries, 0x4000 handles each)
constexpr uintptr_t kTypeByHash = 0x50A6080;      // Judy class hash -> TypeInfo
constexpr uintptr_t kNullHandle = 0x5968418;      // the "no object" handle record
constexpr uintptr_t kJudyTables = 0x455EA18;      // the Judy leaf value-offset tables (read-only data)
constexpr uint32_t kAnalysedSizeOfImage = 0x2038E000;

// Build check: the analysed GRB.exe (size, code signatures of the functions this module mirrors, the Judy tables).
// Code is only readable as analysed once the protection has unpacked it, so this is retried. note gets a short reason.
bool VerifyBuild(char* note, size_t noteSize);

// Slot (address of the stored value) for key in a Judy array, or 0. Read-only port of GRB.exe+10DE60.
uintptr_t JudyGetSlot(uint64_t root, uint64_t key, mem::PageCache* pages);

// The game's id tables are populated (the main id map has a root).
bool TablesReady();

// The object of a 64-bit id, or 0 (lookup only: validate before use).
uintptr_t FindObject(uint64_t id, mem::PageCache* pages);
// The id of an object as the game derives it, or 0 when it can't be determined.
uint64_t ObjectId(uintptr_t obj, mem::PageCache* pages);

struct ObjectInfo
{
    uintptr_t vtable = 0;
    uintptr_t typeInfo = 0;
    uint32_t classHash = 0;
    uint64_t id = 0;       // ObjectId (0 = not determinable)
};
// vtable -> TypeInfo -> class hash (+ the id). False if any link is implausible.
bool Inspect(uintptr_t obj, ObjectInfo* out, mem::PageCache* pages);
// The same without the id (vtable, TypeInfo, class hash; id left 0): for the sub-objects a record owns through a pointer
// (field paths hop into them, NOTES section 3), which the game never registers by id.
bool InspectType(uintptr_t obj, ObjectInfo* out, mem::PageCache* pages);
// Inspect + the class must be expectedClass + the id must be expectedId (or undeterminable: idUnknown set).
bool Validate(uintptr_t obj, uint64_t expectedId, uint32_t expectedClass, ObjectInfo* out, bool* idUnknown, mem::PageCache* pages);

// The TypeInfo of a class (or embedded struct type) hash, or 0; checked to carry that hash.
uintptr_t TypeByHash(uint32_t hash, mem::PageCache* pages);

// A handle record (kind 0x1C members): its object if loaded (0 otherwise) and its id.
bool ReadHandle(uintptr_t handle, uintptr_t* obj, uint64_t* id, mem::PageCache* pages);
uintptr_t NullHandle();

#ifdef BPAI_TESTS
// Offline tests (src\aimod\tests): the Judy tables from a buffer instead of GRB.exe; objects by id and TypeInfos by
// class hash given directly (looked up before the game's tables).
void SetTablesForTest(const uint8_t* bytes, size_t size);
void SetObjectForTest(uint64_t id, uintptr_t obj);
void SetTypeForTest(uint32_t hash, uintptr_t ti);
#endif

} // namespace bpai::db
