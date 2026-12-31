// PHONE WATCH + HAND ITEM BROWSER (phonewatch.h; 2026-12-19, user: "Build the phone watch, ideally I'd like to be able to move
// through the array of hidden meshes and identify them one by one").
//
// What is known (the 2026-12-19 investigation): bpvr_meshes.txt lists ~41 entities (vtable GRB.exe+46A1368, 2-7 components: mesh
// GRB.exe+45E2BD0 + GRB.exe+468AF20, some an own animated owner GRB.exe+4645E28) hanging by type-2 links on the animated owner's
// prop bones while the hands are empty -- pooled hand items. Their mesh flags are 0x00A1 like the visible holstered sidearm, so the
// game's hide bits 0x02 / 0x04 are not what hides them; render node +0x84 bit 31 ("in range") differs per prop. The mesh
// component's show / hide slot vt+0x1E8 (GRB.exe+602A30) calls the resource object's vt+0xD8(show), reads entity +0x128 / +0xB0
// bit 19 / +0x18, sets +0x58 0x02 and clears 0x04 when showing. Nothing names the phone yet: this finds it.
//
// THE WATCH (settings kPhoneWatch). Game thread (Step, from HudScaleFrame), heavy scans on worker threads, no game call:
//  ARM -- the prompt INVESTIGATE (hudsrc.cpp's merged verbs, NotePrompt) or "Phone watch: arm now": a scan lists every type-1 /
//    type-2 link to the owner's / the player's handle (MeshListThread's: [link+0x18] / [link+0x10] = the handle, [link] = the
//    entity, [entity+0x10] = the link); the hand props' components (links on prop bones: record type low byte 0x02) go on the
//    RELOAD TRACE's logging vtable copies (game.cpp PwRtTrace: a heap vptr swap; the animated owners and clip samplers are left
//    alone); per prop the entity (0x200), the link (0x80), each mesh component (0x60), its handle record (0x18), render node
//    (0x100) and resource object (0x100), each other component (0x100), and the player entity (0x200) and its component list are
//    read every frame; 2 s of noise learning; one summary line per prop.
//  WINDOW -- the X press or a new action class (not ACTION WATCH's Noise) while armed, to 3 s after that action ends (8 s with
//    none, 15 s at most): each change of a steady INT dword (floats / doubles that move -- the hands' motion -- are counted, not
//    logged; 8 per dword, 400 a window), NEW links (the links' regions every ~5 ms for 2 s, the whole memory once at +1 s), new
//    player pieces with their bones, each new action object's 0x300 bytes with every pointer / handle resolved to a prop, link or
//    entity, the changed props' positions against the hands every 100 ms, the traced components' slot calls (a slot quiet in the
//    1.5 s before the window: every call, 8 each; vt+0x1E8 always, with its stack and its show argument).
//  AFTER -- the window's close: a score per prop (int fields not shared by most props, slot calls, the show slot, the action
//    object's pointers, a new link), the candidate (never the weapon in your hands), per top prop linked / its field back /
//    pooled / spawned / destroyed, the LEARNT FIELD (the candidate's FLAG the game flipped, 1-4 bits of its own mesh / render node
//    / entity / link / component -- never the shared handle record or resource object, never a dword of a pointer; a mesh / node
//    field of 1-2 bits first), and bpvr_phone_watch.txt (baseline, mid, after, and every line). The objects go back on their own
//    vtables.
// THE BROWSER (kHandItem / kHandItemShow / kHandItemFront, live selectors): the type-2 links on the owner in a stable order
//    (Prop_RightHand, Prop_LeftHand, the other prop bones, the rest; then bone, then mesh id), one identity line per selection;
//    a show method written every frame while selected (render node +0x84 bit 31 set / mesh +0x58 0x02 + 0x04 cleared / entity
//    +0xB0 bit 19 flipped / the learnt field), with "the game rewrote it N times in the first 1 s"; "bring it in front of me" =
//    its link bone driven 35 cm before the head at point 6 (game.cpp PhoneDrivePoint6, put back at the frame callback).
// T1..T4 (3 s, the candidate else the selected item): T1 the learnt field; T2 its bone onto the off forearm (node vs target at
//    the callback); T3 the link's local offset +0x50 x +10 cm (node vs its bone); T4 the link re-pointed (+0x20 hash, +0x24 index)
//    to a spare prop bone -- a sibling of its bone with the same record type -- which is driven onto the off forearm.
// Every write is a heap write remembered with its original, re-checked each frame and put back where our value still is (a
// change of selection / method, the test's end, off); a new player or owner forgets them unwritten (the objects may be freed).
// The pointers written to come from this frame's validated link -> entity -> component list, and each record is checked again
// before every write and put-back against what it hangs off (the set's own entity alive, its link, the component still listed,
// the render node still the component's); never an address in GRB.exe's image. The browser's show and a test on the same field
// keep the game's value as the original (2026-12-19 review).

#include "phonewatch.h"

#include "game.h"
#include "log.h"
#include "settings.h"
#include "vrhud.h" // (PHONE SCREEN, 2026-12-23: the wrist screen's offset and whether it shows)

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bpvr::phonewatch {
namespace {

using game::Base;
using game::HostAddr;
using game::Read;
using game::ReadBytes;
using game::WriteBytes;

constexpr uintptr_t kEntityVt = 0x46A1368, kMeshVt = 0x45E2BD0, kPairVt = 0x468AF20, kOwnerVt = 0x4645E28, kClipVt = 0x4646950;
constexpr uint32_t kNoiseClasses[] = {0x4845940, 0x4A39150, 0x4A39D90, 0x4A3A670}; // (ACTION WATCH's Noise kind)
constexpr unsigned short kPadX = 0x4000;
constexpr uint32_t kShowSlot = 0x1E8; // the mesh component's show / hide (GRB.exe+602A30)
// INVESTIGATE PHONE TRACE (2026-12-23; user: "the phone is not appearing either, try tracing the code for investigate to find the
// animation and mesh being made visible"). Static (analysis\invp_*.txt; FUNCTION_MAP.md "Investigate phone trace, RB wheel
// detection"): the game shows / hides a hand prop from an ANIMATION EVENT, not from any state it polls -- the hold-prop sub-action
// (vtable GRB.exe+484DA78, made from action data) subscribes event 0x45 (the only registration of 0x45 in the game) to GRB.exe+22E48E0,
// which re-links the prop entity (sub-action +0x108) to the bone hash at +0x140 (GRB.exe+27E7000), clears +0xB0 bit 16
// (GRB.exe+11BB590) and SETHIDDEN(e, 0) (GRB.exe+11BB510, a tail jump) -- and the interval's end hides it again. SetHidden's publish
// (vt+0x148 = GRB.exe+11CC110) calls each component's vt+0x210(hidden): the 12-23 12:45 watch's "vt+0x210 arg 0 at +1.8 s". No heap
// field makes the game show it (no new game call allowed), so no new show method: this watch now LOGS vt+0x210 like vt+0x1E8 (every
// call in the window and its first armed call, with the GRB.exe stack) and names a frame inside the event callback -- the live proof
// that the investigate's phone is this class (expected: 11CC110 <- GRB.exe+22E499A, the return of the callback's CALL to 11BB590;
// 11BB590 itself tail-jumps to vt+0x148, so it is not on the stack). (2026-12-23 review) That tagged call is 11BB590's bit-16
// publish -- its argument is still hidden = 1 -- so it only means "the event callback ran"; the real show / hide is the NEXT
// vt+0x210 on the same prop in the same frame (SetHidden, tail-jumped from the callback: no callback frame). Bit 16 already 0 ->
// no tagged call: the first vt+0x210 argument change while the prop's link moved is logged as the likely show / hide.
constexpr uint32_t kHideSlot = 0x210; // a component's vt+0x210(hidden), called by SetHidden's publish GRB.exe+11CC110
constexpr unsigned long long kPropEventCbLo = 0x22E48E0, kPropEventCbHi = 0x22E4A01; // the hold-prop event 0x45 callback (show / hide)
constexpr uintptr_t kInputMgrGlobal = 0x5A67238;
constexpr int kMaxProps = 256, kMaxComps = 10;
constexpr unsigned long long kScanTimeoutMs = 9000, kLearnMs = 2000, kArmTimeoutMs = 60000, kWinMaxMs = 15000, kWinNoActionMs = 8000,
                             kAfterMs = 3000, kMidMs = 1500, kFastMs = 2000, kWholeAtMs = 1000, kTestMs = 3000, kCooldownMs = 3000,
                             kReportMs = 1000, kPosMs = 100;
constexpr int kPerDword = 8, kWinLines = 400, kPreLines = 100, kSlotFirstLines = 300, kSlotWinLines = 400, kPosLines = 300,
              kSessionLines = 8000;
constexpr size_t kFastBudget = static_cast<size_t>(96) << 20; // bytes of link regions in one fast pass
constexpr size_t kGentleYieldBytes = static_cast<size_t>(4) << 20; // (2026-12-23 review phone[5]: the gentle scan's 1 ms yield, per 4 MB read)
// The bone slots SetBones fills (BonesWanted's order).
enum : int
{
    kBLeftHand = 0,
    kBRightHand,
    kBPropL,
    kBPropR,
    kBForeL,
    kBForeR,
    kBHead,
    kBTestA, // the test's / the selected item's link bone
    kBTestB, // T4's spare
    kBSpare9,
};

// ---------------------------------------------------------------- small helpers
unsigned long long Now() { return GetTickCount64(); }
unsigned long long Rva(uintptr_t a) { return a >= Base() ? static_cast<unsigned long long>(a - Base()) : 0ull; }
uintptr_t ImageEnd()
{
    static const uintptr_t end =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    return end;
}
// (2026-12-19 review: the no-image-write rule enforced where we write, not only by where the pointers come from)
bool InImage(uint64_t a, size_t size = 1) { return a + size > Base() && a < ImageEnd(); }
bool HeapPtr(uint64_t q) { return q >= 0x10000 && q <= 0x7FFFFFFFFFFFull && !(q & 7) && !InImage(q); }
// A qword that is a pointer: into GRB.exe's image, or to committed private (heap) memory. (2026-12-19 review: a pointer that
// moves by 0x40 flips one or two bits of its low half -- never a field to learn and write.)
bool PointerLike(uint64_t q)
{
    if (q < 0x10000 || q > 0x7FFFFFFFFFFFull)
        return false;
    if (InImage(q))
        return true;
    MEMORY_BASIC_INFORMATION m{};
    return VirtualQuery(reinterpret_cast<void*>(q), &m, sizeof(m)) == sizeof(m) && m.State == MEM_COMMIT && m.Type == MEM_PRIVATE;
}
uintptr_t GameVt(uintptr_t obj)
{
    uintptr_t v = 0;
    return obj && game::PwReadVt(obj, &v) ? v : 0;
}
uintptr_t ResolveHandle(uintptr_t at)
{
    uintptr_t p = 0, o = 0;
    int f = 0;
    if (!Read(at, &p) || p < 0x10000 || !Read(p + 0xC, &f) || f >= 0 || !Read(p, &o))
        return 0;
    return o;
}
uint32_t Crc32(const char* s)
{
    static uint32_t table[256];
    static bool made = false;
    if (!made)
    {
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        made = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; ++s)
        c = table[(c ^ static_cast<uint8_t>(*s)) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
// (game.cpp's kBoneNames: the record hash is the CRC32 of the name)
const char* const kBoneNames[] = {
    "Reference", "Hips", "Spine", "Spine1", "Spine2", "Neck", "Head", "Prop_Head", "Holster_Hips", "Holster_Back", "Holster_Chest",
    "LeftUpLeg", "LeftLeg", "LeftFoot", "LeftToeBase", "RightUpLeg", "RightLeg", "RightFoot", "RightToeBase",
    "LeftShoulder", "LeftArm", "LeftForeArm", "LeftHand", "Prop_LeftHand",
    "LeftHandIndex1", "LeftHandIndex2", "LeftHandIndex3", "LeftHandMiddle1", "LeftHandMiddle2", "LeftHandMiddle3",
    "LeftHandRing1", "LeftHandRing2", "LeftHandRing3", "LeftHandPinky1", "LeftHandPinky2", "LeftHandPinky3",
    "LeftHandThumb1", "LeftHandThumb2", "LeftHandThumb3",
    "RightShoulder", "RightArm", "RightForeArm", "RightHand", "Prop_RightHand",
    "RightHandIndex1", "RightHandIndex2", "RightHandIndex3", "RightHandMiddle1", "RightHandMiddle2", "RightHandMiddle3",
    "RightHandRing1", "RightHandRing2", "RightHandRing3", "RightHandPinky1", "RightHandPinky2", "RightHandPinky3",
    "RightHandThumb1", "RightHandThumb2", "RightHandThumb3",
};
const char* NameOfHash(uint32_t h)
{
    static std::unordered_map<uint32_t, const char*> names;
    if (names.empty())
        for (const char* n : kBoneNames)
            names.emplace(Crc32(n), n);
    const auto it = names.find(h);
    return it != names.end() ? it->second : "";
}
// A dword that is a float of ordinary size (motion: positions, rows) -- not an int, a flag, a pointer's half.
bool FloatLike(uint32_t v)
{
    const uint32_t e = (v >> 23) & 0xFFu;
    if (e == 0 || e == 0xFF)
        return false;
    float f;
    memcpy(&f, &v, sizeof(f));
    const float a = std::fabs(f);
    return a >= 1e-6f && a <= 1e7f;
}
bool DoubleLike(uint64_t v)
{
    const uint64_t e = (v >> 52) & 0x7FFu;
    if (e == 0 || e == 0x7FF)
        return false;
    double d;
    memcpy(&d, &v, sizeof(d));
    const double a = std::fabs(d);
    return a >= 1e-6 && a <= 1e7;
}
int PopCount(uint32_t v)
{
    int n = 0;
    for (; v; v &= v - 1)
        ++n;
    return n;
}
float AsFloat(uint32_t v)
{
    float f;
    memcpy(&f, &v, sizeof(f));
    return f;
}
bool IsNoise(uint32_t cls)
{
    for (uint32_t c : kNoiseClasses)
        if (c == cls)
            return true;
    return false;
}

// ---------------------------------------------------------------- lines and the file
std::mutex g_textMutex;
std::string g_text;               // what goes into bpvr_phone_watch.txt at the next flush (under g_textMutex)
std::atomic<int> g_lines{0};      // this session's lines in bpvr.log
std::mutex g_fileMutex;           // (the writer threads: one at a time)
bool g_fileRotated = false;       // game thread: the session's first flush rotates the old file to _prev

void AppendText(const char* s)
{
    std::lock_guard<std::mutex> lock(g_textMutex);
    if (g_text.size() < (static_cast<size_t>(24) << 20))
    {
        g_text += s;
        g_text += '\n';
    }
}
// A line in bpvr.log (session cap) and in the file. Any thread.
void Line(const char* fmt, ...)
{
    char buf[2000];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    const int n = g_lines.fetch_add(1);
    if (n < kSessionLines)
        BPVR_LOG("%s", buf);
    else if (n == kSessionLines)
        BPVR_LOG("phone watch: %d lines this session -- the rest only in bpvr_phone_watch.txt", kSessionLines);
    AppendText(buf);
}
// The file only.
void Text(const char* fmt, ...)
{
    char buf[2000];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    AppendText(buf);
}
void WriteFileAsync(const char* name, std::string text, bool append, bool rotate)
{
    const std::string path = ModuleFolder() + name;
    std::thread([text = std::move(text), path, append, rotate]() {
        std::lock_guard<std::mutex> lock(g_fileMutex);
        if (rotate)
        {
            std::string prev = path;
            prev.insert(prev.size() - 4, "_prev");
            MoveFileExA(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), append ? "ab" : "wb") || !f)
            return;
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
    }).detach();
}
// Game thread: the lines since the last flush appended to bpvr_phone_watch.txt (the session's first flush starts it new).
void FlushWatchFile()
{
    std::string t;
    {
        std::lock_guard<std::mutex> lock(g_textMutex);
        t.swap(g_text);
    }
    if (t.empty())
        return;
    const bool first = !g_fileRotated;
    g_fileRotated = true;
    WriteFileAsync("bpvr_phone_watch.txt", std::move(t), !first, first);
}
void HexDump(uintptr_t at, const uint32_t* v, size_t n)
{
    for (size_t k = 0; k < n; k += 8)
    {
        char line[200];
        int u = snprintf(line, sizeof(line), "    +0x%03zX:", k * 4);
        for (size_t j = k; j < k + 8 && j < n && u > 0 && u < static_cast<int>(sizeof(line)) - 10; ++j)
            u += snprintf(line + u, sizeof(line) - u, " %08X", v[j]);
        Text("%s", line);
    }
    (void)at;
}

// ---------------------------------------------------------------- the skeleton (read here: [owner+0x1F8] -> +0x240)
struct Skel
{
    uintptr_t owner = 0, skel = 0;
    int n = 0;
    std::vector<uint16_t> rec; // 8 words per bone: 0 parent, 1 descendants, 4 type, 6-7 the name's hash
    std::unordered_map<uint32_t, int> byHash;
    int head = -1, hand[2] = {-1, -1}, fore[2] = {-1, -1}, prop[2] = {-1, -1}; // [0] left, [1] right
    int Parent(int b) const
    {
        return b >= 0 && b < n && rec[8 * static_cast<size_t>(b)] != 0xFFFF && rec[8 * static_cast<size_t>(b)] < n ? rec[8 * static_cast<size_t>(b)] : -1;
    }
    uint16_t Type(int b) const { return b >= 0 && b < n ? rec[8 * static_cast<size_t>(b) + 4] : 0; }
    uint16_t Desc(int b) const { return b >= 0 && b < n ? rec[8 * static_cast<size_t>(b) + 1] : 0; }
    uint32_t Hash(int b) const
    {
        return b >= 0 && b < n ? rec[8 * static_cast<size_t>(b) + 6] | (static_cast<uint32_t>(rec[8 * static_cast<size_t>(b) + 7]) << 16) : 0;
    }
    const char* Name(int b) const { return b >= 0 && b < n ? NameOfHash(Hash(b)) : ""; }
    bool PropBone(int b) const { return b >= 0 && b < n && (Type(b) & 0xFF) == 0x02; }
    int ByHash(uint32_t h) const
    {
        const auto it = byHash.find(h);
        return it != byHash.end() ? it->second : -1;
    }
    int ByName(const char* nm) const { return ByHash(Crc32(nm)); }
};
Skel g_sk;

void ReadSkeleton(uintptr_t owner)
{
    uintptr_t pose = 0, skel = 0, recs = 0;
    unsigned short n = 0;
    if (!owner || !Read(owner + 0x1F8, &pose) || !pose || !Read(pose + 0x240, &skel) || !skel || !Read(skel + 0x62, &n) || n < 8 || n > 2000)
        return;
    if (owner == g_sk.owner && skel == g_sk.skel && n == g_sk.n)
        return;
    Skel s;
    s.owner = owner;
    s.skel = skel;
    s.n = n;
    s.rec.resize(static_cast<size_t>(n) * 8);
    if (!Read(skel + 0x70, &recs) || !recs || !ReadBytes(recs, s.rec.data(), s.rec.size() * sizeof(uint16_t)))
        return;
    for (int b = 0; b < n; ++b)
    {
        const uint32_t h = s.Hash(b);
        if (h && h != 0xFFFFFFFFu)
            s.byHash.emplace(h, b);
    }
    s.head = s.ByName("Head");
    s.hand[0] = s.ByName("LeftHand");
    s.hand[1] = s.ByName("RightHand");
    s.fore[0] = s.ByName("LeftForeArm");
    s.fore[1] = s.ByName("RightForeArm");
    s.prop[0] = s.ByName("Prop_LeftHand");
    s.prop[1] = s.ByName("Prop_RightHand");
    g_sk = std::move(s);
    Line("phone watch: skeleton %p, %d bones: LeftHand %d, RightHand %d, LeftForeArm %d, RightForeArm %d, Prop_LeftHand %d, Prop_RightHand %d, Head %d",
         reinterpret_cast<void*>(skel), g_sk.n, g_sk.hand[0], g_sk.hand[1], g_sk.fore[0], g_sk.fore[1], g_sk.prop[0], g_sk.prop[1], g_sk.head);
}

// ---------------------------------------------------------------- the links (props)
struct Comp
{
    uintptr_t at = 0, vt = 0;  // vt: the game's own (through our copies)
    uint64_t id = 0;           // mesh: [[c+0x38]+0x10]
    uintptr_t rec = 0, node = 0, res = 0, next = 0; // mesh: handle record [c+0x38], render node [c+0x40], resource object [rec];
                                                    // 468AF20: its +0x38 (another prop entity)
    bool mine = false;         // put on the logging copy by us (put back at the end)
};
struct Prop
{
    uintptr_t link = 0, ent = 0, handle = 0;
    int type = 0;
    short bone = -1;
    uint32_t hash = 0;
    uint16_t ver = 0;
    int compose = 0;
    bool onOwner = false;      // the parent is the animated owner (else the player entity)
    int nComps = 0;
    unsigned short count = 0;
    Comp c[kMaxComps];
    bool spawned = false;      // found after the arm's baseline (a NEW link)
    bool gone = false;
    unsigned long long foundAt = 0;
    // the window's tallies
    int score = 0, intFields = 0, floatChanges = 0, slotCalls = 0, showCalls = 0, actionRefs = 0;
    double lastPos[3] = {};
    bool havePos = false;
    // the browser's: methods tried this session (bit per method), the game's rewrites / frames per method
    unsigned tried = 0;
    int triedRewrites[settings::kHandItemShowMethods] = {}, triedFrames[settings::kHandItemShowMethods] = {},
        triedWrites[settings::kHandItemShowMethods] = {};
};
std::vector<Prop> g_props;
std::unordered_map<uintptr_t, int> g_linkIndex; // link -> prop
uintptr_t g_entity = 0, g_owner = 0, g_ownerHandle = 0, g_playerHandle = 0;
GameCtx g_ctx;
// The weapon in your hands (2026-12-19 review: it is a type-2 link on the owner too -- never a hand item, a candidate or a test's
// target: the gun drive, the reload and the attachments read its link every frame, and the mod hides it itself).
bool IsGun(const Prop& p) { return g_ctx.gunEnt && p.ent == g_ctx.gunEnt; }

bool LinkValid(const Prop& p)
{
    uintptr_t node = 0, back = 0;
    int type = 0;
    return p.link && Read(p.link, &node) && node == p.ent && Read(p.ent + 0x10, &back) && back == p.link && Read(p.link + 0x08, &type) && type == p.type;
}
bool EntityHolds(uintptr_t e, uintptr_t comp)
{
    uintptr_t list = 0;
    unsigned short n = 0;
    if (!e || !Read(e + 0x90, &list) || !list || !Read(e + 0x9A, &n) || !n || n > 256)
        return false;
    for (unsigned i = 0; i < n; ++i)
    {
        uintptr_t c = 0;
        if (Read(list + 8 * static_cast<uintptr_t>(i), &c) && c == comp)
            return true;
    }
    return false;
}
// The link still names the entity and the entity still lists every component we know.
bool PropIntact(const Prop& p)
{
    if (p.gone || !LinkValid(p) || GameVt(p.ent) != HostAddr(kEntityVt))
        return false;
    for (int k = 0; k < p.nComps; ++k)
        if (!EntityHolds(p.ent, p.c[k].at))
            return false;
    return true;
}
void FillProp(Prop& p)
{
    Read(p.link + 0x08, &p.type);
    Read(p.link + 0x20, &p.hash);
    Read(p.link + 0x24, &p.bone);
    Read(p.link + 0x26, &p.ver);
    Read(p.link + 0x38, &p.compose);
    if (p.type != 2)
    {
        p.bone = -1;
        p.hash = 0;
    }
    uintptr_t list = 0;
    unsigned short cnt = 0;
    Comp old[kMaxComps];
    const int oldN = p.nComps;
    for (int k = 0; k < oldN; ++k)
        old[k] = p.c[k];
    p.nComps = 0;
    if (!Read(p.ent + 0x90, &list) || !list || !Read(p.ent + 0x9A, &cnt))
        return;
    p.count = cnt;
    for (unsigned i = 0; i < cnt && i < 64 && p.nComps < kMaxComps; ++i)
    {
        uintptr_t c = 0;
        if (!Read(list + 8 * static_cast<uintptr_t>(i), &c) || !c)
            continue;
        Comp k;
        k.at = c;
        k.vt = GameVt(c);
        for (int j = 0; j < oldN; ++j)
            if (old[j].at == c)
                k.mine = old[j].mine;
        if (k.vt == HostAddr(kMeshVt))
        {
            Read(c + 0x38, &k.rec);
            if (k.rec)
            {
                Read(k.rec + 0x10, &k.id);
                Read(k.rec, &k.res);
                if (!HeapPtr(k.res))
                    k.res = 0;
            }
            Read(c + 0x40, &k.node);
            if (!HeapPtr(k.node))
                k.node = 0;
        }
        else if (k.vt == HostAddr(kPairVt))
            Read(c + 0x38, &k.next);
        p.c[p.nComps++] = k;
    }
}
int FirstMesh(const Prop& p)
{
    for (int k = 0; k < p.nComps; ++k)
        if (p.c[k].vt == HostAddr(kMeshVt))
            return k;
    return -1;
}
uint64_t MeshId(const Prop& p)
{
    const int k = FirstMesh(p);
    return k >= 0 ? p.c[k].id : 0;
}
// The prop's link bone in the live skeleton (by the link's hash; its index when the hash agrees).
int BoneOf(const Prop& p)
{
    if (p.type != 2 || !g_sk.n)
        return -1;
    if (p.bone >= 0 && p.bone < g_sk.n && g_sk.Hash(p.bone) == p.hash)
        return p.bone;
    return g_sk.ByHash(p.hash);
}
const char* BoneLabel(const Prop& p)
{
    if (p.type != 2)
        return "(an entity link)";
    const int b = BoneOf(p);
    const char* n = b >= 0 ? g_sk.Name(b) : "";
    return *n ? n : "?";
}
bool HandProp(const Prop& p) { return p.type == 2 && p.onOwner && g_sk.PropBone(BoneOf(p)); }
const char* CompKind(const Comp& c)
{
    const uintptr_t b = Base();
    return c.vt == HostAddr(kMeshVt) ? "mesh" : c.vt == HostAddr(kPairVt) ? "468AF20" : c.vt == HostAddr(kOwnerVt) ? "owner" : c.vt == HostAddr(kClipVt) ? "clip" : "comp";
}
std::string CompList(const Prop& p)
{
    std::string s;
    for (int k = 0; k < p.nComps; ++k)
    {
        char t[48];
        if (p.c[k].vt == HostAddr(kMeshVt))
            snprintf(t, sizeof(t), "%smesh %llX", k ? ", " : "", static_cast<unsigned long long>(p.c[k].id));
        else
            snprintf(t, sizeof(t), "%sGRB.exe+%llX", k ? ", " : "", Rva(p.c[k].vt));
        s += t;
    }
    return s;
}

// ---------------------------------------------------------------- the scanner (worker threads)
using Region = std::pair<uintptr_t, size_t>;
struct Hit
{
    uintptr_t link = 0, ent = 0, handle = 0;
    int type = 0;
};
struct Job
{
    uintptr_t h[2] = {};
    bool whole = false;            // the whole memory first
    std::vector<Region> regions;   // one pass over these (no fastUntil), or the fast passes'
    unsigned long long fastUntil = 0, startAt = 0; // startAt: the job waits until then (the window's whole pass at +1 s)
    std::shared_ptr<std::atomic<bool>> done, cancel;
    std::shared_ptr<std::atomic<bool>> gentle; // (2026-12-23 review phone[5]) the inventory's scan for the phone screen: Throttle (null: full speed)
};
struct JobHandle
{
    std::shared_ptr<std::atomic<bool>> done, cancel, gentle;
    unsigned long long started = 0;
    bool Running() const { return done && !done->load(); }
    bool Finished() const { return done && done->load(); }
    void Cancel()
    {
        if (cancel)
            cancel->store(true);
    }
    // (2026-12-23 review phone[5]) a gentle scan at full speed from now on (a phone diagnostic waits on it: the arm's 9 s, v2's 30 s)
    void Hurry()
    {
        if (gentle)
            gentle->store(false);
    }
};
std::mutex g_scanMutex;
std::vector<Hit> g_scanOut;                    // found, not taken yet (under g_scanMutex)
std::vector<std::pair<Region, int>> g_regions; // where links were found, how many (under g_scanMutex)
std::atomic<unsigned long long> g_lastWholeMs{0};
std::atomic<unsigned long long> g_lastWholeBytes{0}; // (2026-12-23 review phone[5]: what the last whole pass read, for its log line)
void Publish(std::vector<Hit>& out);

// THE GENTLE SCAN (2026-12-23 review phone[5]: with the default settings -- the phone screen on -- the inventory's whole-memory scan
// runs once per level / respawn after the first wrist look, and it streamed GBs unthrottled; it must not hitch the game). Its
// worker thread at THREAD_PRIORITY_IDLE (it runs on the cores the game leaves idle; at normal priority only while it holds
// g_scanMutex, which the game thread takes every frame -- Publish) and 1 ms given up (Sleep(1)) every 4 MB read. The same regions:
// committed private PAGE_READWRITE runs only (Scannable). Hurried (JobHandle::Hurry): normal priority, no yields. The scan thread's
// own counts (one job per thread):
thread_local unsigned long long t_readBytes = 0; // bytes read (the whole pass's log line)
thread_local size_t t_sinceYield = 0;           // bytes read since the last yield
thread_local bool t_idle = false;               // this thread at idle priority now
void Throttle(const Job& j, size_t bytes)
{
    if (!j.gentle)
        return;
    if (!j.gentle->load(std::memory_order_relaxed))
    {
        if (t_idle) // (hurried: back to normal priority, no more yields)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            t_idle = false;
        }
        return;
    }
    t_sinceYield += bytes;
    if (t_sinceYield >= kGentleYieldBytes)
    {
        t_sinceYield = 0;
        Sleep(1);
    }
}

void ScanRun(uintptr_t base, size_t size, const Job& j, uint64_t* buf, std::unordered_set<uintptr_t>& seen, std::vector<Hit>& out)
{
    const size_t chunk = 0x100000;
    for (uintptr_t at = base; at < base + size; at += chunk)
    {
        if (j.cancel->load(std::memory_order_relaxed))
            return;
        const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(chunk, base + size - at));
        if (!ReadBytes(at, buf, bytes))
            continue;
        t_readBytes += bytes; // (2026-12-23 review phone[5]: counted for the log line; the gentle scan yields -- Throttle)
        Throttle(j, bytes);
        for (size_t i = 0, n = bytes / 8; i < n; ++i)
        {
            const uint64_t v = buf[i];
            if (!v || (v != j.h[0] && v != j.h[1]))
                continue;
            for (int want = 1; want <= 2; ++want)
            {
                const uintptr_t link = at + 8 * i - (want == 2 ? 0x18 : 0x10);
                int type = 0;
                uintptr_t node = 0, back = 0;
                if (!Read(link + 0x08, &type) || type != want || !Read(link, &node) || node < 0x10000 || !Read(node + 0x10, &back) || back != link)
                    continue;
                if (seen.insert(link).second)
                    out.push_back({link, node, static_cast<uintptr_t>(v), want});
            }
        }
    }
}
bool Scannable(const MEMORY_BASIC_INFORMATION& m, const void* buf)
{
    return m.State == MEM_COMMIT && m.Type == MEM_PRIVATE && m.Protect == PAGE_READWRITE && m.BaseAddress != buf;
}
void PassWhole(const Job& j, uint64_t* buf, std::unordered_set<uintptr_t>& seen, std::vector<Hit>& out)
{
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t address = 0x10000;
    while (!j.cancel->load(std::memory_order_relaxed) && VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
    {
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        if (Scannable(mbi, buf))
        {
            ScanRun(base, size, j, buf, seen, out);
            Publish(out); // (each region's links as soon as they are found: the game thread takes them the next frame -- 2026-12-19 review)
        }
        address = base + size;
        if (address <= base)
            break;
    }
}
// (each region queried again right before it is read: only its committed private PAGE_READWRITE runs -- ScanSorted's rule)
void PassRegions(const Job& j, uint64_t* buf, std::unordered_set<uintptr_t>& seen, std::vector<Hit>& out)
{
    for (const Region& r : j.regions)
    {
        const uintptr_t end = r.first + r.second;
        uintptr_t at = r.first;
        MEMORY_BASIC_INFORMATION mbi{};
        while (at < end && !j.cancel->load(std::memory_order_relaxed) && VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi)) == sizeof(mbi))
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), runEnd = base + mbi.RegionSize;
            if (runEnd <= at)
                break;
            if (Scannable(mbi, buf))
            {
                const uintptr_t from = std::max(at, base), to = std::min(end, runEnd);
                if (to > from)
                    ScanRun(from, static_cast<size_t>(to - from), j, buf, seen, out);
            }
            at = runEnd;
        }
    }
}
void Publish(std::vector<Hit>& out)
{
    if (out.empty())
        return;
    std::vector<Region> regs;
    for (const Hit& h : out)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<void*>(h.link), &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT)
            continue;
        // (the allocation's start to the end of this run: links before this one in the same block are in it too)
        const uintptr_t from = reinterpret_cast<uintptr_t>(mbi.AllocationBase ? mbi.AllocationBase : mbi.BaseAddress);
        const uintptr_t to = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (to > from)
            regs.push_back({from, static_cast<size_t>(to - from)});
    }
    // (2026-12-23 review phone[5]) the gentle scan takes the lock at normal priority: preempted at idle priority while holding it, it
    // would keep the game thread's TakeScan waiting until a core went idle
    const bool idle = t_idle;
    if (idle)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    {
        std::lock_guard<std::mutex> lock(g_scanMutex);
        g_scanOut.insert(g_scanOut.end(), out.begin(), out.end());
        for (const Region& r : regs)
        {
            bool known = false;
            for (auto& g : g_regions)
                if (g.first == r)
                {
                    ++g.second;
                    known = true;
                    break;
                }
            if (!known && g_regions.size() < 4096)
                g_regions.push_back({r, 1});
        }
    }
    if (idle)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    out.clear();
}
// (2026-12-19 review: the window's whole-memory pass ran inside the fast passes' loop and blocked it for its 2-3.5 s -- the fast
// passes covered only 0-1 s. It is a job of its own now (startAt +1 s), so the link regions are read every ~5 ms to +2 s.)
void ScanThread(Job j)
{
    // (2026-12-23 review phone[5]: the gentle scan's thread at idle priority -- Throttle)
    if (j.gentle && j.gentle->load())
        t_idle = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE) != FALSE;
    while (j.startAt && Now() < j.startAt && !j.cancel->load(std::memory_order_relaxed))
        Sleep(10);
    const size_t chunk = 0x100000;
    uint64_t* buf = static_cast<uint64_t*>(VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (buf)
    {
        std::unordered_set<uintptr_t> seen;
        std::vector<Hit> out;
        if (j.whole)
        {
            const unsigned long long t0 = Now();
            t_readBytes = 0;
            PassWhole(j, buf, seen, out);
            if (!j.cancel->load(std::memory_order_relaxed))
            {
                g_lastWholeMs.store(Now() - t0);
                g_lastWholeBytes.store(t_readBytes);
            }
            Publish(out);
        }
        else if (!j.fastUntil && !j.regions.empty())
        {
            PassRegions(j, buf, seen, out);
            Publish(out);
        }
        while (j.fastUntil && Now() < j.fastUntil && !j.cancel->load(std::memory_order_relaxed))
        {
            PassRegions(j, buf, seen, out);
            Publish(out);
            Sleep(5);
        }
        VirtualFree(buf, 0, MEM_RELEASE);
    }
    j.done->store(true);
}
JobHandle StartJob(bool whole, std::vector<Region> regions, unsigned long long fastMs, unsigned long long delayMs, bool gentle = false)
{
    Job j;
    j.h[0] = g_ownerHandle;
    j.h[1] = g_playerHandle;
    j.whole = whole;
    j.regions = std::move(regions);
    const unsigned long long now = Now();
    j.fastUntil = fastMs ? now + delayMs + fastMs : 0;
    j.startAt = delayMs ? now + delayMs : 0;
    j.done = std::make_shared<std::atomic<bool>>(false);
    j.cancel = std::make_shared<std::atomic<bool>>(false);
    if (gentle)
        j.gentle = std::make_shared<std::atomic<bool>>(true); // (2026-12-23 review phone[5]: Throttle)
    JobHandle h;
    h.done = j.done;
    h.cancel = j.cancel;
    h.gentle = j.gentle;
    h.started = now;
    std::thread(ScanThread, std::move(j)).detach();
    return h;
}
// The link regions, most links first, up to `budget` bytes.
std::vector<Region> KnownRegions(size_t budget)
{
    std::vector<std::pair<Region, int>> all;
    {
        std::lock_guard<std::mutex> lock(g_scanMutex);
        all = g_regions;
    }
    std::sort(all.begin(), all.end(), [](const std::pair<Region, int>& a, const std::pair<Region, int>& b) { return a.second > b.second; });
    std::vector<Region> out;
    size_t used = 0;
    for (const auto& r : all)
    {
        if (used + r.first.second > budget)
            continue;
        out.push_back(r.first);
        used += r.first.second;
    }
    return out;
}

