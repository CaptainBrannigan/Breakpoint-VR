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
using game::Read;
using game::ReadBytes;
using game::WriteBytes;

constexpr uintptr_t kEntityVt = 0x46A1368, kMeshVt = 0x45E2BD0, kPairVt = 0x468AF20, kOwnerVt = 0x4645E28, kClipVt = 0x4646950;
constexpr uint32_t kNoiseClasses[] = {0x4845940, 0x4A39150, 0x4A39D90, 0x4A3A670}; // (ACTION WATCH's Noise kind)
constexpr unsigned short kPadX = 0x4000;
constexpr uint32_t kShowSlot = 0x1E8; // the mesh component's show / hide (GRB.exe+602A30)
constexpr uintptr_t kInputMgrGlobal = 0x5A67238;
constexpr int kMaxProps = 256, kMaxComps = 10;
constexpr unsigned long long kScanTimeoutMs = 9000, kLearnMs = 2000, kArmTimeoutMs = 60000, kWinMaxMs = 15000, kWinNoActionMs = 8000,
                             kAfterMs = 3000, kMidMs = 1500, kFastMs = 2000, kWholeAtMs = 1000, kTestMs = 3000, kCooldownMs = 3000,
                             kReportMs = 1000, kPosMs = 100;
constexpr int kPerDword = 8, kWinLines = 400, kPreLines = 100, kSlotFirstLines = 300, kSlotWinLines = 400, kPosLines = 300,
              kSessionLines = 8000;