// ---------------------------------------------------------------- shared with other threads: bones, the drive, slot calls
std::atomic<bool> g_bonesOn{false};
std::mutex g_bonesMutex;
int g_boneWant[kBoneSlots] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1}; // (under g_bonesMutex)
double g_boneWorld[kBoneSlots][3] = {};
bool g_boneOk[kBoneSlots] = {};
unsigned long long g_boneTick = 0;

std::atomic<bool> g_driveOn{false};
std::mutex g_driveMutex;
DriveReq g_driveReq; // (under g_driveMutex)
struct DriveRes
{
    unsigned long long id = 0;
    int frames = 0, held = 0, distN = 0;
    double distSum = 0.0, distLast = -1.0;
};
DriveRes g_driveRes; // (under g_driveMutex)
unsigned long long g_driveNextId = 1;

std::atomic<bool> g_slotOn{false};
std::atomic<unsigned long long> g_slotWinAt{0}, g_slotArmAt{0};
std::atomic<unsigned> g_slotWinId{0};
std::mutex g_slotMutex;
struct SlotObj
{
    int prop = -1;
    char label[64] = "";
    uintptr_t link = 0, ent = 0; // (2026-12-23 review: the prop's link / entity, for SlotCall's link check on vt+0x210)
    uint32_t hash0 = 0;          // its link's bone hash when traced
};
// (2026-12-23 review) per prop, SlotCall's vt+0x210 follow-up: the hold-prop callback's own vt+0x210 call is 11BB590's bit-16
// publish (still hidden = 1); the real show / hide is the NEXT vt+0x210 on the same prop in the same frame (SetHidden, reached by
// a tail jump: the callback's frame is gone by then).
struct SlotHide
{
    bool hashKnown = false;
    uint32_t hash = 0;            // the link's bone hash at its last vt+0x210 call
    int arg = -1;                 // the last vt+0x210 argument (-1 none)
    unsigned long long cbAt = 0;  // a tagged (bit-16 publish) call: when, on which thread
    unsigned long cbTid = 0;
};
std::unordered_map<int, SlotHide> g_slotHide; // (under g_slotMutex)
int g_slotHideLines = 0;                      // lines logged for it past the window's / armed budget
struct SlotSeen
{
    unsigned long long last = 0;
    unsigned calls = 0, winId = 0;
    bool quiet = false;
    int winLogs = 0;
};
std::unordered_map<uintptr_t, SlotObj> g_slotObjs; // (under g_slotMutex)
std::unordered_map<uint64_t, SlotSeen> g_slotSeen;
int g_slotFirstLogs = 0, g_slotWinLogs = 0;
std::vector<int> g_slotPropCalls, g_slotPropShow;  // this window, per prop (under g_slotMutex)
std::vector<std::string> g_slotPropSlots;
std::vector<int> g_slotShowArg;                    // the last show / hide argument per prop (-1 none)

// ---------------------------------------------------------------- the watched objects
struct WObj
{
    uintptr_t at = 0;
    uint32_t size = 0;
    int prop = -1;   // -1: the player's
    char kind = 0;   // e entity, l link, m mesh, r record, n node, s resource, c other component, p player entity, L player list
    int comp = -1;   // the prop's component index (m / r / n / s / c)
    char label[72] = "";
    std::vector<uint32_t> base, last;
    std::vector<uint8_t> st; // 0 steady, 0xFF noisy, 1..: changes logged
    bool ok = true;
};
std::vector<WObj> g_objs;
std::unordered_map<uintptr_t, int> g_objAt;     // object address -> g_objs index
std::unordered_map<uintptr_t, int> g_ptrToProp; // entity / link / component -> prop (the action object's resolution)
struct Field
{
    int obj = -1, dword = 0;
    uint32_t from = 0, to = 0;   // the first change in the window
    long long firstMs = 0, backMs = -1;
    bool common = false;
};
std::vector<Field> g_fields;                   // the window's int changes, one per (object, dword)
std::unordered_map<uint64_t, int> g_fieldAt;   // (obj << 16 | dword) -> g_fields

int AddObj(uintptr_t at, uint32_t size, int prop, char kind, int comp, const char* label)
{
    if (!at || g_objAt.count(at))
        return -1;
    WObj o;
    o.at = at;
    o.size = size;
    o.prop = prop;
    o.kind = kind;
    o.comp = comp;
    snprintf(o.label, sizeof(o.label), "%s", label);
    o.base.assign(size / 4, 0);
    o.ok = ReadBytes(at, o.base.data(), size);
    o.last = o.base;
    o.st.assign(size / 4, 0);
    // (an object's own vtable qword is never a change: our logging copy swaps it)
    if (kind == 'e' || kind == 'm' || kind == 'c' || kind == 'p')
        o.st[0] = o.st[1] = 0xFF;
    g_objAt[at] = static_cast<int>(g_objs.size());
    g_objs.push_back(std::move(o));
    return static_cast<int>(g_objs.size()) - 1;
}
void WatchProp(int i)
{
    const Prop& p = g_props[i];
    char l[72];
    AddObj(p.ent, 0x200, i, 'e', -1, "entity");
    AddObj(p.link, 0x80, i, 'l', -1, "link");
    g_ptrToProp[p.ent] = i;
    g_ptrToProp[p.link] = i;
    for (int k = 0; k < p.nComps; ++k)
    {
        const Comp& c = p.c[k];
        g_ptrToProp[c.at] = i;
        if (c.vt == HostAddr(kMeshVt))
        {
            snprintf(l, sizeof(l), "mesh[%d] %llX", k, static_cast<unsigned long long>(c.id));
            AddObj(c.at, 0x60, i, 'm', k, l);
            snprintf(l, sizeof(l), "record[%d]", k);
            AddObj(c.rec, 0x18, i, 'r', k, l);
            snprintf(l, sizeof(l), "node[%d]", k);
            AddObj(c.node, 0x100, i, 'n', k, l);
            snprintf(l, sizeof(l), "resource[%d]", k);
            AddObj(c.res, 0x100, i, 's', k, l);
        }
        else
        {
            snprintf(l, sizeof(l), "comp[%d] GRB.exe+%llX", k, Rva(c.vt));
            AddObj(c.at, 0x100, i, 'c', k, l);
        }
    }
}
const char* ObjName(const WObj& o, char* buf, size_t n)
{
    if (o.prop >= 0)
        snprintf(buf, n, "#%d %s", o.prop, o.label);
    else
        snprintf(buf, n, "player %s", o.label);
    return buf;
}

// ---------------------------------------------------------------- the watch's state
enum Phase : int
{
    kOff = 0,
    kScanning,
    kLearning,
    kArmed,
    kWindow,
};
struct WatchState
{
    int phase = kOff;
    char why[48] = "";
    unsigned long long armAt = 0, learnUntil = 0, winOpen = 0, actEndAt = 0, midAt = 0, lastClose = 0, nextPos = 0;
    JobHandle job, wholeJob; // wholeJob: the window's whole-memory pass at +1 s (its own thread)
    bool baselineDone = false, midDone = false, writesNoted = false, learnLogged = false;
    uintptr_t tracked = 0;
    uint32_t trackedCls = 0;
    int winLines = 0, preLines = 0, posLines = 0, intChanges = 0, floatChanges = 0, newLinks = 0, newPieces = 0, traced = 0, tracedVts = 0;
    // (action, class): the same action object with another class is a new action, as ACTION WATCH counts it (2026-12-19 review)
    std::vector<std::pair<uintptr_t, uint32_t>> armActions, seenActions;
    std::vector<uintptr_t> playerComps;
    int candidate = -1;  // the last window's (a prop index)
    int candidateScore = 0;
    unsigned short padWas = 0;
    bool promptWas = false;
    bool budgetLogged = false;
};
WatchState g_w;
// True the first time this (action, class) is seen since the arm (then remembered).
bool SeenFirst(const Action& a)
{
    const std::pair<uintptr_t, uint32_t> key{a.action, a.cls};
    if (std::find(g_w.seenActions.begin(), g_w.seenActions.end(), key) != g_w.seenActions.end())
        return false;
    g_w.seenActions.push_back(key);
    return true;
}
std::atomic<unsigned long long> g_promptAt{0};
std::atomic<uint32_t> g_promptId{0};

struct Learnt
{
    bool ok = false;
    char kind = 0;
    uintptr_t compVt = 0;    // ('c': the component's class)
    uint32_t off = 0, mask = 0, shown = 0, hidden = 0;
    int prop = -1;
    uint64_t meshId = 0;
    char what[120] = "";
};
Learnt g_learnt;
int g_learntGen = 0; // (++ each time g_learnt changes: the browser's 'Learnt' method builds again -- 2026-12-19 review)

// ---------------------------------------------------------------- heap writes, put back
// (2026-12-19 review) Each record knows what it hangs off and is re-checked before every write and put-back: a link field only
// while that link still holds the set's entity; an entity / component field while the entity is alive (its vtable, its own link
// pointing back at it -- even after the game re-parents it through another link object); a component's while the entity still
// lists it; a render node's while it is still the component's [comp+0x40].
struct Where
{
    char scope = 'e'; // 'l' a field of the link, 'e' of the entity, 'c' of a component or what hangs off it
    uintptr_t comp = 0;
    uintptr_t chkAt = 0, chkVal = 0; // [chkAt] == chkVal
    // (2026-12-23 review phone[1]) reached THROUGH the handle record chkVal: it must still be valid (int [chkVal+0xC] < 0) and still
    // name this target at every write and put-back (HandleHolds) -- the record outlives what it points at
    uintptr_t hObj = 0;
};
Where AtEntity() { return Where{}; }
Where AtLink()
{
    Where w;
    w.scope = 'l';
    return w;
}
Where AtComp(const Comp& c)
{
    Where w;
    w.scope = 'c';
    w.comp = c.at;
    return w;
}
Where AtNode(const Comp& c)
{
    Where w = AtComp(c);
    w.chkAt = c.at + 0x40;
    w.chkVal = c.node;
    return w;
}
struct WRec
{
    uintptr_t addr = 0;
    int size = 4;
    uint64_t mask = 0, want = 0, orig = 0;
    bool wrote = false;
    // (2026-12-23 review phone[1]) dead: its handle record stopped holding the target -- dropped, never written or put back again
    bool dead = false;
    // (2026-12-23 review phone[3]) gateMask != 0 (phone watch v2's learnt fields): written only while (cur & gateMask) == gateVal --
    // the learnt HIDDEN state -- and put back only from the value we wrote, to that state (never forced over another value the
    // game holds there: a count, a state)
    uint64_t gateMask = 0, gateVal = 0;
    Where at;
};
struct WriteSet
{
    std::vector<WRec> w;
    int prop = -1;
    uintptr_t ent = 0, link = 0; // the prop's entity / link when the set was built (what every record is checked against)
    int frames = 0, rewrites = 0, writes = 0, earlyRewrites = 0;
    unsigned long long start = 0;
    bool Empty() const { return w.empty(); }
};
bool ReadN(uintptr_t a, int size, uint64_t* v)
{
    *v = 0;
    return ReadBytes(a, v, static_cast<size_t>(size));
}
bool WriteN(uintptr_t a, int size, uint64_t v)
{
    if (a < 0x10000 || InImage(a, static_cast<size_t>(size))) // (never into GRB.exe's image)
        return false;
    return WriteBytes(a, &v, static_cast<size_t>(size));
}
// `cur` at addr with the bits another set of ours holds there (its value still in place) back to that set's original: the
// browser's show and a test can hold the same field, and each must remember the game's value, not the other's (2026-12-19 review).
uint64_t GameValue(uintptr_t addr, int size, uint64_t cur, const WriteSet* other)
{
    if (!other)
        return cur;
    uint64_t v = cur;
    for (const WRec& q : other->w)
    {
        const uintptr_t lo = std::max(addr, q.addr), hi = std::min(addr + static_cast<uintptr_t>(size), q.addr + static_cast<uintptr_t>(q.size));
        uint64_t qc = 0;
        if (lo >= hi || !q.wrote || q.dead || !ReadN(q.addr, q.size, &qc) || (qc & q.mask) != q.want)
            continue;
        const uint64_t qo = q.gateMask ? q.gateVal : q.orig; // (2026-12-23 review phone[3]: a gated field's game value = its learnt hidden state)
        for (uintptr_t b = lo; b < hi; ++b)
        {
            const unsigned rs = static_cast<unsigned>(b - addr) * 8u, qs = static_cast<unsigned>(b - q.addr) * 8u;
            const uint64_t m = ((q.mask >> qs) & 0xFFull) << rs;
            v = (v & ~m) | ((((qo >> qs) & 0xFFull) << rs) & m);
        }
    }
    return v;
}
void AddRec(WriteSet& s, uintptr_t addr, int size, uint64_t mask, uint64_t want, const Where& at, const WriteSet* other)
{
    uint64_t cur = 0;
    if (!addr || InImage(addr, static_cast<size_t>(size)) || !ReadN(addr, size, &cur))
        return;
    WRec r;
    r.addr = addr;
    r.size = size;
    r.mask = mask;
    r.want = want & mask;
    r.orig = GameValue(addr, size, cur, other);
    r.at = at;
    s.w.push_back(r);
}
struct Reach
{
    bool ent = false, link = false;
};
Reach ReachOf(const WriteSet& s)
{
    Reach r;
    uintptr_t l = 0, back = 0;
    int type = 0;
    r.ent = s.ent && GameVt(s.ent) == HostAddr(kEntityVt) && Read(s.ent + 0x10, &l) && HeapPtr(l) && Read(l, &back) && back == s.ent && Read(l + 0x08, &type) &&
            (type == 1 || type == 2);
    r.link = r.ent && s.link && l == s.link;
    return r;
}
bool Reachable(const WriteSet& s, const WRec& w, const Reach& r)
{
    if (w.at.scope == 'l')
        return r.link;
    if (!r.ent || (w.at.scope == 'c' && (!w.at.comp || !EntityHolds(s.ent, w.at.comp))))
        return false;
    uintptr_t v = 0;
    return !w.at.chkAt || (Read(w.at.chkAt, &v) && v == w.at.chkVal);
}
// (2026-12-23 review phone[1]) A field reached through a handle record (Where::hObj): the record still held at [chkAt], still valid
// (int [rec+0xC] < 0) and still naming the target the set was built on. Checked before every write and every put-back; once it
// fails the record is dropped (WRec::dead): the target may be freed or re-used -- nothing is written there again.
bool HandleHolds(const Where& w)
{
    if (!w.hObj)
        return true;
    uintptr_t rec = 0, obj = 0;
    int f = 0;
    return Read(w.chkAt, &rec) && rec == w.chkVal && Read(rec + 0xC, &f) && f < 0 && Read(rec, &obj) && obj == w.hObj;
}
// Each frame: our value where it isn't (a later rewrite by the game counted). Records no longer reachable are skipped.
void Apply(WriteSet& s, unsigned long long now)
{
    ++s.frames;
    const Reach reach = ReachOf(s);
    for (WRec& r : s.w)
    {
        uint64_t cur = 0;
        if (r.dead || !Reachable(s, r, reach))
            continue;
        if (!HandleHolds(r.at))
        {
            r.dead = true; // (2026-12-23 review phone[1]: dropped for good, nothing written)
            continue;
        }
        if (!ReadN(r.addr, r.size, &cur) || (cur & r.mask) == r.want)
            continue;
        if (r.gateMask && (cur & r.gateMask) != r.gateVal)
            continue; // (2026-12-23 review phone[3]: not in the learnt hidden state -- the game's other value there is left alone)
        if (r.wrote)
        {
            ++s.rewrites;
            if (now - s.start <= kReportMs)
                ++s.earlyRewrites;
        }
        if (WriteN(r.addr, r.size, (cur & ~r.mask) | r.want))
        {
            r.wrote = true;
            ++s.writes;
        }
    }
}
// Put back where our value still is and the record is still reachable (the rest forgotten unwritten: it may be freed). The other
// set's records on the same bytes are told (their next write is ours again, not a game rewrite). How many fields went back.
int Restore(WriteSet& s, WriteSet* other)
{
    int n = 0;
    const Reach reach = ReachOf(s);
    for (WRec& r : s.w)
    {
        uint64_t cur = 0;
        // (2026-12-23 review phone[1]: a field through a handle record only while the record still holds its target -- else not put back)
        if (!r.wrote || r.dead || !Reachable(s, r, reach) || !HandleHolds(r.at) || !ReadN(r.addr, r.size, &cur))
            continue;
        // (2026-12-23 review phone[3]) a gated field only from the value we wrote (its whole gated part) and back to the learnt hidden
        // state -- the only value it ever replaced
        const bool ours = r.gateMask ? (cur & r.gateMask) == (((r.gateVal & ~r.mask) | r.want) & r.gateMask) : (cur & r.mask) == r.want;
        const uint64_t put = r.gateMask ? r.gateVal : r.orig;
        if (ours && WriteN(r.addr, r.size, (cur & ~r.mask) | (put & r.mask)))
        {
            ++n;
            if (other)
                for (WRec& q : other->w)
                    if (q.addr < r.addr + static_cast<uintptr_t>(r.size) && r.addr < q.addr + static_cast<uintptr_t>(q.size))
                        q.wrote = false;
        }
    }
    s = WriteSet{};
    return n;
}
// The learnt field's writes on prop p (every object of its kind there). Only the prop's own objects: the handle record and the
// resource object are never learnt (shared by every instance of the mesh -- 2026-12-19 review).
void LearntRecs(const Prop& p, WriteSet& s, const WriteSet* other)
{
    if (!g_learnt.ok)
        return;
    const uint32_t off = g_learnt.off;
    auto add = [&](uintptr_t base, uint32_t size, const Where& at) {
        if (base && off + 4 <= size)
            AddRec(s, base + off, 4, g_learnt.mask, g_learnt.shown, at, other);
    };
    switch (g_learnt.kind)
    {
    case 'e': add(p.ent, 0x200, AtEntity()); break;
    case 'l': add(p.link, 0x80, AtLink()); break;
    default:
        for (int k = 0; k < p.nComps; ++k)
        {
            const Comp& c = p.c[k];
            const bool mesh = c.vt == HostAddr(kMeshVt);
            if (g_learnt.kind == 'm' && mesh)
                add(c.at, 0x60, AtComp(c));
            else if (g_learnt.kind == 'n' && mesh && c.node)
                add(c.node, 0x100, AtNode(c));
            else if (g_learnt.kind == 'c' && !mesh && c.vt == g_learnt.compVt)
                add(c.at, 0x100, AtComp(c));
        }
        break;
    }
}

// ---------------------------------------------------------------- PHONE WATCH V2's learnt fields (2026-12-23; the watch: below)
// A field of the phone's own objects the game flipped while showing it and flipped back when hiding it. Kinds: 'e' entity, 'l' link,
// 'm' a mesh component, 'n' its render node [comp+0x40], 'c' another component (by vtable), 'x' a sub-object one pointer away from
// the entity ('e': the render proxy [e+0x128] among them) or from a component ('m' / 'c'), the pointer read again each time (and
// checked before every write). Never the handle record / resource object, nor a sub-object another prop shares, nor past the
// object's own bytes (the next known object's start). In memory only: a new player / level forgets them.
// (2026-12-23 review phone[0] / [1] / [3]) Nor past the object's REAL size (V2RealSize); a field through a handle record only while
// the record still holds its target (HandleHolds, every write and put-back); each written only from its learnt hidden state (the
// WRec gate), never forced over another value the game holds there.
struct V2Field
{
    char kind = 0, parent = 0; // parent: 'x' only ('e', 'm' or 'c')
    int comp = -1;             // the component's index on the phone ('m' / 'n' / 'c' / 'x' under one)
    uintptr_t compVt = 0;
    uint32_t ptrOff = 0;       // 'x': the parent's field holding the pointer
    bool handle = false;       // 'x': through a handle record ([[parent+ptrOff]] when its +0xC < 0)
    uint32_t off = 0, mask = 0, shown = 0, hidden = 0;
    char what[96] = "";
};
std::vector<V2Field> g_v2Learnt;
int g_v2Gen = 0; // (++ each time g_v2Learnt changes: the show methods using it build again)

// (2026-12-23 review phone[0]) An object's REAL size where it is known -- FUNCTION_MAP "Sizes" (adjacent allocations in the 15:56
// list): pooled prop entity <= 0x1A0, mesh component 0x60, 468AF20 component <= 0x28, render node <= 0xD0, handle record 0x18. Past
// it lie other heap objects (other props' records, nodes, entities), so it bounds what may be learnt, written and walked for
// sub-object pointers. Size not known: only the bytes known to be its own -- the render proxy's +0x130 count / +0x1A8 nodes (0x1B0),
// the animated owner's fields to +0xC40 (its 0x300 read), the clip sampler's owner at +0x148 (0x150) -- else 0x40. The kinds never
// learnt (link, resource object) are not cut here.
uint32_t V2RealSize(char kind, uintptr_t compVt, char parent, uint32_t ptrOff)
{
    const uintptr_t b = Base();
    switch (kind)
    {
    case 'e': return 0x1A0u;
    case 'm': return 0x60u;
    case 'n': return 0xD0u;
    case 'r': return 0x18u;
    case 'c': return compVt == HostAddr(kPairVt) ? 0x28u : compVt == HostAddr(kOwnerVt) ? 0x300u : compVt == HostAddr(kClipVt) ? 0x150u : 0x40u;
    case 'x': return parent == 'e' && ptrOff == 0x128 ? 0x1B0u : 0x40u;
    default: return 0xFFFFFFFFu;
    }
}

// The sub-object at [base + ptrOff] (or through the handle record there), with its check: [chkAt] == chkVal.
uintptr_t V2Sub(uintptr_t base, uint32_t ptrOff, bool handle, uintptr_t* chkVal)
{
    uintptr_t raw = 0;
    if (!base || !Read(base + ptrOff, &raw) || !HeapPtr(raw))
        return 0;
    *chkVal = raw;
    const uintptr_t sub = handle ? ResolveHandle(base + ptrOff) : raw;
    return HeapPtr(sub) ? sub : 0;
}
// The learnt fields' writes on prop p (method "Learnt from watch v2"). How many fields could be placed.
int V2LearntRecs(const Prop& p, WriteSet& s, const WriteSet* other)
{
    int placed = 0;
    for (const V2Field& f : g_v2Learnt)
    {
        uintptr_t obj = 0;
        Where at;
        const Comp* c = nullptr;
        if (f.kind == 'm' || f.kind == 'n' || f.kind == 'c' || (f.kind == 'x' && f.parent != 'e'))
        {
            // the component: the same index with the same vtable, else the first one with that vtable
            if (f.comp >= 0 && f.comp < p.nComps && p.c[f.comp].vt == f.compVt)
                c = &p.c[f.comp];
            for (int k = 0; !c && k < p.nComps; ++k)
                if (p.c[k].vt == f.compVt)
                    c = &p.c[k];
            if (!c)
                continue;
        }
        if (f.off + 4 > V2RealSize(f.kind, f.compVt, f.parent, f.ptrOff))
            continue; // (2026-12-23 review phone[0]: never past the object's real size)
        switch (f.kind)
        {
        case 'e': obj = p.ent; at = AtEntity(); break;
        case 'l': obj = p.link; at = AtLink(); break;
        case 'm':
        case 'c': obj = c->at; at = AtComp(*c); break;
        case 'n':
            obj = c->node;
            at = AtNode(*c);
            break;
        case 'x':
        {
            uintptr_t chk = 0;
            const uintptr_t base = f.parent == 'e' ? p.ent : c->at;
            obj = V2Sub(base, f.ptrOff, f.handle, &chk);
            at = f.parent == 'e' ? AtEntity() : AtComp(*c);
            at.chkAt = base + f.ptrOff;
            at.chkVal = chk;
            if (f.handle)
                at.hObj = obj; // (2026-12-23 review phone[1]: the record re-checked against this target at every write / put-back)
            break;
        }
        default: break;
        }
        if (!obj)
            continue;
        const size_t before = s.w.size();
        AddRec(s, obj + f.off, 4, f.mask, f.shown, at, other);
        if (s.w.size() > before)
        {
            // (2026-12-23 review phone[3]) written only from the learnt HIDDEN state: the whole dword for a small int (a count or a
            // state holding another value then is never forced), the learnt bits of a flag word
            WRec& r = s.w.back();
            const bool small = f.hidden < 0x10000u && (f.hidden ^ f.mask) < 0x10000u;
            r.gateMask = small ? 0xFFFFFFFFull : static_cast<uint64_t>(f.mask);
            r.gateVal = f.hidden & r.gateMask;
        }
        ++placed;
    }
    return placed;
}

// ---------------------------------------------------------------- bones (from the frame callback)
void WantBones(int testA, int testB)
{
    std::lock_guard<std::mutex> lock(g_bonesMutex);
    const int w[kBoneSlots] = {g_sk.hand[0], g_sk.hand[1], g_sk.prop[0], g_sk.prop[1], g_sk.fore[0], g_sk.fore[1], g_sk.head, testA, testB, -1};
    memcpy(g_boneWant, w, sizeof(g_boneWant));
}
bool BoneWorld(int slot, double out[3], unsigned long long maxAgeMs = 250)
{
    std::lock_guard<std::mutex> lock(g_bonesMutex);
    if (slot < 0 || slot >= kBoneSlots || !g_boneOk[slot] || !g_boneTick || Now() - g_boneTick > maxAgeMs)
        return false;
    memcpy(out, g_boneWorld[slot], 3 * sizeof(double));
    return true;
}
bool NodePos(const Prop& p, double out[3]) { return p.ent && ReadBytes(p.ent + 0x20, out, 3 * sizeof(double)); }
double Dist(const double a[3], const double b[3])
{
    const double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

// ---------------------------------------------------------------- the drive (published for game.cpp's point 6)
unsigned long long SetDrive(const DriveReq& r)
{
    std::lock_guard<std::mutex> lock(g_driveMutex);
    const bool same = g_driveReq.mode == r.mode && g_driveReq.bone == r.bone && g_driveReq.ent == r.ent && g_driveReq.owner == r.owner &&
                      g_driveReq.anchor == r.anchor && g_driveReq.anchor2 == r.anchor2 && !memcmp(g_driveReq.off, r.off, sizeof(r.off)) &&
                      !memcmp(g_driveReq.offQ, r.offQ, sizeof(r.offQ)); // (PHONE SCREEN, 2026-12-23: its rotation too)
    if (!same || g_driveReq.mode == kDriveNone)
    {
        g_driveReq = r;
        g_driveReq.id = g_driveNextId++;
        g_driveRes = DriveRes{};
        g_driveRes.id = g_driveReq.id;
    }
    g_driveOn.store(true);
    return g_driveReq.id;
}
// onlyId: cleared only while that request is the one published (the browser's drive and a test's never clear each other's --
// 2026-12-19 review); 0: whatever is published.
void ClearDrive(unsigned long long onlyId = 0)
{
    std::lock_guard<std::mutex> lock(g_driveMutex);
    if (onlyId && g_driveReq.id != onlyId)
        return;
    g_driveReq = DriveReq{};
    g_driveOn.store(false);
}
DriveRes DriveResult(unsigned long long id)
{
    std::lock_guard<std::mutex> lock(g_driveMutex);
    return g_driveRes.id == id ? g_driveRes : DriveRes{};
}

// ---------------------------------------------------------------- tracing (the hand props' components)
// Prop i's components onto the logging vtable copies (the animated owners and clip samplers left alone: every frame, on the pose
// path -- as the headgear trace does), each registered for SlotCall. How many were put on a copy by us now.
int TraceComps(int i, int* already, int* refused)
{
    Prop& p = g_props[i];
    int traced = 0;
    for (int k = 0; k < p.nComps; ++k)
    {
        Comp& c = p.c[k];
        if (c.vt == HostAddr(kOwnerVt) || c.vt == HostAddr(kClipVt))
            continue;
        char label[64];
        snprintf(label, sizeof(label), "phone watch #%d %s[%d]", i, CompKind(c), k);
        const int r = game::PwRtTrace(c.at, label);
        if (r == 2)
        {
            c.mine = true;
            ++traced;
        }
        else if (r == 1 && already)
            ++*already;
        else if (r < 0 && refused)
            ++*refused;
        if (r >= 1)
        {
            std::lock_guard<std::mutex> lock(g_slotMutex);
            SlotObj o;
            o.prop = i;
            o.link = p.link;
            o.ent = p.ent;
            o.hash0 = p.hash;
            if (c.vt == HostAddr(kMeshVt))
                snprintf(o.label, sizeof(o.label), "mesh[%d] %llX", k, static_cast<unsigned long long>(c.id));
            else
                snprintf(o.label, sizeof(o.label), "comp[%d] GRB.exe+%llX", k, Rva(c.vt));
            g_slotObjs[c.at] = o;
        }
    }
    return traced;
}

// ---------------------------------------------------------------- forward
void Disarm(const char* why, bool untraceWrite);
void RestoreBrowser(const char* why);
void EndTest(const char* why);

// ---------------------------------------------------------------- taking the scan's links
void AddFound(const Hit& h, unsigned long long now)
{
    if (h.handle != g_ownerHandle && h.handle != g_playerHandle)
        return;
    const auto known = g_linkIndex.find(h.link);
    if (known != g_linkIndex.end())
    {
        Prop& p = g_props[known->second];
        if (p.gone || p.ent != h.ent) // (the same link object linked again, or to another entity: read again)
        {
            // (2026-12-19 review: only onto an entity of the prop class -- the scan checks the link's shape, not the vtable. A set
            // of ours built on the old entity keeps checking its own entity / link: BrowserStep / TestStep put it back and stop.)
            if (GameVt(h.ent) != HostAddr(kEntityVt))
                return;
            p.gone = false;
            p.ent = h.ent;
            p.type = h.type;
            FillProp(p);
        }
        return;
    }
    if (static_cast<int>(g_props.size()) >= kMaxProps)
        return;
    Prop p;
    p.link = h.link;
    p.ent = h.ent;
    p.handle = h.handle;
    p.onOwner = h.handle == g_ownerHandle;
    p.foundAt = now;
    FillProp(p);
    const int i = static_cast<int>(g_props.size());
    int pooled = -1;
    for (int k = 0; k < i; ++k)
        if (g_props[k].ent == p.ent)
            pooled = k;
    p.spawned = g_w.baselineDone && g_w.phase >= kLearning && pooled < 0; // (a NEW link while armed: not in the baseline)
    g_props.push_back(p);
    g_linkIndex[p.link] = i;
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        g_slotPropCalls.resize(g_props.size(), 0);
        g_slotPropShow.resize(g_props.size(), 0);
        g_slotPropSlots.resize(g_props.size());
        g_slotShowArg.resize(g_props.size(), -1);
    }
    if (g_w.baselineDone && g_w.phase >= kLearning)
    {
        const Prop& q = g_props[i];
        ++g_w.newLinks;
        Line("phone watch: +%lld ms NEW link %p type %d bone %d %s hash %08X entity %p (%s) comps %d mesh id %llX",
             g_w.phase == kWindow ? static_cast<long long>(now - g_w.winOpen) : static_cast<long long>(now - g_w.armAt), reinterpret_cast<void*>(q.link),
             q.type, q.bone, BoneLabel(q), q.hash, reinterpret_cast<void*>(q.ent),
             pooled >= 0 ? (std::string("pooled #") + std::to_string(pooled)).c_str() : "spawned", q.nComps, static_cast<unsigned long long>(MeshId(q)));
        Text("    components: %s", CompList(q).c_str());
        // (watched from now: traced first, then its objects read -- the vptr swap is no change)
        if (HandProp(q) || q.spawned)
            TraceComps(i, nullptr, nullptr);
        WatchProp(i);
    }
}
void TakeScan(unsigned long long now)
{
    std::vector<Hit> hits;
    {
        std::lock_guard<std::mutex> lock(g_scanMutex);
        hits.swap(g_scanOut);
    }
    for (const Hit& h : hits)
        AddFound(h, now);
}

// ---------------------------------------------------------------- the summary line per prop
void PropSummary(int i)
{
    const Prop& p = g_props[i];
    const int m = FirstMesh(p);
    uint16_t f58 = 0, f5a = 0, f5c = 0;
    uint32_t n74 = 0, n84 = 0, rc = 0, eb0 = 0, eb4 = 0, e148 = 0;
    uintptr_t e128 = 0, e18 = 0, next = 0;
    if (m >= 0)
    {
        const Comp& c = p.c[m];
        Read(c.at + 0x58, &f58);
        Read(c.at + 0x5A, &f5a);
        Read(c.at + 0x5C, &f5c);
        if (c.node)
        {
            Read(c.node + 0x74, &n74);
            Read(c.node + 0x84, &n84);
        }
        if (c.rec)
            Read(c.rec + 0x0C, &rc);
    }
    Read(p.ent + 0xB0, &eb0);
    Read(p.ent + 0xB4, &eb4);
    Read(p.ent + 0x128, &e128);
    Read(p.ent + 0x148, &e148);
    Read(p.ent + 0x18, &e18);
    for (int k = 0; k < p.nComps; ++k)
        if (p.c[k].vt == HostAddr(kPairVt))
        {
            next = p.c[k].next;
            break;
        }
    int meshes = 0;
    for (int k = 0; k < p.nComps; ++k)
        meshes += p.c[k].vt == HostAddr(kMeshVt);
    Line("phone watch: prop #%d link %p bone %d %s hash %08X entity %p comps %d | mesh id %llX flags %04X/%04X/%04X node +0x74 %08X +0x84 %08X loaded %u refs %u%s | "
         "e+0xB0 %08X +0xB4 %08X +0x128 %p +0x148 %08X +0x18 %p | 468AF20 next %p%s",
         i, reinterpret_cast<void*>(p.link), p.bone, BoneLabel(p), p.hash, reinterpret_cast<void*>(p.ent), p.nComps, static_cast<unsigned long long>(MeshId(p)),
         f58, f5a, f5c, n74, n84, (rc >> 31) & 1u, rc & 0xFFFFFFu, meshes > 1 ? " (more meshes: see the file)" : "", eb0, eb4, reinterpret_cast<void*>(e128),
         e148, reinterpret_cast<void*>(e18), reinterpret_cast<void*>(next), p.type == 1 ? " [type 1]" : p.onOwner ? "" : " [on the player entity]");
    Text("    components: %s", CompList(p).c_str());
}

// ---------------------------------------------------------------- tracing at the arm
void TraceProps()
{
    int traced = 0, already = 0, refused = 0;
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
        if (!g_props[i].gone && HandProp(g_props[i]))
            traced += TraceComps(i, &already, &refused);
    g_w.traced = traced;
    Line("phone watch: the hand props' components on the logging vtable copies: %d now, %d already on one, %d refused (no stubs left)", traced, already, refused);
}
// Back on their own vtables: only components still listed on an entity still linked (alive now); the rest keep the pass-through
// copy (never written: they may be freed).
void UntraceProps()
{
    g_slotOn.store(false);
    g_slotWinAt.store(0);
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        g_slotObjs.clear();
        g_slotSeen.clear();
        g_slotHide.clear();
    }
    std::vector<uintptr_t> live;
    int left = 0;
    for (Prop& p : g_props)
        for (int k = 0; k < p.nComps; ++k)
        {
            Comp& c = p.c[k];
            if (!c.mine)
                continue;
            c.mine = false;
            if (!p.gone && LinkValid(p) && EntityHolds(p.ent, c.at))
                live.push_back(c.at);
            else
                ++left;
        }
    const int back = live.empty() ? 0 : game::PwRtUntrace(live.data(), static_cast<int>(live.size()));
    if (back || left)
        Line("phone watch: %d component(s) back on their own vtables, %d no longer on a linked prop left on the pass-through copy", back, left);
}
// A new player / owner: the objects may be freed -- nothing written back.
void ForgetTrace()
{
    g_slotOn.store(false);
    g_slotWinAt.store(0);
    std::lock_guard<std::mutex> lock(g_slotMutex);
    g_slotObjs.clear();
    g_slotSeen.clear();
    g_slotHide.clear();
}

// ---------------------------------------------------------------- the per-frame diff
void RunningClasses(char* out, size_t n, bool all)
{
    size_t u = 0;
    out[0] = 0;
    for (int i = 0; i < g_ctx.actionN && u + 24 < n; ++i)
    {
        const Action& a = g_ctx.actions[i];
        if (!all && IsNoise(a.cls))
            continue;
        const int w = all ? snprintf(out + u, n - u, "%s%X (%.1f s)", u ? " " : "", a.cls, (Now() - a.since) / 1000.0)
                          : snprintf(out + u, n - u, "%s%X", u ? " " : "", a.cls);
        u = w > 0 ? std::min(n - 1, u + static_cast<size_t>(w)) : u;
    }
    if (!u)
        snprintf(out, n, all ? "nothing" : "-");
}
void DiffFrame(unsigned long long now)
{
    const bool learning = g_w.phase == kLearning && now < g_w.learnUntil;
    const bool window = g_w.phase == kWindow;
    char classes[160];
    classes[0] = 0;
    bool haveClasses = false;
    std::vector<uint32_t> cur;
    for (size_t oi = 0; oi < g_objs.size(); ++oi)
    {
        WObj& o = g_objs[oi];
        if (!o.ok)
            continue;
        cur.resize(o.last.size());
        if (!ReadBytes(o.at, cur.data(), o.size))
        {
            o.ok = false;
            char nm[100];
            Line("phone watch: +%lld ms %s %p no longer readable", static_cast<long long>(now - (window ? g_w.winOpen : g_w.armAt)), ObjName(o, nm, sizeof(nm)),
                 reinterpret_cast<void*>(o.at));
            continue;
        }
        for (size_t k = 0; k < cur.size(); ++k)
        {
            if (cur[k] == o.last[k])
                continue;
            uint8_t& st = o.st[k];
            const uint32_t from = o.last[k], to = cur[k]; // (o.last is this object's previous frame until the loop's end)
            if (learning)
            {
                st = 0xFF;
                continue;
            }
            if (st == 0xFF)
                continue;
            // MOTION: a float, or a half of a double, moving -- counted, not logged (the hands carry every prop).
            const size_t q = k & ~static_cast<size_t>(1);
            bool motion = FloatLike(from) && FloatLike(to);
            if (!motion && q + 1 < cur.size())
            {
                const uint32_t oldQ[2] = {o.last[q], o.last[q + 1]};
                const uint32_t newQ[2] = {cur[q], cur[q + 1]};
                uint64_t a = 0, b = 0;
                memcpy(&a, oldQ, 8);
                memcpy(&b, newQ, 8);
                motion = DoubleLike(a) && DoubleLike(b);
            }
            if (motion)
            {
                if (window)
                {
                    ++g_w.floatChanges;
                    if (o.prop >= 0)
                        ++g_props[o.prop].floatChanges;
                }
                continue;
            }
            const long long ms = static_cast<long long>(now - (window ? g_w.winOpen : g_w.armAt));
            if (window)
            {
                ++g_w.intChanges;
                const uint64_t key = (static_cast<uint64_t>(oi) << 16) | k;
                const auto f = g_fieldAt.find(key);
                if (f == g_fieldAt.end())
                {
                    if (g_fields.size() < 20000)
                    {
                        Field fd;
                        fd.obj = static_cast<int>(oi);
                        fd.dword = static_cast<int>(k);
                        fd.from = o.base[k];
                        fd.to = to;
                        fd.firstMs = ms;
                        g_fieldAt[key] = static_cast<int>(g_fields.size());
                        g_fields.push_back(fd);
                        if (o.prop >= 0)
                            ++g_props[o.prop].intFields; // (live, for the position lines; the close counts them again without the shared ones)
                    }
                }
                else if (to == g_fields[f->second].from && g_fields[f->second].backMs < 0)
                    g_fields[f->second].backMs = ms;
            }
            if (st >= kPerDword)
                continue;
            const bool may = window ? g_w.winLines < kWinLines : g_w.preLines < kPreLines;
            if (!may)
                continue;
            ++st;
            if (window)
                ++g_w.winLines;
            else
                ++g_w.preLines;
            if (!haveClasses)
            {
                RunningClasses(classes, sizeof(classes), false);
                haveClasses = true;
            }
            char nm[100];
            Line("phone watch: +%lld ms%s %s +0x%zX %08X -> %08X (%g -> %g) [classes %s]", ms, window ? "" : " (armed, before the window)", ObjName(o, nm, sizeof(nm)),
                 k * 4, from, to, static_cast<double>(AsFloat(from)), static_cast<double>(AsFloat(to)), classes);
        }
        memcpy(o.last.data(), cur.data(), o.size);
    }
}
// The objects' dwords that differ from the baseline (floats / doubles that moved only counted).
void DiffSnapshot(const char* title, unsigned long long now)
{
    Text("");
    Text("=== %s (+%lld ms after the arm%s) ===", title, static_cast<long long>(now - g_w.armAt), g_w.winOpen ? "" : "; no window");
    int lines = 0, skipped = 0;
    std::vector<uint32_t> cur;
    for (const WObj& o : g_objs)
    {
        cur.resize(o.base.size());
        if (!ReadBytes(o.at, cur.data(), o.size))
            continue;
        bool header = false;
        int here = 0;
        for (size_t k = 0; k < cur.size(); ++k)
        {
            if (cur[k] == o.base[k])
                continue;
            if (FloatLike(cur[k]) && FloatLike(o.base[k]))
            {
                ++skipped;
                continue;
            }
            if (lines >= 4000 || here >= 64)
                continue;
            if (!header)
            {
                char nm[100];
                Text("  %s %p", ObjName(o, nm, sizeof(nm)), reinterpret_cast<void*>(o.at));
                header = true;
            }
            Text("    +0x%03zX %08X -> %08X%s", k * 4, o.base[k], cur[k], o.st[k] == 0xFF ? " (noisy)" : "");
            ++lines;
            ++here;
        }
    }
    Text("  (%d lines; %d float-like changes skipped)", lines, skipped);
}

// ---------------------------------------------------------------- the action object
std::string InputIds()
{
    uintptr_t mgr = 0;
    uint32_t on[21] = {};
    if (!Read(HostAddr(kInputMgrGlobal), &mgr) || !mgr || !ReadBytes(mgr + 0x634, on, sizeof(on)))
        return "(not read)";
    std::string s;
    int n = 0;
    for (int w = 0; w < 21; ++w)
        for (uint32_t b = on[w]; b && n < 16; b &= b - 1)
        {
            unsigned long bit = 0;
            _BitScanForward(&bit, b);
            char t[12];
            snprintf(t, sizeof(t), "%s%X", n ? " " : "", w * 32 + static_cast<int>(bit));
            s += t;
            ++n;
        }
    return n ? s : "none";
}
void ResolveAction(uintptr_t a, uint32_t cls, long long ms)
{
    uint64_t q[0x60] = {};
    if (!ReadBytes(a, q, sizeof(q)))
    {
        Line("phone watch: +%lld ms action %p (GRB.exe+%X) not readable", ms, reinterpret_cast<void*>(a), cls);
        return;
    }
    Text("  action %p (GRB.exe+%X), its first 0x300 bytes:", reinterpret_cast<void*>(a), cls);
    for (int r = 0; r < 0x60; r += 4)
        Text("    +0x%03X %016llX %016llX %016llX %016llX", r * 8, static_cast<unsigned long long>(q[r]), static_cast<unsigned long long>(q[r + 1]),
             static_cast<unsigned long long>(q[r + 2]), static_cast<unsigned long long>(q[r + 3]));
    int lines = 0;
    for (int k = 1; k < 0x60 && lines < 40; ++k)
    {
        const uint64_t v = q[k];
        if (!HeapPtr(v))
            continue;
        auto match = [&](uintptr_t x) -> int {
            const auto it = g_ptrToProp.find(x);
            return it != g_ptrToProp.end() ? it->second : -1;
        };
        int pi = match(static_cast<uintptr_t>(v));
        bool byHandle = false;
        uintptr_t obj = 0;
        if (pi < 0)
        {
            obj = ResolveHandle(a + 8 * static_cast<uintptr_t>(k));
            if (obj)
            {
                pi = match(obj);
                byHandle = pi >= 0;
            }
        }
        if (pi >= 0 && pi < static_cast<int>(g_props.size()))
        {
            Prop& p = g_props[pi];
            ++p.actionRefs;
            Line("phone watch: +%lld ms action %p +0x%X -> prop #%d | link %p | entity %p%s (%s)", ms, reinterpret_cast<void*>(a), k * 8, pi,
                 reinterpret_cast<void*>(p.link), reinterpret_cast<void*>(p.ent), byHandle ? " (by its handle)" : "",
                 static_cast<uintptr_t>(v) == p.ent ? "the entity" : static_cast<uintptr_t>(v) == p.link ? "the link" : byHandle ? "handle" : "a component");
            ++lines;
        }
        else if (obj && GameVt(obj) == HostAddr(kEntityVt))
        {
            Line("phone watch: +%lld ms action %p +0x%X -> entity %p by its handle (%s)", ms, reinterpret_cast<void*>(a), k * 8, reinterpret_cast<void*>(obj),
                 obj == g_entity ? "the player" : "not one of the links");
            ++lines;
        }
    }
    if (!lines)
        Line("phone watch: +%lld ms action %p (GRB.exe+%X): none of its first 0x300 bytes points at a prop, a link or an entity", ms, reinterpret_cast<void*>(a), cls);
}

// ---------------------------------------------------------------- the player's pieces
std::vector<uintptr_t> PlayerComps()
{
    std::vector<uintptr_t> out;
    uintptr_t list = 0;
    unsigned short n = 0;
    if (!g_entity || !Read(g_entity + 0x90, &list) || !list || !Read(g_entity + 0x9A, &n))
        return out;
    n = std::min<unsigned short>(n, 256);
    out.resize(n);
    if (n && !ReadBytes(list, out.data(), n * sizeof(uintptr_t)))
        out.clear();
    return out;
}
std::string PieceBones(uintptr_t comp)
{
    uintptr_t rec = 0, obj = 0, list = 0;
    unsigned short cnt = 0;
    if (!Read(comp + 0x38, &rec) || !rec || !Read(rec, &obj) || !HeapPtr(obj) || !Read(obj + 0x38, &list) || !Read(obj + 0x40, &cnt) || !list || cnt > 1024)
        return "(not read)";
    if (!cnt)
        return "none (rigid)";
    std::vector<uint32_t> raw(static_cast<size_t>(cnt) * 2);
    if (!ReadBytes(list, raw.data(), raw.size() * sizeof(uint32_t)))
        return "(not read)";
    std::string s;
    for (unsigned k = 0; k < cnt && k < 16; ++k)
    {
        const uint32_t h = raw[2 * static_cast<size_t>(k)];
        const int b = g_sk.ByHash(h);
        char t[48];
        if (b >= 0)
            snprintf(t, sizeof(t), " %d%s%s", b, *g_sk.Name(b) ? " " : "", g_sk.Name(b));
        else
            snprintf(t, sizeof(t), " ?%08X", h);
        s += t;
    }
    if (cnt > 16)
        s += " +" + std::to_string(cnt - 16) + " more";
    return s;
}
void NewPieces(unsigned long long now)
{
    const std::vector<uintptr_t> comps = PlayerComps();
    for (uintptr_t c : comps)
    {
        if (!c || std::find(g_w.playerComps.begin(), g_w.playerComps.end(), c) != g_w.playerComps.end())
            continue;
        g_w.playerComps.push_back(c);
        ++g_w.newPieces;
        const uintptr_t vt = GameVt(c);
        uint64_t id = 0;
        uintptr_t rec = 0;
        if (vt == HostAddr(kMeshVt) && Read(c + 0x38, &rec) && rec)
            Read(rec + 0x10, &id);
        Line("phone watch: +%lld ms NEW player piece %p vt GRB.exe+%llX mesh id %llX bones%s", static_cast<long long>(now - (g_w.winOpen ? g_w.winOpen : g_w.armAt)),
             reinterpret_cast<void*>(c), Rva(vt), static_cast<unsigned long long>(id), vt == HostAddr(kMeshVt) ? PieceBones(c).c_str() : " (not a mesh)");
    }
}

// ---------------------------------------------------------------- positions against the hands
void Positions(unsigned long long now)
{
    if (now < g_w.nextPos || g_w.posLines >= kPosLines)
        return;
    g_w.nextPos = now + kPosMs;
    double lh[3], rh[3], pl[3], pr[3];
    const bool hl = BoneWorld(kBLeftHand, lh), hr = BoneWorld(kBRightHand, rh), hpl = BoneWorld(kBPropL, pl), hpr = BoneWorld(kBPropR, pr);
    if (!hl && !hr)
        return;
    int slotCalls = 0;
    for (int i = 0; i < static_cast<int>(g_props.size()) && g_w.posLines < kPosLines; ++i)
    {
        Prop& p = g_props[i];
        {
            std::lock_guard<std::mutex> lock(g_slotMutex);
            slotCalls = i < static_cast<int>(g_slotPropCalls.size()) ? g_slotPropCalls[i] : 0;
        }
        if (p.gone || (!p.intFields && !p.spawned && !slotCalls))
            continue;
        double pos[3];
        if (!NodePos(p, pos))
            continue;
        if (p.havePos && Dist(pos, p.lastPos) < 0.005)
            continue;
        memcpy(p.lastPos, pos, sizeof(pos));
        p.havePos = true;
        ++g_w.posLines;
        Line("phone watch: +%lld ms pos #%d: %.1f cm LeftHand, %.1f RightHand, %.1f Prop_LeftHand, %.1f Prop_RightHand", static_cast<long long>(now - g_w.winOpen), i,
             hl ? Dist(pos, lh) * 100.0 : -1.0, hr ? Dist(pos, rh) * 100.0 : -1.0, hpl ? Dist(pos, pl) * 100.0 : -1.0, hpr ? Dist(pos, pr) * 100.0 : -1.0);
    }
}

// ---------------------------------------------------------------- the hand item browser's state (the inventory scan is shared)
struct Browser
{
    std::vector<int> items; // prop indices, the list's order
    bool sorted = false;
    size_t propsSeen = 0;
    int num = 0;            // the selected item (1-based; 0 none)
    int prop = -1;
    int method = 0;
    WriteSet show;
    bool reported = false;
    char showWhat[160] = "";
    JobHandle scan;         // THE INVENTORY's whole-memory scan
    unsigned long long scannedAt = 0;
    uintptr_t scannedFor = 0;
    bool front = false;
    unsigned long long frontId = 0, frontAt = 0;
    bool frontReported = false;
    bool listPending = false;
    JobHandle listJob;
    int learntGen = 0;      // g_learntGen the 'Learnt' method was built with
};
Browser g_b;

// ---------------------------------------------------------------- T1..T4's state (here: the browser checks it)
struct TestRun
{
    int which = 0, prop = -1, bone = -1, spare = -1, side = 0;
    uintptr_t ent = 0; // the prop's entity at the start (another one on its link: the test ends)
    unsigned long long start = 0, driveId = 0, applyAt = 0; // (T3: its first 250 ms measure the node unwritten)
    WriteSet ws;
    double d0 = -1.0, d0Sum = 0.0, dSum = 0.0, dOldSum = 0.0;
    int d0N = 0, dN = 0, dOldN = 0;
    char what[160] = "";
};
TestRun g_t;
bool TestDrives() { return g_t.which != 0 && g_t.driveId != 0; } // (T2 / T4: their drive replaced the browser's)

// ---------------------------------------------------------------- arm / window / after
void ResetWatchData()
{
    g_objs.clear();
    g_objAt.clear();
    g_ptrToProp.clear();
    g_fields.clear();
    g_fieldAt.clear();
    for (Prop& p : g_props)
    {
        p.score = p.intFields = p.floatChanges = p.slotCalls = p.showCalls = p.actionRefs = 0;
        p.havePos = false;
        p.spawned = false;
    }
    std::lock_guard<std::mutex> lock(g_slotMutex);
    std::fill(g_slotPropCalls.begin(), g_slotPropCalls.end(), 0);
    std::fill(g_slotPropShow.begin(), g_slotPropShow.end(), 0);
    for (std::string& s : g_slotPropSlots)
        s.clear();
    std::fill(g_slotShowArg.begin(), g_slotShowArg.end(), -1);
    g_slotFirstLogs = g_slotWinLogs = 0;
    g_slotHideLines = 0;
}
void Arm(const char* why, unsigned long long now)
{
    if (!g_ownerHandle)
    {
        Line("phone watch: not armed (%s): the owner's attachment handle isn't known yet -- draw a weapon once", why);
        return;
    }
    if (g_w.phase != kOff)
        Disarm("armed again", true);
    WatchState keep = g_w;
    g_w = WatchState{};
    g_w.lastClose = keep.lastClose;
    g_w.candidate = keep.candidate;
    g_w.candidateScore = keep.candidateScore;
    g_w.padWas = keep.padWas;
    g_w.promptWas = keep.promptWas;
    snprintf(g_w.why, sizeof(g_w.why), "%s", why);
    g_w.phase = kScanning;
    g_w.armAt = now;
    ResetWatchData();
    const std::vector<Region> regs = KnownRegions(kFastBudget);
    const bool whole = regs.empty() || g_props.empty();
    if (whole && g_b.scan.Running())
        g_w.job = g_b.scan; // (the inventory's whole-memory scan is under way: its links are the baseline's)
    else
        g_w.job = StartJob(whole, whole ? std::vector<Region>{} : regs, 0, 0);
    SYSTEMTIME t;
    GetLocalTime(&t);
    Text("");
    Text("=================== PHONE WATCH ARM %04d-%02d-%02d %02d:%02d:%02d.%03d (%s) ===================", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
         t.wMilliseconds, why);
    Line("phone watch: arming (%s): %s scan for the links to the owner's handle %p and the player's %p", why, whole ? "a whole-memory" : "a link-region",
         reinterpret_cast<void*>(g_ownerHandle), reinterpret_cast<void*>(g_playerHandle));
}
void Baseline(unsigned long long now)
{
    TakeScan(now);
    for (Prop& p : g_props)
        if (!p.gone && !LinkValid(p))
            p.gone = true;
    int right = 0, left = 0, other = 0, comps = 0, links = 0;
    for (Prop& p : g_props)
    {
        if (p.gone)
            continue;
        ++links;
        FillProp(p);
        comps += p.nComps;
        const int b = BoneOf(p);
        if (p.type == 2 && p.onOwner && b >= 0 && b == g_sk.prop[1])
            ++right;
        else if (p.type == 2 && p.onOwner && b >= 0 && b == g_sk.prop[0])
            ++left;
        else
            ++other;
    }
    TraceProps();
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
        if (!g_props[i].gone)
            WatchProp(i);
    AddObj(g_entity, 0x200, -1, 'p', -1, "entity");
    {
        uintptr_t list = 0;
        unsigned short n = 0;
        if (Read(g_entity + 0x90, &list) && list && Read(g_entity + 0x9A, &n) && n)
            AddObj(list, std::min<uint32_t>(n, 256u) * 8u, -1, 'L', -1, "component list");
    }
    g_w.playerComps = PlayerComps();
    g_w.armActions.clear();
    for (int i = 0; i < g_ctx.actionN; ++i)
        g_w.armActions.push_back({g_ctx.actions[i].action, g_ctx.actions[i].cls});
    g_w.seenActions = g_w.armActions;
    g_w.baselineDone = true;
    g_w.phase = kLearning;
    g_w.learnUntil = now + kLearnMs;
    g_slotArmAt.store(now);
    g_slotOn.store(true);
    Line("phone watch: armed (%s); owner %p player %p; %d links (%d Prop_RightHand, %d Prop_LeftHand, %d other), %d components; learning noise 2.0 s",
         g_w.why, reinterpret_cast<void*>(g_owner), reinterpret_cast<void*>(g_entity), links, right, left, other, comps);
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
        if (!g_props[i].gone)
            PropSummary(i);
    Text("");
    Text("=== BASELINE (+%lld ms after the arm): %zu objects ===", static_cast<long long>(now - g_w.armAt), g_objs.size());
    for (const WObj& o : g_objs)
    {
        char nm[100];
        Text("  %s %p (0x%X bytes)%s", ObjName(o, nm, sizeof(nm)), reinterpret_cast<void*>(o.at), o.size, o.ok ? "" : " NOT READABLE");
        if (o.ok)
            HexDump(o.at, o.base.data(), o.base.size());
    }
}
void LogLearnt()
{
    if (g_w.learnLogged)
        return;
    g_w.learnLogged = true;
    int steady = 0, noisy = 0;
    for (const WObj& o : g_objs)
        for (uint8_t s : o.st)
            (s == 0xFF ? noisy : steady)++;
    Line("phone watch: noise learnt: %d steady dwords, %d noisy excluded", steady, noisy);
}
void OpenWindow(unsigned long long now, const char* trigger, const Action* a)
{
    if (g_w.phase == kLearning)
    {
        Line("phone watch: learning cut short at %.1f s", (now - (g_w.learnUntil - kLearnMs)) / 1000.0);
        LogLearnt();
    }
    g_w.midDone = false;
    g_w.phase = kWindow;
    g_w.winOpen = now;
    g_w.midAt = now + kMidMs;
    g_w.nextPos = now;
    g_fields.clear();
    g_fieldAt.clear();
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        std::fill(g_slotPropCalls.begin(), g_slotPropCalls.end(), 0);
        std::fill(g_slotPropShow.begin(), g_slotPropShow.end(), 0);
        for (std::string& s : g_slotPropSlots)
            s.clear();
        g_slotWinLogs = 0;
    }
    g_slotWinId.fetch_add(1);
    g_slotWinAt.store(now);
    char running[400];
    RunningClasses(running, sizeof(running), true);
    const std::string ids = InputIds();
    if (a)
    {
        g_w.tracked = a->action;
        g_w.trackedCls = a->cls;
        Line("phone watch: WINDOW open (+0 ms, new class GRB.exe+%X action %p ids %s); running: %s", a->cls, reinterpret_cast<void*>(a->action), ids.c_str(), running);
    }
    else
        Line("phone watch: WINDOW open (+0 ms, %s, ids %s); running: %s", trigger, ids.c_str(), running);
    if (!g_w.writesNoted)
    {
        g_w.writesNoted = true;
        bool writing = false;
        {
            std::lock_guard<std::mutex> lock(g_driveMutex);
            writing = g_driveReq.mode != kDriveNone;
        }
        if (writing || settings::kHandItemShow != 0)
            Line("phone watch: (note: the hand item browser / a test writes during this window -- its fields show as changes)");
    }
    // NEW LINKS: the link regions every ~5 ms for 2 s, the whole memory once at +1 s on a thread of its own (2026-12-19 review: in
    // the same loop it blocked the fast passes from +1 s on).
    g_w.job.Cancel();
    g_w.wholeJob.Cancel();
    g_w.job = StartJob(false, KnownRegions(kFastBudget), kFastMs, 0);
    g_w.wholeJob = StartJob(true, {}, 0, kWholeAtMs);
    if (a)
        ResolveAction(a->action, a->cls, 0);
}
void CloseWindow(unsigned long long now)
{
    const long long winMs = static_cast<long long>(now - g_w.winOpen);
    g_slotWinAt.store(0);
    // THE SCORE: int fields not shared by most props (the hands' motion moves them all), slot calls, the show slot, the action's
    // pointers, a new link.
    int watchedProps = 0;
    for (const Prop& p : g_props)
        watchedProps += !p.gone;
    std::unordered_map<uint32_t, std::unordered_set<int>> byKey; // (kind, offset) -> props
    for (const Field& f : g_fields)
    {
        const WObj& o = g_objs[f.obj];
        if (o.prop >= 0)
            byKey[(static_cast<uint32_t>(o.kind) << 16) | static_cast<uint32_t>(f.dword * 4)].insert(o.prop);
    }
    const size_t commonAt = static_cast<size_t>(std::max(3, (watchedProps * 2) / 5));
    for (Field& f : g_fields)
    {
        const WObj& o = g_objs[f.obj];
        if (o.prop < 0)
            continue;
        f.common = byKey[(static_cast<uint32_t>(o.kind) << 16) | static_cast<uint32_t>(f.dword * 4)].size() > commonAt;
    }
    std::vector<int> showArg;
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
        {
            g_props[i].slotCalls = i < static_cast<int>(g_slotPropCalls.size()) ? g_slotPropCalls[i] : 0;
            g_props[i].showCalls = i < static_cast<int>(g_slotPropShow.size()) ? g_slotPropShow[i] : 0;
        }
        showArg = g_slotShowArg;
    }
    int changedProps = 0;
    for (Prop& p : g_props)
        p.intFields = 0;
    for (const Field& f : g_fields)
    {
        const int pi = g_objs[f.obj].prop;
        if (pi >= 0 && pi < static_cast<int>(g_props.size()) && !f.common)
            ++g_props[pi].intFields;
    }
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
    {
        Prop& p = g_props[i];
        p.score = std::min(p.intFields, 20) * 2 + std::min(p.slotCalls, 10) * 3 + std::min(p.showCalls, 3) * 10 + std::min(p.actionRefs, 3) * 10 + (p.spawned ? 10 : 0);
        changedProps += p.intFields > 0 || p.floatChanges > 0;
    }
    int cand = -1;
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
        if (g_props[i].score > 0 && !IsGun(g_props[i]) && (cand < 0 || g_props[i].score > g_props[cand].score)) // (never the weapon in your hands)
            cand = i;
    auto fieldName = [&](const Field& f, char* buf, size_t n) {
        const WObj& o = g_objs[f.obj];
        snprintf(buf, n, "%s +0x%X", o.label, f.dword * 4);
        return buf;
    };
    std::string fields = "none", slots = "none";
    if (cand >= 0)
    {
        fields.clear();
        int shown = 0;
        for (const Field& f : g_fields)
            if (g_objs[f.obj].prop == cand && !f.common && shown < 6)
            {
                char b[120];
                char t[200];
                snprintf(t, sizeof(t), "%s%s %08X->%08X", shown ? ", " : "", fieldName(f, b, sizeof(b)), f.from, f.to);
                fields += t;
                ++shown;
            }
        if (fields.empty())
            fields = "none";
        std::lock_guard<std::mutex> lock(g_slotMutex);
        if (cand < static_cast<int>(g_slotPropSlots.size()) && !g_slotPropSlots[cand].empty())
            slots = g_slotPropSlots[cand];
    }
    Line("phone watch: WINDOW closed +%lld ms; %d changes on %d props; candidate #%d (score %d: fields %s, slot calls %s)", winMs, g_w.intChanges, changedProps, cand,
         cand >= 0 ? g_props[cand].score : 0, fields.c_str(), slots.c_str());
    Line("phone watch: %d float-like (motion) changes not logged; %d NEW link(s), %d NEW player piece(s); %d slot call lines in the window", g_w.floatChanges,
         g_w.newLinks, g_w.newPieces, g_slotWinLogs);
    // AFTER: the top props.
    std::vector<int> order;
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
        if (g_props[i].score > 0)
            order.push_back(i);
    std::sort(order.begin(), order.end(), [](int a, int b) { return g_props[a].score > g_props[b].score; });
    for (size_t r = 0; r < order.size() && r < 3; ++r)
    {
        const int i = order[r];
        const Prop& p = g_props[i];
        const bool linked = LinkValid(p) && GameVt(p.ent) == HostAddr(kEntityVt);
        const Field* best = nullptr;
        for (const Field& f : g_fields)
            if (g_objs[f.obj].prop == i && !f.common && (!best || (best->backMs < 0 && f.backMs >= 0)))
                best = &f;
        char fn[120] = "(none)";
        char back[64] = "";
        if (best)
        {
            fieldName(*best, fn, sizeof(fn));
            uint32_t now32 = 0;
            const WObj& o = g_objs[best->obj];
            Read(o.at + static_cast<uintptr_t>(best->dword) * 4, &now32);
            if (best->backMs >= 0)
                snprintf(back, sizeof(back), "back to %08X at +%lld ms", best->from, best->backMs);
            else
                snprintf(back, sizeof(back), "not back (%08X, was %08X)", now32, best->from);
        }
        Line("phone watch: AFTER #%d%s: linked %s, field %s %s, %s, mesh id %llX (score %d: %d fields, %d slot calls, %d show / hide calls%s, %d action pointers)", i,
             IsGun(p) ? " (the weapon in your hands: never the candidate)" : "", linked ? "yes" : "no", fn, best ? back : "",
             !linked ? "destroyed" : p.spawned ? "spawned" : "pooled", static_cast<unsigned long long>(MeshId(p)), p.score,
             p.intFields, p.slotCalls, p.showCalls,
             i < static_cast<int>(showArg.size()) && showArg[i] >= 0 ? (std::string(", the last with show = ") + std::to_string(showArg[i])).c_str() : "",
             p.actionRefs);
    }
    // THE LEARNT FIELD: the candidate's FLAG the game flipped -- a mesh / render node field of 1-2 bits first, then the entity's,
    // then the link's / another component's, then up to 4 bits; one that flipped back preferred. (2026-12-19 review: T1 and the
    // method 'Learnt' write it every frame, so only a flag of the prop's OWN objects: never the handle record or the resource object
    // -- shared by every instance of the mesh: its loaded bit, its refcount -- never a dword of a pointer, before or after, and
    // never a change of more than 4 bits. Nothing qualifies: nothing learnt, T1 and 'Learnt' stay inert.)
    if (cand >= 0)
    {
        const Field* pick = nullptr;
        int pickRank = 99, pointers = 0, shared = 0, wide = 0;
        for (const Field& f : g_fields)
        {
            const WObj& o = g_objs[f.obj];
            if (o.prop != cand || f.common)
                continue;
            if (o.kind != 'm' && o.kind != 'n' && o.kind != 'e' && o.kind != 'l' && o.kind != 'c')
            {
                ++shared;
                continue;
            }
            const int bits = PopCount(f.from ^ f.to);
            if (bits < 1 || bits > 4)
            {
                ++wide;
                continue;
            }
            // (the aligned qword around it, before and after: the sibling dword from the baseline / the last read)
            const size_t k = static_cast<size_t>(f.dword), q = k & ~static_cast<size_t>(1);
            if (q + 1 < o.base.size() && q + 1 < o.last.size())
            {
                uint32_t a[2] = {o.base[q], o.base[q + 1]}, b[2] = {o.last[q], o.last[q + 1]};
                a[k - q] = f.from;
                b[k - q] = f.to;
                uint64_t qa = 0, qb = 0;
                memcpy(&qa, a, sizeof(qa));
                memcpy(&qb, b, sizeof(qb));
                if (PointerLike(qa) || PointerLike(qb))
                {
                    ++pointers;
                    continue;
                }
            }
            int rank = (o.kind == 'm' || o.kind == 'n') && bits <= 2 ? 0 : o.kind == 'e' && bits <= 2 ? 2 : bits <= 2 ? 4 : 6;
            if (f.backMs < 0)
                ++rank;
            if (rank < pickRank)
            {
                pick = &f;
                pickRank = rank;
            }
        }
        if (pick)
        {
            const WObj& o = g_objs[pick->obj];
            Learnt l;
            l.ok = true;
            l.kind = o.kind;
            l.off = static_cast<uint32_t>(pick->dword * 4);
            l.mask = pick->from ^ pick->to;
            l.shown = pick->to & l.mask;
            l.hidden = pick->from & l.mask;
            l.prop = cand;
            l.meshId = MeshId(g_props[cand]);
            if (o.kind == 'c' && o.comp >= 0 && o.comp < g_props[cand].nComps)
                l.compVt = g_props[cand].c[o.comp].vt;
            snprintf(l.what, sizeof(l.what), "%s +0x%X mask %08X -> %08X", o.label, l.off, l.mask, l.shown);
            g_learnt = l;
            ++g_learntGen;
            Line("phone watch: learnt field: #%d %s +0x%X mask %08X shown %08X (hidden %08X)%s -- T1 and the show method 'Learnt' write it", cand, o.label, l.off, l.mask,
                 l.shown, l.hidden, pick->backMs >= 0 ? ", flipped back after" : ", not back by the close");
        }
        else
            Line("phone watch: nothing learnt: none of the candidate's changes is a flag of its own objects (%d on the shared record / resource, %d pointer "
                 "dwords, %d of more than 4 bits; the rest float-like or shared by most props; its slot calls: %s)%s%s",
                 shared, pointers, wide, slots.c_str(), g_learnt.ok ? " -- the earlier learnt field kept: " : "", g_learnt.ok ? g_learnt.what : "");
    }
    else
        Line("phone watch: no candidate: no prop changed an int field, got a slot call or was pointed at by the action -- the phone may be a per-action spawn "
             "the scans missed, or its hide is not in the watched objects");
    g_w.candidate = cand;
    g_w.candidateScore = cand >= 0 ? g_props[cand].score : 0;
    DiffSnapshot("AFTER", now);
    Disarm("the window closed", true);
}
// Off / closed / timed out / armed again: the scan stopped, the objects back on their vtables (untraceWrite: they are alive), the file.
void Disarm(const char* why, bool untraceWrite)
{
    if (g_w.phase == kOff)
        return;
    if (g_w.job.done != g_b.scan.done) // (an arm during the inventory's scan shares it: left to finish, the browser's list needs it)
        g_w.job.Cancel();
    g_w.wholeJob.Cancel();
    if (untraceWrite)
        UntraceProps();
    else
        ForgetTrace();
    if (g_w.phase != kWindow || std::strcmp(why, "the window closed") != 0)
        Line("phone watch: disarmed (%s)", why);
    g_w.phase = kOff;
    g_w.lastClose = Now();
    g_objs.clear();
    g_objAt.clear();
    FlushWatchFile();
}
void WatchStep(unsigned long long now, unsigned buttons)
{
    // INVESTIGATE: its rising edge (the merged verb seen in the last 300 ms, not the frame before).
    const unsigned long long pa = g_promptAt.load();
    const bool promptNow = pa && now >= pa && now - pa < 300;
    const bool promptEdge = promptNow && !g_w.promptWas;
    g_w.promptWas = promptNow;
    const bool xNow = (g_ctx.pad & kPadX) != 0, xEdge = xNow && !(g_w.padWas & kPadX);
    g_w.padWas = g_ctx.pad;
    if (!settings::kPhoneWatch)
    {
        if (g_w.phase != kOff)
            Disarm("turned off", true);
        return;
    }
    if (buttons & settings::kPhoneBtnArm)
        Arm("button", now);
    else if (promptEdge && g_w.phase == kOff && now - g_w.lastClose >= kCooldownMs)
    {
        char why[48];
        snprintf(why, sizeof(why), "prompt INVESTIGATE (0x%X)", g_promptId.load());
        Arm(why, now);
    }
    switch (g_w.phase)
    {
    case kScanning:
        TakeScan(now);
        if (xEdge)
            Line("phone watch: X pressed while the links are still being scanned -- too early: wait for 'armed' (the dashboard note), then X");
        if (g_w.job.Finished())
            Baseline(now);
        else if (now - g_w.armAt > kScanTimeoutMs)
        {
            Line("phone watch: the scan didn't finish in %.0f s", kScanTimeoutMs / 1000.0);
            Disarm("the scan timed out", true);
        }
        return;
    case kLearning:
    case kArmed:
    {
        TakeScan(now);
        DiffFrame(now);
        NewPieces(now);
        if (g_w.phase == kLearning && now >= g_w.learnUntil)
        {
            LogLearnt();
            g_w.phase = kArmed;
        }
        // THE WINDOW: the X press, or a new action that isn't Noise.
        const Action* fresh = nullptr;
        for (int i = 0; i < g_ctx.actionN; ++i)
        {
            const Action& a = g_ctx.actions[i];
            if (!SeenFirst(a))
                continue;
            if (!IsNoise(a.cls) && !fresh)
                fresh = &a;
        }
        if (xEdge || fresh)
        {
            OpenWindow(now, "X press", xEdge ? nullptr : fresh);
            if (xEdge && fresh)
            {
                g_w.tracked = fresh->action;
                g_w.trackedCls = fresh->cls;
                Line("phone watch: +0 ms action start GRB.exe+%X %p (with the X press)", fresh->cls, reinterpret_cast<void*>(fresh->action));
                ResolveAction(fresh->action, fresh->cls, 0);
            }
        }
        else if (g_w.phase == kArmed && now - g_w.armAt > kArmTimeoutMs)
            Disarm("no X press or new action in 60 s", true);
        return;
    }
    case kWindow:
    {
        TakeScan(now);
        DiffFrame(now);
        NewPieces(now);
        Positions(now);
        const long long ms = static_cast<long long>(now - g_w.winOpen);
        for (int i = 0; i < g_ctx.actionN; ++i)
        {
            const Action& a = g_ctx.actions[i];
            if (!SeenFirst(a))
                continue;
            if (IsNoise(a.cls))
                continue;
            Line("phone watch: +%lld ms action start GRB.exe+%X %p", ms, a.cls, reinterpret_cast<void*>(a.action));
            if (!g_w.tracked && ms <= 1500)
            {
                g_w.tracked = a.action;
                g_w.trackedCls = a.cls;
            }
            if (g_w.seenActions.size() < 64)
                ResolveAction(a.action, a.cls, ms);
        }
        if (g_w.tracked && !g_w.actEndAt)
        {
            bool still = false;
            for (int i = 0; i < g_ctx.actionN && !still; ++i)
                still = g_ctx.actions[i].action == g_w.tracked && g_ctx.actions[i].cls == g_w.trackedCls;
            if (!still)
            {
                g_w.actEndAt = now;
                Line("phone watch: +%lld ms the action GRB.exe+%X %p ended; the window closes in 3 s", ms, g_w.trackedCls, reinterpret_cast<void*>(g_w.tracked));
            }
        }
        if (!g_w.midDone && (now >= g_w.midAt || g_w.actEndAt))
        {
            g_w.midDone = true;
            DiffSnapshot("MID", now);
        }
        const bool close = (g_w.actEndAt && now >= g_w.actEndAt + kAfterMs) || (!g_w.tracked && now >= g_w.winOpen + kWinNoActionMs) || now >= g_w.winOpen + kWinMaxMs;
        if (close)
        {
            TakeScan(now);
            if (!g_w.midDone)
                DiffSnapshot("MID", now);
            CloseWindow(now);
        }
        return;
    }
    default:
        return;
    }
}