constexpr size_t kFastBudget = static_cast<size_t>(96) << 20; // bytes of link regions in one fast pass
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
    int triedRewrites[5] = {}, triedFrames[5] = {}, triedWrites[5] = {};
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
    if (p.gone || !LinkValid(p) || GameVt(p.ent) != Base() + kEntityVt)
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
        if (k.vt == Base() + kMeshVt)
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
        else if (k.vt == Base() + kPairVt)
            Read(c + 0x38, &k.next);
        p.c[p.nComps++] = k;
    }
}
int FirstMesh(const Prop& p)
{
    for (int k = 0; k < p.nComps; ++k)
        if (p.c[k].vt == Base() + kMeshVt)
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
    return c.vt == b + kMeshVt ? "mesh" : c.vt == b + kPairVt ? "468AF20" : c.vt == b + kOwnerVt ? "owner" : c.vt == b + kClipVt ? "clip" : "comp";
}
std::string CompList(const Prop& p)
{
    std::string s;
    for (int k = 0; k < p.nComps; ++k)
    {
        char t[48];
        if (p.c[k].vt == Base() + kMeshVt)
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
};
struct JobHandle
{
    std::shared_ptr<std::atomic<bool>> done, cancel;
    unsigned long long started = 0;
    bool Running() const { return done && !done->load(); }
    bool Finished() const { return done && done->load(); }
    void Cancel()
    {
        if (cancel)
            cancel->store(true);
    }
};
std::mutex g_scanMutex;
std::vector<Hit> g_scanOut;                    // found, not taken yet (under g_scanMutex)
std::vector<std::pair<Region, int>> g_regions; // where links were found, how many (under g_scanMutex)
std::atomic<unsigned long long> g_lastWholeMs{0};
void Publish(std::vector<Hit>& out);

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
    out.clear();
}
// (2026-12-19 review: the window's whole-memory pass ran inside the fast passes' loop and blocked it for its 2-3.5 s -- the fast
// passes covered only 0-1 s. It is a job of its own now (startAt +1 s), so the link regions are read every ~5 ms to +2 s.)
void ScanThread(Job j)
{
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
            PassWhole(j, buf, seen, out);
            if (!j.cancel->load(std::memory_order_relaxed))
                g_lastWholeMs.store(Now() - t0);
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
JobHandle StartJob(bool whole, std::vector<Region> regions, unsigned long long fastMs, unsigned long long delayMs)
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
    JobHandle h;
    h.done = j.done;
    h.cancel = j.cancel;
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
};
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
        if (c.vt == Base() + kMeshVt)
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
        if (lo >= hi || !q.wrote || !ReadN(q.addr, q.size, &qc) || (qc & q.mask) != q.want)
            continue;
        for (uintptr_t b = lo; b < hi; ++b)
        {
            const unsigned rs = static_cast<unsigned>(b - addr) * 8u, qs = static_cast<unsigned>(b - q.addr) * 8u;
            const uint64_t m = ((q.mask >> qs) & 0xFFull) << rs;
            v = (v & ~m) | ((((q.orig >> qs) & 0xFFull) << rs) & m);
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
    r.ent = s.ent && GameVt(s.ent) == Base() + kEntityVt && Read(s.ent + 0x10, &l) && HeapPtr(l) && Read(l, &back) && back == s.ent && Read(l + 0x08, &type) &&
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
// Each frame: our value where it isn't (a later rewrite by the game counted). Records no longer reachable are skipped.
void Apply(WriteSet& s, unsigned long long now)
{
    ++s.frames;
    const Reach reach = ReachOf(s);
    for (WRec& r : s.w)
    {
        uint64_t cur = 0;
        if (!Reachable(s, r, reach) || !ReadN(r.addr, r.size, &cur) || (cur & r.mask) == r.want)
            continue;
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
        if (!r.wrote || !Reachable(s, r, reach) || !ReadN(r.addr, r.size, &cur))
            continue;
        if ((cur & r.mask) == r.want && WriteN(r.addr, r.size, (cur & ~r.mask) | (r.orig & r.mask)))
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
            const bool mesh = c.vt == Base() + kMeshVt;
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
                      g_driveReq.anchor == r.anchor && g_driveReq.anchor2 == r.anchor2 && !memcmp(g_driveReq.off, r.off, sizeof(r.off));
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
        if (c.vt == Base() + kOwnerVt || c.vt == Base() + kClipVt)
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
            if (c.vt == Base() + kMeshVt)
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
            if (GameVt(h.ent) != Base() + kEntityVt)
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
        if (p.c[k].vt == Base() + kPairVt)
        {
            next = p.c[k].next;
            break;
        }
    int meshes = 0;
    for (int k = 0; k < p.nComps; ++k)
        meshes += p.c[k].vt == Base() + kMeshVt;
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
    if (!Read(Base() + kInputMgrGlobal, &mgr) || !mgr || !ReadBytes(mgr + 0x634, on, sizeof(on)))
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
        else if (obj && GameVt(obj) == Base() + kEntityVt)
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
        if (vt == Base() + kMeshVt && Read(c + 0x38, &rec) && rec)
            Read(rec + 0x10, &id);
        Line("phone watch: +%lld ms NEW player piece %p vt GRB.exe+%llX mesh id %llX bones%s", static_cast<long long>(now - (g_w.winOpen ? g_w.winOpen : g_w.armAt)),
             reinterpret_cast<void*>(c), Rva(vt), static_cast<unsigned long long>(id), vt == Base() + kMeshVt ? PieceBones(c).c_str() : " (not a mesh)");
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
        const bool linked = LinkValid(p) && GameVt(p.ent) == Base() + kEntityVt;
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
void Inventory(unsigned long long now)
{
    if (g_ownerHandle && g_b.scannedFor != g_ownerHandle && !g_b.scan.Running() && g_w.phase == kOff)
    {
        g_b.scan = StartJob(true, {}, 0, 0);
        g_b.scannedFor = g_ownerHandle;
        Line("hand items: scanning the memory for the links to the owner (a few seconds)");
    }
    TakeScan(now);
    if (g_b.scan.Finished())
    {
        g_b.scan = JobHandle{};
        g_b.scannedAt = now;
        for (Prop& p : g_props)
            if (!p.gone && !LinkValid(p))
                p.gone = true;
        Line("hand items: the scan found %zu link(s) (%llu ms for the whole memory)", g_props.size(), g_lastWholeMs.load());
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
        if (p.c[k].vt != Base() + kMeshVt)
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
            if (p.c[k].vt == Base() + kMeshVt && p.c[k].node)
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
            if (p.c[k].vt == Base() + kMeshVt)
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
            Line("hand item %d: %s put back (%d field(s); %s)", g_b.num, settings::kHandItemShowNames[std::clamp(g_b.method, 0, 4)], back, why);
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
        const bool entOk = LinkValid(p) && GameVt(p.ent) == Base() + kEntityVt;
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
    const int method = std::clamp(settings::kHandItemShow, 0, 4);
    if (method == 4 && g_b.method == 4 && g_b.learntGen != g_learntGen)
    {
        RestoreBrowser("a new field was learnt"); // (built again below -- 2026-12-19 review)
        g_b.method = -1;
    }
    if (method != g_b.method)
    {
        RestoreBrowser("the method changed");
        g_b.method = live || !method ? method : -1; // (not live: built once it is)
        g_b.reported = false;
        if (method && live)
        {
            g_b.learntGen = g_learntGen;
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
            if (c.vt == Base() + kMeshVt)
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
            else if (c.vt == Base() + kPairVt)
                add("  [%d] %p GRB.exe+%llX, its +0x38 (another prop entity?) %p", k, reinterpret_cast<void*>(c.at), Rva(c.vt), reinterpret_cast<void*>(c.next));
            else
                add("  [%d] %p GRB.exe+%llX", k, reinterpret_cast<void*>(c.at), Rva(c.vt));
        }
        if (p.tried)
            for (int m = 1; m <= 4; ++m)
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
    g_b.show = WriteSet{};
    g_t.ws = WriteSet{};
    g_t = TestRun{};
    g_b.front = false;
    ClearDrive();
    g_b.items.clear();
    g_b.sorted = false;
    g_b.propsSeen = 0;
    g_b.num = 0;
    g_b.prop = -1;
    g_b.method = -1;
    g_b.scannedFor = 0;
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
    }
    settings::gHandItemCount = 0;
    g_entity = entity;
    g_owner = owner;
    g_ownerHandle = 0;
}

std::atomic<bool> g_busy{false};

} // namespace

// ================================================================ the interface (phonewatch.h)
bool Wanted() { return settings::kPhoneWatch || settings::kHandItem != 0 || settings::PhoneButtonsPending() || g_busy.load(std::memory_order_relaxed); }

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
    const bool on = settings::kPhoneWatch || settings::kHandItem != 0;
    if (!on)
    {
        if (buttons & (settings::kPhoneBtnT1 | settings::kPhoneBtnT2 | settings::kPhoneBtnT3 | settings::kPhoneBtnT4 | settings::kPhoneBtnArm))
            Line("phone watch: the button needs the phone watch on or a hand item selected");
        Teardown();
        ListStep(now, buttons);
        g_bonesOn.store(false);
        g_busy.store(g_b.listPending);
        Notes(now);
        return;
    }
    if (!g_entity)
    {
        Notes(now);
        g_busy.store(true);
        return; // (no player body now: loading, dead -- nothing read)
    }
    WatchStep(now, buttons);
    Inventory(now);
    BuildItems(); // (the browser's count follows every scan's links, selected or not: the selector wraps at it)
    BrowserStep(now);
    TestStep(now, buttons);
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
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        const auto it = g_slotObjs.find(self);
        if (it == g_slotObjs.end())
            return;
        prop = it->second.prop;
        memcpy(label, it->second.label, sizeof(label));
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
            if ((s.quiet || slot == kShowSlot) && s.winLogs < 8 && g_slotWinLogs < kSlotWinLines)
            {
                ++s.winLogs;
                ++g_slotWinLogs;
                kind = 2;
                stack = slot == kShowSlot || s.winLogs == 1;
                ms = static_cast<long long>(now - win);
            }
        }
        else if (!s.calls && g_slotFirstLogs < kSlotFirstLines)
        {
            ++g_slotFirstLogs;
            kind = 1;
            ms = static_cast<long long>(now - g_slotArmAt.load(std::memory_order_relaxed));
            stack = slot == kShowSlot;
        }
        ++s.calls;
        s.last = now;
    }
    if (!kind)
        return;
    char from[48];
    if (ret >= Base() && ret < ImageEnd())
        snprintf(from, sizeof(from), "GRB.exe+%llX", Rva(ret));
    else
        snprintf(from, sizeof(from), "%p", reinterpret_cast<void*>(ret));
    char st[600];
    st[0] = 0;
    if (stack)
    {
        uintptr_t frames[24];
        const int nf = game::PwRtWalk(frames, 24);
        size_t u = 0;
        int shown = 0;
        for (int i = 0; i < nf && shown < 10 && u + 40 < sizeof(st); ++i)
        {
            if (frames[i] < Base() || frames[i] >= ImageEnd())
                continue; // (our own frames and the stub)
            const int w = snprintf(st + u, sizeof(st) - u, "%sGRB.exe+%llX", shown ? " <- " : "; stack ", Rva(frames[i]));
            u = w > 0 ? std::min(sizeof(st) - 1, u + static_cast<size_t>(w)) : u;
            ++shown;
        }
    }
    Line("phone watch: +%lld ms slot call #%d %s vt+0x%X arg %llX from %s%s (GRB.exe+%llX; %s)", ms, prop, label, slot, static_cast<unsigned long long>(arg), from, st,
         Rva(orig), kind == 1 ? "its first call since traced, armed" : "in the window");
}

} // namespace bpvr::phonewatch