// ---------------------------------------------------------------- the hand item browser
// THE INVENTORY: one whole-memory scan per owner handle while the watch or the browser is on (the browser's list; the watch's arm
// then re-reads only the link regions -- ms, not the whole memory's seconds while you stand at the prompt).
// (2026-12-23 review phone[5]) need = PhoneScanWanted(): the phone screen being on (the default) no longer starts it by itself --
// only once the phone is needed; never re-run for the same owner handle (no timed re-scans).
// (2026-12-23 review phone[5], finished) for the phone screen alone it is THE GENTLE SCAN (Throttle: idle priority, 1 ms given up
// every 4 MB -- longer, but it can't hitch the game); hurry = PhoneDiagnostic(): a phone diagnostic waits on it -- full speed, as
// before (and a gentle one under way is hurried).
void Inventory(unsigned long long now, bool need, bool hurry)
{
    if (need && g_ownerHandle && g_b.scannedFor != g_ownerHandle && !g_b.scan.Running() && g_w.phase == kOff)
    {
        g_b.scan = StartJob(true, {}, 0, 0, !hurry);
        g_b.scannedFor = g_ownerHandle;
        Line("hand items: scanning the memory for the links to the owner (%s)",
             hurry ? "a few seconds" : "in the background: idle priority, 1 ms given up every 4 MB read -- a few seconds or more");
    }
    else if (hurry && g_b.scan.Running())
        g_b.scan.Hurry();
    TakeScan(now);
    if (g_b.scan.Finished())
    {
        g_b.scan = JobHandle{};
        g_b.scannedAt = now;
        for (Prop& p : g_props)
            if (!p.gone && !LinkValid(p))
                p.gone = true;
        const unsigned long long bytes = g_lastWholeBytes.load();
        Line("hand items: the scan found %zu link(s) (%llu ms for the whole memory: %llu MB, %llu pages read)", g_props.size(), g_lastWholeMs.load(),
             bytes >> 20, bytes >> 12);
    }
}
bool IsItem(const Prop& p) { return p.type == 2 && p.onOwner && !IsGun(p); } // (the weapon in your hands left out -- 2026-12-19 review)
int Category(const Prop& p)
{
    const int b = BoneOf(p);
    return b >= 0 && b == g_sk.prop[1] ? 0 : b >= 0 && b == g_sk.prop[0] ? 1 : g_sk.PropBone(b) ? 2 : 3;
}
void BuildItems()
{
    if (g_b.propsSeen == g_props.size() && g_b.sorted)
        return;
    if (!g_b.sorted || g_b.num == 0)
    {
        g_b.items.clear();
        for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
            if (IsItem(g_props[i]))
                g_b.items.push_back(i);
        std::sort(g_b.items.begin(), g_b.items.end(), [](int a, int b) {
            const Prop &pa = g_props[a], &pb = g_props[b];
            const int ca = Category(pa), cb = Category(pb);
            if (ca != cb)
                return ca < cb;
            const int ba = BoneOf(pa), bb = BoneOf(pb);
            if (ba != bb)
                return ba < bb;
            const uint64_t ma = MeshId(pa), mb = MeshId(pb);
            if (ma != mb)
                return ma < mb;
            return pa.link < pb.link;
        });
        g_b.sorted = !g_b.items.empty();
    }
    else
        for (size_t i = g_b.propsSeen; i < g_props.size(); ++i)
            if (IsItem(g_props[i]))
                g_b.items.push_back(static_cast<int>(i)); // (an item selected: the new ones at the end, the numbers stay)
    g_b.propsSeen = g_props.size();
    settings::gHandItemCount = static_cast<int>(g_b.items.size());
}
int ItemNumberOf(int prop)
{
    for (size_t k = 0; k < g_b.items.size(); ++k)
        if (g_b.items[k] == prop)
            return static_cast<int>(k) + 1;
    return 0;
}
void IdentityLine(int num, int pi)
{
    const Prop& p = g_props[pi];
    const int m = FirstMesh(p);
    uint16_t fl = 0;
    uint32_t n84 = 0, eb0 = 0;
    uintptr_t e128 = 0;
    int inRange = 0, meshes = 0;
    for (int k = 0; k < p.nComps; ++k)
    {
        if (p.c[k].vt != HostAddr(kMeshVt))
            continue;
        ++meshes;
        uint32_t v = 0;
        if (p.c[k].node && Read(p.c[k].node + 0x84, &v) && (v & 0x80000000u))
            ++inRange;
    }
    if (m >= 0)
    {
        Read(p.c[m].at + 0x58, &fl);
        if (p.c[m].node)
            Read(p.c[m].node + 0x84, &n84);
    }
    Read(p.ent + 0xB0, &eb0);
    Read(p.ent + 0x128, &e128);
    Line("hand item %d of %zu (prop #%d): link %p bone %d %s (hash %08X) entity %p, %d components (%s) | mesh id %llX flags %04X, in range %d of %d meshes (node +0x84 "
         "%08X) | e+0xB0 %08X +0x128 %p%s",
         num, g_b.items.size(), pi, reinterpret_cast<void*>(p.link), p.bone, BoneLabel(p), p.hash, reinterpret_cast<void*>(p.ent), p.nComps, CompList(p).c_str(),
         static_cast<unsigned long long>(MeshId(p)), fl, inRange, meshes, n84, eb0, reinterpret_cast<void*>(e128), p.gone ? " -- GONE (its link no longer holds)" : "");
}
// (other: the test's set -- a field it holds keeps the game's value as the original, 2026-12-19 review)
bool BuildShow(int method, const Prop& p, WriteSet& ws, char* what, size_t n, const WriteSet* other)
{
    ws = WriteSet{};
    ws.ent = p.ent;
    ws.link = p.link;
    int already = 0, count = 0;
    switch (method)
    {
    case 1: // render node +0x84 bit 31 ("in range") set
        for (int k = 0; k < p.nComps; ++k)
            if (p.c[k].vt == HostAddr(kMeshVt) && p.c[k].node)
            {
                uint32_t v = 0;
                Read(p.c[k].node + 0x84, &v);
                already += (v & 0x80000000u) != 0;
                ++count;
                AddRec(ws, p.c[k].node + 0x84, 4, 0x80000000u, 0x80000000u, AtNode(p.c[k]), other);
            }
        snprintf(what, n, "render node +0x84 bit 31 set on %d mesh(es) (%d had it already)", count, already);
        break;
    case 2: // mesh flags +0x58 bits 0x02 / 0x04 cleared (u16)
        for (int k = 0; k < p.nComps; ++k)
            if (p.c[k].vt == HostAddr(kMeshVt))
            {
                uint16_t v = 0;
                Read(p.c[k].at + 0x58, &v);
                already += (v & 6u) == 0;
                ++count;
                AddRec(ws, p.c[k].at + 0x58, 2, 0x0006u, 0, AtComp(p.c[k]), other);
            }
        snprintf(what, n, "mesh flags +0x58 bits 0x02 / 0x04 cleared on %d mesh(es) (%d had neither)", count, already);
        break;
    case 3: // entity +0xB0 bit 19 flipped (against the game's value: a test holding it doesn't count)
    {
        uint32_t v = 0;
        Read(p.ent + 0xB0, &v);
        v = static_cast<uint32_t>(GameValue(p.ent + 0xB0, 4, v, other));
        const uint32_t bit = 1u << 19;
        AddRec(ws, p.ent + 0xB0, 4, bit, (v & bit) ? 0 : bit, AtEntity(), other);
        snprintf(what, n, "entity +0xB0 bit 19 %s (was %s)", (v & bit) ? "cleared" : "set", (v & bit) ? "set" : "clear");
        break;
    }
    case 4: // the learnt field
        if (!g_learnt.ok)
        {
            snprintf(what, n, "nothing learnt yet (run the phone watch: INVESTIGATE, X)");
            return false;
        }
        LearntRecs(p, ws, other);
        snprintf(what, n, "the learnt field %s on %zu object(s)", g_learnt.what, ws.w.size());
        break;
    case 5: // (2026-12-23, PHONE VISIBILITY) the entity's own hidden bit +0xB0 bit 7 cleared (static: SetHidden GRB.exe+11BB510)
    {
        // (2026-12-23 later: no dirty bit makes the game republish it -- the render-update record's hidden bit is written only inside
        // the setters' publish calls 117DD10 / 117DC50; FUNCTION_MAP.md "Render-update records: no dirty bit". Kept as a data probe.)
        uint32_t v = 0;
        Read(p.ent + 0xB0, &v);
        AddRec(ws, p.ent + 0xB0, 4, 0x80u, 0, AtEntity(), other);
        snprintf(what, n, "entity +0xB0 bit 7 (hidden) cleared (was %s; +0xB0 %08X; bit 16, the parent's hidden, %s)", (v & 0x80u) ? "set" : "clear", v,
                 (v & 0x10000u) ? "SET -- still hidden through it" : "clear");
        break;
    }
    case 6: // (2026-12-23) PHONE WATCH V2's learnt fields
    {
        if (g_v2Learnt.empty())
        {
            snprintf(what, n, "nothing learnt yet (Phone watch v2: arm, do an intel investigate)");
            return false;
        }
        const int placed = V2LearntRecs(p, ws, other);
        snprintf(what, n, "%d of %zu field(s) phone watch v2 learnt placed on this item", placed, g_v2Learnt.size());
        break;
    }
    default:
        snprintf(what, n, "identify only");
        return false;
    }
    return !ws.w.empty();
}
// Put back what is still reachable (Restore checks each record against the set's own entity / link / component / node: the entity
// alive -- even re-parented by the game through another link object -- gets its fields back; what may be freed is forgotten
// unwritten). (2026-12-19 review: this used to drop the whole set as soon as the prop's original link no longer validated.)
int SafeRestore(WriteSet& s, WriteSet* other) { return Restore(s, other); }
void RestoreBrowser(const char* why)
{
    if (!g_b.show.Empty())
    {
        const int back = SafeRestore(g_b.show, &g_t.ws);
        if (g_b.num > 0)
            Line("hand item %d: %s put back (%d field(s); %s)", g_b.num, settings::kHandItemShowNames[std::clamp(g_b.method, 0, settings::kHandItemShowMethods - 1)], back, why);
    }
    g_b.reported = false;
}
void EndFront(const char* why)
{
    if (!g_b.front)
        return;
    const DriveRes r = DriveResult(g_b.frontId);
    ClearDrive(g_b.frontId);
    g_b.front = false;
    Line("hand item %d: in front of you for %d frames (%d put back at the callback); node %.3f m from the target at the callback (avg of %d) -- %s", g_b.num, r.frames,
         r.held, r.distN ? r.distSum / r.distN : -1.0, r.distN, why);
}
void BrowserStep(unsigned long long now)
{
    const int want = settings::kHandItem;
    if (want <= 0)
    {
        if (g_b.num != 0 || !g_b.show.Empty() || g_b.front)
        {
            RestoreBrowser("no item selected");
            EndFront("no item selected");
            g_b.num = 0;
            g_b.prop = -1;
        }
        return;
    }
    BuildItems();
    const int count = static_cast<int>(g_b.items.size());
    if (want > count && count > 0)
        settings::kHandItem = count;
    const int num = std::min(want, count);
    const int pi = num > 0 ? g_b.items[static_cast<size_t>(num) - 1] : -1;
    if (num != g_b.num || pi != g_b.prop)
    {
        RestoreBrowser("another item selected");
        EndFront("another item selected");
        g_b.num = num;
        g_b.prop = pi;
        g_b.method = -1; // (applied again below)
        if (pi >= 0)
        {
            FillProp(g_props[pi]);
            IdentityLine(num, pi);
        }
    }
    if (pi < 0)
        return;
    Prop& p = g_props[pi];
    if (!p.gone && !PropIntact(p))
    {
        // (2026-12-19 review: an entity that no longer reads as the prop class -- freed, the allocator's free-list pointer in its
        // vptr -- is gone too, not only one whose link no longer holds; only a changed component list is read again)
        const bool entOk = LinkValid(p) && GameVt(p.ent) == HostAddr(kEntityVt);
        if (!g_b.show.Empty())
            RestoreBrowser(entOk ? "its components changed" : "its link or entity no longer holds"); // (only what is still reachable)
        if (!entOk)
        {
            p.gone = true;
            Line("hand item %d: its link or entity no longer holds -- left alone", num);
        }
        else
            FillProp(p); // (its components changed: read again, the method below rebuilds)
        g_b.method = -1;
    }
    // (2026-12-19 review) another entity on its link since the show was built (the scan read the link again): put back, built again
    if (!g_b.show.Empty() && g_b.show.ent != p.ent)
    {
        RestoreBrowser("its link holds another entity now");
        g_b.method = -1;
    }
    // Written to only while it is intact and not the weapon in your hands (the list is kept while an item is selected: a weapon
    // drawn since can be in it).
    const bool isGun = IsGun(p);
    const bool live = !p.gone && !isGun && PropIntact(p);
    static int gunNoted = -1;
    if (isGun && gunNoted != pi)
    {
        gunNoted = pi;
        Line("hand item %d is the weapon in your hands now -- nothing written to it, not driven", num);
    }
    else if (!isGun && gunNoted == pi)
        gunNoted = -1;
    if (!live && !g_b.show.Empty())
    {
        RestoreBrowser(isGun ? "it is the weapon in your hands now" : "it no longer holds");
        g_b.method = -1;
    }
    // THE SHOW METHOD: written every frame while selected; the game's rewrites in the first 1 s reported once.
    const int method = std::clamp(settings::kHandItemShow, 0, settings::kHandItemShowMethods - 1);
    if (((method == 4 && g_b.method == 4) || (method == 6 && g_b.method == 6)) && g_b.learntGen != g_learntGen + (g_v2Gen << 16))
    {
        RestoreBrowser("a new field was learnt"); // (built again below -- 2026-12-19 review; 2026-12-23: phone watch v2's too)
        g_b.method = -1;
    }
    if (method != g_b.method)
    {
        RestoreBrowser("the method changed");
        g_b.method = live || !method ? method : -1; // (not live: built once it is)
        g_b.reported = false;
        if (method && live)
        {
            g_b.learntGen = g_learntGen + (g_v2Gen << 16);
            if (BuildShow(method, p, g_b.show, g_b.showWhat, sizeof(g_b.showWhat), &g_t.ws))
            {
                g_b.show.prop = pi;
                g_b.show.start = now;
                p.tried |= 1u << method;
            }
            else
                Line("hand item %d: %s: %s -- nothing written", num, settings::kHandItemShowNames[method], g_b.showWhat);
        }
    }
    if (!g_b.show.Empty() && live)
    {
        Apply(g_b.show, now);
        p.triedFrames[method] = g_b.show.frames;
        p.triedRewrites[method] = g_b.show.rewrites;
        p.triedWrites[method] = g_b.show.writes;
        if (!g_b.reported && now - g_b.show.start >= kReportMs)
        {
            g_b.reported = true;
            Line("hand item %d: %s: %s; wrote %d time(s) in %d frames, the game rewrote it %d time(s) in the first 1 s", num, settings::kHandItemShowNames[method],
                 g_b.showWhat, g_b.show.writes, g_b.show.frames, g_b.show.earlyRewrites);
        }
    }
    // BRING IT IN FRONT OF ME: its link bone 35 cm before the head at point 6 (T2 / T4's drive wins while it runs; T1 / T3 don't
    // drive, so it goes on through them -- 2026-12-19 review). Only a LEAF bone (the prop bones are): one with children -- the
    // Hips / Spine1 / Neck helpers' -- would carry the body (and the head the eyes ride) along.
    const int bone = BoneOf(p);
    const bool leaf = bone > 0 && g_sk.Desc(bone) == 0;
    static int lastRefused = -1;
    if (settings::kHandItemFront && live && bone > 0 && !leaf && lastRefused != pi)
    {
        lastRefused = pi;
        Line("hand item %d: not brought in front of you: its bone %d %s has %u child bone(s) -- only leaf bones (the prop bones) are driven", num, bone,
             g_sk.Name(bone), static_cast<unsigned>(g_sk.Desc(bone)));
    }
    const bool testDrives = TestDrives();
    const bool front = settings::kHandItemFront && live && leaf && g_owner && !testDrives;
    if (front)
    {
        DriveReq r;
        r.owner = g_owner;
        r.ent = p.ent;
        r.bone = bone;
        r.hash = g_sk.Hash(bone);
        r.mode = kDriveFront;
        r.off[0] = 0.0f;
        r.off[1] = 0.35f;
        r.off[2] = -0.05f;
        const unsigned long long id = SetDrive(r);
        if (!g_b.front || id != g_b.frontId)
        {
            g_b.front = true;
            g_b.frontId = id;
            g_b.frontAt = now;
            g_b.frontReported = false;
            int shared = 0;
            for (const Prop& o : g_props)
                shared += !o.gone && o.type == 2 && o.onOwner && BoneOf(o) == bone;
            Line("hand item %d: bringing it in front of you: bone %d %s driven at point 6 (%d item(s) hang on that bone -- they all come along)", num, bone,
                 g_sk.Name(bone), shared);
        }
        if (!g_b.frontReported && now - g_b.frontAt >= kReportMs)
        {
            g_b.frontReported = true;
            const DriveRes r2 = DriveResult(g_b.frontId);
            Line("hand item %d: in front of you: driven %d frames in 1 s; node %.3f m from the target at the callback%s", num, r2.frames,
                 r2.distN ? r2.distSum / r2.distN : -1.0, !r2.frames ? " -- point 6 isn't reached (arm IK / gun to controller / head bone view off?)" : "");
        }
    }
    else if (g_b.front && !testDrives)
        EndFront(settings::kHandItemFront ? "the item can't be driven" : "turned off");
    else if (g_b.front)
        g_b.front = false; // (T2 / T4 took the drive: their request replaced ours, EndTest clears it; set again after)
}

// ---------------------------------------------------------------- T1..T4
int TestTarget()
{
    // (never the weapon in your hands -- 2026-12-19 review)
    if (g_w.candidate >= 0 && g_w.candidate < static_cast<int>(g_props.size()) && !g_props[g_w.candidate].gone && !IsGun(g_props[g_w.candidate]) &&
        LinkValid(g_props[g_w.candidate]))
        return g_w.candidate;
    if (g_b.prop >= 0 && g_b.prop < static_cast<int>(g_props.size()) && !g_props[g_b.prop].gone && !IsGun(g_props[g_b.prop]))
        return g_b.prop;
    return -1;
}
// A spare prop bone: a sibling of `bone` with the same record type, no descendants, another hash; one no link hangs on first.
int SpareBone(int bone)
{
    const int parent = g_sk.Parent(bone);
    if (parent < 0)
        return -1;
    int best = -1, bestLinks = 1 << 30;
    for (int b = 0; b < g_sk.n; ++b)
    {
        if (b == bone || g_sk.Parent(b) != parent || g_sk.Type(b) != g_sk.Type(bone) || g_sk.Desc(b) != 0 || g_sk.Hash(b) == g_sk.Hash(bone))
            continue;
        int links = 0;
        for (const Prop& p : g_props)
            links += !p.gone && p.type == 2 && BoneOf(p) == b;
        if (links < bestLinks)
        {
            best = b;
            bestLinks = links;
        }
    }
    return best;
}
void EndTest(const char* why)
{
    if (!g_t.which)
        return;
    const int pi = g_t.prop;
    const DriveRes r = g_t.driveId ? DriveResult(g_t.driveId) : DriveRes{};
    if (g_t.driveId)
        ClearDrive(g_t.driveId);
    const int frames = g_t.ws.frames, rewrites = g_t.ws.rewrites;
    const int back = SafeRestore(g_t.ws, &g_b.show);
    switch (g_t.which)
    {
    case 1:
        Line("phone watch: T1: written %d frames, game rewrote it %d times (prop #%d: %s; %d field(s) put back; %s)", frames, rewrites, pi, g_t.what, back, why);
        snprintf(settings::gPhoneTestNote, sizeof(settings::gPhoneTestNote), "T1 #%d: %d frames, rewrote %d", pi, frames, rewrites);
        break;
    case 2:
        Line("phone watch: T2: driven %d frames; node %.3f m from target at the callback (prop #%d bone %d %s -> the %s forearm; avg of %d, last %.3f; %s)", r.frames,
             r.distN ? r.distSum / r.distN : -1.0, pi, g_t.bone, g_sk.Name(g_t.bone), g_t.side ? "right" : "left", r.distN, r.distLast, why);
        snprintf(settings::gPhoneTestNote, sizeof(settings::gPhoneTestNote), "T2 #%d: %d frames, node %.3f m off", pi, r.frames, r.distN ? r.distSum / r.distN : -1.0);
        break;
    case 3:
        Line("phone watch: T3: link +0x50 x +0.10 m for %d frames (game rewrote it %d times); node %.3f m from its bone before, %.3f during (avg of %d): moved %.3f m "
             "(prop #%d; %d field(s) put back; %s)",
             frames, rewrites, g_t.d0, g_t.dN ? g_t.dSum / g_t.dN : -1.0, g_t.dN, g_t.dN && g_t.d0 >= 0 ? g_t.dSum / g_t.dN - g_t.d0 : 0.0, pi, back, why);
        snprintf(settings::gPhoneTestNote, sizeof(settings::gPhoneTestNote), "T3 #%d: node %.3f -> %.3f m off its bone", pi, g_t.d0, g_t.dN ? g_t.dSum / g_t.dN : -1.0);
        break;
    case 4:
        Line("phone watch: T4: link re-pointed bone %d %08X -> spare %d %08X for %d frames (game rewrote it %d times); the spare driven %d frames: node %.3f m from "
             "the spare's target, %.3f m from the old bone (prop #%d; %d field(s) put back; %s)",
             g_t.bone, g_sk.Hash(g_t.bone), g_t.spare, g_sk.Hash(g_t.spare), frames, rewrites, r.frames, r.distN ? r.distSum / r.distN : -1.0,
             g_t.dOldN ? g_t.dOldSum / g_t.dOldN : -1.0, pi, back, why);
        snprintf(settings::gPhoneTestNote, sizeof(settings::gPhoneTestNote), "T4 #%d: node %.3f m from the spare's target", pi, r.distN ? r.distSum / r.distN : -1.0);
        break;
    default:
        break;
    }
    g_t = TestRun{};
}
void StartTest(int which, unsigned long long now)
{
    if (g_t.which)
        EndTest("another test pressed");
    const int pi = TestTarget();
    if (pi < 0)
    {
        Line("phone watch: T%d: no candidate (run the watch) and no hand item selected (the weapon in your hands never counts) -- nothing done", which);
        snprintf(settings::gPhoneTestNote, sizeof(settings::gPhoneTestNote), "T%d: no candidate, no item", which);
        return;
    }
    Prop& p = g_props[pi];
    FillProp(p);
    if (!PropIntact(p))
    {
        Line("phone watch: T%d: prop #%d's link no longer holds -- nothing done", which, pi);
        return;
    }
    const int bone = BoneOf(p);
    const int side = g_ctx.weaponHand == 0 ? 1 : 0; // (the off hand's forearm)
    TestRun t;
    t.which = which;
    t.prop = pi;
    t.ent = p.ent;
    t.bone = bone;
    t.side = side;
    t.start = now;
    t.ws.ent = p.ent;
    t.ws.link = p.link;
    // (the browser's show on the same field: its original is the game's value -- 2026-12-19 review)
    const WriteSet* other = &g_b.show;
    switch (which)
    {
    case 1:
        if (!g_learnt.ok)
        {
            Line("phone watch: T1: nothing learnt yet (no flag the game flipped) -- nothing done");
            snprintf(settings::gPhoneTestNote, sizeof(settings::gPhoneTestNote), "T1: nothing learnt yet");
            return;
        }
        LearntRecs(p, t.ws, other);
        snprintf(t.what, sizeof(t.what), "%s", g_learnt.what);
        break;
    case 2:
    case 4:
    {
        const int f = g_sk.fore[side], h = g_sk.hand[side];
        int drive = bone;
        if (which == 4)
        {
            t.spare = SpareBone(bone);
            if (t.spare < 0)
            {
                Line("phone watch: T4: no spare prop bone next to bone %d %s -- nothing done", bone, g_sk.Name(bone));
                return;
            }
            drive = t.spare;
            AddRec(t.ws, p.link + 0x20, 4, 0xFFFFFFFFull, g_sk.Hash(t.spare), AtLink(), other);
            AddRec(t.ws, p.link + 0x24, 2, 0xFFFFull, static_cast<uint64_t>(t.spare), AtLink(), other);
        }
        if (bone <= 0 || f <= 0 || h <= 0 || !g_owner)
        {
            Line("phone watch: T%d: no bone to drive (link bone %d, forearm %d, hand %d, owner %p) -- nothing done", which, bone, f, h, reinterpret_cast<void*>(g_owner));
            return;
        }
        if (g_sk.Desc(drive) != 0)
        {
            Line("phone watch: T%d: bone %d %s has %u child bone(s) -- only leaf bones (the prop bones) are driven; nothing done", which, drive, g_sk.Name(drive),
                 static_cast<unsigned>(g_sk.Desc(drive)));
            return;
        }
        DriveReq r;
        r.owner = g_owner;
        r.ent = p.ent;
        r.bone = drive;
        r.hash = g_sk.Hash(drive);
        r.mode = kDriveForearm;
        r.anchor = f;
        r.anchor2 = h;
        r.off[2] = 0.03f;
        t.driveId = SetDrive(r);
        snprintf(t.what, sizeof(t.what), "bone %d -> forearm %d", drive, f);
        break;
    }
    case 3:
    {
        double x = 0.0;
        uint64_t bits = 0;
        if (!ReadBytes(p.link + 0x50, &x, sizeof(x)) || !std::isfinite(x))
        {
            Line("phone watch: T3: the link's +0x50 isn't readable -- nothing done");
            return;
        }
        const double nx = x + 0.10;
        memcpy(&bits, &nx, sizeof(bits));
        AddRec(t.ws, p.link + 0x50, 8, ~0ull, bits, AtLink(), other);
        t.applyAt = now + 250; // (the node against its bone measured unwritten first: the callback reports this bone from the next frame)
        snprintf(t.what, sizeof(t.what), "+0x50 %.3f -> %.3f", x, nx);
        break;
    }
    default:
        return;
    }
    t.ws.prop = pi;
    t.ws.start = now;
    g_t = t;
    Line("phone watch: T%d started on prop #%d (hand item %d, bone %d %s, mesh id %llX): %s, 3 s", which, pi, ItemNumberOf(pi), bone, g_sk.Name(bone),
         static_cast<unsigned long long>(MeshId(p)), t.what);
    snprintf(settings::gPhoneTestNote, sizeof(settings::gPhoneTestNote), "T%d running on #%d", which, pi);
}
void TestStep(unsigned long long now, unsigned buttons)
{
    if (buttons & settings::kPhoneBtnT1)
        StartTest(1, now);
    if (buttons & settings::kPhoneBtnT2)
        StartTest(2, now);
    if (buttons & settings::kPhoneBtnT3)
        StartTest(3, now);
    if (buttons & settings::kPhoneBtnT4)
        StartTest(4, now);
    if (!g_t.which)
        return;
    Prop& p = g_props[g_t.prop];
    if (!PropIntact(p) || p.ent != g_t.ent || IsGun(p))
    {
        // (SafeRestore: what is still reachable put back, the rest forgotten unwritten; another entity on its link since the start,
        // or the weapon drawn into your hands, ends it too -- 2026-12-19 review)
        EndTest(p.ent != g_t.ent ? "its link holds another entity now" : IsGun(p) ? "it is the weapon in your hands now" : "its link or components changed");
        return;
    }
    const bool writing = now >= g_t.applyAt;
    if (!g_t.ws.Empty() && writing)
    {
        if (!g_t.ws.frames)
            g_t.ws.start = now;
        Apply(g_t.ws, now);
    }
    double node[3], b[3];
    if (NodePos(p, node) && BoneWorld(kBTestA, b))
    {
        if (g_t.which == 3 && !writing && now - g_t.start >= 50)
        {
            g_t.d0Sum += Dist(node, b);
            g_t.d0 = g_t.d0Sum / ++g_t.d0N;
        }
        else if (g_t.which == 3 && writing && now - g_t.applyAt >= 150)
        {
            g_t.dSum += Dist(node, b);
            ++g_t.dN;
        }
        else if (g_t.which == 4 && now - g_t.start >= 100)
        {
            g_t.dOldSum += Dist(node, b);
            ++g_t.dOldN;
        }
    }
    if (now - g_t.start >= kTestMs + (g_t.applyAt > g_t.start ? g_t.applyAt - g_t.start : 0))
        EndTest("3 s");
}

// ---------------------------------------------------------------- PHONE SCREEN (2026-12-23)
// User: "solve for that camera as the screen holder" (the phone from the intel INVESTIGATE). The 12-23 12:45 phone watch named it:
// prop #22 = mesh id 18196D0A60A, pooled on Prop_LeftHand (104) at rest and re-linked to Prop_RightHand (404) by the investigate;
// T1 (its render node's +0x84 bit 31 set: shown, the game rewrote it 0 times in 264 frames) and T2 (its link bone driven at point 6:
// the node 0.000 m from the target over 257 frames) both held. T3 (link +0x50) moved it 0.100 m; T4's re-point did NOT move it (the
// node stayed 0.000 m from the old bone), so only T1 + T2 are used here. Heap writes only (the WriteSet rules), no game call:
//  - FOUND by its mesh id among the inventory scan's hand items (the whole-memory scan once per owner handle; a new player /
//    level forgets everything and scans again). The watch's learnt candidate's mesh id counts too. (2026-12-23 review phone[5]:
//    the scan starts only once the phone is needed -- PhoneScanWanted: the wrist screen showing or "Phone: always shown", in game,
//    or a phone diagnostic -- and is never repeated on a timer: not found, the "Write hand item list" button or a new player /
//    level scans again. Without a diagnostic it is the gentle scan -- idle priority, 1 ms given up every 4 MB: Throttle.)
//  - SHOWN by T1's write (BuildShow method 1, render node +0x84 bit 31 on each of its meshes) while the wrist screen shows
//    (vrhud::WristShown: the panel up with a picture -- the game HUD panel stamps it too), or always with "Phone: always shown".
//  - PLACED by T2's mechanism, the drive at point 6 (game.cpp PhoneDrivePoint6, mode kDriveCtrl): its link bone -- whichever hand's
//    prop bone the game left it on -- onto the off controller x the wrist screen's offset (vrhud::WristPanelOffset, the formula the
//    overlay is placed with, OpenVR -> rig axes as PanelGrabBox) x the calibration ("Phone right / behind / up / turn / tilt / roll":
//    the phone in the screen's own frame, x right, y into the screen, z up). So its screen face is where the panel is. That bone's
//    other links (pooled, hidden items) ride along for the frame; any shown one on it is logged once.
//    (2026-12-23, PHONE RIDES THE FOREARM, settings.h kPhoneForearmTwist; user: "The only axis it should follow is what I would guess
//    is the roll"): the "controller" there is the HOLDER when one is fresh -- the off arm's IK'd forearm at the wrist with only the
//    controller's twist about its long axis (game.cpp ForearmTwistPoint6); vrhud puts the screen on the same holder.
//  - GIVEN BACK to the game (both put back / cleared, nothing written) while the game uses it: any running action that isn't
//    locomotion, crouch, reload or a weapon swap (an interaction, an item use, the investigate's unnamed classes), for 1.5 s after,
//    and whenever its link moves to another bone (the investigate re-links it); also while the phone watch is armed, a T1-T4 test
//    runs or the hand item browser holds it. (2026-12-23 review phone[2]: given back BEFORE the browser or a test builds its set on
//    it -- PhoneYieldFirst -- so they never take our written value for the game's original.)
//    (2026-12-23 later, review PHONE 1) Only an action that TAKES THE PHONE leaves it to the game (PhoneTrack: its link moved, the
//    game shows it during an action, or shows it off its rest bone); any other action (doors, looting, healing, takedowns, ladders,
//    vehicles) only withdraws our show -- with our own hide call under method 5 -- and a menu / third person / not on foot always
//    hides ours, the game holding the phone or not.
constexpr uint64_t kPhoneMeshId = 0x18196D0A60Aull;
constexpr uint32_t kPhoneKeepClasses[] = {0x4845940, 0x4A39150, 0x4A39D90, 0x4A3A670, // ACTION WATCH's noise
                                          0x4A32F18, 0x484B350, 0x484B208, 0x484B490, // jump / vault, prone
                                          0x484E0F8, 0x484E860, 0x484F2A8, 0x4A39938}; // reload, holster, draw, crouch / stand
constexpr unsigned long long kPhoneBusyHoldMs = 1500, kPhoneLogMs = 10000; // (2026-12-23 review phone[5]: the 60 s re-scans removed)
constexpr int kPhoneLogCap = 300;
// (2026-12-23 later, review PHONE 7) "the game hid it by itself" re-shows: at most this many for one phone (a new phone / player /
// level starts again), each at least kPhoneReshowGapMs apart
constexpr int kPhoneReshowCap = 8;
constexpr unsigned long long kPhoneReshowGapMs = 2000;
// (2026-12-23 later, review PHONE 5) What the phone screen wants of the game-call side this frame: kPcNone = leave it (the game holds
// the phone), kPcShown = our show in force, kPcHidden = ours (or the game's show left over after it gave the phone back) withdrawn.
enum : int
{
    kPcNone = 0,
    kPcShown = 1,
    kPcHidden = 2,
};
// The phone as found (frozen then): GameCalls re-reads each of these LIVE before every call (PcStillThePhone, review PHONE 6).
struct PcId
{
    uintptr_t ent = 0, link = 0, meshComp = 0; // the entity, its link, its first mesh component
    uint64_t meshId = 0;                       // [[meshComp+0x38]+0x10] when found
    int type = 0;                              // the link's +0x08
    int nComps = 0;
    uintptr_t comps[kMaxComps] = {};           // the entity's components when found (each must still be listed)
};
struct PhoneScreen
{
    int prop = -1;
    PcId id; // (2026-12-23 later: the identity GameCalls checks; set with prop)
    uintptr_t ent = 0, link = 0;
    uint64_t meshId = 0;
    uint32_t hash = 0;          // the link's bone hash when last seen
    WriteSet show;
    unsigned long long driveId = 0, busyUntil = 0, logAt = 0, shownSince = 0;
    int frames = 0;
    bool shown = false, notFoundLogged = false, othersLogged = false;
    uint32_t busyClass = 0;
    int method = -1, v2Gen = -1; // (2026-12-23, PHONE SHOW METHOD: the method / learnt generation the show set was built with)
    // (2026-12-23, PHONE: GAME'S OWN SHOW) gameOwns = the game took the phone itself (PhoneTrack: its link moved, or it shows it
    // during an action / off its rest bone): nothing driven, nothing called while it holds it unless a menu / third person / not on
    // foot hides ours; restHash = its link's bone when found (and where the game left it at each give-back).
    // (2026-12-23 later, review PHONE 1-7) The game calls are no longer made here: the phone screen only WANTS a state (want / why,
    // published by PcPublish at the end of each Step) and phonewatch::GameCalls -- stereo.cpp's frame callback, after FrameUpdate, no
    // lock of ours held -- makes them and owns what is in force (g_pcs).
    bool gameOwns = false;
    uint32_t restHash = 0;
    int want = kPcHidden;      // what the game-call side should make of the phone this frame
    const char* wantWhy = "";  // (a string literal)
    unsigned long long reshowAt = 0, actionUntil = 0, actionAt = 0; // re-show no sooner than; an action's hold; the last non-noise action
    int reshows = 0;           // "the game hid it by itself" re-shows for this phone (kPhoneReshowCap)
    bool reshowCapLogged = false;
};
PhoneScreen g_ps;
int g_psLogs = 0;
// (2026-12-23, PHONE: GAME'S OWN SHOW) every game call logged, at most kPhoneCallLogCap lines a session (an atomic count: the calls
// are logged from GameCalls, the rest from Step -- both the game thread, but a Present-driven Step may run on another)
constexpr int kPhoneCallLogCap = 200;
std::atomic<int> g_psCallLogs{0};
#define PS_CALL_LOG(...)                                                                                                                 \
    do                                                                                                                                   \
    {                                                                                                                                    \
        const int psN_ = g_psCallLogs.fetch_add(1, std::memory_order_relaxed);                                                         \
        if (psN_ < kPhoneCallLogCap)                                                                                                     \
            BPVR_LOG(__VA_ARGS__);                                                                                                       \
        else if (psN_ == kPhoneCallLogCap)                                                                                               \
            BPVR_LOG("phone screen: %d game calls logged -- no more call lines this session", kPhoneCallLogCap);                         \
    } while (0)
#define PS_LOG(...)                                                                                                                      \
    do                                                                                                                                   \
    {                                                                                                                                    \
        if (g_psLogs++ < kPhoneLogCap)                                                                                                   \
            BPVR_LOG(__VA_ARGS__);                                                                                                       \
    } while (0)

void PsQMul(const float a[4], const float b[4], float o[4])
{
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}
void PsQRot(const float q[4], const float v[3], float o[3])
{
    const float p[4] = {v[0], v[1], v[2], 0.0f}, c[4] = {-q[0], -q[1], -q[2], q[3]};
    float t[4], r[4];
    PsQMul(q, p, t);
    PsQMul(t, c, r);
    o[0] = r[0];
    o[1] = r[1];
    o[2] = r[2];
}
// The phone in the screen's own frame (rig: x right, y into the screen, z up; metres): the calibration rows -- turn about z, tilt
// about x, roll about y. (2026-12-30, CHEST ATAK: alone, the chest drive's offset -- game.cpp puts the chest screen's pose first.)
void PhoneCalibration(float pos[3], float rot[4])
{
    constexpr float kHalfDeg = 3.14159265f / 360.0f;
    const float qz[4] = {0.0f, 0.0f, std::sin(settings::kPhoneScreenYawDeg * kHalfDeg), std::cos(settings::kPhoneScreenYawDeg * kHalfDeg)};
    const float qx[4] = {std::sin(settings::kPhoneScreenTiltDeg * kHalfDeg), 0.0f, 0.0f, std::cos(settings::kPhoneScreenTiltDeg * kHalfDeg)};
    const float qy[4] = {0.0f, std::sin(settings::kPhoneScreenRollDeg * kHalfDeg), 0.0f, std::cos(settings::kPhoneScreenRollDeg * kHalfDeg)};
    float t[4];
    PsQMul(qz, qx, t);
    PsQMul(t, qy, rot);
    pos[0] = settings::kPhoneScreenCm[0] * 0.01f;
    pos[1] = settings::kPhoneScreenCm[1] * 0.01f;
    pos[2] = settings::kPhoneScreenCm[2] * 0.01f;
}
// The phone's pose in the off controller's own frame (rig axes, metres): the wrist screen's offset (vrhud's one formula) x the
// calibration in the screen's frame (PhoneCalibration).
void PhoneOffset(int side, float pos[3], float rot[4])
{
    float op[3], oq[4], wM = 0.0f, hM = 0.0f, pr[3], qr[4];
    vrhud::WristPanelOffset(side, op, oq, &wM, &hM);
    vrhud::OpenVrToRig(op, oq, pr, qr);
    float calP[3], cal[4];
    PhoneCalibration(calP, cal);
    float d[3];
    PsQRot(qr, calP, d);
    for (int k = 0; k < 3; ++k)
        pos[k] = pr[k] + d[k];
    PsQMul(qr, cal, rot);
    const float n = std::sqrt(rot[0] * rot[0] + rot[1] * rot[1] + rot[2] * rot[2] + rot[3] * rot[3]);
    if (n > 1e-6f)
        for (int k = 0; k < 4; ++k)
            rot[k] /= n;
}
// ---- (2026-12-23, PHONE: GAME'S OWN SHOW; user: "allow the call") the game's own SetHidden on the phone ----
// (2026-12-23 later, review PHONE 5 -- the house rule of review F1: game calls outside every lock of ours) Step runs in stereo's
// FrameUpdate under its g_stateMutex, so it only WANTS a state (PcWant); PcPublish copies the frame's wish into g_pcReq (g_pcMutex, a
// leaf: one struct copy, nothing called under it). GameCalls -- stereo.cpp HookSlot10 right after FrameUpdate returned, as
// hudsrc::GameCalls: the game thread, no lock of ours held, never the Present path -- takes the latest wish, re-validates the phone
// LIVE and makes the calls; it alone owns what is in force (g_pcs) and publishes it (atomics) for the next Step. A wish is a LEVEL,
// not an edge: "not now" (0) is tried again at the next frame callback, so a hide is never lost to a Present-driven frame (review
// PHONE 4), and Step keeps running while anything of ours is in force or the game holds the phone (Wanted).
struct PcReq
{
    PcId id;                    // the phone Step names (all 0: none -- what is in force on the old one is withdrawn)
    int want = kPcNone;
    const char* why = "";       // (a string literal)
    uintptr_t gunEnt = 0;       // the weapon in the hands this frame (never called on)
    unsigned forgetGen = 0;     // ++: forget what is in force WITHOUT a call (a new player / level, no body: the entity may be freed)
    const char* forgetWhy = ""; // (a string literal)
    unsigned takeGen = 0;       // ++: the game took the phone (our show's state read again before the next show)
    unsigned doneGen = 0;       // ++: the game gave it back (its own show left over: hidden by the next hide, kept by a show)
    unsigned reshowSeq = 0;     // ++: Step saw the game hide it by itself under our show (our show made again)
};
std::mutex g_pcMutex; // (leaf: g_pcReq copies only)
PcReq g_pcReq;        // (under g_pcMutex)
std::atomic<bool> g_pcPending{false};  // a wish not taken yet (GameCalls idle otherwise: one atomic exchange)
std::atomic<bool> g_pcOurs{false};     // (GameCalls) our show is in force and checked: the phone shown by our call
std::atomic<bool> g_pcInForce{false};  // (GameCalls) our SetHidden(phone, 0) or 11BB590(phone, 0) is in force, checked or not
std::atomic<bool> g_pcHold{false};     // (GameCalls) in force, or a left-over show still to hide: Step must keep running
std::atomic<bool> g_psOwns{false};     // (Step) the game holds the phone: Step must keep running to see it give it back
unsigned g_pcForgetGen = 0, g_pcTakeGen = 0, g_pcDoneGen = 0, g_pcReshowSeq = 0; // (Step's; never reset -- GameCalls compares them)
const char* g_pcForgetWhy = "";
// GameCalls' own (the game thread's frame callback only)
struct PcState
{
    PcId id;               // the phone what is in force is on
    bool ours = false;     // our SetHidden(phone, 0) is in force (or the phone was already shown when we wanted it shown)
    bool bit16 = false;    // our 11BB590(phone, 0) cleared +0xB0 bit 16 (put back by 11BB590(phone, 1) at our hide)
    bool stale = false;    // the game had the phone (or hid it by itself) since: its bits read again before the next show
    bool leftover = false; // the game gave it back: a shown phone is hidden by the next hide even with nothing of ours in force
    unsigned forgetGen = 0, takeGen = 0, doneGen = 0, reshowSeq = 0;
};
PcState g_pcs;

// The phone is still the phone, every field read LIVE (review PHONE 6: no cached value compared with another): the link still names
// the entity and the entity the link, the link's type, the entity class GRB.exe+46A1368, each component it had when found still
// listed, its first mesh component still a mesh (vtable GRB.exe+45E2BD0) with the same mesh id [[c+0x38]+0x10], not the weapon in
// the hands. Before EVERY game call -- never a call on a stale pointer (PwCallHidden checks the entity's vtable once more).
bool PcStillThePhone(const PcId& id, uintptr_t gunEnt)
{
    if (!id.ent || !id.link || !id.meshComp || (gunEnt && id.ent == gunEnt))
        return false;
    uintptr_t node = 0, back = 0, rec = 0;
    int type = 0;
    uint64_t mesh = 0;
    if (!Read(id.link, &node) || node != id.ent || !Read(id.ent + 0x10, &back) || back != id.link || !Read(id.link + 0x08, &type) || type != id.type)
        return false;
    if (GameVt(id.ent) != HostAddr(kEntityVt))
        return false;
    for (int k = 0; k < id.nComps; ++k)
        if (!EntityHolds(id.ent, id.comps[k]))
            return false;
    return GameVt(id.meshComp) == HostAddr(kMeshVt) && Read(id.meshComp + 0x38, &rec) && rec && Read(rec + 0x10, &mesh) && mesh == id.meshId;
}
bool PcSame(const PcId& a, const PcId& b) { return a.ent == b.ent && a.link == b.link; }
// One game call (game.cpp PwCallHidden; which 0 = SetHidden GRB.exe+11BB510, 1 = GRB.exe+11BB590), logged with +0xB0 before / after.
// 1 called, 0 not now (tried again at the next frame callback), -1 refused (logged once). GameCalls only.
int PhoneGameCall(uintptr_t ent, int which, bool hidden, const char* what, const char* why)
{
    uint64_t before = 0, after = 0;
    Read(ent + 0xB0, &before);
    const char* err = nullptr;
    const int r = game::PwCallHidden(which, ent, hidden, &err);
    if (r > 0)
    {
        Read(ent + 0xB0, &after);
        PS_CALL_LOG("phone screen: %s(phone %p, %d) -- game's own %s (%s); entity +0xB0 %llX -> %llX (bit 7 hidden %s, bit 16 parent-hidden %s)",
                    which ? "11BB590" : "SetHidden", reinterpret_cast<void*>(ent), hidden ? 1 : 0, what, why, static_cast<unsigned long long>(before),
                    static_cast<unsigned long long>(after), (after & 0x80u) ? "set" : "clear", (after & 0x10000u) ? "set" : "clear");
        return 1;
    }
    static bool refusedLogged = false, notNowLogged = false;
    if (r < 0 && !refusedLogged)
    {
        refusedLogged = true;
        PS_CALL_LOG("phone screen: %s(phone %p, %d) NOT called -- %s", which ? "11BB590" : "SetHidden", reinterpret_cast<void*>(ent), hidden ? 1 : 0, err);
    }
    else if (r == 0 && !notNowLogged)
    {
        notNowLogged = true;
        PS_CALL_LOG("phone screen: %s(phone, %d) postponed -- %s (tried again at the next frame callback; logged once)", which ? "11BB590" : "SetHidden",
                    hidden ? 1 : 0, err);
    }
    return r;
}
// SHOW, as the hold-prop event callback GRB.exe+22E48E0 does: 11BB590(phone, 0) while +0xB0 bit 16 is set, then SetHidden(phone, 0)
// while bit 7 is set -- each only when its bit needs it (state changes only). In force and not stale: nothing read, nothing called.
// 1 in force, 0 not now, -1 not the phone / refused (nothing marked; Step's next wish decides again). GameCalls only.
int PcShow(const char* why, uintptr_t gunEnt)
{
    if (g_pcs.ours && !g_pcs.stale)
        return 1;
    uint64_t b0 = 0;
    if (!PcStillThePhone(g_pcs.id, gunEnt) || !Read(g_pcs.id.ent + 0xB0, &b0))
        return -1;
    if (b0 & 0x10000u)
    {
        const int r = PhoneGameCall(g_pcs.id.ent, 1, false, "show (bit 16, hidden through the parent, cleared)", why);
        if (r <= 0)
            return r;
        g_pcs.bit16 = true;
    }
    if (b0 & 0x80u)
    {
        const int r = PhoneGameCall(g_pcs.id.ent, 0, false, "show", why);
        if (r <= 0)
            return r;
    }
    else if (!g_pcs.ours && !(b0 & 0x10000u))
        PS_CALL_LOG("phone screen: the phone is already shown (+0xB0 %llX: the game's show left over) -- kept as our show, nothing called (%s)",
                    static_cast<unsigned long long>(b0), why);
    g_pcs.ours = true;
    g_pcs.stale = g_pcs.leftover = false;
    return 1;
}
// HIDE, the game's own end order: 11BB590(phone, 1) where we cleared bit 16 and it is still clear, then SetHidden(phone, 1) where our
// show -- or the game's show left over after it gave the phone back -- is in force and the phone shows (review PHONE 3). The phone no
// longer the phone: nothing called, everything forgotten; a refused call forgets it too. 1 done (or nothing to do), 0 not now (kept,
// tried again), -1 forgotten. GameCalls only.
int PcHide(const char* why, uintptr_t gunEnt)
{
    if (!g_pcs.ours && !g_pcs.bit16 && !g_pcs.leftover)
        return 1;
    uint64_t b0 = 0;
    if (!PcStillThePhone(g_pcs.id, gunEnt) || !Read(g_pcs.id.ent + 0xB0, &b0))
    {
        if (g_pcs.ours || g_pcs.bit16)
            PS_CALL_LOG("phone screen: not hidden by a game call (%s) -- the link no longer holds the same phone entity: our show forgotten, nothing called", why);
        g_pcs.ours = g_pcs.bit16 = g_pcs.stale = g_pcs.leftover = false;
        return -1;
    }
    if (g_pcs.bit16 && !(b0 & 0x10000u))
    {
        const int r = PhoneGameCall(g_pcs.id.ent, 1, true, "hide (bit 16 put back)", why);
        if (r == 0)
            return 0;
    }
    g_pcs.bit16 = false;
    if ((g_pcs.ours && !(b0 & 0x80u)) || (!g_pcs.ours && g_pcs.leftover && !(b0 & 0x10080u)))
    {
        const int r = PhoneGameCall(g_pcs.id.ent, 0, true, g_pcs.ours ? "hide" : "hide (the game's show left over after it gave the phone back)", why);
        if (r == 0)
            return 0;
    }
    g_pcs.ours = g_pcs.stale = g_pcs.leftover = false;
    return 1;
}
// (Step) the frame's wish for the game-call side; the last one made in a Step is the one published
void PcWant(int want, const char* why)
{
    g_ps.want = want;
    g_ps.wantWhy = why ? why : "";
}
// (Step) forget what is in force WITHOUT a call (the entity may be freed: a new player / level, no body)
void PcForget(const char* why)
{
    ++g_pcForgetGen;
    g_pcForgetWhy = why;
}
// (Step, at the end of every Step) the frame's wish published for GameCalls -- a level: the latest wins.
void PcPublish()
{
    PcReq r;
    if (g_ps.prop >= 0)
        r.id = g_ps.id;
    r.want = g_ps.prop >= 0 ? g_ps.want : kPcHidden;
    r.why = g_ps.prop >= 0 ? g_ps.wantWhy : "the phone screen has no phone";
    r.gunEnt = g_ctx.gunEnt;
    r.forgetGen = g_pcForgetGen;
    r.forgetWhy = g_pcForgetWhy;
    r.takeGen = g_pcTakeGen;
    r.doneGen = g_pcDoneGen;
    r.reshowSeq = g_pcReshowSeq;
    {
        std::lock_guard<std::mutex> lock(g_pcMutex);
        g_pcReq = r;
    }
    g_psOwns.store(g_ps.gameOwns, std::memory_order_relaxed);
    g_pcPending.store(true, std::memory_order_release);
}

// Nothing of ours left on the phone: the drive cleared, the shown bit put back where ours is still there (the game's own value
// kept where it rewrote it).
// (2026-12-23, PHONE: GAME'S OWN SHOW) and the game-call side's wish for the frame (PcWant; GameCalls acts on it after FrameUpdate):
// kPcHidden = our SetHidden show withdrawn by the game's own hide (and a show the game left over after giving the phone back);
// kPcNone = the game holds the phone (PhoneTrack): nothing called -- it shows / hides it itself; once it gives it back the step
// decides again (shown again by our call, or hidden by it) BEFORE anything is forgotten (review PHONE 3).
void PhoneHide(const char* why, int want = kPcHidden)
{
    if (g_ps.driveId)
    {
        ClearDrive(g_ps.driveId);
        g_ps.driveId = 0;
    }
    PcWant(want, why);
    const int frames = g_ps.show.frames, rewrites = g_ps.show.rewrites;
    const int back = g_ps.show.Empty() ? 0 : Restore(g_ps.show, &g_b.show);
    g_ps.method = -1; // (2026-12-23: the show set is built again -- by the method then chosen -- at the next show)
    if (g_ps.shown)
        PS_LOG("phone screen: %s (%s) after %.1f s: shown %d frames, the game rewrote our show fields %d times, %d field(s) put back",
               want == kPcNone ? "given back" : "hidden", why, (Now() - g_ps.shownSince) / 1000.0, frames, rewrites, back);
    g_ps.shown = false;
    settings::gPhoneScreenUp = false;
}
// In game for the phone: no menu page, first person, on foot (no vehicle / seat / scene / conversation / cutscene). Out of it, OUR
// show is always hidden by our call -- the game holding the phone or not (review PHONE 1).
bool PhoneInGame() { return g_ctx.menuPage == 0 && settings::FirstPersonFeatures() && g_ctx.onFoot; }
// A hide that leaves the phone to the game while it holds it (in game): nothing called until it gives it back -- Step keeps running
// meanwhile (Wanted: g_psOwns), so the hide still happens then even when the phone screen was turned off (review PHONE 4).
void PhoneHideUnlessGame(const char* why) { PhoneHide(why, g_ps.gameOwns && PhoneInGame() ? kPcNone : kPcHidden); }
// The first running action outside kPhoneKeepClasses (an interaction, an item use, a takedown, a ladder, a vehicle ...), 0 none.
uint32_t BusyClass()
{
    for (int i = 0; i < g_ctx.actionN; ++i)
    {
        bool keep = false;
        for (uint32_t k : kPhoneKeepClasses)
            keep = keep || g_ctx.actions[i].cls == k;
        if (!keep)
            return g_ctx.actions[i].cls ? g_ctx.actions[i].cls : 1u;
    }
    return 0;
}
// Any running action that isn't ACTION WATCH's noise (keep-list ones too: reload, crouch, jump ...).
bool AnyAction()
{
    for (int i = 0; i < g_ctx.actionN; ++i)
        if (!IsNoise(g_ctx.actions[i].cls))
            return true;
    return false;
}
// THE GAME TAKES THE PHONE (2026-12-23 later, review PHONE 1). Only when the phone ITSELF is taken -- not for any action:
//  - its link moved to another bone (the investigate's hold-prop event callback GRB.exe+22E48E0 re-links it, GRB.exe+27E7000, and
//    shows it in the same callback);
//  - the game shows it (+0xB0 bits 7 and 16 clear) during an action, with nothing of ours in force -- the same re-link onto the bone
//    it is already on (a second investigate) moves nothing;
//  - while taken: it is shown off its rest bone, or a non-keep action still runs.
// The hold-prop sub-action (vtable GRB.exe+484DA78) is not in ACTION WATCH's top-level list, and the two unnamed X-press classes the
// logs have (484DB80, 4A39718) also run for looting / interact -- neither is used. Held kPhoneBusyHoldMs after the last sign; given
// back then: restHash = the bone it was left on (the hide path doesn't re-attach it), doneGen++ (GameCalls: its show may be left
// over). Runs every Step the phone screen has a phone -- before its early returns, and from Teardown -- so a hold always ends.
// Also: the actions' holds (actionUntil: our show withdrawn; actionAt: PhoneReshowCheck's "an action ran").
void PhoneTrack(unsigned long long now)
{
    const uint32_t busyCls = BusyClass();
    if (busyCls)
    {
        if (busyCls != g_ps.busyClass && g_ps.prop >= 0)
            PS_LOG("phone screen: action GRB.exe+%X running -- our show withdrawn (the phone left alone unless the game takes it)", busyCls);
        g_ps.actionUntil = now + kPhoneBusyHoldMs;
    }
    g_ps.busyClass = busyCls;
    if (AnyAction())
        g_ps.actionAt = now;
    if (g_ps.prop < 0 || g_ps.prop >= static_cast<int>(g_props.size()) || g_props[g_ps.prop].link != g_ps.link || !g_ps.ent)
    {
        g_ps.gameOwns = false;
        return;
    }
    uint32_t hashNow = 0;
    if (!Read(g_ps.link + 0x20, &hashNow))
        return;
    uint64_t b0 = 0;
    const bool visible = Read(g_ps.ent + 0xB0, &b0) && !(b0 & 0x10080u);
    const char* how = nullptr;
    if (hashNow != g_ps.hash)
    {
        PS_LOG("phone screen: its link moved from %08X to %08X (%s) -- the game took it: left to the game for %.1f s after", g_ps.hash, hashNow,
               g_sk.Name(g_sk.ByHash(hashNow)), kPhoneBusyHoldMs / 1000.0);
        g_ps.hash = hashNow;
        g_ps.othersLogged = false;
        how = "its link moved";
    }
    else if (!g_ps.gameOwns && busyCls && visible && !g_pcInForce.load(std::memory_order_relaxed))
        how = "the game shows it during an action";
    else if (g_ps.gameOwns && ((visible && hashNow != g_ps.restHash) || busyCls))
        how = "still held";
    if (how)
    {
        g_ps.busyUntil = now + kPhoneBusyHoldMs;
        if (!g_ps.gameOwns)
        {
            g_ps.gameOwns = true;
            ++g_pcTakeGen;
            PS_CALL_LOG("phone screen: the game took the phone (%s; +0xB0 %llX) -- nothing driven or called while it holds it, unless a menu / third "
                        "person / not on foot hides ours",
                        how, static_cast<unsigned long long>(b0));
        }
    }
    else if (g_ps.gameOwns && now >= g_ps.busyUntil)
    {
        g_ps.gameOwns = false;
        ++g_pcDoneGen;
        PS_CALL_LOG("phone screen: the game gave the phone back -- its link on %08X (%s its rest bone %08X, now its rest bone), +0xB0 %llX: shown again "
                    "or hidden by our call as the step decides",
                    hashNow, hashNow == g_ps.restHash ? "back on" : "NOT on", g_ps.restHash, static_cast<unsigned long long>(b0));
        g_ps.restHash = hashNow;
    }
}
// (2026-12-23 later, review PHONE 7) The game hid the phone by itself with our show in force (+0xB0 bit 7 or 16 set again, no action
// taking it): shown again only where nothing else explains it -- no action (but noise) for kPhoneBusyHoldMs, on foot, no remote /
// drone camera -- at most every kPhoneReshowGapMs and kPhoneReshowCap times for this phone; each cause logged once a session.
void PhoneReshowCheck(unsigned long long now)
{
    if (!g_pcOurs.load(std::memory_order_relaxed) || now < g_ps.reshowAt)
        return;
    uint64_t b0 = 0;
    if (!Read(g_ps.ent + 0xB0, &b0) || !(b0 & 0x10080u))
        return;
    static unsigned logged = 0; // bit 1 / 2 / 3: re-shown for bit 7 / bit 16 / both; bit 4 / 5 / 6: not re-shown (remote / not on foot / action)
    const unsigned cause = ((b0 & 0x80u) ? 1u : 0u) | ((b0 & 0x10000u) ? 2u : 0u);
    const int blocked = g_ctx.remoteCam ? 4 : !g_ctx.onFoot ? 5 : (g_ps.actionAt && now - g_ps.actionAt < kPhoneBusyHoldMs) ? 6 : 0;
    g_ps.reshowAt = now + kPhoneReshowGapMs;
    if (blocked)
    {
        if (!(logged & (1u << blocked)))
        {
            logged |= 1u << blocked;
            PS_CALL_LOG("phone screen: the game hid the phone by itself (+0xB0 %llX) -- NOT shown again: %s (checked again later; logged once)",
                        static_cast<unsigned long long>(b0), blocked == 4 ? "a remote / drone camera" : blocked == 5 ? "not on foot" : "an action ran");
        }
        return;
    }
    if (g_ps.reshows >= kPhoneReshowCap)
    {
        if (!g_ps.reshowCapLogged)
        {
            g_ps.reshowCapLogged = true;
            PS_CALL_LOG("phone screen: the game hid the phone by itself %d times -- left hidden by the game for this phone (+0xB0 %llX)", kPhoneReshowCap,
                        static_cast<unsigned long long>(b0));
        }
        return;
    }
    ++g_ps.reshows;
    ++g_pcReshowSeq;
    if (!(logged & (1u << cause)))
    {
        logged |= 1u << cause;
        PS_CALL_LOG("phone screen: the game hid the phone by itself (+0xB0 %llX: bit %s) -- shown again by our call (%d of %d for this phone; this cause "
                    "logged once)",
                    static_cast<unsigned long long>(b0), cause == 1 ? "7" : cause == 2 ? "16" : "7 and 16", g_ps.reshows, kPhoneReshowCap);
    }
}
// ---------------------------------------------------------------- PHONE WATCH V2 (2026-12-23)
// User: "Where are we on finding the phone mesh? I tried walking through every prop but none appeared". The first build's show
// (render node +0x84 bit 31) was already set on the phone this session (phone watch T1: "mask 80000000 -> 80000000") and the
// browser showed nothing either. STATIC (this build; analysis\pv_show.txt, pv_entb0*.txt, pv_entbit7.txt, pv_entvt148.txt,
// pv_pair210.txt; Ghidra base 0x7FF6174C0000):
//  - the entity's own HIDDEN bit is +0xB0 bit 7: SetHidden GRB.exe+11BB510 (183 callers) writes it and calls entity vt+0x148 =
//    GRB.exe+11CC110, which (a) takes hidden = +0xB0 & 0x10080 (bit 16 = hidden through the parent) into the children's bit 16,
//    (b) publishes the flags (GRB.exe+117DD10: this frame's render-update record of the entity, +0xE8 bit 0x80 = hidden when
//    +0xB0 & 0x8000010080, bit 0x10 = flags present) and (c) calls each component's vt+0x210(hidden): the mesh component's is an
//    empty stub, the 468AF20 component's (GRB.exe+1077690) forwards to its handle target's vt+0x108(hidden). The 12-23 12:45 watch's
//    "vt+0x210 arg 0 at +1.8 s, 1 at +9.9 s" is exactly this: the game un-hid the phone at +1.8 s and hid it again at +9.9 s.
//  - bpvr_hand_items.txt (15:56): every pooled hand prop has +0xB0 bit 7 SET (4EDA20FC / 6EDAA0FC / 6EDAA1FC), the visible weapons
//    (in the hands, holstered on bone 46, on the back 512) have it CLEAR (6EDA207C). Their mesh flags are all 00A1.
//  - mesh +0x58: bit 0x02 = the mesh's own hidden bit (GRB.exe+61DAE0 sets it to !show, then the render node's vt+0x128), 0x04 =
//    the ADS hide; both clear on the phone -- its mesh isn't what hides it.
//  - so a data write of bit 7 alone reaches the render side only when the game publishes the entity again (117DD10); the render
//    side's copy (likely the entity's render proxy [e+0x128], per entity: its +0x130 count, +0x1A8 the nodes) is what this watch
//    reads to find the field the game flips.
// THE WATCH (Diagnostics "Phone watch v2: diff the phone during intel"): pressed, the phone (the PHONE SCREEN's prop, else the
// mesh id / the old watch's candidate) is read EVERY FRAME: entity 0x400, link 0x100, render proxy [e+0x128] 0x400, each component
// 0x300, each mesh's render node 0x300, handle record 0x18 and resource object 0x100 (shared: logged, never learnt), and one level of
// heap sub-objects (0x100) of the entity, the proxy and the components (re-listed each second; one another prop shares is logged,
// never learnt). Every INT dword change is logged with its time (24 a dword); float-like changes (positions, matrices: both values
// float-like and more than 4 bits apart) are counted apart. The phone's link bone (taken off its rest bone = the game uses it),
// the running action classes and the X presses are logged on the same clock. It ends 3 s after the link is back on its rest bone,
// at the button again, or after 3 min (2026-12-23 later: also 3 s after the investigate action ends, 20 s after the take, a new
// player / level, the game's exit -- and the file is written as it goes, see V2State): bpvr_phone_watch2.txt (the arm's hex
// dumps, every change, the summary) and in bpvr.log
// "phone watch v2: field X a -> b when shown (+t s), back at +t s"; the A -> B -> A int fields of the phone's own objects become
// the LEARNT fields ("Phone: show method" = "Learnt from watch v2", the browser's method 6). The PHONE SCREEN yields while armed.
// (2026-12-23 review phone[0] / [3] / [4]) Read at their REAL sizes where FUNCTION_MAP has them (entity 0x1A0, mesh 0x60, node
// 0xD0, 468AF20 0x28, a handle record 0x18 -- shared like 'r'); learnt and walked for sub-objects only within V2RealSize. Learnt only
// when the watch saw the game take the phone, with the take and the give-back, never a count / refcount / state (V2Finish), the
// entity's +0xB0 ranked first; no take seen: nothing learnt, the earlier set kept.
constexpr unsigned long long kV2MaxMs = 180000, kV2AfterBackMs = 3000, kV2SubMs = 1000, kV2PendingMs = 30000;
constexpr int kV2MaxObjs = 96, kV2SubPerParent = 16, kV2PerDword = 24, kV2FileLines = 12000, kV2LogLines = 80, kV2Learn = 8;
struct V2Dw
{
    uint16_t n = 0, nFloat = 0;   // int changes / float-like changes
    uint32_t t1 = 0, v1 = 0;      // the first int change: its time (ms since the arm) and new value
    uint32_t tBack = 0;           // the first return to the arm's value after it (0: never)
    bool back = false;
};
struct V2Obj
{
    uintptr_t at = 0;
    uint32_t size = 0, own = 0;   // read / its own bytes (up to the next known object's start)
    char kind = 0, parent = 0;
    int comp = -1;
    uintptr_t compVt = 0;
    uint32_t ptrOff = 0;
    bool handle = false, shared = false, lost = false;
    bool ptrChanged = false;      // a pointer in it changed while armed (its small ints may be counts of what they point at)
    char label[72] = "";
    std::vector<uint32_t> base, last;
    std::vector<V2Dw> dw;
    int subs = 0;                 // sub-objects added under it
};
// (2026-12-23, PHONE WATCH V2 ENDS + WRITES AS IT GOES; the 17:47 run armed, saw the game take the phone, and never wrote anything:
// it ended only 3 s after the phone was back on its rest bone, which didn't happen before the game was quit) bpvr_phone_watch2.txt
// gets the text as it is made (each ~0.25 s), and the summary + LEARNT lines also end it at: the button again; the investigate
// action(s) running when the game took the phone ended 3 s ago (the action watch); 20 s after the take; a new player entity (a
// level change / loading: ResetForPlayer); the game's exit (OnProcessExit, DllMain's process detach).
constexpr unsigned long long kV2AfterTakeMs = 20000, kV2AfterActionMs = 3000, kV2TakeActsMs = 1500, kV2FlushMs = 250;
struct V2State
{
    bool on = false, pending = false;
    unsigned long long armAt = 0, pendingAt = 0, nextSub = 0, takeAt = 0, backAt = 0;
    std::vector<std::pair<uintptr_t, uint32_t>> takeActs; // (2026-12-23) the non-noise actions running at the take (+ 1.5 s)
    unsigned long long actsEndAt = 0, nextFlush = 0;
    int prop = -1;
    uintptr_t ent = 0, link = 0;
    uint32_t restHash = 0, hashNow = 0;
    std::vector<V2Obj> objs;
    std::vector<std::pair<uintptr_t, uint32_t>> actions; // running now
    int fileLines = 0, intChanges = 0, floatChanges = 0, logLines = 0;
    unsigned short padWas = 0;
    std::string text;
};
V2State g_v2;
std::atomic<bool> g_v2On{false};

// THE FILE, AS IT GOES (2026-12-23): g_v2.text (the game thread's) is queued here by V2Flush; one writer at a time (g_fileMutex)
// appends whatever is queued, so the pieces land in order. The session's first arm starts the file new (the last one to _prev).
std::mutex g_v2OutMutex;
std::string g_v2Out;
bool g_v2OutNew = false;     // (g_v2OutMutex) the next write starts the file new
bool g_v2FileStarted = false; // (the game thread) this session's file started
bool g_v2Exiting = false;     // (the game exits: DllMain's process detach -- every other thread is gone; no thread made, no lock waited
                              // on, nothing to bpvr.log)
void V2DrainOut(bool exiting)
{
    std::string t;
    bool fresh = false;
    {
        std::unique_lock<std::mutex> lock(g_v2OutMutex, std::defer_lock);
        if (!exiting)
            lock.lock();
        else if (!lock.try_lock())
            return; // (at the exit a writer was cut off holding it: the queued text is lost, the file keeps what it had)
        t.swap(g_v2Out);
        fresh = g_v2OutNew;
        g_v2OutNew = false;
    }
    if (t.empty() && !fresh)
        return;
    const std::string path = ModuleFolder() + "bpvr_phone_watch2.txt";
    if (fresh)
    {
        std::string prev = path;
        prev.insert(prev.size() - 4, "_prev");
        MoveFileExA(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), fresh ? "wb" : "ab") || !f)
        return;
    fwrite(t.data(), 1, t.size(), f);
    fclose(f);
}
// The text so far to the file (a writer thread; at the exit, here and now).
void V2Flush()
{
    bool any = !g_v2.text.empty();
    {
        std::unique_lock<std::mutex> lock(g_v2OutMutex, std::defer_lock);
        if (!g_v2Exiting)
            lock.lock();
        else if (!lock.try_lock())
            return; // (see V2DrainOut)
        g_v2Out += g_v2.text;
        any = any || g_v2OutNew;
    }
    g_v2.text.clear();
    if (!any)
        return;
    if (g_v2Exiting)
    {
        V2DrainOut(true);
        return;
    }
    std::thread([]() {
        std::lock_guard<std::mutex> lock(g_fileMutex);
        V2DrainOut(false);
    }).detach();
}

void V2Text(const char* fmt, ...)
{
    if (g_v2.fileLines >= kV2FileLines)
        return;
    if (++g_v2.fileLines == kV2FileLines)
    {
        g_v2.text += "(the file's line budget is out -- the rest counted only)\n";
        return;
    }
    char buf[1200];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    g_v2.text += buf;
    g_v2.text += '\n';
}
// bpvr.log (its own cap) and the file.
void V2Log(const char* fmt, ...)
{
    char buf[1200];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (g_v2.logLines++ < kV2LogLines * 4 && !g_v2Exiting) // (2026-12-23: not at the game's exit -- the file only)
        BPVR_LOG("%s", buf);
    g_v2.text += buf;
    g_v2.text += '\n';
}
double V2Sec(unsigned long long t) { return g_v2.armAt && t >= g_v2.armAt ? (t - g_v2.armAt) / 1000.0 : 0.0; }

// Every address we know an object starts at (the props' and v2's): an object's own bytes end at the next one.
uint32_t V2OwnSize(uintptr_t at, uint32_t size)
{
    uint32_t own = size;
    auto cut = [&](uintptr_t a) {
        if (a > at && a < at + own)
            own = static_cast<uint32_t>(a - at);
    };
    for (const Prop& q : g_props)
    {
        cut(q.ent);
        cut(q.link);
        for (int k = 0; k < q.nComps; ++k)
        {
            cut(q.c[k].at);
            cut(q.c[k].node);
            cut(q.c[k].rec);
            cut(q.c[k].res);
        }
    }
    for (const V2Obj& o : g_v2.objs)
        cut(o.at);
    return own;
}
// A pointer another prop holds at the same place (the parent's kind / class and offset): a shared object.
bool V2SharedPtr(char parent, uintptr_t parentVt, uint32_t off, uintptr_t val)
{
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
    {
        if (i == g_v2.prop || g_props[i].gone)
            continue;
        const Prop& q = g_props[i];
        uintptr_t v = 0;
        if (parent == 'e' && q.ent && Read(q.ent + off, &v) && v == val)
            return true;
        if (parent != 'e')
            for (int k = 0; k < q.nComps; ++k)
                if (q.c[k].vt == parentVt && Read(q.c[k].at + off, &v) && v == val)
                    return true;
    }
    return false;
}
int V2Add(uintptr_t at, uint32_t size, char kind, char parent, int comp, uintptr_t compVt, uint32_t ptrOff, bool handle, bool shared, const char* label)
{
    if (!at || static_cast<int>(g_v2.objs.size()) >= kV2MaxObjs)
        return -1;
    for (const V2Obj& o : g_v2.objs)
        if (o.at == at)
            return -1;
    V2Obj o;
    o.at = at;
    o.size = size;
    o.kind = kind;
    o.parent = parent;
    o.comp = comp;
    o.compVt = compVt;
    o.ptrOff = ptrOff;
    o.handle = handle;
    o.shared = shared;
    snprintf(o.label, sizeof(o.label), "%s", label);
    // (an object near the end of its memory region: read less rather than not at all)
    for (uint32_t s : {size, std::min<uint32_t>(size, 0x100u), std::min<uint32_t>(size, 0x40u)})
    {
        o.base.assign(s / 4, 0);
        if (ReadBytes(at, o.base.data(), s))
        {
            o.size = s;
            break;
        }
        o.size = 0;
    }
    if (!o.size)
        return -1;
    // (2026-12-23 review phone[0]) its own bytes end at the next known object AND at its real size (V2RealSize) -- the mesh's 0x60
    // was the only size used before, so the entity / node / 468AF20 / sub-objects were learnable to 0x400 / 0x300 / 0x100
    o.own = std::min(V2OwnSize(at, o.size), V2RealSize(kind, compVt, parent, ptrOff));
    o.last = o.base;
    o.dw.assign(o.size / 4, V2Dw{});
    g_v2.objs.push_back(std::move(o));
    const V2Obj& b = g_v2.objs.back();
    V2Text("object %s at %p: %u bytes read, %u its own%s", b.label, reinterpret_cast<void*>(b.at), b.size, b.own,
           b.shared ? " (SHARED: logged, never learnt)" : "");
    for (size_t k = 0; k < b.base.size(); k += 8)
    {
        char line[200];
        int u = snprintf(line, sizeof(line), "    +0x%03zX:", k * 4);
        for (size_t j = k; j < k + 8 && j < b.base.size() && u > 0 && u < static_cast<int>(sizeof(line)) - 10; ++j)
            u += snprintf(line + u, sizeof(line) - u, " %08X", b.base[j]);
        V2Text("%s", line);
    }
    return static_cast<int>(g_v2.objs.size()) - 1;
}
// One level of heap sub-objects under the entity, the render proxy and the components (each second; new ones logged).
void V2Subs(unsigned long long now)
{
    const size_t n0 = g_v2.objs.size();
    for (size_t oi = 0; oi < n0 && static_cast<int>(g_v2.objs.size()) < kV2MaxObjs; ++oi)
    {
        // (copies: V2Add grows the vector)
        const char kind = g_v2.objs[oi].kind;
        const bool proxy = kind == 'x' && g_v2.objs[oi].parent == 'e' && g_v2.objs[oi].ptrOff == 0x128;
        if (!(kind == 'e' || kind == 'm' || kind == 'c' || proxy) || g_v2.objs[oi].subs >= kV2SubPerParent)
            continue;
        const uintptr_t at = g_v2.objs[oi].at, vt = g_v2.objs[oi].compVt;
        const uint32_t own = g_v2.objs[oi].own;
        const int comp = g_v2.objs[oi].comp;
        char plabel[72];
        snprintf(plabel, sizeof(plabel), "%s", g_v2.objs[oi].label);
        for (uint32_t off = 8; off + 8 <= own && g_v2.objs[oi].subs < kV2SubPerParent; off += 8)
        {
            if (kind == 'e' && (off == 0x10 || off == 0x90 || off == 0x128)) // (its link, its component list, the proxy: watched already)
                continue;
            if (kind == 'm' && (off == 0x10 || off == 0x38 || off == 0x40)) // (its entity, record, node: watched already)
                continue;
            uintptr_t q = 0;
            if (!Read(at + off, &q) || !HeapPtr(q) || q == g_entity || q == g_owner || q == g_v2.ent || q == g_v2.link || !PointerLike(q))
                continue;
            bool known = false;
            for (const V2Obj& o : g_v2.objs)
                known = known || o.at == q;
            for (const Prop& p : g_props)
                known = known || q == p.ent || q == p.link;
            if (known)
                continue;
            // the parent for a learnt write: the entity, or a component ('x' under the proxy is two levels: logged, never learnt)
            const char parent = kind == 'e' ? 'e' : kind == 'm' ? 'm' : kind == 'c' ? 'c' : 0;
            const bool shared = !parent || V2SharedPtr(parent, vt, off, q);
            // (2026-12-23 review phone[0]) one that looks like a HANDLE RECORD ([q+0xC] < 0: the valid bit + refcount) is read at its own
            // 0x18 bytes and is SHARED like 'r' -- logged, never learnt (its neighbours in the pool are other objects' records); its
            // target is followed below (written only while the record still holds it: HandleHolds)
            int f = 0;
            const bool rec = Read(q + 0xC, &f) && f < 0;
            char label[72];
            snprintf(label, sizeof(label), "[%s+0x%X]%s", plabel, off, rec ? " (handle record)" : "");
            if (V2Add(q, rec ? 0x18 : 0x100, 'x', parent ? parent : 'p', comp, vt, off, false, shared || rec, label) >= 0)
            {
                ++g_v2.objs[oi].subs;
                if (now != g_v2.armAt)
                    V2Text("+%.3f new sub-object %s = %p", V2Sec(now), label, reinterpret_cast<void*>(q));
            }
            // a handle record: its target too
            uintptr_t t = 0;
            if (rec && Read(q, &t) && HeapPtr(t) && PointerLike(t))
            {
                snprintf(label, sizeof(label), "[[%s+0x%X]] (handle)", plabel, off);
                if (V2Add(t, 0x100, 'x', parent ? parent : 'p', comp, vt, off, true, shared || !parent, label) >= 0)
                    ++g_v2.objs[oi].subs;
            }
        }
    }
}
// The phone among the props: the PHONE SCREEN's, else by its mesh id (or the old watch's learnt candidate's).
int V2FindPhone()
{
    if (g_ps.prop >= 0 && g_ps.prop < static_cast<int>(g_props.size()) && !g_props[g_ps.prop].gone)
        return g_ps.prop;
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
    {
        const Prop& p = g_props[i];
        if (!IsItem(p) || p.gone || !LinkValid(p))
            continue;
        const uint64_t id = MeshId(p);
        if (id && (id == kPhoneMeshId || (g_learnt.ok && id == g_learnt.meshId)))
            return i;
    }
    return -1;
}
// One line per object: what the static read compares (the entity's flags, the proxy, each mesh's flags / node).
void V2Compare(const char* tag, const Prop& p)
{
    uint32_t b0 = 0, b4 = 0;
    uintptr_t e128 = 0;
    Read(p.ent + 0xB0, &b0);
    Read(p.ent + 0xB4, &b4);
    Read(p.ent + 0x128, &e128);
    std::string meshes;
    for (int k = 0; k < p.nComps; ++k)
        if (p.c[k].vt == HostAddr(kMeshVt))
        {
            uint16_t fl = 0;
            uint32_t n74 = 0, n84 = 0;
            Read(p.c[k].at + 0x58, &fl);
            if (p.c[k].node)
            {
                Read(p.c[k].node + 0x74, &n74);
                Read(p.c[k].node + 0x84, &n84);
            }
            char t[96];
            snprintf(t, sizeof(t), " | mesh %llX flags %04X node +0x74 %08X +0x84 %08X", static_cast<unsigned long long>(p.c[k].id), fl, n74, n84);
            meshes += t;
        }
    V2Log("phone watch v2: %s: bone %d %s, entity %p +0xB0 %08X (hidden bit 7 %s, bit 16 %s) +0xB4 %08X, render proxy [e+0x128] %p%s", tag, p.bone,
          BoneLabel(p), reinterpret_cast<void*>(p.ent), b0, (b0 & 0x80u) ? "SET" : "clear", (b0 & 0x10000u) ? "SET" : "clear", b4,
          reinterpret_cast<void*>(e128), meshes.c_str());
}
void V2Arm(int pi, unsigned long long now)
{
    g_v2 = V2State{};
    g_v2.on = true;
    g_v2.armAt = now;
    g_v2.prop = pi;
    const Prop& p = g_props[pi];
    g_v2.ent = p.ent;
    g_v2.link = p.link;
    Read(p.link + 0x20, &g_v2.restHash);
    g_v2.hashNow = g_v2.restHash;
    g_v2.padWas = g_ctx.pad;
    PhoneHideUnlessGame("phone watch v2 armed"); // (nothing of ours on it while armed; 2026-12-23 later: left to the game while it holds it)
    if (!g_v2FileStarted) // (2026-12-23: the session's first arm starts bpvr_phone_watch2.txt new; later arms append)
    {
        g_v2FileStarted = true;
        std::lock_guard<std::mutex> lock(g_v2OutMutex);
        g_v2OutNew = true;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    V2Text("Breakpoint VR phone watch v2, %04d-%02d-%02d %02d:%02d:%02d: prop #%d (hand item %d), times in s since the arm", st.wYear, st.wMonth, st.wDay,
           st.wHour, st.wMinute, st.wSecond, pi, ItemNumberOf(pi));
    V2Log("phone watch v2: armed on prop #%d (mesh id %llX), link %p on bone %d %s (hash %08X) -- do an intel INVESTIGATE now; it ends 3 s after the phone is "
          "back on that bone (or press the button again)",
          pi, static_cast<unsigned long long>(MeshId(p)), reinterpret_cast<void*>(p.link), p.bone, BoneLabel(p), g_v2.restHash);
    if (g_b.prop == pi && !g_b.show.Empty())
        V2Log("phone watch v2: NOTE -- the hand item browser writes on the phone (Hand item %d): set Hand item to 0 for a clean diff", g_b.num);
    // THE STATIC COMPARISON: the phone against the visible weapons (the gun in the hands, the holstered ones: not on a prop bone)
    V2Compare("the phone", p);
    int refs = 0;
    for (int i = 0; i < static_cast<int>(g_props.size()) && refs < 3; ++i)
    {
        const Prop& q = g_props[i];
        if (i == pi || q.gone || q.type != 2 || !q.onOwner || g_sk.PropBone(BoneOf(q)) || FirstMesh(q) < 0)
            continue;
        char tag[48];
        snprintf(tag, sizeof(tag), "visible reference #%d%s", i, IsGun(q) ? " (the gun in your hands)" : "");
        V2Compare(tag, q);
        ++refs;
    }
    // THE OBJECTS (2026-12-23 review phone[0]: the entity, the meshes, their nodes and the 468AF20 components read at their real
    // sizes; the link, the render proxy and other components at the old sizes -- learnt only within V2RealSize)
    V2Add(p.ent, 0x1A0, 'e', 0, -1, 0, 0, false, false, "entity");
    V2Add(p.link, 0x100, 'l', 0, -1, 0, 0, false, false, "link");
    uintptr_t proxy = 0;
    if (Read(p.ent + 0x128, &proxy) && HeapPtr(proxy))
        V2Add(proxy, 0x400, 'x', 'e', -1, 0, 0x128, false, V2SharedPtr('e', 0, 0x128, proxy), "render proxy [e+0x128]");
    for (int k = 0; k < p.nComps; ++k)
    {
        const Comp& c = p.c[k];
        char l[72];
        if (c.vt == HostAddr(kMeshVt))
        {
            snprintf(l, sizeof(l), "mesh[%d] %llX", k, static_cast<unsigned long long>(c.id));
            V2Add(c.at, 0x60, 'm', 0, k, c.vt, 0, false, false, l);
            snprintf(l, sizeof(l), "node[%d] [mesh+0x40]", k);
            V2Add(c.node, 0xD0, 'n', 0, k, c.vt, 0, false, false, l);
            snprintf(l, sizeof(l), "record[%d] [mesh+0x38]", k);
            V2Add(c.rec, 0x18, 'r', 0, k, c.vt, 0, false, true, l);
            snprintf(l, sizeof(l), "resource[%d] [record]", k);
            V2Add(c.res, 0x100, 's', 0, k, c.vt, 0, false, true, l);
        }
        else
        {
            snprintf(l, sizeof(l), "comp[%d] GRB.exe+%llX", k, Rva(c.vt));
            V2Add(c.at, c.vt == HostAddr(kPairVt) ? 0x28 : 0x300, 'c', 0, k, c.vt, 0, false, false, l);
        }
    }
    V2Subs(now);
    g_v2.nextSub = now + kV2SubMs;
    g_v2On.store(true);
    V2Log("phone watch v2: %zu objects watched every frame; bpvr_phone_watch2.txt is written as it goes (it ends at: the button again, the "
          "investigate action's end + 3 s, 20 s after the game takes the phone, the phone back on its rest bone + 3 s, a new player / level, "
          "the game's exit, 3 min)",
          g_v2.objs.size());
    V2Flush();
    g_v2.nextFlush = now + kV2FlushMs;
}
// The end: the summary, the learnt fields, the file.
void V2Finish(const char* why, unsigned long long now)
{
    if (!g_v2.on)
        return;
    g_v2.on = false;
    g_v2On.store(false);
    V2Log("phone watch v2 (%s): %.1f s, %zu objects; the phone's link %s; %d int changes, %d float-like changes", why, V2Sec(now), g_v2.objs.size(),
          g_v2.takeAt ? "was taken by the game" : "never left its rest bone", g_v2.intChanges, g_v2.floatChanges);
    if (g_v2.takeAt)
        V2Log("phone watch v2: the link left its rest bone at +%.2f s%s", V2Sec(g_v2.takeAt), g_v2.backAt ? "" : " and never came back");
    if (g_v2.backAt)
        V2Log("phone watch v2: the link came back to its rest bone at +%.2f s", V2Sec(g_v2.backAt));
    // THE FIELDS: A -> B -> A first (the "when shown" ones), then the ones that changed and didn't come back
    struct Cand
    {
        int obj, dw, bits, rank;
    };
    std::vector<Cand> learn;
    int shownLines = 0, otherLines = 0;
    // (2026-12-23 review phone[3] / phone[4]) THE TAKE AND THE GIVE-BACK on the arm's clock (ms; -1 not seen). A field is learnt only
    // when the watch saw the game take the phone (no take: nothing learnt, the earlier set kept), and only if it turned WITH the take
    // (in [take - 2 s, take + 4 s]) and stayed turned at least 1 s (a lock or a reference held for a moment is not a show); and, when
    // the give-back was seen (the link back on its rest bone, else the investigate action(s) ended), for about half the time the game
    // held the phone at least (a state of the take-out is not a show either), back no later than 3 s after it.
    const long long take = g_v2.takeAt ? static_cast<long long>(g_v2.takeAt - g_v2.armAt) : -1;
    const long long give = g_v2.backAt      ? static_cast<long long>(g_v2.backAt - g_v2.armAt)
                           : g_v2.actsEndAt ? static_cast<long long>(g_v2.actsEndAt - g_v2.armAt)
                                            : -1;
    for (int oi = 0; oi < static_cast<int>(g_v2.objs.size()); ++oi)
    {
        const V2Obj& o = g_v2.objs[oi];
        for (int i = 0; i < static_cast<int>(o.dw.size()); ++i)
        {
            const V2Dw& d = o.dw[i];
            if (!d.n)
                continue;
            const uint32_t off = static_cast<uint32_t>(i) * 4u, a = o.base[i], b = d.v1, mask = a ^ b;
            const bool inOwn = off + 4 <= o.own;
            const long long t1 = d.t1, tb = d.tBack, held = tb - t1;
            const bool inWindow = take >= 0 && d.back && t1 + 2000 >= take && t1 <= take + 4000 && held >= 1000 &&
                                  (give < 0 || (2 * held + 1000 >= give - take && tb <= give + 3000));
            if (d.back)
            {
                // LEARNABLE: the phone's own object, 1-8 bits, a few changes, not a pointer's half, not the link's bone fields
                const size_t q0 = static_cast<size_t>(i) & ~static_cast<size_t>(1);
                uint64_t qa = 0, qb = 0;
                if (q0 + 1 < o.base.size())
                {
                    qa = (static_cast<uint64_t>(o.base[q0 + 1]) << 32) | o.base[q0];
                    qb = (i & 1) ? ((static_cast<uint64_t>(b) << 32) | (qa & 0xFFFFFFFFull)) : ((qa & ~0xFFFFFFFFull) | b);
                }
                const int bits = PopCount(mask);
                // (the link is never learnt: its fields are the attachment -- the bone hash / index the game re-links it with. Nor a
                // small int of an object whose pointers changed too -- a count of what they point at, e.g. the render proxy's node
                // count +0x130 (static: GRB.exe+4CDE20 walks +0x1A8 by it): written alone it would point the renderer at nothing.)
                const bool kindOk = o.kind == 'e' || o.kind == 'm' || o.kind == 'n' || o.kind == 'c' || (o.kind == 'x' && o.parent != 'p');
                // (2026-12-23 review phone[3]) Nor anything else that reads as a COUNT, A REFCOUNT OR A STATE -- the show forces it every
                // frame: a small int (both values < 0x10000) changed in more than one bit (1 -> 2, 0 -> 3) or by one between two non-zero
                // values (2 -> 3), and the dword(s) right after an object's first pointer (+0x8 / +0xC after a vtable or a record's
                // target: a refcount there).
                const bool small = a < 0x10000u && b < 0x10000u;
                const bool afterPtr = (off == 0x8 || off == 0xC) && o.base.size() >= 2 && PointerLike((static_cast<uint64_t>(o.base[1]) << 32) | o.base[0]);
                const bool countLike = (o.ptrChanged && small) || (o.kind == 'x' && o.parent == 'e' && o.ptrOff == 0x128 && off == 0x130) ||
                                       (small && bits > 1) || (small && a && b && (a + 1 == b || b + 1 == a)) || afterPtr;
                if (shownLines++ < kV2LogLines)
                    V2Log("phone watch v2: field %s+0x%03X %08X -> %08X when shown (+%.2f s), back at +%.2f s (%d change(s)%s%s%s%s)", o.label, off, a, b,
                          d.t1 / 1000.0, d.tBack / 1000.0, d.n, inWindow ? "" : take < 0 ? ", no take seen" : ", not with the take / give-back",
                          inOwn ? "" : ", past the object's own bytes", o.shared ? ", shared" : "", countLike ? ", count-like" : "");
                if (kindOk && !o.shared && inOwn && inWindow && !countLike && d.n <= 6 && bits >= 1 && bits <= 8 && !PointerLike(qa) && !PointerLike(qb))
                {
                    // (2026-12-23 review phone[3]) the entity's +0xB0 (its hidden bit 7) always first; then single-bit flags before wider
                    // ones, each entity < proxy / sub-object < node < mesh < component, then fewer bits -- sub-object fields never push
                    // the entity's out of the kV2Learn kept
                    const int kr = o.kind == 'e' ? 0 : o.kind == 'x' ? 1 : o.kind == 'n' ? 2 : o.kind == 'm' ? 3 : 4;
                    const int rank = o.kind == 'e' && off == 0xB0 ? 0 : (bits == 1 ? 100 : 200) + kr * 16 + bits;
                    learn.push_back(Cand{oi, i, bits, rank});
                }
            }
            else if (otherLines++ < kV2LogLines / 2)
                V2Log("phone watch v2: field %s+0x%03X %08X -> %08X (+%.2f s), not back (%d change(s); now %08X)", o.label, off, a, b, d.t1 / 1000.0, d.n,
                      o.last[i]);
        }
    }
    if (shownLines > kV2LogLines)
        V2Log("phone watch v2: ... %d more 'when shown' fields in bpvr_phone_watch2.txt's changes", shownLines - kV2LogLines);
    // floats: per object, how many dwords moved (positions, matrices)
    for (const V2Obj& o : g_v2.objs)
    {
        int moved = 0, total = 0;
        for (const V2Dw& d : o.dw)
            if (d.nFloat)
            {
                ++moved;
                total += d.nFloat;
            }
        if (moved)
            V2Text("floats: %s -- %d dword(s) moved %d time(s) in all", o.label, moved, total);
    }
    // THE LEARNT FIELDS
    std::sort(learn.begin(), learn.end(), [](const Cand& x, const Cand& y) { return x.rank < y.rank; });
    if (learn.size() > static_cast<size_t>(kV2Learn))
        learn.resize(kV2Learn);
    if (learn.empty()) // (2026-12-23 review phone[4]: also every watch that never saw the take -- it learns nothing, keeps the set)
        V2Log("phone watch v2: nothing learnt (no int field of the phone's own objects went A -> B -> A%s) -- the earlier learnt fields (%zu) kept",
              g_v2.takeAt ? " with the take and the give-back, not count-like" : "; the phone's link never left its rest bone: was the investigate done?",
              g_v2Learnt.size());
    else
    {
        g_v2Learnt.clear();
        for (const Cand& c : learn)
        {
            const V2Obj& o = g_v2.objs[c.obj];
            V2Field f;
            f.kind = o.kind;
            f.parent = o.parent;
            f.comp = o.comp;
            f.compVt = o.compVt;
            f.ptrOff = o.ptrOff;
            f.handle = o.handle;
            f.off = static_cast<uint32_t>(c.dw) * 4u;
            f.hidden = o.base[c.dw];
            f.mask = o.base[c.dw] ^ o.dw[c.dw].v1;
            f.shown = o.dw[c.dw].v1 & f.mask;
            snprintf(f.what, sizeof(f.what), "%s+0x%03X mask %08X shown %08X (hidden %08X)", o.label, f.off, f.mask, f.shown, f.hidden & f.mask);
            g_v2Learnt.push_back(f);
            V2Log("phone watch v2: LEARNT %s", f.what);
        }
        ++g_v2Gen;
        V2Log("phone watch v2: %zu field(s) learnt -- \"Phone: show method\" = \"Learnt from watch v2\" (or the hand item browser's method 6) writes them",
              g_v2Learnt.size());
    }
    V2Text("(end of this arm)");
    V2Flush(); // (2026-12-23: the rest of the file -- written as it went)
    if (learn.empty()) // (2026-12-23 review phone[4]: the kept set is not shown as just learnt)
        snprintf(settings::gPhoneWatch2Note, sizeof(settings::gPhoneWatch2Note), "done (%s): nothing new learnt (%zu kept); see bpvr_phone_watch2.txt", why,
                 g_v2Learnt.size());
    else
        snprintf(settings::gPhoneWatch2Note, sizeof(settings::gPhoneWatch2Note), "done (%s): %zu field(s) learnt; see bpvr_phone_watch2.txt", why,
                 g_v2Learnt.size());
}
// Each frame while armed: every object's dwords against the last read.
void V2Frame(unsigned long long now)
{
    const uint32_t t = static_cast<uint32_t>(now - g_v2.armAt);
    std::vector<uint32_t> buf;
    for (V2Obj& o : g_v2.objs)
    {
        buf.resize(o.size / 4);
        if (!ReadBytes(o.at, buf.data(), o.size))
        {
            if (!o.lost)
            {
                o.lost = true;
                V2Text("+%.3f %s unreadable now", t / 1000.0, o.label);
            }
            continue;
        }
        if (o.lost)
        {
            o.lost = false;
            V2Text("+%.3f %s readable again", t / 1000.0, o.label);
        }
        for (size_t i = 0; i < buf.size(); ++i)
        {
            const uint32_t from = o.last[i], to = buf[i];
            if (from == to)
                continue;
            o.last[i] = to;
            V2Dw& d = o.dw[i];
            // float-like: both values floats of ordinary size (or 0) and more than 4 bits apart; or the aligned qword a double that moved
            const size_t q0 = i & ~static_cast<size_t>(1);
            bool fl = (FloatLike(from) || from == 0) && (FloatLike(to) || to == 0) && PopCount(from ^ to) > 4;
            if (!fl && q0 + 1 < buf.size())
            {
                const uint64_t now64 = (static_cast<uint64_t>(buf[q0 + 1]) << 32) | buf[q0];
                fl = DoubleLike(now64) && PopCount(from ^ to) > 4;
            }
            if (fl)
            {
                ++d.nFloat;
                ++g_v2.floatChanges;
                if (d.nFloat <= 2)
                    V2Text("+%.3f float %s+0x%03zX: %08X -> %08X (%g -> %g)", t / 1000.0, o.label, i * 4, from, to, AsFloat(from), AsFloat(to));
                continue;
            }
            ++g_v2.intChanges;
            if (!o.ptrChanged && q0 + 1 < buf.size())
            {
                const uint64_t after = (static_cast<uint64_t>(buf[q0 + 1]) << 32) | buf[q0];
                const uint64_t before = (i & 1) ? ((static_cast<uint64_t>(from) << 32) | (after & 0xFFFFFFFFull)) : ((after & ~0xFFFFFFFFull) | from);
                o.ptrChanged = PointerLike(before) || PointerLike(after);
            }
            if (!d.n)
            {
                d.t1 = t;
                d.v1 = to;
            }
            if (d.n < 0xFFFF)
                ++d.n;
            if (!d.back && d.n > 1 && to == o.base[i])
            {
                d.back = true;
                d.tBack = t;
            }
            if (d.n <= kV2PerDword)
                V2Text("+%.3f %s+0x%03zX: %08X -> %08X (%d bit(s))%s", t / 1000.0, o.label, i * 4, from, to, PopCount(from ^ to),
                       to == o.base[i] ? " = back to the arm's value" : "");
            else if (d.n == kV2PerDword + 1)
                V2Text("+%.3f %s+0x%03zX: more changes (counted only)", t / 1000.0, o.label, i * 4);
        }
    }
}
// The button (Step, before anything else: a press while no player body is up is kept as a pending arm): arm, or stop / cancel.
void V2Button(unsigned long long now, unsigned buttons)
{
    if (!(buttons & settings::kPhoneBtnV2))
        return;
    if (g_v2.on)
        V2Finish("stopped by the button", now);
    else if (g_v2.pending)
    {
        g_v2.pending = false;
        snprintf(settings::gPhoneWatch2Note, sizeof(settings::gPhoneWatch2Note), "cancelled");
    }
    else
    {
        g_v2.pending = true;
        g_v2.pendingAt = now;
        snprintf(settings::gPhoneWatch2Note, sizeof(settings::gPhoneWatch2Note), "arming ...");
    }
}
void V2Step(unsigned long long now)
{
    char* note = settings::gPhoneWatch2Note;
    const size_t nn = sizeof(settings::gPhoneWatch2Note);
    if (g_v2.pending)
    {
        // (2026-12-23 review phone[5]: the inventory scan of THIS owner handle done -- it runs while v2 is pending, PhoneScanWanted)
        const int pi = (g_entity && g_ownerHandle && !g_b.scan.Running() && g_b.scannedAt && g_b.scannedFor == g_ownerHandle) ? V2FindPhone() : -1;
        if (pi >= 0)
        {
            g_v2.pending = false;
            V2Arm(pi, now);
        }
        else if (now - g_v2.pendingAt > kV2PendingMs)
        {
            g_v2.pending = false;
            V2Log("phone watch v2: the phone wasn't found in 30 s (%s) -- not armed", !g_ownerHandle ? "draw a weapon once" : "not among the hand items");
            snprintf(note, nn, "not armed: the phone wasn't found");
            return;
        }
        else
        {
            snprintf(note, nn, "%s", !g_ownerHandle ? "draw a weapon once (the owner's handle)" : "looking for the phone (the memory scan) ...");
            return;
        }
    }
    if (!g_v2.on)
        return;
    // the phone's link: off its rest bone = the game uses it; back = it put it away. (Re-parented through another link object: the
    // entity's own [e+0x10] followed.)
    uintptr_t own = 0;
    if (Read(g_v2.ent + 0x10, &own) && HeapPtr(own) && own != g_v2.link)
    {
        uintptr_t node = 0;
        if (Read(own, &node) && node == g_v2.ent)
        {
            V2Log("phone watch v2: +%.2f s the phone's link object changed %p -> %p (followed)", V2Sec(now), reinterpret_cast<void*>(g_v2.link),
                  reinterpret_cast<void*>(own));
            g_v2.link = own;
            V2Add(own, 0x100, 'l', 0, -1, 0, 0, false, false, "link (the new one)");
        }
    }
    uint32_t hash = 0;
    uintptr_t back = 0;
    const bool linkOk = Read(g_v2.link, &back) && back == g_v2.ent && Read(g_v2.link + 0x20, &hash);
    static bool linkLostLogged = false;
    if (!linkOk && !linkLostLogged)
    {
        linkLostLogged = true;
        V2Log("phone watch v2: +%.2f s the phone's link no longer holds it -- still watching (the button / 3 min end it)", V2Sec(now));
    }
    else if (linkOk)
        linkLostLogged = false;
    if (linkOk && hash != g_v2.hashNow)
    {
        V2Log("phone watch v2: +%.2f s the phone's link: bone hash %08X -> %08X (%s)%s", V2Sec(now), g_v2.hashNow, hash, g_sk.Name(g_sk.ByHash(hash)),
              hash == g_v2.restHash ? " -- back on its rest bone" : " -- the game took it");
        g_v2.hashNow = hash;
        if (hash != g_v2.restHash && !g_v2.takeAt)
            g_v2.takeAt = now;
        if (hash == g_v2.restHash && g_v2.takeAt && !g_v2.backAt)
            g_v2.backAt = now;
    }
    // the running action classes (starts / ends) and the X presses, on the same clock
    std::vector<std::pair<uintptr_t, uint32_t>> running;
    for (int i = 0; i < g_ctx.actionN; ++i)
    {
        const std::pair<uintptr_t, uint32_t> a{g_ctx.actions[i].action, g_ctx.actions[i].cls};
        running.push_back(a);
        if (std::find(g_v2.actions.begin(), g_v2.actions.end(), a) == g_v2.actions.end() && !IsNoise(a.second))
            V2Text("+%.3f action GRB.exe+%X starts (%p)", V2Sec(now), a.second, reinterpret_cast<void*>(a.first));
    }
    for (const auto& a : g_v2.actions)
        if (std::find(running.begin(), running.end(), a) == running.end() && !IsNoise(a.second))
            V2Text("+%.3f action GRB.exe+%X ends", V2Sec(now), a.second);
    g_v2.actions.swap(running);
    // (2026-12-23, PHONE WATCH V2 ENDS) THE INVESTIGATE ACTION(S): the non-noise actions running when the game took the phone, and
    // those that start in the 1.5 s after; once all of them have ended, the watch ends 3 s later (the phone hidden again by then).
    if (g_v2.takeAt && !g_v2.actsEndAt)
    {
        if (now - g_v2.takeAt <= kV2TakeActsMs)
            for (const auto& a : g_v2.actions)
                if (!IsNoise(a.second) && std::find(g_v2.takeActs.begin(), g_v2.takeActs.end(), a) == g_v2.takeActs.end())
                {
                    g_v2.takeActs.push_back(a);
                    V2Log("phone watch v2: +%.2f s action GRB.exe+%X runs with the take -- the watch ends 3 s after it (and the others) end",
                          V2Sec(now), a.second);
                }
        bool anyRunning = false;
        for (const auto& a : g_v2.takeActs)
            anyRunning = anyRunning || std::find(g_v2.actions.begin(), g_v2.actions.end(), a) != g_v2.actions.end();
        if (!g_v2.takeActs.empty() && !anyRunning && now - g_v2.takeAt > kV2TakeActsMs)
        {
            g_v2.actsEndAt = now;
            V2Log("phone watch v2: +%.2f s the investigate action(s) ended -- the watch ends in 3 s", V2Sec(now));
        }
    }
    if ((g_ctx.pad & kPadX) && !(g_v2.padWas & kPadX))
        V2Text("+%.3f X pressed", V2Sec(now));
    g_v2.padWas = g_ctx.pad;
    V2Frame(now);
    if (now >= g_v2.nextSub)
    {
        g_v2.nextSub = now + kV2SubMs;
        V2Subs(now);
    }
    snprintf(note, nn, "armed +%.0f s: %d int changes, link %s -- do an intel investigate (press again: stop)", V2Sec(now), g_v2.intChanges,
             !g_v2.takeAt ? "at rest" : g_v2.backAt ? "back" : "taken by the game");
    if (g_v2.backAt && now - g_v2.backAt >= kV2AfterBackMs)
        V2Finish("the phone is back on its rest bone", now);
    else if (g_v2.actsEndAt && now - g_v2.actsEndAt >= kV2AfterActionMs)
        V2Finish("the investigate action ended 3 s ago", now);
    else if (g_v2.takeAt && now - g_v2.takeAt >= kV2AfterTakeMs)
        V2Finish("20 s after the game took the phone", now);
    else if (now - g_v2.armAt >= kV2MaxMs)
        V2Finish("3 min", now);
    else if (now >= g_v2.nextFlush) // (2026-12-23: the file as it goes)
    {
        g_v2.nextFlush = now + kV2FlushMs;
        V2Flush();
    }
}
// (2026-12-23, PHONE WATCH V2 ENDS: the game's exit) DllMain's process detach: every other thread is gone -- an armed watch is
// finished here, its last text written in place (no thread, no lock waited on, nothing to bpvr.log).
void V2Exit()
{
    if (!g_v2.on)
        return;
    g_v2Exiting = true;
    V2Finish("the game exits", Now());
}

// (2026-12-23, PHONE SHOW METHOD; settings.h kPhoneScreenShow) the phone's show set by the chosen method -- the browser's builders.
bool BuildPhoneShow(int method, const Prop& p, WriteSet& ws, char* what, size_t n)
{
    switch (method)
    {
    case 1: return BuildShow(2, p, ws, what, n, &g_b.show);
    case 2:
    {
        char a[160], b[160];
        WriteSet extra;
        BuildShow(1, p, ws, a, sizeof(a), &g_b.show);
        BuildShow(2, p, extra, b, sizeof(b), &g_b.show);
        ws.w.insert(ws.w.end(), extra.w.begin(), extra.w.end());
        snprintf(what, n, "%s; %s", a, b);
        return !ws.w.empty();
    }
    case 3: return BuildShow(6, p, ws, what, n, &g_b.show);
    case 4: return BuildShow(5, p, ws, what, n, &g_b.show);
    case settings::kPhoneShowGameCall: // (2026-12-23, user: "allow the call") no field written: PhoneScreenStep calls the game's SetHidden
    {
        uint64_t b0 = 0;
        Read(p.ent + 0xB0, &b0);
        snprintf(what, n, "the game's own SetHidden(phone, 0) (GRB.exe+11BB510; +11BB590 first while +0xB0 bit 16 is set) -- no field written; +0xB0 now %llX",
                 static_cast<unsigned long long>(b0));
        return false;
    }
    default: return BuildShow(1, p, ws, what, n, &g_b.show);
    }
}

// (2026-12-23 review phone[2]) The hand item browser's selection THIS frame (BrowserStep's own pick) is the phone, with a show method:
// the phone screen leaves the phone to it -- before the browser builds (PhoneYieldFirst) and in PhoneScreenStep's yield alike, so the
// two never take turns.
bool BrowserOnPhone()
{
    if (settings::kHandItem <= 0 || settings::kHandItemShow == 0 || g_ps.prop < 0)
        return false;
    const int num = std::min(settings::kHandItem, static_cast<int>(g_b.items.size()));
    return num > 0 && g_b.items[static_cast<size_t>(num) - 1] == g_ps.prop;
}
// (2026-12-23 review phone[2]) Step, BEFORE BrowserStep / TestStep: the phone screen gives the phone back (its fields put back) when
// the browser is about to build on it or a T1-T4 test starts. A set takes the field's value at its build as the game's original;
// with our own show still written there (the same field: e.g. the entity's hidden bit, the v2 learnt fields) that value would be
// "put back" as the game's for the rest of the session.
void PhoneYieldFirst(unsigned buttons)
{
    const unsigned tests = settings::kPhoneBtnT1 | settings::kPhoneBtnT2 | settings::kPhoneBtnT3 | settings::kPhoneBtnT4;
    if ((g_ps.shown || !g_ps.show.Empty()) && ((buttons & tests) || BrowserOnPhone()))
        PhoneHideUnlessGame((buttons & tests) ? "a T1-T4 test starts" : "the hand item browser takes it");
}
// (2026-12-23 review phone[5]) THE INVENTORY's whole-memory scan is wanted only when the phone is actually needed: a phone diagnostic
// (the phone watch on, a hand item selected, phone watch v2 pending / armed), or the phone screen able to show it now -- in game,
// first person, the wrist screen showing or "Phone: always shown". The phone screen being on (the default) is not enough by itself.
// (2026-12-23 review phone[5], finished) A diagnostic waits on it (the arm's 9 s, v2's 30 s): its scan at full speed; the phone
// screen's alone is the gentle one (Inventory).
bool PhoneDiagnostic() { return settings::kPhoneWatch || settings::kHandItem != 0 || g_v2.on || g_v2.pending; }
bool PhoneScanWanted()
{
    if (PhoneDiagnostic())
        return true;
    return settings::kPhoneScreen && settings::kVrHud && settings::kVrHudWrist && g_ctx.menuPage == 0 && settings::FirstPersonFeatures() &&
           (vrhud::WristShown() || settings::kPhoneScreenAlways || (settings::kPhoneScreenAlwaysOn && g_ctx.onFoot)); // (+ ALWAYS ON, 2026-12-23)
}

void PhoneScreenStepInner(unsigned long long now);
// (2026-12-23, PHONE + SCREEN ALWAYS ON; user: "Leave the phone visible, and the screen, after we verify the phone is showing") the
// wrist screen's keep-up flag (settings::gPhoneScreenUp, vrhud.cpp's look rule): written once a frame, after the step -- the phone
// shown by us (with the game's own show: the SetHidden call made) and "Phone + screen always on".
void PhoneScreenStep(unsigned long long now)
{
    PhoneScreenStepInner(now);
    // (2026-12-23 later: with the game's call, "the call made" = GameCalls' published state -- in force and checked)
    settings::gPhoneScreenUp = settings::kPhoneScreenAlwaysOn && g_ps.shown &&
                               (g_ps.method != settings::kPhoneShowGameCall || g_pcOurs.load(std::memory_order_relaxed));
}
void PhoneScreenStepInner(unsigned long long now)
{
    char* note = settings::gPhoneScreenNote;
    const size_t nn = sizeof(settings::gPhoneScreenNote);
    // (2026-12-23 later, review PHONE 1 / 4) the game's hold on the phone followed every frame, before any early return -- every path
    // below makes the frame's wish (PcWant through PhoneHide*, or the show)
    PhoneTrack(now);
    PcWant(g_ps.gameOwns && PhoneInGame() ? kPcNone : kPcHidden, "the phone screen isn't showing it");
    if (!settings::kPhoneScreen || !settings::kVrHud || !settings::kVrHudWrist)
    {
        PhoneHideUnlessGame("turned off");
        snprintf(note, nn, "%s", settings::kPhoneScreen ? "off: needs the ATAK" : "off");
        return;
    }
    if (!g_ownerHandle || !g_owner)
    {
        PhoneHideUnlessGame("no owner");
        snprintf(note, nn, "draw a weapon once (the owner's handle)");
        return;
    }
    // the phone: kept while its link still holds the same entity with the same components
    if (g_ps.prop >= 0)
    {
        bool ok = g_ps.prop < static_cast<int>(g_props.size());
        if (ok)
        {
            Prop& p = g_props[g_ps.prop];
            ok = !p.gone && p.link == g_ps.link && p.ent == g_ps.ent && PropIntact(p) && !IsGun(p);
        }
        if (!ok)
        {
            PhoneHide("its link or entity changed");
            PS_LOG("phone screen: prop #%d no longer holds the phone (link / entity / components changed) -- looking for it again", g_ps.prop);
            g_ps = PhoneScreen{};
        }
    }
    if (g_ps.prop < 0)
    {
        // (2026-12-23 review phone[5]) the scan of THIS owner handle, done: it starts only once the phone is needed (PhoneScanWanted)
        if (g_b.scan.Running() || !g_b.scannedAt || g_b.scannedFor != g_ownerHandle)
        {
            snprintf(note, nn, "%s", g_b.scan.Running() ? "looking for the phone (scanning the memory)"
                                                         : "looked for when the ATAK first shows (one memory scan)");
            return;
        }
        int found = -1;
        for (int i = 0; i < static_cast<int>(g_props.size()) && found < 0; ++i)
        {
            const Prop& p = g_props[i];
            if (!IsItem(p) || p.gone || !LinkValid(p))
                continue;
            const uint64_t id = MeshId(p);
            if (id && (id == kPhoneMeshId || (g_learnt.ok && id == g_learnt.meshId)))
                found = i;
        }
        if (found < 0)
        {
            // (2026-12-23 review phone[5]: no automatic re-scans -- the 60 s whole-memory re-scans are gone; the "Write hand item list"
            // button's scan adds its links here, a new player / level scans again)
            if (!g_ps.notFoundLogged)
            {
                g_ps.notFoundLogged = true;
                PS_LOG("phone screen: the phone (mesh id %llX%s) is not among the %zu links found -- not scanned again by itself: the \"Write hand item "
                       "list\" button or a new level scans again (the phone watch on an intel INVESTIGATE finds it)",
                       static_cast<unsigned long long>(kPhoneMeshId), g_learnt.ok ? ", or the phone watch's learnt candidate" : "", g_props.size());
            }
            snprintf(note, nn, "phone not found (mesh %llX): \"Write hand item list\" or a new level scans again", static_cast<unsigned long long>(kPhoneMeshId));
            return;
        }
        const Prop& p = g_props[found];
        g_ps.prop = found;
        g_ps.ent = p.ent;
        g_ps.link = p.link;
        g_ps.meshId = MeshId(p);
        g_ps.hash = p.hash;
        g_ps.restHash = p.hash; // (2026-12-23, PHONE: GAME'S OWN SHOW: its rest bone, named at the hand-back's end)
        // (2026-12-23 later, review PHONE 5 / 6) its identity frozen for GameCalls, which reads each field again live before a call
        g_ps.id = PcId{};
        g_ps.id.ent = p.ent;
        g_ps.id.link = p.link;
        g_ps.id.type = p.type;
        g_ps.id.meshId = g_ps.meshId;
        const int mk = FirstMesh(p);
        g_ps.id.meshComp = mk >= 0 ? p.c[mk].at : 0;
        g_ps.id.nComps = std::min(p.nComps, kMaxComps);
        for (int k = 0; k < g_ps.id.nComps; ++k)
            g_ps.id.comps[k] = p.c[k].at;
        PS_LOG("phone screen: the phone is prop #%d (hand item %d): link %p bone %d %s (hash %08X), entity %p, mesh id %llX, %d component(s)", found,
               ItemNumberOf(found), reinterpret_cast<void*>(p.link), p.bone, BoneLabel(p), p.hash, reinterpret_cast<void*>(p.ent),
               static_cast<unsigned long long>(g_ps.meshId), p.nComps);
    }
    Prop& p = g_props[g_ps.prop];
    // THE GAME'S OWN USE: its link's bone (PhoneTrack re-read it this frame: g_ps.hash) and the running actions
    short boneNow = -1;
    Read(p.link + 0x24, &boneNow);
    p.hash = g_ps.hash;
    p.bone = boneNow;
    const bool action = now < g_ps.actionUntil; // (a non-keep action now or within kPhoneBusyHoldMs)
    const bool yield = g_w.phase != kOff || g_t.which != 0 || g_b.front || (g_b.prop == g_ps.prop && !g_b.show.Empty()) ||
                       BrowserOnPhone() || // (2026-12-23 review phone[2]: the same rule as PhoneYieldFirst, before the browser builds)
                       g_v2.on || g_v2.pending; // (2026-12-23: PHONE WATCH V2 diffs the game's own show -- nothing of ours on it)
    // (2026-12-23, PHONE: GAME'S OWN SHOW: and on foot -- vehicles, seats, scenes, conversations and cutscenes hide it, as menus and
    // third person do; "Phone + screen always on": shown whether the wrist screen is looked at or not)
    const bool inGame = PhoneInGame();
    const bool screen = vrhud::WristShown();
    if (!inGame || g_ps.gameOwns || action || yield || (!screen && !settings::kPhoneScreenAlways && !settings::kPhoneScreenAlwaysOn))
    {
        // (2026-12-23 later, review PHONE 1) THE ORDER IS THE PRIORITY: a menu / third person / not on foot hides OUR show by our call
        // even while the game holds the phone; the game holding it (PhoneTrack: the phone itself taken) -- nothing called, it shows /
        // hides it itself; any other action (doors, looting, healing, takedowns, ladders ...), a diagnostic, the screen not shown --
        // our show withdrawn by our call (nothing of the game's is in use then).
        const bool game = inGame && g_ps.gameOwns;
        const char* why = !inGame ? (g_ctx.menuPage != 0 ? "a menu" : !settings::FirstPersonFeatures() ? "third person" : "not on foot (vehicle / scene)")
                        : game    ? "the game uses it"
                        : action  ? "an action runs (one that doesn't take the phone)"
                        : yield   ? "a phone watch / a test / the hand item browser has it"
                                  : "the screen isn't shown";
        PhoneHide(why, game ? kPcNone : kPcHidden);
        snprintf(note, nn, "%s: %s (prop #%d, bone %d %s)", game ? "the game's" : "hidden", why, g_ps.prop, BoneOf(p), BoneLabel(p));
        return;
    }
    const int bone = BoneOf(p);
    if (bone <= 0 || g_sk.Desc(bone) != 0)
    {
        PhoneHide("no leaf bone");
        snprintf(note, nn, "its link bone %d %s isn't a leaf prop bone: not placed", bone, BoneLabel(p));
        return;
    }
    // THE SHOW (2026-12-23, PHONE SHOW METHOD; user: "I tried walking through every prop but none appeared"): the chosen method's set,
    // built again when the method (or watch v2's learnt fields, for that method) changes -- the old one put back first.
    const int method = std::clamp(settings::kPhoneScreenShow, 0, settings::kPhoneShowMethods - 1);
    if (g_ps.method >= 0 && (method != g_ps.method || (method == 3 && g_ps.v2Gen != g_v2Gen)))
    {
        const int back = g_ps.show.Empty() ? 0 : Restore(g_ps.show, &g_b.show);
        PS_LOG("phone screen: show method %s -> %s (%d field(s) put back)", settings::kPhoneScreenShowNames[g_ps.method], settings::kPhoneScreenShowNames[method],
               back);
        // (2026-12-23: the game's own show undone by its own hide -- 2026-12-23 later: by the wish below, any method but 5 wants it
        // hidden, also after a switch made while the game held the phone, review PHONE 3)
        g_ps.show = WriteSet{};
        g_ps.method = -1;
    }
    if (g_ps.method < 0)
    {
        char what[220];
        g_ps.method = method;
        g_ps.v2Gen = g_v2Gen;
        if (BuildPhoneShow(method, p, g_ps.show, what, sizeof(what)))
        {
            g_ps.show.prop = g_ps.prop;
            g_ps.show.start = now;
            PS_LOG("phone screen: show method %s: %s", settings::kPhoneScreenShowNames[method], what);
        }
        else if (method == settings::kPhoneShowGameCall)
            PS_LOG("phone screen: show method %s: %s", settings::kPhoneScreenShowNames[method], what);
        else
            PS_LOG("phone screen: show method %s: %s -- nothing written (placed only)", settings::kPhoneScreenShowNames[method], what);
    }
    if (!g_ps.show.Empty())
        Apply(g_ps.show, now);
    // (2026-12-23, PHONE: GAME'S OWN SHOW; user: "allow the call") the game's own SetHidden(phone, 0) -- on the change to shown.
    // (2026-12-23 later, review PHONE 5) WANTED here, made by GameCalls after FrameUpdate (outside every lock of ours; it re-validates
    // the phone live first and only calls where a bit needs it). Any other method wants our call's show withdrawn.
    if (method == settings::kPhoneShowGameCall)
    {
        PcWant(kPcShown, g_ps.shown ? "shown" : "the phone shown");
        PhoneReshowCheck(now); // (review PHONE 7: the game hid it by itself -- limited, capped, logged once per cause)
    }
    else
        PcWant(kPcHidden, "the show method isn't the game's call");
    const int side = g_ctx.weaponHand == 0 ? 1 : 0; // (the off hand: the wrist screen's)
    DriveReq r;
    r.owner = g_owner;
    r.ent = p.ent;
    r.bone = bone;
    r.hash = g_sk.Hash(bone);
    // CHEST ATAK (2026-12-30; settings.h kVrHudWristPlace; user: "add an option to place that screen and the phone onto our chest as a
    // flip down atak"): worn on the chest, the phone rides the chest screen -- game.cpp's point 6 puts the chest mount x the screen at
    // its flip angle first (kDriveChest), the request carries only the calibration in the screen's frame. The show / give-back rules
    // above are the wrist's, unchanged (the game takes it back whenever it uses it).
    const bool chest = settings::kVrHudWristPlace == 1;
    if (chest)
    {
        r.mode = kDriveChest;
        r.anchor = -1;
        PhoneCalibration(r.off, r.offQ);
    }
    else
    {
        r.mode = kDriveCtrl;
        r.anchor = side;
        PhoneOffset(side, r.off, r.offQ);
    }
    g_ps.driveId = SetDrive(r);
    if (!g_ps.shown)
    {
        g_ps.shown = true;
        g_ps.shownSince = now;
        g_ps.logAt = now + kPhoneLogMs;
        if (chest)
            PS_LOG("phone screen: shown on the chest (flip-down ATAK) -- prop #%d bone %d %s, the phone %.1f / %.1f / %.1f cm from the screen (its frame)",
                   g_ps.prop, bone, g_sk.Name(bone), r.off[0] * 100.0f, r.off[1] * 100.0f, r.off[2] * 100.0f);
        else
            PS_LOG("phone screen: shown on the %s controller -- prop #%d bone %d %s, the phone %.1f / %.1f / %.1f cm from the controller", side ? "right" : "left",
                   g_ps.prop, bone, g_sk.Name(bone), r.off[0] * 100.0f, r.off[1] * 100.0f, r.off[2] * 100.0f);
        // the other links on that bone ride along with it: any of them shown (its node's in-range bit set) is named once
        if (!g_ps.othersLogged)
        {
            g_ps.othersLogged = true;
            for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
            {
                const Prop& q = g_props[i];
                if (i == g_ps.prop || q.gone || q.type != 2 || BoneOf(q) != bone)
                    continue;
                for (int k = 0; k < q.nComps; ++k)
                {
                    uint32_t v = 0;
                    if (q.c[k].vt == HostAddr(kMeshVt) && q.c[k].node && Read(q.c[k].node + 0x84, &v) && (v & 0x80000000u))
                    {
                        PS_LOG("phone screen: note -- prop #%d (mesh id %llX) on the same bone has its in-range bit set: it moves with the phone while shown", i,
                               static_cast<unsigned long long>(MeshId(q)));
                        break;
                    }
                }
            }
        }
    }
    const DriveRes res = DriveResult(g_ps.driveId);
    if (now >= g_ps.logAt)
    {
        g_ps.logAt = now + kPhoneLogMs;
        PS_LOG("phone screen (10 s): shown %.0f s, bone %d driven %d frames (%d put back), node %.3f m from the target at the callback (avg of %d), our show "
               "fields rewritten by the game %d times",
               (now - g_ps.shownSince) / 1000.0, bone, res.frames, res.held, res.distN ? res.distSum / res.distN : -1.0, res.distN, g_ps.show.rewrites);
    }
    snprintf(note, nn, "shown%s: prop #%d on bone %d %s; node %.1f cm off",
             method != settings::kPhoneShowGameCall              ? ""
             : g_pcOurs.load(std::memory_order_relaxed) ? " (game's SetHidden)"
                                                         : " (SetHidden call pending / refused: see bpvr.log)",
             g_ps.prop,
             bone, g_sk.Name(bone), res.distLast >= 0.0 ? res.distLast * 100.0 : -1.0);
}

// ---------------------------------------------------------------- the hand item list
void WriteItemList()
{
    std::string t;
    t.reserve(256 * 1024);
    char line[1600];
    auto add = [&](const char* fmt, auto... args) {
        snprintf(line, sizeof(line), fmt, args...);
        t += line;
        t += '\n';
    };
    SYSTEMTIME st;
    GetLocalTime(&st);
    add("Breakpoint VR hand items, %04d-%02d-%02d %02d:%02d:%02d: owner %p (attachment handle %p), player %p (handle %p); skeleton %d bones", st.wYear, st.wMonth,
        st.wDay, st.wHour, st.wMinute, st.wSecond, reinterpret_cast<void*>(g_owner), reinterpret_cast<void*>(g_ownerHandle), reinterpret_cast<void*>(g_entity),
        reinterpret_cast<void*>(g_playerHandle), g_sk.n);
    add("The dashboard's 'Hand item' numbers; the methods tried this session with the frames written and the game's rewrites. Whether it showed: the user says.");
    add("Learnt field: %s", g_learnt.ok ? g_learnt.what : "(none yet)");
    add("");
    auto dump = [&](int num, int pi) {
        Prop& p = g_props[pi];
        if (!p.gone)
            FillProp(p);
        uint32_t eb0 = 0, eb4 = 0, e148 = 0;
        uintptr_t e128 = 0, e18 = 0;
        Read(p.ent + 0xB0, &eb0);
        Read(p.ent + 0xB4, &eb4);
        Read(p.ent + 0x128, &e128);
        Read(p.ent + 0x148, &e148);
        Read(p.ent + 0x18, &e18);
        double pos[3] = {}, lh[3], rh[3];
        NodePos(p, pos);
        const bool hl = BoneWorld(kBLeftHand, lh, 2000), hr = BoneWorld(kBRightHand, rh, 2000);
        if (num > 0)
            add("ITEM %d (prop #%d)%s: link %p type %d bone %d %s hash %08X version %04X compose %d | entity %p, %d components | e+0xB0 %08X +0xB4 %08X +0x128 %p +0x148 %08X "
                "+0x18 %p | node %.1f cm from LeftHand, %.1f from RightHand",
                num, pi, p.gone ? " GONE" : "", reinterpret_cast<void*>(p.link), p.type, p.bone, BoneLabel(p), p.hash, p.ver, p.compose, reinterpret_cast<void*>(p.ent),
                p.nComps, eb0, eb4, reinterpret_cast<void*>(e128), e148, reinterpret_cast<void*>(e18), hl ? Dist(pos, lh) * 100.0 : -1.0, hr ? Dist(pos, rh) * 100.0 : -1.0);
        else
            add("LINK (prop #%d)%s: link %p type %d %s bone %d %s hash %08X | entity %p, %d components | e+0xB0 %08X +0x128 %p", pi, p.gone ? " GONE" : "",
                reinterpret_cast<void*>(p.link), p.type, p.onOwner ? "on the owner" : "on the player entity", p.bone, BoneLabel(p), p.hash, reinterpret_cast<void*>(p.ent),
                p.nComps, eb0, reinterpret_cast<void*>(e128));
        for (int k = 0; k < p.nComps; ++k)
        {
            const Comp& c = p.c[k];
            if (c.vt == HostAddr(kMeshVt))
            {
                uint16_t f58 = 0, f5a = 0;
                int32_t f5c = 0;
                uint32_t n74 = 0, n84 = 0, rc = 0;
                Read(c.at + 0x58, &f58);
                Read(c.at + 0x5A, &f5a);
                Read(c.at + 0x5C, &f5c);
                if (c.node)
                {
                    Read(c.node + 0x74, &n74);
                    Read(c.node + 0x84, &n84);
                }
                if (c.rec)
                    Read(c.rec + 0x0C, &rc);
                add("  [%d] mesh %p id %llX: flags +0x58 %04X +0x5A %04X +0x5C %d | node %p +0x74 %08X (LOD %u) +0x84 %08X (%s) | record %p loaded %u refs %u | resource %p",
                    k, reinterpret_cast<void*>(c.at), static_cast<unsigned long long>(c.id), f58, f5a, f5c, reinterpret_cast<void*>(c.node), n74, n74 & 7u, n84,
                    (n84 & 0x80000000u) ? "in range" : "not in range", reinterpret_cast<void*>(c.rec), (rc >> 31) & 1u, rc & 0xFFFFFFu, reinterpret_cast<void*>(c.res));
            }
            else if (c.vt == HostAddr(kPairVt))
                add("  [%d] %p GRB.exe+%llX, its +0x38 (another prop entity?) %p", k, reinterpret_cast<void*>(c.at), Rva(c.vt), reinterpret_cast<void*>(c.next));
            else
                add("  [%d] %p GRB.exe+%llX", k, reinterpret_cast<void*>(c.at), Rva(c.vt));
        }
        if (p.tried)
            for (int m = 1; m < settings::kHandItemShowMethods; ++m)
                if (p.tried & (1u << m))
                    add("  tried: %s -- written %d time(s) in %d frames, the game rewrote it %d time(s); visible? ____", settings::kHandItemShowNames[m], p.triedWrites[m],
                        p.triedFrames[m], p.triedRewrites[m]);
    };
    BuildItems();
    for (size_t k = 0; k < g_b.items.size(); ++k)
        dump(static_cast<int>(k) + 1, g_b.items[k]);
    add("");
    add("OTHER LINKS (type 1, on the player entity, or the weapon in your hands)");
    int others = 0;
    for (int i = 0; i < static_cast<int>(g_props.size()); ++i)
        if (!ItemNumberOf(i)) // (not in the numbered list: a weapon drawn since the list was made stays in it, once)
        {
            dump(0, i);
            ++others;
        }
    WriteFileAsync("bpvr_hand_items.txt", std::move(t), false, false);
    Line("hand items: bpvr_hand_items.txt written (%zu items, %d other links)", g_b.items.size(), others);
}
void ListStep(unsigned long long now, unsigned buttons)
{
    if (buttons & settings::kPhoneBtnList)
    {
        if (!g_ownerHandle)
            Line("hand items: not written: the owner's attachment handle isn't known yet -- draw a weapon once");
        else if (!g_b.listPending)
        {
            g_b.listPending = true;
            g_b.listJob = StartJob(true, {}, 0, 0);
            Line("hand items: scanning the memory for the list (a few seconds)");
        }
    }
    if (!g_b.listPending)
        return;
    TakeScan(now);
    if (g_b.listJob.Finished() || now - g_b.listJob.started > kScanTimeoutMs)
    {
        g_b.listPending = false;
        g_b.listJob = JobHandle{};
        for (Prop& p : g_props)
            if (!p.gone && !LinkValid(p))
                p.gone = true;
        WriteItemList();
    }
}

// ---------------------------------------------------------------- notes and the bones wanted
void Notes(unsigned long long now)
{
    char* n = settings::gPhoneWatchNote;
    const size_t nn = sizeof(settings::gPhoneWatchNote);
    if (!settings::kPhoneWatch)
        snprintf(n, nn, "off");
    else if (!g_ownerHandle)
        snprintf(n, nn, "on: draw a weapon once (the owner's handle)");
    else
        switch (g_w.phase)
        {
        case kScanning: snprintf(n, nn, "scanning the links ..."); break;
        case kLearning: snprintf(n, nn, "armed: learning noise, stand still (%.1f s)", g_w.learnUntil > now ? (g_w.learnUntil - now) / 1000.0 : 0.0); break;
        case kArmed: snprintf(n, nn, "armed: press X (%zu objects watched)", g_objs.size()); break;
        case kWindow: snprintf(n, nn, "window +%.1f s: %d changes, %d new links", (now - g_w.winOpen) / 1000.0, g_w.intChanges, g_w.newLinks); break;
        default:
            if (g_w.candidate >= 0)
                snprintf(n, nn, "candidate #%d (score %d, hand item %d); T1-T4 act on it", g_w.candidate, g_w.candidateScore, ItemNumberOf(g_w.candidate));
            else
                snprintf(n, nn, "on: arms on INVESTIGATE (or the button)");
            break;
        }
    char* h = settings::gHandItemNote;
    const size_t hn = sizeof(settings::gHandItemNote);
    const int count = static_cast<int>(g_b.items.size());
    if (settings::kHandItem <= 0)
        snprintf(h, hn, "0 = none; %d item(s) found%s", count, count ? "" : " (select one to scan)");
    else if (!g_ownerHandle)
        snprintf(h, hn, "draw a weapon once (the owner's handle)");
    else if (g_b.scan.Running())
        snprintf(h, hn, "scanning the memory ...");
    else if (g_b.prop >= 0 && g_b.prop < static_cast<int>(g_props.size()))
    {
        const Prop& p = g_props[g_b.prop];
        const int m = FirstMesh(p);
        uint16_t fl = 0;
        uint32_t n84 = 0;
        if (m >= 0)
        {
            Read(p.c[m].at + 0x58, &fl);
            if (p.c[m].node)
                Read(p.c[m].node + 0x84, &n84);
        }
        snprintf(h, hn, "#%d of %d: bone %d %s, %08X, mesh %llX, %d comps, flags %04X, %s%s%s", g_b.num, count, p.bone, BoneLabel(p), p.hash,
                 static_cast<unsigned long long>(MeshId(p)), p.nComps, fl, (n84 & 0x80000000u) ? "in range" : "not in range", g_b.show.Empty() ? "" : ", shown by us",
                 p.gone ? ", GONE" : "");
    }
    else
        snprintf(h, hn, "%d item(s)", count);
}

void Teardown()
{
    if (g_w.phase != kOff)
        Disarm("turned off", true);
    RestoreBrowser("turned off");
    EndFront("turned off");
    EndTest("turned off");
    // (PHONE SCREEN, 2026-12-23; 2026-12-23 later, review PHONE 4: turned off while the game holds the phone -- the hold still followed
    // and nothing called until it gives it back, then our show hidden by our call: Step keeps running meanwhile, Wanted)
    PhoneTrack(Now());
    PhoneHideUnlessGame("turned off");
    snprintf(settings::gPhoneScreenNote, sizeof(settings::gPhoneScreenNote), "off");
    g_b.num = 0;
    g_b.prop = -1;
    g_b.method = -1;
    ClearDrive();
    FlushWatchFile();
}
// A new player entity or owner: every write forgotten unwritten (the objects may be freed), the lists start again.
void ResetForPlayer(uintptr_t entity, uintptr_t owner)
{
    if (g_entity || g_owner)
        Line("phone watch: a new player entity / owner (%p / %p, was %p / %p): its writes and traces forgotten unwritten, the links listed again",
             reinterpret_cast<void*>(entity), reinterpret_cast<void*>(owner), reinterpret_cast<void*>(g_entity), reinterpret_cast<void*>(g_owner));
    g_w.job.Cancel();
    g_w.wholeJob.Cancel();
    ForgetTrace();
    if (g_w.phase != kOff)
    {
        g_w.phase = kOff;
        g_w.lastClose = Now();
        FlushWatchFile();
    }
    g_w.candidate = -1;
    // (2026-12-23, PHONE WATCH V2: its file written, the arm dropped; its learnt fields -- offsets on the phone's objects, the
    // pointers read again at each write -- are kept for the next phone)
    V2Finish("a new player entity / owner", Now());
    g_v2.pending = false;
    g_b.show = WriteSet{};
    g_t.ws = WriteSet{};
    g_t = TestRun{};
    g_b.front = false;
    g_ps = PhoneScreen{}; // (PHONE SCREEN, 2026-12-23: its writes forgotten unwritten, the phone looked for again after the new scan)
    // (2026-12-23, PHONE: GAME'S OWN SHOW: a new player / level -- our SetHidden show forgotten WITHOUT a call, the old entity may be freed;
    // 2026-12-23 later: GameCalls forgets it at the next frame callback -- this Step publishes the wish, whichever way it returns)
    PcForget("a new player entity / owner");
    settings::gPhoneScreenUp = false;
    ClearDrive();
    g_b.items.clear();
    g_b.sorted = false;
    g_b.propsSeen = 0;
    g_b.num = 0;
    g_b.prop = -1;
    g_b.method = -1;
    g_b.scannedFor = 0;
    g_b.scannedAt = 0; // (2026-12-23 review phone[5]: the new player's phone is looked for only after its own scan)
    g_b.scan.Cancel();
    g_b.scan = JobHandle{};
    g_learnt = Learnt{};
    ++g_learntGen;
    g_props.clear();
    g_linkIndex.clear();
    g_objs.clear();
    g_objAt.clear();
    g_ptrToProp.clear();
    {
        std::lock_guard<std::mutex> lock(g_scanMutex);
        g_scanOut.clear();
        g_regions.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        g_slotPropCalls.clear();
        g_slotPropShow.clear();
        g_slotPropSlots.clear();
        g_slotShowArg.clear();
        g_slotHide.clear(); // (2026-12-23 review: keyed by prop index)
    }
    settings::gHandItemCount = 0;
    g_entity = entity;
    g_owner = owner;
    g_ownerHandle = 0;
}

std::atomic<bool> g_busy{false};

} // namespace

// ================================================================ the interface (phonewatch.h)
void OnProcessExit() { V2Exit(); } // (2026-12-23, PHONE WATCH V2 ENDS: DllMain's process detach)
// (2026-12-23: and the PHONE SCREEN -- on by default, so this runs every frame with it: the inventory scan once per owner handle;
// 2026-12-23 review phone[5]: and only once the phone is needed -- PhoneScanWanted)
bool Wanted()
{
    // (2026-12-23 later, review PHONE 4: and while anything of our game-call show is in force -- or a left-over show still to hide --
    // or the game holds the phone: the step runs on until it is withdrawn, even with the phone screen turned off)
    return settings::kPhoneWatch || settings::kHandItem != 0 || settings::PhoneButtonsPending() || g_busy.load(std::memory_order_relaxed) ||
           (settings::kPhoneScreen && settings::kVrHud && settings::kVrHudWrist) || g_v2On.load(std::memory_order_relaxed) ||
           g_pcHold.load(std::memory_order_relaxed) || g_psOwns.load(std::memory_order_relaxed);
}

void Step(const GameCtx& c)
{
    const unsigned long long now = Now();
    const unsigned buttons = settings::ConsumePhoneButtons();
    if (c.entity != g_entity || (c.owner && g_owner && c.owner != g_owner))
        ResetForPlayer(c.entity, c.owner);
    if (c.owner && !g_owner)
        g_owner = c.owner;
    g_ctx = c;
    if (c.ownerHandle && c.ownerHandle != g_ownerHandle)
        g_ownerHandle = c.ownerHandle;
    g_playerHandle = c.playerHandle;
    if (g_owner)
        ReadSkeleton(g_owner);
    V2Button(now, buttons); // (PHONE WATCH V2, 2026-12-23)
    const bool on = settings::kPhoneWatch || settings::kHandItem != 0 || (settings::kPhoneScreen && settings::kVrHud && settings::kVrHudWrist) || // (+ PHONE SCREEN)
                    g_v2.on || g_v2.pending;                                                                                                 // (+ PHONE WATCH V2)
    if (!on)
    {
        if (buttons & (settings::kPhoneBtnT1 | settings::kPhoneBtnT2 | settings::kPhoneBtnT3 | settings::kPhoneBtnT4 | settings::kPhoneBtnArm))
            Line("phone watch: the button needs the phone watch on or a hand item selected");
        Teardown();
        ListStep(now, buttons);
        g_bonesOn.store(false);
        g_busy.store(g_b.listPending);
        Notes(now);
        PcPublish(); // (2026-12-23 later: Teardown's wish for the game-call side)
        return;
    }
    if (!g_entity)
    {
        // (2026-12-23, PHONE: GAME'S OWN SHOW: no player body (a level loading, a death) -- our show forgotten WITHOUT a call: the phone
        // entity may be freed with it; nothing is ever called on it from here. 2026-12-23 later: GameCalls forgets, logging it)
        if (g_pcHold.load(std::memory_order_relaxed) || g_ps.gameOwns || g_ps.want != kPcNone)
            PcForget("no player body");
        PcWant(kPcNone, "no player body"); // (and no earlier wish left standing: nothing called on the old entity)
        g_ps.gameOwns = false;
        settings::gPhoneScreenUp = false;
        Notes(now);
        g_busy.store(true);
        PcPublish();
        return; // (no player body now: loading, dead -- nothing read)
    }
    WatchStep(now, buttons);
    Inventory(now, PhoneScanWanted(), PhoneDiagnostic()); // (2026-12-23 review phone[5]: the whole-memory scan only once the phone is needed; gentle unless a diagnostic waits)
    BuildItems(); // (the browser's count follows every scan's links, selected or not: the selector wraps at it)
    PhoneYieldFirst(buttons); // (2026-12-23 review phone[2]: the phone screen's fields put back before the browser / a test builds)
    BrowserStep(now);
    TestStep(now, buttons);
    V2Step(now);          // (PHONE WATCH V2, 2026-12-23: before the phone screen -- it yields while armed)
    PhoneScreenStep(now); // (PHONE SCREEN, 2026-12-23: after the browser / tests -- it yields to them)
    PcPublish();          // (2026-12-23 later, review PHONE 5: the frame's wish; GameCalls makes the calls after FrameUpdate)
    ListStep(now, buttons);
    // The bones the callback reports: the hands, forearms, head, the test's / the selected item's link bone, T4's spare.
    const bool bones = g_w.phase != kOff || g_t.which || g_b.front || (g_b.prop >= 0);
    if (bones)
    {
        int a = -1, b = -1;
        if (g_t.which && g_t.prop >= 0)
        {
            a = g_t.bone;
            b = g_t.spare;
        }
        else if (g_b.prop >= 0 && g_b.prop < static_cast<int>(g_props.size()))
            a = BoneOf(g_props[g_b.prop]);
        WantBones(a, b);
    }
    g_bonesOn.store(bones);
    // The file: whatever was logged outside an arm goes out every 20 s (and at each disarm).
    static unsigned long long nextFlush = 0;
    if (g_w.phase == kOff && now >= nextFlush)
    {
        nextFlush = now + 20000;
        FlushWatchFile();
    }
    Notes(now);
    g_busy.store(true);
}

// (2026-12-23 later, review PHONE 5) THE PHONE'S GAME CALLS, deferred: stereo.cpp HookSlot10 right after FrameUpdate returned (the game's
// own frame callback: the game thread, stereo's g_stateMutex and g_ikMutex released, no lock of ours held -- review F1's house rule,
// as hudsrc::GameCalls), never the Present path. Takes Step's latest wish (g_pcMutex for one copy, released before anything is
// called), forgets / withdraws / shows as it says, and publishes what is in force for the next Step. Idle: one atomic exchange.
void GameCalls()
{
    if (game::InPresent())
        return;
    if (!g_pcPending.exchange(false, std::memory_order_acq_rel))
        return;
    PcReq r;
    {
        std::lock_guard<std::mutex> lock(g_pcMutex);
        r = g_pcReq;
    }
    // a new player / level, no body: forgotten WITHOUT a call (the entity may be freed)
    if (r.forgetGen != g_pcs.forgetGen)
    {
        if (g_pcs.ours || g_pcs.bit16 || g_pcs.leftover)
            PS_CALL_LOG("phone screen: %s -- our SetHidden show forgotten, nothing called", r.forgetWhy);
        g_pcs = PcState{};
        g_pcs.forgetGen = r.forgetGen;
        g_pcs.takeGen = r.takeGen;
        g_pcs.doneGen = r.doneGen;
        g_pcs.reshowSeq = r.reshowSeq;
    }
    // another phone named (or none): what is in force on the old one withdrawn first (re-validated live; no longer it: forgotten)
    int res = 1;
    if ((g_pcs.ours || g_pcs.bit16 || g_pcs.leftover) && !PcSame(g_pcs.id, r.id))
        res = PcHide("the phone screen's phone changed", r.gunEnt);
    if (res != 0)
    {
        if (!g_pcs.ours && !g_pcs.bit16 && !g_pcs.leftover)
            g_pcs.id = r.id;
        const bool same = PcSame(g_pcs.id, r.id);
        if (r.takeGen != g_pcs.takeGen)
        {
            g_pcs.takeGen = r.takeGen;
            if (g_pcs.ours || g_pcs.bit16)
                g_pcs.stale = true; // (the game had it: our show's bits read again before the next show)
        }
        if (r.doneGen != g_pcs.doneGen)
        {
            g_pcs.doneGen = r.doneGen;
            if (same && r.id.ent)
                g_pcs.leftover = true; // (its own show may be left over: the next hide hides a shown phone)
            if (g_pcs.ours)
                g_pcs.stale = true;
        }
        if (r.reshowSeq != g_pcs.reshowSeq)
        {
            g_pcs.reshowSeq = r.reshowSeq;
            if (g_pcs.ours)
                g_pcs.stale = true; // (the game hid it by itself: shown again where a bit needs it)
        }
        if (same && r.want == kPcShown && r.id.ent)
            res = PcShow(r.why, r.gunEnt);
        else if (same && r.want == kPcHidden)
            res = PcHide(r.why, r.gunEnt);
    }
    if (res == 0)
        g_pcPending.store(true, std::memory_order_release); // (not now: tried again at the next frame callback, a new wish or not)
    g_pcOurs.store(g_pcs.ours && !g_pcs.stale, std::memory_order_relaxed);
    g_pcInForce.store(g_pcs.ours || g_pcs.bit16, std::memory_order_relaxed);
    g_pcHold.store(g_pcs.ours || g_pcs.bit16 || g_pcs.leftover, std::memory_order_relaxed);
}

bool WantsPrompts() { return settings::kPhoneWatch; }

void NotePrompt(const char* verb, uint32_t id)
{
    if (!verb || !*verb || !settings::kPhoneWatch)
        return;
    char up[64];
    size_t i = 0;
    for (; verb[i] && i + 1 < sizeof(up); ++i)
        up[i] = static_cast<char>(toupper(static_cast<unsigned char>(verb[i])));
    up[i] = 0;
    if (!strstr(up, "INVESTIGATE"))
        return;
    g_promptAt.store(Now());
    g_promptId.store(id);
}

bool DriveActive() { return g_driveOn.load(std::memory_order_relaxed); }

bool DriveWanted(DriveReq* out)
{
    if (!g_driveOn.load(std::memory_order_relaxed))
        return false;
    std::lock_guard<std::mutex> lock(g_driveMutex);
    *out = g_driveReq;
    return out->mode != kDriveNone && out->bone > 0;
}

int BonesWanted(int out[kBoneSlots])
{
    if (!g_bonesOn.load(std::memory_order_relaxed))
        return 0;
    std::lock_guard<std::mutex> lock(g_bonesMutex);
    memcpy(out, g_boneWant, sizeof(g_boneWant));
    return kBoneSlots;
}

void SetBones(const int* bones, const double (*world)[3], int n)
{
    std::lock_guard<std::mutex> lock(g_bonesMutex);
    for (int i = 0; i < kBoneSlots; ++i)
    {
        const bool ok = i < n && bones[i] >= 0 && bones[i] == g_boneWant[i];
        g_boneOk[i] = ok;
        if (ok)
            memcpy(g_boneWorld[i], world[i], sizeof(g_boneWorld[i]));
    }
    g_boneTick = Now();
}

void DriveMeasured(unsigned long long id, double nodeToTargetM, bool held)
{
    std::lock_guard<std::mutex> lock(g_driveMutex);
    if (id != g_driveRes.id)
        return;
    ++g_driveRes.frames;
    g_driveRes.held += held ? 1 : 0;
    if (nodeToTargetM >= 0.0)
    {
        g_driveRes.distSum += nodeToTargetM;
        ++g_driveRes.distN;
        g_driveRes.distLast = nodeToTargetM;
    }
}

bool SlotHookOn() { return g_slotOn.load(std::memory_order_relaxed); }

void SlotCall(uintptr_t self, uint32_t slot, uintptr_t orig, uintptr_t ret, uintptr_t arg)
{
    if (!g_slotOn.load(std::memory_order_relaxed))
        return;
    const unsigned long long now = Now();
    const unsigned long long win = g_slotWinAt.load(std::memory_order_relaxed);
    const bool inWin = win && now >= win;
    char label[64];
    int prop = -1, kind = 0;
    long long ms = 0;
    bool stack = false;
    const bool hide = slot == kHideSlot; // (2026-12-23 review: every vt+0x210 walked + checked for the follow-up, logged or not)
    uintptr_t objLink = 0, objEnt = 0;
    uint32_t objHash0 = 0;
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        const auto it = g_slotObjs.find(self);
        if (it == g_slotObjs.end())
            return;
        prop = it->second.prop;
        memcpy(label, it->second.label, sizeof(label));
        objLink = it->second.link;
        objEnt = it->second.ent;
        objHash0 = it->second.hash0;
        SlotSeen& s = g_slotSeen[(static_cast<uint64_t>(self) << 16) ^ slot];
        if (inWin)
        {
            const unsigned wid = g_slotWinId.load(std::memory_order_relaxed);
            if (s.winId != wid)
            {
                // (a slot quiet in the 1.5 s before the window: every call of it logged, 8 at most)
                s.winId = wid;
                s.quiet = !s.calls || s.last + 1500 < win;
                s.winLogs = 0;
                if (s.quiet && prop >= 0 && prop < static_cast<int>(g_slotPropCalls.size()))
                {
                    ++g_slotPropCalls[prop];
                    if (g_slotPropSlots[prop].size() < 200)
                    {
                        char t[32];
                        snprintf(t, sizeof(t), "%svt+0x%X", g_slotPropSlots[prop].empty() ? "" : " ", slot);
                        g_slotPropSlots[prop] += t;
                    }
                }
            }
            if (slot == kShowSlot && prop >= 0 && prop < static_cast<int>(g_slotPropShow.size()))
            {
                ++g_slotPropShow[prop];
                g_slotShowArg[prop] = static_cast<int>(arg & 0xFF);
            }
            // (2026-12-23, INVESTIGATE PHONE TRACE: vt+0x210 -- SetHidden's publish -- always, with its stack, like the show slot)
            if ((s.quiet || slot == kShowSlot || slot == kHideSlot) && s.winLogs < 8 && g_slotWinLogs < kSlotWinLines)
            {
                ++s.winLogs;
                ++g_slotWinLogs;
                kind = 2;
                stack = slot == kShowSlot || slot == kHideSlot || s.winLogs == 1;
                ms = static_cast<long long>(now - win);
            }
        }
        else if (!s.calls && g_slotFirstLogs < kSlotFirstLines)
        {
            ++g_slotFirstLogs;
            kind = 1;
            ms = static_cast<long long>(now - g_slotArmAt.load(std::memory_order_relaxed));
            stack = slot == kShowSlot || slot == kHideSlot; // (2026-12-23, INVESTIGATE PHONE TRACE)
        }
        ++s.calls;
        s.last = now;
    }
    if (!kind && !hide)
        return;
    char from[48];
    if (ret >= Base() && ret < ImageEnd())
        snprintf(from, sizeof(from), "GRB.exe+%llX", Rva(ret));
    else
        snprintf(from, sizeof(from), "%p", reinterpret_cast<void*>(ret));
    char st[600];
    st[0] = 0;
    bool propEvent = false; // (2026-12-23, INVESTIGATE PHONE TRACE: a frame inside the hold-prop event 0x45 callback)
    if (stack || hide)
    {
        uintptr_t frames[24];
        const int nf = game::PwRtWalk(frames, 24);
        size_t u = 0;
        int shown = 0;
        for (int i = 0; i < nf; ++i)
        {
            if (frames[i] < Base() || frames[i] >= ImageEnd())
                continue; // (our own frames and the stub)
            const unsigned long long r = Rva(frames[i]);
            propEvent |= r >= game::HostRva(kPropEventCbLo) && r <= game::HostRva(kPropEventCbHi);
            if (shown >= 10 || u + 40 >= sizeof(st))
                continue; // (shown: 10; the callback looked for in all)
            const int w = snprintf(st + u, sizeof(st) - u, "%sGRB.exe+%llX", shown ? " <- " : "; stack ", r);
            u = w > 0 ? std::min(sizeof(st) - 1, u + static_cast<size_t>(w)) : u;
            ++shown;
        }
    }
    // (2026-12-23 review) vt+0x210 follow-up. The callback's tagged vt+0x210 is 11BB590's bit-16 publish (its argument is still
    // hidden = 1 -- SetHidden hasn't run): it only says the callback ran. The NEXT vt+0x210 on the same prop in the same frame (same
    // thread, within 16 ms) is SetHidden's publish, reached by a tail jump (callback frame gone): the real show (0) / hide (1).
    // Bit 16 already 0 -> no tagged call: the first vt+0x210 argument change while the prop's link moved (the callback re-links
    // before both publishes) is the likely show / hide.
    int follow = 0; // 1 the real show / hide after a tagged call, 2 likely (link moved, no tagged call)
    uint32_t hashWas = 0, hashNow = 0;
    if (hide && prop >= 0)
    {
        uintptr_t back = 0;
        const bool linkOk = objLink && Read(objLink, &back) && back == objEnt && Read(objLink + 0x20, &hashNow);
        const unsigned long tid = GetCurrentThreadId();
        const int a = static_cast<int>(arg & 0xFF);
        std::lock_guard<std::mutex> lock(g_slotMutex);
        SlotHide& h = g_slotHide[prop];
        if (!h.hashKnown)
        {
            h.hashKnown = true;
            h.hash = objHash0;
        }
        hashWas = h.hash;
        if (propEvent)
        {
            h.cbAt = now;
            h.cbTid = tid;
        }
        else if (h.cbAt && h.cbTid == tid && now - h.cbAt <= 16)
        {
            follow = 1;
            h.cbAt = 0;
        }
        else if (linkOk && hashNow != h.hash && a != h.arg)
            follow = 2;
        if (h.cbAt && now - h.cbAt > 16)
            h.cbAt = 0;
        if (linkOk)
            h.hash = hashNow;
        h.arg = a;
        if (!kind && (propEvent || follow))
        {
            if (g_slotHideLines >= 100)
                return;
            ++g_slotHideLines;
            kind = 3;
            const unsigned long long win = g_slotWinAt.load(std::memory_order_relaxed);
            ms = static_cast<long long>(now - (win && now >= win ? win : g_slotArmAt.load(std::memory_order_relaxed)));
        }
    }
    if (!kind)
        return;
    char tail[200];
    tail[0] = 0;
    if (follow == 1)
        snprintf(tail, sizeof(tail), " -- THE REAL %s: SetHidden(e, %d) right after the hold-prop event callback's bit-16 publish (same frame)",
                 (arg & 0xFF) ? "HIDE" : "SHOW", static_cast<int>(arg & 0xFF));
    else if (follow == 2)
        snprintf(tail, sizeof(tail), " -- LIKELY THE %s: no callback-tagged call, the first argument change while its link moved (bone hash %08X -> %08X)",
                 (arg & 0xFF) ? "HIDE" : "SHOW", hashWas, hashNow);
    else if (propEvent)
        snprintf(tail, sizeof(tail), "%s", slot == kHideSlot
                                               ? " -- FROM THE HOLD-PROP EVENT CALLBACK GRB.exe+22E48E0: the event callback ran (bit-16 publish; the next vt+0x210 is the show / hide)"
                                               : " -- FROM THE HOLD-PROP EVENT CALLBACK GRB.exe+22E48E0 (animation event 0x45)");
    Line("phone watch: +%lld ms slot call #%d %s vt+0x%X arg %llX from %s%s (GRB.exe+%llX; %s)%s", ms, prop, label, slot, static_cast<unsigned long long>(arg), from, st,
         Rva(orig), kind == 1 ? "its first call since traced, armed" : kind == 3 ? "the vt+0x210 follow-up" : "in the window", tail);
}

} // namespace bpvr::phonewatch
