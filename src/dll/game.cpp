#include "game.h"
#include "hooks.h"
#include "hudeye.h"

#include "log.h"
#include "settings.h"
#include "slotview.h"
#include "stereo.h"
#include "vehicle.h"
#include "nvg.h"
#include "vr_input.h"

#include <windows.h>
#include <intrin.h>
#include <map>
#include <set>
#include <string>

#include <algorithm>
#include <cctype>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bpvr::game {

uintptr_t Base()
{
    static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    return base;
}

bool ReadBytes(uintptr_t address, void* out, size_t size)
{
    if (address < 0x10000)
        return false;
    __try
    {
        memcpy(out, reinterpret_cast<const void*>(address), size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool WriteBytes(uintptr_t address, const void* data, size_t size)
{
    if (address < 0x10000)
        return false;
    __try
    {
        memcpy(reinterpret_cast<void*>(address), data, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool VerifyBuild()
{
    // First bytes of each function in the analysed dump (Scylla, SizeOfImage 0x2038E000).
    struct Signature
    {
        const char* name;
        uintptr_t rva;
        unsigned char bytes[8];
    };
    static const Signature kSignatures[] = {
        {"view type info", kViewTypeInfo, {0x48, 0x8B, 0x05, 0xB1, 0x00, 0xB4, 0x04, 0xC3}},
        {"create object", kCreateObject, {0x40, 0x53, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x50}},
        {"AddView", kAddView, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83}},
        {"SetCamera", kSetCamera, {0x40, 0x53, 0x55, 0x56, 0x48, 0x83, 0xEC, 0x20}},
        {"UpdateMatrices", kUpdateMatrices, {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48}},
        {"return-false stub", kReturnFalseStub, {0x32, 0xC0, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}},
        {"output SetRect", kOutputSetRect, {0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83}},
        {"window-size read", 0x76C5F0, {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B}},
        {"GetGlobalBoneTransform core", kGlobalBoneTransform, {0x4C, 0x8B, 0xDC, 0x55, 0x56, 0x57, 0x48, 0x81}},
        {"GetGlobalPose", kAnimGetGlobalPose, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74}},
    };
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew);
    BPVR_LOG("GRB.exe base %p, SizeOfImage 0x%X (analysed build: 0x2038E000)", reinterpret_cast<void*>(Base()),
             nt->OptionalHeader.SizeOfImage);
    bool ok = true;
    for (const Signature& s : kSignatures)
    {
        unsigned char live[8] = {};
        bool read = ReadBytes(Base() + s.rva, live, sizeof(live));
        bool match = read && memcmp(live, s.bytes, sizeof(live)) == 0;
        if (!match)
        {
            BPVR_LOG("build check: %s at GRB.exe+%IX %s: %02X %02X %02X %02X %02X %02X %02X %02X", s.name, s.rva,
                     read ? "DIFFERS" : "unreadable", live[0], live[1], live[2], live[3], live[4], live[5], live[6], live[7]);
            ok = false;
        }
    }
    BPVR_LOG(ok ? "build check OK" : "build check FAILED: stereo stays off (input still works)");
    return ok;
}

GateInputs ReadGate()
{
    GateInputs g;
    const uintptr_t b = Base();
    uintptr_t camSys = 0, camMan = 0, playerMgr = 0, handle = 0;
    if (!Read(b + kCamSys, &camSys) || !Read(b + kCamMan, &camMan) || !Read(b + kPlayerMgr, &playerMgr) ||
        !Read(b + kMainOutput, &g.mainOutput))
        return g;
    g.valid = true;
    if (camMan)
        Read(camMan + 0x5C, &g.cameraMode);
    if (camSys)
        Read(camSys + 0x68, &g.mainView);
    // Handle: object pointer at +0, valid while the int at +0xC is negative (GetLocalPlayer, GRB.exe+282F9A0).
    if (playerMgr && Read(playerMgr + 0x298, &handle) && handle)
    {
        int flags = 0;
        uintptr_t object = 0;
        if (Read(handle + 0xC, &flags) && flags < 0 && Read(handle, &object))
            g.localPlayer = object;
    }
    if (g.mainOutput)
    {
        unsigned short count = 0;
        Read(g.mainOutput + kOutputCount, &count);
        g.viewCount = count;
    }
    return g;
}

bool IsPlayerCameraActive(const GateInputs& g)
{
    if (!g.valid || g.cameraMode != 3 || !g.localPlayer || !g.mainView || !g.mainOutput || g.viewCount < 1)
        return false;
    uintptr_t viewOutput = 0;
    return Read(g.mainView + kViewOutput, &viewOutput) && viewOutput == g.mainOutput;
}

// PLAYER IDENTITY (game.h; 2026-12-10, user: "ensure we have a consistent and reliable means of identifying our player so
// we can retrieve their camera. Both coop and restarting after a death may be a concern"). The player is the game's own
// LOCAL player: player manager [GRB.exe+5B5F4E8] +0x298 (GetLocalPlayer GRB.exe+282F9A0 reads the same handle), read
// fresh every frame by ReadGate -- in co-op the other players are in the manager's list (+0x288) but never in this handle,
// and after a death it points at the new body. The camera is the main view's (camera system +0x68), which only ever shows
// the local player. Everything keyed on the player re-finds itself from that pointer (the exact path keys on the
// animation owner, the skeleton search on the entity). This logs each change, with the player class's vtable (the
// player entity GRB.exe+46A1368; anything else = not a body) and the manager's list words, so a respawn / co-op log
// shows what happened.
namespace {
std::atomic<unsigned> g_playerGen{0};
}
unsigned PlayerGeneration() { return g_playerGen.load(std::memory_order_relaxed); }
void PlayerIdentityFrame(const GateInputs& g)
{
    static uintptr_t last = 0;
    if (!g.valid || g.localPlayer == last)
        return;
    const uintptr_t was = last;
    last = g.localPlayer;
    const unsigned gen = g_playerGen.fetch_add(1) + 1;
    uintptr_t vt = 0, mgr = 0;
    if (g.localPlayer)
        Read(g.localPlayer, &vt);
    uint64_t list[4] = {};
    if (Read(Base() + kPlayerMgr, &mgr) && mgr)
        ReadBytes(mgr + 0x288, list, sizeof(list));
    const bool body = vt == Base() + 0x46A1368;
    static int logs = 0;
    if (logs++ < 100)
        BPVR_LOG("player identity #%u: local player %p -> %p (%s; vtable GRB.exe+%llX%s); manager +0x288: %llX %llX %llX %llX", gen,
                 reinterpret_cast<void*>(was), reinterpret_cast<void*>(g.localPlayer),
                 !g.localPlayer ? "none (loading / dead / menu)" : !was ? "found" : "CHANGED (respawn / reload?)",
                 static_cast<unsigned long long>(vt >= Base() ? vt - Base() : vt), g.localPlayer && !body ? ", NOT the player class" : "",
                 static_cast<unsigned long long>(list[0]), static_cast<unsigned long long>(list[1]), static_cast<unsigned long long>(list[2]),
                 static_cast<unsigned long long>(list[3]));
}

uintptr_t CreateView()
{
    using TypeInfoFn = void* (*)();
    using CreateFn = void* (*)(void* owner, void* placement, void* typeInfo);
    void* typeInfo = reinterpret_cast<TypeInfoFn>(Base() + kViewTypeInfo)();
    if (!typeInfo)
        return 0;
    return reinterpret_cast<uintptr_t>(reinterpret_cast<CreateFn>(Base() + kCreateObject)(nullptr, nullptr, typeInfo));
}

void AddView(uintptr_t output, uintptr_t view)
{
    reinterpret_cast<void (*)(uintptr_t, uintptr_t)>(Base() + kAddView)(output, view);
}

void SetCamera(uintptr_t view, uintptr_t handleAddress)
{
    reinterpret_cast<void (*)(uintptr_t, uintptr_t)>(Base() + kSetCamera)(view, handleAddress);
}

void UpdateMatrices(uintptr_t view)
{
    reinterpret_cast<void (*)(uintptr_t)>(Base() + kUpdateMatrices)(view);
}

namespace {

const char* ModuleOffset(uintptr_t address, char* buf, size_t size)
{
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew);
    if (address >= Base() && address < Base() + nt->OptionalHeader.SizeOfImage)
        snprintf(buf, size, "GRB.exe+%IX", address - Base());
    else
        snprintf(buf, size, "%p", reinterpret_cast<void*>(address));
    return buf;
}

// ==== SKELETON SEARCH (2026-11-24, second version) ====
// The first version took the pose whose ORIGIN was nearest the player. Live, every pose in the player's components
// had origin 0 -- they are global poses (flags bit 26), whose bones are world positions -- so it found nothing, and the
// memory scan then took a 62-bone pose whose origin moved around 0.85-1.47 m from the standing player (most likely the
// held weapon). It also ran on the game thread: ~0.4 s per search, the "loading" blips in that log.
// Now: the background thread collects pose-shaped objects within two pointer levels of the player's components, works
// out every bone's world position the way GetGlobalBoneTransform (GRB.exe+A9FF70) does, and takes the pose with the
// most bones around the player that is body-shaped. The game thread only re-checks the found pose each frame.

struct PoseHeader
{
    double origin[3];
    float rot[4]; // x, y, z, w
    uint32_t flags;
    uintptr_t bones;
    int count;
    bool Global() const { return ((flags >> 26) & 1) != 0; }
};

// Pages the search may read: committed, readable, no guard page (a guarded read would still clear a thread stack's
// guard flag). Cached for one search.
class PageCache
{
public:
    bool Ok(uintptr_t address)
    {
        if (address < 0x10000)
            return false;
        const uintptr_t page = address >> 12;
        auto it = m_pages.find(page);
        if (it != m_pages.end())
            return it->second;
        MEMORY_BASIC_INFORMATION mbi{};
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                    PAGE_EXECUTE_WRITECOPY;
        const bool ok = VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_COMMIT &&
                        (mbi.Protect & kReadable) != 0 && (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
        m_pages.emplace(page, ok);
        return ok;
    }
    bool Ok(uintptr_t address, size_t size) { return Ok(address) && Ok(address + size - 1); }

private:
    std::unordered_map<uintptr_t, bool> m_pages;
};

// A pose-shaped object: finite origin, unit rotation, 8-2000 bones in a readable array. (Every comparison is written
// so that a NaN fails it.)
bool ReadPoseHeader(uintptr_t p, PoseHeader* h, PageCache* pages = nullptr)
{
    if (p < 0x10000 || (p & 7) || (pages && !pages->Ok(p, kPoseBoneCount + 2)))
        return false;
    unsigned short count = 0;
    if (!ReadBytes(p, h->origin, sizeof(h->origin)) || !ReadBytes(p + 0x20, h->rot, sizeof(h->rot)) || !Read(p + kPoseFlags, &h->flags) ||
        !Read(p + kPoseBones, &h->bones) || !Read(p + kPoseBoneCount, &count))
        return false;
    h->count = count;
    const float len = h->rot[0] * h->rot[0] + h->rot[1] * h->rot[1] + h->rot[2] * h->rot[2] + h->rot[3] * h->rot[3];
    if (!(len >= 0.9f && len <= 1.1f) || count < 8 || count > 2000 || h->bones < 0x10000 || (h->bones & 3) ||
        !std::isfinite(h->origin[0]) || !std::isfinite(h->origin[1]) || !std::isfinite(h->origin[2]))
        return false;
    if (pages && !pages->Ok(h->bones, static_cast<size_t>(count) * 0x20))
        return false;
    float first[8];
    return ReadBytes(h->bones, first, sizeof(first));
}

// A bone's world position the way GetGlobalBoneTransform (GRB.exe+A9FF70) computes it: a global pose's bone is the
// world position; otherwise origin + rotation * bone.
void BoneWorld(const PoseHeader& h, const float* bone, double out[3])
{
    if (h.Global())
    {
        out[0] = bone[0];
        out[1] = bone[1];
        out[2] = bone[2];
        return;
    }
    const double x = h.rot[0], y = h.rot[1], z = h.rot[2], w = h.rot[3];
    const double vx = bone[0], vy = bone[1], vz = bone[2];
    const double tx = 2.0 * (y * vz - z * vy), ty = 2.0 * (z * vx - x * vz), tz = 2.0 * (x * vy - y * vx);
    out[0] = h.origin[0] + vx + w * tx + (y * tz - z * ty);
    out[1] = h.origin[1] + vy + w * ty + (z * tx - x * tz);
    out[2] = h.origin[2] + vz + w * tz + (x * ty - y * tx);
}

// The player's body: a cylinder around the entity's position (which may be at the feet or the hips).
constexpr double kBodyRadius = 1.5, kBodyBelow = -1.2, kBodyAbove = 2.5;

bool InsideBody(const double rel[3])
{
    return std::isfinite(rel[0]) && std::isfinite(rel[1]) && std::isfinite(rel[2]) &&
           rel[0] * rel[0] + rel[1] * rel[1] < kBodyRadius * kBodyRadius && rel[2] > kBodyBelow && rel[2] < kBodyAbove;
}

struct Candidate
{
    uintptr_t pose = 0;
    PoseHeader h{};
    int inside = 0;
    double low = 0, high = 0; // height range of the bones inside, relative to the player's position
    double originDistance = 0;
    double firstRel[3] = {};  // bone 0 relative to the player's position (log)
};

// Reads a pose's bones (into *raw) the way header h describes them and counts those inside the player's body
// cylinder. (h may differ from the pose's own header: the same bones read through another transform.)
// The same with the bones already in hand (8 floats each: position, rotation) -- e.g. walked through their parents.
void ScoreRaw(uintptr_t p, const PoseHeader& h, const std::vector<float>& raw, const double player[3], Candidate* c);

bool ScoreHeader(uintptr_t p, const PoseHeader& h, const double player[3], Candidate* c, std::vector<float>* raw)
{
    raw->resize(static_cast<size_t>(h.count) * 8);
    if (!ReadBytes(h.bones, raw->data(), raw->size() * sizeof(float)))
        return false;
    ScoreRaw(p, h, *raw, player, c);
    return true;
}

void ScoreRaw(uintptr_t p, const PoseHeader& h, const std::vector<float>& rawIn, const double player[3], Candidate* c)
{
    const std::vector<float>* raw = &rawIn;
    *c = Candidate{};
    c->pose = p;
    c->h = h;
    c->low = 1e30;
    c->high = -1e30;
    for (int b = 0; b < c->h.count; ++b)
    {
        double w[3];
        BoneWorld(c->h, raw->data() + 8 * static_cast<size_t>(b), w);
        const double rel[3] = {w[0] - player[0], w[1] - player[1], w[2] - player[2]};
        if (b == 0)
            memcpy(c->firstRel, rel, sizeof(rel));
        if (!InsideBody(rel))
            continue;
        ++c->inside;
        c->low = std::min(c->low, rel[2]);
        c->high = std::max(c->high, rel[2]);
    }
    const double dx = c->h.origin[0] - player[0], dy = c->h.origin[1] - player[1], dz = c->h.origin[2] - player[2];
    c->originDistance = std::sqrt(dx * dx + dy * dy + dz * dz);
}

bool ScoreCandidate(uintptr_t p, const double player[3], Candidate* c, std::vector<float>* raw, PageCache* pages)
{
    PoseHeader h;
    return ReadPoseHeader(p, &h, pages) && ScoreHeader(p, h, player, c, raw);
}

// Body-shaped: a character's bone count, at least 3/4 of them around the player, spanning at least 1 m of height
// (the held weapon fits the cylinder too, but not the height).
bool IsBody(const Candidate& c) { return c.h.count >= 30 && c.inside * 4 >= c.h.count * 3 && c.high - c.low >= 1.0; }

void LogCandidate(const Candidate& c, const char* where)
{
    BPVR_DETAIL("    pose %p%s: %d bones, %s, flags %08X, origin %.2f m from the player, %d inside the body (height %.2f..%.2f m), "
             "bone 0 at %.2f %.2f %.2f%s",
             reinterpret_cast<void*>(c.pose), where, c.h.count, c.h.Global() ? "global" : "local", c.h.flags, c.originDistance,
             c.inside, c.inside ? c.low : 0.0, c.inside ? c.high : 0.0, c.firstRel[0], c.firstRel[1], c.firstRel[2],
             IsBody(c) ? "  <- body-shaped" : "");
}

struct HeadCluster
{
    int top = -1;  // the bone the head point is built around
    int bones[64] = {};
    int count = 0;
};

// THE HEAD (auto), on the player's own skeleton (found structurally, see SearchSkeleton). Third version, after the
// camera landed on a hand: the body's axis is the player's position itself (the arms and the weapon reach further out
// and pulled the old centroid axis forward); among the bones within 0.25 m of it horizontally, the highest one with a
// neighbour within 0.12 m (a lone antenna or helmet light has none). The head point is the centroid of the near-axis
// bones within 0.18 m of that one and no more than 0.25 m below it: the head, which a blink or the jaw barely move.
int ChooseHead(const Candidate& c, const std::vector<float>& raw, const double player[3], HeadCluster* head, bool verbose)
{
    const int n = c.h.count;
    std::vector<double> rel(static_cast<size_t>(n) * 3);
    std::vector<char> in(n, 0);
    for (int b = 0; b < n; ++b)
    {
        double* r = &rel[3 * static_cast<size_t>(b)];
        double w[3];
        BoneWorld(c.h, raw.data() + 8 * static_cast<size_t>(b), w);
        for (int k = 0; k < 3; ++k)
            r[k] = w[k] - player[k];
        in[b] = InsideBody(r) ? 1 : 0;
    }
    *head = HeadCluster{};
    auto z = [&](int b) { return rel[3 * static_cast<size_t>(b) + 2]; };
    auto axis = [&](int b) { return std::hypot(rel[3 * static_cast<size_t>(b)], rel[3 * static_cast<size_t>(b) + 1]); };
    auto dist = [&](int a, int b) {
        const double* p = &rel[3 * static_cast<size_t>(a)];
        const double* q = &rel[3 * static_cast<size_t>(b)];
        return std::sqrt((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]));
    };
    std::vector<int> nearAxis, neighbours;
    for (int b = 0; b < n; ++b)
        if (in[b] && axis(b) < 0.25)
            nearAxis.push_back(b);
    neighbours.assign(nearAxis.size(), 0);
    for (size_t i = 0; i < nearAxis.size(); ++i)
        for (int b = 0; b < n; ++b)
            if (in[b] && b != nearAxis[i] && dist(b, nearAxis[i]) < 0.12)
                ++neighbours[i];
    int pick = -1; // index into nearAxis
    for (size_t i = 0; i < nearAxis.size(); ++i)
        if (neighbours[i] > 0 && (pick < 0 || z(nearAxis[i]) > z(nearAxis[pick])))
            pick = static_cast<int>(i);
    if (pick < 0)
        for (size_t i = 0; i < nearAxis.size(); ++i)
            if (pick < 0 || z(nearAxis[i]) > z(nearAxis[pick]))
                pick = static_cast<int>(i);
    if (pick < 0)
    {
        BPVR_DETAIL("head: no bone within 0.25 m of the player's position");
        return 0;
    }
    const int top = nearAxis[pick];
    std::vector<std::pair<double, int>> close;
    for (int b : nearAxis)
        if (dist(b, top) < 0.18 && z(b) >= z(top) - 0.25)
            close.emplace_back(dist(b, top), b);
    std::sort(close.begin(), close.end());
    head->top = top;
    head->count = std::min<int>(static_cast<int>(close.size()), 64);
    double centroid[3] = {};
    for (int i = 0; i < head->count; ++i)
    {
        head->bones[i] = close[i].second;
        for (int k = 0; k < 3; ++k)
            centroid[k] += rel[3 * static_cast<size_t>(close[i].second) + k] / head->count;
    }
    BPVR_DETAIL("head: top bone %d at %.2f m (%d neighbours), head point = centroid of %d bones, %.2f m above the player's position, "
             "%.2f m from it horizontally",
             top, z(top), neighbours[pick], head->count, centroid[2], std::hypot(centroid[0], centroid[1]));
    if (verbose)
    {
        // The highest near-axis bones, for picking a head bone by hand (dashboard: Head bone).
        std::vector<std::pair<double, int>> order;
        for (size_t i = 0; i < nearAxis.size(); ++i)
            order.emplace_back(-z(nearAxis[i]), static_cast<int>(i));
        std::sort(order.begin(), order.end());
        char line[1600];
        int len = snprintf(line, sizeof(line), "head candidates (bone: height / from the player's position m / neighbours):");
        for (size_t k = 0; k < order.size() && k < 24 && len < 1500; ++k)
        {
            const int i = order[k].second, b = nearAxis[i];
            len += snprintf(line + len, sizeof(line) - len, " %d: %.2f/%.2f/%d", b, z(b), axis(b), neighbours[i]);
        }
        BPVR_DETAIL("%s", line);
    }
    return head->count;
}

// ==== SKELETON SEARCH, STRUCTURAL (2026-11-25, third version) ====
// The proximity searches picked garbage: a 1403-entry block that looked like a pose put the eyes at a hand and then
// at 1e23 m. Now the skeleton is reached the way the engine reaches it, so only the player's own skeletons qualify:
//   player entity -> its components (+0x90, count u16 +0x9A), up to two pointer levels in
//   -> an ANIMATION OWNER: the object whose +0x228 is a POSE POOL (GRB.exe+A81C20 makes and recycles every pose of one
//      skeleton there: pool +0x08 = the skeleton, bone count u16 at skeleton +0x62; +0x18 = 16-byte entries, pose
//      pointer at entry +0x08; count u16 +0x22), with at least one pose of that skeleton in the pool
//   -> its ANIMATION INSTANCE: [instance+0x00] = the owner, [instance+0x08] = a local pose of that skeleton,
//      u16 [instance+0x510] = the bone count (found by scanning memory for pointers to the owner)
//   -> GetGlobalPose(instance) on the game thread every frame: the animated skeleton.
// The weapon's or a prop's skeleton can be reachable too; the body test on the global pose (at least 3/4 of the bones
// around the player, at least 1 m tall) picks the body among the player's own skeletons only.

struct OwnerInfo
{
    uintptr_t owner = 0, pool = 0, skeleton = 0;
    int bones = 0, poses = 0;
    uintptr_t instance = 0, local = 0;
};

// LOOSENED (2026-11-25, sixth test: the strict version found no owner at all). Required: a pool at [o+0x228] with 1-64
// entries and at least one pose-shaped entry; the bone count is the entries' own. The skeleton's count (u16 [[pool+8]+
// 0x62], inferred, not confirmed live) is only logged. *nearMiss: the pool looked right but no entry was a pose.
bool ReadOwner(uintptr_t o, OwnerInfo* out, PageCache* pages, bool* nearMiss = nullptr)
{
    uintptr_t pool = 0, skel = 0, arr = 0;
    unsigned short poses = 0, skelBones = 0;
    if (nearMiss)
        *nearMiss = false;
    // (A pool inside GRB.exe's image is the engine's static empty-container placeholder: the near misses of the sixth test.)
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    if (o < 0x10000 || (o & 7) || !pages->Ok(o + 0x228, 8) || !Read(o + 0x228, &pool) || pool < 0x10000 || (pool & 7) ||
        (pool >= Base() && pool < imageEnd) || !pages->Ok(pool, 0x24) || !Read(pool + 0x08, &skel) || !Read(pool + 0x18, &arr) ||
        !Read(pool + 0x22, &poses) || poses < 1 || poses > 64 || arr < 0x10000 || (arr & 7) || !pages->Ok(arr, static_cast<size_t>(poses) * 16))
        return false;
    if (skel >= 0x10000 && pages->Ok(skel + 0x62, 2))
        Read(skel + 0x62, &skelBones);
    int valid = 0, bones = 0;
    for (int k = 0; k < poses; ++k)
    {
        uintptr_t p = 0;
        PoseHeader h;
        if (Read(arr + 16 * static_cast<uintptr_t>(k) + 8, &p) && p && ReadPoseHeader(p, &h, pages) && h.count >= 8)
        {
            if (!valid || h.count == bones)
            {
                bones = h.count;
                ++valid;
            }
        }
    }
    if (!valid)
    {
        if (nearMiss)
            *nearMiss = true;
        return false;
    }
    out->owner = o;
    out->pool = pool;
    out->skeleton = skel;
    out->bones = bones;
    out->poses = poses;
    if (skelBones && skelBones != bones)
        BPVR_DETAIL("    owner %p: its pool's poses have %d bones, u16 [skeleton+0x62] says %u", reinterpret_cast<void*>(o), bones, skelBones);
    return true;
}

// FALLBACK + PATH DISCOVERY (2026-11-25, seventh build). The structural owner search found nothing live (its near
// misses were the engine's empty-container placeholder), and the 5 cm fallback rarely caught the local pose: it lags a
// moving player. Now:
//  - local poses within 0.5 m of the entity, with a character's bone count (30-600) and the root bone at the pose's
//    origin (a parent-relative pose: bone 0 within 0.3 m of zero; the garbage blocks had 1e23 there), nearest first;
//  - every pointer to them, each logged with what an animation instance would hold around it;
//  - an instance is accepted only if [L-8+0x10] is already a global pose of the same bone count (GetGlobalPose then
//    never has to make one);
//  - PATH DISCOVERY: each pointer location is matched against every object reachable from the player's components (up
//    to two pointers deep), so the log names the real chain component -> offsets -> pose. Once per session (or on the
//    dashboard button).
void FindByLocalPose(const double pos[3], uintptr_t comps, unsigned compCount, PlayerSkeleton* sk, PageCache* pages, bool verbose)
{
    const unsigned long long t0 = GetTickCount64();
    struct Found
    {
        uintptr_t pose;
        int count;
        double distance;
    };
    std::vector<Found> poses;
    std::vector<double> buffer(0x100000 / sizeof(double));
    auto eachChunk = [&](auto&& visit) {
        MEMORY_BASIC_INFORMATION mbi{};
        uintptr_t address = 0x10000;
        while (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
        {
            const uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
            if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE)
                for (uintptr_t chunk = start; chunk < start + size; chunk += 0x100000)
                {
                    const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(0x100000, start + size - chunk));
                    if (ReadBytes(chunk, buffer.data(), bytes))
                        visit(chunk, bytes);
                }
            address = start + size;
            if (address < start)
                break;
        }
    };
    // Pass 1: the player's local pose candidates.
    eachChunk([&](uintptr_t chunk, size_t bytes) {
        const size_t n = bytes / sizeof(double);
        for (size_t i = 0; i + 2 < n && poses.size() < 32; ++i)
        {
            const double dx = buffer[i] - pos[0], dy = buffer[i + 1] - pos[1], dz = buffer[i + 2] - pos[2];
            if (!(std::fabs(dx) <= 0.5) || !(std::fabs(dy) <= 0.5) || !(std::fabs(dz) <= 0.5))
                continue;
            const uintptr_t p = chunk + i * sizeof(double);
            PoseHeader h;
            float root[3];
            if (!ReadPoseHeader(p, &h, pages) || h.Global() || h.count < 30 || h.count > 600 || !ReadBytes(h.bones, root, sizeof(root)) ||
                !(root[0] * root[0] + root[1] * root[1] + root[2] * root[2] < 0.09f))
                continue;
            poses.push_back({p, h.count, std::sqrt(dx * dx + dy * dy + dz * dz)});
        }
    });
    std::sort(poses.begin(), poses.end(), [](const Found& a, const Found& b) { return a.distance < b.distance; });
    if (poses.size() > 4)
        poses.resize(4);
    if (poses.empty())
    {
        BPVR_DETAIL("skeleton search (fallback): no local pose near the player (%llu ms)", GetTickCount64() - t0);
        return;
    }
    for (const Found& f : poses)
        BPVR_DETAIL("    local pose %p, %.2f m from the player, %d bones", reinterpret_cast<void*>(f.pose), f.distance, f.count);
    // Pass 2: every pointer to them.
    std::vector<std::pair<uintptr_t, const Found*>> pointers; // location, pose
    eachChunk([&](uintptr_t chunk, size_t bytes) {
        const uintptr_t* q = reinterpret_cast<const uintptr_t*>(buffer.data());
        for (size_t i = 0, n = bytes / sizeof(uintptr_t); i < n && pointers.size() < 64; ++i)
            for (const Found& f : poses)
                if (q[i] == f.pose)
                    pointers.emplace_back(chunk + i * sizeof(uintptr_t), &f);
    });
    int logged = 0;
    for (const auto& lp : pointers)
    {
        const uintptr_t at = lp.first, inst = at - 8;
        const Found& f = *lp.second;
        uintptr_t owner = 0, global = 0;
        unsigned short count = 0;
        PoseHeader gh{};
        const bool haveOwner = pages->Ok(inst, 0x518) && Read(inst, &owner) && owner >= 0x10000 && pages->Ok(owner, 0x230);
        Read(inst + 0x510, &count);
        Read(inst + 0x10, &global);
        const bool globalOk = ReadPoseHeader(global, &gh, pages) && gh.Global() && gh.count == f.count;
        const bool ok = haveOwner && count == f.count && globalOk;
        if (logged++ < 12)
            BPVR_DETAIL("    pointer to local pose %p at %p: [-8] %p%s, u16 [+0x508] %u, [+8] %p%s -> %s", reinterpret_cast<void*>(f.pose),
                     reinterpret_cast<void*>(at), reinterpret_cast<void*>(owner), haveOwner ? "" : " (not readable)", count,
                     reinterpret_cast<void*>(global), globalOk ? " (a global pose of this skeleton)" : "",
                     ok ? "its animation instance" : "not an instance as expected");
        bool dup = false;
        for (int k = 0; k < sk->refCount; ++k)
            dup = dup || sk->refs[k].instance == inst;
        if (ok && !dup && sk->refCount < 4)
        {
            PlayerSkeleton::Ref& r = sk->refs[sk->refCount++];
            r.owner = owner;
            r.instance = inst;
            r.local = f.pose;
            r.bones = f.count;
            BPVR_DETAIL("skeleton search (fallback): candidate %d = owner %p, instance %p, local pose %p, global pose %p, %d bones", sk->refCount,
                     reinterpret_cast<void*>(owner), reinterpret_cast<void*>(inst), reinterpret_cast<void*>(f.pose), reinterpret_cast<void*>(global),
                     f.count);
        }
    }
    BPVR_DETAIL("skeleton search (fallback): %zu local pose(s) near the player, %zu pointer(s) to them, %d instance(s), %llu ms", poses.size(),
             pointers.size(), sk->refCount, GetTickCount64() - t0);

    // PATH DISCOVERY: is any pointer location inside an object the player's components reach?
    static bool pathLogged = false;
    if ((pathLogged && !verbose) || pointers.empty() || !comps || !compCount)
        return;
    pathLogged = true;
    const unsigned long long t1 = GetTickCount64();
    std::vector<std::pair<uintptr_t, uint32_t>> reach; // object address, packed path: c | off/8 << 8 | off2/8 << 17 | depth << 23
    reach.reserve(1 << 21);
    for (unsigned c = 0; c < compCount && c < 256; ++c)
    {
        uintptr_t comp = 0;
        if (!Read(comps + 8 * c, &comp) || !pages->Ok(comp))
            continue;
        reach.emplace_back(comp, c);
        for (uintptr_t off = 0; off < 0x1000; off += 8)
        {
            uintptr_t q = 0;
            if (!pages->Ok(comp + off, 8) || !Read(comp + off, &q) || q < 0x10000 || (q & 7) || !pages->Ok(q))
                continue;
            reach.emplace_back(q, c | static_cast<uint32_t>(off / 8) << 8 | 1u << 23);
            for (uintptr_t off2 = 0; off2 < 0x200; off2 += 8)
            {
                uintptr_t p = 0;
                if (!pages->Ok(q + off2, 8) || !Read(q + off2, &p) || p < 0x10000 || (p & 7))
                    continue;
                reach.emplace_back(p, c | static_cast<uint32_t>(off / 8) << 8 | static_cast<uint32_t>(off2 / 8) << 17 | 2u << 23);
            }
        }
    }
    std::sort(reach.begin(), reach.end());
    // Per pointer location only the NEAREST reachable object below it (the one that most likely contains it), shallowest
    // path first; then all of them, closest offsets first.
    struct Match
    {
        uintptr_t k;
        uint32_t path;
        const Found* pose;
    };
    std::vector<Match> matches;
    for (const auto& lp : pointers)
        for (uintptr_t k = 0; k <= 0x800; k += 8)
        {
            const uintptr_t base = lp.first - k;
            auto it = std::lower_bound(reach.begin(), reach.end(), std::make_pair(base, 0u));
            if (it == reach.end() || it->first != base)
                continue;
            uint32_t best = it->second;
            for (; it != reach.end() && it->first == base; ++it)
                if ((it->second >> 23) < (best >> 23))
                    best = it->second;
            matches.push_back({k, best, lp.second});
            break;
        }
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        return a.k != b.k ? a.k < b.k : (a.path >> 23) < (b.path >> 23);
    });
    char vt[48];
    for (size_t i = 0; i < matches.size() && i < 16; ++i)
    {
        const Match& m = matches[i];
        const uint32_t v = m.path;
        const unsigned c = v & 0xFF, off = ((v >> 8) & 0x1FF) * 8, off2 = ((v >> 17) & 0x3F) * 8, depth = v >> 23;
        uintptr_t comp = 0, compVtable = 0;
        Read(comps + 8 * c, &comp);
        Read(comp, &compVtable);
        ModuleOffset(compVtable, vt, sizeof(vt));
        if (depth == 0)
            BPVR_DETAIL("PATH: local pose %p = [component %u (%s) +0x%IX]", reinterpret_cast<void*>(m.pose->pose), c, vt, m.k);
        else if (depth == 1)
            BPVR_DETAIL("PATH: local pose %p = [[component %u (%s) +0x%X] +0x%IX]", reinterpret_cast<void*>(m.pose->pose), c, vt, off, m.k);
        else
            BPVR_DETAIL("PATH: local pose %p = [[[component %u (%s) +0x%X] +0x%X] +0x%IX]", reinterpret_cast<void*>(m.pose->pose), c, vt, off,
                     off2, m.k);
    }
    BPVR_DETAIL("skeleton search: path discovery over %zu reachable objects: %zu pointer location(s) inside one, %llu ms", reach.size(),
             matches.size(), GetTickCount64() - t1);
}

// One pass over the game's private memory for the owners' instances: [L] = an owner, [L+8] = a local pose of its
// skeleton, u16 [L+0x510] = its bone count.
void FindInstances(std::vector<OwnerInfo>* owners, PageCache* pages, bool verbose)
{
    const unsigned long long t0 = GetTickCount64();
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t address = 0x10000;
    size_t remaining = owners->size();
    int hits = 0;
    std::vector<uintptr_t> buffer(0x100000 / sizeof(uintptr_t));
    while (remaining && VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
    {
        const uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE)
        {
            for (uintptr_t chunk = start; remaining && chunk < start + size; chunk += 0x100000)
            {
                const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(0x100000, start + size - chunk));
                if (!ReadBytes(chunk, buffer.data(), bytes))
                    continue;
                for (size_t i = 0, n = bytes / sizeof(uintptr_t); remaining && i < n; ++i)
                {
                    const uintptr_t v = buffer[i];
                    if (v < 0x10000 || (v & 7))
                        continue;
                    for (OwnerInfo& o : *owners)
                    {
                        if (o.instance || v != o.owner)
                            continue;
                        const uintptr_t inst = chunk + i * sizeof(uintptr_t);
                        uintptr_t local = 0;
                        unsigned short count = 0;
                        PoseHeader h;
                        // An exact owner (EXACT PATH) has no bone count yet: the local pose's own (a character's: 30+).
                        const bool ok = pages->Ok(inst, 0x518) && Read(inst + 0x08, &local) && ReadPoseHeader(local, &h, pages) && !h.Global() &&
                                        (o.bones ? h.count == o.bones : h.count >= 30) && Read(inst + 0x510, &count) && count == h.count;
                        if (ok && !o.bones)
                            o.bones = h.count;
                        if (verbose && hits < 12)
                            BPVR_DETAIL("    pointer to owner %p at %p: local pose %p, bone count %u -> %s", reinterpret_cast<void*>(o.owner),
                                     reinterpret_cast<void*>(inst), reinterpret_cast<void*>(local), count, ok ? "its animation instance" : "no");
                        ++hits;
                        if (ok)
                        {
                            o.instance = inst;
                            o.local = local;
                            --remaining;
                        }
                    }
                }
            }
        }
        address = start + size;
        if (address < start)
            break;
    }
    BPVR_DETAIL("skeleton search: instances for %zu of %zu owner(s), %d pointer(s) checked, %llu ms", owners->size() - remaining, owners->size(),
             hits, GetTickCount64() - t0);
}

// The search's result and its requests.
std::mutex g_skelMutex;
PlayerSkeleton g_skel;
std::atomic<bool> g_skelRequested{false}, g_skelVerbose{false};
std::atomic<uintptr_t> g_skelEntity{0};

// Background thread.
void SearchSkeleton()
{
    static bool firstLogged = false;
    const uintptr_t entity = g_skelEntity.load();
    const bool verbose = g_skelVerbose.exchange(false) || !firstLogged;
    firstLogged = true;
    PlayerSkeleton sk;
    sk.entity = entity;
    double pos[3];
    if (!entity || !ReadBytes(entity + 0x20, pos, sizeof(pos)))
        return;
    const unsigned long long t0 = GetTickCount64();
    PageCache pages;
    uintptr_t comps = 0, vtable = 0;
    unsigned short compCount = 0;
    Read(entity, &vtable);
    char a[48], vt[48];
    if (!Read(entity + 0x90, &comps) || !Read(entity + 0x9A, &compCount) || !comps || compCount > 256)
        compCount = 0;
    if (verbose)
        BPVR_DETAIL("skeleton search: local player %p (vtable %s), position %.2f %.2f %.2f, %u components", reinterpret_cast<void*>(entity),
                 ModuleOffset(vtable, a, sizeof(a)), pos[0], pos[1], pos[2], compCount);
    // Animation owners within two pointer levels of the components (the component itself included).
    std::vector<OwnerInfo> owners;
    int nearMisses = 0;
    auto consider = [&](uintptr_t o, unsigned c, uintptr_t compVtable, uintptr_t off, uintptr_t off2, int depth) {
        for (const OwnerInfo& k : owners)
            if (k.owner == o)
                return;
        OwnerInfo info;
        bool nearMiss = false;
        const bool ok = ReadOwner(o, &info, &pages, &nearMiss);
        if (!ok && !(nearMiss && verbose && nearMisses < 10))
            return;
        char where[96];
        if (depth == 0)
            snprintf(where, sizeof(where), "component %u (%s) itself", c, ModuleOffset(compVtable, vt, sizeof(vt)));
        else if (depth == 1)
            snprintf(where, sizeof(where), "[component %u (%s) +0x%IX]", c, ModuleOffset(compVtable, vt, sizeof(vt)), off);
        else
            snprintf(where, sizeof(where), "[[component %u (%s) +0x%IX] +0x%IX]", c, ModuleOffset(compVtable, vt, sizeof(vt)), off, off2);
        if (!ok)
        {
            ++nearMisses;
            uintptr_t pool = 0;
            Read(o + 0x228, &pool);
            BPVR_DETAIL("    near miss %p = %s: +0x228 looks like a pose pool (%p) but none of its entries is a pose", reinterpret_cast<void*>(o),
                     where, reinterpret_cast<void*>(pool));
            return;
        }
        owners.push_back(info);
        if (verbose)
            BPVR_DETAIL("    animation owner %p = %s: skeleton %p, %d bones, %d pose(s) in its pool", reinterpret_cast<void*>(o), where,
                     reinterpret_cast<void*>(info.skeleton), info.bones, info.poses);
    };
    // EXACT PATH (2026-11-27, static). GRB.exe+1192620(entity) is the engine's own animation-component getter (374
    // callers; the update job GRB.exe+10FA520 runs AnimUpdateBones, vtable +0x280, on what it returns): index table
    // [entity+0xA8], u16 +0x10 (0xFFFF = none) into the component array [entity+0x90]. That class (vtable
    // GRB.exe+4646620, type info GRB.exe+5294440: size 0x520, type id 0x19C2) animates through [component+0xF0], whose
    // +0xB8 / +0x1E8 / +0x1F8 are the animation owner's fields. The 2-level scan below reached it but ReadOwner
    // rejected it (no pose pool at +0x228): so it goes to FindInstances regardless, and its fields are logged.
    {
        uintptr_t table = 0, animComp = 0, owner = 0, compVt = 0, fields[5] = {};
        unsigned short index = 0xFFFF;
        unsigned char lod = 0;
        if (Read(entity + 0xA8, &table) && table && Read(table + 0x10, &index) && index != 0xFFFF && index < compCount &&
            Read(comps + 8 * static_cast<uintptr_t>(index), &animComp) && animComp && Read(animComp, &compVt) && Read(animComp + 0xF0, &owner) &&
            owner && pages.Ok(owner, 0x230))
        {
            Read(owner, &fields[0]);
            Read(owner + 0xB8, &lod);
            Read(owner + 0x1E8, &fields[1]);
            Read(owner + 0x1F0, &fields[2]);
            Read(owner + 0x1F8, &fields[3]);
            Read(owner + 0x228, &fields[4]);
            OwnerInfo info;
            const bool ok = ReadOwner(owner, &info, &pages);
            if (!ok)
            {
                info = OwnerInfo{};
                info.owner = owner; // bones 0: FindInstances takes the local pose's own count
            }
            owners.push_back(info);
            static uintptr_t loggedOwner = 0;
            char cv[48], f0[48];
            if (owner != loggedOwner)
            {
                loggedOwner = owner;
                BPVR_LOG("skeleton: animation component %u = %p (vtable %s), owner [+0xF0] %p: [+0] %s, +0xB8 %02X, +0x1E8 %p, +0x1F0 %p, "
                         "+0x1F8 %p, +0x228 %p -> pose pool %s",
                         index, reinterpret_cast<void*>(animComp), ModuleOffset(compVt, cv, sizeof(cv)), reinterpret_cast<void*>(owner),
                         ModuleOffset(fields[0], f0, sizeof(f0)), lod, reinterpret_cast<void*>(fields[1]), reinterpret_cast<void*>(fields[2]),
                         reinterpret_cast<void*>(fields[3]), reinterpret_cast<void*>(fields[4]), ok ? "yes" : "no");
            }
        }
        else if (verbose)
            BPVR_LOG("skeleton: no animation component through [entity+0xA8] (table %p, index %u of %u)", reinterpret_cast<void*>(table),
                     index, compCount);
    }
    for (unsigned c = 0; c < compCount && owners.size() < 16; ++c)
    {
        uintptr_t comp = 0, compVtable = 0;
        if (!Read(comps + 8 * c, &comp) || !pages.Ok(comp))
            continue;
        Read(comp, &compVtable);
        consider(comp, c, compVtable, 0, 0, 0);
        for (uintptr_t off = 0; off < 0x1000; off += 8)
        {
            uintptr_t q = 0;
            if (!pages.Ok(comp + off, 8) || !Read(comp + off, &q) || q < 0x10000 || (q & 7) || !pages.Ok(q))
                continue;
            consider(q, c, compVtable, off, 0, 1);
            for (uintptr_t off2 = 0; off2 < 0x200; off2 += 8)
            {
                uintptr_t p = 0;
                if (!pages.Ok(q + off2, 8) || !Read(q + off2, &p) || p < 0x10000 || (p & 7))
                    continue;
                consider(p, c, compVtable, off, off2, 2);
            }
        }
    }
    BPVR_DETAIL("skeleton search: %zu animation owner(s) reachable from the player's components, %llu ms", owners.size(), GetTickCount64() - t0);
    if (!owners.empty())
        FindInstances(&owners, &pages, verbose);
    {
        // EXACT PATH result, once per owner (event level): did an animation instance point back at it?
        static uintptr_t loggedFor = 0;
        if (!owners.empty() && owners.front().owner != loggedFor && !owners.front().pool)
        {
            const OwnerInfo& e = owners.front();
            loggedFor = e.owner;
            if (e.instance)
                BPVR_LOG("skeleton: instance %p points at the owner (local pose %p, %d bones)", reinterpret_cast<void*>(e.instance),
                         reinterpret_cast<void*>(e.local), e.bones);
            else
                BPVR_LOG("skeleton: no animation instance ([L] = owner, [L+8] = local pose, u16 [L+0x510] = its bones) points at owner %p",
                         reinterpret_cast<void*>(e.owner));
        }
    }
    // The biggest skeletons first: the body is tried before the weapon or a prop (the body test decides, PlayerHeadPoint).
    std::sort(owners.begin(), owners.end(), [](const OwnerInfo& x, const OwnerInfo& y) { return x.bones > y.bones; });
    for (const OwnerInfo& o : owners)
    {
        if (!o.instance || sk.refCount >= 4)
            continue;
        PlayerSkeleton::Ref& r = sk.refs[sk.refCount++];
        r.owner = o.owner;
        r.instance = o.instance;
        r.local = o.local;
        r.bones = o.bones;
        BPVR_LOG("skeleton search: candidate %d = owner %p, instance %p, local pose %p, %d bones", sk.refCount, reinterpret_cast<void*>(o.owner),
                 reinterpret_cast<void*>(o.instance), reinterpret_cast<void*>(o.local), o.bones);
    }
    if (!sk.refCount)
        FindByLocalPose(pos, comps, compCount, &sk, &pages, verbose);
    if (!sk.refCount)
        BPVR_DETAIL("skeleton search: no animation instance found (eyes stay on the game camera; searching again in 10 s)");
    std::lock_guard<std::mutex> lock(g_skelMutex);
    g_skel = sk;
}

// Game thread. At most one search every 10 s for the same entity, unless verbose.
void RequestSkeletonSearch(uintptr_t entity, bool verbose)
{
    static unsigned long long last = 0;
    static uintptr_t lastEntity = 0;
    const unsigned long long now = GetTickCount64();
    if (!verbose && entity == lastEntity && last != 0 && now - last < 10000)
        return;
    last = now;
    lastEntity = entity;
    g_skelEntity.store(entity);
    if (verbose)
        g_skelVerbose.store(true);
    g_skelRequested.store(true);
}

// Still the same structure: the instance points at the owner and the local pose, and the local pose is one of this
// skeleton's.
bool RefValid(const PlayerSkeleton::Ref& r)
{
    uintptr_t owner = 0, local = 0;
    PoseHeader h;
    return r.instance && Read(r.instance, &owner) && owner == r.owner && Read(r.instance + 0x08, &local) && local == r.local &&
           ReadPoseHeader(local, &h) && h.count == r.bones;
}

} // namespace

bool PlayerSkeletonFor(uintptr_t entity, PlayerSkeleton* out, bool verbose)
{
    if (!entity)
        return false;
    if (verbose)
        RequestSkeletonSearch(entity, true);
    PlayerSkeleton sk;
    {
        std::lock_guard<std::mutex> lock(g_skelMutex);
        sk = g_skel;
    }
    if (sk.entity == entity && sk.refCount > 0)
        for (int i = 0; i < sk.refCount; ++i)
            if (RefValid(sk.refs[i]))
            {
                *out = sk;
                return true;
            }
    if (!verbose)
        RequestSkeletonSearch(entity, false);
    return false;
}

namespace {

bool ReadVt(uintptr_t obj, uintptr_t* vt); // RELOAD TRACE: an object's vtable, the game's own when it is on our copy
void ReloadTraceOpen();
void ReloadTraceOpenTrace();
void ReloadTraceDropped(uintptr_t ent);

uintptr_t EngineGlobalPose(uintptr_t instance)
{
    __try
    {
        return reinterpret_cast<uintptr_t (*)(uintptr_t)>(Base() + kAnimGetGlobalPose)(instance);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

// How a global pose's bones become world positions, settled once per pose by the body test: as stored, through the
// pose's own origin and rotation, or through the local pose's (the entity's) -- the static analysis doesn't settle
// whether "global" means world or entity space here.
enum class Space
{
    None,
    Stored,
    Own,
    Entity,
};

PoseHeader InSpace(const PoseHeader& global, const PoseHeader& local, Space s)
{
    PoseHeader h = global;
    if (s == Space::Stored)
        return h;
    h.flags &= ~(1u << 26); // origin + rotation * bone
    if (s == Space::Entity)
    {
        memcpy(h.origin, local.origin, sizeof(h.origin));
        memcpy(h.rot, local.rot, sizeof(h.rot));
    }
    return h;
}

// Centroid of the given bones' world positions under header h (or bone `single` alone when >= 0).
bool Centroid(const PoseHeader& h, const int* bones, int count, int single, double out[3])
{
    double sum[3] = {};
    int used = 0;
    auto add = [&](int b) {
        float raw[8];
        double w[3];
        if (b < 0 || b >= h.count || !ReadBytes(h.bones + 0x20 * static_cast<uintptr_t>(b), raw, sizeof(raw)))
            return;
        BoneWorld(h, raw, w);
        if (!std::isfinite(w[0]) || !std::isfinite(w[1]) || !std::isfinite(w[2]))
            return;
        for (int k = 0; k < 3; ++k)
            sum[k] += w[k];
        ++used;
    };
    if (single >= 0)
        add(single);
    else
        for (int i = 0; i < count; ++i)
            add(bones[i]);
    if (!used)
        return false;
    for (int k = 0; k < 3; ++k)
        out[k] = sum[k] / used;
    return true;
}

// Per candidate instance: its global pose as last tested, how its bones read, and the head cluster on it.
struct Tested
{
    uintptr_t instance = 0, global = 0;
    bool done = false, body = false;
    Space space = Space::None;
    HeadCluster head;
};

// Body test of one global pose in each reading, then the head on the first body-shaped one.
void TestGlobal(Tested* t, uintptr_t g, const PoseHeader& gh, const PoseHeader& local, const double player[3])
{
    static const char* const kNames[] = {"", "as stored", "through its own origin", "through the entity's transform"};
    t->done = true;
    t->body = false;
    Candidate c, pick;
    std::vector<float> raw, pickRaw;
    for (Space s : {Space::Stored, Space::Own, Space::Entity})
    {
        if (!ScoreHeader(g, InSpace(gh, local, s), player, &c, &raw))
            continue;
        char where[96];
        snprintf(where, sizeof(where), " (global pose of instance %p, read %s)", reinterpret_cast<void*>(t->instance), kNames[static_cast<int>(s)]);
        LogCandidate(c, where);
        if (!t->body && IsBody(c))
        {
            t->body = true;
            t->space = s;
            pick = c;
            pickRaw = raw;
        }
    }
    if (t->body && ChooseHead(pick, pickRaw, player, &t->head, true) > 0)
        BPVR_LOG("first person: following the global pose %p of animation instance %p (bones read %s)", reinterpret_cast<void*>(g),
                 reinterpret_cast<void*>(t->instance), kNames[static_cast<int>(t->space)]);
    else
    {
        t->body = false;
        BPVR_LOG("first person: the global pose %p of instance %p isn't a body (the weapon or a prop?): next candidate", reinterpret_cast<void*>(g),
                 reinterpret_cast<void*>(t->instance));
    }
}

Tested g_tested[4];   // per candidate of the published skeleton (game thread)
int g_chosenRef = -1; // the candidate the eyes follow this frame

// How often GetGlobalPose hands back changed bones -- whether the global pose is fresh every frame (IK groundwork).
void CountRefresh(uintptr_t global)
{
    static uintptr_t lastPose = 0;
    static float last[8] = {};
    static long long frames = 0, changed = 0;
    static unsigned long long nextLog = 0;
    PoseHeader h;
    float b[8];
    if (!ReadPoseHeader(global, &h) || !ReadBytes(h.bones + 0x20 * static_cast<uintptr_t>(h.count / 2), b, sizeof(b)))
        return;
    if (global == lastPose && memcmp(b, last, sizeof(b)) != 0)
        ++changed;
    lastPose = global;
    memcpy(last, b, sizeof(last));
    ++frames;
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        if (nextLog)
            BPVR_DETAIL("first person: the global pose's bones changed in %lld of %lld frames", changed, frames);
        nextLog = now + 10000;
        frames = changed = 0;
    }
}

// ==== THE PLAYER'S POSE, EXACT PATH (2026-11-27, static; FUNCTION_MAP "Player skeleton path SOLVED") ====
// AnimUpdateBones builds the player's animation instance on its own stack every frame -- owner = [component+0xF0],
// local pose = [owner+0x1F8] -- so no stored instance points at the owner and GetGlobalPose (which borrows a pose from
// the owner's pool) has nothing persistent to work on. Instead, the local pose is read here each frame and turned into
// positions in two readings, the body test choosing between them once per pose pointer:
//   STORED  - the bones as they are (BoneWorld: world when the pose is flagged global, else origin + rotation * bone);
//   PARENTS - the bones as parent-relative, walked through the skeleton's parents into model space (pos = parent pos
//             + parent rot * pos, rot = parent rot * rot; parents come first), then origin + rotation * model.
// (The engine's own conversion GRB.exe+AB9800 goes the other way, model -> parent-relative, so which one the local
// pose holds is settled live.) Only memory reads: no game calls, no pool. A one-time BONE DUMP goes to the log for
// naming the bones offline (skeleton header, the 16-byte bone records, the rig's IK table and bone-ID list).

uintptr_t ExactLocalPose(uintptr_t entity, uintptr_t* ownerOut, uintptr_t* compOut)
{
    uintptr_t comps = 0, table = 0, comp = 0, owner = 0, local = 0;
    unsigned short count = 0, index = 0xFFFF;
    if (!Read(entity + 0x90, &comps) || !comps || !Read(entity + 0x9A, &count) || !Read(entity + 0xA8, &table) || !table ||
        !Read(table + 0x10, &index) || index == 0xFFFF || index >= count || !Read(comps + 8 * static_cast<uintptr_t>(index), &comp) ||
        !comp || !Read(comp + 0xF0, &owner) || !owner || !Read(owner + 0x1F8, &local))
        return 0;
    *ownerOut = owner;
    *compOut = comp;
    return local;
}

// Quaternions (x, y, z, w).
void QuatRotate(const float q[4], const float v[3], float out[3])
{
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float tx = 2.0f * (y * v[2] - z * v[1]), ty = 2.0f * (z * v[0] - x * v[2]), tz = 2.0f * (x * v[1] - y * v[0]);
    out[0] = v[0] + w * tx + (y * tz - z * ty);
    out[1] = v[1] + w * ty + (z * tx - x * tz);
    out[2] = v[2] + w * tz + (x * ty - y * tx);
}
void QuatMul(const float a[4], const float b[4], float out[4])
{
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

// The skeleton's parent indices ([pose+0x240]: count u16 +0x62, 16-byte records at [+0x70], parent = record word 0).
bool SkeletonParents(uintptr_t pose, int count, std::vector<uint16_t>* parents)
{
    uintptr_t skel = 0, recs = 0;
    unsigned short n = 0;
    if (!Read(pose + 0x240, &skel) || !skel || !Read(skel + 0x62, &n) || n != count || !Read(skel + 0x70, &recs) || !recs)
        return false;
    std::vector<uint16_t> rec(static_cast<size_t>(n) * 8);
    if (!ReadBytes(recs, rec.data(), rec.size() * sizeof(uint16_t)))
        return false;
    parents->resize(n);
    for (int i = 0; i < n; ++i)
    {
        const uint16_t p = rec[8 * static_cast<size_t>(i)];
        if (i > 0 && p >= i && p != 0xFFFF)
            return false; // parents come before their children
        (*parents)[i] = p;
    }
    return true;
}

void WalkParents(const std::vector<uint16_t>& parents, const std::vector<float>& local, std::vector<float>* model)
{
    model->assign(local.begin(), local.end());
    for (size_t i = 0; i < parents.size(); ++i)
    {
        const uint16_t p = parents[i];
        if (p == 0xFFFF || p >= i)
            continue; // a root: as stored
        const float* pb = model->data() + 8 * static_cast<size_t>(p);
        const float* lb = local.data() + 8 * i;
        float* ob = model->data() + 8 * i;
        float rotated[3];
        QuatRotate(pb + 4, lb, rotated);
        ob[0] = pb[0] + rotated[0];
        ob[1] = pb[1] + rotated[1];
        ob[2] = pb[2] + rotated[2];
        QuatMul(pb + 4, lb + 4, ob + 4);
    }
}

bool CentroidRaw(const PoseHeader& h, const std::vector<float>& raw, const int* bones, int count, int single, double out[3])
{
    double sum[3] = {};
    int used = 0;
    auto add = [&](int b) {
        if (b < 0 || b >= h.count)
            return;
        double w[3];
        BoneWorld(h, raw.data() + 8 * static_cast<size_t>(b), w);
        if (!std::isfinite(w[0]) || !std::isfinite(w[1]) || !std::isfinite(w[2]))
            return;
        for (int k = 0; k < 3; ++k)
            sum[k] += w[k];
        ++used;
    };
    if (single >= 0)
        add(single);
    else
        for (int i = 0; i < count; ++i)
            add(bones[i]);
    if (!used)
        return false;
    for (int k = 0; k < 3; ++k)
        out[k] = sum[k] / used;
    return true;
}

// An Anvil array header {data, u64 count | flags}: bit 60 set and bit 59 clear = data relative to the header.
uintptr_t AnvilArray(uintptr_t header, unsigned* count)
{
    uintptr_t data = 0, flags = 0;
    if (!Read(header, &data) || !Read(header + 8, &flags))
        return 0;
    *count = static_cast<unsigned>(flags & 0xFFFFFFF);
    if (((flags >> 60) & 1) && !((flags >> 59) & 1))
        data += header;
    return data;
}

void LogQwords(const char* what, uintptr_t at, int qwords)
{
    for (int i = 0; i < qwords; i += 8)
    {
        char line[400];
        int len = snprintf(line, sizeof(line), "bone dump: %s %p +0x%03X:", what, reinterpret_cast<void*>(at), i * 8);
        for (int k = i; k < i + 8 && k < qwords; ++k)
        {
            uintptr_t q = 0;
            Read(at + 8 * static_cast<uintptr_t>(k), &q);
            len += snprintf(line + len, sizeof(line) - len, " %016IX", q);
        }
        BPVR_LOG("%s", line);
    }
}

// Once: everything needed to name the bones offline.
void DumpBones(uintptr_t comp, uintptr_t owner, uintptr_t local, const PoseHeader& lh, const std::vector<uint16_t>& parents)
{
    uintptr_t skel = 0, recs = 0;
    Read(local + 0x240, &skel);
    BPVR_LOG("bone dump: animation component %p, owner %p, local pose %p (%d bones, flags %08X), skeleton %p", reinterpret_cast<void*>(comp),
             reinterpret_cast<void*>(owner), reinterpret_cast<void*>(local), lh.count, lh.flags, reinterpret_cast<void*>(skel));
    if (skel)
    {
        LogQwords("skeleton", skel, 32);
        Read(skel + 0x70, &recs);
        // Every bone record: index, parent, then the 8 raw words.
        for (int i = 0; recs && i < lh.count; i += 4)
        {
            char line[600];
            int len = snprintf(line, sizeof(line), "bone dump: records");
            for (int k = i; k < i + 4 && k < lh.count; ++k)
            {
                uint16_t w[8] = {};
                ReadBytes(recs + 16 * static_cast<uintptr_t>(k), w, sizeof(w));
                len += snprintf(line + len, sizeof(line) - len, " | %d: %04X %04X %04X %04X %04X %04X %04X %04X", k, w[0], w[1], w[2], w[3], w[4],
                                w[5], w[6], w[7]);
            }
            BPVR_LOG("%s", line);
        }
        // Readable pointers in the skeleton header: their first 0x40 bytes (a per-bone ID or name array lives somewhere).
        for (int k = 0; k < 32; ++k)
        {
            uintptr_t q = 0;
            if (Read(skel + 8 * static_cast<uintptr_t>(k), &q) && q >= 0x10000 && !(q & 7) && q != recs)
            {
                uint64_t probe = 0;
                if (Read(q, &probe))
                {
                    char what[48];
                    snprintf(what, sizeof(what), "skeleton+0x%03X ->", k * 8);
                    LogQwords(what, q, 8);
                }
            }
        }
    }
    (void)comp;
    (void)owner;
    (void)parents;
}

// Once per owner: the rig's IK table -- an object X near the component / owner whose [X+0x68] & ~1 has vtable
// GRB.exe+458EF20 -- and the graph's bone-ID list.
void DumpRigGraph(uintptr_t comp, uintptr_t owner)
{
    const uintptr_t ikVtable = Base() + 0x458EF20;
    const uintptr_t roots[2] = {comp, owner};
    const unsigned spans[2] = {0x520, 0x300};
    bool found = false;
    for (int r = 0; r < 2 && !found; ++r)
        for (unsigned off = 0; off < spans[r] && !found; off += 8)
        {
            uintptr_t x = 0, t = 0, vt = 0;
            if (!Read(roots[r] + off, &x) || x < 0x10000 || (x & 7) || !Read(x + 0x68, &t))
                continue;
            t &= ~static_cast<uintptr_t>(1);
            if (t < 0x10000 || !Read(t, &vt) || vt != ikVtable)
                continue;
            found = true;
            BPVR_LOG("bone dump: rig graph %p = [%s+0x%X], IK table %p", reinterpret_cast<void*>(x), r == 0 ? "component" : "owner", off,
                     reinterpret_cast<void*>(t));
            unsigned nIds = 0, nIdx = 0;
            const uintptr_t ids = AnvilArray(t + 0x08, &nIds), idx = AnvilArray(t + 0x18, &nIdx);
            static const char* const kSlots[22] = {"Hips", "Spine0", "Spine2", "Head", "LeftHip", "LeftKnee", "LeftAnkle", "LeftToe",
                                                   "LeftShoulder", "LeftElbow", "LeftWrist", "LeftHand", "LeftHandMiddle", "RightHip",
                                                   "RightKnee", "RightAnkle", "RightToe", "RightShoulder", "RightElbow", "RightWrist",
                                                   "RightHand", "RightHandMiddle"};
            char line[1600];
            int len = snprintf(line, sizeof(line), "bone dump: IK slots (id -> graph index):");
            for (unsigned k = 0; k < 22 && k < nIds; ++k)
            {
                uint32_t id = 0;
                uint16_t ix = 0xFFFF;
                Read(ids + 4 * static_cast<uintptr_t>(k), &id);
                if (k < nIdx)
                    Read(idx + 2 * static_cast<uintptr_t>(k), &ix);
                len += snprintf(line + len, sizeof(line) - len, " %s %08X->%u", kSlots[k], id, ix);
            }
            BPVR_LOG("%s", line);
            // The graph's bone-ID list ([graph+0x80]: an Anvil array of u32 IDs, the "graph index" order).
            unsigned nList = 0;
            const uintptr_t list = AnvilArray(x + 0x80, &nList);
            BPVR_LOG("bone dump: graph bone-ID list %p, %u ids", reinterpret_cast<void*>(list), nList);
            for (unsigned k = 0; list && k < nList && k < 1024; k += 16)
            {
                int l2 = snprintf(line, sizeof(line), "bone dump: ids %u:", k);
                for (unsigned j = k; j < k + 16 && j < nList; ++j)
                {
                    uint32_t id = 0;
                    Read(list + 4 * static_cast<uintptr_t>(j), &id);
                    l2 += snprintf(line + l2, sizeof(line) - l2, " %08X", id);
                }
                BPVR_LOG("%s", line);
            }
        }
    if (!found)
        BPVR_LOG("bone dump: no rig graph with an IK table found near the component or the owner");
}

struct ExactPose
{
    uintptr_t owner = 0; // tested per owner and bone count (the local pose object itself may be handed out anew)
    int count = 0;
    int mode = -1; // -1 untested, 0 bones as world, 1 origin + rotation, 2 through the parents, -2 none is a body
    HeadCluster head;
    std::vector<uint16_t> parents;
    unsigned long long retryAt = 0; // none was a body (a vehicle, a scripted pose): tested again from this tick
};
ExactPose g_exact; // game thread

// The head point from the exact path, or false (then the old search's result is tried).
// This pose type's header: origin (3 doubles), rotation +0x20, flags +0x9C, skeleton +0x240, bones +0x248 -- but no
// count at +0x252 (live 2026-11-27: +0x250 is another pointer). The count is the skeleton's (u16 +0x62), as the engine's
// own conversion reads it.
bool ReadExactPose(uintptr_t p, PoseHeader* h)
{
    uintptr_t skel = 0;
    unsigned short n = 0;
    if (!ReadBytes(p, h->origin, sizeof(h->origin)) || !ReadBytes(p + 0x20, h->rot, sizeof(h->rot)) || !Read(p + kPoseFlags, &h->flags) ||
        !Read(p + kPoseBones, &h->bones) || !Read(p + 0x240, &skel) || !skel || !Read(skel + 0x62, &n))
        return false;
    h->count = n;
    const float len = h->rot[0] * h->rot[0] + h->rot[1] * h->rot[1] + h->rot[2] * h->rot[2] + h->rot[3] * h->rot[3];
    float first[8];
    return len >= 0.9f && len <= 1.1f && n >= 8 && n <= 2000 && h->bones >= 0x10000 && !(h->bones & 3) && std::isfinite(h->origin[0]) &&
           std::isfinite(h->origin[1]) && std::isfinite(h->origin[2]) && ReadBytes(h->bones, first, sizeof(first));
}

// THE CHARACTER'S FRAME (2026-11-27). The exact path's pose is in CHARACTER space (live 16:43, pose diagnostic):
//   - the root's rotation stayed ~90 deg about Z while the character turned;
//   - the running lean put the head 0.33 m along model +Y and 0.2 m lower;
//   - the pose header held origin 0 and the identity (another session: a stale spawn position).
// [owner+0x1F0] was the static reference pose (identity root, unchanging). So the bones are placed with the ENTITY's
// world transform, GetWorldTransform GRB.exe+28FD20. Its transform block: position doubles +0x20, rotation 3 float4
// rows +0x40 / +0x50 / +0x60, copied as the 4x4's first three rows. The block is the entity itself when [entity+0x10]
// is 0; otherwise it is [[entity+0x10]], same layout (GRB.exe+28FE40, after GRB.exe+298370 brings it up to date) --
// the player has the link (live 16:52: the first build only read the entity itself and gave up). Read as rows
// (world = x*row0 + y*row1 + z*row2) unless the running check below finds the columns match the run direction.
bool g_frameColumns = false;

uintptr_t EntityTransform(uintptr_t entity)
{
    uintptr_t link = 0, node = 0;
    if (!Read(entity + 0x10, &link))
        return 0;
    if (!link)
        return entity;
    return Read(link, &node) ? node : 0;
}

bool EntityMatrix(uintptr_t entity, float m[12])
{
    const uintptr_t t = EntityTransform(entity);
    if (!t || !ReadBytes(t + 0x40, m, 12 * sizeof(float)))
        return false;
    static uintptr_t logged = 0;
    if (entity != logged)
    {
        logged = entity;
        double pos[3] = {}, own[3] = {};
        ReadBytes(t + 0x20, pos, sizeof(pos));
        ReadBytes(entity + 0x20, own, sizeof(own));
        BPVR_LOG("character transform: entity %p, block %p%s: rows %.3f %.3f %.3f / %.3f %.3f %.3f / %.3f %.3f %.3f, position %.2f %.2f %.2f "
                 "(the entity's own %.2f %.2f %.2f)",
                 reinterpret_cast<void*>(entity), reinterpret_cast<void*>(t), t == entity ? " (itself)" : " (through [entity+0x10])", m[0], m[1],
                 m[2], m[4], m[5], m[6], m[8], m[9], m[10], pos[0], pos[1], pos[2], own[0], own[1], own[2]);
    }
    return true;
}

bool MatrixQuat(const float m[12], bool columns, float q[4]);

bool EntityRotation(uintptr_t entity, bool columns, float q[4])
{
    float m[12];
    return EntityMatrix(entity, m) && MatrixQuat(m, columns, q);
}

// A transform block's 3x4 rotation (rows, or columns when `columns`) as a quaternion; false if it isn't a rotation.
bool MatrixQuat(const float m[12], bool columns, float q[4])
{
    float a[3][3]; // world = a * v
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            a[i][j] = columns ? m[4 * i + j] : m[4 * j + i];
    for (int j = 0; j < 3; ++j)
    {
        const float len = a[0][j] * a[0][j] + a[1][j] * a[1][j] + a[2][j] * a[2][j];
        if (!(len > 0.9f && len < 1.1f))
            return false; // not a rotation (or torn mid-write)
    }
    const float tr = a[0][0] + a[1][1] + a[2][2];
    float s;
    if (tr > 0.0f)
    {
        s = std::sqrt(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (a[2][1] - a[1][2]) / s;
        q[1] = (a[0][2] - a[2][0]) / s;
        q[2] = (a[1][0] - a[0][1]) / s;
    }
    else if (a[0][0] > a[1][1] && a[0][0] > a[2][2])
    {
        s = std::sqrt(1.0f + a[0][0] - a[1][1] - a[2][2]) * 2.0f;
        q[3] = (a[2][1] - a[1][2]) / s;
        q[0] = 0.25f * s;
        q[1] = (a[0][1] + a[1][0]) / s;
        q[2] = (a[0][2] + a[2][0]) / s;
    }
    else if (a[1][1] > a[2][2])
    {
        s = std::sqrt(1.0f + a[1][1] - a[0][0] - a[2][2]) * 2.0f;
        q[3] = (a[0][2] - a[2][0]) / s;
        q[0] = (a[0][1] + a[1][0]) / s;
        q[1] = 0.25f * s;
        q[2] = (a[1][2] + a[2][1]) / s;
    }
    else
    {
        s = std::sqrt(1.0f + a[2][2] - a[0][0] - a[1][1]) * 2.0f;
        q[3] = (a[1][0] - a[0][1]) / s;
        q[0] = (a[0][2] + a[2][0]) / s;
        q[1] = (a[1][2] + a[2][1]) / s;
        q[2] = 0.25f * s;
    }
    return true;
}

// RUNNING CHECK: while the player moves faster than 2.5 m/s horizontally (sampled every 0.25 s), the run direction is
// compared with the model's +Y and +X mapped through the rows and through the columns. After 8 samples the reading
// whose +Y points along the run is kept (columns only if clearly better) and the averages are logged once.
void CheckFacing(uintptr_t entity, const double player[3])
{
    static bool decided = false;
    static double last[3] = {};
    static unsigned long long lastTick = 0;
    static double sum[4] = {};
    static int samples = 0;
    if (decided)
        return;
    const unsigned long long now = GetTickCount64();
    if (lastTick && now - lastTick < 250)
        return;
    const double dt = lastTick ? (now - lastTick) / 1000.0 : 0.0;
    const double dx = player[0] - last[0], dy = player[1] - last[1];
    for (int k = 0; k < 3; ++k)
        last[k] = player[k];
    lastTick = now;
    float m[12];
    if (dt <= 0.0 || dt > 1.0 || !EntityMatrix(entity, m))
        return;
    const double speed = std::hypot(dx, dy) / dt;
    if (speed < 2.5 || speed > 15.0)
        return;
    const double vx = dx / std::hypot(dx, dy), vy = dy / std::hypot(dx, dy);
    // world = x*row0 + y*row1 + z*row2 (rows) or the transpose (columns): +Y and +X in each, horizontal parts.
    const double axes[4][2] = {{m[4], m[5]}, {m[0], m[1]}, {m[1], m[5]}, {m[0], m[4]}};
    for (int i = 0; i < 4; ++i)
    {
        const double len = std::hypot(axes[i][0], axes[i][1]);
        if (len > 0.1)
            sum[i] += (axes[i][0] * vx + axes[i][1] * vy) / len;
    }
    BPVR_DETAIL("facing check %d: %.1f m/s, run direction %.2f %.2f; rows +Y %.2f %.2f +X %.2f %.2f", samples + 1, speed, vx, vy, m[4], m[5], m[0],
                m[1]);
    if (++samples < 8)
        return;
    decided = true;
    for (double& v : sum)
        v /= samples;
    g_frameColumns = sum[2] > sum[0] + 0.3;
    BPVR_LOG("first person (exact path): facing check over %d running samples -- the run direction against the model's +Y / +X: "
             "through the rows %.2f / %.2f, through the columns %.2f / %.2f (1 = along it) -> %s",
             samples, sum[0], sum[1], sum[2], sum[3],
             g_frameColumns ? "using the columns" : sum[0] > 0.7 ? "the rows are right" : "NEITHER +Y matches: the model's forward is another axis");
}

// ==== SKELETON TOOLS (2026-11-27, user: "I need to be able to test this manually ... a way to swap between these
// different pose objects so I can find out which has the animated head movement") ====
// Live 17:00: with the character's rotation applied the eyes sat in the head but did not follow its animation, though
// [owner+0x1F8] animates (1 Hz samples, 16:43). So the visible body may come from another pose.
// POSE SOURCES: every pointer to a pose of the player's skeleton ([p+0x240] = the skeleton) in the animation owner
// (+0..+0xFF8) and the animation component (+0..+0xFF8), plus every entry of the owner's pose pool ([owner+0x228]:
// 16-byte entries at +0x18, pose at entry +0x08, count u16 +0x22). Listed once per owner (log); the pointers are
// re-read every frame (a slot or pool entry may hold another pose each frame). settings::kPoseSource picks one for the
// eyes: a pose flagged parent-relative (bit 26) is walked through the parents, else its bones are model space.
// The live viewer (skelview.cpp) draws the chosen pose; "Write bone list" writes bpvr_bones.txt next to the DLL.
struct PoseSource
{
    uintptr_t where; // the pointer's address
    char label[32];
};
std::vector<PoseSource> g_sources;
uintptr_t g_sourcesOwner = 0, g_sourcesSkel = 0; // (skeleton too: gear such as NVGs swaps it, 2026-12-02)
int g_sourcesCount = 0;
std::vector<uint16_t> g_records; // the skeleton's 16-byte bone records, 8 words each
std::mutex g_viewMutex;
SkeletonView g_view;      // published for the viewer
SkeletonView g_viewBuild; // the game thread's working copy (the trace history lives here)

bool PoseOfSkeleton(uintptr_t p, uintptr_t skel)
{
    uintptr_t s = 0;
    return p >= 0x10000 && p < 0x7FF000000000ull && !(p & 0xF) && Read(p + 0x240, &s) && s == skel;
}

void FindPoseSources(uintptr_t comp, uintptr_t owner, uintptr_t local, uintptr_t skel, int bones)
{
    g_sources.clear();
    g_sourcesOwner = owner;
    g_sourcesSkel = skel;
    g_sourcesCount = bones;
    auto scan = [&](uintptr_t base, const char* name) {
        for (uintptr_t off = 0; off < 0x1000 && g_sources.size() < 64; off += 8)
        {
            uintptr_t p = 0;
            if (Read(base + off, &p) && PoseOfSkeleton(p, skel))
            {
                PoseSource s{base + off, ""};
                snprintf(s.label, sizeof(s.label), "%s+0x%X", name, static_cast<unsigned>(off));
                g_sources.push_back(s);
            }
        }
    };
    scan(owner, "owner");
    if (comp)
        scan(comp, "comp");
    uintptr_t pool = 0, entries = 0;
    unsigned short n = 0;
    if (Read(owner + 0x228, &pool) && pool && Read(pool + 0x18, &entries) && entries && Read(pool + 0x22, &n))
        for (int i = 0; i < n && g_sources.size() < 64; ++i)
        {
            PoseSource s{entries + 16 * static_cast<uintptr_t>(i) + 8, ""};
            snprintf(s.label, sizeof(s.label), "pool %d", i);
            g_sources.push_back(s);
        }
    g_records.assign(static_cast<size_t>(bones) * 8, 0);
    uintptr_t recs = 0;
    if (!Read(skel + 0x70, &recs) || !ReadBytes(recs, g_records.data(), g_records.size() * sizeof(uint16_t)))
        g_records.clear();
    char line[1900];
    int len = snprintf(line, sizeof(line), "skeleton tools: %d pose sources of skeleton %p (Pose source = index):",
                       static_cast<int>(g_sources.size()), reinterpret_cast<void*>(skel));
    for (size_t i = 0; i < g_sources.size() && len < static_cast<int>(sizeof(line)) - 48; ++i)
    {
        uintptr_t p = 0;
        Read(g_sources[i].where, &p);
        len += snprintf(line + len, sizeof(line) - len, " %d %s%s%s", static_cast<int>(i), g_sources[i].label,
                        p == local ? " (graph output)" : "", PoseOfSkeleton(p, skel) ? "" : " (empty)");
    }
    BPVR_LOG("%s", line);
}

// The pose at p in the character's frame, or nullptr (empty, another skeleton's, unreadable).
const std::vector<float>* SourceBones(uintptr_t p, int count, const std::vector<uint16_t>& parents, std::vector<float>& raw,
                                      std::vector<float>& model, PoseHeader* h)
{
    if (!p || !ReadExactPose(p, h) || h->count != count)
        return nullptr;
    raw.resize(static_cast<size_t>(count) * 8);
    if (!ReadBytes(h->bones, raw.data(), raw.size() * sizeof(float)))
        return nullptr;
    if (h->Global() && static_cast<int>(parents.size()) == count)
    {
        WalkParents(parents, raw, &model);
        return &model;
    }
    return &raw;
}

const char* BoneKind(uint16_t type)
{
    switch (type >> 8)
    {
    case 0x01: return "centre";
    case 0x02: return "left";
    case 0x03: return "right";
    case 0x04: return "face";
    default: return "helper";
    }
}

int BoneLod(int b)
{
    const size_t i = 8 * static_cast<size_t>(b);
    return i + 5 < g_records.size() ? ((g_records[i + 5] & 0xFF) >> 4) & 7 : -1;
}
uint16_t BoneType(int b)
{
    const size_t i = 8 * static_cast<size_t>(b);
    return i + 4 < g_records.size() ? g_records[i + 4] : 0;
}
uint32_t BoneId(int b)
{
    const size_t i = 8 * static_cast<size_t>(b);
    return i + 7 < g_records.size() ? (static_cast<uint32_t>(g_records[i + 7]) << 16) | g_records[i + 6] : 0;
}

// BONE NAMES (2026-11-27): the record id (bytes 12-15) is the CRC32 of the bone's name. Matched offline: 17 names
// straight from GRB.exe's strings (Reference, Spine2, Left/RightShoulder, Arm, Hand, Leg, Foot, HandMiddle2,
// Prop_Left/RightHand, Holster_Chest), 42 more from generated HumanIK names (Hips, Spine, Spine1, Neck, Head,
// Prop_Head, ForeArm, UpLeg, ToeBase, the fingers, Holster_Hips / Back). Bones are looked up by name, not index.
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

// The bone's name, or "" (the face and helper bones have names GRB.exe doesn't hold as strings).
const char* BoneName(int b)
{
    const uint32_t id = BoneId(b);
    if (!id)
        return "";
    for (const char* n : kBoneNames)
        if (Crc32(n) == id)
            return n;
    return "";
}

// The index of the bone with this name in the current skeleton, or -1.
int BoneByName(const char* name, int count)
{
    const uint32_t id = Crc32(name);
    for (int b = 0; b < count; ++b)
        if (BoneId(b) == id)
            return b;
    return -1;
}

// bpvr_bones.txt: every bone (index, parent, descendants, kind, LOD, the record's id), its position in the reference
// pose ([owner+0x1F0]) and in the pose the eyes follow now, indented as a tree. Plus the pose sources.
void WriteBoneList(uintptr_t owner, uintptr_t local, const ExactPose& e, const std::vector<float>* current, const char* currentLabel)
{
    const std::string path = ModuleFolder() + "bpvr_bones.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "w") != 0 || !f)
    {
        BPVR_ERROR("bone list: can't write %s", path.c_str());
        return;
    }
    const int n = e.count;
    uintptr_t skel = 0, ref = 0;
    Read(local + 0x240, &skel);
    Read(owner + 0x1F0, &ref);
    static std::vector<float> rawR, modelR;
    PoseHeader hr{};
    const std::vector<float>* reference = SourceBones(ref, n, e.parents, rawR, modelR, &hr);
    fprintf(f, "Breakpoint VR bone list: skeleton %p, %d bones, owner %p.\n", reinterpret_cast<void*>(skel), n, reinterpret_cast<void*>(owner));
    fprintf(f, "Positions in the character's frame (m): x, y forward, z up.\n");
    fprintf(f, "Kind = bone record word 4, high byte (01 centre, 02 left, 03 right, 04 face, else helper). LOD = word 5 bits 4-6.\n");
    fprintf(f, "Id = record bytes 12-15 (probably a name hash).\n\nPose sources (dashboard: Pose source):\n");
    fprintf(f, "  -1  graph output owner+0x1F8 = %p\n", reinterpret_cast<void*>(local));
    for (size_t i = 0; i < g_sources.size(); ++i)
    {
        uintptr_t p = 0;
        PoseHeader h{};
        Read(g_sources[i].where, &p);
        const bool pose = p && ReadExactPose(p, &h) && h.count == n;
        fprintf(f, "  %2d  %-14s = %p %s\n", static_cast<int>(i), g_sources[i].label, reinterpret_cast<void*>(p),
                pose ? (h.Global() ? "parent-relative" : "model space") : "empty / not a pose");
    }
    fprintf(f, "\nNow following: %s\n\n", currentLabel);
    fprintf(f, "Names: the id is the CRC32 of the bone's name; the names GRB.exe or HumanIK naming give are shown.\n");
    fprintf(f, "index parent desc kind    type LOD id       | reference x y z       | following x y z       | tree, name\n");
    std::vector<int> depth(n, 0);
    for (int b = 0; b < n; ++b)
    {
        const uint16_t p = b < static_cast<int>(e.parents.size()) ? e.parents[b] : 0xFFFF;
        depth[b] = p < b ? depth[p] + 1 : 0;
        const size_t r = 8 * static_cast<size_t>(b);
        const int desc = r + 1 < g_records.size() ? g_records[r + 1] : -1;
        char refText[48] = "-", curText[48] = "-";
        if (reference)
            snprintf(refText, sizeof(refText), "%6.3f %6.3f %6.3f", (*reference)[r], (*reference)[r + 1], (*reference)[r + 2]);
        if (current)
            snprintf(curText, sizeof(curText), "%6.3f %6.3f %6.3f", (*current)[r], (*current)[r + 1], (*current)[r + 2]);
        fprintf(f, "%5d %6d %4d %-7s %04X %3d %08X | %-21s | %-21s | %*s%d %s\n", b, p == 0xFFFF ? -1 : static_cast<int>(p), desc,
                BoneKind(BoneType(b)), BoneType(b), BoneLod(b), BoneId(b), refText, curText, 2 * std::min(depth[b], 30), "", b, BoneName(b));
    }
    fclose(f);
    BPVR_LOG("bone list written: %s (%d bones, following %s)", path.c_str(), n, currentLabel);
}

// HEAD ROTATION FROM ANIMATION (2026-11-27, user, live with the skeleton tools: "I put the camera on one of the
// bones extending into the face, 198. The position followed exactly, it's the lack of copying the rotation that was
// the issue"). Bone 160 is the skull's pivot: the head nods about it without moving it. So the head's animated
// ROTATION is handed to the view: the rotation bone (the chosen Head bone, else the auto cluster's top bone) in model
// space, against a NEUTRAL -- its orientation learned while the player stands still upright (under 0.3 m/s, the bone
// above 1.4 m; ~2 s blend), re-taken on Recenter. Delta = q * conj(neutral) in model space, then through the
// character's rotation into the world: B * delta * conj(B). The stereo path pre-multiplies it onto the headset's
// rotation (settings::kHeadRotationFromAnimation, kHeadRotationStrength).
struct HeadTurn
{
    uintptr_t owner = 0;
    int bone = -1, source = -2;
    bool haveNeutral = false, standingNeutral = false;
    float neutral[4] = {0, 0, 0, 1};
    double last[3] = {};
    unsigned long long lastTick = 0;
};
HeadTurn g_turn;
float g_headDelta[4] = {0, 0, 0, 1};
unsigned long long g_headDeltaTick = 0;
float g_headTurnDeg = 0.0f;
bool g_resetNeutral = false;

void NormalizeQuat(float q[4])
{
    const float len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (len < 1e-6f)
    {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
        return;
    }
    for (int k = 0; k < 4; ++k)
        q[k] /= len;
}

float g_headDeltaModel[4] = {0, 0, 0, 1}; // the same turn in model space (q * conj(neutral))

// qIn = the rotation bone's model rotation (as animated), height = its model z.
// drift: once taken standing still, the neutral keeps easing toward the animated head while standing still (the view's
// "head rotation from animation"). The head lock passes false (2026-11-28, user: "the head still played its animation
// even at 0" -- the easing let the idle animation through, ~2 s behind): its neutral is taken once, and on Recenter.
void UpdateHeadTurnQ(uintptr_t owner, int source, int bone, const float qIn[4], float height, const PoseHeader& frame, const double player[3],
                     bool learn, bool drift = true)
{
    HeadTurn& t = g_turn;
    if (t.owner != owner || t.bone != bone || t.source != source)
    {
        t = HeadTurn{};
        t.owner = owner;
        t.bone = bone;
        t.source = source;
    }
    float q[4];
    memcpy(q, qIn, sizeof(q));
    NormalizeQuat(q);
    const unsigned long long now = GetTickCount64();
    const double dt = t.lastTick ? (now - t.lastTick) / 1000.0 : 0.0;
    const double speed = dt > 0.0 && dt < 0.5 ? std::hypot(player[0] - t.last[0], player[1] - t.last[1]) / dt : 99.0;
    t.lastTick = now;
    memcpy(t.last, player, sizeof(t.last));
    const bool standingStill = learn && speed < 0.3 && height > 1.4f;
    const bool reset = g_resetNeutral;
    if (reset || !t.haveNeutral || (standingStill && !t.standingNeutral))
    {
        memcpy(t.neutral, q, sizeof(q));
        BPVR_LOG("head rotation: neutral of bone %d taken %s", bone,
                 reset ? "at the recenter" : standingStill ? "standing still" : "for now (learned again when the player stands still)");
        t.haveNeutral = true;
        t.standingNeutral = reset || standingStill;
        g_resetNeutral = false;
    }
    else if (standingStill && drift)
    {
        // Toward the current orientation, ~2 s (the same hemisphere first).
        const float dot = q[0] * t.neutral[0] + q[1] * t.neutral[1] + q[2] * t.neutral[2] + q[3] * t.neutral[3];
        const float sign = dot < 0.0f ? -1.0f : 1.0f;
        const float a = static_cast<float>(1.0 - std::exp(-dt / 2.0));
        for (int k = 0; k < 4; ++k)
            t.neutral[k] += (sign * q[k] - t.neutral[k]) * a;
        NormalizeQuat(t.neutral);
    }
    const float inv[4] = {-t.neutral[0], -t.neutral[1], -t.neutral[2], t.neutral[3]};
    float dModel[4], tmp[4], dWorld[4];
    QuatMul(q, inv, dModel);
    NormalizeQuat(dModel);
    if (dModel[3] < 0.0f)
        for (float& v : dModel)
            v = -v;
    memcpy(g_headDeltaModel, dModel, sizeof(dModel));
    const float bInv[4] = {-frame.rot[0], -frame.rot[1], -frame.rot[2], frame.rot[3]};
    QuatMul(frame.rot, dModel, tmp);
    QuatMul(tmp, bInv, dWorld);
    NormalizeQuat(dWorld);
    if (dWorld[3] < 0.0f)
        for (float& v : dWorld)
            v = -v;
    memcpy(g_headDelta, dWorld, sizeof(dWorld));
    g_headDeltaTick = now;
    g_headTurnDeg = 2.0f * std::acos(std::min(1.0f, dWorld[3])) * 57.29578f;
}

void UpdateHeadTurn(uintptr_t owner, int source, int bone, const std::vector<float>& bones, const PoseHeader& frame, const double player[3],
                    bool learn = true)
{
    if (bone < 0 || 8 * static_cast<size_t>(bone) + 7 >= bones.size())
        return;
    UpdateHeadTurnQ(owner, source, bone, &bones[8 * static_cast<size_t>(bone) + 4], bones[8 * static_cast<size_t>(bone) + 2], frame, player,
                    learn);
}

// ==== POSE EDITS AFTER THE GRAPH: HEAD LOCK AND ARM IK (2026-11-28) ====
// Live 09:08 (first head lock): writing the Head bone at our frame callback never showed. The graph rewrote it every
// frame (our write held in 0 of ~240), and the rendered head stayed animated: the body is skinned from the pose
// BETWEEN the graph's evaluation and our callback. The animation update GRB.exe+AFD1C0 evaluates the player's graph
// with a virtual call, [[comp+0xE0]]+0x58 (graph, ctx), and right after it hands [owner+0x1F8] on (GRB.exe+AE91E0,
// the post-update callback at comp+0x320, the pose user GRB.exe+AF9CF0, the pool release GRB.exe+AF0F30). So the
// player's graph object gets its OWN COPY of its vtable with slot 0x58 replaced (a data pointer swap; no game code
// patched). Ours calls the original, then edits [owner+0x1F8] in place, on whatever thread the evaluation ran:
//   HEAD LOCK (kHeadFollowsHeadset; user: "let's first try locking our head bone rotation to our own"): the Head bone's
//     model rotation = rel * D^s * neutral. rel = conj(B) * V (where the view looks, in the character's frame,
//     capped at kHeadLookMaxDeg); D = animated * conj(neutral), the animation's own head turn; s = Animation
//     rotation strength when "Head rotation from animation" is on, else 0 (user: the strength should say how much of
//     the animation stays on the bone with the head lock on).
//   ARM IK (kArmIk): two-bone IK on Arm / ForeArm / Hand per side, the hand to its controller. The elbow stays in the
//     animation's bend plane. The weapon rides Prop_RightHand (a child of RightHand), so it follows the hand. Until
//     "Calibrate hands" the wrist goes to the controller's origin and the hand keeps its animated rotation; after it,
//     the controller -> hand offset (position and rotation) taken at the press is kept.
// The game thread (IkFrame, from ExactHeadPoint) hands the targets over in the character's frame. The hook hands
// back the animation's own head and hands (before our edits): the head's neutral and the calibration need those,
// since the game thread's own read of the pose now sees our edits.
struct IkHand
{
    bool valid = false, rotValid = false;
    float pos[3] = {};
    float grab[3] = {}; // GRAB POINT: where grabs test from (character frame)
    float rot[4] = {0, 0, 0, 1};
};
// The game's in-hand weapon bone's name hash (the drawn gun's link +0x20; bone 460 with 588 bones, 468 with NVGs).
constexpr uint32_t kGunInHandHash = 0x08B4DDD5;
struct IkShared
{
    uintptr_t owner = 0;
    std::vector<uint16_t> parents;
    int head = -1, neck = -1;
    int arm[2] = {-1, -1}, fore[2] = {-1, -1}, hand[2] = {-1, -1}; // [0] left, [1] right
    // game thread -> hook
    bool headOn = false, haveNeutral = false;
    float headRel[4] = {0, 0, 0, 1}, neutral[4] = {0, 0, 0, 1};
    float animShare = 0.0f;
    bool armsOn = false;
    IkHand target[2];
    // hook -> game thread: the animation's own values
    unsigned long long cleanTick = 0;
    float cleanHead[4] = {0, 0, 0, 1};
    float cleanHeadZ = 0.0f;
    float cleanHandPos[2][3] = {};
    float cleanHandRot[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    long long calls = 0, edits = 0;
    // Arm IK diagnostics (per side): solved frames, the reach (target distance / arm length), and the forearm's local
    // rotation we wrote -- the game thread checks at the frame callback whether it is still in the pose (if not,
    // something after the graph, e.g. the game's own hand IK, overwrote it).
    long long ikSolved[2] = {}, ikFailed[2] = {};
    float ikReach[2] = {};
    float writtenFore[2][4] = {};
    bool haveWrittenFore[2] = {};
    // WEAPON SOCKET: Prop_RightHand (the gun's attach bone) at the weapon hand's controller.
    int prop = -1, propLeft = -1; // Prop_RightHand, Prop_LeftHand (the palm points)
    int propHand[2] = {-1, -1};          // Prop_LeftHand / Prop_RightHand (MAGAZINE DROP HOLD: the dropped magazine's bone)
    // BONE MOTION LOG (settings::kBoneMotionLog, test, 2026-12-03): the player's movement (IkFrame: speed m/s, sector
    // 0 still, 1 forward, 2 left, 3 right, 4 back, -1 between) and, per bone of the head's parent chain (head first),
    // the animation's own motion at the capture point.
    float moveSpeed = 0.0f;
    int moveSector = -1;
    struct ChainMotion
    {
        int bone = -1;
        float lastQ[4] = {0, 0, 0, 1}, lastP[3] = {};
        bool have = false;
        double yaw[5] = {};      // own yaw (deg) summed per sector
        double turn[2] = {};     // own rotation change per frame (deg) summed: still, moving
        double shift[2] = {};    // local position change per frame (cm) summed: still, moving
    };
    std::vector<ChainMotion> headChain;
    long long chainN[5] = {}, chainMoveN[2] = {};
    float capsuleYawRel = 0.0f;          // the capsule's yaw against the game camera (deg, + left; IkFrame)
    bool capsuleYawRelValid = false;
    double chainCapsule[5] = {};         // capsuleYawRel summed per sector
    bool weaponOn = false;
    // (2026-12-03) the weapon socket target (IkHand weapon) and its prop bookkeeping are gone with the socket.
    float cleanPropRot[4] = {0, 0, 0, 1};
    // The model-space pose at [owner+0x200] (component +0x168 converts it over [owner+0x1F8]): its state, and our
    // mirrored writes into it.
    std::vector<uint16_t> desc;          // descendant count per bone (skeleton record word 1; subtrees are contiguous)
    int modelCount = -1;
    unsigned modelFlags = 0;
    std::vector<float> lastRaw; // AFTER US: the local pose as the last edit point left it
    int lastRawPoint = -1;
    unsigned long long lastRawTick = 0;
    long long mirrored = 0;
    // THE GUN (game.cpp GUN ATTACHMENT): the gun's attachment link re-pointed at a bone we choose, with our offset.
    uintptr_t entity = 0;
    float cleanPropPos[3] = {};
    uintptr_t gunNode = 0;
    std::vector<uint32_t> boneHash;      // per bone, the skeleton record's hash (words 6-7; the link keeps it at +0x20)
    long long rootHeld = 0;              // edit points where it was held (log)
    float rootMin[3] = {1e9f, 1e9f, 1e9f}, rootMax[3] = {-1e9f, -1e9f, -1e9f}; // ROOT: the animation's root position range (log)
    float rootTurnMax = 0.0f;            // and its largest turn away from the facing, degrees (log)
    float rootFacing = 0.0f;             // the model's base facing (kRootBaseFacing, a constant since 2026-12-03)
    bool haveRootFacing = false;
    // BODY VS CAMERA TIMING (test, 2026-12-04): the player position at our last pose edit, and the stats against the
    // head-point read (IkFrame).
    double editPlayer[3] = {}, cbPrevPlayer[3] = {};
    bool haveEditPlayer = false, haveCbPrev = false;
    long long timingMoving = 0, timingStill = 0;
    double timingSpeed = 0.0, timingAlong = 0.0, timingAcross = 0.0, timingAlongMax = 0.0, timingStillGap = 0.0;
    float animRoot[8] = {}, rootLastOut[8] = {};    // the animation's root this frame; the root as our edits last left it
    bool haveAnimRoot = false, haveRootLastOut = false;
    int gunInHandBone = -1;              // the bone with kGunInHandHash (the game's in-hand weapon bone) in this skeleton
    long long animOffApplied = 0, animOffFailed = 0; // ANIMATION OFF: edit points where the reference pose went in / didn't
    // BODY PARTS (settings::kAnimKeep): each bone's part, from the skeleton's structure (BuildBodyParts).
    std::vector<uint8_t> part;
    int hips = -1, spine = -1, chest = -1, shoulder[2] = {-1, -1};
    int legs = -1; // the bone named Hips (the legs rig, the root's other child; SHOOTER STANCE LEGS)
    // BODY OFFSETS: relative edits (root position, spine turn, shoulder positions, head turn) are applied at every
    // edit point, so each remembers the local it started from and what it wrote: a bone that still holds our write
    // (not re-animated since) starts from the remembered base, not from our own result.
    struct RelEdit
    {
        bool have = false;
        float written[7] = {}, base[7] = {}; // pos xyz, rot xyzw
    };
    RelEdit relRoot, relSpine, relShoulder[2], relHead, relHips; // (relHips: CROUCH IK's drop)
    float bodyOffApplied[3] = {}; // the root offset in the pose now (character frame), taken off the head point
    unsigned long long bodyOffTick = 0;
    uintptr_t ownerHandle = 0;    // the handle object attachments to the owner point at (the gun link's +0x18)
    float frameRot[4] = {0, 0, 0, 1}; // the character's rotation (game thread)
    uint32_t gunGameHash = 0;     // the hash of the bone the game holds the gun on (for the mesh list's search)
    // GUN DRIVE (IkFrame): the game's gun bone, driven at point 6 from the attach bone * our offset, put back at the
    // frame callback.
    int gunDriveBone = -1, gunAttach = -1;
    float gunOffPos[3] = {}, gunOffRot[4] = {0, 0, 0, 1};
    int gunSavedBone = -1;               // >= 0: gunSaved holds that bone's own local, to put back
    float gunSaved[8] = {}, gunWritten[8] = {};
    long long gunDrives = 0;
    // GUN GRIP (IkFrame): the gun's wb-HandRight in the gun's own frame (pos xyz, rot xyzw), this frame.
    bool gunGripValid = false;
    float gunGrip[7] = {0, 0, 0, 0, 0, 0, 1};
    // TWO-HANDED GRIP (2026-12-02, from MOHW VR): the gun's wb-HandLeft in its own frame; the off hand holding it; the
    // gun's model transform as last driven (for the grab test); the weapon side.
    bool gunHandLeftValid = false;
    float gunHandLeft[7] = {0, 0, 0, 0, 0, 0, 1};
    // HANDS ON THE GUN (2026-12-10, user: "tie the hand mesh to their original socketed positions on the weapons like we do
    // in MOHW"): each hand in the gun's frame as the game's own animation holds it (pos xyz, rot xyzw), low-passed.
    float animHandRel[2][7] = {{0, 0, 0, 0, 0, 0, 1}, {0, 0, 0, 0, 0, 0, 1}};
    bool animHandRelValid[2] = {};
    bool twoHanded = false, gunRootValid = false;
    float gunRoot[7] = {0, 0, 0, 0, 0, 0, 1};
    int weaponSide = 1;
    // HAND BASE (ComputeHandBase): per hand, the bone rotation that lines the hand up with the controller.
    bool haveHandBase[2] = {};
    float handBase[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    bool haveRefHead = false;           // HEAD BASE: the head bone's model rotation in the reference pose
    float refHead[4] = {0, 0, 0, 1};
    // HEAD STICKS: the head's local position under the neck and the neck's under its parent, in the reference pose.
    bool haveRefHeadLocal = false;
    float refHeadLocal[3] = {}, refNeckLocal[3] = {};
    long long headStuck = 0;            // frames the head was placed at the camera (log)
    float headOffMax = 0.0f;            // the most the moved bone went off its rest place (log), m
    // MANUAL RELOAD (2026-12-02): body bones for the chest pouches; at point 6, the chest (Spine2) and the body's
    // forward / up in the character's frame (forward from the feet to the toes, up from the hips to the neck).
    int spine2 = -1, holsterChest = -1, foot[2] = {-1, -1}, toe[2] = {-1, -1};
    int upLeg[2] = {-1, -1}, leg[2] = {-1, -1}; // CROUCH IK: thigh, calf (by name)
    float crouchDrop = 0.0f;                    // CROUCH IK: the head drop the body made this frame (m)
    float leanShift[3] = {};                    // LEAN + CROUCH IK: how far they moved the head this frame (character frame, m)
    bool chestValid = false;
    float chestPos[3] = {}, bodyFwd[3] = {0, 1, 0}, bodyUp[3] = {0, 0, 1}, holsterChestPos[3] = {};
    // BODY SLOTS (settings.h): each box's centre in the character's frame and the boxes' rotation (the body's facing), from the
    // last stage; the slot each hand holds (-1 none).
    float slotCenter[settings::kSlotCount][3] = {};
    float slotQ[settings::kSlotCount][4] = {}; // each box's rotation (character frame): the chest's or the hips' (2026-12-10)
    bool slotValid = false;
    int slotHeld[2] = {-1, -1};
    // WEAPON PROFILES: the magazine box [0] and the secondary grip box [1] (character frame; the gun's rotation), when last set.
    float gunBoxCenter[2][3] = {};
    float gunBoxQ[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    unsigned long long gunBoxTick[2] = {};
};
std::mutex g_ikMutex;
IkShared g_ik;
// In the hands: the game holds the gun on its in-hand weapon bone (found by hash; any bone when the hash is missing).
bool GunInHand(const IkShared& s, int bone) { return bone >= 0 && (s.gunInHandBone < 0 || bone == s.gunInHandBone); }

void QConj(const float q[4], float out[4])
{
    out[0] = -q[0];
    out[1] = -q[1];
    out[2] = -q[2];
    out[3] = q[3];
}

// Shortest rotation taking direction a onto direction b (both non-zero).
void QFromTo(const float aIn[3], const float bIn[3], float out[4])
{
    float a[3], b[3];
    const float la = std::sqrt(aIn[0] * aIn[0] + aIn[1] * aIn[1] + aIn[2] * aIn[2]);
    const float lb = std::sqrt(bIn[0] * bIn[0] + bIn[1] * bIn[1] + bIn[2] * bIn[2]);
    if (la < 1e-6f || lb < 1e-6f)
    {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
        return;
    }
    for (int k = 0; k < 3; ++k)
    {
        a[k] = aIn[k] / la;
        b[k] = bIn[k] / lb;
    }
    const float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    if (d < -0.9999f)
    {
        // Opposite: half a turn about any axis perpendicular to a.
        float axis[3] = {0.0f, -a[2], a[1]};
        if (std::fabs(a[0]) > 0.9f)
        {
            axis[0] = a[2];
            axis[1] = 0.0f;
            axis[2] = -a[0];
        }
        const float l = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
        out[0] = axis[0] / l;
        out[1] = axis[1] / l;
        out[2] = axis[2] / l;
        out[3] = 0.0f;
        return;
    }
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
    out[3] = 1.0f + d;
    NormalizeQuat(out);
}

// Rotation q scaled toward identity by t (0 = none, 1 = all of it).
void QScale(const float q[4], float t, float out[4])
{
    float s[4];
    memcpy(s, q, sizeof(s));
    if (s[3] < 0.0f)
        for (float& v : s)
            v = -v;
    const float w = std::min(1.0f, s[3]);
    const float angle = 2.0f * std::acos(w);
    const float sn = std::sqrt(std::max(0.0f, 1.0f - w * w));
    if (sn < 1e-6f || t <= 0.0f)
    {
        out[0] = out[1] = out[2] = 0.0f;
        out[3] = 1.0f;
        return;
    }
    const float half = 0.5f * angle * std::min(t, 1.0f);
    for (int k = 0; k < 3; ++k)
        out[k] = s[k] / sn * std::sin(half);
    out[3] = std::cos(half);
}

// Writes bone b's local rotation into the pose (and into raw).
bool WriteLocalRot(uintptr_t bones, std::vector<float>& raw, int b, const float q[4])
{
    float n[4];
    memcpy(n, q, sizeof(n));
    NormalizeQuat(n);
    memcpy(&raw[8 * static_cast<size_t>(b) + 4], n, sizeof(n));
    return WriteBytes(bones + 0x20 * static_cast<uintptr_t>(b) + 0x10, n, sizeof(n));
}

// Two-bone IK for one side, model space: model = the walked pose (positions, rotations), target = the hand's.
bool ArmIk(IkShared& s, int side, const std::vector<float>& model, std::vector<float>& raw, uintptr_t bones)
{
    const int arm = s.arm[side], fore = s.fore[side], hand = s.hand[side];
    if (arm < 0 || fore < 0 || hand < 0 || s.parents[arm] == 0xFFFF)
        return false;
    const IkHand& t = s.target[side];
    auto P = [&](int b) { return &model[8 * static_cast<size_t>(b)]; };
    auto R = [&](int b) { return &model[8 * static_cast<size_t>(b) + 4]; };
    const float* S = P(arm);
    const float* E = P(fore);
    const float* W = P(hand);
    float se[3], ew[3], st[3];
    for (int k = 0; k < 3; ++k)
    {
        se[k] = E[k] - S[k];
        ew[k] = W[k] - E[k];
        st[k] = t.pos[k] - S[k];
    }
    const float a = std::sqrt(se[0] * se[0] + se[1] * se[1] + se[2] * se[2]);
    const float b = std::sqrt(ew[0] * ew[0] + ew[1] * ew[1] + ew[2] * ew[2]);
    float d = std::sqrt(st[0] * st[0] + st[1] * st[1] + st[2] * st[2]);
    if (a < 0.02f || b < 0.02f || d < 1e-4f)
    {
        ++s.ikFailed[side];
        return false;
    }
    s.ikReach[side] = d / (a + b);
    d = std::min(std::max(d, std::fabs(a - b) + 0.01f), a + b - 0.002f);
    float u[3];
    for (int k = 0; k < 3; ++k)
        u[k] = st[k] / std::sqrt(st[0] * st[0] + st[1] * st[1] + st[2] * st[2]);
    // The bend plane: the animated elbow off the shoulder -> target line (else downward).
    const float du = se[0] * u[0] + se[1] * u[1] + se[2] * u[2];
    float v[3] = {se[0] - u[0] * du, se[1] - u[1] * du, se[2] - u[2] * du};
    float lv = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (lv < 1e-3f)
    {
        const float down[3] = {0.0f, 0.0f, -1.0f};
        const float dd = down[0] * u[0] + down[1] * u[1] + down[2] * u[2];
        for (int k = 0; k < 3; ++k)
            v[k] = down[k] - u[k] * dd;
        lv = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (lv < 1e-3f)
        {
            ++s.ikFailed[side];
            return false;
        }
    }
    for (float& x : v)
        x /= lv;
    const float cosA = std::min(1.0f, std::max(-1.0f, (a * a + d * d - b * b) / (2.0f * a * d)));
    const float sinA = std::sqrt(std::max(0.0f, 1.0f - cosA * cosA));
    float e2[3], w2[3], se2[3], ew2[3];
    for (int k = 0; k < 3; ++k)
    {
        e2[k] = S[k] + a * (cosA * u[k] + sinA * v[k]);
        w2[k] = S[k] + d * u[k];
        se2[k] = e2[k] - S[k];
        ew2[k] = w2[k] - e2[k];
    }
    float r1[4], armRot[4], foreDir[3], r2[4], r21[4], foreRot[4], handRot[4], tmp[4];
    QFromTo(se, se2, r1);
    QuatMul(r1, R(arm), armRot);
    QuatRotate(r1, ew, foreDir);
    QFromTo(foreDir, ew2, r2);
    QuatMul(r2, r1, r21);
    QuatMul(r21, R(fore), foreRot);
    if (t.rotValid)
        memcpy(handRot, t.rot, sizeof(handRot));
    else
        QuatMul(r21, R(hand), handRot); // the animated hand, carried with the forearm
    // Locals: parent^-1 * model.
    float inv[4], local[4];
    QConj(R(s.parents[arm]), inv);
    QuatMul(inv, armRot, local);
    WriteLocalRot(bones, raw, arm, local);
    QConj(armRot, inv);
    QuatMul(inv, foreRot, local);
    WriteLocalRot(bones, raw, fore, local);
    memcpy(s.writtenFore[side], &raw[8 * static_cast<size_t>(fore) + 4], sizeof(s.writtenFore[side]));
    s.haveWrittenFore[side] = true;
    QConj(foreRot, inv);
    QuatMul(inv, handRot, tmp);
    WriteLocalRot(bones, raw, hand, tmp);
    ++s.ikSolved[side];
    return true;
}

// EDIT POINTS (2026-11-28). Live 09:44: the head held (graph slot 0x58), but our ForeArm / Hand were gone again by the
// frame callback in every frame (0 of ~245) while the upper arm mostly held: a later stage re-solves the lower arm and
// hand (the game's own weapon-hold IK, most likely). The animation component's vtable (GRB.exe+4646620) runs the
// stages: +0x270 -> GRB.exe+AFBC30(comp, 0), the main update (its own graph evaluation [[comp+0xE0]]+0x50 and
// GRB.exe+AB2230 writes into [owner+0x1F8]); +0x280 -> GRB.exe+AFD1C0, the bones update (graph +0x58). So the edits
// are applied after each of: graph +0x58 (POINT 0: also takes the animation's own head / hands), graph +0x50, and
// the component's +0x270 / +0x280 (its own vtable copy). The arm IK reads the pose as it is then, so the last one wins.
// Head (2026-11-28): with the head lock the strength says how much of the animation's turn stays on the head (D^s).
// The Head's POSITION is no longer written (live 11:57: with strength 0 the Head bone sat 0.16-0.80 m above the
// player's feet while the Neck was at 1.54 m, and the user saw the body lean forward out from under the head): the
// graph most likely doesn't rewrite that bone's local translation each frame, so our write fed back into the next frame's "clean"
// head and the head stayed put in the character's frame while the body moved. The head now rides the neck again.
// WEAPON SOCKET (2026-11-28, user: "Maybe we just need to attach to the weapon's grip socket, and if there is ik
// already the arm might solve for itself"): Prop_RightHand (the gun's attach bone, child of RightHand) gets the local
// that puts it at the weapon hand's controller (rotation from Calibrate hands, else the animated one). Live 11:56-11:57
// our forearm survived to the frame callback in 0 of ~245 frames for most of the run (all of them for ~20 s): a
// later stage re-solves the arms, most likely to the gun, so the gun is what has to move.
constexpr int kEditPoints = 8;
const char* const kEditPointNames[kEditPoints] = {"graph +0x58",      "graph +0x50", "component +0x270", "component +0x280",
                                                  "graph +0x60",      "graph +0x68", "component +0x168", "clip component +0x280"};
// Which object each point's slot is on: 0 the graph, 1 the animation component, 2 the clip-sampler component.
constexpr int kPointObject[kEditPoints] = {0, 0, 1, 1, 0, 0, 1, 2};
constexpr int kPointSlot[kEditPoints] = {0x58, 0x50, 0x270, 0x280, 0x60, 0x68, 0x168, 0x280};
// After the second graph pass (component +0x168 converts the model pose [owner+0x200] back over [owner+0x1F8]), our
// edits are also mirrored into [owner+0x200], in case the skinning or the gun's attachment reads that one.
constexpr bool kPointMirrorsModel[kEditPoints] = {false, false, false, false, false, false, true, true};
// EDIT AT THE LAST STAGE ONLY (permanent since 2026-12-03): the last stage of the frame (component +0x168; the clip
// component's +0x280 has never run).
constexpr int kLastEditPoint = 6;
// ROOT MODE: the model's base facing, the root's rotation about up without the animation's turn (90 deg in every log).
constexpr float kRootBaseFacing = 1.5707963f;
long long g_pointCalls[kEditPoints] = {};

// Writes bone b's local position into the pose (and into raw).
bool WriteLocalPos(uintptr_t bones, std::vector<float>& raw, int b, const float p[3])
{
    memcpy(&raw[8 * static_cast<size_t>(b)], p, 3 * sizeof(float));
    return WriteBytes(bones + 0x20 * static_cast<uintptr_t>(b), p, 3 * sizeof(float));
}

// BODY PARTS (settings::kAnimKeep): from the structure, not names, except the arms (live 2026-11-28 skeleton: root 0;
// 1..72 another rig; hips 73 -> spine 74 -> chest 75; neck 159 -> Head 160 (face 161..356); shoulders 76 / 372;
// weapon bones 458..464 and the gear rig 495.. off the chest; legs = the hips' other children). 0 root, hips, other
// rigs; 1 legs; 2 torso (the spine chain from below the hips to the chest); 3 neck and head (the neck's subtree but
// the face); 4 face (the Head bone's descendants); 5 / 6 the shoulders' subtrees; 7 everything else under the spine
// (gear, weapon bones).
void BuildBodyParts(IkShared& s, int n)
{
    s.part.assign(static_cast<size_t>(n), 0);
    s.hips = s.spine = s.chest = s.legs = -1;
    s.shoulder[0] = s.shoulder[1] = -1;
    if (s.neck < 0 || s.head < 0 || static_cast<int>(s.desc.size()) != n || static_cast<int>(s.parents.size()) != n)
        return;
    auto parent = [&](int b) { return b >= 0 && s.parents[b] != 0xFFFF ? static_cast<int>(s.parents[b]) : -1; };
    auto mark = [&](int r, uint8_t p) {
        if (r < 0)
            return;
        for (int b = r, last = std::min(n - 1, r + static_cast<int>(s.desc[r])); b <= last; ++b)
            s.part[b] = p;
    };
    s.chest = parent(s.neck);
    std::vector<int> chain; // chest .. root
    for (int b = s.chest; b >= 0 && chain.size() < 64; b = parent(b))
        chain.push_back(b);
    if (chain.size() < 3)
        return;
    s.hips = chain[chain.size() - 2]; // the root's child on the way to the chest
    s.spine = chain[chain.size() - 3];
    mark(s.hips, 1);  // legs (the rest below is overwritten)
    mark(s.spine, 7); // gear / weapon (the torso chain, neck and arms overwritten next)
    for (size_t i = 0; i + 2 < chain.size(); ++i)
        s.part[chain[i]] = 2;
    mark(s.neck, 3);
    mark(s.head, 4);
    s.part[s.head] = 3;
    const char* arms[2] = {"LeftArm", "RightArm"};
    for (int side = 0; side < 2; ++side)
    {
        const int arm = BoneByName(arms[side], n);
        s.shoulder[side] = parent(arm);
        mark(s.shoulder[side], static_cast<uint8_t>(5 + side));
    }
    s.part[s.hips] = 0;
    // The legs: the rig under the bone named Hips (live mesh list 2026-11-28: bone 1 = Hips, 1..72 its subtree, with
    // the thigh holster at 46), when it is not on the chest's chain.
    const int legs = BoneByName("Hips", n);
    if (legs >= 0 && std::find(chain.begin(), chain.end(), legs) == chain.end())
    {
        mark(legs, 1);
        s.legs = parent(legs) == 0 ? legs : -1;
    }
    else
        s.legs = -1;
    // Fingers: each hand bone's descendants but the Prop_*Hand sockets (the gun's attach point stays with the arm).
    const char* hands[2] = {"LeftHand", "RightHand"};
    const char* props[2] = {"Prop_LeftHand", "Prop_RightHand"};
    for (int side = 0; side < 2; ++side)
    {
        const int hand = BoneByName(hands[side], n);
        if (hand < 0)
            continue;
        mark(hand, static_cast<uint8_t>(8 + side));
        s.part[hand] = static_cast<uint8_t>(5 + side);
        const int prop = BoneByName(props[side], n);
        s.propHand[side] = prop;
        if (prop >= 0)
            s.part[prop] = static_cast<uint8_t>(5 + side);
    }
    int count[settings::kBodyParts] = {};
    for (uint8_t p : s.part)
        ++count[p];
    BPVR_LOG("body parts: hips %d, spine %d, chest %d, neck %d, head %d, shoulders %d / %d; bones per part: root+other %d, legs %d, torso %d, "
             "neck+head %d, face %d, left arm %d, right arm %d, gear+weapon %d, left fingers %d, right fingers %d",
             s.hips, s.spine, s.chest, s.neck, s.head, s.shoulder[0], s.shoulder[1], count[0], count[1], count[2], count[3], count[4], count[5],
             count[6], count[7], count[8], count[9]);
}

// MESH LIST (2026-11-28, user: "can you find the mesh list so we can turn off things like the tongue, eyes, eyelids,
// mouth, ears, face"). The game's classes have no RTTI, so this writes what can be found by structure, for reading
// next to the game's code: bpvr_meshes.txt next to the DLL with (1) the player entity's components (vtable, first
// qwords) and (2) every entity ATTACHED to our animated owner: the links (THE GUN above: type 2, the owner's handle
// at +0x18, bone at +0x24) found by scanning the game's memory for that handle, each checked by its entity pointing
// back at it ([entity+0x10] == link), with the bone it hangs from and the entity's components. The hat, glasses,
// gear and gun should be among them; the head and body meshes are most likely components of the player entity.
void DumpEntityComponents(FILE* f, uintptr_t e, const double player[3])
{
    double pos[3] = {};
    uintptr_t comps = 0, link = 0;
    unsigned short count = 0;
    ReadBytes(e + 0x20, pos, sizeof(pos));
    Read(e + 0x10, &link);
    Read(e + 0x90, &comps);
    Read(e + 0x9A, &count);
    fprintf(f, "  entity %p, vtable GRB.exe+%llX, at %.2f %.2f %.2f from the player, link %p, %u components\n", reinterpret_cast<void*>(e),
            [&] {
                uintptr_t vt = 0;
                Read(e, &vt);
                return vt >= Base() ? static_cast<unsigned long long>(vt - Base()) : 0ull;
            }(),
            pos[0] - player[0], pos[1] - player[1], pos[2] - player[2], reinterpret_cast<void*>(link), count);
    for (unsigned i = 0; comps && i < count && i < 128; ++i)
    {
        uintptr_t c = 0, vt = 0;
        uint64_t q[8] = {};
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !Read(c, &vt))
            continue;
        ReadBytes(c, q, sizeof(q));
        fprintf(f, "    [%2u] %p vtable GRB.exe+%llX | %016llX %016llX %016llX %016llX %016llX %016llX %016llX\n", i, reinterpret_cast<void*>(c),
                vt >= Base() ? static_cast<unsigned long long>(vt - Base()) : 0ull, static_cast<unsigned long long>(q[1]),
                static_cast<unsigned long long>(q[2]), static_cast<unsigned long long>(q[3]), static_cast<unsigned long long>(q[4]),
                static_cast<unsigned long long>(q[5]), static_cast<unsigned long long>(q[6]), static_cast<unsigned long long>(q[7]));
        if (vt == Base() + 0x45E2BD0 && q[7])
        {
            // A body mesh piece (MESH HIDE): its resource (+0x38) -- the address changes per launch; something in it
            // should not (2026-11-29, user: the pieces' order changes per launch). Two launches compared find it.
            uint64_t r[12] = {};
            ReadBytes(static_cast<uintptr_t>(q[7]), r, sizeof(r));
            fprintf(f, "         resource %016llX: %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX\n",
                    static_cast<unsigned long long>(q[7]), static_cast<unsigned long long>(r[0]), static_cast<unsigned long long>(r[1]),
                    static_cast<unsigned long long>(r[2]), static_cast<unsigned long long>(r[3]), static_cast<unsigned long long>(r[4]),
                    static_cast<unsigned long long>(r[5]), static_cast<unsigned long long>(r[6]), static_cast<unsigned long long>(r[7]),
                    static_cast<unsigned long long>(r[8]), static_cast<unsigned long long>(r[9]), static_cast<unsigned long long>(r[10]),
                    static_cast<unsigned long long>(r[11]));
            // LOD (2026-12-11, the NVG glass -- user: "I wonder its also an LOD feature"; the optic glass is its LOD 0):
            // render node +0x40, its LOD now (node +0x74 low 3 bits; +0x84 low 29 = picked, bit 31 in range), the mesh
            // resource node +0x28 and its LOD distance table +0x180 (7 floats), the piece flags +0x58.
            uintptr_t node = 0, mesh = 0;
            uint32_t lod = 0, picked = 0, flags = 0;
            float table[7] = {};
            Read(c + 0x58, &flags);
            if (Read(c + 0x40, &node) && node && Read(node + 0x74, &lod) && Read(node + 0x84, &picked) && Read(node + 0x28, &mesh) && mesh)
                ReadBytes(mesh + 0x180, table, sizeof(table));
            fprintf(f, "         lod: node %p LOD %u (picked %u%s), mesh %p, LOD distances %.2f %.2f %.2f %.2f %.2f %.2f %.2f, flags %08X\n",
                    reinterpret_cast<void*>(node), lod & 7u, picked & 0x1FFFFFFFu, (picked & 0x80000000u) ? ", in range" : "", reinterpret_cast<void*>(mesh),
                    table[0], table[1], table[2], table[3], table[4], table[5], table[6], flags);
        }
    }
}

void MeshListThread(uintptr_t entity, uintptr_t owner, uintptr_t handle, std::array<double, 3> playerPos, int boneCount, uintptr_t gunEntity,
                    uint32_t gunHash, uintptr_t gunLink, short gunBone)
{
    const double* player = playerPos.data();
    const std::string path = ModuleFolder() + "bpvr_meshes.txt";
    // (2026-12-11: the previous list is kept as bpvr_meshes_prev.txt, so two presses compare -- e.g. the NVG up and down.)
    MoveFileExA((ModuleFolder() + "bpvr_meshes_prev.txt").c_str(), (ModuleFolder() + "bpvr_meshes_prev2.txt").c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExA(path.c_str(), (ModuleFolder() + "bpvr_meshes_prev.txt").c_str(), MOVEFILE_REPLACE_EXISTING);
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "w") || !f)
    {
        BPVR_LOG("mesh list: can't write %s", path.c_str());
        return;
    }
    fprintf(f, "Breakpoint VR mesh list: player entity %p, animated owner %p, the owner's attachment handle %p\n\n", reinterpret_cast<void*>(entity),
            reinterpret_cast<void*>(owner), reinterpret_cast<void*>(handle));
    fprintf(f, "THE PLAYER ENTITY\n");
    DumpEntityComponents(f, entity, player);
    int found = 0;
    if (handle)
    {
        fprintf(f, "\nATTACHED TO THE OWNER (link type 2, [link+0x18] = the handle)\n");
        const size_t chunk = 0x100000;
        uint64_t* buffer = static_cast<uint64_t*>(VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        MEMORY_BASIC_INFORMATION mbi{};
        uintptr_t address = 0x10000;
        while (buffer && found < 400 && VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
        {
            const uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
            if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE && start != reinterpret_cast<uintptr_t>(buffer))
                for (uintptr_t at = start; at < start + size && found < 400; at += chunk)
                {
                    const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(chunk, start + size - at));
                    if (!ReadBytes(at, buffer, bytes))
                        continue;
                    for (size_t i = 0, n = bytes / 8; i < n; ++i)
                    {
                        if (buffer[i] != handle)
                            continue;
                        const uintptr_t link = at + 8 * i - 0x18;
                        int type = 0;
                        short bone = -1;
                        uintptr_t node = 0, back = 0;
                        if (!Read(link + 0x08, &type) || type != 2 || !Read(link, &node) || node < 0x10000 || !Read(node + 0x10, &back) || back != link)
                            continue;
                        Read(link + 0x24, &bone);
                        unsigned id = 0;
                        Read(link + 0x20, &id);
                        const char* name = bone >= 0 && bone < boneCount ? BoneName(bone) : "";
                        fprintf(f, "\n#%d link %p: bone %d %s (hash %08X)\n", found, reinterpret_cast<void*>(link), bone, *name ? name : "?", id);
                        DumpEntityComponents(f, node, player);
                        ++found;
                    }
                }
            address = start + size;
            if (address < start)
                break;
        }
        if (buffer)
            VirtualFree(buffer, 0, MEM_RELEASE);
    }
    else
        fprintf(f, "\n(no attachment handle yet: draw a weapon once so the gun's link gives it)\n");
    fclose(f);
    BPVR_LOG("mesh list written: %s (%d entities attached to the owner)", path.c_str(), found);

    // ADS DIFF (2026-11-28, user: "when I ADS it hides the whole body mesh ... It also increases the resolution on the
    // gun"): the first 0x300 bytes of the player entity, its components and the gun's components, at the press (A),
    // 1.5 s later (A') and 8 s later (B, the user holding ADS by then). Written: every qword equal in A and A' that
    // differs in B -- what aiming down the sights changed (the body hide flag, the gun's LOD).
    struct Obj
    {
        std::string what;
        uintptr_t at;
    };
    std::vector<Obj> objs;
    auto addEntity = [&](const char* label, uintptr_t e) {
        uintptr_t comps = 0;
        unsigned short count = 0;
        if (!e || !Read(e + 0x90, &comps) || !comps || !Read(e + 0x9A, &count))
            return;
        objs.push_back({std::string(label) + " entity", e});
        for (unsigned i = 0; i < count && i < 128; ++i)
        {
            uintptr_t c = 0, vt = 0;
            if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && Read(c, &vt))
            {
                char name[96];
                snprintf(name, sizeof(name), "%s component [%u] (vtable GRB.exe+%llX)", label, i,
                         vt >= Base() ? static_cast<unsigned long long>(vt - Base()) : 0ull);
                objs.push_back({name, c});
            }
        }
    };
    addEntity("player", entity);
    addEntity("gun", gunEntity);
    constexpr size_t kBytes = 0x300, kQ = kBytes / 8;
    std::vector<uint64_t> a(objs.size() * kQ), a2(a.size()), b(a.size());
    auto snap = [&](std::vector<uint64_t>& out) {
        for (size_t i = 0; i < objs.size(); ++i)
            if (!ReadBytes(objs[i].at, &out[i * kQ], kBytes))
                memset(&out[i * kQ], 0, kBytes);
    };
    BPVR_LOG("mesh list: ADS diff -- close the dashboard, wait ~3 s without aiming, then hold ADS until the diff is written (~8 s)");
    snap(a);
    Sleep(1500);
    snap(a2);
    Sleep(6500);
    snap(b);
    const std::string dpath = ModuleFolder() + "bpvr_meshes_ads.txt";
    FILE* d = nullptr;
    if (fopen_s(&d, dpath.c_str(), "w") || !d)
        return;
    fprintf(d, "ADS diff: qwords steady from the press to +1.5 s that changed by +8 s (hold ADS then). A -> B\n");
    int changes = 0;
    for (size_t i = 0; i < objs.size(); ++i)
    {
        bool header = false;
        for (size_t q = 1; q < kQ; ++q) // [0] = the vtable
        {
            const size_t k = i * kQ + q;
            if (a[k] != a2[k] || a[k] == b[k])
                continue;
            if (!header)
            {
                fprintf(d, "\n%s %p\n", objs[i].what.c_str(), reinterpret_cast<void*>(objs[i].at));
                header = true;
            }
            float fa[2], fb[2];
            memcpy(fa, &a[k], sizeof(fa));
            memcpy(fb, &b[k], sizeof(fb));
            fprintf(d, "  +0x%03zX: %016llX -> %016llX   (floats %g %g -> %g %g)\n", q * 8, static_cast<unsigned long long>(a[k]),
                    static_cast<unsigned long long>(b[k]), fa[0], fa[1], fb[0], fb[1]);
            ++changes;
        }
    }
    fclose(d);
    BPVR_LOG("mesh list: ADS diff written: %s (%d changed qwords in %zu objects)", dpath.c_str(), changes, objs.size());

    // GUN BONE SEARCH (2026-11-29): live 07:24, the gun's link held our bone (hash and index) in every frame and the
    // gun stayed on bone 460 -- so what places it each frame keeps that bone elsewhere. Every 4-aligned dword equal to
    // the hash of the bone the game holds the gun on (bone 460: 0x08B4DDD5), outside the link: the hit, the short after
    // it (the index, when it follows like in the link), and the object it sits in (the nearest qword before it, within
    // 0x400 bytes, that points into the game's image: a vtable).
    if (!gunHash)
        return;
    const std::string hpath = ModuleFolder() + "bpvr_gun_hash.txt";
    FILE* hf = nullptr;
    if (fopen_s(&hf, hpath.c_str(), "w") || !hf)
        return;
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    fprintf(hf, "Hash %08X (the bone the game holds the gun on), gun link %p, gun entity %p\n\n", gunHash, reinterpret_cast<void*>(gunLink),
            reinterpret_cast<void*>(gunEntity));
    const size_t chunk = 0x100000;
    uint32_t* buffer = static_cast<uint32_t*>(VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t address = 0x10000;
    int hits = 0;
    while (buffer && hits < 120 && VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
    {
        const uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE && start != reinterpret_cast<uintptr_t>(buffer))
            for (uintptr_t at = start; at < start + size && hits < 120; at += chunk)
            {
                const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(chunk, start + size - at));
                if (!ReadBytes(at, buffer, bytes))
                    continue;
                for (size_t i = 0, n = bytes / 4; i < n; ++i)
                {
                    if (buffer[i] != gunHash)
                        continue;
                    const uintptr_t hit = at + 4 * i;
                    if (gunLink && hit >= gunLink && hit < gunLink + 0xA0)
                        continue;
                    short after = 0;
                    Read(hit + 4, &after);
                    uintptr_t obj = 0, vt = 0;
                    for (uintptr_t p = (hit & ~static_cast<uintptr_t>(7)); p + 0x400 > hit && p >= 0x10000; p -= 8)
                    {
                        uintptr_t q = 0;
                        if (Read(p, &q) && q >= Base() + 0x4000000 && q < imageEnd)
                        {
                            obj = p;
                            vt = q;
                            break;
                        }
                    }
                    uint64_t around[6] = {};
                    ReadBytes((hit & ~static_cast<uintptr_t>(7)) - 0x10, around, sizeof(around));
                    fprintf(hf, "#%d %p: short after %d%s; in object %p (vtable GRB.exe+%llX) at +0x%llX | %016llX %016llX [%016llX] %016llX %016llX %016llX\n",
                            hits, reinterpret_cast<void*>(hit), after, after == gunBone ? " (= the bone's index)" : "", reinterpret_cast<void*>(obj),
                            vt ? static_cast<unsigned long long>(vt - Base()) : 0ull, obj ? static_cast<unsigned long long>(hit - obj) : 0ull,
                            static_cast<unsigned long long>(around[0]), static_cast<unsigned long long>(around[1]),
                            static_cast<unsigned long long>(around[2]), static_cast<unsigned long long>(around[3]),
                            static_cast<unsigned long long>(around[4]), static_cast<unsigned long long>(around[5]));
                    ++hits;
                }
            }
        address = start + size;
        if (address < start)
            break;
    }
    if (buffer)
        VirtualFree(buffer, 0, MEM_RELEASE);
    fclose(hf);
    BPVR_LOG("mesh list: gun bone search written: %s (%d places hold hash %08X)", hpath.c_str(), hits, gunHash);
}

// Rotation q into a 3x4 (rows, or columns when `columns`), the fourth entry of each row kept: an entity transform's
// +0x40 / an attachment link's local +0x70.
void QuatIntoMatrix(const float q[4], bool columns, float m[12])
{
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float a[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                           {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                           {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            (columns ? m[4 * i + j] : m[4 * j + i]) = a[i][j];
}

// MESH HIDE (settings::kHideBodyAll / kMeshShown). Live ADS diff 2026-11-29: the player's 24 mesh components (vtable
// GRB.exe+45E2BD0, 0x60 bytes each, back to back) each have a flags dword at +0x58 that went 0xE1 -> 0xE5 while aiming:
// bit 0x04 hides the piece (the game's own ADS body hide). Set each frame for the pieces asked for; cleared again only
// where we set it. (The "Body stays in ADS" undo of the game's hide was removed in v0.75, user: a misunderstanding.) Pieces are numbered in their order on the entity.
// MESH IDS (2026-11-29). The pieces' ORDER on the entity can change between launches (user: Arms / Hands swapped,
// once Mouth / Headwear / Hair / Facial hair shifted), but each piece's resource [component+0x38] starts with a record
// {pointer, counts, a 64-bit id} whose id was the same for all 24 pieces in two launches (11:04 and 11:26 mesh lists).
// So the grid's named slots find their piece by that id; a piece with an id not listed here (other gear) uses its
// position as before.
struct MeshSlotId
{
    uint64_t id;
    int slot;
};
constexpr MeshSlotId kMeshSlotIds[] = {
    {0x00000182EEE093B2ull, 0},  // Glasses
    {0x0000018C69401C66ull, 1},  // Neckwear
    {0x00000186A3416C7Full, 2},  // Head
    {0x00000186A3417247ull, 3},  // Eyelashes
    {0x00000186A341722Full, 4},  // 4
    {0x00000186A341725Full, 5},  // Eye shader
    {0x00000186A341A260ull, 6},  // Eyebrows
    {0x00000165C84C88F5ull, 7},  // Eyes / NVG (user 2026-12-02)
    {0x00000165C84C8910ull, 8},  // Mouth
    {0x00000182EEE0582Aull, 9},  // Headwear
    {0x000001C16F91BE83ull, 10}, // Hair
    {0x00000198A869D8B4ull, 11}, // Facial hair
    {0x00000193A62D44BDull, 12}, // Plate carrier
    {0x00000193A62D46BEull, 13}, // Pouches
    {0x0000014F43A5343Aull, 14}, // Shirt
    {0x00000165C84ED8A6ull, 15}, // Arms (was at position 16 in both launches)
    {0x00000131AC088EB8ull, 16}, // Hands (was at position 15)
    {0x0000015F7140081Full, 17}, // Belt
    {0x0000019691B153CAull, 18}, // Backpack
    {0x0000014F43AAC9FAull, 19}, // Pants
    {0x00000182EEE00E28ull, 20}, // Pistol holster, the leg part
    {0x00000182EEE00933ull, 21}, // Pistol holster, the pistol part
    {0x0000014F43A486A5ull, 22}, // 22
    {0x0000018C6940055Full, 23}, // 23
};

// The grid slot of a mesh component: by its resource id, else its position.
int MeshSlot(uintptr_t comp, int position)
{
    uintptr_t res = 0;
    uint64_t id = 0;
    if (Read(comp + 0x38, &res) && res && Read(res + 0x10, &id))
        for (const MeshSlotId& m : kMeshSlotIds)
            if (m.id == id)
                return m.slot;
    return position;
}

bool IsKnownMeshId(uint64_t id)
{
    for (const MeshSlotId& m : kMeshSlotIds)
        if (m.id == id)
            return true;
    return false;
}

// NVG PART SEARCH (2026-12-11; user: learn the goggles' parts "From the mesh data"). The culling trace found the
// goggles' mesh parts by (index count, start index in the shared index buffer); the start index changes between
// sessions (streamed geometry), so the mod must read it from the goggles' own objects. From each added piece: the
// component, its resource (+0x38), its render node (+0x40) and the node's mesh (+0x28) -- and everything they point to,
// two levels deep -- are scanned for each part's start index (also x2 / x4: a byte offset into 16 / 32-bit indices) and
// (v5, 2026-12-11: no start index was found) its entry number in the GPU part table (also x36, a byte offset);
// every hit logged with its path, and whether the part's index count sits next to it.
// (v6, 2026-12-11: neither the start index nor a part-table entry was found two levels from the goggles' pieces.) A
// one-off scan of all the game's writable memory, on its own thread, for a part's start index with its index count
// within 16 bytes (also both x2 / x4: byte offsets / sizes) -- how a mesh usually lists its parts. Each hit: the object
// around it (the nearest vtable pointer below it), and which of the objects the search walked points at that object.
void NvgPartMemScan(std::vector<std::array<uint32_t, 2>> parts, std::map<uintptr_t, std::string> paths)
{
    std::thread([parts = std::move(parts), paths = std::move(paths)]() {
        static const uintptr_t imageEnd =
            Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
        std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, int>>> byStart; // value -> (count to look for, scale)
        for (const auto& p : parts)
            for (int s : {1, 2, 4})
                byStart[p[1] * s].push_back({p[0] * s, s});
        const size_t chunk = 0x100000;
        uint32_t* buffer = static_cast<uint32_t*>(VirtualAlloc(nullptr, chunk + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        MEMORY_BASIC_INFORMATION mbi{};
        uintptr_t address = 0x10000;
        int hits = 0;
        unsigned long long scanned = 0;
        const unsigned long long t0 = GetTickCount64();
        std::vector<uintptr_t> objects, hitAddrs;
        while (buffer && hits < 60 && VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
        {
            const uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
            if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE && start != reinterpret_cast<uintptr_t>(buffer))
                for (uintptr_t at = start; at < start + size && hits < 60; at += chunk)
                {
                    const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(chunk, start + size - at));
                    if (!ReadBytes(at, buffer, bytes))
                        continue;
                    scanned += bytes;
                    const size_t n = bytes / 4;
                    for (size_t i = 0; i < n; ++i)
                    {
                        const auto it = byStart.find(buffer[i]);
                        if (it == byStart.end())
                            continue;
                        for (const auto& want : it->second)
                        {
                            bool adjacent = false;
                            for (int d = -4; d <= 4 && !adjacent; ++d)
                                if (d && static_cast<ptrdiff_t>(i) + d >= 0 && i + d < n)
                                    adjacent = buffer[i + d] == want.first;
                            if (!adjacent)
                                continue;
                            const uintptr_t hit = at + 4 * i;
                            uintptr_t obj = 0, vt = 0;
                            for (uintptr_t p = (hit & ~static_cast<uintptr_t>(7)); p + 0x1000 > hit && p >= 0x10000; p -= 8)
                            {
                                uintptr_t q = 0;
                                if (Read(p, &q) && q >= Base() + 0x4000000 && q < imageEnd)
                                {
                                    obj = p;
                                    vt = q;
                                    break;
                                }
                            }
                            uint32_t around[16] = {};
                            ReadBytes((hit & ~static_cast<uintptr_t>(15)) - 16, around, sizeof(around));
                            std::string dw;
                            for (uint32_t x : around)
                            {
                                char t[12];
                                snprintf(t, sizeof(t), " %08X", x);
                                dw += t;
                            }
                            BPVR_LOG("nvg part scan: #%d %p = %u (start x%d, count %u next to it) in object %p (vtable GRB.exe+%llX) +0x%llX |%s", hits,
                                     reinterpret_cast<void*>(hit), buffer[i], want.second, want.first, reinterpret_cast<void*>(obj),
                                     vt ? static_cast<unsigned long long>(vt - Base()) : 0ull, obj ? static_cast<unsigned long long>(hit - obj) : 0ull,
                                     dw.c_str());
                            if (obj)
                                objects.push_back(obj);
                            hitAddrs.push_back(hit);
                            ++hits;
                            break;
                        }
                    }
                }
            address = start + size;
            if (address <= start)
                break;
        }
        if (buffer)
            VirtualFree(buffer, 0, MEM_RELEASE);
        // (v7, 2026-12-11) What points at the part lists found -- two levels back -- and is any of it one of the goggles'
        // walked objects? (The 14:08 scan found {count, start} lists for the 720 / 288 / 33 parts, unreached by the walk.)
        auto scanAll = [&](const std::vector<std::pair<uintptr_t, uintptr_t>>& ranges, const auto& onHit) {
            const size_t ch = 0x100000;
            uint64_t* buf = static_cast<uint64_t*>(VirtualAlloc(nullptr, ch, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            MEMORY_BASIC_INFORMATION m{};
            uintptr_t a = 0x10000;
            while (buf && VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m)) == sizeof(m))
            {
                const uintptr_t s = reinterpret_cast<uintptr_t>(m.BaseAddress), sz = m.RegionSize;
                if (m.State == MEM_COMMIT && m.Type == MEM_PRIVATE && m.Protect == PAGE_READWRITE && s != reinterpret_cast<uintptr_t>(buf))
                    for (uintptr_t at = s; at < s + sz; at += ch)
                    {
                        const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(ch, s + sz - at));
                        if (!ReadBytes(at, buf, bytes))
                            continue;
                        for (size_t i = 0, n = bytes / 8; i < n; ++i)
                        {
                            const uint64_t q = buf[i];
                            if (q < 0x10000000ull || q > 0x7FFFFFFFFFFFull)
                                continue;
                            auto it = std::upper_bound(ranges.begin(), ranges.end(), std::make_pair(static_cast<uintptr_t>(q), ~uintptr_t{0}));
                            if (it == ranges.begin())
                                continue;
                            --it;
                            if (q >= it->first && q < it->second)
                                onHit(at + 8 * i, static_cast<uintptr_t>(q), it->first);
                        }
                    }
                a = s + sz;
                if (a <= s)
                    break;
            }
            if (buf)
                VirtualFree(buf, 0, MEM_RELEASE);
        };
        auto objectOf = [&](uintptr_t addr, uintptr_t* vt) -> uintptr_t {
            for (uintptr_t p = (addr & ~static_cast<uintptr_t>(7)); p + 0x1000 > addr && p >= 0x10000; p -= 8)
            {
                uintptr_t q = 0;
                if (Read(p, &q) && q >= Base() + 0x4000000 && q < imageEnd)
                {
                    *vt = q;
                    return p;
                }
            }
            *vt = 0;
            return 0;
        };
        auto walked = [&](uintptr_t addr) -> std::string {
            auto it = paths.upper_bound(addr);
            if (it == paths.begin())
                return "";
            --it;
            if (addr >= it->first && addr < it->first + 0x400)
            {
                char t[32];
                snprintf(t, sizeof(t), " +0x%llX", static_cast<unsigned long long>(addr - it->first));
                return " <- WALKED: " + it->second + t;
            }
            return "";
        };
        std::vector<std::pair<uintptr_t, uintptr_t>> level1;
        for (uintptr_t h : hitAddrs)
            level1.push_back({h >= 0x200 ? h - 0x200 : h, h + 8});
        std::sort(level1.begin(), level1.end());
        std::vector<std::pair<uintptr_t, uintptr_t>> level2;
        int refs = 0;
        scanAll(level1, [&](uintptr_t at, uintptr_t q, uintptr_t rangeStart) {
            if (refs >= 60)
                return;
            uintptr_t vt = 0;
            const uintptr_t obj = objectOf(at, &vt);
            BPVR_LOG("nvg part scan: L1 ref %p -> %p (part list %p +0x%llX) in object %p (vtable GRB.exe+%llX) +0x%llX%s", reinterpret_cast<void*>(at),
                     reinterpret_cast<void*>(q), reinterpret_cast<void*>(rangeStart + 0x200), static_cast<unsigned long long>(q - rangeStart),
                     reinterpret_cast<void*>(obj), vt ? static_cast<unsigned long long>(vt - Base()) : 0ull, obj ? static_cast<unsigned long long>(at - obj) : 0ull,
                     walked(at).c_str());
            const uintptr_t base = obj ? obj : (at & ~static_cast<uintptr_t>(0xF));
            if (level2.size() < 24)
                level2.push_back({base, base + 0x100});
            ++refs;
        });
        std::sort(level2.begin(), level2.end());
        level2.erase(std::unique(level2.begin(), level2.end()), level2.end());
        int refs2 = 0;
        scanAll(level2, [&](uintptr_t at, uintptr_t q, uintptr_t rangeStart) {
            if (refs2 >= 80)
                return;
            uintptr_t vt = 0;
            const uintptr_t obj = objectOf(at, &vt);
            BPVR_LOG("nvg part scan: L2 ref %p -> %p (L1 object %p +0x%llX) in object %p (vtable GRB.exe+%llX) +0x%llX%s", reinterpret_cast<void*>(at),
                     reinterpret_cast<void*>(q), reinterpret_cast<void*>(rangeStart), static_cast<unsigned long long>(q - rangeStart), reinterpret_cast<void*>(obj),
                     vt ? static_cast<unsigned long long>(vt - Base()) : 0ull, obj ? static_cast<unsigned long long>(at - obj) : 0ull, walked(at).c_str());
            ++refs2;
        });
        BPVR_LOG("nvg part scan: back-references: %d at level 1, %d at level 2", refs, refs2);
        // Which walked object points at a hit's object (or just past its start)?
        int links = 0;
        for (const auto& kv : paths)
        {
            uint8_t block[0x400];
            if (!ReadBytes(kv.first, block, sizeof(block)))
                continue;
            for (unsigned o = 0; o + 8 <= sizeof(block); o += 8)
            {
                uintptr_t q;
                memcpy(&q, block + o, 8);
                for (uintptr_t obj : objects)
                    if (q >= obj && q < obj + 0x40 && links < 60)
                    {
                        BPVR_LOG("nvg part scan: %s +0x%X -> %p (hit object %p +0x%llX)", kv.second.c_str(), o, reinterpret_cast<void*>(q),
                                 reinterpret_cast<void*>(obj), static_cast<unsigned long long>(q - obj));
                        ++links;
                    }
            }
        }
        BPVR_LOG("nvg part scan: done, %.1f GB in %llu ms, %d hit(s), %d link(s) from the goggles' objects", scanned / 1073741824.0, GetTickCount64() - t0,
                 hits, links);
    }).detach();
}

void NvgPartSearch(uintptr_t comps, unsigned count, uintptr_t meshVt, const std::vector<uint64_t>& added)
{
    using namespace settings;
    const int nParts = std::min(static_cast<int>(gNvgPartCount), 32);
    BPVR_LOG("nvg part search: %d part(s), %zu added piece(s)", nParts, added.size());
    if (!nParts || added.empty())
        return;
    struct Node
    {
        uintptr_t addr;
        std::string path;
        int depth;
    };
    std::set<uintptr_t> visited;
    std::map<uintptr_t, std::string> paths; // (v6: for the memory scan's links)
    int hits = 0, objects = 0;
    for (unsigned i = 0; i < count && i < 256; ++i)
    {
        uintptr_t c = 0, vt = 0, res = 0, node = 0, mesh = 0;
        uint64_t id = 0;
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt != meshVt || !Read(c + 0x38, &res) || !res ||
            !Read(res + 0x10, &id))
            continue;
        if (std::find(added.begin(), added.end(), id) == added.end())
            continue;
        Read(c + 0x40, &node);
        if (node)
            Read(node + 0x28, &mesh);
        std::vector<Node> work = {{c, "comp", 0}, {res, "comp+0x38", 0}};
        if (node)
            work.push_back({node, "node(comp+0x40)", 0});
        if (mesh)
            work.push_back({mesh, "mesh(node+0x28)", 0});
        for (size_t w = 0; w < work.size() && objects < 4000; ++w)
        {
            const Node cur = work[w];
            if (visited.insert(cur.addr).second)
                paths[cur.addr] = "piece " + std::to_string(i) + " " + cur.path;
            else
                continue;
            ++objects;
            uint8_t block[0x400];
            if (!ReadBytes(cur.addr, block, sizeof(block)))
                continue;
            for (unsigned o = 0; o + 4 <= sizeof(block); o += 4)
            {
                uint32_t v;
                memcpy(&v, block + o, 4);
                if (!v)
                    continue;
                for (int p = 0; p < nParts; ++p)
                {
                    const uint32_t start = gNvgParts[p][1], n = gNvgParts[p][0];
                    const uint32_t entry = gNvgParts[p][2];
                    const bool entryHit = entry != 0xFFFFFFFFu && entry > 255 && (v == entry || v == entry * 36);
                    if (entryHit && hits < 300)
                    {
                        BPVR_LOG("nvg part search: piece %llX %s +0x%X = %u (part %d: part-table entry %u%s)", static_cast<unsigned long long>(id),
                                 cur.path.c_str(), o, v, p, entry, v == entry ? "" : " x36");
                        ++hits;
                    }
                    const int scale = v == start ? 1 : v == start * 2 ? 2 : v == start * 4 ? 4 : 0;
                    if (!scale || hits >= 300)
                        continue;
                    // the index count next to it?
                    uint32_t before = 0, after = 0;
                    if (o >= 4)
                        memcpy(&before, block + o - 4, 4);
                    if (o + 8 <= sizeof(block))
                        memcpy(&after, block + o + 4, 4);
                    const bool countNear = before == n || after == n || before == n * scale || after == n * scale;
                    BPVR_LOG("nvg part search: piece %llX %s +0x%X = %u (part %d: start %u x%d, %u indices)%s", static_cast<unsigned long long>(id),
                             cur.path.c_str(), o, v, p, start, scale, n, countNear ? " -- INDEX COUNT NEXT TO IT" : "");
                    ++hits;
                }
            }
            if (cur.depth >= 2)
                continue;
            for (unsigned o = 0; o + 8 <= sizeof(block); o += 8)
            {
                uintptr_t q;
                memcpy(&q, block + o, 8);
                if (q < 0x10000000ull || q > 0x7FFFFFFFFFFFull || (q & 7) || visited.count(q))
                    continue;
                char step[24];
                snprintf(step, sizeof(step), "+0x%X->", o);
                work.push_back({q, cur.path + step, cur.depth + 1});
            }
        }
    }
    BPVR_LOG("nvg part search: done, %d object(s) scanned, %d hit(s)", objects, hits);
    std::vector<std::array<uint32_t, 2>> list;
    for (int p = 0; p < nParts; ++p)
        list.push_back({gNvgParts[p][0], gNvgParts[p][1]});
    NvgPartMemScan(std::move(list), std::move(paths)); // (v6: the whole memory, on its own thread)
}

// ACTION WATCH (2026-12-12; user: "search ghidra around the animation component and see if you can find a 'play
// animation' feature"). Static: gameplay actions (reload, and ~235 classes sharing the finish GRB.exe+2A13FE0) run on an
// ACTION MANAGER (vtable GRB.exe+48CE330, a 0x100-byte heap object made in 12 places): its update GRB.exe+2A3C260 walks
// +0x20 (u16 count +0x2A) and three lists at +0x78 / +0x88 / +0x98 (pointer, u16 count +0xA) and runs each action whose
// state +0x26 == 1 (vt+0xC0 update; +0x56 done -> end GRB.exe+2A251A0); an action's +0x38 is its manager. Actions ask
// for their animation through the animation input [animComp+0x110] (graph variables / flags by hash). Live: the
// player's manager is found through the player's components (a pointer to an object with that vtable, two levels deep),
// and every action that starts / ends running is logged with its class (vtable) and how long it ran -- the climbs,
// vaults and vehicle entries to treat as special moves.
namespace actionwatch {
uintptr_t g_mgr = 0;
uintptr_t g_entity = 0;
unsigned long long g_nextFind = 0;
struct Running
{
    uintptr_t vt;
    unsigned long long since;
};
std::map<uintptr_t, Running> g_running; // action -> class, start
std::atomic<int> g_count{0};
std::vector<uintptr_t> g_vts; // running classes now (game thread)
// SPECIAL MOVES (2026-12-12, user: the stance / root guess "was capturing pretty much every idle animation"): the action
// classes (GRB.exe offsets of their vtables) that count as special moves -- filled in from the action watch log of a
// climb, a vault, a vehicle entry. Empty: no boost yet.
// (2026-12-12, from the 10:52-11:10 log + user) 4A32F18 = jump / vault (starts on A; also drops), 484B350 -> 484B208 + 484B490 =
// going prone (user's guess; the base on-foot action GRB.exe+4845940 is swapped out while it runs). Not special: 49B6DE0 NVG
// flip, 4A39938 crouch / stand, 4A39150 (user: turning), 4A1D278 (0.24 s, unknown).
const uintptr_t kSpecialClasses[] = {0x4A32F18, 0x484B350, 0x484B208, 0x484B490};
std::atomic<bool> g_special{false};

uintptr_t FindManager(uintptr_t comps, unsigned count)
{
    const uintptr_t want = Base() + 0x48CE330;
    for (unsigned i = 0; i < count && i < 256; ++i)
    {
        uintptr_t c = 0;
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c)
            continue;
        uintptr_t block[0x80];
        if (!ReadBytes(c, block, sizeof(block)))
            continue;
        for (uintptr_t q : block)
        {
            if (q < 0x10000 || q > 0x7FFFFFFFFFFFull || (q & 7))
                continue;
            uintptr_t vt = 0;
            if (ReadVt(q, &vt) && vt == want)
                return q;
            uintptr_t inner[0x40];
            if (!ReadBytes(q, inner, sizeof(inner)))
                continue;
            for (uintptr_t r : inner)
                if (r >= 0x10000 && r <= 0x7FFFFFFFFFFFull && !(r & 7) && ReadVt(r, &vt) && vt == want)
                    return r;
        }
    }
    return 0;
}

void Frame(uintptr_t entity, uintptr_t comps, unsigned count)
{
    const unsigned long long now = GetTickCount64();
    if (entity != g_entity)
    {
        g_entity = entity;
        g_mgr = 0;
        g_running.clear();
        g_nextFind = 0;
    }
    if (!g_mgr)
    {
        if (now < g_nextFind)
            return;
        g_nextFind = now + 3000;
        g_mgr = FindManager(comps, count);
        BPVR_LOG("action watch: the player's action manager %s%p", g_mgr ? "found: " : "NOT found yet (again in 3 s) ", reinterpret_cast<void*>(g_mgr));
        if (!g_mgr)
            return;
    }
    uintptr_t vt = 0;
    if (!ReadVt(g_mgr, &vt) || vt != Base() + 0x48CE330)
    {
        g_mgr = 0;
        g_running.clear();
        return;
    }
    std::map<uintptr_t, uintptr_t> now_running; // action -> vtable
    auto scan = [&](uintptr_t list, unsigned short n) {
        for (unsigned i = 0; i < n && i < 64; ++i)
        {
            uintptr_t a = 0, avt = 0;
            unsigned char state = 0;
            if (Read(list + 8 * static_cast<uintptr_t>(i), &a) && a && Read(a + 0x26, &state) && state == 1 && ReadVt(a, &avt))
                now_running[a] = avt;
        }
    };
    {
        uintptr_t list = 0;
        unsigned short n = 0;
        if (Read(g_mgr + 0x20, &list) && list && Read(g_mgr + 0x2A, &n))
            scan(list, n);
        for (int k = 0; k < 3; ++k)
            if (Read(g_mgr + 0x78 + 0x10 * k, &list) && list && Read(g_mgr + 0x78 + 0x10 * k + 0xA, &n))
                scan(list, n);
    }
    static int logs = 0;
    for (const auto& kv : now_running)
        if (!g_running.count(kv.first))
        {
            g_running[kv.first] = {kv.second, now};
            if (logs++ < 400)
                BPVR_LOG("action watch: + class GRB.exe+%llX (action %p)", static_cast<unsigned long long>(kv.second - Base()), reinterpret_cast<void*>(kv.first));
        }
    for (auto it = g_running.begin(); it != g_running.end();)
        if (!now_running.count(it->first))
        {
            if (logs++ < 400)
                BPVR_LOG("action watch: - class GRB.exe+%llX (ran %llu ms)", static_cast<unsigned long long>(it->second.vt - Base()), now - it->second.since);
            it = g_running.erase(it);
        }
        else
            ++it;
    g_vts.clear();
    for (const auto& kv : g_running)
        g_vts.push_back(kv.second.vt);
    g_count.store(static_cast<int>(g_running.size()), std::memory_order_relaxed);
    bool special = false;
    for (uintptr_t v : g_vts)
        for (uintptr_t c : kSpecialClasses)
            special = special || (c && v - Base() == c);
    g_special.store(special, std::memory_order_relaxed);
}
} // namespace actionwatch

// HEAT HUNT (settings::ConsumeHeatHuntButton; 2026-12-11, user: no thermal glow on their own body, NVG and helmet). The
// heat-map shaders never run (20:44 log): each material shades itself as heat, so somewhere a value says how warm a mesh
// is. Candidates: the float-looking dwords (0.01..10000, not inside a pointer) of the player's mesh pieces' components
// and render nodes (comp+0x40) -- the per-instance objects, not the shared mesh data. Step 0 zeroes them all (is the
// value among them?), then halves: the user answers glow GONE / still THERE. Zeroed values are written every frame (the
// game may write them back); the others put back to what they were at the start.
namespace heathunt {
struct Cand
{
    uintptr_t addr;
    uint32_t orig;
    uint64_t id;
    int piece;
    const char* obj;
    unsigned off;
};
std::vector<Cand> g_cands;
size_t g_lo = 0, g_hi = 0, g_testLo = 0, g_testHi = 0;
int g_step = -1; // -1 off, 0 all zeroed (verify), 1+ halving
uintptr_t g_entity = 0;

void Apply(size_t lo, size_t hi)
{
    for (size_t i = 0; i < g_cands.size(); ++i)
        Write(g_cands[i].addr, (i >= lo && i < hi) ? 0u : g_cands[i].orig);
}

void Restore()
{
    for (const Cand& c : g_cands)
        Write(c.addr, c.orig);
}

void Note(const char* fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(settings::gHeatHuntNote, sizeof(settings::gHeatHuntNote), fmt, a);
    va_end(a);
    BPVR_LOG("heat hunt: %s", settings::gHeatHuntNote);
}

void Collect(uintptr_t comps, unsigned count, uintptr_t meshVt)
{
    g_cands.clear();
    int piece = 0;
    for (unsigned i = 0; i < count && i < 256; ++i)
    {
        uintptr_t c = 0, vt = 0, res = 0, node = 0;
        uint64_t id = 0;
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt != meshVt)
            continue;
        if (Read(c + 0x38, &res) && res)
            Read(res + 0x10, &id);
        Read(c + 0x40, &node);
        const uintptr_t objs[2] = {c, node};
        const char* names[2] = {"comp", "node"};
        for (int k = 0; k < 2; ++k)
        {
            if (!objs[k])
                continue;
            uint8_t block[0x300];
            if (!ReadBytes(objs[k], block, sizeof(block)))
                continue;
            for (unsigned o = 8; o + 4 <= sizeof(block); o += 4) // (from +8: the vtable)
            {
                uint64_t q;
                memcpy(&q, block + (o & ~7u), 8);
                if (q >= 0x10000 && q < 0x7FFFFFFFFFFFull)
                    continue; // (inside a pointer)
                float f;
                memcpy(&f, block + o, 4);
                if (!std::isfinite(f) || std::fabs(f) < 0.01f || std::fabs(f) > 10000.0f)
                    continue;
                uint32_t raw;
                memcpy(&raw, block + o, 4);
                g_cands.push_back({objs[k] + o, raw, id, piece, names[k], o});
            }
        }
        ++piece;
    }
}

// (2026-12-11, the hunt found nothing among the floats; user: "try this") COMPARE: the gun looks cold in thermal while the
// body glows -- the player's mesh pieces (warm) against the gun's (cold), offset by offset in the component and the render
// node: words where (nearly) every warm piece has one value and every gun piece another, and bits set on one side only.
uintptr_t g_gun = 0; // (the frame callback: the current weapon's entity)

void ComparePieces(uintptr_t comps, unsigned count, uintptr_t meshVt)
{
    constexpr unsigned kBytes = 0x300;
    struct Piece
    {
        uint8_t data[2][kBytes];
        bool have[2];
    };
    auto collect = [&](uintptr_t cs, unsigned n, std::vector<Piece>* out) {
        for (unsigned i = 0; i < n && i < 256; ++i)
        {
            uintptr_t c = 0, vt = 0, node = 0;
            if (!Read(cs + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt != meshVt)
                continue;
            Read(c + 0x40, &node);
            Piece p{};
            p.have[0] = ReadBytes(c, p.data[0], kBytes);
            p.have[1] = node && ReadBytes(node, p.data[1], kBytes);
            out->push_back(p);
        }
    };
    std::vector<Piece> warm, cold;
    collect(comps, count, &warm);
    uintptr_t gcomps = 0;
    unsigned short gcount = 0;
    if (g_gun && Read(g_gun + 0x90, &gcomps) && gcomps && Read(g_gun + 0x9A, &gcount))
        collect(gcomps, gcount, &cold);
    if (warm.empty() || cold.empty())
    {
        Note("compare: %zu body piece(s), %zu gun piece(s) -- draw your gun first", warm.size(), cold.size());
        return;
    }
    int found = 0;
    const char* names[2] = {"comp", "node"};
    for (int k = 0; k < 2; ++k)
        for (unsigned o = 8; o + 4 <= kBytes; o += 4)
        {
            std::map<uint32_t, int> wv, cv;
            int wn = 0, cn = 0;
            uint32_t wOr = 0, wAnd = ~0u, cOr = 0, cAnd = ~0u;
            bool ptr = false;
            for (const Piece& p : warm)
                if (p.have[k])
                {
                    uint32_t v;
                    memcpy(&v, p.data[k] + o, 4);
                    uint64_t q;
                    memcpy(&q, p.data[k] + (o & ~7u), 8);
                    ptr = ptr || (q >= 0x10000 && q < 0x7FFFFFFFFFFFull);
                    ++wv[v];
                    ++wn;
                    wOr |= v;
                    wAnd &= v;
                }
            for (const Piece& p : cold)
                if (p.have[k])
                {
                    uint32_t v;
                    memcpy(&v, p.data[k] + o, 4);
                    ++cv[v];
                    ++cn;
                    cOr |= v;
                    cAnd &= v;
                }
            if (ptr || !wn || !cn)
                continue;
            // the most common warm value, held by 90 %+ of the warm pieces, never on a gun piece
            uint32_t wTop = 0;
            int wTopN = 0;
            for (const auto& kv : wv)
                if (kv.second > wTopN)
                    wTop = kv.first, wTopN = kv.second;
            const bool word = wTopN * 10 >= wn * 9 && !cv.count(wTop);
            // bits on every warm piece and no gun piece, or the other way round
            const uint32_t bitsWarm = wAnd & ~cOr, bitsCold = cAnd & ~wOr;
            if (!word && !bitsWarm && !bitsCold)
                continue;
            if (found++ >= 150)
                continue;
            std::string gunVals;
            for (const auto& kv : cv)
                gunVals += " " + std::to_string(kv.first) + "x" + std::to_string(kv.second);
            float wf;
            memcpy(&wf, &wTop, 4);
            BPVR_LOG("heat hunt: compare %s +0x%03X: body %08X (%.4g) on %d/%d | gun:%s%s%s%s", names[k], o, wTop, wf, wTopN, wn, gunVals.c_str(),
                     word ? "" : " (word differs only by bits)", bitsWarm ? (" | bits only on the body " + std::to_string(bitsWarm)).c_str() : "",
                     bitsCold ? (" | bits only on the gun " + std::to_string(bitsCold)).c_str() : "");
        }
    Note("compare: %zu body / %zu gun pieces: %d differing offsets (log)", warm.size(), cold.size(), found);
}

// HEAT TEST (settings::kHeatTest): the two body-vs-gun differences tried on the player's own pieces, every frame; what was
// changed is put back when the test is switched off (or the pieces change).
std::map<uintptr_t, bool> g_bitCleared;      // component -> its bit 0x40 cleared by us
std::map<uintptr_t, uint32_t> g_nodeOrig;    // render node -> its +0x80 before
int g_testWas = 0;

void TryFrame(uintptr_t comps, unsigned count, uintptr_t meshVt)
{
    const int t = settings::kHeatTest;
    const bool bit = t == 1 || t == 3, node = t == 2 || t == 3;
    // put back what this mode no longer changes
    if (!bit)
    {
        for (const auto& kv : g_bitCleared)
        {
            uint32_t f = 0;
            if (Read(kv.first + 0x58, &f))
                Write(kv.first + 0x58, f | 0x40u);
        }
        g_bitCleared.clear();
    }
    if (!node)
    {
        for (const auto& kv : g_nodeOrig)
            Write(kv.first + 0x80, kv.second);
        g_nodeOrig.clear();
    }
    if (t != g_testWas)
    {
        BPVR_LOG("heat hunt: heat test %d (%s)", t, settings::kHeatTestNames[std::clamp(t, 0, 3)]);
        g_testWas = t;
    }
    if (!t)
        return;
    // the gun's node +0x80 (0.347 at 21:06), else that value
    uint32_t gunVal = 0x3EB1B13Fu;
    {
        uintptr_t gcomps = 0, c = 0, vt = 0, nd = 0;
        unsigned short gcount = 0;
        if (g_gun && Read(g_gun + 0x90, &gcomps) && gcomps && Read(g_gun + 0x9A, &gcount))
            for (unsigned i = 0; i < gcount && i < 256; ++i)
                if (Read(gcomps + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == meshVt && Read(c + 0x40, &nd) && nd)
                {
                    uint32_t v = 0;
                    if (Read(nd + 0x80, &v) && v)
                        gunVal = v;
                    break;
                }
    }
    for (unsigned i = 0; i < count && i < 256; ++i)
    {
        uintptr_t c = 0, vt = 0, nd = 0;
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt != meshVt)
            continue;
        if (bit)
        {
            uint32_t f = 0;
            if (Read(c + 0x58, &f) && (f & 0x40u))
            {
                Write(c + 0x58, f & ~0x40u);
                g_bitCleared[c] = true;
            }
        }
        if (node && Read(c + 0x40, &nd) && nd)
        {
            uint32_t v = 0;
            if (Read(nd + 0x80, &v))
            {
                if (!g_nodeOrig.count(nd) && v != gunVal)
                    g_nodeOrig[nd] = v;
                if (v != gunVal)
                    Write(nd + 0x80, gunVal);
            }
        }
    }
}

void Frame(uintptr_t entity, uintptr_t comps, unsigned count, uintptr_t meshVt)
{
    const int b = settings::ConsumeHeatHuntButton();
    if (g_step >= 0 && entity != g_entity)
    {
        Restore();
        g_step = -1;
        Note("stopped: the player changed");
    }
    if (b == 5)
    {
        ComparePieces(comps, count, meshVt);
        return;
    }
    if (b == 4 && g_step >= 0)
    {
        Restore();
        g_step = -1;
        Note("stopped: every value put back");
        return;
    }
    if (b == 1)
    {
        if (g_step >= 0)
            Restore();
        Collect(comps, count, meshVt);
        g_entity = entity;
        if (g_cands.empty())
        {
            g_step = -1;
            Note("no candidate values found");
            return;
        }
        g_step = 0;
        g_lo = 0;
        g_hi = g_cands.size();
        g_testLo = 0;
        g_testHi = g_cands.size();
        Note("step 0: ALL %zu values zeroed -- is your glow gone?", g_cands.size());
    }
    else if ((b == 2 || b == 3) && g_step >= 0)
    {
        if (g_step == 0 && b == 3)
        {
            Restore();
            g_step = -1;
            Note("not among these %zu values: everything put back", g_cands.size());
            return;
        }
        if (g_step > 0)
        {
            if (b == 2)
                g_hi = g_testHi;
            else
                g_lo = g_testHi;
        }
        if (g_hi - g_lo <= 1)
        {
            const Cand& c = g_cands[g_lo];
            float f;
            memcpy(&f, &c.orig, 4);
            g_testLo = g_lo;
            g_testHi = g_hi;
            ++g_step;
            Note("FOUND: piece %d (%llX) %s +0x%X = %.4f (zeroed now; stop puts it back)", c.piece, static_cast<unsigned long long>(c.id), c.obj,
                 c.off, f);
        }
        else
        {
            ++g_step;
            g_testLo = g_lo;
            g_testHi = g_lo + (g_hi - g_lo) / 2;
            Note("step %d: %zu values zeroed (%zu left) -- glow gone?", g_step, g_testHi - g_testLo, g_hi - g_lo);
        }
    }
    if (g_step >= 0)
        Apply(g_testLo, g_testHi);
}
} // namespace heathunt

void MeshHideFrame(uintptr_t entity)
{
    using namespace settings;
    static uintptr_t lastEntity = 0;
    static bool ours[kMeshPieces] = {};
    uintptr_t comps = 0;
    unsigned short count = 0;
    if (!entity || !Read(entity + 0x90, &comps) || !comps || !Read(entity + 0x9A, &count))
        return;
    if (entity != lastEntity)
    {
        lastEntity = entity;
        memset(ours, 0, sizeof(ours));
    }
    const uintptr_t meshVt = Base() + 0x45E2BD0;
    // ADDED PIECES (2026-12-11, the NVG glass): the mesh ids that appear when the player's set of pieces changes (gear put
    // on -- the NVG models share ids across models, so no fixed table works). settings::kNvgHide hides the k-th of them.
    static std::vector<uint64_t> prevIds, added;
    {
        std::vector<uint64_t> cur;
        for (unsigned i = 0; i < count && i < 256; ++i)
        {
            uintptr_t c = 0, vt = 0, res = 0;
            uint64_t id = 0;
            if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == meshVt && Read(c + 0x38, &res) && res && Read(res + 0x10, &id))
                cur.push_back(id);
        }
        if (cur != prevIds)
        {
            std::vector<uint64_t> fresh;
            for (uint64_t id : cur)
                if (std::find(prevIds.begin(), prevIds.end(), id) == prevIds.end())
                    fresh.push_back(id);
            if (!prevIds.empty() && !fresh.empty())
            {
                added = fresh;
                char list[96] = "";
                int at = 0;
                for (size_t k = 0; k < added.size() && at < 80; ++k)
                    at += snprintf(list + at, sizeof(list) - at, "%s%llX", k ? ", " : "", static_cast<unsigned long long>(added[k]));
                snprintf(gNvgPiecesNote, sizeof(gNvgPiecesNote), "%zu added: %s", added.size(), list);
                gNvgAddedCount = static_cast<int>(added.size());
                {
                    std::vector<uint64_t> sorted = added;
                    std::sort(sorted.begin(), sorted.end());
                    uint64_t h = 1469598103934665603ull;
                    for (uint64_t x : sorted)
                        h = (h ^ x) * 1099511628211ull;
                    gNvgModelKey = h;
                    settings::NoteNvgPieces(h, sorted); // (NVG PROFILES: the pieces this key stands for)
                }
                BPVR_LOG("mesh hide: %zu piece(s) added to the player: %s", added.size(), list);
            }
            else
                added.erase(std::remove_if(added.begin(), added.end(), [&](uint64_t id) { return std::find(cur.begin(), cur.end(), id) == cur.end(); }),
                            added.end());
            gNvgAddedCount = static_cast<int>(added.size());
            if (added.empty())
                gNvgModelKey = 0;
            // (NVG PROFILES, 2026-12-11: a known NVG -- its own profile or parts learnt -- whose pieces are all on the player
            // wins over the last gear change's pieces, so a hat put on after the NVG doesn't take its place; an NVG worn
            // since loading is found too.)
            {
                std::vector<unsigned long long> known;
                if (const unsigned long long k = settings::FindNvg(cur, &known))
                {
                    if (k != gNvgModelKey)
                        BPVR_LOG("mesh hide: the NVG %llX (%zu pieces) is on the player: its profile and parts", k, known.size());
                    gNvgModelKey = k;
                    added.assign(known.begin(), known.end());
                    gNvgAddedCount = static_cast<int>(added.size());
                }
            }
            prevIds = cur;
            // (NVG PROFILES: the lens holes of this NVG; an edit links the profile to these pieces)
            settings::SetActiveNvg(gNvgModelKey, std::vector<unsigned long long>(added.begin(), added.end()));
        }
    }
    if (gNvgPartSearch) // (the culling trace found the goggles' parts: where their start indices live)
    {
        gNvgPartSearch = false;
        NvgPartSearch(comps, count, meshVt, added);
    }
    heathunt::Frame(entity, comps, count, meshVt); // (HEAT HUNT)
    heathunt::TryFrame(comps, count, meshVt);      // (HEAT TEST)
    if (settings::kHeadBoneView)
        actionwatch::Frame(entity, comps, count);   // (ACTION WATCH: which gameplay actions run -- special moves)
    int piece = 0;
    // (2026-12-10, user: another player didn't have the same face parts hidden) Each piece's id, slot (by id = named, else
    // its position) and state, logged whenever the player's set of pieces changes.
    char listing[2048];
    int at = 0;
    uint64_t signature = 1469598103934665603ull;
    for (unsigned i = 0; i < count && i < 256 && piece < kMeshPieces; ++i)
    {
        uintptr_t c = 0, vt = 0;
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt != meshVt)
            continue;
        uint32_t flags = 0;
        if (Read(c + 0x58, &flags))
        {
            const int slot = MeshSlot(c, piece); // MESH IDS
            bool want = kHideBodyAll || (slot >= 0 && slot < kMeshPieces && !kMeshShown[slot]);
            {
                uintptr_t res = 0;
                uint64_t id = 0;
                if (Read(c + 0x38, &res) && res)
                    Read(res + 0x10, &id);
                // (2026-12-11, user: one NVG vanished in first person, seen in third person; log: its piece 1BE2EF9223D, id not
                // known, took face slot 5 by its position -- hidden with the face) The NVG's own pieces never take a slot by
                // position: only "hide all", the test hide below or the parts learning hides them.
                if (gNvgModelKey && !IsKnownMeshId(id) && std::find(added.begin(), added.end(), id) != added.end())
                    want = kHideBodyAll;
                // NVG PIECES (settings::kNvgHide, test): the k-th added piece, or all of them.
                for (size_t k = 0; k < added.size(); ++k)
                    if (id == added[k] && (kNvgHide == 7 || kNvgHide == static_cast<int>(k) + 1 || gNvgForceHide))
                        want = true;
                signature = (signature ^ id ^ (static_cast<uint64_t>(want) << 63)) * 1099511628211ull;
                if (at < static_cast<int>(sizeof(listing)) - 96)
                    at += snprintf(listing + at, sizeof(listing) - at, "\n    piece %2d: id %llX -> slot %2d (%s)%s", piece, static_cast<unsigned long long>(id), slot,
                                   slot != piece || IsKnownMeshId(id) ? "by id" : "by position: id not known", want ? " HIDDEN" : "");
            }
            if (want)
            {
                if (!(flags & 4u))
                {
                    Write(c + 0x58, flags | 4u);
                    ours[piece] = true;
                }
            }
            else if (ours[piece])
            {
                if (flags & 4u)
                    Write(c + 0x58, flags & ~4u);
                ours[piece] = false;
            }
        }
        ++piece;
    }
    snprintf(gMeshNote, sizeof(gMeshNote), "%d pieces on the player", piece);
    static uint64_t lastSignature = 0;
    if (piece && signature != lastSignature)
    {
        lastSignature = signature;
        listing[at] = 0;
        BPVR_LOG("mesh hide: %d body pieces on the player:%s", piece, listing);
    }
}

// Degrees about +X (pitch), +Z (yaw), +Y (roll) -- right, up, forward in the character's / a controller's frame --
// as one rotation: yaw * pitch * roll.
void QEuler(float pitchDeg, float yawDeg, float rollDeg, float out[4])
{
    const float p = pitchDeg * 0.00872665f, y = yawDeg * 0.00872665f, r = rollDeg * 0.00872665f; // half angles
    const float qp[4] = {std::sin(p), 0.0f, 0.0f, std::cos(p)};
    const float qy[4] = {0.0f, 0.0f, std::sin(y), std::cos(y)};
    const float qr[4] = {0.0f, std::sin(r), 0.0f, std::cos(r)};
    float t[4];
    QuatMul(qy, qp, t);
    QuatMul(t, qr, out);
    NormalizeQuat(out);
}

void NeckOffset(float out[4]) { QEuler(settings::kNeckPitchDeg, settings::kNeckYawDeg, settings::kNeckRollDeg, out); }

// Rigid transforms (position + rotation), for the gun's grip.
struct Xf
{
    float p[3] = {0, 0, 0};
    float q[4] = {0, 0, 0, 1};
};
Xf XfOf(const float* pos, const float* rot)
{
    Xf x;
    memcpy(x.p, pos, sizeof(x.p));
    memcpy(x.q, rot, sizeof(x.q));
    return x;
}
Xf XfMul(const Xf& a, const Xf& b) // a then b in a's frame
{
    Xf r;
    float t[3];
    QuatRotate(a.q, b.p, t);
    for (int k = 0; k < 3; ++k)
        r.p[k] = a.p[k] + t[k];
    QuatMul(a.q, b.q, r.q);
    NormalizeQuat(r.q);
    return r;
}
Xf XfInv(const Xf& a)
{
    Xf r;
    QConj(a.q, r.q);
    float t[3];
    QuatRotate(r.q, a.p, t);
    for (int k = 0; k < 3; ++k)
        r.p[k] = -t[k];
    return r;
}

// GUN GRIP (2026-11-29). The gun's own skeleton (GUN BONES) names its hand points (CRC32 against the game's strings,
// bpvr_gun_bones.txt of a rifle): 0 wb-gunroot (the back: where the gun hangs from the game's bone), 7 wb-HandRight
// (the grip, 18 cm forward / 12 cm under the bore), 8 wb-HandRight_SYM, 18 wb-Foregrip, 19 wb-HandLeft (the secondary
// grip), 20 wb-HandLeft_SYM, 28 wb-Muzzle, 14 wb-Scope, 11 wb-Magazine, 15 wb-Stock, 13 wb-Receiver, 27 wb-Barrel,
// 3 wb-ChargingHandle. The grip's transform in the gun's frame (its pose walked, the root at the gun entity), this
// frame; found by hash, so every weapon that has it works the same way.
constexpr uint32_t kHashHandRight = 0x1BD2DF4E, kHashHandLeft = 0x68D6F1C1;
// The gun's skeleton as GunBoneInGunFrame last read it (frame callback thread; MANUAL RELOAD writes through it).
uintptr_t g_gunCachedGun = 0, g_gunCachedOwner = 0;
std::vector<uint16_t> g_gunParents;
std::vector<uint32_t> g_gunHashes;
bool GunBoneInGunFrame(uintptr_t gunEnt, uint32_t hash, Xf* out, int* index)
{
    uintptr_t& cachedGun = g_gunCachedGun;
    uintptr_t& cachedOwner = g_gunCachedOwner;
    std::vector<uint16_t>& parents = g_gunParents;
    std::vector<uint32_t>& hashes = g_gunHashes;
    if (gunEnt != cachedGun)
    {
        cachedGun = gunEnt;
        cachedOwner = 0;
        parents.clear();
        hashes.clear();
        uintptr_t comps = 0;
        unsigned short count = 0;
        if (gunEnt && Read(gunEnt + 0x90, &comps) && comps && Read(gunEnt + 0x9A, &count))
            for (unsigned i = 0; i < count && i < 128 && !cachedOwner; ++i)
            {
                uintptr_t c = 0, vt = 0;
                if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == Base() + 0x4645E28)
                    cachedOwner = c;
            }
        uintptr_t pose = 0, skel = 0, recs = 0;
        unsigned short n = 0;
        if (cachedOwner && Read(cachedOwner + 0x1F8, &pose) && pose && Read(pose + 0x240, &skel) && skel && Read(skel + 0x62, &n) && n && n <= 1000 &&
            Read(skel + 0x70, &recs) && recs)
        {
            std::vector<uint16_t> rec(static_cast<size_t>(n) * 8);
            if (ReadBytes(recs, rec.data(), rec.size() * sizeof(uint16_t)))
            {
                parents.resize(n);
                hashes.resize(n);
                for (int b = 0; b < n; ++b)
                {
                    parents[b] = rec[8 * static_cast<size_t>(b)];
                    hashes[b] = rec[8 * static_cast<size_t>(b) + 6] | (static_cast<uint32_t>(rec[8 * static_cast<size_t>(b) + 7]) << 16);
                }
            }
        }
        int right = -1, left = -1;
        for (size_t b = 0; b < hashes.size(); ++b)
        {
            if (hashes[b] == kHashHandRight)
                right = static_cast<int>(b);
            if (hashes[b] == kHashHandLeft)
                left = static_cast<int>(b);
        }
        BPVR_LOG("gun grip: gun %p, %zu bones: wb-HandRight %d, wb-HandLeft %d", reinterpret_cast<void*>(gunEnt), hashes.size(), right, left);
    }
    int b = -1;
    for (size_t i = 0; i < hashes.size(); ++i)
        if (hashes[i] == hash)
            b = static_cast<int>(i);
    if (index)
        *index = b;
    uintptr_t pose = 0, bones = 0;
    if (b < 0 || !cachedOwner || !Read(cachedOwner + 0x1F8, &pose) || !pose || !Read(pose + kPoseBones, &bones) || !bones)
        return false;
    // Compose the chain root -> b (parent-relative locals).
    int chain[64], depth = 0;
    for (int c = b; c >= 0 && c < static_cast<int>(parents.size()) && depth < 64; c = parents[c] == 0xFFFF ? -1 : parents[c])
        chain[depth++] = c;
    Xf x;
    for (int i = depth - 1; i >= 0; --i)
    {
        float l[8];
        if (!ReadBytes(bones + 0x20 * static_cast<uintptr_t>(chain[i]), l, sizeof(l)))
            return false;
        x = XfMul(x, XfOf(l, l + 4));
    }
    *out = x;
    return true;
}

// ==== MANUAL RELOAD (2026-12-02, user: "bring over ... the manual reloading. Breakpoint, during reload and the
// magazine is dropped, actually instantiates a magazine mesh ... I would like to reuse that system"; "pull new
// magazines from the existing chest rigs rather than thin air") ====
// The off hand's grip at the gun's magazine (its skeleton's wb-Magazine, found by hash: every weapon that has one)
// takes it; it slides down the magwell line and past kMagPullCm is free in the hand (2026-12-03, MOHW's path). Brought
// back it reseats with no reload; let go anywhere else it drops, and only then is the game's own reload started (a tap
// of X on the VR pad; its animation is never requested: ANIMATION REQUESTS). Firing is blocked until a magazine is
// seated: the off hand's grip in the pouch zone (ahead of / below Spine2) takes one -- the gun's magazine bone
// (wb-Magazine's top ancestor under the gun's body, bone 10 on the rifle) is moved to the hand, the piece shown,
// snapped by kPouchGrab -- and slid in along the magwell line it seats (kMagLockRangeCm / kMagSeatRangeCm), the
// reload action finished there. Let go on the way = dropped (take another).
// The magazine PIECE (for hiding): learned from the game's own reloads -- the gun's only mesh piece that sets bit
// 0x02 for ~0.3 s (live 12:07 / 12:11 / 13:40 / 13:59: piece 2, resource id 0x181B2D0A1EA, A1 -> A3 -> A1) -- kept
// in bpvr_magazines.txt by resource id.
uint64_t MeshResourceId(uintptr_t comp);
constexpr uint32_t kHashMagazine = 0xB1EAD5FE; // wb-Magazine (CRC32; wb-Magwell 0x1F27D31F is bone 12 on the rifle)
std::atomic<bool> g_reloadBlockFire{false};
std::atomic<unsigned long long> g_reloadPressUntil{0};
// MAGAZINE DROP HOLD (MagDropFrame): ManualReloadFrame says whether the off hand has the pulled magazine (and which hand
// is the off one); the STACK CATCH gives this pull's reload action.
std::atomic<bool> g_mdWantHold{false};
std::atomic<int> g_mdOff{0};
std::atomic<uintptr_t> g_mdAction{0};
// FINISH AT THE SEAT (2026-12-03, user: the new magazine "can't be seated before the reload finishes ... control the whole
// flow"): the reload action's finish (vt+0x80, MdFinishHook) is held from the pull until the new magazine is seated;
// at the seat its timer +0x148 is set below zero, so its next update (GRB.exe+22FDB90) finishes it at once.
std::atomic<bool> g_reloadSeatPending{false};
// EARLY POUCH GRAB (2026-12-03, user: a pouch magazine grabbed "too early ... another magazine instantiates and goes
// flying, then the mag in my hand disappears"): the game's drop event (~830 ms after the pull) came after the pouch grab,
// so it spawned the old magazine from the hand and hid the piece (now the new magazine). Set at a pouch grab before the
// game's drop: MagDropFrame cancels that drop (+0x154 = 8) when it comes. Cleared at each pull.
std::atomic<bool> g_mdCancelDrop{false};
std::atomic<unsigned long long> g_reloadSeatAt{0};
bool IsReloadAction(uintptr_t o);
extern std::atomic<uintptr_t> g_sigBlockedAction; // NO GAME RELOAD ANIMATION, below
// SKIP TO THE DROP: removed 2026-12-03 (user: no animation speedups; the reload animation is not requested at all now).
std::atomic<unsigned long long> g_reloadFastUntil{0};
std::atomic<long long> g_reloadFastCalls{0};
std::vector<uint64_t> g_magIds;

// HAND HISTORY (2026-12-03, user: the released magazine "falls from my hand, but does not use my hand's velocity"): the
// controllers' world poses with their time (SetHandTargets), for the throw. The drop step's velocity is (bone now -
// +0x100) / dt and its spin from +0x110 against the bone's rotation (analysis/reload_trace_funcs.txt, GRB.exe+22D4AB0);
// MagDropFrame refreshed +0x100 / +0x110 from the bone in the frame of the let-go, and the bone hadn't moved by the
// drop's update, so both came out 0. At the let-go they are now set one game frame back along the hand's motion.
struct HandSample
{
    double t = 0.0;
    double pos[3] = {};
    float rot[4] = {0, 0, 0, 1};
};
constexpr int kHandHist = 32;
std::mutex g_handHistMutex;
HandSample g_handHist[2][kHandHist]; // under g_handHistMutex
int g_handHistAt[2] = {}, g_handHistCount[2] = {};

double NowSeconds()
{
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(freq.QuadPart);
}

void PushHandSample(int side, const double pos[3], const float rot[4])
{
    std::lock_guard<std::mutex> lock(g_handHistMutex);
    HandSample& h = g_handHist[side][g_handHistAt[side]];
    h.t = NowSeconds();
    memcpy(h.pos, pos, sizeof(h.pos));
    memcpy(h.rot, rot, sizeof(h.rot));
    g_handHistAt[side] = (g_handHistAt[side] + 1) % kHandHist;
    g_handHistCount[side] = std::min(g_handHistCount[side] + 1, kHandHist);
}

// The hand's world velocity (m/s) and its rotation over `dt` seconds (world frame: rot(t) = step * rot(t - dt)), from
// the newest sample and the newest one at least `window` seconds older. False with no usable pair.
bool HandMotion(int side, double window, float dt, float vel[3], float step[4])
{
    std::lock_guard<std::mutex> lock(g_handHistMutex);
    const int n = g_handHistCount[side];
    if (n < 2)
        return false;
    const HandSample& a = g_handHist[side][(g_handHistAt[side] + kHandHist - 1) % kHandHist];
    if (NowSeconds() - a.t > 0.1)
        return false; // stale
    for (int i = 2; i <= n; ++i)
    {
        const HandSample& b = g_handHist[side][(g_handHistAt[side] + kHandHist - i) % kHandHist];
        const double span = a.t - b.t;
        if (span < window && i < n)
            continue;
        if (span <= 1e-4)
            return false;
        for (int k = 0; k < 3; ++k)
            vel[k] = static_cast<float>((a.pos[k] - b.pos[k]) / span);
        float inv[4], d[4];
        QConj(b.rot, inv);
        QuatMul(a.rot, inv, d);
        NormalizeQuat(d);
        if (d[3] < 0.0f)
            for (float& v : d)
                v = -v;
        QScale(d, static_cast<float>(dt / span), step);
        NormalizeQuat(step);
        return true;
    }
    return false;
}

// GUN MAGAZINE IN THE HAND (2026-12-03, user: "keep a magazine in hand and visible when I first grab it out of the
// well" / "spawn magazines on the chest that are visible, rather than find one nearby in the world"). Our write of the
// gun's magazine bone at the frame callback held in 0 frames (live 17:24): the gun's own animation rewrites its pose
// later in the frame, so the piece was hidden instead and a found dropped magazine stood in. Now the write is made at
// the gun's own animation stages, like the player's bone edits: the gun's animation component gets the player's
// component vtable copy (same class, GRB.exe+4646620) and HookedPoint applies this target after component +0x270 /
// +0x280 / +0x168 for that object (the last one that runs wins). ManualReloadFrame sets it each frame the hand has the
// magazine (pulled, or taken from the pouches); the gun's own piece is then shown in the hand.
struct GunMagEdit
{
    std::mutex m;
    uintptr_t comp = 0, owner = 0;
    std::vector<uint16_t> parents;
    int bone = -1;
    bool want = false;
    float target[7] = {}; // the moved bone in the gun's model frame: position, rotation
    long long applied[kEditPoints] = {}, failed = 0;
    // Live 10:35 (user: no visual difference): "no animation component on the gun entity" -- the gun's pose isn't
    // updated by a component of its own (maybe inside the player's animation), so the target is also applied after
    // each of the PLAYER's points. The frame callback checks whether the last write survived (lastLocal).
    long long viaPlayer[kEditPoints] = {};
    // MAGAZINE FLIGHT (ManualReloadFrame -> MagDropFrame): after the let-go the gun's piece flies on (gravity) until the
    // game's drop spawns the real one at it; the drop takes this velocity / spin (per 1/90 s), and once it is released
    // the flight stops advancing so the drop's (bone - +0x100) / dt is exactly it.
    bool flying = false, flightFrozen = false;
    float flightVel[3] = {}, flightStep[4] = {0, 0, 0, 1};
    std::vector<int> restBones;    // MAGAZINE FROZEN IN THE HAND: the moved bone's subtree, and its locals at rest
    std::vector<float> restLocals; // (8 floats per bone)
    float lastLocal[8] = {};
    bool haveLast = false;
    int lastPoint = -1;
    bool lastViaPlayer = false;
    long long survived = 0, lost = 0;
};
GunMagEdit g_gunMag;
std::atomic<uintptr_t> g_gunAnimComp{0};
// The gun's piece follows our writes (ManualReloadFrame's survival check): the drop is then made from the gun's own
// magazine bone (where the visible magazine is), not retargeted to the hand's Prop bone.
std::atomic<bool> g_gunMagFollows{false};
bool InstallGunMagHook(uintptr_t gunEnt, uintptr_t owner, uintptr_t playerEnt, uintptr_t playerOwner); // after the player's hooks (InstallEvalHook)

// "(gun's / player's <point> N, ...; N failed; survived N of M)" since the last call, then reset.
std::string GunMagCounts()
{
    std::lock_guard<std::mutex> lock(g_gunMag.m);
    std::string out = "(";
    bool any = false;
    for (int p = 0; p < kEditPoints; ++p)
        for (int via = 0; via < 2; ++via)
        {
            long long& n = via ? g_gunMag.viaPlayer[p] : g_gunMag.applied[p];
            if (!n)
                continue;
            char b[96];
            snprintf(b, sizeof(b), "%s%s %s %lld", any ? ", " : "", via ? "player's" : "gun's", kEditPointNames[p], n);
            out += b;
            any = true;
            n = 0;
        }
    char b[160];
    snprintf(b, sizeof(b), "%s%lld failed; the last write survived to the frame callback in %lld of %lld frames)", any ? "; " : "none ran; ",
             g_gunMag.failed, g_gunMag.survived, g_gunMag.survived + g_gunMag.lost);
    out += b;
    g_gunMag.failed = 0;
    g_gunMag.survived = g_gunMag.lost = 0;
    return out;
}

void LoadMagIds()
{
    static bool loaded = false;
    if (loaded)
        return;
    loaded = true;
    g_magIds = {0x181B2D0A1EAull}; // the rifle's, live 2026-12-02
    FILE* f = nullptr;
    if (fopen_s(&f, (ModuleFolder() + "bpvr_magazines.txt").c_str(), "r") == 0 && f)
    {
        char line[128];
        while (fgets(line, sizeof(line), f))
        {
            unsigned long long id = 0;
            if (sscanf_s(line, "%llx", &id) == 1 && id && std::find(g_magIds.begin(), g_magIds.end(), id) == g_magIds.end())
                g_magIds.push_back(id);
        }
        fclose(f);
    }
    BPVR_LOG("manual reload: %zu magazine mesh ids known", g_magIds.size());
}

void AddMagId(uint64_t id)
{
    LoadMagIds();
    if (!id || std::find(g_magIds.begin(), g_magIds.end(), id) != g_magIds.end())
        return;
    g_magIds.push_back(id);
    FILE* f = nullptr;
    if (fopen_s(&f, (ModuleFolder() + "bpvr_magazines.txt").c_str(), "a") == 0 && f)
    {
        fprintf(f, "%llX\n", static_cast<unsigned long long>(id));
        fclose(f);
    }
    BPVR_LOG("manual reload: learned a magazine mesh piece (resource id %llX) from the game's reload", static_cast<unsigned long long>(id));
}

// The gun's mesh pieces (vtable GRB.exe+45E2BD0) with their flags.
int GunMeshPieces(uintptr_t gunEnt, uintptr_t* comps, uint32_t* flags, int max)
{
    uintptr_t list = 0;
    unsigned short count = 0;
    if (!gunEnt || !Read(gunEnt + 0x90, &list) || !list || !Read(gunEnt + 0x9A, &count))
        return 0;
    const uintptr_t meshVt = Base() + 0x45E2BD0;
    int k = 0;
    for (unsigned i = 0; i < count && i < 128 && k < max; ++i)
    {
        uintptr_t c = 0, vt = 0;
        if (Read(list + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == meshVt && Read(c + 0x58, &flags[k]))
            comps[k++] = c;
    }
    return k;
}

// VEHICLE KEY (vehicle.cpp; 2026-12-10): the seat's chain of attachment parents up to the vehicle, each entity's mesh
// pieces counted (its component list +0x90 / +0x9A, mesh vtable GRB.exe+45E2BD0); the key = the first piece id of the
// entity in the chain with the most pieces (the vehicle's body). Logged once per seat, so the live chain can be checked.
uintptr_t ResolveHandle(uintptr_t at); // THE GUN, below
unsigned long long VehicleKey(uintptr_t seat)
{
    unsigned long long key = 0;
    int best = 0;
    uintptr_t e = seat;
    char line[700];
    size_t used = 0;
    for (int depth = 0; depth < 8 && e; ++depth)
    {
        uintptr_t comps[64];
        uint32_t flags[64];
        const int n = GunMeshPieces(e, comps, flags, 64);
        const unsigned long long first = n > 0 ? MeshResourceId(comps[0]) : 0;
        uintptr_t vt = 0;
        Read(e, &vt);
        if (used + 120 < sizeof(line))
            used += static_cast<size_t>(snprintf(line + used, sizeof(line) - used, "%s[%d] %p vt GRB.exe+%llX, %d mesh pieces, first %llX", depth ? " <- " : "",
                                                 depth, reinterpret_cast<void*>(e), static_cast<unsigned long long>(vt >= Base() ? vt - Base() : 0), n, first));
        if (n > best && first)
        {
            best = n;
            key = first;
        }
        uintptr_t link = 0, parent = 0;
        int type = 0;
        if (Read(e + 0x10, &link) && link > 0x10000 && Read(link + 0x08, &type) && (type == 1 || type == 2))
            parent = ResolveHandle(link + (type == 1 ? 0x10 : 0x18));
        if (!parent || parent == e)
            break;
        e = parent;
    }
    static int logs = 0;
    if (logs++ < 40)
        BPVR_LOG("vehicle key: %llX from the seat's chain %s", key, used ? line : "(empty)");
    return key;
}

// GUN PARTS / OPTICS (2026-12-06, user: "can you identify scopes?"). Every attachment is one of the gun's mesh pieces,
// each with a resource id stable across launches. On a new gun, a change of its pieces, or the dashboard's Optic row:
// each piece's id and flags, and the printable strings its component and its resource [comp+0x38] point to (one and
// two pointers deep) -- if the game keeps asset names there, the optic is the piece named scope / sight / optic / holo /
// reflex / acog / dot. Per weapon (its skeleton key) the last piece set is kept, so a swap at the gunsmith logs exactly
// which ids went and came: the optic's id, even without names.
bool GunPartString(uintptr_t p, char* out, size_t n)
{
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || n < 8)
        return false;
    unsigned char b[80] = {};
    if (!ReadBytes(p, b, sizeof(b)) && !ReadBytes(p, b, 16))
        return false;
    size_t k = 0, letters = 0;
    while (k < sizeof(b) && b[k] >= 0x20 && b[k] < 0x7F)
    {
        letters += (b[k] | 0x20) >= 'a' && (b[k] | 0x20) <= 'z';
        ++k;
    }
    if (k < 5 || k == sizeof(b) || b[k] != 0 || letters < 3)
        return false;
    const size_t m = std::min(k, n - 1);
    memcpy(out, b, m);
    out[m] = 0;
    return true;
}

void GunPartsFrame(uintptr_t gunEnt, unsigned key, unsigned opticSig, int opticBones, int keptBones)
{
    static uintptr_t lastGun = 0;
    static std::vector<uint64_t> lastIds;
    static unsigned long long next = 0;
    static std::map<unsigned, std::vector<uint64_t>> seen; // per weapon: its last piece set
    const bool rescan = settings::ConsumeGunPartsRescan();
    const unsigned long long now = GetTickCount64();
    if (!gunEnt || !key || (!rescan && gunEnt == lastGun && now < next))
        return;
    next = now + 500;
    uintptr_t comps[32];
    uint32_t flags[32];
    const int n = GunMeshPieces(gunEnt, comps, flags, 32);
    std::vector<uint64_t> ids(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        ids[i] = MeshResourceId(comps[i]);
    static unsigned lastSig = 0;
    if (!rescan && gunEnt == lastGun && ids == lastIds && opticSig == lastSig)
        return;
    lastGun = gunEnt;
    lastIds = ids;
    lastSig = opticSig;
    static int logs = 0;
    const bool loud = logs++ < 60 || rescan;
    // The optic, by name.
    static const char* const kOpticWords[] = {"scope", "sight", "optic", "holo", "reflex", "acog", "reddot", "red_dot", "magnif"};
    int optic = -1;
    char opticName[80] = "";
    for (int i = 0; i < n; ++i)
    {
        char found[4][80] = {};
        int nf = 0;
        auto take = [&](uintptr_t q) {
            char sbuf[80];
            if (nf >= 4 || !GunPartString(q, sbuf, sizeof(sbuf)))
                return;
            for (int j = 0; j < nf; ++j)
                if (!strcmp(found[j], sbuf))
                    return;
            memcpy(found[nf++], sbuf, sizeof(sbuf));
        };
        uintptr_t res = 0;
        Read(comps[i] + 0x38, &res);
        for (uintptr_t obj : {comps[i], res})
        {
            uintptr_t q[32] = {};
            if (!obj || !ReadBytes(obj, q, sizeof(q)))
                continue;
            for (uintptr_t p : q)
            {
                if (p < 0x10000 || p > 0x7FFFFFFFFFFFull)
                    continue;
                take(p);
                uintptr_t p2 = 0;
                if (Read(p, &p2))
                    take(p2);
            }
        }
        if (optic < 0)
            for (int j = 0; j < nf && optic < 0; ++j)
            {
                char lower[80];
                size_t L = strlen(found[j]);
                for (size_t c = 0; c <= L; ++c)
                    lower[c] = static_cast<char>(tolower(static_cast<unsigned char>(found[j][c])));
                for (const char* w : kOpticWords)
                    if (strstr(lower, w))
                    {
                        optic = i;
                        snprintf(opticName, sizeof(opticName), "%s", found[j]);
                        break;
                    }
            }
        if (loud)
            BPVR_LOG("gun parts: weapon %08X piece %d id %016llX flags %08X%s%s%s%s%s%s%s%s", key, i, static_cast<unsigned long long>(ids[i]), flags[i],
                     nf > 0 ? ": " : "", nf > 0 ? found[0] : "", nf > 1 ? " | " : "", nf > 1 ? found[1] : "", nf > 2 ? " | " : "", nf > 2 ? found[2] : "",
                     nf > 3 ? " | " : "", nf > 3 ? found[3] : "");
    }
    // The swap since this weapon was last seen: what went, what came.
    auto it = seen.find(key);
    if (it != seen.end() && it->second != ids)
    {
        char went[300] = "", came[300] = "";
        size_t uw = 0, uc = 0;
        for (uint64_t id : it->second)
            if (std::find(ids.begin(), ids.end(), id) == ids.end() && uw + 20 < sizeof(went))
                uw += static_cast<size_t>(snprintf(went + uw, sizeof(went) - uw, " %llX", static_cast<unsigned long long>(id)));
        for (uint64_t id : ids)
            if (std::find(it->second.begin(), it->second.end(), id) == it->second.end() && uc + 20 < sizeof(came))
                uc += static_cast<size_t>(snprintf(came + uc, sizeof(came) - uc, " %llX", static_cast<unsigned long long>(id)));
        BPVR_LOG("gun parts: weapon %08X attachments changed -- gone:%s; new:%s", key, uw ? went : " none", uc ? came : " none");
    }
    seen[key] = ids;
    // The optic: by the bones under wb-Scope (its own fingerprint; live 19:34-19:36 the two M4 optics were pieces
    // 181B2D0D45E / 140A1D20280 and no asset names came through), else a piece named like one.
    if (opticSig)
        snprintf(settings::gOpticNote, sizeof(settings::gOpticNote), "optic %08X (%d bones on wb-Scope)", opticSig, opticBones);
    else if (optic >= 0)
        snprintf(settings::gOpticNote, sizeof(settings::gOpticNote), "%s (piece %d, %llX)", opticName, optic,
                 static_cast<unsigned long long>(ids[optic]));
    else
        snprintf(settings::gOpticNote, sizeof(settings::gOpticNote), "none found on wb-Scope (%d parts in the log)", n);
    BPVR_LOG("gun parts: weapon %08X (%d bones outside the attachment sockets), %d pieces; %s", key, keptBones, n, settings::gOpticNote);
}

// Learns the magazine piece: the one piece that sets bit 0x02 while the others don't (the game's reload).
void MagLearnFrame(uintptr_t gunEnt, bool ours)
{
    static uintptr_t lastGun = 0;
    static uintptr_t lastComps[32] = {};
    static uint32_t lastFlags[32] = {};
    static int lastCount = 0;
    static uintptr_t pending = 0;
    static unsigned long long pendingAt = 0;
    uintptr_t comps[32];
    uint32_t flags[32];
    const int n = GunMeshPieces(gunEnt, comps, flags, 32);
    const unsigned long long now = GetTickCount64();
    if (gunEnt == lastGun && n == lastCount && !ours && n > 1)
    {
        int rose = -1, rises = 0;
        for (int i = 0; i < n; ++i)
        {
            if (comps[i] == lastComps[i] && !(lastFlags[i] & 2u) && (flags[i] & 2u))
            {
                rose = i;
                ++rises;
            }
            // Shown again within a second (the reload's ~0.3 s): that's the magazine.
            if (comps[i] == pending && (lastFlags[i] & 2u) && !(flags[i] & 2u))
            {
                if (now - pendingAt < 1000)
                    AddMagId(MeshResourceId(comps[i]));
                pending = 0;
            }
        }
        if (rises == 1)
        {
            pending = comps[rose];
            pendingAt = now;
        }
    }
    else
        pending = 0;
    lastGun = gunEnt;
    lastCount = n;
    memcpy(lastComps, comps, sizeof(uintptr_t) * n);
    memcpy(lastFlags, flags, sizeof(uint32_t) * n);
}

uintptr_t MagPiece(uintptr_t gunEnt)
{
    LoadMagIds();
    uintptr_t comps[32];
    uint32_t flags[32];
    const int n = GunMeshPieces(gunEnt, comps, flags, 32);
    for (int i = 0; i < n; ++i)
        if (std::find(g_magIds.begin(), g_magIds.end(), MeshResourceId(comps[i])) != g_magIds.end())
            return comps[i];
    return 0;
}

// DROPPED MAGAZINE (2026-12-02, user, live 17:23-17:24: "a moment later an animation spits a magazine from near the
// well to the ground where it stays visible. Can we intercept that mesh?"). The game's reload spawns a magazine
// entity of its own; its mesh component (vtable GRB.exe+45E2BD0) should share the gun's magazine piece's resource
// ([piece+0x38]). A background search for that resource pointer finds the new component (one the baseline -- taken
// when the gun is first seen -- doesn't have; first in the memory regions of the gun's own components, then
// everywhere), then its entity (component list +0x90, count +0x9A). settings::kDroppedMag 1: the entity's transform
// block (EntityTransform: rotation rows +0x40 / +0x50 / +0x60, position doubles +0x20) is written each frame to keep
// it in the off hand until the grip is let go; 2: hidden (+0x58 bit 0x02).
struct DropFind
{
    uintptr_t comp = 0, entity = 0;
    unsigned long long ms = 0;
    bool full = false;
};
std::atomic<bool> g_dropBaselineRunning{false};
std::atomic<unsigned long long> g_dropSearchId{0};
std::mutex g_dropMutex;
std::vector<uintptr_t> g_dropKnown; // components with the magazine's resource that aren't the new one (under g_dropMutex)
uintptr_t g_dropBaselineRes = 0;
DropFind g_dropFound;
unsigned long long g_dropFoundId = 0;
using Region = std::pair<uintptr_t, size_t>;

bool RegionOf(uintptr_t a, Region* out)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!a || VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT)
        return false;
    *out = {reinterpret_cast<uintptr_t>(mbi.BaseAddress), mbi.RegionSize};
    return true;
}

// Every 8-aligned qword equal to one of `values` (sorted), in `regions` or (nullptr) all private read-write memory.
void ScanSorted(const std::vector<uint64_t>& values, const std::vector<Region>* regions, std::vector<uintptr_t>& hits, size_t maxHits)
{
    if (values.empty())
        return;
    const size_t chunk = 0x100000;
    uint64_t* buffer = static_cast<uint64_t*>(VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!buffer)
        return;
    const uint64_t lo = values.front(), hi = values.back();
    auto scan = [&](uintptr_t base, size_t size) {
        for (uintptr_t at = base; at < base + size && hits.size() < maxHits; at += chunk)
        {
            const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(chunk, base + size - at));
            if (!ReadBytes(at, buffer, bytes))
                continue;
            for (size_t i = 0, n = bytes / 8; i < n; ++i)
            {
                const uint64_t q = buffer[i];
                if (q >= lo && q <= hi && std::binary_search(values.begin(), values.end(), q))
                    hits.push_back(at + 8 * i);
            }
        }
    };
    if (regions)
        for (const Region& r : *regions)
            scan(r.first, r.second);
    else
    {
        MEMORY_BASIC_INFORMATION mbi{};
        uintptr_t address = 0x10000;
        while (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
            if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE && base != reinterpret_cast<uintptr_t>(buffer))
                scan(base, size);
            address = base + size;
            if (address < base)
                break;
        }
    }
    VirtualFree(buffer, 0, MEM_RELEASE);
}

bool EntityHolds(uintptr_t e, uintptr_t comp)
{
    uintptr_t list = 0;
    unsigned short n = 0;
    if (!e || (e & 7) || !Read(e + 0x90, &list) || !list || (list & 7) || !Read(e + 0x9A, &n) || !n || n > 256)
        return false;
    for (unsigned i = 0; i < n; ++i)
    {
        uintptr_t c = 0;
        if (Read(list + 8 * static_cast<uintptr_t>(i), &c) && c == comp)
            return true;
    }
    return false;
}

// The entity whose component list holds `comp`: a pointer in the component (or one level further), else a search for
// the list (`scan`: the component's address in memory, then a [entity+0x90] pointing at the start of that list).
uintptr_t EntityOfComp(uintptr_t comp, bool scan, const char** how)
{
    for (uintptr_t off = 0x8; off < 0x60; off += 8)
    {
        uintptr_t p = 0;
        if (!Read(comp + off, &p) || !p)
            continue;
        if (EntityHolds(p, comp))
        {
            *how = "a pointer in the component";
            return p;
        }
        for (uintptr_t o2 = 0; o2 < 0x40; o2 += 8)
        {
            uintptr_t q = 0;
            if (Read(p + o2, &q) && EntityHolds(q, comp))
            {
                *how = "two pointers from the component";
                return q;
            }
        }
    }
    if (!scan)
        return 0;
    std::vector<uintptr_t> hits;
    ScanSorted({comp}, nullptr, hits, 32);
    std::vector<uint64_t> bases;
    for (uintptr_t h : hits)
        for (uintptr_t i = 0; i < 256; ++i)
            bases.push_back(h - 8 * i);
    std::sort(bases.begin(), bases.end());
    bases.erase(std::unique(bases.begin(), bases.end()), bases.end());
    std::vector<uintptr_t> lists;
    ScanSorted(bases, nullptr, lists, 256);
    for (uintptr_t l : lists)
        if (EntityHolds(l - 0x90, comp))
        {
            *how = "a search for its component list";
            return l - 0x90;
        }
    return 0;
}

// Live 18:06-18:08 (17:59 build): no new component shared the gun magazine's mesh after 5 reloads -- the dropped
// magazine is a different mesh. Live 18:41-18:43 (18:21 build, entity diff): found as a NEW ENTITY (vtable
// GRB.exe+46A1368) 0.8-0.9 m from the player at floor height with 3 components: a mesh (its own resource every time:
// ids F001EE49 / F001ED92 / F001F04D), an animation owner GRB.exe+4645E28 and GRB.exe+4654960. Our transform write held
// in 14 of 14 frames in the hand. The whole-memory pass takes ~2.8 s, so: that SIGNATURE (a mesh + 4645E28 + 4654960,
// at most 6 components, within 3 m of the player, not one found before) is looked for every few ms in the memory
// regions where dropped magazines were found before (and the gun's), from the pull; the whole memory once after the
// game's drop + 0.4 s when the fast passes found nothing (the first reload of a session). The gun's own entity never
// counts (live 18:41:44: before the baseline finished, the gun's own magazine piece was taken and hidden).
constexpr uintptr_t kEntityVt = 0x46A1368;
std::vector<uint64_t> g_dropEntBase;        // sorted: the entities of the last whole-memory pass (under g_dropMutex)
std::vector<uintptr_t> g_dropKnownEnts;     // dropped magazines already found (under g_dropMutex)
std::vector<Region> g_dropHintRegions;      // where dropped magazines' entities were found (under g_dropMutex)
std::atomic<unsigned long long> g_gameDropAt{0}; // when the game hid the gun's piece (its reload dropped the magazine)

// The entity's position relative to the player, false without one.
bool EntityRel(uintptr_t e, const std::array<double, 3>& player, double rel[3])
{
    const uintptr_t t = EntityTransform(e);
    double pos[3];
    if (!t || !ReadBytes(t + 0x20, pos, sizeof(pos)))
        return false;
    for (int k = 0; k < 3; ++k)
        rel[k] = pos[k] - player[k];
    return std::isfinite(rel[0]) && std::isfinite(rel[1]) && std::isfinite(rel[2]);
}

// A dropped magazine's components: a mesh, an animation owner (4645E28) and 4654960, at most 6 in all. *mesh = its mesh.
bool DropSignature(uintptr_t e, uintptr_t* mesh, unsigned* count)
{
    uintptr_t list = 0;
    unsigned short n = 0;
    if (!e || !Read(e + 0x90, &list) || !list || !Read(e + 0x9A, &n) || !n || n > 6)
        return false;
    const uintptr_t meshVt = Base() + 0x45E2BD0, ownerVt = Base() + 0x4645E28, otherVt = Base() + 0x4654960;
    bool haveOwner = false, haveOther = false;
    *mesh = 0;
    for (unsigned i = 0; i < n; ++i)
    {
        uintptr_t c = 0, vt = 0;
        if (!Read(list + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt))
            continue;
        if (vt == meshVt && !*mesh)
            *mesh = c;
        haveOwner |= vt == ownerVt;
        haveOther |= vt == otherVt;
    }
    *count = n;
    return *mesh && haveOwner && haveOther;
}

void DropBaselineThread(uintptr_t res)
{
    const unsigned long long t0 = GetTickCount64();
    std::vector<uintptr_t> hits;
    ScanSorted({Base() + kEntityVt}, nullptr, hits, 2000000);
    std::sort(hits.begin(), hits.end());
    {
        std::lock_guard<std::mutex> lock(g_dropMutex);
        g_dropEntBase.assign(hits.begin(), hits.end());
        g_dropBaselineRes = res;
    }
    BPVR_LOG("dropped magazine: baseline: %zu entities (%llu ms)", hits.size(), GetTickCount64() - t0);
    g_dropBaselineRunning.store(false);
}

void DropSearchThread(unsigned long long id, uintptr_t gunEnt, std::vector<Region> hint, std::array<double, 3> player)
{
    const unsigned long long t0 = GetTickCount64();
    std::vector<uint64_t> base;
    std::vector<uintptr_t> known;
    {
        std::lock_guard<std::mutex> lock(g_dropMutex);
        for (const Region& r : g_dropHintRegions)
            if (std::find(hint.begin(), hint.end(), r) == hint.end())
                hint.push_back(r);
        base = g_dropEntBase;
        known = g_dropKnownEnts;
    }
    const uintptr_t entVt = Base() + kEntityVt;
    int passes = 0;
    auto take = [&](uintptr_t e, uintptr_t mesh, bool full, const char* how) {
        double rel[3] = {};
        EntityRel(e, player, rel);
        unsigned short n = 0;
        Read(e + 0x9A, &n);
        BPVR_LOG("dropped magazine: FOUND entity %p (%u components, mesh %p id %llX; %s) at %.2f %.2f %.2f m from the player, %llu ms after the pull "
                 "(%s, pass %d; the game's drop %lld ms after the pull)",
                 reinterpret_cast<void*>(e), n, reinterpret_cast<void*>(mesh), static_cast<unsigned long long>(MeshResourceId(mesh)), how, rel[0], rel[1],
                 rel[2], GetTickCount64() - t0, full ? "whole memory" : "the fast pass", passes,
                 g_gameDropAt.load() >= t0 ? static_cast<long long>(g_gameDropAt.load() - t0) : -1ll);
        std::lock_guard<std::mutex> lock(g_dropMutex);
        g_dropKnownEnts.push_back(e);
        Region rg;
        if (RegionOf(e, &rg) && rg.second <= 0x10000000 && std::find(g_dropHintRegions.begin(), g_dropHintRegions.end(), rg) == g_dropHintRegions.end())
            g_dropHintRegions.push_back(rg);
        g_dropFound = {mesh, e, GetTickCount64() - t0, full};
        g_dropFoundId = id;
    };
    auto candidate = [&](uintptr_t e, uintptr_t* mesh, double* dist) {
        if (e == gunEnt || std::find(known.begin(), known.end(), e) != known.end() || std::binary_search(base.begin(), base.end(), e))
            return false;
        unsigned n = 0;
        double rel[3];
        if (!DropSignature(e, mesh, &n) || !EntityRel(e, player, rel))
            return false;
        *dist = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
        return *dist < 3.0;
    };
    // Fast passes until the game has dropped its magazine + 0.4 s (2.5 s at most).
    while (g_dropSearchId.load() == id && GetTickCount64() - t0 < 2500 && !hint.empty())
    {
        const unsigned long long drop = g_gameDropAt.load();
        if (drop >= t0 && GetTickCount64() > drop + 400)
            break;
        std::vector<uintptr_t> hits;
        ScanSorted({entVt}, &hint, hits, 200000);
        ++passes;
        for (uintptr_t e : hits)
        {
            uintptr_t mesh = 0;
            double dist = 0;
            if (candidate(e, &mesh, &dist))
            {
                take(e, mesh, false, "the signature");
                return;
            }
        }
        Sleep(5);
    }
    if (g_dropSearchId.load() != id)
        return;
    // The whole memory: a new entity with the signature, else (logged) the new ones near the player.
    std::vector<uintptr_t> hits;
    ScanSorted({entVt}, nullptr, hits, 2000000);
    ++passes;
    std::sort(hits.begin(), hits.end());
    uintptr_t best = 0, bestMesh = 0;
    double bestDist = 1e9;
    int newAll = 0, newNear = 0;
    for (uintptr_t e : hits)
    {
        if (std::binary_search(base.begin(), base.end(), e))
            continue;
        ++newAll;
        uintptr_t mesh = 0;
        double dist = 0;
        if (candidate(e, &mesh, &dist) && dist < bestDist)
        {
            bestDist = dist;
            best = e;
            bestMesh = mesh;
        }
        double rel[3];
        if (newNear < 12 && EntityRel(e, player, rel) && std::sqrt(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]) < 3.0)
        {
            ++newNear;
            unsigned n = 0;
            uintptr_t m = 0;
            const bool sig = DropSignature(e, &m, &n);
            BPVR_LOG("dropped magazine: new entity %p at %.2f %.2f %.2f m from the player%s", reinterpret_cast<void*>(e), rel[0], rel[1], rel[2],
                     sig ? " (a dropped magazine's components)" : "");
        }
    }
    BPVR_LOG("dropped magazine: whole memory %llu ms after the pull: %zu entities, %d new, %d new within 3 m", GetTickCount64() - t0, hits.size(), newAll,
             newNear);
    {
        std::lock_guard<std::mutex> lock(g_dropMutex);
        g_dropEntBase.assign(hits.begin(), hits.end());
    }
    if (best)
        take(best, bestMesh, true, "the signature");
    else
        BPVR_LOG("dropped magazine: not found (%d passes, %llu ms)", passes, GetTickCount64() - t0);
}

// Writes a transform block (rotation rows / columns like g_frameColumns, position doubles).
bool WriteBlock(uintptr_t t, const float q[4], const double pos[3])
{
    float m[12];
    if (!ReadBytes(t + 0x40, m, sizeof(m)))
        return false;
    for (int j = 0; j < 3; ++j)
    {
        const float axis[3] = {j == 0 ? 1.0f : 0.0f, j == 1 ? 1.0f : 0.0f, j == 2 ? 1.0f : 0.0f};
        float v[3];
        QuatRotate(q, axis, v);
        for (int i = 0; i < 3; ++i)
            if (g_frameColumns)
                m[4 * i + j] = v[i];
            else
                m[4 * j + i] = v[i];
    }
    return WriteBytes(t + 0x40, m, sizeof(m)) && WriteBytes(t + 0x20, pos, 3 * sizeof(double));
}

// Bone b of the gun (GunBoneInGunFrame's cache) to `want` in the gun's frame: its local in [owner+0x1F8] and, when
// the owner has a model-space pose [owner+0x200] of the same skeleton, b and its descendants there too. `restore`:
// writes this local instead.
bool GunWriteBone(int b, const Xf* want, const float* restore, float wrote[8])
{
    const uintptr_t owner = g_gunCachedOwner;
    const std::vector<uint16_t>& parents = g_gunParents;
    const int n = static_cast<int>(parents.size());
    uintptr_t pose = 0, bones = 0;
    if (!owner || b <= 0 || b >= n || !Read(owner + 0x1F8, &pose) || !pose || !Read(pose + kPoseBones, &bones) || !bones)
        return false;
    std::vector<float> local(static_cast<size_t>(n) * 8);
    if (!ReadBytes(bones, local.data(), local.size() * sizeof(float)))
        return false;
    float* l = &local[8 * static_cast<size_t>(b)];
    if (restore)
        memcpy(l, restore, 8 * sizeof(float));
    else
    {
        std::vector<float> model;
        WalkParents(parents, local, &model);
        const int p = parents[b];
        const Xf par = p < n ? XfOf(&model[8 * static_cast<size_t>(p)], &model[8 * static_cast<size_t>(p) + 4]) : Xf{};
        const Xf lx = XfMul(XfInv(par), *want);
        memcpy(l, lx.p, sizeof(lx.p));
        memcpy(l + 4, lx.q, sizeof(lx.q));
    }
    if (!WriteBytes(bones + 0x20 * static_cast<uintptr_t>(b), l, 8 * sizeof(float)))
        return false;
    if (wrote)
        memcpy(wrote, l, 8 * sizeof(float));
    uintptr_t mp = 0;
    PoseHeader mh;
    if (Read(owner + 0x200, &mp) && mp && mp != pose && ReadExactPose(mp, &mh) && mh.count == n && !mh.Global())
    {
        std::vector<float> model;
        WalkParents(parents, local, &model);
        for (int d = b; d < n; ++d)
        {
            bool under = false;
            for (int c = d; c >= 0 && c < n; c = parents[c] == 0xFFFF ? -1 : parents[c])
                if (c == b)
                {
                    under = true;
                    break;
                }
            if (!under)
                continue;
            const float* m = &model[8 * static_cast<size_t>(d)];
            WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(d), m, 3 * sizeof(float));
            WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(d) + 0x10, m + 4, 4 * sizeof(float));
        }
    }
    return true;
}

float Dist3(const float a[3], const float b[3])
{
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

// Called from the frame function's GUN GRIP block (g_ikMutex held). Returns true while it has the off hand (the
// two-handed grip doesn't take that press).
// BODY SLOTS (settings.h): which slot a hand at p (character frame) would take -- inside its box, the highest priority x
// active (0 never); -1 none. Active: something there to grab -- the pouch only while the gun waits for a magazine
// (MANUAL RELOAD's kEmpty); the others always for now (their weapons / gear aren't traced yet).
std::atomic<unsigned long long> g_pouchWantTick{0};
std::atomic<unsigned short> g_slotPadMask{0};
bool SlotActive(int i)
{
    if (i == settings::kSlotPouch)
        return settings::kManualReload && GetTickCount64() - g_pouchWantTick.load(std::memory_order_relaxed) < 250;
    return true;
}
bool SlotInside(const IkShared& s, int i, const float p[3])
{
    float d[3], inv[4], l[3];
    for (int k = 0; k < 3; ++k)
        d[k] = p[k] - s.slotCenter[i][k];
    QConj(s.slotQ[i], inv);
    QuatRotate(inv, d, l);
    for (int k = 0; k < 3; ++k)
        if (std::fabs(l[k]) > 0.005f * settings::kSlotSizeCm[i][k])
            return false;
    return true;
}
// WEAPON PROFILES: a box in the gun's frame (rotation q, character frame) on a base point, offset / sized in cm (x right,
// y forward along the barrel, z up): its centre, and whether p is inside.
void GunBoxCentre(const float base[3], const float q[4], const float offCm[3], float out[3])
{
    float off[3], r[3];
    for (int k = 0; k < 3; ++k)
        off[k] = offCm[k] * 0.01f;
    QuatRotate(q, off, r);
    for (int k = 0; k < 3; ++k)
        out[k] = base[k] + r[k];
}
bool InGunBox(const float centre[3], const float q[4], const float sizeCm[3], const float p[3])
{
    float d[3], inv[4], l[3];
    for (int k = 0; k < 3; ++k)
        d[k] = p[k] - centre[k];
    QConj(q, inv);
    QuatRotate(inv, d, l);
    for (int k = 0; k < 3; ++k)
        if (std::fabs(l[k]) > 0.005f * sizeCm[k])
            return false;
    return true;
}
// The weapon's key (WEAPON PROFILES): FNV-1a over its skeleton's bone hashes (GunBoneInGunFrame's last read), leaving
// out every bone under an attachment socket -- live 19:34-19:36 (user, an M4 with its two optics) the whole skeleton's
// hash changed with the optic (89D77398 / 31959C30: the optic brings its own bones), so the same gun counted as two.
// Bone hashes are CRC32s of the names (wb-Magazine B1EAD5FE, wb-Scope 63E0810E). The bones under wb-Scope are the
// optic's own: their hash (*optic, 0 = none / no bones) tells optics apart. 0 = not read.
uint32_t BoneNameCrc(const char* s)
{
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; ++s)
    {
        c ^= static_cast<uint8_t>(*s);
        for (int k = 0; k < 8; ++k)
            c = (c & 1u) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}
unsigned GunSkeletonKey(unsigned* optic = nullptr, int* kept = nullptr, int* opticBones = nullptr)
{
    if (optic)
        *optic = 0;
    const size_t n = g_gunHashes.size();
    if (!n || g_gunParents.size() != n)
        return 0;
    static const char* const kSockets[] = {"wb-Scope",   "wb-Muzzle",   "wb-Magazine", "wb-Stock",     "wb-Barrel",  "wb-Underbarrel",
                                           "wb-Rail",    "wb-Laser",    "wb-Flashlight", "wb-Grip",    "wb-Bipod",   "wb-Handguard",
                                           "wb-Sight",   "wb-RearSight", "wb-FrontSight", "wb-Silencer", "wb-Suppressor"};
    static uint32_t socketHash[sizeof(kSockets) / sizeof(kSockets[0])] = {};
    static const uint32_t scopeHash = BoneNameCrc("wb-Scope");
    if (!socketHash[0])
        for (size_t i = 0; i < sizeof(kSockets) / sizeof(kSockets[0]); ++i)
            socketHash[i] = BoneNameCrc(kSockets[i]);
    auto isSocket = [&](uint32_t h) { return std::find(std::begin(socketHash), std::end(socketHash), h) != std::end(socketHash); };
    // Per bone: under a socket (any), and under wb-Scope; by walking up its parents (no order assumed).
    std::vector<int8_t> under(n, -1), underScope(n, -1);
    for (size_t b = 0; b < n; ++b)
    {
        bool sock = false, scope = false;
        int guard = 0;
        for (size_t p = g_gunParents[b]; p < n && guard < 64; p = g_gunParents[p], ++guard)
        {
            if (isSocket(g_gunHashes[p]))
                sock = true;
            if (g_gunHashes[p] == scopeHash)
                scope = true;
            if (p == g_gunParents[p])
                break;
        }
        under[b] = sock;
        underScope[b] = scope;
    }
    auto fnv = [](unsigned h, uint32_t v) {
        for (int b = 0; b < 4; ++b)
        {
            h ^= (v >> (8 * b)) & 0xFF;
            h *= 16777619u;
        }
        return h;
    };
    unsigned h = 2166136261u, o = 2166136261u;
    int k = 0, ob = 0;
    for (size_t b = 0; b < n; ++b)
    {
        if (!under[b])
        {
            h = fnv(h, g_gunHashes[b]);
            ++k;
        }
        if (underScope[b])
        {
            o = fnv(o, g_gunHashes[b]);
            ++ob;
        }
    }
    if (optic)
        *optic = ob ? (o ? o : 1u) : 0u;
    if (kept)
        *kept = k;
    if (opticBones)
        *opticBones = ob;
    h = fnv(h, static_cast<uint32_t>(k));
    return h ? h : 1u;
}

int SlotResolve(const IkShared& s, const float p[3])
{
    if (!s.slotValid)
        return -1;
    int best = -1, bestScore = 0;
    for (int i = 0; i < settings::kSlotCount; ++i)
    {
        const int score = settings::kSlotPriority[i] * (SlotActive(i) ? 1 : 0);
        if (score > bestScore && SlotInside(s, i, p))
        {
            best = i;
            bestScore = score;
        }
    }
    return best;
}
// The pouch's centre (character frame): its slot box, else from the chest as the old pouch zone was.
void PouchCentre(const IkShared& s, float out[3])
{
    const float* off = settings::kSlotOffCm[settings::kSlotPouch];
    for (int k = 0; k < 3; ++k)
        out[k] = s.slotValid ? s.slotCenter[settings::kSlotPouch][k]
                             : s.chestPos[k] + s.bodyFwd[k] * (off[1] * 0.01f) + s.bodyUp[k] * (off[2] * 0.01f);
}

// Each frame (IkFrame): a grip pressed in a slot takes it (not the hand on the barrel, nor the pouch -- MANUAL RELOAD
// takes that one); its SteamVR action is held on the virtual pad (hooks.cpp) while that grip stays held. Then the view.
void BodySlotsFrame(IkShared& s, const double player[3], const float frameRot[4])
{
    static bool was[2] = {};
    unsigned short mask = 0;
    for (int side = 0; side < 2; ++side)
    {
        const bool grip = vrinput::GripDown(side);
        if (grip && !was[side])
        {
            const bool onBarrel = s.twoHanded && side == 1 - s.weaponSide;
            int i = !onBarrel && s.target[side].valid ? SlotResolve(s, s.target[side].grab) : -1;
            if (i == settings::kSlotPouch)
                i = -1;
            s.slotHeld[side] = i;
            if (i >= 0)
            {
                static int logs = 0;
                if (logs++ < 200)
                    BPVR_LOG("body slots: %s hand took %s (%s)", side ? "right" : "left", settings::kSlotNames[i],
                             settings::kSlotActionNames[std::clamp(settings::kSlotAction[i], 0, settings::kSlotActionCount - 1)]);
            }
        }
        else if (!grip)
            s.slotHeld[side] = -1;
        was[side] = grip;
        if (s.slotHeld[side] >= 0)
            mask |= settings::kSlotActionMask[std::clamp(settings::kSlotAction[s.slotHeld[side]], 0, settings::kSlotActionCount - 1)];
    }
    g_slotPadMask.store(mask, std::memory_order_relaxed);
    if (!settings::kShowBodySlots || !s.slotValid)
        return;
    // THE VIEW (slotview.cpp): each box into the world (player + character rotation), then tracking space.
    static_assert(slotview::kBoxes == settings::kSlotCount + 2, "one view box per slot, then the weapon's two");
    int hover[2] = {-1, -1};
    for (int side = 0; side < 2; ++side)
        if (s.target[side].valid)
            hover[side] = SlotResolve(s, s.target[side].grab);
    slotview::Box boxes[slotview::kBoxes];
    float wq[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    for (int i = 0; i < settings::kSlotCount; ++i)
    {
        slotview::Box& b = boxes[i];
        float r[3];
        QuatRotate(frameRot, s.slotCenter[i], r);
        const double world[3] = {r[0], r[1], r[2]}; // (relative to the player: WorldToTrackingRel)
        QuatMul(frameRot, s.slotQ[i], wq);
        NormalizeQuat(wq);
        b.valid = stereo::WorldToTrackingRel(world, wq, b.pos, b.rot);
        for (int k = 0; k < 3; ++k)
            b.size[k] = settings::kSlotSizeCm[i][k] * 0.01f;
        const bool ready = settings::kSlotPriority[i] > 0 && SlotActive(i);
        b.state = s.slotHeld[0] == i || s.slotHeld[1] == i ? slotview::kHeld
                  : hover[0] == i || hover[1] == i         ? slotview::kHover
                  : i == settings::kSlotEdit                ? slotview::kEdited
                  : ready                                   ? slotview::kReady
                                                            : slotview::kOff;
    }
    // WEAPON PROFILES: the magazine box and the secondary grip box, while fresh (the gun in the hands).
    const unsigned long long nowTick = GetTickCount64();
    for (int g = 0; g < 2; ++g)
    {
        slotview::Box& b = boxes[settings::kSlotCount + g];
        if (!s.gunBoxTick[g] || nowTick - s.gunBoxTick[g] > 250)
            continue;
        float r[3], q[4];
        QuatRotate(frameRot, s.gunBoxCenter[g], r);
        QuatMul(frameRot, s.gunBoxQ[g], q);
        NormalizeQuat(q);
        const double world[3] = {r[0], r[1], r[2]}; // (relative to the player: WorldToTrackingRel)
        b.valid = stereo::WorldToTrackingRel(world, q, b.pos, b.rot);
        const float* size = g == 0 ? settings::kMagBoxSizeCm : settings::kGripBoxSizeCm;
        for (int k = 0; k < 3; ++k)
            b.size[k] = size[k] * 0.01f;
        const int off = 1 - s.weaponSide;
        const bool inside = s.target[off].valid && InGunBox(s.gunBoxCenter[g], s.gunBoxQ[g], size, s.target[off].grab);
        b.state = g == 1 && s.twoHanded ? slotview::kHeld : inside ? slotview::kHover : slotview::kReady;
    }
    slotview::Publish(boxes);
}

bool ManualReloadFrame(IkShared& s, uintptr_t gunEnt, int off, bool grip, bool pressed)
{
    enum
    {
        kIdle,
        kPulling,
        kEmpty,
        kHolding
    };
    static const char* const kStateName[] = {"ready", "pulling the magazine", "empty: take one from the pouches", "seat the magazine"};
    struct State
    {
        int st = kIdle;
        uintptr_t gun = 0;
        int magBone = -1, moveBone = -1;
        uint32_t moveHash = 0;
        Xf restMag, restMove, magInMove, grabOff;
        bool haveRest = false, haveGrab = false;
        float saved[8] = {}, wrote[8] = {};
        bool haveSaved = false, written = false;
        uintptr_t piece = 0;
        bool hiding = false;
        long long checks = 0, held = 0;
        // DROPPED MAGAZINE: the game's own, found after the pull; in the off hand while the grip stays down.
        bool magInHand = false;
        // SKIP TO THE DROP: until the game hides the piece itself (bit 0x02: its reload dropped the magazine) ours is
        // bit 0x04, so the game's 0x02 stays readable.
        uint32_t hideBits = 0;
        bool gameDropSeen = true;
        bool noDropSeen = false; // the 3 s watch ended without the game's hide (no reload: THE GAME DIDN'T RELOAD)
        unsigned long long pullAt = 0;
        long long ffAt = 0;
        unsigned long long searchId = 0;
        uintptr_t dropComp = 0, dropEnt = 0, dropRes = 0;
        uintptr_t newEnt = 0, newComp = 0; // the dropped magazine shown as the new one from the pouches
        uintptr_t standEnt = 0, standComp = 0; // MAGAZINE DROP HOLD: an earlier dropped magazine shown in the hand until the drop
        Xf dropOff;
        bool dropWritten = false;
        double dropWrote[3] = {};
        long long dropChecks = 0, dropHeld = 0, dropFrames = 0;
        // MAGAZINE FLIGHT: the gun's piece after the let-go, in the world, until the game's drop replaces it.
        bool flying = false;
        unsigned long long flyAt = 0;
        double flyT = 0.0, flyPos[3] = {};
        float flyRot[4] = {0, 0, 0, 1}, flyVel[3] = {}, flyStep[4] = {0, 0, 0, 1};
        int frozenFrames = 0;
        // POUCH MAGAZINE: the gun's piece resting on the pouch (its moved bone, character frame) once the old one is gone.
        bool onPouch = false;
        Xf pouchMove;
        // SEATED HOLD: after the seat the moved bone stays at its rest (seated) place this long, over the game's reload
        // animation still running (user: the magazine "slides into the magwell").
        unsigned long long seatHoldUntil = 0;
        // FROM MOHW (2026-12-03): the pull down the magwell line (metres out, moved out far enough to click back in), the
        // reload asked only at the drop (the pulled magazine can be reseated), the magazine having left the well since the
        // grab (before it can seat), the last gun grab's magazine-in-hand turn (the pouch snap's), and the 160 ms glide
        // from a pose (in the gun's frame) at a snap or when it comes free.
        float pathS = 0.0f;
        bool movedOut = false;
        bool reloadAsked = false;
        bool leftWell = false;
        bool haveGunGrab = false;
        float gunGrabQ[4] = {0, 0, 0, 1};
        bool blending = false;
        unsigned long long blendAt = 0;
        Xf blendFromGun;
    };
    static State r;
    // MAGAZINE DROP HOLD: published on every way out of here.
    struct MdPublish
    {
        const State& r;
        int off;
        ~MdPublish()
        {
            g_mdWantHold.store(r.st == kEmpty && r.magInHand);
            g_mdOff.store(off);
        }
    } mdPublish{r, off};
    // GUN MAGAZINE IN THE HAND: the gun's last-stage write follows the hand only in the frames moveToHand ran.
    bool magFollow = false;
    struct GunMagPublish
    {
        const bool& follow;
        ~GunMagPublish()
        {
            if (!follow)
            {
                std::lock_guard<std::mutex> lock(g_gunMag.m);
                g_gunMag.want = false;
            }
        }
    } gunMagPublish{magFollow};
    // Did the last write (at the gun's or the player's stages) survive to this callback? Once it has for this gun, the
    // gun's piece rides the hand (shown) instead of a found dropped magazine standing in (gunHook); until then the old
    // way (hidden), so a write that doesn't hold never shows the magazine left in the gun while the hand has it.
    static uintptr_t followGun = 0;
    static bool followWorks = false;
    if (followGun != gunEnt)
    {
        followGun = gunEnt;
        followWorks = false;
    }
    {
        int b = -1, lastPoint = -1;
        bool have = false, via = false;
        float last[8], cur[8];
        uintptr_t gunOwner = 0;
        {
            std::lock_guard<std::mutex> lock(g_gunMag.m);
            have = g_gunMag.haveLast;
            b = g_gunMag.bone;
            gunOwner = g_gunMag.owner;
            lastPoint = g_gunMag.lastPoint;
            via = g_gunMag.lastViaPlayer;
            memcpy(last, g_gunMag.lastLocal, sizeof(last));
            g_gunMag.haveLast = false;
        }
        uintptr_t pose = 0, bones = 0;
        if (have && b > 0 && gunOwner && Read(gunOwner + 0x1F8, &pose) && pose && Read(pose + kPoseBones, &bones) && bones &&
            ReadBytes(bones + 0x20 * static_cast<uintptr_t>(b), cur, sizeof(cur)))
        {
            float diff = 0.0f;
            for (int k = 0; k < 8; ++k)
                diff += std::fabs(cur[k] - last[k]);
            const bool kept = diff < 1e-4f;
            {
                std::lock_guard<std::mutex> lock(g_gunMag.m);
                ++(kept ? g_gunMag.survived : g_gunMag.lost);
            }
            if (kept && !followWorks)
            {
                followWorks = true;
                BPVR_LOG("gun magazine in the hand: our write of the gun's bone %d (the %s %s) survived to the frame callback: the gun's magazine rides the hand", b,
                         via ? "player's" : "gun's", lastPoint >= 0 ? kEditPointNames[lastPoint] : "?");
            }
        }
    }
    const bool gunHook = followWorks;
    g_gunMagFollows.store(followWorks);
    // DROPPED MAGAZINE: the game's dropped magazines found so far (entity, mesh), for the new magazine from the pouches
    // (the gun's own magazine bone can't be moved to the hand); and the mesh's offset from the gun's magazine bone.
    static std::vector<std::pair<uintptr_t, uintptr_t>> pool;
    static Xf learnedOff;
    static bool haveLearnedOff = false;
    const bool on = settings::kManualReload && settings::FirstPersonFeatures();
    const unsigned long long now = GetTickCount64();
    auto setNote = [&](const char* extra) {
        snprintf(settings::gReloadNote, sizeof(settings::gReloadNote), "%s%s", kStateName[r.st], extra ? extra : "");
    };
    auto restoreBone = [&]() {
        if (r.written && r.haveSaved && r.moveBone > 0 && g_gunCachedGun == r.gun)
            GunWriteBone(r.moveBone, nullptr, r.saved, nullptr);
        r.written = false;
        r.haveSaved = false;
    };
    auto applyHide = [&](bool hide) {
        if (!r.piece)
            return;
        uint32_t f = 0;
        if (!Read(r.piece + 0x58, &f))
            return;
        if (hide)
        {
            const uint32_t want = r.gameDropSeen ? 0x06u : 0x04u;
            if ((f & want) != want)
                Write(r.piece + 0x58, f | want);
            r.hideBits |= want;
        }
        else if (r.hiding)
        {
            if (f & r.hideBits)
                Write(r.piece + 0x58, f & ~r.hideBits);
            r.hideBits = 0;
        }
        r.hiding = hide;
    };
    if (!on || gunEnt != r.gun)
    {
        if (r.st != kIdle)
        {
            if (g_gunCachedGun == r.gun)
            {
                restoreBone();
                applyHide(false);
            }
            BPVR_LOG("manual reload: reset (%s)", !on ? "turned off" : "another gun");
        }
        r = State{};
        r.gun = gunEnt;
        {
            std::lock_guard<std::mutex> lock(g_gunMag.m); // (MAGAZINE FLIGHT)
            g_gunMag.flying = false;
        }
        g_reloadBlockFire.store(false);
        g_reloadFastUntil.store(0);
        if (!on)
        {
            setNote(" (off)");
            return false;
        }
    }
    if (!gunEnt)
        return false;
    MagLearnFrame(gunEnt, r.st != kIdle);
    // Did our last write of the magazine bone survive to this callback (= nothing rewrote it in between)?
    if (r.written && r.moveBone > 0)
    {
        uintptr_t pose = 0, bones = 0;
        float cur[8];
        if (Read(g_gunCachedOwner + 0x1F8, &pose) && pose && Read(pose + kPoseBones, &bones) && bones &&
            ReadBytes(bones + 0x20 * static_cast<uintptr_t>(r.moveBone), cur, sizeof(cur)))
        {
            ++r.checks;
            if (!memcmp(cur, r.wrote, sizeof(cur)))
                ++r.held;
        }
    }
    Xf mag;
    int magIdx = -1;
    if (!GunBoneInGunFrame(gunEnt, kHashMagazine, &mag, &magIdx))
    {
        static uintptr_t warned = 0;
        if (warned != gunEnt)
        {
            warned = gunEnt;
            BPVR_LOG("manual reload: this gun (%p) has no wb-Magazine bone: the game's own reload only", reinterpret_cast<void*>(gunEnt));
        }
        setNote(" (no magazine bone on this gun)");
        return false;
    }
    const std::vector<uint16_t>& parents = g_gunParents;
    const int gn = static_cast<int>(parents.size());
    if (r.moveBone < 0)
    {
        // The bone to move: wb-Magazine's top ancestor under the gun's body (a bone two below the root).
        auto depth = [&](int b) {
            int d = 0;
            for (int c = b; c >= 0 && c < gn && parents[c] != 0xFFFF && d < 64; c = parents[c])
                ++d;
            return d;
        };
        int c = magIdx;
        while (c >= 0 && c < gn && parents[c] != 0xFFFF && depth(parents[c]) >= 2)
            c = parents[c];
        r.magBone = magIdx;
        r.moveBone = c;
        r.moveHash = c >= 0 && c < static_cast<int>(g_gunHashes.size()) ? g_gunHashes[c] : 0;
        r.piece = MagPiece(gunEnt);
        LoadMagIds();
        BPVR_LOG("manual reload: gun %p: wb-Magazine bone %d, moving bone %d (hash %08X); magazine mesh piece %p%s", reinterpret_cast<void*>(gunEnt),
                 magIdx, c, r.moveHash, reinterpret_cast<void*>(r.piece), r.piece ? "" : " (not known yet: a game reload teaches it)");
    }
    if (!r.piece)
        r.piece = MagPiece(gunEnt);
    // DROPPED MAGAZINE: the baseline (the components already sharing the magazine's mesh) once per magazine mesh.
    if (r.piece && settings::kDroppedMag != 0)
    {
        uintptr_t res = 0;
        if (Read(r.piece + 0x38, &res) && res)
        {
            r.dropRes = res;
            bool need;
            {
                std::lock_guard<std::mutex> lock(g_dropMutex);
                need = g_dropBaselineRes != res;
            }
            if (need && !g_dropBaselineRunning.exchange(true))
                std::thread(DropBaselineThread, res).detach();
        }
    }
    // The search's result, for this reload's search.
    if (r.searchId && !r.dropEnt)
    {
        DropFind f;
        {
            std::lock_guard<std::mutex> lock(g_dropMutex);
            if (g_dropFoundId == r.searchId)
                f = g_dropFound;
        }
        if (f.entity)
        {
            r.dropComp = f.comp;
            r.dropEnt = f.entity;
            ReloadTraceDropped(f.entity); // RELOAD TRACE: its first calls
            r.dropOff = Xf{};
            r.dropWritten = false;
            r.dropChecks = r.dropHeld = r.dropFrames = 0;
            if (haveLearnedOff)
                r.dropOff = learnedOff;
            if (settings::kDroppedMag == 1)
                pool.push_back({f.entity, f.comp});
            if (settings::kDroppedMag == 2)
            {
                uint32_t fl = 0;
                if (Read(f.comp + 0x58, &fl))
                    Write(f.comp + 0x58, fl | 2u);
                BPVR_LOG("dropped magazine: hidden (component %p, flags %08X -> %08X)", reinterpret_cast<void*>(f.comp), fl, fl | 2u);
            }
            else if (settings::kDroppedMag == 1 && r.haveRest && s.gunRootValid)
            {
                // Its offset from the gun's magazine bone, if it was found while still at the well (else the bone's own
                // frame).
                const uintptr_t t = EntityTransform(f.entity);
                float m[12], q0[4];
                double pos[3], player[3];
                if (t && ReadBytes(t + 0x40, m, sizeof(m)) && ReadBytes(t + 0x20, pos, sizeof(pos)) && MatrixQuat(m, g_frameColumns, q0) &&
                    ReadBytes(s.entity + 0x20, player, sizeof(player)))
                {
                    Xf w;
                    memcpy(w.q, s.frameRot, sizeof(w.q));
                    const Xf magW = XfMul(w, XfMul(XfOf(s.gunRoot, s.gunRoot + 3), r.restMag));
                    Xf e0;
                    for (int k = 0; k < 3; ++k)
                        e0.p[k] = static_cast<float>(pos[k] - player[k]);
                    memcpy(e0.q, q0, sizeof(q0));
                    const float d = Dist3(e0.p, magW.p);
                    const bool use = d < 0.15f;
                    if (use)
                    {
                        r.dropOff = XfMul(XfInv(magW), e0);
                        learnedOff = r.dropOff;
                        haveLearnedOff = true;
                    }
                    BPVR_LOG("dropped magazine: %.1f cm from the gun's magazine bone when found (%llu ms): %s", d * 100.0f, f.ms,
                             use ? "kept that offset in the hand" : "too far (already falling?): the bone's own frame in the hand");
                }
            }
        }
    }
    // At rest (nothing of ours on the bone): where the magazine sits in the gun's frame.
    if (r.st == kIdle && !r.written && now >= r.seatHoldUntil)
    {
        Xf mv;
        if (GunBoneInGunFrame(gunEnt, r.moveHash, &mv, nullptr))
        {
            r.restMag = mag;
            r.restMove = mv;
            r.magInMove = XfMul(XfInv(mv), mag);
            r.haveRest = true;
        }
        // MAGAZINE FROZEN IN THE HAND (2026-12-03, user: "Animation is played on it while in hand"): the locals of the
        // moved bone's whole subtree (wb-Magazine and below) at rest, written over the reload animation's while the
        // magazine is off the gun.
        uintptr_t pose = 0, bones = 0;
        const int gn2 = static_cast<int>(g_gunParents.size());
        if (r.moveBone > 0 && r.moveBone < gn2 && Read(g_gunCachedOwner + 0x1F8, &pose) && pose && Read(pose + kPoseBones, &bones) && bones)
        {
            std::vector<int> sub;
            std::vector<float> loc;
            for (int d = r.moveBone + 1; d < gn2; ++d)
            {
                bool under = false;
                for (int c = g_gunParents[d]; c >= 0 && c < gn2; c = g_gunParents[c] == 0xFFFF ? -1 : g_gunParents[c])
                    if (c == r.moveBone)
                    {
                        under = true;
                        break;
                    }
                float l[8];
                if (under && ReadBytes(bones + 0x20 * static_cast<uintptr_t>(d), l, sizeof(l)))
                {
                    sub.push_back(d);
                    loc.insert(loc.end(), l, l + 8);
                }
            }
            std::lock_guard<std::mutex> lock(g_gunMag.m);
            g_gunMag.restBones = std::move(sub);
            g_gunMag.restLocals = std::move(loc);
        }
    }
    // SEATED HOLD: the magazine kept seated (its rest place in the gun) while the game's reload animation finishes.
    if (gunHook && r.st == kIdle && now < r.seatHoldUntil && r.haveRest)
    {
        std::lock_guard<std::mutex> lock(g_gunMag.m);
        g_gunMag.bone = r.moveBone;
        memcpy(g_gunMag.target, r.restMove.p, sizeof(r.restMove.p));
        memcpy(g_gunMag.target + 3, r.restMove.q, sizeof(r.restMove.q));
        g_gunMag.want = true;
        magFollow = true;
    }
    const bool usable = r.haveRest && s.gunRootValid && s.gunDriveBone >= 0 && s.target[off].valid;
    g_reloadBlockFire.store(r.st != kIdle);
    g_reloadSeatPending.store(gunHook && (r.st == kEmpty || r.st == kHolding));
    // SKIP TO THE DROP: the game's own hide of the piece (bit 0x02, ours is 0x04 until then) = its reload dropped the
    // magazine: the extra animation steps stop there.
    if (r.st == kEmpty && !r.gameDropSeen)
    {
        uint32_t f = 0;
        const bool seen = r.piece && Read(r.piece + 0x58, &f) && (f & 2u) && !(r.hideBits & 2u);
        if (seen || now - r.pullAt > 3000)
        {
            r.gameDropSeen = true;
            r.noDropSeen = !seen;
            g_reloadFastUntil.store(0);
            g_gameDropAt.store(now); // DROPPED MAGAZINE: the search's whole-memory pass goes after this
            BPVR_LOG("manual reload: %s %llu ms after the reload press",
                     seen ? "the game's reload dropped its magazine (hid the piece)" : "no magazine drop seen by the game's hide", now - r.pullAt);
        }
    }
    // Hidden from the pull until seated (the gun's magazine bone can't be moved to the hand: live 17:24 our write held
    // in 0 frames, so showing it while holding a new one put it back in the gun). The game may show it again; ours
    // each frame.
    // GUN MAGAZINE IN THE HAND (gunHook): shown while the hand has it (pulled, or from the pouches) -- also against the
    // game's own hide (bit 0x02, its drop) for the new one; hidden only while the hand is empty.
    const bool shownInHand = gunHook && ((r.st == kEmpty && (r.magInHand || r.flying || r.onPouch)) || r.st == kHolding);
    if (r.hiding || r.st == kEmpty || r.st == kHolding)
        applyHide((r.st == kEmpty || r.st == kHolding) && !shownInHand);
    if (shownInHand && (r.st == kHolding || r.onPouch) && r.piece)
    {
        uint32_t f = 0;
        if (Read(r.piece + 0x58, &f) && (f & 0x06u))
            Write(r.piece + 0x58, f & ~0x06u);
    }
    if (!usable)
    {
        setNote(r.st == kIdle ? " (gun not in hand)" : "");
        return r.st != kIdle;
    }
    const Xf root = XfOf(s.gunRoot, s.gunRoot + 3);
    const Xf hand = XfOf(s.target[off].pos, s.target[off].rot);
    const float* grabP = s.target[off].grab; // GRAB POINT: the grabs test from it (the hand itself stays the wrist target)
    const Xf magHome = XfMul(root, r.restMag); // the magazine's place, character frame
    auto moveToHand = [&](float* pulledOut) {
        const Xf moveModel = XfMul(hand, r.grabOff);
        const Xf inGun = XfMul(XfInv(root), moveModel);
        if (!r.haveSaved)
        {
            uintptr_t pose = 0, bones = 0;
            if (Read(g_gunCachedOwner + 0x1F8, &pose) && pose && Read(pose + kPoseBones, &bones) && bones &&
                ReadBytes(bones + 0x20 * static_cast<uintptr_t>(r.moveBone), r.saved, sizeof(r.saved)))
                r.haveSaved = true;
        }
        r.written = GunWriteBone(r.moveBone, &inGun, nullptr, r.wrote) || r.written;
        {
            std::lock_guard<std::mutex> lock(g_gunMag.m); // GUN MAGAZINE IN THE HAND: again at the gun's own stages
            g_gunMag.bone = r.moveBone;
            memcpy(g_gunMag.target, inGun.p, sizeof(inGun.p));
            memcpy(g_gunMag.target + 3, inGun.q, sizeof(inGun.q));
            g_gunMag.want = true;
        }
        magFollow = true;
        const Xf magModel = XfMul(moveModel, r.magInMove);
        *pulledOut = Dist3(magModel.p, magHome.p);
    };
    // FROM MOHW (2026-12-03). The magazine's own frame ("mag-local", MOHW's): the gun's axes at the magazine's seat point
    // (wb-Magazine at rest); the moved bone in it. The magwell line: from the seat toward the aim point (the way in).
    const Xf magLocalInGun = XfOf(r.restMag.p, Xf{}.q);
    const Xf moveInMag = XfMul(XfInv(magLocalInGun), r.restMove);
    const Xf seatML = XfMul(root, magLocalInGun); // seated, character frame
    float wellAxis[3], aimPt[3];
    {
        float a[3] = {settings::kMagAimCm[0] * 0.01f, settings::kMagAimCm[1] * 0.01f, settings::kMagAimCm[2] * 0.01f}; // gun x right, y forward, z up
        float len = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        if (len < 1e-3f)
        {
            a[0] = a[1] = 0.0f;
            a[2] = len = 1.0f;
        }
        for (int k = 0; k < 3; ++k)
            a[k] /= len;
        QuatRotate(root.q, a, wellAxis);
        for (int k = 0; k < 3; ++k)
            aimPt[k] = seatML.p[k] + wellAxis[k] * len;
    }
    // The moved bone, character frame, published (the gun's stages and the player's) -- after the glide, if one runs.
    auto publishMove = [&](Xf moveModel) {
        if (r.blending)
        {
            const float t = static_cast<float>(now - r.blendAt) / 160.0f;
            if (t >= 1.0f)
                r.blending = false;
            else
            {
                const float u = t * t * (3.0f - 2.0f * t);
                const Xf from = XfMul(root, r.blendFromGun);
                float bq[4] = {moveModel.q[0], moveModel.q[1], moveModel.q[2], moveModel.q[3]};
                if (from.q[0] * bq[0] + from.q[1] * bq[1] + from.q[2] * bq[2] + from.q[3] * bq[3] < 0.0f)
                    for (float& x : bq)
                        x = -x;
                for (int k = 0; k < 4; ++k)
                    moveModel.q[k] = from.q[k] + (bq[k] - from.q[k]) * u;
                NormalizeQuat(moveModel.q);
                for (int k = 0; k < 3; ++k)
                    moveModel.p[k] = from.p[k] + (moveModel.p[k] - from.p[k]) * u;
            }
        }
        const Xf inGun = XfMul(XfInv(root), moveModel);
        if (!r.haveSaved)
        {
            uintptr_t pose = 0, bones = 0;
            if (Read(g_gunCachedOwner + 0x1F8, &pose) && pose && Read(pose + kPoseBones, &bones) && bones &&
                ReadBytes(bones + 0x20 * static_cast<uintptr_t>(r.moveBone), r.saved, sizeof(r.saved)))
                r.haveSaved = true;
        }
        r.written = GunWriteBone(r.moveBone, &inGun, nullptr, r.wrote) || r.written;
        {
            std::lock_guard<std::mutex> lock(g_gunMag.m);
            g_gunMag.bone = r.moveBone;
            memcpy(g_gunMag.target, inGun.p, sizeof(inGun.p));
            memcpy(g_gunMag.target + 3, inGun.q, sizeof(inGun.q));
            g_gunMag.want = true;
        }
        magFollow = true;
    };
    auto startBlend = [&](const Xf& fromModel) {
        r.blendFromGun = XfMul(XfInv(root), fromModel);
        r.blendAt = now;
        r.blending = true;
    };
    // GOING IN (MOHW's DriveMagazine "Held"): the magazine in the hand (mag-local, character frame) within the range
    // turns toward the aim point (alpha 0 at the range's edge, 1 at the lock range); inside the lock range (eased in over
    // 3 cm) it is held on the line, never past the seat. d: its seat point from the seat; along: on the line (0 at the
    // seat, negative below it).
    auto slideIn = [&](const Xf& held, float* dOut, float* alongOut) {
        float fromSeat[3];
        for (int k = 0; k < 3; ++k)
            fromSeat[k] = held.p[k] - seatML.p[k];
        const float d = std::sqrt(fromSeat[0] * fromSeat[0] + fromSeat[1] * fromSeat[1] + fromSeat[2] * fromSeat[2]);
        const float along = fromSeat[0] * wellAxis[0] + fromSeat[1] * wellAxis[1] + fromSeat[2] * wellAxis[2];
        *dOut = d;
        *alongOut = along;
        const float range = settings::kMagRangeCm * 0.01f, lockR = settings::kMagLockRangeCm * 0.01f;
        const float span = range - lockR;
        float alpha = span > 1e-4f ? (range - d) / span : (d <= range ? 1.0f : 0.0f);
        alpha = std::clamp(alpha, 0.0f, 1.0f);
        if (alpha <= 0.0f)
            return held;
        const float alongC = std::min(along, 0.0f);
        float lockT = std::clamp((d - (lockR + 0.03f)) / (lockR - (lockR + 0.03f)), 0.0f, 1.0f);
        lockT = lockT * lockT * (3.0f - 2.0f * lockT);
        Xf out = held;
        float toAim[3];
        for (int k = 0; k < 3; ++k)
        {
            out.p[k] = held.p[k] + (seatML.p[k] + wellAxis[k] * alongC - held.p[k]) * lockT;
            toAim[k] = aimPt[k] - out.p[k];
        }
        float turn[4], pointed[4];
        QFromTo(wellAxis, toAim, turn);
        QuatMul(turn, seatML.q, pointed);
        NormalizeQuat(pointed);
        float bq[4] = {pointed[0], pointed[1], pointed[2], pointed[3]};
        if (held.q[0] * bq[0] + held.q[1] * bq[1] + held.q[2] * bq[2] + held.q[3] * bq[3] < 0.0f)
            for (float& x : bq)
                x = -x;
        for (int k = 0; k < 4; ++k)
            out.q[k] = held.q[k] + (bq[k] - held.q[k]) * alpha;
        NormalizeQuat(out.q);
        return out;
    };
    // The magazine in the hand going in: displayed by slideIn; true once it seats (left the well since the grab, inside
    // the lock range, no more than the seat range below the seat).
    auto heldGoingIn = [&](float* dOut) {
        const Xf held = XfMul(XfMul(hand, r.grabOff), XfInv(moveInMag));
        float d = 0.0f, along = 0.0f;
        const Xf shown = slideIn(held, &d, &along);
        publishMove(XfMul(shown, moveInMag));
        *dOut = d;
        const float lockR = settings::kMagLockRangeCm * 0.01f;
        if (d > lockR)
            r.leftWell = true;
        return r.leftWell && d <= lockR && along >= -settings::kMagSeatRangeCm * 0.01f;
    };
    // The game's reload, asked for (a tap of X on the VR pad) -- at the drop of the pulled magazine, not the pull.
    auto askReload = [&](const char* why) {
        r.reloadAsked = true;
        r.pullAt = now;
        r.gameDropSeen = !r.piece; // without the piece there's no hide to watch
        r.noDropSeen = false;
        g_reloadPressUntil.store(now + 150);
        ReloadTraceOpen(); // RELOAD TRACE: the reload's calls from here
        g_mdCancelDrop.store(false);
        BPVR_LOG("manual reload: the game's reload asked for (X): %s", why);
    };
    // DROPPED MAGAZINE: a dropped magazine entity's transform block written so it sits in the off hand like the gun's
    // magazine would (hand * grab offset * the magazine bone in the moved bone * the mesh's offset from that bone).
    auto placeInHand = [&](uintptr_t ent) {
        const uintptr_t t = EntityTransform(ent);
        double player[3], cur[3];
        if (!t || !ReadBytes(s.entity + 0x20, player, sizeof(player)))
            return;
        if (r.dropWritten && ReadBytes(t + 0x20, cur, sizeof(cur)))
        {
            ++r.dropChecks;
            if (!memcmp(cur, r.dropWrote, sizeof(cur)))
                ++r.dropHeld;
        }
        Xf w;
        memcpy(w.q, s.frameRot, sizeof(w.q));
        const Xf target = XfMul(w, XfMul(XfMul(XfMul(hand, r.grabOff), r.magInMove), r.dropOff));
        for (int k = 0; k < 3; ++k)
            r.dropWrote[k] = player[k] + target.p[k];
        r.dropWritten = WriteBlock(t, target.q, r.dropWrote);
        ++r.dropFrames;
    };
    // DROPPED MAGAZINE: look for the one the game's reload is about to spawn (first near the gun's own pieces). At the
    // pull, and again at the let-go with the MAGAZINE DROP HOLD (the search gives up ~2.5 s after it starts).
    auto startDropSearch = [&]() {
        r.dropComp = r.dropEnt = 0;
        r.searchId = 0;
        if (settings::kDroppedMag == 0 || !r.dropRes)
            return;
        std::vector<Region> hint;
        auto addRegion = [&](uintptr_t a) {
            Region rg;
            if (RegionOf(a, &rg) && rg.second <= 0x10000000 && std::find(hint.begin(), hint.end(), rg) == hint.end())
                hint.push_back(rg);
        };
        uintptr_t comps[32];
        uint32_t flags[32];
        const int n = GunMeshPieces(gunEnt, comps, flags, 32);
        for (int i = 0; i < n; ++i)
            addRegion(comps[i]);
        addRegion(gunEnt);
        addRegion(s.entity);
        std::array<double, 3> player{};
        ReadBytes(s.entity + 0x20, player.data(), sizeof(double) * 3);
        r.searchId = ++g_dropSearchId;
        std::thread(DropSearchThread, r.searchId, gunEnt, hint, player).detach();
    };
    char extra[64] = "";
    bool consumed = false;
    // WEAPON PROFILES: the magazine box on the magazine's seated place, in the gun's frame (its grab, and the slots view).
    GunBoxCentre(magHome.p, root.q, settings::kMagBoxOffCm, s.gunBoxCenter[0]);
    memcpy(s.gunBoxQ[0], root.q, sizeof(s.gunBoxQ[0]));
    s.gunBoxTick[0] = GetTickCount64();
    switch (r.st)
    {
    case kIdle:
    {
        const float d = Dist3(grabP, magHome.p);
        if (pressed && InGunBox(s.gunBoxCenter[0], s.gunBoxQ[0], settings::kMagBoxSizeCm, grabP)) // (WEAPON PROFILES: the magazine box)
        {
            r.grabOff = XfMul(XfInv(hand), XfMul(root, r.restMove));
            r.haveGrab = true;
            r.st = kPulling;
            r.checks = r.held = 0;
            r.pathS = 0.0f;
            r.movedOut = false;
            r.blending = false;
            consumed = true;
            // How the hand holds a magazine (the pouch snap's turn): mag-local -> the hand, as gripped on the gun.
            const Xf gripped = XfMul(XfInv(hand), seatML);
            memcpy(r.gunGrabQ, gripped.q, sizeof(r.gunGrabQ));
            r.haveGunGrab = true;
            BPVR_LOG("manual reload: magazine grabbed (hand %.1f cm from it)", d * 100.0f);
        }
        else if (pressed && d <= 0.30f)
            BPVR_LOG("manual reload: grip %.1f cm from the magazine, outside its box", d * 100.0f);
        break;
    }
    case kPulling:
    {
        consumed = true;
        // COMING OUT (MOHW's path): the magazine slides straight down the magwell line, starting once the hand is the
        // pull force past it and following that far behind; free in the hand past the travel; pushed back near the seat
        // after moving out, it clicks in again.
        const float travel = std::max(settings::kMagPullCm * 0.01f, 0.01f), band = settings::kMagPullForceCm * 0.01f;
        const Xf heldML = XfMul(XfMul(hand, r.grabOff), XfInv(moveInMag));
        float rel[3];
        for (int k = 0; k < 3; ++k)
            rel[k] = heldML.p[k] - seatML.p[k];
        const float target = -(rel[0] * wellAxis[0] + rel[1] * wellAxis[1] + rel[2] * wellAxis[2]);
        if (target > r.pathS + band)
            r.pathS = target - band;
        else if (target < r.pathS - band)
            r.pathS = target + band;
        r.pathS = std::clamp(r.pathS, 0.0f, travel);
        Xf onPath = seatML;
        for (int k = 0; k < 3; ++k)
            onPath.p[k] = seatML.p[k] - wellAxis[k] * r.pathS;
        const Xf pathMove = XfMul(onPath, moveInMag);
        if (r.pathS > 0.2f * travel)
            r.movedOut = true;
        const bool broke = Dist3(heldML.p, onPath.p) > settings::kMagGripBreakCm * 0.01f;
        snprintf(extra, sizeof(extra), " (%.1f of %.1f cm)", r.pathS * 100.0f, travel * 100.0f);
        const bool cameFree = r.pathS >= travel || ((!grip || broke) && r.pathS >= 0.5f * travel);
        if (cameFree)
        {
            // Out of the magwell: free in the hand (gliding there from the line). With the gun's piece on the hand the
            // reload waits for the drop (a reseat needs none); without it, as before (the game's reload at once).
            r.st = kEmpty;
            r.magInHand = true;
            r.leftWell = false;
            startBlend(pathMove);
            if (gunHook)
            {
                r.reloadAsked = false;
                r.gameDropSeen = true;
                r.noDropSeen = false;
                publishMove(pathMove);
            }
            else
            {
                restoreBone();
                applyHide(true);
                askReload("the magazine came out (no piece on the hand)");
                startDropSearch(); // DROPPED MAGAZINE: the one the game's reload is about to spawn
            }
            BPVR_LOG("manual reload: magazine out of the magwell (%.1f cm, %s): free in the hand; the bone write held in %lld of %lld frames",
                     r.pathS * 100.0f, r.pathS >= travel ? "pulled clear" : !grip ? "let go past halfway" : "the hand pulled away past halfway", r.held,
                     r.checks);
            break;
        }
        if (!grip || broke || (r.movedOut && r.pathS <= 0.02f * travel))
        {
            restoreBone();
            r.st = kIdle;
            BPVR_LOG("manual reload: %s (%.1f cm out): the magazine stays in", !grip ? "let go of the magazine at the gun" : broke ? "the hand pulled away" : "pushed back in, it clicks into place",
                     r.pathS * 100.0f);
            break;
        }
        publishMove(pathMove);
        break;
    }
    case kEmpty:
    {
        g_pouchWantTick.store(GetTickCount64(), std::memory_order_relaxed); // (BODY SLOTS: the pouch is active)
        // THE GAME DIDN'T RELOAD (live 10:36:05 / 10:36:12, user: a grab and release right after seating gave no reload
        // sound or HUD and the magazine never came back; the chest still gave one): with a full magazine the game ignores
        // the reload press, so there was no reload action and no drop. No action caught by 1.5 s after the pull (with the
        // drop hold: its STACK CATCH finds it at ~170-250 ms) -- or, without it, no drop seen by 3 s -- puts the magazine
        // back in the gun, as before the grab.
        if (r.reloadAsked && (settings::kMagDropHold > 0 ? (now - r.pullAt > 1500 && !g_mdAction.load()) : r.noDropSeen))
        {
            r.flying = false; // (MAGAZINE FLIGHT)
            {
                std::lock_guard<std::mutex> lock(g_gunMag.m);
                g_gunMag.flying = false;
            }
            restoreBone();
            applyHide(false);
            r.st = kIdle;
            r.magInHand = false;
            r.noDropSeen = false;
            r.reloadAsked = false;
            g_reloadBlockFire.store(false);
            g_reloadFastUntil.store(0);
            BPVR_LOG("manual reload: the game didn't start a reload (full magazine?) %llu ms after the pull: the magazine is back in the gun",
                     now - r.pullAt);
            break;
        }
        // MAGAZINE FLIGHT: on each frame, gravity and the spin, then into the gun's frame for the stage writes. Once the
        // drop is released (MagDropFrame froze it) it holds still for two frames -- the drop step spawns the real one
        // here and hides the piece -- then ours ends (hidden). 4 s at most.
        if (r.flying)
        {
            bool frozen = false;
            {
                std::lock_guard<std::mutex> lock(g_gunMag.m);
                frozen = g_gunMag.flightFrozen;
            }
            const double tn = NowSeconds();
            const float dt = static_cast<float>(std::clamp(tn - r.flyT, 0.0, 0.1));
            r.flyT = tn;
            double player[3] = {};
            ReadBytes(s.entity + 0x20, player, sizeof(player));
            if ((frozen && ++r.frozenFrames > 2) || now - r.flyAt > 4000)
            {
                r.flying = false;
                {
                    std::lock_guard<std::mutex> lock(g_gunMag.m);
                    g_gunMag.flying = false;
                }
                applyHide(true);
                BPVR_LOG("gun magazine in the hand: the flight ended after %llu ms (%s)", now - r.flyAt, frozen ? "the game's drop took over" : "no drop came");
            }
            else
            {
                if (!frozen)
                {
                    r.flyVel[2] -= 9.81f * dt;
                    for (int k = 0; k < 3; ++k)
                        r.flyPos[k] += r.flyVel[k] * dt;
                    if (r.flyPos[2] < player[2] + 0.03) // the floor, roughly (the player's feet)
                    {
                        r.flyPos[2] = player[2] + 0.03;
                        r.flyVel[0] = r.flyVel[1] = r.flyVel[2] = 0.0f;
                        r.flyStep[0] = r.flyStep[1] = r.flyStep[2] = 0.0f;
                        r.flyStep[3] = 1.0f;
                    }
                    float st[4], nr[4];
                    QScale(r.flyStep, dt * 90.0f, st);
                    QuatMul(st, r.flyRot, nr);
                    NormalizeQuat(nr);
                    memcpy(r.flyRot, nr, sizeof(nr));
                    std::lock_guard<std::mutex> lock(g_gunMag.m);
                    memcpy(g_gunMag.flightVel, r.flyVel, sizeof(r.flyVel));
                    memcpy(g_gunMag.flightStep, r.flyStep, sizeof(r.flyStep));
                }
                float inv[4], rel[3], cp[3], cq[4];
                QConj(s.frameRot, inv);
                for (int k = 0; k < 3; ++k)
                    rel[k] = static_cast<float>(r.flyPos[k] - player[k]);
                QuatRotate(inv, rel, cp);
                QuatMul(inv, r.flyRot, cq);
                NormalizeQuat(cq);
                const Xf inGun = XfMul(XfInv(root), XfOf(cp, cq));
                {
                    std::lock_guard<std::mutex> lock(g_gunMag.m);
                    g_gunMag.bone = r.moveBone;
                    memcpy(g_gunMag.target, inGun.p, sizeof(inGun.p));
                    memcpy(g_gunMag.target + 3, inGun.q, sizeof(inGun.q));
                    g_gunMag.want = true;
                }
                magFollow = true;
            }
        }
        // POUCH MAGAZINE (2026-12-03, user: "get a magazine visible on the pouch rather than only in hand"): once the old
        // magazine is gone (let go, its flight over), the gun's own magazine piece -- hidden by the game's drop, shown
        // again here -- rests on the pouch: placed as it sits in a level gun facing the body's forward, centred on the
        // pouch zone (Pouch forward / down). Grabbing it there keeps it where it is in the hand.
        r.onPouch = false;
        if (gunHook && !r.flying && !r.magInHand && s.chestValid)
        {
            float pouch[3];
            PouchCentre(s, pouch); // (BODY SLOTS: the pouch slot's box)
            // the body's axes (right, forward, up) as a rotation
            const float* f = s.bodyFwd;
            const float* u = s.bodyUp;
            const float rt[3] = {f[1] * u[2] - f[2] * u[1], f[2] * u[0] - f[0] * u[2], f[0] * u[1] - f[1] * u[0]};
            const float m00 = rt[0], m10 = rt[1], m20 = rt[2], m01 = f[0], m11 = f[1], m21 = f[2], m02 = u[0], m12 = u[1], m22 = u[2];
            float qb[4];
            const float tr = m00 + m11 + m22;
            if (tr > 0.0f)
            {
                const float k = 0.5f / std::sqrt(tr + 1.0f);
                qb[3] = 0.25f / k;
                qb[0] = (m21 - m12) * k;
                qb[1] = (m02 - m20) * k;
                qb[2] = (m10 - m01) * k;
            }
            else if (m00 > m11 && m00 > m22)
            {
                const float k = 2.0f * std::sqrt(1.0f + m00 - m11 - m22);
                qb[3] = (m21 - m12) / k;
                qb[0] = 0.25f * k;
                qb[1] = (m01 + m10) / k;
                qb[2] = (m02 + m20) / k;
            }
            else if (m11 > m22)
            {
                const float k = 2.0f * std::sqrt(1.0f + m11 - m00 - m22);
                qb[3] = (m02 - m20) / k;
                qb[0] = (m01 + m10) / k;
                qb[1] = 0.25f * k;
                qb[2] = (m12 + m21) / k;
            }
            else
            {
                const float k = 2.0f * std::sqrt(1.0f + m22 - m00 - m11);
                qb[3] = (m10 - m01) / k;
                qb[0] = (m02 + m20) / k;
                qb[1] = (m12 + m21) / k;
                qb[2] = 0.25f * k;
            }
            NormalizeQuat(qb);
            // a level gun whose magazine sits on the pouch: P = pouch - Qb * (magazine in the gun)
            float off[3];
            QuatRotate(qb, r.restMag.p, off);
            float gp[3];
            for (int k = 0; k < 3; ++k)
                gp[k] = pouch[k] - off[k];
            const Xf gunAtPouch = XfOf(gp, qb);
            r.pouchMove = XfMul(gunAtPouch, r.restMove);
            const Xf inGun = XfMul(XfInv(root), r.pouchMove);
            {
                std::lock_guard<std::mutex> lock(g_gunMag.m);
                g_gunMag.bone = r.moveBone;
                memcpy(g_gunMag.target, inGun.p, sizeof(inGun.p));
                memcpy(g_gunMag.target + 3, inGun.q, sizeof(inGun.q));
                g_gunMag.want = true;
            }
            magFollow = true;
            r.onPouch = true;
            static unsigned long long logged = 0;
            if (now - logged > 5000)
            {
                logged = now;
                BPVR_LOG("pouch magazine: the gun's magazine piece rests on the pouch (%.0f cm ahead of / %.0f cm above the chest)",
                         settings::kSlotOffCm[settings::kSlotPouch][1], settings::kSlotOffCm[settings::kSlotPouch][2]);
            }
        }
        if (r.magInHand)
        {
            consumed = grip;
            const bool alive = r.dropEnt && EntityHolds(r.dropEnt, r.dropComp);
            if (!grip)
            {
                r.magInHand = false;
                if (r.dropEnt)
                    BPVR_LOG("dropped magazine: let go after %lld frames in the hand (our write still there at the next frame in %lld of %lld)",
                             r.dropFrames, r.dropHeld, r.dropChecks);
                if (r.standEnt)
                {
                    // MAGAZINE DROP HOLD: the stand-in goes (hidden, still in the pool); the game's drop now comes from the hand.
                    uint32_t fl = 0;
                    if (Read(r.standComp + 0x58, &fl))
                        Write(r.standComp + 0x58, fl | 2u);
                    BPVR_LOG("magazine drop hold: let go; the stand-in hidden after %lld frames in the hand (our write still there in %lld of %lld)",
                             r.dropFrames, r.dropHeld, r.dropChecks);
                    r.standEnt = r.standComp = 0;
                }
                if (gunHook)
                {
                    // MAGAZINE FLIGHT: the piece flies on from the hand (its velocity / spin, Throw strength) until the
                    // game's drop spawns the real one where it is (from the gun's magazine bone: no Prop retarget).
                    const Xf moveModel = XfMul(hand, r.grabOff);
                    double player[3] = {};
                    ReadBytes(s.entity + 0x20, player, sizeof(player));
                    float wp[3];
                    QuatRotate(s.frameRot, moveModel.p, wp);
                    for (int k = 0; k < 3; ++k)
                        r.flyPos[k] = player[k] + wp[k];
                    QuatMul(s.frameRot, moveModel.q, r.flyRot);
                    NormalizeQuat(r.flyRot);
                    float v[3] = {}, st[4] = {0, 0, 0, 1};
                    const bool moving = HandMotion(off, 0.045, 1.0f / 90.0f, v, st);
                    for (int k = 0; k < 3; ++k)
                        r.flyVel[k] = v[k] * settings::kMagThrowScale;
                    memcpy(r.flyStep, st, sizeof(st));
                    r.flying = true;
                    r.flyAt = now;
                    r.flyT = NowSeconds();
                    r.frozenFrames = 0;
                    {
                        std::lock_guard<std::mutex> lock(g_gunMag.m);
                        g_gunMag.flying = true;
                        g_gunMag.flightFrozen = false;
                        memcpy(g_gunMag.flightVel, r.flyVel, sizeof(r.flyVel));
                        memcpy(g_gunMag.flightStep, r.flyStep, sizeof(r.flyStep));
                    }
                    BPVR_LOG("gun magazine in the hand: let go of the pulled magazine (%s, %.2f m/s); it flies until the game's drop; on the hand at the gun's stages %s",
                             moving ? "the hand's motion" : "no hand motion", std::sqrt(r.flyVel[0] * r.flyVel[0] + r.flyVel[1] * r.flyVel[1] + r.flyVel[2] * r.flyVel[2]),
                             GunMagCounts().c_str());
                }
                if (settings::kMagDropHold > 0 && !r.dropEnt && !gunHook)
                    startDropSearch(); // the held drop spawns now
                if (gunHook && !r.reloadAsked)
                    askReload("the pulled magazine was dropped");
                break;
            }
            if (gunHook)
            {
                // GUN MAGAZINE IN THE HAND: the gun's own piece rides the hand until the let-go -- and, brought back to
                // the magwell (the slide-in), reseats: the same magazine, no reload (user: "reseat a magazine that isn't
                // empty, rather than be forced to toss it").
                float d = 0.0f;
                if (heldGoingIn(&d) && !r.reloadAsked)
                {
                    restoreBone();
                    applyHide(false);
                    r.st = kIdle;
                    r.magInHand = false;
                    r.blending = false;
                    r.seatHoldUntil = 0;
                    g_reloadBlockFire.store(false);
                    BPVR_LOG("manual reload: the pulled magazine reseated (%.1f cm from the seat): no reload", d * 100.0f);
                    break;
                }
                snprintf(extra, sizeof(extra), " (the old one, %.0f cm from the seat)", d * 100.0f);
                break;
            }
            if (alive && settings::kDroppedMag == 1)
                placeInHand(r.dropEnt);
            else if (settings::kMagDropHold > 0 && settings::kDroppedMag == 1)
            {
                // MAGAZINE DROP HOLD: the game's drop waits for the let-go, so until then an earlier reload's dropped
                // magazine stands in for it in the hand (none on the first reload).
                if (!r.standEnt)
                {
                    pool.erase(std::remove_if(pool.begin(), pool.end(), [](const std::pair<uintptr_t, uintptr_t>& m) { return !EntityHolds(m.first, m.second); }),
                               pool.end());
                    for (const auto& m : pool)
                        if (m.first != r.dropEnt)
                        {
                            r.standEnt = m.first;
                            r.standComp = m.second;
                            break;
                        }
                    if (r.standEnt)
                    {
                        uint32_t fl = 0;
                        if (Read(r.standComp + 0x58, &fl) && (fl & 2u))
                            Write(r.standComp + 0x58, fl & ~2u);
                        r.dropWritten = false;
                        r.dropChecks = r.dropHeld = r.dropFrames = 0;
                        BPVR_LOG("magazine drop hold: an earlier dropped magazine (%p) in the hand until the drop (%zu known)", reinterpret_cast<void*>(r.standEnt),
                                 pool.size());
                    }
                }
                if (r.standEnt && EntityHolds(r.standEnt, r.standComp))
                    placeInHand(r.standEnt);
            }
            break;
        }
        if (!pressed)
            break;
        if (!s.chestValid)
        {
            BPVR_LOG("manual reload: grip, but the chest isn't known yet");
            break;
        }
        float pouch[3];
        PouchCentre(s, pouch); // (BODY SLOTS: the pouch slot's box)
        const float d = Dist3(grabP, pouch);
        // Where the hand was, in the body's axes (forward, down from Spine2), to tune the zone.
        float rel[3];
        for (int k = 0; k < 3; ++k)
            rel[k] = grabP[k] - s.chestPos[k];
        const float fwd = rel[0] * s.bodyFwd[0] + rel[1] * s.bodyFwd[1] + rel[2] * s.bodyFwd[2];
        const float down = -(rel[0] * s.bodyUp[0] + rel[1] * s.bodyUp[1] + rel[2] * s.bodyUp[2]);
        if (SlotResolve(s, grabP) == settings::kSlotPouch) // (BODY SLOTS: the pouch box, if no higher slot takes the hand)
        {
            if (gunHook && !r.gameDropSeen && !g_mdCancelDrop.exchange(true))
                BPVR_LOG("early pouch grab: the game hasn't dropped the old magazine yet (%llu ms after the pull): its drop is cancelled", now - r.pullAt);
            // Where the magazine was taken from (the moved bone, character frame): the pouch, else as last in the hand.
            const Xf grabbedMove = r.onPouch ? r.pouchMove : r.haveGrab ? XfMul(hand, r.grabOff) : XfMul(root, r.restMove);
            r.grabOff = XfMul(XfInv(hand), grabbedMove);
            // THE POUCH GRAB (MOHW's PouchGrabInHand, settings::kPouchGrab): snapped into the hand at the hold -- the
            // magazine turned as the hand last held one on the gun, then by the hold's degrees; the hand on its centre
            // line moved by the hold's cm -- at the height up the magazine the hand gripped it (1) or at the hold (2).
            const int grabMode = std::clamp(settings::kPouchGrab, 0, 2);
            if (gunHook && grabMode > 0)
            {
                const Xf grabbedML = XfMul(XfInv(hand), XfMul(grabbedMove, XfInv(moveInMag))); // mag-local -> the hand, as grabbed
                float base[4], off[4], q[4];
                memcpy(base, r.haveGunGrab ? r.gunGrabQ : grabbedML.q, sizeof(base));
                QEuler(settings::kMagHoldDeg[0], settings::kMagHoldDeg[1], settings::kMagHoldDeg[2], off); // about the magazine's right, up, forward
                QuatMul(base, off, q);
                NormalizeQuat(q);
                const float gripped = XfInv(grabbedML).p[2]; // how far up the magazine the hand is, as grabbed
                const float h = grabMode == 1 ? gripped : 0.0f;
                Xf handInMag;
                handInMag.p[0] = -settings::kMagHoldCm[0] * 0.01f;
                handInMag.p[1] = -settings::kMagHoldCm[1] * 0.01f;
                handInMag.p[2] = h - settings::kMagHoldCm[2] * 0.01f;
                QConj(q, handInMag.q);
                r.grabOff = XfMul(XfInv(handInMag), moveInMag);
                startBlend(grabbedMove);
                BPVR_LOG("manual reload: pouch magazine snapped into the hand (%s; turn from %s; gripped %.1f cm up the magazine)",
                         grabMode == 1 ? "at the grip's height" : "at the hold", r.haveGunGrab ? "the last gun grab" : "the grab", gripped * 100.0f);
            }
            r.leftWell = false;
            r.onPouch = false;
            r.st = kHolding;
            r.checks = r.held = 0;
            consumed = true;
            if (r.flying) // MAGAZINE FLIGHT: the piece is the new magazine now (the drop, if still to come, spawns at the hand)
            {
                r.flying = false;
                std::lock_guard<std::mutex> lock(g_gunMag.m);
                g_gunMag.flying = false;
            }
            // The new magazine shown: a dropped magazine from an earlier reload (else this reload's), from wherever it is.
            r.newEnt = r.newComp = 0;
            if (gunHook)
                BPVR_LOG("gun magazine in the hand: a new magazine from the pouches (the gun's own piece, shown on the hand)");
            else if (settings::kDroppedMag == 1)
            {
                pool.erase(std::remove_if(pool.begin(), pool.end(), [](const std::pair<uintptr_t, uintptr_t>& m) { return !EntityHolds(m.first, m.second); }),
                           pool.end());
                for (const auto& m : pool)
                    if (m.first != r.dropEnt || pool.size() == 1)
                    {
                        r.newEnt = m.first;
                        r.newComp = m.second;
                        break;
                    }
                r.dropWritten = false;
                r.dropChecks = r.dropHeld = r.dropFrames = 0;
                if (r.newEnt)
                {
                    uint32_t fl = 0;
                    if (Read(r.newComp + 0x58, &fl) && (fl & 2u))
                        Write(r.newComp + 0x58, fl & ~2u);
                }
                BPVR_LOG("dropped magazine: %s as the new magazine (%zu dropped magazines known)",
                         r.newEnt ? (r.newEnt == r.dropEnt ? "this reload's own" : "an earlier reload's") : "none to show", pool.size());
            }
            BPVR_LOG("manual reload: took a magazine from the pouches (hand %.0f cm ahead of / %.0f cm below the chest, %.1f cm from the zone's "
                     "centre)",
                     fwd * 100.0f, down * 100.0f, d * 100.0f);
        }
        else
            BPVR_LOG("manual reload: grip outside the pouch box (hand %.0f cm ahead of / %.0f cm below the chest, %.1f cm from its centre)",
                     fwd * 100.0f, down * 100.0f, d * 100.0f);
        break;
    }
    case kHolding:
    {
        consumed = true;
        if (!grip)
        {
            restoreBone();
            r.st = kEmpty;
            applyHide(true);
            BPVR_LOG("manual reload: dropped the new magazine (the bone write held in %lld of %lld frames; the shown one %lld of %lld)%s%s", r.held, r.checks,
                     r.dropHeld, r.dropChecks, gunHook ? "; on the hand at the gun's stages " : "", gunHook ? GunMagCounts().c_str() : "");
            r.newEnt = r.newComp = 0; // it falls where it is (still in the pool)
            break;
        }
        // GOING IN (MOHW's slide-in): turned onto the magwell line near the gun, held on it inside the lock range, seated
        // within the seat range below the seat.
        float away = 0.0f;
        const bool seats = heldGoingIn(&away);
        const bool showing = r.newEnt && settings::kDroppedMag == 1 && EntityHolds(r.newEnt, r.newComp);
        if (showing)
            placeInHand(r.newEnt);
        snprintf(extra, sizeof(extra), " (%.0f cm away)", away * 100.0f);
        if (seats)
        {
            if (showing)
            {
                // Seated: the shown magazine goes into the gun (the gun's own piece shows again) and out of the world.
                uint32_t fl = 0;
                if (Read(r.newComp + 0x58, &fl))
                    Write(r.newComp + 0x58, fl | 2u);
                const uintptr_t gone = r.newEnt;
                pool.erase(std::remove_if(pool.begin(), pool.end(), [gone](const std::pair<uintptr_t, uintptr_t>& m) { return m.first == gone; }), pool.end());
                BPVR_LOG("dropped magazine: the shown one seated and hidden (in the hand %lld frames, our write still there in %lld of %lld)", r.dropFrames,
                         r.dropHeld, r.dropChecks);
            }
            r.newEnt = r.newComp = 0;
            restoreBone();
            applyHide(false);
            {
                r.seatHoldUntil = now + 2500; // SEATED HOLD
                // FINISH AT THE SEAT: the game's reload ends on its next update.
                g_reloadSeatPending.store(false);
                const uintptr_t act = g_mdAction.load();
                float timer = 0.0f;
                uint8_t armed = 0;
                uintptr_t finish = 0;
                if (act && IsReloadAction(act) && Read(act + 0x148, &timer) && Read(act + 0x15E, &armed) && !armed &&
                    Read(Base() + 0x484E0F8 + 0x80, &finish) && finish)
                {
                    // NO GAME RELOAD ANIMATION: no drop phase to time out, so the action's own finish (vtable
                    // GRB.exe+484E0F8 slot +0x80 = GRB.exe+2A13FE0, marks it done); the action manager then runs its
                    // complete, slot +0x108 = GRB.exe+22F0E40: the ammo refill.
                    uint8_t before = 0, after = 0;
                    Read(act + 0x56, &before);
                    reinterpret_cast<void (*)(uintptr_t)>(finish)(act);
                    Read(act + 0x56, &after);
                    g_reloadSeatAt.store(now);
                    BPVR_LOG("finish at the seat: the reload action %p finished by its own finish GRB.exe+%llX (+0x56 %u -> %u; its animation %s)",
                             reinterpret_cast<void*>(act), static_cast<unsigned long long>(finish - Base()), before, after,
                             act == g_sigBlockedAction.load() ? "dropped" : "NOT dropped");
                }
                else if (act && IsReloadAction(act) && armed)
                {
                    const float done = -1.0f;
                    Write(act + 0x148, done);
                    g_reloadSeatAt.store(now);
                    BPVR_LOG("finish at the seat: the reload action %p ends now (its timer read %.2f s, drop armed %u)", reinterpret_cast<void*>(act), timer, armed);
                }
                else
                    BPVR_LOG("finish at the seat: no reload action to end (%p)", reinterpret_cast<void*>(act));
            }
            r.st = kIdle;
            r.reloadAsked = false;
            r.blending = false;
            g_reloadBlockFire.store(false);
            BPVR_LOG("manual reload: magazine seated (%.1f cm); the bone write held in %lld of %lld frames%s%s", away * 100.0f, r.held, r.checks,
                     gunHook ? "; on the hand at the gun's stages " : "", gunHook ? GunMagCounts().c_str() : "");
        }
        break;
    }
    }
    setNote(extra);
    return consumed;
}

// ==== VR AIM (2026-11-29) ====
// The player's shots: the shot processor GRB.exe+215B7F0 (weapon trigger tick -> per shot) calls the weapon item's
// current provider -- the handle at item+0x238: delegate = [[item+0x238]] -- through the invoker at delegate+0x20
// as method(object, &shotInfo, item). For the player the delegate sits in the player handler (vtable GRB.exe+4A2D570,
// ctor GRB.exe+34F52E0): handler+0x40 {object = the handler, method +0x48 = GRB.exe+35472C0, the player shot
// provider}, handed to the weapon by GRB.exe+3529B20 (analysis/shot_delegate.txt). The provider fills shot info
// +0x00 the origin (float4, world; the muzzle) and +0x10 the direction (normalized float4, toward the crosshair's
// hit). So the delegate's method pointer (delegate+0x08: a data pointer in a heap object, no code patched) is
// swapped for a wrapper that calls the original and then, with "Shots follow the gun", writes the gun's wb-Muzzle and
// its barrel axis (the gun's +Y) as the engine placed the gun at the last frame callback.
using ShotFn = void (*)(void* object, float* shot, void* item, void* extra);
struct ShotHook
{
    uintptr_t object = 0;
    ShotFn orig = nullptr;
};
ShotHook g_shotHooks[4];
std::mutex g_aimMutex;
struct GunAim
{
    bool valid = false;
    float origin[3] = {}, dir[3] = {}, up[3] = {}; // up: the gun's +Z (ADS FROM ALIGNMENT)
    unsigned long long tick = 0;
};
GunAim g_gunAim;
std::atomic<long long> g_shotsSeen{0}, g_shotsAimed{0};
std::atomic<long long> g_shotsTotal{0}; // never reset (FIRE GATES)
std::atomic<bool> g_adsWanted{false};   // ADS FROM ALIGNMENT, read by the XInput hook
// The nearest eye behind the gun (AdsAlignFrame): cm behind the muzzle along the barrel and off the sight line, -1 none
// (OPTIC GLASS WATCH: each change is logged with them -- the glass clears at a distance).
std::atomic<float> g_eyeBehindCm{-1.0f}, g_eyeOffCm{-1.0f};
extern std::atomic<int> g_adsWant[4]; // (below: the game's ADS requests)
std::atomic<bool> g_holdInHands{false};             // HOLD ADS STANCE: a gun in the hands (AdsAlignFrame)
std::atomic<unsigned long long> g_holdInHandsTick{0};
void TraceStage(int bit, const char* what, long long code); // FIRE TRACE, below
std::atomic<unsigned long long> g_raiseUntil{0}; // SKIP RAISE (HookedPoint): extra graph steps until this tick
std::mutex g_headPivotMutex;            // HEAD STICKS (stereo.cpp SetHeadPivot): this frame's head place, relative to the player
double g_headPivot[3] = {};
std::mutex g_eyeTraceMutex;             // ADS POSITION TRACE (stereo.cpp SetEyeTrace): eyes' centre / game camera, rel. player
double g_eyeTraceRel[3] = {}, g_camTraceRel[3] = {};
unsigned long long g_eyeTraceTick = 0;
unsigned long long g_headPivotTick = 0;
std::mutex g_leanMutex;                 // UPPER BODY LEAN (stereo.cpp SetLean): the head offset in the world, m
float g_leanWorld[3] = {};
std::atomic<float> g_crouchDz{0.0f};             // CROUCH IK: the headset's height change (world m, stereo.cpp)
std::atomic<unsigned long long> g_crouchTick{0};
std::atomic<float> g_crouchDropOut{0.0f};        // CROUCH IK: the head drop the body made (m), for the camera
unsigned long long g_leanTick = 0;
std::atomic<float> g_leanStickX{0.0f}, g_leanStickY{0.0f}; // past the input radius: the left stick (view frame)
std::atomic<unsigned long long> g_leanStickTick{0};
// (2026-12-03) The ADS head hold's body shift (g_adsShiftWorld, stereo.cpp SetAdsBodyShift) is gone: ADS is to be
// stopped at the game's own ADS functions instead (user: "ADS has never got to working").
std::atomic<float> g_cameraYaw{0.0f};               // ROOT FACES THE CAMERA: the game camera's yaw (world, rad; stereo.cpp)
std::atomic<unsigned long long> g_cameraYawTick{0};
std::atomic<long long> g_rootFaced{0};              // and how many writes (log)
float g_headTarget[4] = {0, 0, 0, 1};               // the headset's view rotation (world; stereo.cpp SetHeadLookTarget)
unsigned long long g_headTargetTick = 0;
std::atomic<float> g_lastShotTurnDeg{0.0f};

uintptr_t ResolveHandle(uintptr_t at); // THE GUN, below
std::atomic<long long> g_spreadZeroed{0}, g_recoilDropped{0};
void NoSpreadFrame(); // NO SPREAD, below
void ShotWrapper(void* object, float* shot, void* item, void* extra)
{
    ShotFn orig = nullptr;
    for (const ShotHook& h : g_shotHooks)
        if (h.object == reinterpret_cast<uintptr_t>(object))
            orig = h.orig;
    if (!orig)
        return; // can't happen: only objects we hooked point here
    orig(object, shot, item, extra);
    ++g_shotsSeen;
    ++g_shotsTotal;
    TraceStage(8, "shot provider (our wrapper)", -999); // FIRE TRACE (below)
    NoSpreadFrame(); // NO SPREAD, per shot: the game rewrites setting 0x3b every frame with the current spread, so
                     // it is zeroed here, right before Shoot / the per-bullet code reads it
    if (!settings::kAimFromGun || !shot)
        return;
    GunAim a;
    {
        std::lock_guard<std::mutex> lock(g_aimMutex);
        a = g_gunAim;
    }
    if (!a.valid || GetTickCount64() - a.tick > 250)
        return;
    // How far the game's own direction was from ours (the log).
    const float dot = shot[4] * a.dir[0] + shot[5] * a.dir[1] + shot[6] * a.dir[2];
    g_lastShotTurnDeg.store(std::acos(std::fmax(-1.0f, std::fmin(1.0f, dot))) * 57.29578f);
    shot[0] = a.origin[0];
    shot[1] = a.origin[1];
    shot[2] = a.origin[2];
    shot[4] = a.dir[0];
    shot[5] = a.dir[1];
    shot[6] = a.dir[2];
    shot[7] = 0.0f;
    ++g_shotsAimed;
}

// Each frame (game thread): the current weapon's provider delegate wrapped (once per delegate object).
void InstallShotHook(uintptr_t item)
{
    static int logged = 0;
    uintptr_t handle = 0, delegate = 0, object = 0, method = 0;
    int count = 0;
    if (!item || !Read(item + 0x238, &handle) || !handle || !Read(handle, &delegate) || !delegate || !Read(handle + 8, &count) || count < 1 ||
        !Read(delegate, &object) || !object || !Read(delegate + 8, &method) || !method)
        return;
    if (method == reinterpret_cast<uintptr_t>(&ShotWrapper))
        return;
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    if (method < Base() || method >= imageEnd)
        return;
    ShotHook* slot = nullptr;
    for (ShotHook& h : g_shotHooks)
        if (h.object == object || !h.object)
        {
            slot = &h;
            break;
        }
    if (!slot)
        slot = &g_shotHooks[0];
    slot->orig = reinterpret_cast<ShotFn>(method);
    slot->object = object;
    const uintptr_t mine = reinterpret_cast<uintptr_t>(&ShotWrapper);
    if (WriteBytes(delegate + 8, &mine, sizeof(mine)) && logged++ < 8)
    {
        uintptr_t vt = 0;
        Read(object, &vt);
        BPVR_LOG("vr aim: weapon item %p's shot provider (delegate %p, object %p vtable GRB.exe+%llX, method GRB.exe+%llX%s) wrapped",
                 reinterpret_cast<void*>(item), reinterpret_cast<void*>(delegate), reinterpret_cast<void*>(object),
                 vt >= Base() ? static_cast<unsigned long long>(vt - Base()) : 0ull, static_cast<unsigned long long>(method - Base()),
                 method == Base() + 0x35472C0 ? " = the player shot provider" : "");
    }
}

// AIM TARGET (2026-11-29). Live 10:56: the wrapper rewrote every shot (our barrel 10-40 deg from the game's
// direction, the gun matrix and its bone agreeing to 0 deg) and the bullets still went to the reticle: the bullet path
// reads the crosshair's target again after the provider. User: "we can keep where the shots come from, we just need
// to calculate the end point". The end point is the aim interface's slot +0x3a8 (GRB.exe+36EC0E0: the aim-target
// module's crosshair hit, +0x30), float* fn(interface, float out[4]). The player's aim interface (the handler's aim
// component, handle at handler+0x18; interface at component +0x20, vtable GRB.exe+4A52AC8) gets its own copy of its
// vtable (304 slots + the RTTI slot; a data pointer swap) with +0x3a8 -> ours: the game's point, then moved onto the
// gun's barrel at the same distance from the muzzle (5 m .. 2 km), so range-dependent aiming keeps its distance.
uintptr_t ResolveHandle(uintptr_t at); // THE GUN, below
using AimPointFn = float* (*)(void* iface, float* out, void* a, void* b);
constexpr int kAimSlots = 304;
uintptr_t g_aimVtCopy[kAimSlots + 1] = {};
uintptr_t g_aimVtOrig = 0;
std::atomic<uintptr_t> g_aimIface{0};
AimPointFn g_origAimPoint = nullptr;
std::atomic<long long> g_aimPointCalls{0};

// AIM RAY (2026-11-29). Live 11:17 (11:06 build): the provider's direction now matched ours (0.0 deg; the target
// point asked for twice per shot) and the bullets STILL landed on a reticle -- "it seems random which eye's reticle".
// The per-bullet code GRB.exe+3630EA0 (firing +0x3d8, analysis/per_bullet.txt) reads the target +0x3a8, the AIM
// DIRECTION +0x40 (out float4) and the AIM RAY ORIGIN +0x18 (returns a pointer to doubles, the interface's +0x330),
// casts a ray from that origin along that direction and turns the bullet from the muzzle toward the ray's hit -- the
// muzzle-to-crosshair convergence. That ray is the camera's, which our stereo moves to each eye in turn: hence the
// reticle of whichever eye. So +0x18 returns our muzzle and +0x40 our barrel, too.
using AimOriginFn = double* (*)(void* iface, void* a, void* b, void* c);
using AimDirFn = float* (*)(void* iface, float* out, void* a, void* b);
AimOriginFn g_origAimOrigin = nullptr;
AimDirFn g_origAimDir = nullptr;
std::atomic<long long> g_aimRayCalls{0};

bool FreshGunAim(void* iface, GunAim* aim)
{
    if (!settings::kAimFromGun || reinterpret_cast<uintptr_t>(iface) != g_aimIface.load(std::memory_order_relaxed))
        return false;
    {
        std::lock_guard<std::mutex> lock(g_aimMutex);
        *aim = g_gunAim;
    }
    return aim->valid && GetTickCount64() - aim->tick <= 250;
}

// (2026-12-10, world markers) The gun's aim direction now, for the game-camera check in stereo.cpp. False when stale.
bool GunAimDirection(float out[3])
{
    std::lock_guard<std::mutex> lock(g_aimMutex);
    if (!g_gunAim.valid || GetTickCount64() - g_gunAim.tick > 250)
        return false;
    for (int k = 0; k < 3; ++k)
        out[k] = g_gunAim.dir[k];
    return true;
}

double* AimOriginHook(void* iface, void* a, void* b, void* c)
{
    double* r = g_origAimOrigin(iface, a, b, c);
    GunAim aim;
    if (!r || !FreshGunAim(iface, &aim))
        return r;
    thread_local double buf[4];
    buf[0] = aim.origin[0];
    buf[1] = aim.origin[1];
    buf[2] = aim.origin[2];
    buf[3] = r[3];
    ++g_aimRayCalls;
    return buf;
}

float* AimDirHook(void* iface, float* out, void* a, void* b)
{
    float* r = g_origAimDir(iface, out, a, b);
    GunAim aim;
    if (!out || !FreshGunAim(iface, &aim))
        return r;
    out[0] = aim.dir[0];
    out[1] = aim.dir[1];
    out[2] = aim.dir[2];
    out[3] = 0.0f;
    return r;
}

// NO SPREAD (settings::kNoSpread, 2026-11-29). The per-bullet code GRB.exe+3630EA0, before its aim-ray work, asks
// GRB.exe+2A93830 for game setting 0x3b (via GRB.exe+2A479B0: table [[GRB.exe+5B5D628]+0x88], entry [table][0x3b] ->
// record, the value = float at record +0x24), keeps it at +0x14c and RETURNS when it is ~0. Otherwise it builds the
// bullet's end point in the ACTIVE CAMERA (GRB.exe+364D380: the camera object's pose +0xE0..+0x12C, the spread scaled
// by its FOV +0xAD0, a random angle) and turns the bullet from the muzzle toward it: the spread, and the hit at the
// reticle of whichever eye the camera holds (AER). Only that function reads setting 0x3b. So it is kept at 0 (the
// game's own value put back when the toggle goes off): the shots keep the provider's muzzle and barrel, no spread.
// (Firing component +0x700, the first try, read 0 in every shot: not this.)
float g_spreadGameValue = 0.0f;
bool g_spreadSaved = false;
std::atomic<float> g_spreadSeen{-1.0f};

void NoSpreadFrame()
{
    uintptr_t mgr = 0, table = 0, array = 0, slot = 0, rec = 0;
    if (!Read(Base() + 0x5B5D628, &mgr) || !mgr || !Read(mgr + 0x88, &table) || !table || !Read(table, &array) || !array ||
        !Read(array + 0x3b * 8, &slot) || !slot || !Read(slot, &rec) || !rec)
        return;
    float v = 0.0f;
    if (!Read(rec + 0x24, &v))
        return;
    if (settings::kNoSpread)
    {
        if (v != 0.0f)
        {
            if (!g_spreadSaved)
            {
                g_spreadGameValue = v;
                g_spreadSaved = true;
                BPVR_LOG("no spread: setting 0x3b (record %p +0x24) = %.4f -> 0", reinterpret_cast<void*>(rec), v);
            }
            Write(rec + 0x24, 0.0f);
            ++g_spreadZeroed;
        }
    }
    else if (g_spreadSaved && v == 0.0f)
    {
        Write(rec + 0x24, g_spreadGameValue);
        g_spreadSaved = false;
        BPVR_LOG("no spread: setting 0x3b back to %.4f", g_spreadGameValue);
    }
    g_spreadSeen.store(v);
}

// NO RECOIL (settings::kNoRecoil, 2026-11-29). The recoil GRB.exe+36E0620 (read in full, FUNCTION_MAP) adds its kick
// straight into the aim component -- not through the interface's vtable (an AddAimAngle filter there caught nothing):
// the interface's angle array +0x4B0 [layer][source][axis] (floats, +0x4B0 + ((layer * 11 + source) * 3 + axis) * 4) at
// layer 0 / 1, source 0, yaw and pitch, with the dirty flag +0x170. So at every frame callback, after the game's update
// has run the recoil, those (and roll) go back to 0 with the dirty flag set; with the hands aiming the gun the kick only
// pulled the game's camera aim off it. Logged: the largest angle cleared per 5 s. (Its positional kick, a double at
// interface +0x238, is left alone: the position's base value is unknown.)
std::atomic<float> g_recoilMaxDeg{0.0f};

void NoRecoilFrame()
{
    const uintptr_t iface = g_aimIface.load(std::memory_order_relaxed);
    if (!settings::kNoRecoil || !iface)
        return;
    float a[2][3] = {};
    const uintptr_t at[2] = {iface + 0x4B0, iface + 0x4B0 + 11 * 3 * 4}; // layer 0 / 1, source 0
    bool any = false;
    for (int layer = 0; layer < 2; ++layer)
        if (ReadBytes(at[layer], a[layer], sizeof(a[layer])))
            for (float v : a[layer])
                if (v != 0.0f)
                {
                    any = true;
                    g_recoilMaxDeg.store(std::fmax(g_recoilMaxDeg.load(), std::fabs(v) * 57.29578f));
                }
    if (!any)
        return;
    const float zero[3] = {};
    WriteBytes(at[0], zero, sizeof(zero));
    WriteBytes(at[1], zero, sizeof(zero));
    Write(iface + 0x170, static_cast<uint8_t>(1));
    ++g_recoilDropped;
}
// (2026-12-10: turning the game camera with these angles -- source 0 -- was tried for "the camera follows the head":
// live, NO effect on the game camera at all (yaw and pitch, median 0.000 camera rad per unit over 15-frame runs). The
// game camera only turns with the right stick.)

float* AimPointHook(void* iface, float* out, void* a, void* b)
{
    float* r = g_origAimPoint(iface, out, a, b);
    if (!settings::kAimFromGun || reinterpret_cast<uintptr_t>(iface) != g_aimIface.load(std::memory_order_relaxed) || !r)
        return r;
    GunAim aim;
    {
        std::lock_guard<std::mutex> lock(g_aimMutex);
        aim = g_gunAim;
    }
    if (!aim.valid || GetTickCount64() - aim.tick > 250)
        return r;
    float d[3] = {r[0] - aim.origin[0], r[1] - aim.origin[1], r[2] - aim.origin[2]};
    float dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    dist = std::fmin(2000.0f, std::fmax(5.0f, dist));
    for (int k = 0; k < 3; ++k)
        r[k] = aim.origin[k] + aim.dir[k] * dist;
    ++g_aimPointCalls;
    return r;
}

void InstallAimTargetHook(uintptr_t item)
{
    uintptr_t handle = 0, delegate = 0, handler = 0, vt = 0;
    if (!item || !Read(item + 0x238, &handle) || !handle || !Read(handle, &delegate) || !delegate || !Read(delegate, &handler) || !handler ||
        !Read(handler, &vt) || vt != Base() + 0x4A2D570)
        return; // only the player handler's aim
    const uintptr_t comp = ResolveHandle(handler + 0x18);
    if (!comp)
        return;
    const uintptr_t iface = comp + 0x20;
    uintptr_t ivt = 0;
    if (!Read(iface, &ivt) || !ivt)
        return;
    const uintptr_t mine = reinterpret_cast<uintptr_t>(&g_aimVtCopy[1]);
    if (ivt == mine)
    {
        g_aimIface.store(iface);
        return;
    }
    if (ivt != Base() + 0x4A52AC8 && ivt != Base() + 0x4A4EEF0)
    {
        static int warned = 0;
        if (warned++ < 3)
            BPVR_LOG("vr aim: the aim interface's vtable is GRB.exe+%llX, not the known ones: not hooking it",
                     ivt >= Base() ? static_cast<unsigned long long>(ivt - Base()) : 0ull);
        return;
    }
    if (g_aimVtOrig && g_aimVtOrig != ivt)
        return; // a copy of another class is in use
    if (!g_aimVtOrig)
    {
        uintptr_t copy[kAimSlots + 1];
        if (!ReadBytes(ivt - 8, copy, sizeof(copy)))
            return;
        g_origAimPoint = reinterpret_cast<AimPointFn>(copy[1 + 0x3a8 / 8]);
        g_origAimOrigin = reinterpret_cast<AimOriginFn>(copy[1 + 0x18 / 8]); // AIM RAY
        g_origAimDir = reinterpret_cast<AimDirFn>(copy[1 + 0x40 / 8]);
        copy[1 + 0x18 / 8] = reinterpret_cast<uintptr_t>(&AimOriginHook);
        copy[1 + 0x40 / 8] = reinterpret_cast<uintptr_t>(&AimDirHook);
        copy[1 + 0x3a8 / 8] = reinterpret_cast<uintptr_t>(&AimPointHook);
        memcpy(g_aimVtCopy, copy, sizeof(copy));
        g_aimVtOrig = ivt;
    }
    g_aimIface.store(iface);
    if (WriteBytes(iface, &mine, sizeof(mine)))
        BPVR_LOG("vr aim: aim interface %p (vtable GRB.exe+%llX) -- its target point +0x3a8 (GRB.exe+%llX), aim ray origin +0x18 and aim direction +0x40 now follow the gun's barrel",
                 reinterpret_cast<void*>(iface), static_cast<unsigned long long>(ivt - Base()),
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_origAimPoint) - Base()));
}

// Each frame after the engine has placed the gun (the frame callback): the muzzle and the barrel axis in the world,
// from the gun's frame = the bone it hangs from (live: the gun's node sits exactly on it, identity local), in our pose
// at the callback. (10:17 build: read from the gun entity's 3x4 in the player's row / column layout, the barrel came
// out ~90 deg from where it pointed -- the gun's matrix isn't laid out like the player's; the bone needs no guess.)
// gunPos / gunRot: that bone in the world. The muzzle: wb-Muzzle in the gun's frame (else the gun's origin).
constexpr uint32_t kHashMuzzle = 0x65EF2F27;
float g_aimMatrixDeg = -1.0f; // the barrel from the entity's matrix vs from the bone (diagnostic)
void UpdateGunAim(uintptr_t gunEnt, const double gunPos[3], const float gunRot[4])
{
    GunAim a;
    Xf muzzle;
    const bool haveMuzzle = GunBoneInGunFrame(gunEnt, kHashMuzzle, &muzzle, nullptr);
    float w[3] = {};
    const float fwd[3] = {0.0f, 1.0f, 0.0f};
    if (haveMuzzle)
        QuatRotate(gunRot, muzzle.p, w);
    for (int k = 0; k < 3; ++k)
        a.origin[k] = static_cast<float>(gunPos[k] + w[k]);
    QuatRotate(gunRot, fwd, a.dir);
    const float zUp[3] = {0.0f, 0.0f, 1.0f};
    QuatRotate(gunRot, zUp, a.up);
    const float l = std::sqrt(a.dir[0] * a.dir[0] + a.dir[1] * a.dir[1] + a.dir[2] * a.dir[2]);
    if (l > 0.5f)
    {
        for (float& v : a.dir)
            v /= l;
        a.valid = true;
        a.tick = GetTickCount64();
    }
    // The entity matrix's +Y, both layouts, against the bone's (which layout the gun's 3x4 uses).
    float gm[12], gq[4], d[3];
    if (gunEnt && ReadBytes(gunEnt + 0x40, gm, sizeof(gm)) && MatrixQuat(gm, g_frameColumns, gq))
    {
        QuatRotate(gq, fwd, d);
        g_aimMatrixDeg = std::acos(std::fmax(-1.0f, std::fmin(1.0f, d[0] * a.dir[0] + d[1] * a.dir[1] + d[2] * a.dir[2]))) * 57.29578f;
    }
    std::lock_guard<std::mutex> lock(g_aimMutex);
    g_gunAim = a;
}

// FIRE GATES (2026-11-29, user: from the hip "an animation plays that shows the character shouldering the rifle then
// firing" -- "find the condition that makes the shot wait for the raise, and skip it"). Read statically
// (analysis/trigger_tick.txt, trigger_gates.txt, gate_writers.txt, block_setters.txt): the weapon trigger tick
// GRB.exe+2186EB0 runs every frame while the fire subsystem's trigger-held (+0xb9) is set and fires only when
//  - the weapon item's byte +0x12C is 0 (code 5 otherwise) -- set only by the weapon swap / equip states
//    (GRB.exe+215FBA0, +21687F0 / +2182F30 timer, +351ED30 / +34FFB10 enter / exit): not the raise;
//  - the firing interface's CanFire +0x1c0 (GRB.exe+3697E20 = byte [[iface+0x120]+0x58]; code 3) -- the fire-mode cycle
//    (set by the follow-up states after a shot, from the fire mode's record): not the raise either;
//  - ammo (GRB.exe+2144C20 / +2144980 / +2144C60; code 4).
// The queue (GRB.exe+27FBB20) drains every shot each frame, and the firing state machine GRB.exe+367DFD0 / Shoot action
// GRB.exe+3686230 only add the fire rate and ammo. So no gate found there: the raise holds the shot BEFORE the trigger
// tick (the input / the fire subsystem) or AFTER the provider. Live, per trigger pull (the VR right trigger): the gates
// above on the current weapon every frame from the pull to the first shot through the provider, each change with its
// time; and whether the game's ADS / high detail [entity+0x148] was on.
struct FireGates
{
    int blocked = -1, canFire = -1, fsmState = -1, fsmSub = -1, pending = -1, ammoTick = -1;
    bool operator!=(const FireGates& o) const
    {
        return blocked != o.blocked || canFire != o.canFire || fsmState != o.fsmState || fsmSub != o.fsmSub || pending != o.pending;
    }
};

FireGates ReadFireGates(uintptr_t item)
{
    FireGates g;
    uint8_t b = 0;
    int v = 0;
    if (Read(item + 0x12C, &b))
        g.blocked = b;
    if (Read(item + 0xF4, &v))
        g.pending = v;
    const uintptr_t comp = ResolveHandle(item + 0x190); // the firing component (QI 0xc8b69c2d -> its +0xA8 interface)
    uintptr_t fsm = 0, sub = 0;
    if (comp && Read(comp + 0xA8 + 0x120, &fsm) && fsm)
    {
        if (Read(fsm + 0x58, &b))
            g.canFire = b;
        if (Read(fsm + 8, &v))
            g.fsmState = v;
        if (Read(fsm + 0x10, &sub) && sub && Read(sub + 0x18, &v))
            g.fsmSub = v;
    }
    return g;
}

// Calls fn(address) for every 8-aligned qword of the game's private read-write memory equal to one of `values`
// (an in-process memory search, like a debugger's "find references", with no debugger attached).
template <typename Fn>
void ScanQwords(const std::vector<uint64_t>& values, Fn&& fn)
{
    if (values.empty())
        return;
    const uint64_t lo = *std::min_element(values.begin(), values.end()), hi = *std::max_element(values.begin(), values.end());
    const size_t chunk = 0x100000;
    uint64_t* buffer = static_cast<uint64_t*>(VirtualAlloc(nullptr, chunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t address = 0x10000;
    while (buffer && VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
    {
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE && base != reinterpret_cast<uintptr_t>(buffer))
            for (uintptr_t at = base; at < base + size; at += chunk)
            {
                const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(chunk, base + size - at));
                if (!ReadBytes(at, buffer, bytes))
                    continue;
                for (size_t i = 0, n = bytes / 8; i < n; ++i)
                {
                    const uint64_t q = buffer[i];
                    if (q < lo || q > hi)
                        continue;
                    for (uint64_t v : values)
                        if (q == v)
                        {
                            fn(at + 8 * i);
                            break;
                        }
                }
            }
        address = base + size;
        if (address < base)
            break;
    }
    if (buffer)
        VirtualFree(buffer, 0, MEM_RELEASE);
}

// FIRE TRACE (2026-12-02, user: "Give me a step through list for the objects found"). Live 10:03-10:05: none of the
// 15-17 fire subsystems listed the player's weapon, so the inferred input -> press -> fire subsystem path is unverified
// for the player. Measured instead: the player weapon's firing interface (firing component [item+0x190] +0xA8, vtable
// GRB.exe+4A3D968) gets its own vtable copy with +0x190 (the trigger tick's "can't fire" report, the code in the 2nd
// argument), +0x1a0 (called by the trigger tick when it fires) and +0x1b8 (Shoot) wrapped: per pull, when each is first
// reached and the CALL STACK there (our own thread's return addresses, as GRB.exe offsets) -- the real chain, no
// debugger. The shot provider wrapper logs its stack too.
using Gen4Fn = uintptr_t (*)(void*, void*, void*, void*);
constexpr int kFiringSlots = 160;
uintptr_t g_firingVtCopy[kFiringSlots + 1] = {};
uintptr_t g_firingVtOrig = 0;
Gen4Fn g_origFiringFail = nullptr, g_origFiringTrigger = nullptr, g_origFiringShoot = nullptr;
std::atomic<unsigned long long> g_tracePullAt{0};
std::atomic<int> g_traceFails{0}, g_traceLogged{0}; // bits: 1 fail, 2 trigger, 4 shoot, 8 provider

void StackLine(char* out, size_t size, int skip)
{
    void* frames[24] = {};
    const USHORT n = CaptureStackBackTrace(static_cast<DWORD>(skip), 24, frames, nullptr);
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    size_t used = 0;
    out[0] = 0;
    for (USHORT i = 0; i < n && used + 40 < size; ++i)
    {
        const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        if (a >= Base() && a < imageEnd)
            used += snprintf(out + used, size - used, "%sGRB.exe+%llX", used ? " <- " : "", static_cast<unsigned long long>(a - Base()));
        else
            used += snprintf(out + used, size - used, "%s(other %p)", used ? " <- " : "", frames[i]);
    }
}

void TraceStage(int bit, const char* what, long long code)
{
    const unsigned long long pull = g_tracePullAt.load();
    if (!pull || (g_traceLogged.load() & bit) || GetTickCount64() - pull > 2000)
        return;
    g_traceLogged.fetch_or(bit);
    static int logs = 0;
    if (logs++ > 80)
        return;
    char stack[1400];
    StackLine(stack, sizeof(stack), 2);
    char c[48] = "";
    if (code != -999)
        snprintf(c, sizeof(c), " (code %lld)", code);
    BPVR_LOG("fire trace: +%llu ms %s%s; stack: %s", GetTickCount64() - pull, what, c, stack);
}

uintptr_t FiringFailHook(void* o, void* a, void* b, void* c)
{
    g_traceFails.fetch_add(1);
    TraceStage(1, "firing +0x190 can't-fire report (from the trigger tick)", static_cast<long long>(static_cast<int>(reinterpret_cast<uintptr_t>(a))));
    return g_origFiringFail(o, a, b, c);
}
uintptr_t FiringTriggerHook(void* o, void* a, void* b, void* c)
{
    TraceStage(2, "firing +0x1a0 (the trigger tick fired)", -999);
    return g_origFiringTrigger(o, a, b, c);
}
uintptr_t FiringShootHook(void* o, void* a, void* b, void* c)
{
    TraceStage(4, "firing +0x1b8 Shoot", -999);
    return g_origFiringShoot(o, a, b, c);
}

void InstallFiringTrace(uintptr_t item)
{
    const uintptr_t comp = item ? ResolveHandle(item + 0x190) : 0;
    if (!comp)
        return;
    const uintptr_t iface = comp + 0xA8, mine = reinterpret_cast<uintptr_t>(&g_firingVtCopy[1]);
    uintptr_t vt = 0;
    if (!Read(iface, &vt) || vt == mine)
        return;
    if (vt != Base() + 0x4A3D968)
    {
        static uintptr_t warned = 0;
        if (warned != vt)
        {
            warned = vt;
            BPVR_LOG("fire trace: the firing interface's vtable is GRB.exe+%llX, not GRB.exe+4A3D968: not tracing",
                     vt >= Base() ? static_cast<unsigned long long>(vt - Base()) : 0ull);
        }
        return;
    }
    if (!g_firingVtOrig)
    {
        uintptr_t copy[kFiringSlots + 1];
        if (!ReadBytes(vt - 8, copy, sizeof(copy)))
            return;
        g_origFiringFail = reinterpret_cast<Gen4Fn>(copy[1 + 0x190 / 8]);
        g_origFiringTrigger = reinterpret_cast<Gen4Fn>(copy[1 + 0x1a0 / 8]);
        g_origFiringShoot = reinterpret_cast<Gen4Fn>(copy[1 + 0x1b8 / 8]);
        copy[1 + 0x190 / 8] = reinterpret_cast<uintptr_t>(&FiringFailHook);
        copy[1 + 0x1a0 / 8] = reinterpret_cast<uintptr_t>(&FiringTriggerHook);
        copy[1 + 0x1b8 / 8] = reinterpret_cast<uintptr_t>(&FiringShootHook);
        memcpy(g_firingVtCopy, copy, sizeof(copy));
        g_firingVtOrig = vt;
    }
    if (WriteBytes(iface, &mine, sizeof(mine)))
        BPVR_LOG("fire trace: weapon %p's firing interface %p traced (+0x190, +0x1a0, +0x1b8)", reinterpret_cast<void*>(item), reinterpret_cast<void*>(iface));
}

// FIRE ACTION (2026-12-02; FUNCTION_MAP "The player's real fire path"). The trigger tick is called by a fire ACTION
// (classes GRB.exe+4A1AC88 / 48CF320 / 499B578 / 49BAA38 / 4A328E8: +0xE0 update GRB.exe+29CF440, +0xE8 run
// GRB.exe+2A0D1A0), whose update only runs it once its READY byte +0x130 (slot +0x168 = GRB.exe+29D35E0) is set; the
// trigger tick isn't called at all during the ~313 ms. The player's: a background scan for objects with those vtables
// whose +0xD8 handle (the weapon owner the run takes the weapons from) resolves to the player's weapon component or
// entity. Live 10:40 (flags per pull): without us the game sets +0x130 itself at ~172 ms (the shouldering's ready
// point; then +0x132 / +0x133 and the shot at 328-343 ms); setting +0x130 at the pull fired in 15-32 ms (user: "That is
// the fix for the 180 ms delay"). So FIRE READY AT THE PULL is always on in first person (settings::FirstPersonFeatures;
// no setting): +0x130 set from the VR trigger's pull until the shot (0.6 s at most).
constexpr uintptr_t kFireActionVts[] = {0x4A1AC88, 0x48CF320, 0x499B578, 0x49BAA38, 0x4A328E8};
std::atomic<bool> g_actionScanRunning{false};
std::mutex g_actionMutex;
std::vector<uintptr_t> g_fireActions; // the player's (under g_actionMutex)

void FireActionScanThread(uintptr_t comp, uintptr_t entity)
{
    std::vector<uint64_t> vts;
    for (uintptr_t v : kFireActionVts)
        vts.push_back(Base() + v);
    std::vector<uintptr_t> mine;
    int hits = 0;
    const unsigned long long start = GetTickCount64();
    ScanQwords(vts, [&](uintptr_t obj) {
        ++hits;
        uintptr_t vt = 0;
        Read(obj, &vt);
        const uintptr_t owner = ResolveHandle(obj + 0xD8);
        uint8_t f[8] = {};
        ReadBytes(obj + 0x130, f, sizeof(f));
        const bool ours = owner && (owner == comp || owner == entity);
        if (ours && mine.size() < 8)
        {
            mine.push_back(obj);
            BPVR_LOG("fire action scan: the player's fire action %p (vtable GRB.exe+%llX), flags +0x130.. %02X %02X %02X %02X %02X %02X %02X %02X",
                     reinterpret_cast<void*>(obj), static_cast<unsigned long long>(vt - Base()), f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]);
        }
    });
    BPVR_LOG("fire action scan: %d fire actions, %zu the player's (weapon component %p, entity %p; %llu ms)", hits, mine.size(),
             reinterpret_cast<void*>(comp), reinterpret_cast<void*>(entity), GetTickCount64() - start);
    {
        std::lock_guard<std::mutex> lock(g_actionMutex);
        g_fireActions = mine;
    }
    g_actionScanRunning.store(false);
}

void FireActionFrame(uintptr_t item, uintptr_t entity, uintptr_t comp)
{
    // (Re)scan when the weapon component changes.
    static uintptr_t lastComp = 0;
    if (comp && comp != lastComp && !g_actionScanRunning.exchange(true))
    {
        lastComp = comp;
        {
            std::lock_guard<std::mutex> lock(g_actionMutex);
            g_fireActions.clear();
        }
        std::thread(FireActionScanThread, comp, entity).detach();
    }
    std::vector<uintptr_t> acts;
    {
        std::lock_guard<std::mutex> lock(g_actionMutex);
        acts = g_fireActions;
    }
    static bool was = false, watching = false;
    static unsigned long long at = 0;
    static long long shots = 0;
    static int logs = 0, pulls = 0;
    vrinput::PadState p;
    const bool d = vrinput::GetPad(&p) && p.rightTrigger > 100;
    const unsigned long long now = GetTickCount64();
    if (d && !was && item)
    {
        watching = true;
        at = now;
        shots = g_shotsTotal.load();
        ++pulls;
    }
    was = d;
    if (!watching)
        return;
    const bool shot = g_shotsTotal.load() != shots;
    // FIRE READY AT THE PULL: the ready byte from the pull until the shot.
    if (settings::FirstPersonFeatures() && !shot && now - at < 600)
        for (uintptr_t a : acts)
        {
            uint8_t r = 0;
            if (Read(a + 0x130, &r) && !r)
                Write(a + 0x130, static_cast<uint8_t>(1));
        }
    if (shot || now - at > 1500)
    {
        if (logs++ < 20)
            BPVR_LOG("fire action: pull %d %s after %llu ms (%zu fire action%s%s)", pulls, shot ? "fired" : "no shot", now - at, acts.size(),
                     acts.size() == 1 ? "" : "s", settings::FirstPersonFeatures() ? ", ready at the pull" : "");
        watching = false;
    }
}

// TOGGLE WATCH (2026-12-02, user: "find mesh id's on weapons the same way you did for the body ... If we could figure
// out the ID for magazines we won't need a per weapon profile"; "build the mesh comparison and possibly look for other
// flags that flip on ADS to indicate high res toggle"). On every player / weapon change: the gun's mesh pieces (mesh
// component vtable GRB.exe+45E2BD0, resource id [[comp+0x38]+0x10] -- stable across launches for the body) are listed;
// then every frame the player entity and the gun entity (0x200 bytes), all their components (0x100; mesh pieces 0x60)
// are read. For 5 s every dword that changes is marked noisy and ignored; after that each change of a steady dword is
// logged (4 per dword, 600 in all) with the time and whether the game's ADS / the trigger / LT were on -- a game reload
// should hide the magazine piece (flags +0x58 bit 0x04) and ADS should flip whatever raises the detail.
struct WatchObj
{
    uintptr_t at = 0;
    uint32_t size = 0;
    std::string label;
    std::vector<uint32_t> last;
    std::vector<uint8_t> state; // 0 steady, 0xFF noisy, else changes logged
};

uint64_t MeshResourceId(uintptr_t comp)
{
    uintptr_t res = 0;
    uint64_t id = 0;
    return Read(comp + 0x38, &res) && res && Read(res + 0x10, &id) ? id : 0;
}

// (2026-12-03 12:2x build) Also watched: the player's animation GRAPH and animation COMPONENT (0x800 each) and every
// heap object their first 0x400 bytes point to (0x200 each), for the graph input that switches the ADS stance (live
// 12:03, ADS WATCH: the stance moves the animated root ~15 cm back and 8 cm down, which root mode 3 keeps); and the
// gun's weapon ITEM and firing component (0x800), for the ammo count (a dword stepping down with each [trigger] shot),
// so the reload can refill it without the game's reload (no HUD symbol, no sounds).
void ToggleWatchFrame(uintptr_t entity, uintptr_t gunEnt, uintptr_t gunItem, uintptr_t gunComp, uintptr_t graph, uintptr_t animComp)
{
    static uintptr_t lastEntity = 0, lastGun = 0, lastGraph = 0, lastAnimComp = 0;
    static std::vector<WatchObj> objs;
    static unsigned long long builtAt = 0;
    static int logged = 0;
    const unsigned long long now = GetTickCount64();
    const uintptr_t meshVt = Base() + 0x45E2BD0;
    if (entity != lastEntity || gunEnt != lastGun || graph != lastGraph || animComp != lastAnimComp)
    {
        lastEntity = entity;
        lastGun = gunEnt;
        lastGraph = graph;
        lastAnimComp = animComp;
        objs.clear();
        builtAt = now;
        auto addEntity = [&](const char* who, uintptr_t e) {
            uintptr_t comps = 0;
            unsigned short count = 0;
            if (!e)
                return;
            objs.push_back({e, 0x200, std::string(who) + " entity"});
            if (!Read(e + 0x90, &comps) || !comps || !Read(e + 0x9A, &count))
                return;
            int piece = 0;
            for (unsigned i = 0; i < count && i < 128; ++i)
            {
                uintptr_t c = 0, vt = 0;
                if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt < Base())
                    continue;
                char name[128];
                if (vt == meshVt)
                {
                    const uint64_t id = MeshResourceId(c);
                    uint32_t flags = 0;
                    Read(c + 0x58, &flags);
                    snprintf(name, sizeof(name), "%s mesh piece %d (resource id %llX)", who, piece, static_cast<unsigned long long>(id));
                    if (!strcmp(who, "gun"))
                        BPVR_LOG("toggle watch: gun %p mesh piece %d: component [%u] %p, resource id %016llX, flags %08X", reinterpret_cast<void*>(e),
                                 piece, i, reinterpret_cast<void*>(c), static_cast<unsigned long long>(id), flags);
                    ++piece;
                    objs.push_back({c, static_cast<uint32_t>(strcmp(who, "gun") ? 0x60 : 0x200), name}); // (the gun's whole: OPTIC GLASS WATCH)
                }
                else
                {
                    snprintf(name, sizeof(name), "%s component [%u] (vtable GRB.exe+%llX)", who, i, static_cast<unsigned long long>(vt - Base()));
                    objs.push_back({c, static_cast<uint32_t>(strcmp(who, "gun") ? 0x100 : 0x400), name});
                }
            }
            BPVR_LOG("toggle watch: %s entity %p, %u components, %d mesh pieces", who, reinterpret_cast<void*>(e), count, piece);
        };
        addEntity("player", entity);
        addEntity("gun", gunEnt);
        auto have = [&](uintptr_t p) {
            for (const WatchObj& o : objs)
                if (o.at == p)
                    return true;
            return false;
        };
        auto addDeep = [&](const char* who, uintptr_t obj) {
            if (!obj || have(obj))
                return;
            objs.push_back({obj, 0x800, who});
            uint64_t q[0x80] = {};
            if (!ReadBytes(obj, q, sizeof(q)))
                return;
            int added = 0;
            for (int k = 1; k < 0x80 && added < 48; ++k)
            {
                const uintptr_t p = static_cast<uintptr_t>(q[k]);
                if (p < 0x10000 || (p & 7) || (p >> 47) || (p >= Base() && p < Base() + 0x8000000) || have(p))
                    continue;
                uint64_t probe[0x40];
                if (!ReadBytes(p, probe, sizeof(probe)))
                    continue;
                char name[96];
                snprintf(name, sizeof(name), "%s +0x%03X -> %p", who, k * 8, reinterpret_cast<void*>(p));
                objs.push_back({p, 0x200, name});
                ++added;
            }
            BPVR_LOG("toggle watch: %s %p and %d objects it points to", who, reinterpret_cast<void*>(obj), added);
        };
        addDeep("player graph", graph);
        addDeep("player animation component", animComp);
        // OPTIC GLASS WATCH (2026-12-06, user: "I don't want full ADS, as it hides parts of the optic as a performance cull,
        // I just want to find the glass portion of ADS"). The gun's mesh pieces are read whole (0x200), its other
        // components to 0x400, and the heap objects each piece's first 0x200 bytes point to (0x200 each, 12 per piece --
        // their render objects / materials), all in the ADS event diff: what real ADS flips there, for the glass.
        {
            const size_t nObjs = objs.size();
            int pieces = 0, deep = 0;
            for (size_t j = 0; j < nObjs; ++j)
            {
                if (objs[j].label.compare(0, 14, "gun mesh piece") != 0)
                    continue;
                const uintptr_t c = objs[j].at;
                const std::string lab = objs[j].label;
                uint64_t q[0x40] = {};
                if (!ReadBytes(c, q, sizeof(q)))
                    continue;
                ++pieces;
                int added = 0;
                for (int k = 1; k < 0x40 && added < 12; ++k)
                {
                    const uintptr_t p = static_cast<uintptr_t>(q[k]);
                    if (p < 0x10000 || (p & 7) || (p >> 47) || (p >= Base() && p < Base() + 0x8000000) || have(p))
                        continue;
                    uint64_t probe[0x40];
                    if (!ReadBytes(p, probe, sizeof(probe)))
                        continue;
                    char name[160];
                    snprintf(name, sizeof(name), "%s +0x%03X -> %p", lab.c_str(), k * 8, reinterpret_cast<void*>(p));
                    objs.push_back({p, 0x200, name});
                    ++added;
                    ++deep;
                }
            }
            BPVR_LOG("optic glass watch: %d gun mesh pieces, %d objects they point to", pieces, deep);
        }
        if (gunItem && !have(gunItem))
            addDeep("gun item", gunItem); // (OPTIC GLASS WATCH: and the objects it points to)
        if (gunComp && !have(gunComp))
            addDeep("gun firing component", gunComp);
        for (WatchObj& o : objs)
        {
            o.last.assign(o.size / 4, 0);
            o.state.assign(o.size / 4, 0);
            ReadBytes(o.at, o.last.data(), o.size);
        }
        BPVR_LOG("toggle watch: %zu objects; learning what changes on its own for 5 s -- stand still, then ADS and reload", objs.size());
    }
    if (objs.empty())
        return;
    const bool learning = now - builtAt < 5000;
    uintptr_t ads = 0;
    if (entity)
        Read(entity + 0x148, &ads);
    vrinput::PadState pad;
    const bool havePad = vrinput::GetPad(&pad);
    const bool gameAdsNow = g_adsWant[0].load(std::memory_order_relaxed) == 1; // (the game's ADS; +0x148 never tagged one)
    const bool adsNow = ads || gameAdsNow || (havePad && pad.leftTrigger > 100) || AdsWanted();
    {
        static unsigned long long doneFor = 0;
        if (!learning && doneFor != builtAt)
        {
            doneFor = builtAt;
            BPVR_LOG("toggle watch: learning done (%.1f s after the build)", (now - builtAt) / 1000.0);
        }
    }
    std::vector<uint32_t> cur;
    for (WatchObj& o : objs)
    {
        cur.assign(o.size / 4, 0);
        if (!ReadBytes(o.at, cur.data(), o.size))
            continue;
        for (size_t k = 0; k < cur.size(); ++k)
        {
            if (cur[k] == o.last[k])
                continue;
            uint8_t& st = o.state[k];
            // (OPTIC GLASS WATCH, live 20:20:58: an ADS inside the 5 s marked the glass's dwords noisy -- changes during an
            // ADS / LT no longer count as noise; the gun's mesh objects log 40 changes per dword, not 4.)
            const bool gunMesh = o.label.compare(0, 4, "gun ") == 0; // (all the gun's objects, 2026-12-06 21:5x)
            if (learning)
            {
                if (!adsNow)
                    st = 0xFF;
            }
            else if (st != 0xFF && st < (gunMesh ? 40 : 4) && logged < 3000 && o.label.compare(0, 12, "player graph") != 0)
            {
                ++st;
                ++logged;
                float a, b;
                memcpy(&a, &o.last[k], 4);
                memcpy(&b, &cur[k], 4);
                BPVR_LOG("toggle watch +%.1f s: %s +0x%03zX: %08X -> %08X (%g -> %g)%s%s%s eye %.1f cm behind the muzzle, %.1f off the line",
                         (now - builtAt) / 1000.0, o.label.c_str(), k * 4, o.last[k],
                         cur[k], a, b, gameAdsNow ? " [game ADS]" : "", havePad && pad.rightTrigger > 100 ? " [trigger]" : "",
                         havePad && pad.leftTrigger > 100 ? " [LT]" : "", g_eyeBehindCm.load(), g_eyeOffCm.load());
            }
            o.last[k] = cur[k];
        }
    }
    // EVENT DIFF (2026-12-03 12:3x build; live 12:25 the per-change log above filled its 1500 lines from the graph in 9 s,
    // before any ADS). The graph's objects are no longer logged change by change; instead, around events:
    //  - ADS: R1 (~0.5 s before the LT press), R2 (the frame before), A1 / A2 (+0.7 / +1.1 s, LT held), B1 / B2 (+0.7 /
    //    +1.1 s after the release). A dword that is steady in each pair, equal before and after, and different in ADS
    //    counts for that press; logged: the ones every press so far agreed on (the ADS stance's input, and the rest of
    //    the ADS state).
    //  - SHOTS: at each trigger pull (RT edge), the frame before vs +0.25 s: a dword between 1 and 2000 that went down by
    //    1..10 counts; logged: the ones every pull agreed on (the ammo count).
    {
        using Snap = std::vector<std::vector<uint32_t>>;
        auto take = [&]() {
            Snap sn;
            sn.reserve(objs.size());
            for (const WatchObj& o : objs)
                sn.push_back(o.last);
            return sn;
        };
        static unsigned long long forBuild = 0;
        static Snap prev, ring[4], r1, r2, a1, a2, b1, s0;
        static unsigned long long ringT[4] = {}, nextRing = 0, t0 = 0, t1 = 0, shotAt = 0;
        static int ringAt = 0, phase = 0, presses = 0, pulls = 0, adsLogs = 0, shotLogs = 0;
        static bool ltWas = false, rtWas = false, shotPending = false;
        static std::map<uint64_t, int> adsScore, ammoScore;
        if (forBuild != builtAt)
        {
            forBuild = builtAt;
            prev.clear();
            for (auto& s : ring)
                s.clear();
            phase = presses = pulls = 0;
            shotPending = false;
            adsScore.clear();
            ammoScore.clear();
        }
        const bool lt = (havePad && pad.leftTrigger > 100) || (AdsWanted() && !settings::kShooterStance); // (the game's real ADS: the Shooter Stance's lined-up sights aren't)
        const bool rt = havePad && pad.rightTrigger > 100;
        const bool ltEdge = lt && !ltWas, rtEdge = rt && !rtWas;
        ltWas = lt;
        rtWas = rt;
        auto isMesh = [&](size_t i) { return objs[i].label.compare(0, 17, "player mesh piece") == 0; }; // (the gun's are in: OPTIC GLASS WATCH)
        auto value = [](const Snap& s, size_t i, size_t k) { return i < s.size() && k < s[i].size() ? s[i][k] : 0u; };
        if (!learning && !prev.empty())
        {
            // --- ADS ---
            if (phase == 0 && ltEdge)
            {
                int best = -1;
                for (int j = 0; j < 4; ++j)
                    if (!ring[j].empty() && now - ringT[j] >= 400 && (best < 0 || ringT[j] > ringT[best]))
                        best = j;
                if (best >= 0)
                {
                    r1 = ring[best];
                    r2 = prev;
                    t0 = now;
                    phase = 1;
                }
            }
            else if (phase == 1 || phase == 2)
            {
                if (!lt)
                {
                    phase = 0;
                    BPVR_LOG("event diff: ADS press released after %llu ms -- hold LT at least 1.2 s", now - t0);
                }
                else if (phase == 1 && now - t0 >= 700)
                {
                    a1 = take();
                    phase = 2;
                }
                else if (phase == 2 && now - t0 >= 1100)
                {
                    a2 = take();
                    phase = 3;
                }
            }
            else if (phase == 3 && !lt)
            {
                t1 = now;
                phase = 4;
            }
            else if (phase == 4 || phase == 5)
            {
                if (lt)
                    phase = 0;
                else if (phase == 4 && now - t1 >= 700)
                {
                    b1 = take();
                    phase = 5;
                }
                else if (phase == 5 && now - t1 >= 1100)
                {
                    const Snap b2 = take();
                    phase = 0;
                    ++presses;
                    int found = 0;
                    for (size_t i = 0; i < objs.size(); ++i)
                    {
                        if (isMesh(i))
                            continue;
                        const size_t nk = objs[i].size / 4;
                        for (size_t k = 0; k < nk; ++k)
                        {
                            const uint32_t vr1 = value(r1, i, k), vr2 = value(r2, i, k), va1 = value(a1, i, k), va2 = value(a2, i, k),
                                           vb1 = value(b1, i, k), vb2 = value(b2, i, k);
                            if (vr1 == vr2 && va1 == va2 && vb1 == vb2 && vr1 == vb1 && vr1 != va1)
                            {
                                ++adsScore[(static_cast<uint64_t>(i) << 32) | k];
                                ++found;
                            }
                        }
                    }
                    int all = 0;
                    for (const auto& [key, sc] : adsScore)
                        if (sc == presses)
                            ++all;
                    BPVR_LOG("event diff: ADS press %d: %d dwords flip with ADS this time, %d on every press so far", presses, found, all);
                    int shown = 0;
                    for (const auto& [key, sc] : adsScore)
                    {
                        if (sc != presses || shown >= 60 || adsLogs >= 400)
                            continue;
                        const size_t i = static_cast<size_t>(key >> 32), k = static_cast<size_t>(key & 0xFFFFFFFF);
                        const uint32_t from = value(r1, i, k), to = value(a1, i, k);
                        float ff, ft;
                        memcpy(&ff, &from, 4);
                        memcpy(&ft, &to, 4);
                        BPVR_LOG("event diff: ADS %d: %s +0x%03zX: %08X -> %08X (%g -> %g)", presses, objs[i].label.c_str(), k * 4, from, to, ff, ft);
                        ++shown;
                        ++adsLogs;
                    }
                }
            }
            // --- SHOTS (ammo) ---
            if (!shotPending && rtEdge)
            {
                s0 = prev;
                shotAt = now;
                shotPending = true;
            }
            else if (shotPending && now - shotAt >= 250)
            {
                shotPending = false;
                const Snap s1 = take();
                ++pulls;
                for (size_t i = 0; i < objs.size(); ++i)
                {
                    if (isMesh(i))
                        continue;
                    const size_t nk = objs[i].size / 4;
                    for (size_t k = 0; k < nk; ++k)
                    {
                        const int32_t v0 = static_cast<int32_t>(value(s0, i, k)), v1 = static_cast<int32_t>(value(s1, i, k));
                        if (v0 >= 1 && v0 <= 2000 && v0 - v1 >= 1 && v0 - v1 <= 10)
                            ++ammoScore[(static_cast<uint64_t>(i) << 32) | k];
                    }
                }
                int all = 0;
                for (const auto& [key, sc] : ammoScore)
                    if (sc == pulls)
                        ++all;
                BPVR_LOG("event diff: trigger pull %d: %d dwords stepped down on every pull so far", pulls, all);
                if (pulls >= 2)
                {
                    int shown = 0;
                    for (const auto& [key, sc] : ammoScore)
                    {
                        if (sc != pulls || shown >= 25 || shotLogs >= 200)
                            continue;
                        const size_t i = static_cast<size_t>(key >> 32), k = static_cast<size_t>(key & 0xFFFFFFFF);
                        BPVR_LOG("event diff: shots %d: %s (at %p) +0x%03zX: %d -> %d", pulls, objs[i].label.c_str(), reinterpret_cast<void*>(objs[i].at), k * 4,
                                 static_cast<int32_t>(value(s0, i, k)), static_cast<int32_t>(value(s1, i, k)));
                        ++shown;
                        ++shotLogs;
                    }
                }
            }
        }
        if (now >= nextRing)
        {
            nextRing = now + 250;
            ring[ringAt] = take();
            ringT[ringAt] = now;
            ringAt = (ringAt + 1) % 4;
        }
        prev = take();
    }
}
// NVG STATE SEARCH (2026-12-10 night; user: "look for the actual code that triggers the nvg change"). No debugger under
// Denuvo, so in two steps, driven by nvg.cpp's held-back d-pad right (stage 1: 0.5 s the game hasn't seen the press,
// stage 2: 1.5 s after it's let through):
//  1. MEMORY DIFF: the player entity (0x400), its components (0x400) and the heap objects each component's first 0x200
//     bytes point to (0x200, 16 per component) are read at the start and the end of stage 1 and at +1.0 / +1.4 s of
//     stage 2. A dword steady in both pairs that differs across the press is logged; one that flips back to the previous
//     press's value on the next press is the toggle's state ("FLIPS BACK").
//  2. WRITE WATCH: the best candidate's page is guard-watched (PAGE_GUARD + one single step, the HUD watch's way) from
//     the end of stage 1 to the end of stage 2 of the next press: each instruction writing that dword is logged with the
//     value it wrote and the GRB.exe addresses on its stack -- the game code that toggles night vision.
std::atomic<uintptr_t> g_sideAddr{0}; // (SHOULDER SIDE FLAG below)

namespace nvgsearch {
struct Obj
{
    uintptr_t at = 0;
    uint32_t size = 0;
    std::string label;
};
struct Cand
{
    uintptr_t addr = 0;
    uint32_t before = 0, after = 0;
    std::string where;
};
std::vector<Obj> g_objs;
std::vector<std::vector<uint32_t>> g_snap[4];
std::vector<Cand> g_prev;
uintptr_t g_armAddr = 0;
std::string g_armWhere;
uintptr_t g_armBase = 0, g_armEnd = 0;
bool g_fixedTarget = false;

constexpr int kHits = 8;
struct Hit
{
    uintptr_t rip = 0;
    long count = 0;
    uintptr_t where = 0; // (the first write's address)
    uint32_t wrote = 0;
    bool haveWrote = false;
    uintptr_t stack[96] = {};
    DWORD thread = 0;
};
std::atomic<uintptr_t> g_wAddr{0}, g_wEnd{0}, g_wPage{0};
DWORD g_wProtect = 0;
std::atomic<bool> g_wActive{false};
std::atomic<long> g_wPageHits{0};
std::atomic<int> g_nHits{0};
Hit g_hits[kHits];
thread_local bool t_rearm = false;
thread_local int t_pending = -1;
bool g_vehOn = false;

LONG CALLBACK Veh(EXCEPTION_POINTERS* info)
{
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    CONTEXT* c = info->ContextRecord;
    if (code == STATUS_SINGLE_STEP && t_rearm)
    {
        t_rearm = false;
        c->EFlags &= ~0x100u;
        if (t_pending >= 0)
        {
            Hit& h = g_hits[t_pending];
            if (!h.haveWrote)
            {
                ReadBytes(h.where & ~3ull, &h.wrote, sizeof(h.wrote));
                h.haveWrote = true;
            }
            t_pending = -1;
        }
        if (g_wActive.load())
        {
            DWORD old = 0;
            VirtualProtect(reinterpret_cast<void*>(g_wPage.load()), 0x1000, g_wProtect | PAGE_GUARD, &old);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != STATUS_GUARD_PAGE_VIOLATION || info->ExceptionRecord->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t page = g_wPage.load();
    const uintptr_t at = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
    if (!page || (at & ~0xFFFull) != page)
        return EXCEPTION_CONTINUE_SEARCH;
    g_wPageHits.fetch_add(1);
    const uintptr_t addr = g_wAddr.load();
    if (info->ExceptionRecord->ExceptionInformation[0] == 1 && at + 8 > addr && at < g_wEnd.load())
    {
        const uintptr_t rip = static_cast<uintptr_t>(c->Rip);
        // (2026-12-11) Distinct by the instruction AND the qword at RSP: a small setter (GRB.exe+2A1E0C0) is one
        // instruction for all its 22 callers; its return address tells them apart.
        uintptr_t top = 0;
        ReadBytes(c->Rsp, &top, sizeof(top));
        const int n = g_nHits.load();
        int found = -1;
        for (int i = 0; i < n; ++i)
            if (g_hits[i].rip == rip && g_hits[i].stack[0] == top)
                found = i;
        if (found >= 0)
            ++g_hits[found].count;
        else if (n < kHits)
        {
            Hit& h = g_hits[n];
            h.rip = rip;
            h.count = 1;
            h.haveWrote = false;
            h.where = at;
            h.thread = GetCurrentThreadId();
            memset(h.stack, 0, sizeof(h.stack));
            ReadBytes(c->Rsp, h.stack, sizeof(h.stack));
            g_nHits.store(n + 1);
            t_pending = n;
        }
    }
    t_rearm = true;
    c->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool WatchStart(uintptr_t addr, uintptr_t end = 0)
{
    if (!g_vehOn)
    {
        AddVectoredExceptionHandler(1, Veh);
        g_vehOn = true;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    const uintptr_t page = addr & ~0xFFFull;
    if (!VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
        return false;
    g_nHits.store(0);
    g_wPageHits.store(0);
    g_wProtect = mbi.Protect;
    g_wAddr.store(addr);
    g_wEnd.store(end ? end : addr + 4);
    g_wPage.store(page);
    g_wActive.store(true);
    DWORD old = 0;
    return VirtualProtect(reinterpret_cast<void*>(page), 0x1000, g_wProtect | PAGE_GUARD, &old) != 0;
}

void WatchStop()
{
    if (!g_wActive.exchange(false))
        return;
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void*>(g_wPage.load()), 0x1000, g_wProtect, &old);
}

void WatchReport()
{
    const int n = g_nHits.load();
    BPVR_LOG("button write watch: %s (%p): %ld guard hits on its page, %d instruction(s) wrote it", g_armWhere.c_str(),
             reinterpret_cast<void*>(g_wAddr.load()), g_wPageHits.load(), n);
    const uintptr_t lo = Base(), hi = Base() + 0x8000000;
    for (int i = 0; i < n; ++i)
    {
        const Hit& h = g_hits[i];
        char frames[900] = {};
        size_t len = 0;
        int shown = 0;
        for (int k = 0; k < 96 && shown < 20 && len < sizeof(frames) - 24; ++k)
            if (h.stack[k] >= lo && h.stack[k] < hi)
            {
                len += static_cast<size_t>(snprintf(frames + len, sizeof(frames) - len, " +%llX@%X",
                                                    static_cast<unsigned long long>(h.stack[k] - lo), k * 8));
                ++shown;
            }
        BPVR_LOG("button write watch: GRB.exe+%llX wrote it %ld time(s) (first write: +0x%llX = %08X%s, thread %lu); GRB.exe values on its stack (+offset@rsp+):%s",
                 static_cast<unsigned long long>(h.rip >= lo && h.rip < hi ? h.rip - lo : h.rip), h.count,
                 static_cast<unsigned long long>(h.where - (g_armBase ? g_armBase : (g_wAddr.load() & ~0xFFFull))), h.wrote, h.haveWrote ? "" : " unread",
                 h.thread, frames);
    }
}

// (2026-12-10 night: the NVG cycles on -> heat -> IR -> off (user), so the state is a 4-value chain, not a flip; nothing in
// the player's objects chained. Also read now: GRB.exe's writable globals (.arch, RVA 0x5083000, 12.5 MB, and .sbss,
// RVA 0x6151000) -- a global found there is a fixed GRB.exe address whose code references Ghidra can list.)
std::unordered_map<uintptr_t, std::vector<std::array<uint32_t, 3>>> g_history; // addr -> {press, before, after}

void Build(uintptr_t entity)
{
    g_objs.clear();
    std::unordered_set<uintptr_t> have;
    auto add = [&](uintptr_t p, uint32_t size, std::string label) {
        if (p < 0x10000 || (p & 7) || (p >> 47) || (p >= Base() && p < Base() + 0x8000000) || have.count(p))
            return false;
        uint64_t probe[2];
        if (!ReadBytes(p, probe, sizeof(probe)) || !ReadBytes(p + size - 16, probe, sizeof(probe)))
            return false;
        have.insert(p);
        g_objs.push_back({p, size, std::move(label)});
        return true;
    };
    // Globals: every committed writable run in .arch and .sbss.
    const uintptr_t ranges[2][2] = {{Base() + 0x5083000, Base() + 0x5D09000}, {Base() + 0x6151000, Base() + 0x6192000}};
    for (const auto& rg : ranges)
        for (uintptr_t p = rg[0]; p < rg[1];)
        {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof(mbi)))
                break;
            const uintptr_t end = std::min<uintptr_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize, rg[1]);
            if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)) &&
                !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
                g_objs.push_back({p, static_cast<uint32_t>(end - p), "global"});
            p = end;
        }
    // (2026-12-11; user: "only the first mode is in the left eye only, the IR is in both eyes") The eye views and their
    // scene renderers: night vision drawn for the main view only means something in the main view's render data
    // differs from the second's while it's on -- "MAIN ONLY" in Compare.
    {
        uintptr_t mv = 0, sv = 0;
        if (stereo::Views(&mv, &sv))
        {
            uintptr_t msr = 0, ssr = 0;
            Read(mv + 0xA40, &msr);
            Read(sv + 0xA40, &ssr);
            add(mv, 0x3000, "main view");
            add(sv, 0x3000, "second view");
            add(msr, 0x8000, "main scene renderer");
            add(ssr, 0x8000, "second scene renderer");
        }
    }
    if (!entity)
        return;
    add(entity, 0x400, "player entity");
    uintptr_t comps = 0;
    unsigned short count = 0;
    if (!Read(entity + 0x90, &comps) || !comps || !Read(entity + 0x9A, &count))
        return;
    for (unsigned i = 0; i < count && i < 128; ++i)
    {
        uintptr_t c = 0, vt = 0;
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c)
            continue;
        Read(c, &vt);
        char label[96];
        snprintf(label, sizeof(label), "player component [%u] (vtable GRB.exe+%llX)", i,
                 static_cast<unsigned long long>(vt >= Base() ? vt - Base() : 0));
        if (!add(c, 0x400, label))
            continue;
        uint64_t q[0x40] = {};
        if (!ReadBytes(c, q, sizeof(q)))
            continue;
        int added = 0;
        for (int k = 1; k < 0x40 && added < 16; ++k)
        {
            char sub[128];
            snprintf(sub, sizeof(sub), "component [%u] +0x%03X ->", i, k * 8);
            if (add(static_cast<uintptr_t>(q[k]), 0x200, sub))
                ++added;
        }
    }
}

void Snap(int i)
{
    g_snap[i].resize(g_objs.size());
    for (size_t j = 0; j < g_objs.size(); ++j)
    {
        g_snap[i][j].assign(g_objs[j].size / 4, 0xCDCDCDCDu);
        ReadBytes(g_objs[j].at, g_snap[i][j].data(), g_objs[j].size);
    }
}

std::string Where(size_t j, size_t k)
{
    char where[160];
    if (g_objs[j].label == "global")
        snprintf(where, sizeof(where), "global GRB.exe+%llX", static_cast<unsigned long long>(g_objs[j].at + k * 4 - Base()));
    else
        snprintf(where, sizeof(where), "%s %p +0x%03zX", g_objs[j].label.c_str(), reinterpret_cast<void*>(g_objs[j].at), k * 4);
    return where;
}

void Compare(unsigned press)
{
    std::vector<Cand> cands;
    size_t globals = 0, bytes = 0;
    for (size_t j = 0; j < g_objs.size(); ++j)
    {
        bytes += g_objs[j].size;
        for (size_t k = 0; k < g_objs[j].size / 4; ++k)
        {
            const uint32_t a = g_snap[0][j][k], b = g_snap[1][j][k], c = g_snap[2][j][k], d = g_snap[3][j][k];
            if (a == b && c == d && b != c)
            {
                cands.push_back({g_objs[j].at + k * 4, b, c, Where(j, k)});
                if (g_objs[j].label == "global")
                    ++globals;
            }
        }
    }
    BPVR_LOG("button search: press %u, %zu KB read, %zu dword(s) steady before and after but changed (%zu globals)", press, bytes / 1024,
             cands.size(), globals);
    // MAIN ONLY: a dword of the main view (or its scene renderer) that the press changed, while the second's same offset
    // matched the main's before the press and doesn't after -- what night vision sets on the main view alone.
    {
        auto find = [&](const char* label) -> int {
            for (size_t j = 0; j < g_objs.size(); ++j)
                if (g_objs[j].label == label)
                    return static_cast<int>(j);
            return -1;
        };
        const char* pairs[2][2] = {{"main view", "second view"}, {"main scene renderer", "second scene renderer"}};
        int mainOnly = 0;
        for (const auto& pr : pairs)
        {
            const int m = find(pr[0]), s = find(pr[1]);
            if (m < 0 || s < 0)
                continue;
            for (size_t k = 0; k < g_objs[m].size / 4; ++k)
            {
                const uint32_t m1 = g_snap[1][m][k], m2 = g_snap[2][m][k], m3 = g_snap[3][m][k];
                const uint32_t s1 = g_snap[1][s][k], s3 = g_snap[3][s][k];
                if (m1 != m2 && m2 == m3 && g_snap[0][m][k] == m1 && m1 == s1 && m3 != s3 && mainOnly < 40)
                {
                    ++mainOnly;
                    BPVR_LOG("button search:   MAIN ONLY: %s +0x%04zX: %08X -> %08X (second view's: %08X -> %08X)", pr[0], k * 4, m1, m3, s1, s3);
                }
            }
        }
        BPVR_LOG("button search: %d main-only change(s)", mainOnly);
    }
    // CHAINS: a dword whose value before this press is the one after the last press, for 3+ presses in a row, with at
    // most 4 values -- the vision mode stepping on -> heat -> IR -> off.
    uintptr_t arm = 0;
    std::string armWhere;
    int chains = 0, shown = 0;
    for (const Cand& c : cands)
    {
        auto& h = g_history[c.addr];
        h.push_back({press, c.before, c.after});
        if (h.size() > 8)
            h.erase(h.begin());
        int run = 1;
        for (size_t i = h.size() - 1; i > 0; --i)
        {
            if (h[i][0] != h[i - 1][0] + 1 || h[i][1] != h[i - 1][2])
                break;
            ++run;
        }
        std::unordered_set<uint32_t> values;
        for (size_t i = h.size() - run; i < h.size(); ++i)
        {
            values.insert(h[i][1]);
            values.insert(h[i][2]);
        }
        if (run >= 3 && values.size() <= 4)
        {
            char seq[160];
            size_t len = 0;
            for (size_t i = h.size() - run; i < h.size() && len < sizeof(seq) - 20; ++i)
                len += static_cast<size_t>(snprintf(seq + len, sizeof(seq) - len, "%s%X", i == h.size() - run ? "" : " -> ", h[i][1]));
            snprintf(seq + len, sizeof(seq) - len, " -> %X", h.back()[2]);
            BPVR_LOG("button search:   CHAIN over %d presses: %s: %s", run, c.where.c_str(), seq);
            ++chains;
            if (!arm || (c.where.compare(0, 6, "global") == 0 && armWhere.compare(0, 6, "global") != 0))
            {
                arm = c.addr;
                armWhere = c.where;
            }
        }
        else if (shown < 40 && c.before <= 0xFFFF && c.after <= 0xFFFF)
        {
            ++shown;
            BPVR_LOG("button search:   %s: %08X -> %08X", c.where.c_str(), c.before, c.after);
        }
    }
    g_prev = cands;
    // (2026-12-11 RB trace, presses 2 / 3: global GRB.exe+5A306E8 went 1 -> 2 -> 1 -- the shoulder side candidate; watched
    // on RB presses when no chain shows.)
    if (!arm && settings::kTraceButton == 2)
    {
        arm = 0; // (the shoulder side has its own watch now: SideFlagFrame)
        armWhere = "shoulder side flag (component [66] +0x58 -> +0x80)";
    }
    g_armAddr = arm;
    g_armWhere = armWhere;
    g_armBase = 0;
    g_armEnd = 0;
    BPVR_LOG("button search: %d chain(s)%s%s", chains, arm ? "; the next press guard-watches " : "", arm ? armWhere.c_str() : "");
}
} // namespace nvgsearch

// SHOULDER SIDE (2026-12-11). The side is the player controller state's +0x18DC (1 = left), reached as gun item +0x238
// -> handle -> delegate -> player handler (vtable GRB.exe+4A2D570) +0x8 -> controller (IsA 0xB8682FDB) +0xC0 -> state.
// GRB.exe+35405D0 syncs it every frame into the side flag (component +0x58 object's byte +0x82, via vtable +0x6B0 / +0x790)
// -- live 09:44: written by GRB.exe+36EAAEE from GRB.exe+35405D0. Three setters write +0x18DC, each then notifying
// GRB.exe+2A3BC60(state, 1 / 2, state+0x1904, 1): A GRB.exe+35F3480 (= the stored +0x18E0), B GRB.exe+35FBD00 (= a value),
// C GRB.exe+3603EE0 (toggle). User: keep RB's swap (left-hand grip), stop the automatic ones (cover). Each change of
// +0x18DC is logged with whether RB was pressed in the 1.5 s before; with settings::kWatchShoulderSide its page is
// guard-watched (its own handler) and every distinct writer -- instruction and return address -- is logged once with
// the value and its stack: the setter and the caller cover goes through.
std::atomic<unsigned long long> g_rbPressMs{0};
void NoteRbPress() { g_rbPressMs.store(GetTickCount64()); }

namespace sidewatch {
constexpr int kHits = 16;
struct Hit
{
    uintptr_t rip = 0, ret = 0;
    uint32_t wrote = 0;
    bool haveWrote = false, logged = false;
    uintptr_t stack[64] = {};
    unsigned long long ms = 0;
};
std::atomic<uintptr_t> g_addr{0}, g_page{0};
DWORD g_protect = 0;
std::atomic<bool> g_active{false};
std::atomic<int> g_n{0};
Hit g_hits[kHits];
thread_local bool t_rearm = false;
thread_local int t_pending = -1;

LONG CALLBACK Veh(EXCEPTION_POINTERS* info)
{
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    CONTEXT* c = info->ContextRecord;
    if (code == STATUS_SINGLE_STEP && t_rearm)
    {
        t_rearm = false;
        c->EFlags &= ~0x100u;
        if (t_pending >= 0)
        {
            Hit& h = g_hits[t_pending];
            ReadBytes(g_addr.load(), &h.wrote, sizeof(h.wrote));
            h.haveWrote = true;
            t_pending = -1;
        }
        if (g_active.load())
        {
            DWORD old = 0;
            VirtualProtect(reinterpret_cast<void*>(g_page.load()), 0x1000, g_protect | PAGE_GUARD, &old);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != STATUS_GUARD_PAGE_VIOLATION || info->ExceptionRecord->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t page = g_page.load();
    const uintptr_t at = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
    if (!page || (at & ~0xFFFull) != page)
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t addr = g_addr.load();
    // BLOCK AUTOMATIC SHOULDER SWAPS: setter B's write (GRB.exe+35FBD11 `MOV [RCX+0x18DC],EDX`, after PUSH RDI / SUB
    // RSP,0x20) resumes at its own epilogue GRB.exe+35FBD4C (ADD RSP,0x20 / POP RDI / RET) -- the path B takes when the
    // side is already the one asked for, same stack: no write, no notifications. Live 10:03: cover's four swaps were all
    // B from GRB.exe+34E9CE8; RB's were the toggle C (GRB.exe+3603F07, from GRB.exe+353B560).
    if (info->ExceptionRecord->ExceptionInformation[0] == 1 && at == addr && c->Rip == Base() + 0x35FBD11 && settings::kBlockAutoShoulder &&
        (settings::kFirstPerson || settings::kHeadBoneView) && settings::FirstPersonFeatures())
    {
        c->Rip = Base() + 0x35FBD4C;
        ++settings::gAutoShoulderBlocked;
        t_rearm = true;
        c->EFlags |= 0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // (Live 10:11: with B blocked, LEAVING cover swapped -- the cover logic GRB.exe+34E9AE0 undoes its side on exit with
    // the toggle C (GRB.exe+34E9E8B -> returns +34E9E90) or the restore A (GRB.exe+34E9E92 -> returns +34E9E97). Both are
    // blocked when called from there; RB's C comes from GRB.exe+353B560 and is left alone.)
    if (info->ExceptionRecord->ExceptionInformation[0] == 1 && at == addr && settings::kBlockAutoShoulder && (settings::kFirstPerson || settings::kHeadBoneView) &&
        settings::FirstPersonFeatures())
    {
        uintptr_t ret = 0;
        ReadBytes(c->Rsp + 0x28, &ret, sizeof(ret));
        // C's write GRB.exe+3603F07 (after MOV [RSP+8],RBX / PUSH RDI / SUB RSP,0x20; RBX unchanged, RDI = this): return
        // to the caller as C's own exit would -- RDI popped, the frame dropped.
        if (c->Rip == Base() + 0x3603F07 && ret == Base() + 0x34E9E90)
        {
            uintptr_t rdi = 0;
            ReadBytes(c->Rsp + 0x20, &rdi, sizeof(rdi));
            c->Rdi = rdi;
            c->Rsp += 0x30;
            c->Rip = ret;
            ++settings::gAutoShoulderBlocked;
            t_rearm = true;
            c->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        // A's write GRB.exe+35F34A6 (after PUSH RDI / SUB RSP,0x20, RBX saved): its own epilogue GRB.exe+35F34D2 (ADD
        // RSP,0x20 / POP RDI / RET), the "already that side" path.
        if (c->Rip == Base() + 0x35F34A6 && ret == Base() + 0x34E9E97)
        {
            c->Rip = Base() + 0x35F34D2;
            ++settings::gAutoShoulderBlocked;
            t_rearm = true;
            c->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (info->ExceptionRecord->ExceptionInformation[0] == 1 && at + 8 > addr && at < addr + 4)
    {
        const uintptr_t rip = static_cast<uintptr_t>(c->Rip);
        uintptr_t ret = 0;
        ReadBytes(c->Rsp, &ret, sizeof(ret));
        const int n = g_n.load();
        bool known = false;
        for (int i = 0; i < n; ++i)
            known |= g_hits[i].rip == rip && g_hits[i].ret == ret;
        if (!known && n < kHits)
        {
            Hit& h = g_hits[n];
            h.rip = rip;
            h.ret = ret;
            h.ms = GetTickCount64();
            ReadBytes(c->Rsp, h.stack, sizeof(h.stack));
            g_n.store(n + 1);
            t_pending = n;
        }
    }
    t_rearm = true;
    c->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void Watch(uintptr_t addr)
{
    static bool installed = false;
    if (!installed)
    {
        AddVectoredExceptionHandler(1, Veh);
        installed = true;
    }
    const uintptr_t page = addr & ~0xFFFull;
    if (g_active.load() && g_addr.load() == addr)
        return;
    if (g_active.exchange(false))
    {
        DWORD old = 0;
        VirtualProtect(reinterpret_cast<void*>(g_page.load()), 0x1000, g_protect, &old);
    }
    if (!addr)
        return;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
        return;
    g_protect = mbi.Protect;
    g_addr.store(addr);
    g_page.store(page);
    g_active.store(true);
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void*>(page), 0x1000, g_protect | PAGE_GUARD, &old);
    BPVR_LOG("shoulder side watch: guarding %p (controller state +0x18DC)", reinterpret_cast<void*>(addr));
}

void Report()
{
    const uintptr_t lo = Base(), hi = Base() + 0x8000000;
    const int n = g_n.load();
    for (int i = 0; i < n; ++i)
    {
        Hit& h = g_hits[i];
        if (h.logged || !h.haveWrote)
            continue;
        h.logged = true;
        char frames[700] = {};
        size_t len = 0;
        int shown = 0;
        for (int k = 0; k < 64 && shown < 16 && len < sizeof(frames) - 24; ++k)
            if (h.stack[k] >= lo && h.stack[k] < hi)
            {
                len += static_cast<size_t>(snprintf(frames + len, sizeof(frames) - len, " +%llX@%X", static_cast<unsigned long long>(h.stack[k] - lo), k * 8));
                ++shown;
            }
        const unsigned long long rb = g_rbPressMs.load();
        BPVR_LOG("shoulder side watch: new writer GRB.exe+%llX (returns to GRB.exe+%llX) wrote %u%s; stack:%s",
                 static_cast<unsigned long long>(h.rip >= lo && h.rip < hi ? h.rip - lo : h.rip),
                 static_cast<unsigned long long>(h.ret >= lo && h.ret < hi ? h.ret - lo : h.ret), h.wrote,
                 rb && h.ms >= rb && h.ms - rb < 1500 ? " (RB pressed just before)" : " (no RB press: automatic)", frames);
    }
}
} // namespace sidewatch

void SideFlagFrame(uintptr_t gunItem)
{
    static uintptr_t state = 0;
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (now >= next)
    {
        next = now + 1000;
        uintptr_t handle = 0, delegate = 0, handler = 0, vt = 0, ctrl = 0, st = 0;
        if (gunItem && Read(gunItem + 0x238, &handle) && handle && Read(handle, &delegate) && delegate && Read(delegate, &handler) && handler &&
            Read(handler, &vt) && vt == Base() + 0x4A2D570 && Read(handler + 0x8, &ctrl) && ctrl && Read(ctrl + 0xC0, &st) && st)
        {
            if (st != state)
            {
                uint32_t v = 0, pref = 0;
                Read(st + 0x18DC, &v);
                Read(st + 0x18E0, &pref);
                BPVR_LOG("shoulder side: controller %p state %p: side +0x18DC = %u, stored +0x18E0 = %u", reinterpret_cast<void*>(ctrl),
                         reinterpret_cast<void*>(st), v, pref);
                state = st;
            }
        }
    }
    if (!state)
        return;
    sidewatch::Watch(settings::kWatchShoulderSide || settings::kBlockAutoShoulder ? state + 0x18DC : 0); // (the block needs the guard)
    {
        static long long lastBlocked = 0;
        const long long b = settings::gAutoShoulderBlocked;
        static unsigned long long lastBlockLog = 0;
        if (b != lastBlocked && GetTickCount64() - lastBlockLog >= 1000) // (B is asked every frame in cover: once a second)
        {
            BPVR_LOG("shoulder side: automatic swap blocked (%lld so far)", b);
            lastBlockLog = GetTickCount64();
            lastBlocked = b;
        }
    }
    sidewatch::Report();
    static uint32_t last = 0xFFFFFFFF;
    uint32_t v = 0;
    if (Read(state + 0x18DC, &v) && v != last)
    {
        if (last != 0xFFFFFFFF)
        {
            const unsigned long long rb = g_rbPressMs.load();
            BPVR_LOG("shoulder side: %u -> %u (%s)%s", last, v, v == 1 ? "left" : "right", rb && now - rb < 1500 ? " after an RB press" : " AUTOMATIC (no RB press)");
        }
        last = v;
    }
}


void NvgStateSearchFrame(uintptr_t entity)
{
    using namespace nvgsearch;
    static unsigned lastPress = 0;
    static int step = 0;
    const int stage = nvg::TraceStage();
    const unsigned long long ms = nvg::TraceStageMs();
    const unsigned press = nvg::TracePresses();
    if (stage == 1 && press != lastPress)
    {
        lastPress = press;
        Build(entity);
        // (The "vision component" target of 20:06, vtable GRB.exe+4967E20 +0x110, was not the NVG state: removed.)
        g_fixedTarget = false;
        Snap(0);
        step = 1;
        return;
    }
    if (step == 1 && (stage == 2 || (stage == 1 && ms >= 400)))
    {
        Snap(1);
        step = 2;
        if (g_armAddr)
        {
            const bool ok = WatchStart(g_armAddr, g_armEnd);
            BPVR_LOG("button write watch: %s %s", g_armWhere.c_str(), ok ? "guarded (until the press is over)" : "NOT guarded (page not writable)");
        }
    }
    if (step == 2 && stage == 2 && ms >= 2500) // (2026-12-11: 2.5 / 3.0 s, after the goggles' hand animation)
    {
        Snap(2);
        step = 3;
    }
    if (step == 3 && stage == 2 && ms >= 3000)
    {
        Snap(3);
        if (g_wActive.load())
        {
            WatchStop();
            WatchReport();
        }
        Compare(press);
        step = 0;
    }
    if (stage == 0 && step != 0)
    {
        WatchStop();
        step = 0;
    }
}



// RELOAD ACTION WATCH (2026-12-02, user: magazine in the hand from the pull, the game's drop only on release, a new
// magazine from the pouch whose insert starts the real reload -- bolt lock / charging handle later; FUNCTION_MAP
// "RELOAD TRACE result"). The reload action (vtables GRB.exe+484E0F8 / +4A38CA8, update slot +0xC0 = GRB.exe+22FDB90)
// runs the magazine drop step GRB.exe+22D4AB0: +0x154 the attachment slot (8 = done), +0x15c armed, +0x15e drop
// phase, +0x120 owner handle, +0x128 drop data, +0x130 the magazine's BONE REFERENCE (+0 an animated owner's handle,
// +8 a dword, +0xC the bone index, +0xE the skeleton generation [owner+0xC40]; read through [owner+0x200]),
// +0x100 / +0x110 its previous position / rotation (the throw velocity). This build only WATCHES: the actions are found
// by a memory scan (at each weapon change; at a pull when the last ones lost their vtable), each one's handles are
// logged against the player's weapon component / item / gun entity / player entity, and from the pull for 3 s every
// change of its dwords +0x100..+0x17F is logged with the bone reference resolved (the player's or the gun's owner; the
// bone's name hash).
constexpr uintptr_t kReloadActionVts[] = {0x484E0F8, 0x4A38CA8};
std::atomic<bool> g_raScanRunning{false};
std::mutex g_raMutex;
std::vector<uintptr_t> g_raFound; // under g_raMutex
std::atomic<unsigned long long> g_raPullAt{0};
// The path to the player's reload action learned from a scan (live 20:41: a NEW action every reload, the scan found it
// 1.2-1.5 s after the pull, after the drop at ~830 ms, with the bone reference already cleared): which of the ids
// (0 weapon component, 1 item, 2 gun entity, 3 player entity) points at it, at which offset, directly (off2 < 0) or
// through one more pointer. Each frame from the pull the block it is in is searched for a reload action.
struct RaPath
{
    int id = -1;
    int off1 = -1, off2 = -1;
};
RaPath g_raPath; // under g_raMutex
// STACK CATCH (live 21:05-21:06: every scan at the pull ran 1.3-2.2 s after it and found none of the player's -- the
// action lives only through the reload). Within the trace window from the pull, the trace stubs (RELOAD TRACE below)
// look on the calling thread's stack, once per calling site, for a pointer to a reload action whose handles are the
// player's: the drop step's calls into the gun hold it in their callers' frames. The game thread then learns the path.
std::atomic<uintptr_t> g_raIds[4];                // the player's weapon component, item, gun entity, entity (game thread)
std::atomic<uintptr_t> g_raCaught{0};             // a caught action, for the game thread
std::atomic<unsigned long long> g_raCaughtWin{0}; // the window it was caught in

std::atomic<uintptr_t> g_mdVtCopy{0}; // MAGAZINE DROP HOLD: the action's vtable copy (finish held), [1..] as installed

bool IsReloadActionVt(uintptr_t vt)
{
    return vt == Base() + kReloadActionVts[0] || vt == Base() + kReloadActionVts[1] || (vt && vt == g_mdVtCopy.load(std::memory_order_relaxed));
}

bool IsReloadAction(uintptr_t o)
{
    uintptr_t vt = 0;
    return o > 0x10000 && !(o & 7) && Read(o, &vt) && IsReloadActionVt(vt);
}

bool LikelyHeap(uint64_t q)
{
    return q > 0x1000000 && q < 0x7FF000000000ull && !(q & 7) && (q < Base() || q >= Base() + 0x30000000);
}

// Where the ids point at `a` (directly in their first 0x2000 bytes, or one pointer from their first 0x800 into that
// object's first 0x800): logged, the first kept.
void LearnReloadActionPath(const std::array<uintptr_t, 4>& ids, uintptr_t a)
{
    static const char* idNames[4] = {"weapon component", "weapon item", "gun entity", "player entity"};
    RaPath first;
    int hits = 0;
    std::vector<uint64_t> buf(0x2000 / 8), inner(0x800 / 8);
    for (int i = 0; i < 4; ++i)
    {
        if (!ids[i] || !ReadBytes(ids[i], buf.data(), buf.size() * 8))
            continue;
        for (size_t k = 0; k < buf.size(); ++k)
            if (buf[k] == a)
            {
                if (hits++ < 12)
                    BPVR_LOG("reload action path: %s +0x%zX -> the action", idNames[i], k * 8);
                if (first.id < 0)
                    first = {i, static_cast<int>(k * 8), -1};
            }
        for (size_t k = 0; k < 0x800 / 8; ++k)
        {
            if (!LikelyHeap(buf[k]) || !ReadBytes(static_cast<uintptr_t>(buf[k]), inner.data(), inner.size() * 8))
                continue;
            for (size_t j = 0; j < inner.size(); ++j)
                if (inner[j] == a)
                {
                    if (hits++ < 12)
                        BPVR_LOG("reload action path: %s +0x%zX -> +0x%zX -> the action", idNames[i], k * 8, j * 8);
                        if (first.id < 0)
                            first = {i, static_cast<int>(k * 8), static_cast<int>(j * 8)};
                }
        }
    }
    if (!hits)
        BPVR_LOG("reload action path: nothing in the first 0x2000 bytes of the ids (or one pointer on) points at %p", reinterpret_cast<void*>(a));
    if (first.id >= 0)
    {
        std::lock_guard<std::mutex> lock(g_raMutex);
        g_raPath = first;
    }
}

// The reload action by the learned path, 0 if none there.
uintptr_t ReloadActionByPath(const std::array<uintptr_t, 4>& ids)
{
    RaPath p;
    {
        std::lock_guard<std::mutex> lock(g_raMutex);
        p = g_raPath;
    }
    if (p.id < 0 || !ids[p.id])
        return 0;
    if (p.off2 < 0)
    {
        uintptr_t a = 0;
        if (Read(ids[p.id] + p.off1, &a) && IsReloadAction(a))
            return a;
        // The same object, anywhere in the block (a list?)
        std::vector<uint64_t> buf(0x2000 / 8);
        if (ReadBytes(ids[p.id], buf.data(), buf.size() * 8))
            for (uint64_t q : buf)
                if (LikelyHeap(q) && IsReloadAction(static_cast<uintptr_t>(q)))
                    return static_cast<uintptr_t>(q);
        return 0;
    }
    uintptr_t block = 0;
    if (!Read(ids[p.id] + p.off1, &block) || !LikelyHeap(block))
        return 0;
    uintptr_t a = 0;
    if (Read(block + p.off2, &a) && IsReloadAction(a))
        return a;
    std::vector<uint64_t> inner(0x800 / 8);
    if (ReadBytes(block, inner.data(), inner.size() * 8))
        for (uint64_t q : inner)
            if (LikelyHeap(q) && IsReloadAction(static_cast<uintptr_t>(q)))
                return static_cast<uintptr_t>(q);
    return 0;
}

void ReloadActionScanThread(std::array<uintptr_t, 4> ids, const char* why)
{
    static const char* idNames[4] = {"the weapon component", "the weapon item", "the gun entity", "the player entity"};
    std::vector<uint64_t> vts;
    for (uintptr_t v : kReloadActionVts)
        vts.push_back(Base() + v);
    std::vector<uintptr_t> all, mine;
    const unsigned long long t0 = GetTickCount64();
    ScanQwords(vts, [&](uintptr_t obj) {
        if (all.size() < 256)
            all.push_back(obj);
    });
    auto which = [&](uintptr_t h) -> const char* {
        for (int i = 0; i < 4; ++i)
            if (h && h == ids[i])
                return idNames[i];
        return nullptr;
    };
    int logged = 0;
    for (uintptr_t obj : all)
    {
        uintptr_t vt = 0;
        Read(obj, &vt);
        const uintptr_t h120 = ResolveHandle(obj + 0x120), hD8 = ResolveHandle(obj + 0xD8), h188 = h120 ? ResolveHandle(h120 + 0x188) : 0;
        const char* m = which(h120);
        if (!m)
            m = which(h188);
        if (!m)
            m = which(hD8);
        uint32_t slot = 0;
        uint8_t fl[4] = {};
        Read(obj + 0x154, &slot);
        ReadBytes(obj + 0x15C, fl, sizeof(fl));
        if (m)
            mine.push_back(obj);
        if (m || logged < 6)
        {
            ++logged;
            BPVR_LOG("reload action scan: %p (vtable GRB.exe+%llX): +0x120 -> %p (its +0x188 -> %p), +0xD8 -> %p%s%s; slot +0x154 = %u, +0x15C.. %02X %02X %02X %02X",
                     reinterpret_cast<void*>(obj), static_cast<unsigned long long>(vt - Base()), reinterpret_cast<void*>(h120), reinterpret_cast<void*>(h188),
                     reinterpret_cast<void*>(hD8), m ? ": THE PLAYER'S, by " : "", m ? m : "", slot, fl[0], fl[1], fl[2], fl[3]);
        }
    }
    BPVR_LOG("reload action scan (%s): %zu reload actions, %zu the player's (%llu ms)", why, all.size(), mine.size(), GetTickCount64() - t0);
    if (!mine.empty())
        LearnReloadActionPath(ids, mine.front());
    {
        std::lock_guard<std::mutex> lock(g_raMutex);
        g_raFound = mine;
    }
    g_raScanRunning.store(false);
}

// The +0x130 bone reference: whose owner, which bone.
void LogReloadBoneRef(uintptr_t obj, unsigned long long ms, uintptr_t gunEnt)
{
    const uintptr_t o = ResolveHandle(obj + 0x130);
    uint32_t d8 = 0;
    uint16_t idx = 0xFFFF, gen = 0, ownerGen = 0;
    Read(obj + 0x138, &d8);
    Read(obj + 0x13C, &idx);
    Read(obj + 0x13E, &gen);
    uint32_t hash = 0;
    uint16_t parent = 0xFFFF;
    unsigned short n = 0;
    if (o)
    {
        Read(o + 0xC40, &ownerGen);
        uintptr_t pose = 0, skel = 0, recs = 0;
        uint16_t w[8] = {};
        if (Read(o + 0x1F8, &pose) && pose && Read(pose + 0x240, &skel) && skel && Read(skel + 0x62, &n) && idx < n && Read(skel + 0x70, &recs) && recs &&
            ReadBytes(recs + 16 * static_cast<uintptr_t>(idx), w, sizeof(w)))
        {
            hash = w[6] | (static_cast<uint32_t>(w[7]) << 16);
            parent = w[0];
        }
    }
    uintptr_t gunOwner = 0;
    {
        uintptr_t list = 0;
        unsigned short count = 0;
        if (gunEnt && Read(gunEnt + 0x90, &list) && list && Read(gunEnt + 0x9A, &count))
            for (unsigned i = 0; i < count && i < 128 && !gunOwner; ++i)
            {
                uintptr_t c = 0, vt = 0;
                if (Read(list + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == Base() + 0x4645E28)
                    gunOwner = c;
            }
    }
    const char* whose = !o ? "none" : o == g_ik.owner ? "the PLAYER's animated owner" : o == gunOwner ? "the GUN's animated owner" : "another owner";
    BPVR_LOG("reload action %p +%llu ms: magazine bone reference -> %p (%s), bone %u of %u (hash %08X, parent %u), +8 = %08X, generation %u (owner's %u)",
             reinterpret_cast<void*>(obj), ms, reinterpret_cast<void*>(o), whose, idx, n, hash, parent, d8, gen, ownerGen);
}

void ReloadActionFrame(uintptr_t item, uintptr_t comp, uintptr_t gunEnt, uintptr_t entity)
{
    static uintptr_t lastComp = 0;
    static unsigned long long lastPull = 0;
    const unsigned long long now = GetTickCount64(), pull = g_raPullAt.load();
    const std::array<uintptr_t, 4> ids = {comp, item, gunEnt, entity};
    for (int k = 0; k < 4; ++k)
        g_raIds[k].store(ids[k], std::memory_order_relaxed); // STACK CATCH
    const char* why = nullptr;
    if (comp && comp != lastComp)
        why = "weapon change";
    lastComp = comp;
    std::vector<uintptr_t> objs;
    {
        std::lock_guard<std::mutex> lock(g_raMutex);
        objs = g_raFound;
    }
    static std::vector<uintptr_t> watched;
    static std::vector<std::array<uint32_t, 32>> lastVals;
    static int changes = 0;
    if (pull != lastPull)
    {
        lastPull = pull;
        watched.clear();
        lastVals.clear();
        changes = 0;
        // Still reload actions?
        objs.erase(std::remove_if(objs.begin(), objs.end(),
                                  [](uintptr_t o) {
                                      uintptr_t vt = 0;
                                      return !Read(o, &vt) || !IsReloadActionVt(vt);
                                  }),
                   objs.end());
        {
            std::lock_guard<std::mutex> lock(g_raMutex);
            g_raFound = objs;
        }
        BPVR_LOG("reload action: the pull, %zu known reload action%s of the player's", objs.size(), objs.size() == 1 ? "" : "s");
        if (objs.empty())
            why = "the pull, none known";
    }
    if (why && !g_raScanRunning.exchange(true))
        std::thread(ReloadActionScanThread, ids, why).detach();
    if (!pull || now - pull > 3000)
        return;
    // STACK CATCH (the trace stubs): watched from here, and where the ids point at it learned for the next reload.
    if (const uintptr_t c = g_raCaught.exchange(0))
    {
        if (std::find(objs.begin(), objs.end(), c) == objs.end())
            objs.push_back(c);
        {
            std::lock_guard<std::mutex> lock(g_raMutex);
            if (std::find(g_raFound.begin(), g_raFound.end(), c) == g_raFound.end())
                g_raFound.push_back(c);
        }
        BPVR_LOG("reload action: %p caught by the trace stubs, %llu ms after the pull; learning its path", reinterpret_cast<void*>(c), now - pull);
        LearnReloadActionPath(ids, c);
    }
    if (const uintptr_t a = ReloadActionByPath(ids); a && std::find(objs.begin(), objs.end(), a) == objs.end())
    {
        objs.push_back(a);
        {
            std::lock_guard<std::mutex> lock(g_raMutex);
            if (std::find(g_raFound.begin(), g_raFound.end(), a) == g_raFound.end())
                g_raFound.push_back(a);
        }
        BPVR_LOG("reload action: %p by the learned path, %llu ms after the pull", reinterpret_cast<void*>(a), now - pull);
    }
    for (uintptr_t o : objs)
    {
        std::array<uint32_t, 32> cur{};
        if (!ReadBytes(o + 0x100, cur.data(), sizeof(cur)))
            continue;
        const auto it = std::find(watched.begin(), watched.end(), o);
        if (it == watched.end())
        {
            watched.push_back(o);
            lastVals.push_back(cur);
            char hex[32 * 9 + 8];
            size_t used = 0;
            for (int k = 0; k < 32; ++k)
                used += snprintf(hex + used, sizeof(hex) - used, "%08X ", cur[k]);
            BPVR_LOG("reload action %p +%llu ms: +0x100.. %s", reinterpret_cast<void*>(o), now - pull, hex);
            LogReloadBoneRef(o, now - pull, gunEnt);
            continue;
        }
        auto& last = lastVals[static_cast<size_t>(it - watched.begin())];
        bool fields = false;
        for (int k = 0; k < 32; ++k)
        {
            if (cur[k] == last[k])
                continue;
            fields |= k * 4 == 0x54 || k * 4 == 0x5C;
            if (changes++ < 150)
            {
                float a, b;
                memcpy(&a, &last[k], 4);
                memcpy(&b, &cur[k], 4);
                BPVR_LOG("reload action %p +%llu ms: +0x%03X %08X -> %08X (%g -> %g)", reinterpret_cast<void*>(o), now - pull, 0x100 + k * 4, last[k], cur[k], a,
                         b);
            }
        }
        if (fields)
            LogReloadBoneRef(o, now - pull, gunEnt); // the slot / armed / drop phase changed
        last = cur;
    }
}


// MAGAZINE DROP HOLD (settings::kMagDropHold, 2026-12-02; user: the magazine in the hand from the pull, the game's drop
// and velocity only on release). The drop step GRB.exe+22D4AB0 (analysis/reload_trace_funcs.txt), run by the action's
// update GRB.exe+22FDB90 while +0x15E is set: with +0x154 != 8 (a drop pending, set by the animation's event ~830 ms
// after the pull together with the bone reference +0x130 and +0x100 / +0x110 = the bone's transform then) and +0x15C
// == 0 it only sets +0x15C = 1; on the next update it hides the gun's magazine piece, spawns the dropped one at the
// bone (GRB.exe+22B9D70 -> +116F550) with velocity (bone now - +0x100) / dt and spin from +0x110, puts +0x154 back to 8
// and clears the bone reference. So, by data alone: +0x15C written 0 each frame holds it (the update re-arms), +0x100 /
// +0x110 refreshed each frame from the bone keep the velocity to one frame's motion, +0x15C = 1 releases it. Mode 2 moves
// the bone reference (+0 a refcounted handle to an animated owner, +8 the bone's name hash, +0xC its index, +0xE the
// owner's skeleton generation [owner+0xC40]) to the player's off-hand Prop bone, through a handle object to the
// player's animated owner found by a memory scan ([p] = owner, [p+8] its count, [p+0xC] < 0 = valid). The game's bone
// readers (GRB.exe+AE1DD0 position, +AE1F40 rotation, +AE8800 valid) are called from ExactHeadPoint after IkFrame, with
// g_ikMutex free (a dirty pose is rebuilt inside them).
constexpr uintptr_t kNullHandle = 0x5968418; // DAT_7ff61ce28418, the handles' null sentinel
std::mutex g_mdMutex;
std::vector<uintptr_t> g_mdHandles; // under g_mdMutex: handle objects to g_mdHandleOwner
uintptr_t g_mdHandleOwner = 0;      // under g_mdMutex
std::atomic<bool> g_mdScanRunning{false};

struct alignas(16) MdBoneRef
{
    uint64_t handle = 0;
    uint32_t hash = 0;
    uint16_t index = 0xFFFF, generation = 0;
};

bool MdReadBone(uintptr_t fn, uintptr_t ref, float out[4])
{
    __try
    {
        reinterpret_cast<void* (*)(void*, float*)>(Base() + fn)(reinterpret_cast<void*>(ref), out);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool MdBoneValid(uintptr_t ref, bool* valid)
{
    __try
    {
        *valid = reinterpret_cast<bool (*)(void*)>(Base() + 0xAE8800)(reinterpret_cast<void*>(ref));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool MdAddRef(uintptr_t h, int delta)
{
    __try
    {
        if (delta > 0)
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(h + 8));
        else if (*reinterpret_cast<volatile LONG*>(h + 8) > 1) // never to 0: freeing is the game's (left as a leak)
            InterlockedDecrement(reinterpret_cast<volatile LONG*>(h + 8));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void MdHandleScanThread(uintptr_t owner)
{
    const unsigned long long t0 = GetTickCount64();
    std::vector<uintptr_t> hits, out;
    ScanQwords({owner}, [&](uintptr_t p) {
        if (hits.size() < 8192)
            hits.push_back(p);
    });
    for (uintptr_t p : hits)
    {
        int32_t count = 0, flags = 0;
        if (Read(p + 8, &count) && Read(p + 0xC, &flags) && flags < 0 && count > 0 && count < 1000000)
            out.push_back(p);
    }
    for (size_t i = 0; i < out.size() && i < 8; ++i)
    {
        int32_t count = 0, flags = 0;
        Read(out[i] + 8, &count);
        Read(out[i] + 0xC, &flags);
        BPVR_LOG("magazine drop hold: handle candidate %p (count %d, flags %08X)", reinterpret_cast<void*>(out[i]), count, static_cast<uint32_t>(flags));
    }
    BPVR_LOG("magazine drop hold: %zu places hold the player's animated owner %p, %zu look like handle objects (%llu ms)", hits.size(),
             reinterpret_cast<void*>(owner), out.size(), GetTickCount64() - t0);
    {
        std::lock_guard<std::mutex> lock(g_mdMutex);
        g_mdHandles = out;
        g_mdHandleOwner = owner;
    }
    g_mdScanRunning.store(false);
}

// Moves the action's bone reference to the player's off-hand Prop bone. False if it can't (logged once per action).
bool MdRetarget(uintptr_t a, uintptr_t owner, int bone, uint32_t hash)
{
    uintptr_t old = 0;
    Read(a + 0x130, &old);
    std::vector<uintptr_t> cands;
    {
        std::lock_guard<std::mutex> lock(g_mdMutex);
        if (g_mdHandleOwner == owner)
            cands = g_mdHandles;
    }
    if (cands.empty() || bone < 0 || !hash)
    {
        BPVR_LOG("magazine drop hold: dropping from the gun's magazine bone (%s)",
                 bone < 0 || !hash ? "no off-hand Prop bone" : g_mdScanRunning.load() ? "the handle search is still running" : "no handle to the player found");
        return false;
    }
    // A handle in the same block as the gun's first (the game's handle objects come from one pool).
    std::stable_partition(cands.begin(), cands.end(), [old](uintptr_t c) { return (c >> 32) == (old >> 32); });
    uint16_t gen = 0;
    Read(owner + 0xC40, &gen);
    alignas(16) float gunPos[4] = {}, handPos[4] = {};
    MdReadBone(0xAE1DD0, a + 0x130, gunPos);
    for (uintptr_t h : cands)
    {
        MdBoneRef ref;
        ref.handle = h;
        ref.hash = hash;
        ref.index = static_cast<uint16_t>(bone);
        ref.generation = gen;
        bool valid = false;
        if (!MdBoneValid(reinterpret_cast<uintptr_t>(&ref), &valid) || !valid || !MdReadBone(0xAE1DD0, reinterpret_cast<uintptr_t>(&ref), handPos))
            continue;
        if (!MdAddRef(h, +1))
            continue;
        Write(a + 0x130, static_cast<uint64_t>(h));
        Write(a + 0x138, hash);
        Write(a + 0x13C, static_cast<uint16_t>(bone));
        Write(a + 0x13E, gen);
        if (old && old != Base() + kNullHandle && old != h)
            MdAddRef(old, -1);
        const float d = std::sqrt((gunPos[0] - handPos[0]) * (gunPos[0] - handPos[0]) + (gunPos[1] - handPos[1]) * (gunPos[1] - handPos[1]) +
                                  (gunPos[2] - handPos[2]) * (gunPos[2] - handPos[2]));
        BPVR_LOG("magazine drop hold: the drop's bone moved to the off hand's Prop bone %d (hash %08X) through handle %p%s; it reads %.2f %.2f %.2f, "
                 "%.1f cm from the gun's magazine bone",
                 bone, hash, reinterpret_cast<void*>(h), (h >> 32) == (old >> 32) ? " (the gun's handle block)" : " (ANOTHER block than the gun's handle)",
                 handPos[0], handPos[1], handPos[2], d * 100.0f);
        return true;
    }
    BPVR_LOG("magazine drop hold: none of %zu handle candidates reads as a valid bone reference: dropping from the gun's magazine bone", cands.size());
    return false;
}


// FINISH HELD (live 22:10-22:11: the drop held, but ~1.1 s after the drop event -- ~2 s after the pull -- the action read
// as freed and nothing dropped: the update GRB.exe+22FDB90 calls the action's finish, vt+0x80, once +0x15F goes 0, the
// 21:40 log's +0x15F 1 -> 0 at +1969 ms). The caught action gets a copy of its vtable (GRB.exe+484E0F8) whose slot +0x80
// returns at once while the drop is held; released, the next update drops (the drop step runs before the finish check)
// and then finishes through the game's own.
std::atomic<bool> g_mdHoldFinish{false};
std::atomic<long long> g_mdFinishHeld{0};
uintptr_t g_mdFinishOrig = 0;

void MdFinishHook(uintptr_t self)
{
    if ((g_mdHoldFinish.load() || g_reloadSeatPending.load()) && self == g_mdAction.load())
    {
        g_mdFinishHeld.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    reinterpret_cast<void (*)(uintptr_t)>(g_mdFinishOrig)(self);
}

bool MdInstallVt(uintptr_t a)
{
    uintptr_t vt = 0;
    if (!Read(a, &vt))
        return false;
    const uintptr_t copy = g_mdVtCopy.load();
    if (copy && vt == copy)
        return true;
    if (vt != Base() + kReloadActionVts[0])
    {
        BPVR_LOG("magazine drop hold: the action's vtable is GRB.exe+%llX, not the one copied: its finish isn't held", static_cast<unsigned long long>(vt - Base()));
        return false;
    }
    if (!copy)
    {
        const uintptr_t imageEnd =
            Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
        auto code = [&](uintptr_t f) {
            MEMORY_BASIC_INFORMATION mbi{};
            return f >= Base() && f < imageEnd && VirtualQuery(reinterpret_cast<void*>(f), &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
                   (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
        };
        int n = 0;
        uintptr_t f = 0;
        while (n < 512 && Read(vt + 8 * static_cast<uintptr_t>(n), &f) && code(f))
            ++n;
        if (n <= 0x80 / 8)
        {
            BPVR_LOG("magazine drop hold: the action's vtable has only %d slots: its finish isn't held", n);
            return false;
        }
        uintptr_t* c = new uintptr_t[static_cast<size_t>(n) + 1];
        Read(vt - 8, &c[0]); // the RTTI locator
        for (int i = 0; i < n; ++i)
            Read(vt + 8 * static_cast<uintptr_t>(i), &c[1 + i]);
        g_mdFinishOrig = c[1 + 0x80 / 8];
        c[1 + 0x80 / 8] = reinterpret_cast<uintptr_t>(&MdFinishHook);
        g_mdVtCopy.store(reinterpret_cast<uintptr_t>(c + 1));
        BPVR_LOG("magazine drop hold: the action's vtable copied (%d slots; finish GRB.exe+%llX held while the drop is)", n,
                 static_cast<unsigned long long>(g_mdFinishOrig - Base()));
    }
    const uintptr_t mine = g_mdVtCopy.load();
    return WriteBytes(a, &mine, sizeof(mine));
}
void MagDropFrame()
{
    // The game's frame time (this runs once per game frame), smoothed: THE THROW's dt.
    static double lastCall = 0.0;
    static float frameDt = 1.0f / 60.0f;
    {
        const double tcall = NowSeconds();
        const double d = tcall - lastCall;
        if (lastCall > 0.0 && d > 0.002 && d < 0.1)
            frameDt += (static_cast<float>(d) - frameDt) * 0.2f;
        lastCall = tcall;
    }
    const int mode = settings::kManualReload && settings::FirstPersonFeatures() ? std::clamp(settings::kMagDropHold, 0, 2) : 0;
    uintptr_t owner = 0;
    int bone = -1;
    uint32_t hash = 0;
    const int off = g_mdOff.load();
    {
        std::lock_guard<std::mutex> lock(g_ikMutex);
        owner = g_ik.owner;
        if (off >= 0 && off < 2)
            bone = g_ik.propHand[off];
        if (bone >= 0 && bone < static_cast<int>(g_ik.boneHash.size()))
            hash = g_ik.boneHash[bone];
    }
    if (mode == 2 && owner)
    {
        bool need;
        {
            std::lock_guard<std::mutex> lock(g_mdMutex);
            need = g_mdHandleOwner != owner;
        }
        if (need && !g_mdScanRunning.exchange(true))
            std::thread(MdHandleScanThread, owner).detach();
    }
    const uintptr_t a = g_mdAction.load();
    static uintptr_t stateFor = 0, comp = 0;
    static bool retargeted = false, released = false, gone = false;
    static long long heldFrames = 0;
    static unsigned long long heldSince = 0;
    if (!mode || !a || !IsReloadAction(a))
    {
        g_mdHoldFinish.store(false);
        if (a && a == stateFor && !gone && !released && heldFrames)
        {
            gone = true;
            BPVR_LOG("magazine drop hold: the action went away while held (%lld frames, finish held at %lld updates): no drop", heldFrames,
                     g_mdFinishHeld.load());
        }
        return;
    }
    if (stateFor != a)
    {
        stateFor = a;
        retargeted = released = gone = false;
        heldFrames = 0;
        g_mdFinishHeld.store(0);
        comp = ResolveHandle(a + 0x120); // the weapon component: still it = still this action
        MdInstallVt(a);
    }
    if (gone || ResolveHandle(a + 0x120) != comp)
    {
        g_mdHoldFinish.store(false);
        if (!gone)
        {
            gone = true;
            BPVR_LOG("magazine drop hold: the action no longer holds the weapon component (freed?): stopped");
        }
        return;
    }
    uint32_t slot = 8;
    if (!Read(a + 0x154, &slot) || slot == 8 || released)
    {
        g_mdHoldFinish.store(false);
        return;
    }
    // A drop is pending (the animation's event).
    if (g_mdCancelDrop.load())
    {
        Write(a + 0x154, static_cast<uint32_t>(8));
        released = true;
        g_mdHoldFinish.store(false);
        BPVR_LOG("early pouch grab: the game's drop (slot %u) cancelled -- the new magazine is already in the hand", slot);
        return;
    }
    if (!retargeted)
    {
        retargeted = true;
        if (mode == 2 && !g_gunMagFollows.load()) // (the gun's piece follows: it drops from the gun's magazine bone, where it is)
            MdRetarget(a, owner, bone, hash);
        g_reloadFastUntil.store(0); // SKIP TO THE DROP: the drop is pending, the rest of the reload at its own pace
    }
    const bool hold = g_mdWantHold.load();
    alignas(16) float pos[4] = {}, rot[4] = {};
    if (MdReadBone(0xAE1DD0, a + 0x130, pos) && MdReadBone(0xAE1F40, a + 0x130, rot))
    {
        WriteBytes(a + 0x100, pos, sizeof(pos));
        WriteBytes(a + 0x110, rot, sizeof(rot));
    }
    if (hold)
    {
        g_mdHoldFinish.store(true);
        if (heldFrames++ == 0)
        {
            heldSince = GetTickCount64();
            BPVR_LOG("magazine drop hold: the game's drop is pending (slot %u): held while the off hand has the magazine", slot);
        }
        Write(a + 0x15C, static_cast<uint8_t>(0));
        float t = 0.0f;
        if (Read(a + 0x148, &t) && t < 5.0f)
            Write(a + 0x148, 5.0f); // the action ends when its timer runs out
        return;
    }
    g_mdHoldFinish.store(false);
    // THE THROW (HAND HISTORY): +0x100 / +0x110 one game frame back along the off hand's motion, so the drop's
    // (bone now - +0x100) / dt is the hand's velocity and its spin the hand's.
    float vel[3] = {}, step[4] = {0, 0, 0, 1};
    const float dt = frameDt;
    // MAGAZINE FLIGHT: the flying piece's velocity / spin (already scaled), frozen from now so the bone stays put.
    bool flew = false;
    {
        std::lock_guard<std::mutex> lock(g_gunMag.m);
        if (g_gunMag.flying)
        {
            flew = true;
            g_gunMag.flightFrozen = true;
            memcpy(vel, g_gunMag.flightVel, sizeof(vel));
            QScale(g_gunMag.flightStep, dt * 90.0f, step);
        }
    }
    bool thrown = flew;
    if (!flew && off >= 0 && off < 2 && HandMotion(off, 0.045, dt, vel, step))
    {
        thrown = true;
        for (float& v : vel)
            v *= settings::kMagThrowScale; // THROW STRENGTH
    }
    if (thrown)
    {
        alignas(16) float prevPos[4] = {pos[0] - vel[0] * dt, pos[1] - vel[1] * dt, pos[2] - vel[2] * dt, pos[3]};
        alignas(16) float prevRot[4];
        float stepInv[4];
        QConj(step, stepInv);
        QuatMul(stepInv, rot, prevRot);
        NormalizeQuat(prevRot);
        WriteBytes(a + 0x100, prevPos, sizeof(prevPos));
        WriteBytes(a + 0x110, prevRot, sizeof(prevRot));
    }
    Write(a + 0x15C, static_cast<uint8_t>(1)); // the next update drops it, then finishes through the game's own
    released = true;
    const float speed = std::sqrt(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]);
    const float spinDeg = 2.0f * std::acos(std::min(1.0f, std::fabs(step[3]))) * 57.29578f / std::max(dt, 1e-3f);
    BPVR_LOG("magazine drop hold: released after %lld frames held (%llu ms; the game's finish held at %lld updates); it drops at the next update from "
             "%.2f %.2f %.2f; the throw: %s %.2f m/s (x%.1f) (%.2f %.2f %.2f), spin %.0f deg/s, game frame %.1f ms",
             heldFrames, heldFrames ? GetTickCount64() - heldSince : 0ull, g_mdFinishHeld.load(), pos[0], pos[1], pos[2],
             flew ? "the flying magazine's" : thrown ? "the hand's" : "NONE (no hand history)", speed, settings::kMagThrowScale, vel[0], vel[1], vel[2], spinDeg, dt * 1000.0f);
}

// RELOAD TRACE (2026-12-02, user: "I want to find where that object is instantiated at" ... "Will test once we have
// the trace to find the reload function"; settings::kReloadTrace). Static first: the dropped magazine's constructors
// (its 4654960 component GRB.exe+C25220, animation owner GRB.exe+AC9590 / +ACAB50, entity GRB.exe+11548E0, mesh
// GRB.exe+5FF700 / +600F10) are stored nowhere in the dump but the unwind tables, and nothing Ghidra sees makes a plain
// 4654960 object (its callers make derived classes) -- the spawn runs through code Ghidra doesn't see. So, live: the
// gun entity, every gun component (the magazine piece included), the weapon item, its firing and weapon components and
// the player entity get their own vtable copies where EVERY slot is a stub in our memory (registered unwind data, so
// call stacks walk through it) that notes the call and jumps on to the game's function untouched. From the magazine
// pull (the game's reload, X) for 3 s, each slot not called in the 1.5 s before is logged once with its call stack:
// the reload's own calls into these objects (the magazine piece's hide, what spawns the dropped one). The dropped
// magazine's entity and components get the same once found (all their first calls). Objects already on another
// hook's copy are left alone; our own vtable checks see through the copies (ReadVt).
constexpr int kRtMaxThunks = 30000;
constexpr size_t kRtThunkSize = 176;
constexpr size_t kRtUnwindOff = 0x10, kRtTableOff = 0x1000, kRtCodeOff = 0x60000, kRtBlock = 0x600000;
constexpr unsigned long long kRtWindowMs = 3000;
constexpr int kRtMaxVts = 256;

struct RtSlot
{
    uint32_t slot = 0; // byte offset in the vtable
    uintptr_t orig = 0;
    std::atomic<unsigned long long> last{0};
};
struct RtVt
{
    uintptr_t orig = 0;
    uintptr_t* copy = nullptr; // [0] the RTTI locator, [1..] the stubs
    int slots = 0;
};

uint8_t* g_rtBlock = nullptr;
RtSlot* g_rtSlots = nullptr;
std::atomic<int> g_rtThunks{0};
std::mutex g_rtMutex;
std::vector<RtVt> g_rtVts;                             // under g_rtMutex
std::unordered_map<uintptr_t, std::string> g_rtLabels; // traced object -> what it is (under g_rtMutex)
std::atomic<uintptr_t> g_rtCopyOf[kRtMaxVts];
std::atomic<uintptr_t> g_rtOrigOf[kRtMaxVts];
std::atomic<int> g_rtVtCount{0};
std::atomic<unsigned long long> g_rtWinAt{0};
std::atomic<int> g_rtWinLogs{0};
std::atomic<int> g_rtWinHits{0};   // stub calls in the window (log: 0 = the traced copies are not being called)
std::atomic<int> g_rtWinScans{0};  // STACK CATCH scans in the window
std::atomic<int> g_rtWinOthers{0}; // reload actions seen on the stack that are not the player's (log)
std::atomic<uintptr_t> g_rtRetSeen[1024];

bool RtSafeQword(uintptr_t a, uintptr_t* v)
{
    __try
    {
        *v = *reinterpret_cast<const volatile uintptr_t*>(a);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// STACK CATCH (RELOAD ACTION WATCH above): once per calling site per window, this thread's stack above us.
void RtStackCatch(uintptr_t ret, unsigned long long w, unsigned long long now)
{
    size_t i = static_cast<size_t>(((ret >> 2) * 0x9E3779B97F4A7C15ull) >> 54);
    bool fresh = false;
    for (int probe = 0; probe < 16 && !fresh; ++probe, i = (i + 1) & 1023)
    {
        uintptr_t cur = g_rtRetSeen[i].load(std::memory_order_relaxed);
        if (cur == ret)
            return;
        if (cur == 0)
        {
            if (g_rtRetSeen[i].compare_exchange_strong(cur, ret))
                fresh = true;
            else if (cur == ret)
                return;
        }
    }
    if (!fresh || g_rtWinScans.fetch_add(1) >= 5000)
        return;
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    const uintptr_t from = reinterpret_cast<uintptr_t>(&lo) & ~static_cast<uintptr_t>(7);
    const uintptr_t to = std::min<uintptr_t>(static_cast<uintptr_t>(hi), from + 0x8000);
    const uintptr_t vA = Base() + kReloadActionVts[0], vB = Base() + kReloadActionVts[1];
    uintptr_t ids[4];
    for (int k = 0; k < 4; ++k)
        ids[k] = g_raIds[k].load(std::memory_order_relaxed);
    static const char* idNames[4] = {"the weapon component", "the weapon item", "the gun entity", "the player entity"};
    for (uintptr_t a = from; a + 8 <= to; a += 8)
    {
        const uintptr_t q = *reinterpret_cast<const uintptr_t*>(a);
        uintptr_t vt = 0;
        if (!LikelyHeap(q) || !RtSafeQword(q, &vt) || (vt != vA && vt != vB))
            continue;
        const uintptr_t cands[2] = {q, vt == vB ? q - 8 : 0}; // the second vtable sits at +8 (live scans: pairs 8 apart)
        for (uintptr_t c : cands)
        {
            uintptr_t cvt = 0;
            if (!c || !RtSafeQword(c, &cvt) || (cvt != vA && cvt != vB))
                continue;
            const uintptr_t h120 = ResolveHandle(c + 0x120), hD8 = ResolveHandle(c + 0xD8), h188 = h120 ? ResolveHandle(h120 + 0x188) : 0;
            int which = -1;
            for (int k = 0; k < 4 && which < 0; ++k)
                if (ids[k] && (h120 == ids[k] || h188 == ids[k] || hD8 == ids[k]))
                    which = k;
            if (which < 0)
            {
                if (g_rtWinOthers.fetch_add(1) < 6)
                    BPVR_LOG("reload trace: +%llu ms a reload action %p (vtable GRB.exe+%llX) on the stack (+0x%llX) of a call from GRB.exe+%llX, not the "
                             "player's (+0x120 -> %p, +0xD8 -> %p)",
                             now - w, reinterpret_cast<void*>(c), static_cast<unsigned long long>(cvt - Base()), static_cast<unsigned long long>(a - from),
                             ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull, reinterpret_cast<void*>(h120), reinterpret_cast<void*>(hD8));
                continue;
            }
            if (g_raCaughtWin.exchange(w) == w)
                return;
            g_raCaught.store(c);
            g_mdAction.store(c); // MAGAZINE DROP HOLD
            uint32_t v[32] = {};
            ReadBytes(c + 0x100, v, sizeof(v));
            char hex[32 * 9 + 8];
            size_t used = 0;
            for (int k = 0; k < 32; ++k)
                used += snprintf(hex + used, sizeof(hex) - used, "%08X ", v[k]);
            BPVR_LOG("reload action %p CAUGHT on the stack +%llu ms after the pull (vtable GRB.exe+%llX, +0x%llX up the stack of a call from GRB.exe+%llX; "
                     "its handles: %s): +0x100.. %s",
                     reinterpret_cast<void*>(c), now - w, static_cast<unsigned long long>(cvt - Base()), static_cast<unsigned long long>(a - from),
                     ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull, idNames[which], hex);
            LogReloadBoneRef(c, now - w, ids[2]);
            return;
        }
    }
}

bool ReadVt(uintptr_t obj, uintptr_t* vt)
{
    if (!Read(obj, vt))
        return false;
    const int n = g_rtVtCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_rtCopyOf[i].load(std::memory_order_relaxed) == *vt)
        {
            *vt = g_rtOrigOf[i].load(std::memory_order_relaxed);
            break;
        }
    return true;
}

void SigOpenWindow(const char* label, unsigned ms = 1500); // ANIMATION REQUESTS, below

void ReloadTraceOpen()
{
    g_raPullAt.store(GetTickCount64()); // RELOAD ACTION WATCH (above)
    SigOpenWindow("reload press");      // ANIMATION REQUESTS: what the reload asks for
    g_mdAction.store(0);                // MAGAZINE DROP HOLD: this pull's comes from the STACK CATCH
    ReloadTraceOpenTrace();
}

void ReloadTraceOpenTrace()
{
    if (!settings::kReloadTrace && settings::kMagDropHold == 0) // MAGAZINE DROP HOLD needs the STACK CATCH
        return;
    g_rtWinLogs.store(0);
    g_rtWinHits.store(0);
    g_rtWinScans.store(0);
    g_rtWinOthers.store(0);
    for (auto& r : g_rtRetSeen)
        r.store(0, std::memory_order_relaxed);
    g_rtWinAt.store(GetTickCount64());
    BPVR_LOG("reload trace: window open (3 s from the pull; %d traced vtables)", g_rtVtCount.load());
}

// The call stack from here, unwound by hand (RtlCaptureStackBackTrace stops at the stubs, our own memory -- checked in
// a test program): each frame by its unwind data (the game's .pdata, the stubs' registered table), as a leaf without
// any; within the thread's stack. out[0] = our caller (RtSlotHit), out[1] = the stub, out[2..] = the game.
__declspec(noinline) int RtWalk(uintptr_t* out, int max)
{
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    int n = 0;
    __try
    {
        for (int guard = 0; guard < 48 && n < max && ctx.Rip; ++guard)
        {
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
            if (f)
            {
                PVOID hd = nullptr;
                DWORD64 est = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, f, &ctx, &hd, &est, nullptr);
            }
            else
            {
                if (ctx.Rsp < lo || ctx.Rsp + 8 > hi)
                    break;
                ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                ctx.Rsp += 8;
            }
            if (!ctx.Rip || ctx.Rsp < lo || ctx.Rsp > hi)
                break;
            out[n++] = static_cast<uintptr_t>(ctx.Rip);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return n;
}

void RtSlotHit(RtSlot* c, uintptr_t self, uintptr_t ret)
{
    const unsigned long long now = GetTickCount64();
    const unsigned long long prev = c->last.exchange(now, std::memory_order_relaxed);
    const unsigned long long w = g_rtWinAt.load(std::memory_order_relaxed);
    if (!w || now < w || now - w > kRtWindowMs)
        return;
    g_rtWinHits.fetch_add(1, std::memory_order_relaxed);
    if (g_raCaughtWin.load(std::memory_order_relaxed) != w)
        RtStackCatch(ret, w, now); // STACK CATCH
    if (!settings::kReloadTrace)
        return; // the stubs on only for the MAGAZINE DROP HOLD
    if (prev && prev + 1500 > w)
        return;
    if (g_rtWinLogs.fetch_add(1) >= 200)
        return;
    uintptr_t frames[24];
    const int nf = RtWalk(frames, 24);
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    char stack[1400];
    size_t used = 0;
    stack[0] = 0;
    for (int i = 2; i < nf && used + 40 < sizeof(stack); ++i)
    {
        const uintptr_t a = frames[i];
        if (a >= Base() && a < imageEnd)
            used += snprintf(stack + used, sizeof(stack) - used, "%sGRB.exe+%llX", used ? " <- " : "", static_cast<unsigned long long>(a - Base()));
        else
            used += snprintf(stack + used, sizeof(stack) - used, "%s(other %p)", used ? " <- " : "", reinterpret_cast<void*>(a));
    }
    std::string label;
    {
        std::lock_guard<std::mutex> lock(g_rtMutex);
        const auto it = g_rtLabels.find(self);
        label = it != g_rtLabels.end() ? it->second : "(an untraced object)";
    }
    char when[64];
    if (prev)
        snprintf(when, sizeof(when), "last called %.1f s before", (now - prev) / 1000.0);
    else
        snprintf(when, sizeof(when), "first call since traced");
    BPVR_LOG("reload trace: +%llu ms %s %p slot +0x%X = GRB.exe+%llX (%s; thread %lu), called from GRB.exe+%llX; stack: %s", now - w, label.c_str(),
             reinterpret_cast<void*>(self), c->slot, static_cast<unsigned long long>(c->orig - Base()), when, GetCurrentThreadId(),
             ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull, stack);
}

bool RtInit()
{
    if (g_rtBlock)
        return true;
    uint8_t* b = static_cast<uint8_t*>(VirtualAlloc(nullptr, kRtBlock, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!b)
    {
        BPVR_LOG("reload trace: no memory for the stubs (%lu)", GetLastError());
        return false;
    }
    // The stubs' one unwind record: sub rsp, 0x88 ends the 0x1B-byte prolog (the argument stores before it need none).
    uint8_t* u = b + kRtUnwindOff;
    u[0] = 1;    // version 1, no flags
    u[1] = 0x1B; // prolog size
    u[2] = 2;    // 2 code slots
    u[3] = 0;    // no frame register
    u[4] = 0x1B; // at the end of the sub
    u[5] = 0x01; // UWOP_ALLOC_LARGE, size / 8 in the next slot
    u[6] = 0x11; // 0x88 / 8
    u[7] = 0x00;
    auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(b + kRtTableOff);
    for (int i = 0; i < kRtMaxThunks; ++i)
    {
        rf[i].BeginAddress = static_cast<DWORD>(kRtCodeOff + i * kRtThunkSize);
        rf[i].EndAddress = rf[i].BeginAddress + static_cast<DWORD>(kRtThunkSize);
        rf[i].UnwindData = static_cast<DWORD>(kRtUnwindOff);
    }
    memset(b + kRtCodeOff, 0xCC, kRtBlock - kRtCodeOff);
    g_rtSlots = new RtSlot[kRtMaxThunks];
    g_rtBlock = b;
    if (!RtlAddFunctionTable(rf, kRtMaxThunks, reinterpret_cast<DWORD64>(b)))
        BPVR_LOG("reload trace: the stubs' unwind table didn't register: stacks will stop at them");
    BPVR_LOG("reload trace: stub block %p", reinterpret_cast<void*>(b));
    return true;
}

// Stub i: saves the argument registers (rcx/rdx/r8/r9 in the caller's home area, xmm0-5 in its frame), calls
// RtSlotHit(ctx, this, return address), restores them and jumps on to the game's function.
uintptr_t RtMakeThunk(int i, RtSlot* ctx)
{
    uint8_t* p = g_rtBlock + kRtCodeOff + static_cast<size_t>(i) * kRtThunkSize;
    size_t n = 0;
    auto b = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t x : bytes)
            p[n++] = x;
    };
    auto q = [&](uint64_t v) {
        memcpy(p + n, &v, 8);
        n += 8;
    };
    static const uint8_t xmm[6] = {0x44, 0x4C, 0x54, 0x5C, 0x64, 0x6C};
    b({0x48, 0x89, 0x4C, 0x24, 0x08});       // mov [rsp+8], rcx
    b({0x48, 0x89, 0x54, 0x24, 0x10});       // mov [rsp+10h], rdx
    b({0x4C, 0x89, 0x44, 0x24, 0x18});       // mov [rsp+18h], r8
    b({0x4C, 0x89, 0x4C, 0x24, 0x20});       // mov [rsp+20h], r9
    b({0x48, 0x81, 0xEC, 0x88, 0, 0, 0});    // sub rsp, 88h (end of the prolog, 0x1B)
    for (int k = 0; k < 6; ++k)
        b({0x0F, 0x11, xmm[k], 0x24, static_cast<uint8_t>(0x20 + 16 * k)}); // movups [rsp+20h+16k], xmmk
    b({0x48, 0x89, 0xCA});                   // mov rdx, rcx (this)
    b({0x48, 0xB9});                         // mov rcx, ctx
    q(reinterpret_cast<uint64_t>(ctx));
    b({0x4C, 0x8B, 0x84, 0x24, 0x88, 0, 0, 0}); // mov r8, [rsp+88h] (the return address)
    b({0x48, 0xB8});                         // mov rax, RtSlotHit
    q(reinterpret_cast<uint64_t>(&RtSlotHit));
    b({0xFF, 0xD0});                         // call rax
    for (int k = 0; k < 6; ++k)
        b({0x0F, 0x10, xmm[k], 0x24, static_cast<uint8_t>(0x20 + 16 * k)}); // movups xmmk, [rsp+20h+16k]
    b({0x48, 0x81, 0xC4, 0x88, 0, 0, 0});    // add rsp, 88h
    b({0x48, 0x8B, 0x4C, 0x24, 0x08});       // mov rcx, [rsp+8]
    b({0x48, 0x8B, 0x54, 0x24, 0x10});       // mov rdx, [rsp+10h]
    b({0x4C, 0x8B, 0x44, 0x24, 0x18});       // mov r8, [rsp+18h]
    b({0x4C, 0x8B, 0x4C, 0x24, 0x20});       // mov r9, [rsp+20h]
    b({0x48, 0xB8});                         // mov rax, the game's function
    q(ctx->orig);
    b({0xFF, 0xE0});                         // jmp rax
    return reinterpret_cast<uintptr_t>(p);
}

// Game code: inside the image, on an executable page.
bool RtIsGameCode(uintptr_t f)
{
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    if (f < Base() || f >= imageEnd)
        return false;
    static std::vector<std::pair<uintptr_t, uintptr_t>> exec, other; // [begin, end) regions (under g_rtMutex)
    for (const auto& r : exec)
        if (f >= r.first && f < r.second)
            return true;
    for (const auto& r : other)
        if (f >= r.first && f < r.second)
            return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(f), &mbi, sizeof(mbi)))
        return false;
    const uintptr_t b = reinterpret_cast<uintptr_t>(mbi.BaseAddress), e = b + mbi.RegionSize;
    const bool x = mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
    (x ? exec : other).push_back({b, e});
    return x;
}

// Gives `obj` the traced copy of its vtable (made the first time per vtable).
void RtTrace(uintptr_t obj, const std::string& label)
{
    uintptr_t vt = 0;
    if (!obj || !Read(obj, &vt) || !vt)
        return;
    std::lock_guard<std::mutex> lock(g_rtMutex);
    for (const RtVt& v : g_rtVts)
        if (vt == reinterpret_cast<uintptr_t>(v.copy + 1))
        {
            g_rtLabels[obj] = label;
            return;
        }
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    if (vt < Base() || vt >= imageEnd)
        return; // another hook's copy (pose edits, aim, fire trace): left alone
    RtVt* v = nullptr;
    for (RtVt& x : g_rtVts)
        if (x.orig == vt)
            v = &x;
    if (!v)
    {
        if (!RtInit())
            return;
        int n = 0;
        uintptr_t f = 0;
        while (n < 600 && Read(vt + 8 * static_cast<uintptr_t>(n), &f) && RtIsGameCode(f))
            ++n;
        const int first = g_rtThunks.load();
        if (!n || first + n > kRtMaxThunks || g_rtVtCount.load() >= kRtMaxVts)
        {
            BPVR_LOG("reload trace: %s %p: vtable GRB.exe+%llX not traced (%d slots, %d stubs used)", label.c_str(), reinterpret_cast<void*>(obj),
                     static_cast<unsigned long long>(vt - Base()), n, first);
            return;
        }
        RtVt nv;
        nv.orig = vt;
        nv.slots = n;
        nv.copy = new uintptr_t[static_cast<size_t>(n) + 1];
        Read(vt - 8, &nv.copy[0]);
        for (int i = 0; i < n; ++i)
        {
            RtSlot& s = g_rtSlots[first + i];
            s.slot = static_cast<uint32_t>(8 * i);
            Read(vt + 8 * static_cast<uintptr_t>(i), &s.orig);
            nv.copy[1 + i] = RtMakeThunk(first + i, &s);
        }
        FlushInstructionCache(GetCurrentProcess(), g_rtBlock + kRtCodeOff + static_cast<size_t>(first) * kRtThunkSize, static_cast<size_t>(n) * kRtThunkSize);
        g_rtThunks.store(first + n);
        const int k = g_rtVtCount.load();
        g_rtOrigOf[k].store(vt);
        g_rtCopyOf[k].store(reinterpret_cast<uintptr_t>(nv.copy + 1));
        g_rtVtCount.store(k + 1, std::memory_order_release);
        g_rtVts.push_back(nv);
        v = &g_rtVts.back();
        BPVR_LOG("reload trace: vtable GRB.exe+%llX (%s): %d slots traced", static_cast<unsigned long long>(vt - Base()), label.c_str(), n);
    }
    g_rtLabels[obj] = label;
    const uintptr_t mine = reinterpret_cast<uintptr_t>(v->copy + 1);
    WriteBytes(obj, &mine, sizeof(mine));
}

uintptr_t g_compHookObject();  // POSE EDITS, below
uintptr_t g_graphHookObject(); // POSE EDITS, below
uintptr_t ResolveHandle(uintptr_t at);

// ==== ANIMATION REQUESTS (2026-12-03) ====
// The player's animation component's [+0x110] is the animation input every gameplay system asks through:
//   slot +0x20 a variable (GRB.exe+AF6460), +0x28 a signal (GRB.exe+AF64A0), +0x30 a flag (GRB.exe+AF65C0),
//   each (object, id, value, ?, optional pointer).
// That object gets a copy of its table with a stub on each of the three (our nonvolatile registers / stack / caller).
//
// NO GAME RELOAD ANIMATION (settings::kReloadAnimBlock; user: "stop the animation from happening not fight it"): the
// reload action (vtable GRB.exe+484E0F8) start, slot +0xB8 = GRB.exe+22F2CC0, asks for the reload animation with signal
// 0x760BE06. Everything else is the game's logic: its update (GRB.exe+22FDB90) only waits on the animation's events,
// finish (vt+0x80 = GRB.exe+2A13FE0) only marks it done, and the action manager then runs its complete (vt+0x108 =
// GRB.exe+22F0E40): the ammo refill (GRB.exe+2140FF0 -> GRB.exe+21413C0 -> the gun's load GRB.exe+218CD60). So within
// 1 s of our reload press the signal is dropped and the action it came from caught; the seat calls its finish. Without
// the action found the request goes on (the animation plays, the old drop path).
//
// ADS REQUESTS (2026-12-03, user: "find the actual function and control it from there"): for the first 12 LT / ADS
// edges, and for the reload press, every distinct request (kind, id, caller) in the next 1.5 s is logged once, then again
// whenever its value changes, with the stack for the first ones: who asks for the ADS stance.
//
// ADS STANCE INPUTS (2026-12-03, from the ADS request log; the "no game ADS animation" drop and its per-input mask were
// REMOVED in v0.75 -- dropping all four locked movement, and the user found the hip / ADS shooter stance the same, so
// HOLD ROOT IN SHOOTER STANCE covers it; the inputs are only tracked now, g_adsWant): the stance is one value, the
// character animation driver's +0x650 (1 hip, 2 / 3 ADS, 5 = nothing pending), set by GRB.exe+2A1E040 (written only
// when it differs from what the graph reports) and pushed each frame by GRB.exe+2A3B120 as variable 0x4898B86A (stance
// 1 -> 2, 2 / 3 -> 1; GRB.exe+229E2C0) and flag 0x4BD7CFBA (stance 2 / 3), with flags 0x76E084B5 / 0x23793BFD
// (driver +0x18C3 aiming, by GRB.exe+36197D0). The game's logic reads the stance BACK from the graph (GRB.exe+29D4B60:
// variable 1 + either flag = 3) through the same object's slots +0x90 (variable) and +0xA0 (flag). (Dropping the values
// at the input and answering the reads put the logic in ADS without the animation.)
constexpr uint32_t kReloadAnimSignal = 0x760BE06;
constexpr int kSigSlots = 200;
constexpr int kSigKinds = 5;
constexpr int kSigWriteKinds = 3; // 0-2 requests (before the game's slot), 3-4 reads (after it)
constexpr int kSigSlotOff[kSigKinds] = {0x20, 0x28, 0x30, 0x90, 0xA0};
const char* const kSigKindName[kSigKinds] = {"variable", "float", "flag", "read variable", "read flag"}; // ("float" was logged as "signal" before 13:22)
constexpr uint32_t kAdsStanceIds[4] = {0x4898B86A, 0x4BD7CFBA, 0x76E084B5, 0x23793BFD};
constexpr int kAdsStanceKind[4] = {0, 2, 2, 2};
std::atomic<int> g_adsWant[4]{{-1}, {-1}, {-1}, {-1}}; // the last value the game asked for (-1 none yet)
// MOVE SPEED WATCH (2026-12-05, user: ADS locks the body to the aim but slows movement a lot; wants strafing at a natural
// speed, backward slower than sideways, sideways slightly slower than forward). Static trace: the game's logic (not the
// animation graph -- sending the graph ADS did not strafe) reads the stance back with GetStance GRB.exe+29D4B60 (anim
// variable 0x4898B86A = 1 and aiming flag 0x76E084B5 or 0x23793BFD -> 3 ADS; else variable 0 -> 0, 1 -> 2, 2 -> 1). The
// character animation driver (the push GRB.exe+2A3B120's this; its +0x600 = handle to the animation component whose
// +0x110 is the input object our stubs sit on) holds the speed controller at +0x220 (updated by GRB.exe+2A3AB50):
//   ctrl+0x20  handle to its data; data+0x28 = desired speed table, data+0x20 = the animations' own speed table
//   desired table: per stance {int mode, ptr} at +0x18/+0x20 (stance 0), +0x28/+0x30 (1, 2), +0x48/+0x50 (3) (mode
//     GRB.exe+29D5C30, default 4); speeds GRB.exe+29E1EC0(ctrl, var 0x6C7B0D3C, direction)
//   anim table: stance 0 +0x18, 1/2 +0x20, 3 +0x30; GRB.exe+29D4C10(ctrl)
//   speeds entry GRB.exe+29DFDF0: ptr +8 / +0x10 (ctrl+0x9C == 5 / not) -> +8 / +0x10 / +0x18 (gait 0x8ACFFE95 0/1/2) -> E;
//     var 0x6C7B0D3C 1: E+8 int (!0 -> constants E+0x38 / +0x3C) else curve handle E+0x10; 2: E+0x18 int (constants
//     E+0x40 / +0x44) else curve E+0x20; 3: curve E+0x28; 4: curve E+0x30. Curves are evaluated at the direction
//     GRB.exe+29D2040(ctrl, ctrl+0xC0) (the move against the facing) and the two results averaged.
//   mode 1 -> ctrl+0x30 = desired / animation speed (presumably the locomotion's play rate).
// Curve (GRB.exe+1CDCD0): +0x10 keys, +0x1A u16 count, key 32 bytes {int interp 0 step 1 linear 2 hermite, float x, float
// y, tangents}; +0x2C / +0x1C..+0x20 x clamp, +0x2D / +0x24..+0x28 y clamp. Handles: [h] valid when the int at h+0xC < 0.
// This logs the tables once (and again when they change) and the live values every second while moving.
uintptr_t g_msDriver = 0;
std::atomic<float> g_msSpeedSum{0.0f}, g_msSpeedTop{0.0f}; // the measured ground speed (IkFrame, m/s) while over 0.5 m/s
std::atomic<int> g_msSpeedN{0};
uintptr_t MsHandle(uintptr_t at)
{
    uintptr_t h = 0, p = 0;
    int32_t flag = 0;
    if (!Read(at, &h) || h < 0x10000 || !Read(h + 0xC, &flag) || flag >= 0 || !Read(h, &p) || p < 0x10000)
        return 0;
    return p;
}
void MsCurve(char* out, size_t n, uintptr_t curve)
{
    uint16_t count = 0;
    uintptr_t keys = 0;
    if (!curve || !Read(curve + 0x1A, &count) || !Read(curve + 0x10, &keys) || !keys)
    {
        snprintf(out, n, "none");
        return;
    }
    size_t used = static_cast<size_t>(snprintf(out, n, "%p %u keys", reinterpret_cast<void*>(curve), count));
    for (unsigned k = 0; k < count && k < 12 && used + 40 < n; ++k)
    {
        int32_t key[3] = {};
        if (!ReadBytes(keys + 32ull * k, key, sizeof(key)))
            break;
        float x = 0.0f, y = 0.0f;
        memcpy(&x, &key[1], 4);
        memcpy(&y, &key[2], 4);
        used += static_cast<size_t>(snprintf(out + used, n - used, " [%d %.3g -> %.3g]", key[0], x, y));
    }
}
void MsDumpEntries(const char* what, uintptr_t p)
{
    for (int st = 0; st < 2; ++st)
    {
        uintptr_t g = 0;
        if (!Read(p + 8 + 8ull * st, &g) || !g)
            continue;
        for (int gait = 0; gait < 3; ++gait)
        {
            uintptr_t e = 0;
            if (!Read(g + 8 + 8ull * gait, &e) || !e)
                continue;
            int32_t i8 = 0, i18 = 0;
            float c[4] = {};
            Read(e + 8, &i8);
            Read(e + 0x18, &i18);
            ReadBytes(e + 0x38, c, sizeof(c));
            char c1[600], c2[600], c3[600], c4[600];
            MsCurve(c1, sizeof(c1), MsHandle(e + 0x10));
            MsCurve(c2, sizeof(c2), MsHandle(e + 0x20));
            MsCurve(c3, sizeof(c3), MsHandle(e + 0x28));
            MsCurve(c4, sizeof(c4), MsHandle(e + 0x30));
            BPVR_LOG("move speed table %s, state %s, gait %d (%p): kind 1 %s (const %.3g %.3g) curve %s; kind 2 %s (const %.3g %.3g) curve %s; "
                     "kind 3 curve %s; kind 4 curve %s",
                     what, st ? "not 5" : "5", gait, reinterpret_cast<void*>(e), i8 ? "CONST" : "curve", c[0], c[1], c1, i18 ? "CONST" : "curve", c[2],
                     c[3], c2, c3, c4);
        }
    }
}
// A driver candidate: its +0x600 handle's animation component holds at +0x110 a pointer to the input object the stubs
// see (19:40 / 19:47 logs: rbx = driver, rdi = component+0x110, the stub's object = [component+0x110]).
bool MsMatches(uintptr_t cand, uintptr_t obj)
{
    const uintptr_t comp = MsHandle(cand + 0x600);
    uintptr_t inner = 0;
    return comp && (comp + 0x110 == obj || (Read(comp + 0x110, &inner) && inner == obj));
}
void GhDescribe(char* out, size_t n, uintptr_t obj); // GRAPH AT THE HIP, below
void MoveSpeedWatch(uintptr_t hookObj, const uint8_t* frame)
{
    const uintptr_t obj = hookObj, rcx = *reinterpret_cast<const uintptr_t*>(frame + 0xE0);
    auto matches = [&](uintptr_t c) { return MsMatches(c, obj) || MsMatches(c, rcx); };
    static int finds = 0;
    // The driver: the push's this, in one of the saved nonvolatile registers (rbx rbp rsi rdi r12-r15 at frame+0x90).
    uintptr_t drv = g_msDriver;
    if (drv && !matches(drv))
        drv = 0;
    if (!drv)
    {
        // (19:28 log: not in the registers -- the callers' frames above ours are searched too, 2 KB up from the home area.)
        const uintptr_t* regs = reinterpret_cast<const uintptr_t*>(frame + 0x90);
        int where = -1;
        for (int k = 0; k < 8 && !drv; ++k)
            if (regs[k] > 0x10000 && matches(regs[k]))
                drv = regs[k], where = k;
        const uintptr_t stack = reinterpret_cast<uintptr_t>(frame) + 0xE0;
        for (int k = 0; k < 256 && !drv; ++k)
        {
            uintptr_t v = 0;
            if (!Read(stack + 8ull * k, &v))
                break;
            if (v > 0x10000 && (v & 7) == 0 && matches(v))
                drv = v, where = 100 + k;
        }
        if (!drv)
        {
            if (finds++ < 3)
            {
                char line[900];
                size_t used = static_cast<size_t>(snprintf(line, sizeof(line), "move speed watch: no driver for input object %p; registers (handle +0x600):",
                                                           reinterpret_cast<void*>(obj)));
                for (int k = 0; k < 8 && used + 60 < sizeof(line); ++k)
                    used += static_cast<size_t>(snprintf(line + used, sizeof(line) - used, " %p (%p)", reinterpret_cast<void*>(regs[k]),
                                                         regs[k] > 0x10000 ? reinterpret_cast<void*>(MsHandle(regs[k] + 0x600)) : nullptr));
                BPVR_LOG("%s", line);
            }
            return;
        }
        BPVR_LOG("move speed watch: driver found at %s %d", where >= 100 ? "stack qword" : "register", where >= 100 ? where - 100 : where);
        g_msDriver = drv;
        BPVR_LOG("move speed watch: character animation driver %p (input object %p)", reinterpret_cast<void*>(drv), reinterpret_cast<void*>(obj));
    }
    const uintptr_t ctrl = drv + 0x220, data = MsHandle(ctrl + 0x20), in = MsHandle(drv + 0x600) + 0x110; // (the reads take component+0x110)
    const uintptr_t desired = data ? MsHandle(data + 0x28) : 0, anim = data ? MsHandle(data + 0x20) : 0;
    static uintptr_t dumped = 0;
    static int dumps = 0;
    if (desired && desired != dumped && dumps++ < 4)
    {
        dumped = desired;
        int32_t modes[4] = {};
        uintptr_t ptrs[4] = {};
        for (int s = 0; s < 4; ++s)
        {
            Read(desired + 0x18 + 0x10ull * s, &modes[s]);
            Read(desired + 0x20 + 0x10ull * s, &ptrs[s]);
        }
        uintptr_t aptr[4] = {};
        if (anim)
            for (int s = 0; s < 4; ++s)
                Read(anim + 0x18 + 8ull * s, &aptr[s]);
        BPVR_LOG("move speed tables: data %p desired %p (modes/ptrs: stance 0 %d %p, 1-2 %d %p, +0x38 %d %p, 3 %d %p) animation %p (stance 0 %p, "
                 "1-2 %p, +0x28 %p, 3 %p)",
                 reinterpret_cast<void*>(data), reinterpret_cast<void*>(desired), modes[0], reinterpret_cast<void*>(ptrs[0]), modes[1],
                 reinterpret_cast<void*>(ptrs[1]), modes[2], reinterpret_cast<void*>(ptrs[2]), modes[3], reinterpret_cast<void*>(ptrs[3]),
                 reinterpret_cast<void*>(anim), reinterpret_cast<void*>(aptr[0]), reinterpret_cast<void*>(aptr[1]), reinterpret_cast<void*>(aptr[2]),
                 reinterpret_cast<void*>(aptr[3]));
        const char* names[4] = {"desired stance 0", "desired stance 1-2", "desired +0x40", "desired stance 3"};
        for (int s = 0; s < 4; ++s)
            if (ptrs[s])
                MsDumpEntries(names[s], ptrs[s]);
        const char* anames[4] = {"animation stance 0", "animation stance 1-2", "animation +0x28", "animation stance 3"};
        for (int s = 0; s < 4; ++s)
            if (aptr[s])
                MsDumpEntries(anames[s], aptr[s]);
    }
    // The driver's movement mode block +0x2B8..+0x2CB, logged when it changes (the "strafe mode at the hip" test that
    // wrote its ADS request bytes / mode at the hip had no effect: removed; the watch shows whether the graph test moves it).
    {
        uint8_t blk[0x14] = {};
        if (ReadBytes(drv + 0x2B8, blk, sizeof(blk)))
        {
            static uint8_t last[0x14] = {};
            static bool have = false;
            static int logs = 0;
            if ((!have || memcmp(blk, last, sizeof(blk)) != 0) && logs++ < 300)
            {
                int32_t modeA = 0, modeB = 0;
                memcpy(&modeA, blk, 4);
                memcpy(&modeB, blk + 4, 4);
                BPVR_LOG("strafe mode watch: +0x2B8 %d, +0x2BC %d; bytes +0x2C0..+0x2C9: %u %u %u %u %u | %u %u %u %u %u; +0x2CA %u %u (game ADS "
                         "stance %d, shooter stance %d)",
                         modeA, modeB, blk[8], blk[9], blk[10], blk[11], blk[12], blk[13], blk[14], blk[15], blk[16], blk[17], blk[18], blk[19],
                         g_adsWant[0].load(std::memory_order_relaxed), settings::kShooterStance ? 1 : 0);
            }
            memcpy(last, blk, sizeof(last));
            have = true;
        }
    }
    // Live, every second while moving (the game's own functions, on the game's thread inside its push).
    static unsigned long long next = 0;
    static int lives = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next || lives >= 1500)
        return;
    next = now + 1000;
    using StanceFn = int (*)(uintptr_t);
    using DirFn = float (*)(uintptr_t, uintptr_t);
    using DesiredFn = float (*)(uintptr_t, int, float);
    using AnimFn = float (*)(uintptr_t);
    using ModeFn = int (*)(uintptr_t);
    using VarFn = void (*)(uintptr_t, uint32_t, void*);
    int v6c = 0, gait = 5;
    reinterpret_cast<VarFn>(Base() + 0xAE00D0)(in, 0x6C7B0D3C, &v6c);
    reinterpret_cast<VarFn>(Base() + 0xAE00D0)(in, 0x8ACFFE95, &gait);
    const float dir = reinterpret_cast<DirFn>(Base() + 0x29D2040)(ctrl, ctrl + 0xC0);
    const float want = reinterpret_cast<DesiredFn>(Base() + 0x29E1EC0)(ctrl, v6c, dir);
    const float own = reinterpret_cast<AnimFn>(Base() + 0x29D4C10)(ctrl);
    const int stance = reinterpret_cast<StanceFn>(Base() + 0x29D4B60)(drv);
    const int mode = reinterpret_cast<ModeFn>(Base() + 0x29D5C30)(ctrl);
    float ratio = 0.0f;
    int32_t state = 0;
    float move[4] = {};
    Read(ctrl + 0x30, &ratio);
    Read(ctrl + 0x9C, &state);
    ReadBytes(ctrl + 0xC0, move, sizeof(move));
    if (want == 0.0f && own == 0.0f && fabsf(move[0]) + fabsf(move[1]) + fabsf(move[2]) < 1e-4f)
        return;
    ++lives;
    char graph[1700];
    GhDescribe(graph, sizeof(graph), hookObj);
    BPVR_LOG("move speed (1 s): stance %d mode %d var6C7B %d gait %d state %d move %.2f %.2f %.2f %.2f direction %.3f desired %.3f animation %.3f "
             "rate %.3f; %s",
             stance, mode, v6c, gait, state, move[0], move[1], move[2], move[3], dir, want, own, ratio, graph);
}
// AIM OFFSET INPUTS (2026-12-03 14:52 log: with the stance dropped the root still turns / shifts in first-person ADS):
// GRB.exe+2A17090 sends the aim's yaw off the body's (driver -(+0x194) - (+0x1A4), deg) as 0x195903AD / 0x82169F23
// (0..360), its pitch (+0x198) as 0xC30E66EF, the look's (+0x19C / +0x1A0) as 0x61E32BE5 / 0xFB1A35D9 and 0x5D0C325D /
// 0xF2040835; the push GRB.exe+2A3B120 another pair from +0xF4 / +0x104 and +0xF8: 0x2B1D2D2C / 0x886AE32B. Outside ADS
// the body follows the aim (< 1 deg); in ADS it doesn't (24-35 deg). Last values kept for the ADS root trace (the
// ADS aim offset hold test that dropped them had no effect: removed).
constexpr int kAimInYaw = 5, kAimInCount = 10;
constexpr uint32_t kAimInIds[kAimInCount] = {0x195903AD, 0x82169F23, 0x2B1D2D2C, 0x61E32BE5, 0xFB1A35D9,  // yaw
                                            0xC30E66EF, 0x886AE32B, 0x5D0C325D, 0xF2040835, 0x098BA06D}; // pitch; 9 logged only
std::atomic<float> g_aimIn[kAimInCount];
alignas(8) volatile uintptr_t g_sigOrigCell[kSigKinds] = {}; // the slots the stubs go on to (read by the stubs)
uintptr_t g_sigStub[kSigKinds] = {};
uintptr_t g_sigVt[kSigSlots + 1] = {}; // our copy of the object's table ([0] = the RTTI locator)
uintptr_t g_sigVtOrig = 0;
std::atomic<uintptr_t> g_sigObject{0};
std::atomic<uintptr_t> g_sigBlockedAction{0}; // the action whose animation we dropped (the seat finishes it)

// SHOOTER STANCE (settings::kShooterStance; 2026-12-05, from the "graph at the hip" test -- user: "setting one gives us
// the ADS stance movement animations but does not affect speed, so go ahead and change that setting to permanent
// shooter stance"). The game pushes these graph inputs only when its value differs from what it reads back (the stance
// push GRB.exe+2A3B120 compares with GetStance, the speed level with its read), so rewriting its pushes alone never
// reaches the graph at the hip. Instead, each frame (from the aim offset push, GRB.exe+2A17090) the graph's own value is
// read and, when it isn't ours, set -- both with the input object's ORIGINAL slots (g_sigOrigCell: +0x20 variable, +0x30
// flag, +0x90 / +0xA0 reads; not the wrappers GRB.exe+AF6460 / AF65C0 / AE00D0 / AE03A0, which call through the object's
// table, i.e. our stubs). The game's own pushes of a forced input are recorded and rewritten to ours; its reads of it
// (the stubs) are answered with its own value, so its logic stays at the hip. Inputs: 0 variable 0x4898B86A (stance: 2
// hip, 1 ADS, 0 other), 1 flag 0x4BD7CFBA (stance 2 / 3), 2 flag 0x76E084B5 (aiming; the 20:53 ADS presses set
// 0x4BD7CFBA and this one, not 0x23793BFD), 3 variable 0x6C7B0D3C (speed level 0 idle, 1 walk, 2 run, 3 sprint; only
// tracked, for the sprint let-go). The 21:02 test (user): the ADS movement animations at the hip, the speed unchanged --
// the graph picks the animations, the logic sets the speed.
constexpr int kGhCount = 4;
constexpr uint32_t kGhId[kGhCount] = {0x4898B86A, 0x4BD7CFBA, 0x76E084B5, 0x6C7B0D3C};
constexpr bool kGhIsFlag[kGhCount] = {false, true, true, false};
std::atomic<int> g_ghGame[kGhCount]{{-1}, {-1}, {-1}, {-1}}; // the game's own value (its last push, or the graph's while not forced)
std::atomic<bool> g_ghForced[kGhCount]{};                    // forced as of the last frame
std::atomic<int> g_ghResets{0};                               // times the graph's value wasn't ours (since the last 1 s log)

int GhIndex(uint32_t id)
{
    for (int i = 0; i < kGhCount; ++i)
        if (kGhId[i] == id)
            return i;
    return -1;
}

// The shooter stance applies now: a gun in the hands, the game in its hip or ADS stance, not sprinting.
bool GhShooterActive()
{
    if (!settings::kShooterStance) // (third person too: a per-profile setting since 2026-12-06)
        return false;
    if (!g_holdInHands.load(std::memory_order_relaxed) || GetTickCount64() - g_holdInHandsTick.load(std::memory_order_relaxed) > 250)
        return false;
    const int stance = g_ghGame[0].load(std::memory_order_relaxed);
    return (stance == 1 || stance == 2) && g_ghGame[3].load(std::memory_order_relaxed) != 3;
}

// The game's own ADS (LT) at the hip's speed: CUSTOM MOVE SPEEDS without the Shooter Stance. (The OPTIC ADS TEST's mode 4
// also used it with the Shooter Stance -- retired 2026-12-09, tools/diagnostics/optic_tests.cpp.)
bool RealAdsHipSpeed()
{
    return settings::kMoveSpeedCustom && g_adsWant[0].load(std::memory_order_relaxed) == 1 &&
           !settings::kShooterStance;
}

// CUSTOM ADS STATE (part of settings::kShooterStance since 2026-12-06): the sights lined up (ADS from alignment, which no longer holds LT
// then) with a gun in the hands, the game at the hip (or in its own ADS from LT), not sprinting.
bool CustomAdsActive()
{
    if (!settings::kShooterStance || !settings::kAdsFromAlignment || !g_adsWanted.load(std::memory_order_relaxed))
        return false;
    if (!g_holdInHands.load(std::memory_order_relaxed) || GetTickCount64() - g_holdInHandsTick.load(std::memory_order_relaxed) > 250)
        return false;
    const int stance = g_ghGame[0].load(std::memory_order_relaxed);
    return (stance == 1 || stance == 2) && g_ghGame[3].load(std::memory_order_relaxed) != 3;
}

// Our value for input i now, -1 = the game's.
float MoveStickLength(); // CUSTOM MOVE SPEEDS, below
int GhForcedValue(int i)
{
    if (i <= 2)
        return GhShooterActive() || CustomAdsActive() ? 1 : -1;
    // ADS RUN LEVEL (CUSTOM MOVE SPEEDS; 22:0x log: in ADS the game asks for speed level 1, walk, even at full stick --
    // the hip asks 2, run -- so "1 = the run speed" was the walk): the graph gets run while the game asks walk in ADS
    // with the stick past 0.7; the game's logic keeps reading its own walk. (Not with the custom ADS state: the game's
    // ADS is left as it is.)
    if (i == 3 && RealAdsHipSpeed() &&
        g_ghGame[3].load(std::memory_order_relaxed) == 1 && MoveStickLength() >= 0.7f)
        return 2;
    return -1;
}

// The graph's own value (the original read slot), -1 if it can't be read.
int GhGraphValue(uintptr_t obj, int i)
{
    const uintptr_t cell = g_sigOrigCell[kGhIsFlag[i] ? 4 : 3];
    if (!obj || !cell)
        return -1;
    using ReadFn = uint64_t (*)(uintptr_t, uint32_t, void*);
    if (kGhIsFlag[i])
    {
        uint8_t v = 0xFF;
        reinterpret_cast<ReadFn>(cell)(obj, kGhId[i], &v);
        return v == 0xFF ? -1 : (v != 0 ? 1 : 0);
    }
    int32_t v = -1;
    reinterpret_cast<ReadFn>(cell)(obj, kGhId[i], &v);
    return v;
}

void GhSetGraph(uintptr_t obj, int i, int v)
{
    const uintptr_t cell = g_sigOrigCell[kGhIsFlag[i] ? 2 : 0];
    if (!obj || !cell || v < 0)
        return;
    using SetFn = uint64_t (*)(uintptr_t, uint32_t, uint64_t, uint64_t, void*);
    reinterpret_cast<SetFn>(cell)(obj, kGhId[i], kGhIsFlag[i] ? static_cast<uint64_t>(v != 0) : static_cast<uint64_t>(static_cast<uint32_t>(v)), 0, nullptr);
}

// Each frame, on the game thread (obj = the input object the stubs sit on).
void GdFrame(uintptr_t obj); // GRAPH INPUT DIFF, below
void GhApply(uintptr_t obj)
{
    static int logs = 0;
    for (int i = 0; i < kGhCount; ++i)
    {
        const int f = GhForcedValue(i);
        const bool before = g_ghForced[i].load(std::memory_order_relaxed);
        if (f < 0)
        {
            if (before)
            {
                // Back to the game's value (the graph has ours).
                const int game = g_ghGame[i].load(std::memory_order_relaxed);
                GhSetGraph(obj, i, game);
                g_ghForced[i].store(false, std::memory_order_relaxed);
                if (logs++ < 200)
                    BPVR_LOG("shooter stance: input 0x%08X back to the game's %d (game stance %d, speed level %d)", kGhId[i], game, g_ghGame[0].load(),
                             g_ghGame[3].load());
            }
            continue;
        }
        const int graph = GhGraphValue(obj, i);
        if (!before)
        {
            // The graph holds the game's value until now.
            if (graph >= 0)
                g_ghGame[i].store(graph, std::memory_order_relaxed);
            g_ghForced[i].store(true, std::memory_order_relaxed);
            if (logs++ < 200)
                BPVR_LOG("shooter stance: input 0x%08X forced to %d (the game's %d)", kGhId[i], f, graph);
        }
        else if (graph != f)
            g_ghResets.fetch_add(1, std::memory_order_relaxed);
        if (graph != f)
            GhSetGraph(obj, i, f);
    }
    GdFrame(obj); // (GRAPH INPUT DIFF)
}

// The game's push of a forced input (kinds 0 / 2, before its slot): recorded, then rewritten to ours.
void GhOnPush(uint32_t id, int kind, uint8_t* frame)
{
    const int i = GhIndex(id);
    if (i < 0 || (kind == 2) != kGhIsFlag[i])
        return;
    uint64_t* r8 = reinterpret_cast<uint64_t*>(frame + 0xF0);
    const int v = kGhIsFlag[i] ? static_cast<int>(static_cast<uint8_t>(*r8) != 0) : static_cast<int>(static_cast<uint32_t>(*r8));
    g_ghGame[i].store(v, std::memory_order_relaxed);
    const int f = GhForcedValue(i);
    if (f >= 0 && f != v)
        *r8 = kGhIsFlag[i] ? static_cast<uint64_t>(f != 0) : static_cast<uint64_t>(static_cast<uint32_t>(f));
}

// GETSTANCE PER CALLER (settings::kMoveSpeedCustom, kAdsFacingTest; 2026-12-05, user: "how does our state 1 differ from the
// game's functions for setting ADS state? That should be where we can learn to manipulate movement speed and locking
// the root to the forward direction through the game code"). GetStance GRB.exe+29D4B60 reads flag 0x76E084B5, flag
// 0x23793BFD, then variable 0x4898B86A through the read stubs (3 = variable 1 and a flag). At the first read the stack
// is walked (RtWalk) to the GetStance call it belongs to; the two later reads of that call use the answer. The 36 call
// sites (GRB.exe+ the CALL; returns +5, checked once at run time: E8 to GetStance):
//   0 the stance machinery (never changed): SetStance 2A1E040, the push 2A3B120 (two), GRB.exe+2A23B40 (writes +0x650)
//   1 the movement speed factor GRB.exe+35A8C30 (posture stat x, in ADS, stat [GRB.exe+5B5E990] x the gun's +0xE4;
//     used by the movement step GRB.exe+3616470 and GRB.exe+35FBC40)
//   2 GRB.exe+2A32780 (+0xE8 from "stance 2 / 3", then a transform into +0x70..+0xA8)
//   3 the locomotion speed controller (29D4C10 animation speed, 29D5C30 mode, 29E1EC0 desired, 29E2050)
//   4 the others
struct GhSite
{
    uint32_t call;
    int8_t group;
};
constexpr GhSite kGhSites[] = {
    {0x2A1E058, 0}, {0x2A3B1DD, 0}, {0x2A3B238, 0}, {0x2A2430D, 0}, {0x35A8CD3, 1}, {0x2A333E7, 2}, {0x29D4CB0, 3}, {0x29D5C40, 3},
    {0x29E1F38, 3}, {0x29E209E, 3}, {0x1F0FEDD, 4}, {0x224C081, 4}, {0x29CCEC2, 4}, {0x29EDAF0, 4}, {0x2A3D1D2, 4}, {0x2A62559, 4},
    {0x2FFCCE5, 4}, {0x31CE28C, 4}, {0x348B64E, 4}, {0x35042E3, 4}, {0x3504BA0, 4}, {0x3505249, 4}, {0x3507068, 4}, {0x35072CA, 4},
    {0x3535DF5, 4}, {0x353B5B6, 4}, {0x35418F2, 4}, {0x354E6F5, 4}, {0x354F21A, 4}, {0x35799A0, 4}, {0x357B5F5, 4}, {0x35DA7B3, 4},
    {0x35F3F89, 4}, {0x3613D3F, 4}, {0x36148BA, 4}, {0x3614945, 4},
};
constexpr int kGhSiteCount = static_cast<int>(sizeof(kGhSites) / sizeof(kGhSites[0]));
constexpr uintptr_t kGetStance = 0x29D4B60, kGetStanceEnd = 0x29D4B60 + 154;
thread_local int t_ghSite = -1; // the GetStance call being read (index into kGhSites), -1 none
std::atomic<int> g_ghSiteHits[kGhSiteCount];
std::atomic<int> g_ghSiteAnswered[kGhSiteCount];
std::atomic<long long> g_ghWalkTicks{0}; // QPC ticks spent finding GetStance's caller (since the last 1 s log)

bool GhSitesChecked()
{
    static int state = 0; // 0 unchecked, 1 ok
    if (state)
        return true;
    int bad = 0;
    for (int k = 0; k < kGhSiteCount; ++k)
    {
        uint8_t op = 0;
        int32_t rel = 0;
        const uintptr_t at = Base() + kGhSites[k].call;
        if (!Read(at, &op) || !Read(at + 1, &rel) || op != 0xE8 || at + 5 + static_cast<intptr_t>(rel) != Base() + kGetStance)
        {
            ++bad;
            BPVR_LOG("getstance per caller: GRB.exe+%X is not a call to GetStance (byte %02X)", kGhSites[k].call, op);
        }
    }
    BPVR_LOG("getstance per caller: %d call sites checked, %d not a direct call", kGhSiteCount, bad);
    state = 1;
    return true;
}

// The GetStance call this read belongs to, -1 if it isn't one of the table's.
__declspec(noinline) int GhFindSite()
{
    static const bool checked = GhSitesChecked();
    (void)checked;
    uintptr_t frames[10];
    const int n = RtWalk(frames, 10);
    const uintptr_t base = Base();
    for (int k = 0; k + 1 < n; ++k)
        if (frames[k] >= base + kGetStance && frames[k] < base + kGetStanceEnd)
        {
            const uintptr_t ret = frames[k + 1];
            for (int s = 0; s < kGhSiteCount; ++s)
                if (ret == base + kGhSites[s].call + 5)
                    return s;
            return -1;
        }
    return -1;
}

// What this GetStance call is told: -1 the default, 1 hip (variable 2), 3 ADS (variable 1 + aiming flag).
int GhSiteAnswer(int site)
{
    if (site < 0)
        return -1;
    const int group = kGhSites[site].group;
    if (group == 1)
        return RealAdsHipSpeed() ? 1 : -1; // (the game in ADS)
    return -1; // (the ADS facing test, groups 2-4 told ADS at the hip, was removed 2026-12-06: no forward facing while moving)
}

// CUSTOM MOVE SPEEDS (settings::kMoveSpeedCustom and the six multipliers; 2026-12-05, user: "a speed setting for two
// modes, ADS and Default, split into forward, lateral, and backwards multipliers. All 0-1 where 1 is the game's max
// running speed (not sprint speed)"). The movement step GRB.exe+3616470 (and GRB.exe+35FBC40, the driver's +0x6C0 speed
// for the animation) scales the move by GRB.exe+35A8C30(driver, speed level 0x6C7B0D3C, posture 0x8ACFFE95):
//   the posture's speed stat [GRB.exe+5B5E928] stand / [5B5E920] crouch / [5B5E918] prone, x [5B5E930] at speed
//   level 3 (sprint), x [5B5E990] (ADS) and the gun's ADS mobility (+0xE4) when GetStance says 3.
// Stats are read with GRB.exe+26DA490(stats, descriptor): the entity's stat component (GRB.exe+20AA220(entity), the
// entity = GRB.exe+295B480(driver)) +0x48 -> slot +0xE0(object, descriptor) -> float, else the descriptor's +0x28.
// The player's stat object gets its own vtable copy with +0xE0 wrapped: a posture speed stat comes back x g_moveMult
// (this frame's: forward / lateral / backward of the mode blended by the stick's direction, the stick the game gets,
// relative to the view; 1 while sprinting). The posture stat is read just before the speed factor's GetStance, so it
// marks the thread (t_speedPending): that GetStance call, checked with a stack walk, is answered "hip" while the game is
// in ADS -- no ADS slowdown, 1 = the run speed in ADS too.
std::atomic<float> g_moveStickX{0.0f}, g_moveStickY{0.0f};
std::atomic<float> g_moveMult{1.0f};
using StatFn = float (*)(void*, uintptr_t, uintptr_t, uintptr_t);
constexpr int kStatSlots = 256;
uintptr_t g_statVtCopy[kStatSlots + 1] = {};
uintptr_t g_statVtOrig = 0;
StatFn g_origStat = nullptr;
std::atomic<uintptr_t> g_statObject{0};
constexpr int kStatCount = 5;
constexpr uintptr_t kStatDescAt[kStatCount] = {0x5B5E928, 0x5B5E920, 0x5B5E918, 0x5B5E930, 0x5B5E990}; // stand crouch prone sprint ADS
std::atomic<uintptr_t> g_statDesc[kStatCount];
std::atomic<float> g_statLast[kStatCount]; // the game's own values, last read
std::atomic<int> g_speedScaled{0}, g_speedHipAnswered{0}, g_speedMismatch{0};
thread_local bool t_speedPending = false;

float StatHook(void* self, uintptr_t desc, uintptr_t a3, uintptr_t a4)
{
    const float r = g_origStat(self, desc, a3, a4);
    if (reinterpret_cast<uintptr_t>(self) != g_statObject.load(std::memory_order_relaxed) || !desc)
        return r;
    int k = -1;
    for (int i = 0; i < kStatCount; ++i)
        if (desc == g_statDesc[i].load(std::memory_order_relaxed))
        {
            k = i;
            break;
        }
    if (k < 0)
    {
        t_speedPending = false; // (another stat: not the speed factor)
        return r;
    }
    g_statLast[k].store(r, std::memory_order_relaxed);
    if (k > 2)
        return r; // (sprint / ADS: kept)
    t_speedPending = true;
    if (!settings::kMoveSpeedCustom)
        return r;
    g_speedScaled.fetch_add(1, std::memory_order_relaxed);
    return r * g_moveMult.load(std::memory_order_relaxed);
}

float MoveStickLength()
{
    const float x = g_moveStickX.load(std::memory_order_relaxed), y = g_moveStickY.load(std::memory_order_relaxed);
    return sqrtf(x * x + y * y);
}

void StoreMoveStick(float x, float y)
{
    g_moveStickX.store(x, std::memory_order_relaxed);
    g_moveStickY.store(y, std::memory_order_relaxed);
}

// Each frame on the game thread: this frame's multiplier; the stat object hooked (looked up again every 2 s).
void MoveSpeedFrame()
{
    {
        static float last = 1.0f;
        float m = 1.0f;
        // CUSTOM ADS STATE: the ADS multipliers are its, and the game's own ADS (LT) keeps its own speed.
        const bool gameAds = g_adsWant[0].load(std::memory_order_relaxed) == 1;
        if (settings::kMoveSpeedCustom && g_ghGame[3].load(std::memory_order_relaxed) != 3 && !(settings::kShooterStance && gameAds))
        {
            const float x = g_moveStickX.load(std::memory_order_relaxed), y = g_moveStickY.load(std::memory_order_relaxed);
            const float len = sqrtf(x * x + y * y);
            if (len > 0.15f)
            {
                const float dx = x / len, dy = y / len;
                const bool ads = settings::kShooterStance ? CustomAdsActive() : gameAds;
                const float f = ads ? settings::kAdsSpeedForward : settings::kMoveSpeedForward;
                const float l = ads ? settings::kAdsSpeedLateral : settings::kMoveSpeedLateral;
                const float b = ads ? settings::kAdsSpeedBackward : settings::kMoveSpeedBackward;
                m = (dy >= 0.0f ? f : b) * dy * dy + l * dx * dx;
            }
            else
                m = last; // (stopping: no jump)
        }
        last = std::clamp(m, 0.0f, 1.0f);
        g_moveMult.store(last, std::memory_order_relaxed);
    }
    const uintptr_t drv = g_msDriver;
    static unsigned long long next = 0;
    const unsigned long long now = GetTickCount64();
    if (!drv || now < next)
        return;
    next = now + 2000;
    using OneFn = uintptr_t (*)(uintptr_t);
    const uintptr_t entity = reinterpret_cast<OneFn>(Base() + 0x295B480)(drv);
    const uintptr_t stats = entity ? reinterpret_cast<OneFn>(Base() + 0x20AA220)(entity) : 0;
    uintptr_t object = 0, vt = 0;
    static int warned = 0;
    if (!stats || !Read(stats + 0x48, &object) || object < 0x10000 || !Read(object, &vt) || !vt)
    {
        if (warned++ < 3)
            BPVR_LOG("custom move speeds: no stat object (driver %p, entity %p, stat component %p, +0x48 %p): speeds not applied",
                     reinterpret_cast<void*>(drv), reinterpret_cast<void*>(entity), reinterpret_cast<void*>(stats), reinterpret_cast<void*>(object));
        return;
    }
    for (int i = 0; i < kStatCount; ++i)
    {
        uintptr_t d = 0;
        Read(Base() + kStatDescAt[i], &d);
        g_statDesc[i].store(d, std::memory_order_relaxed);
    }
    const uintptr_t mine = reinterpret_cast<uintptr_t>(&g_statVtCopy[1]);
    if (vt == mine)
    {
        g_statObject.store(object, std::memory_order_relaxed);
        return;
    }
    if (vt < Base() || vt >= Base() + 0x8000000)
        return;
    if (g_statVtOrig && g_statVtOrig != vt)
    {
        if (warned++ < 3)
            BPVR_LOG("custom move speeds: the stat object's vtable is now GRB.exe+%llX (copy made of GRB.exe+%llX): not hooking it",
                     static_cast<unsigned long long>(vt - Base()), static_cast<unsigned long long>(g_statVtOrig - Base()));
        return;
    }
    if (!g_statVtOrig)
    {
        uintptr_t copy[kStatSlots + 1];
        if (!ReadBytes(vt - 8, copy, sizeof(copy)))
            return;
        g_origStat = reinterpret_cast<StatFn>(copy[1 + 0xE0 / 8]);
        copy[1 + 0xE0 / 8] = reinterpret_cast<uintptr_t>(&StatHook);
        memcpy(g_statVtCopy, copy, sizeof(copy));
        g_statVtOrig = vt;
    }
    g_statObject.store(object, std::memory_order_relaxed);
    if (WriteBytes(object, &mine, sizeof(mine)))
        BPVR_LOG("custom move speeds: the player's stat object %p (stat component %p +0x48, vtable GRB.exe+%llX, slot +0xE0 = GRB.exe+%llX) now goes "
                 "through ours; descriptors stand %p crouch %p prone %p sprint %p ADS %p",
                 reinterpret_cast<void*>(object), reinterpret_cast<void*>(stats), static_cast<unsigned long long>(vt - Base()),
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_origStat) - Base()), reinterpret_cast<void*>(g_statDesc[0].load()),
                 reinterpret_cast<void*>(g_statDesc[1].load()), reinterpret_cast<void*>(g_statDesc[2].load()), reinterpret_cast<void*>(g_statDesc[3].load()),
                 reinterpret_cast<void*>(g_statDesc[4].load()));
}

// The graph values and the game's, for the 1 s log.
void GhDescribe(char* out, size_t n, uintptr_t obj)
{
    char sites[700] = "";
    size_t used = 0;
    for (int s = 0; s < kGhSiteCount && used + 24 < sizeof(sites); ++s)
    {
        const int hits = g_ghSiteHits[s].exchange(0), answered = g_ghSiteAnswered[s].exchange(0);
        if (hits)
            used += static_cast<size_t>(snprintf(sites + used, sizeof(sites) - used, " %X:%d/%d", kGhSites[s].call, answered, hits));
    }
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double walkMs = 1000.0 * static_cast<double>(g_ghWalkTicks.exchange(0)) / static_cast<double>(freq.QuadPart);
    // The measured ground speed and the driver's speed fields (the movement scalar GRB.exe+29E1E90 = +0x6B4, or +0x250
    // when that is the sentinel, x +0x6C0; +0x6BC the other path's; +0x1A16 the movement step's flags).
    const int sn = g_msSpeedN.exchange(0);
    const float avg = sn ? g_msSpeedSum.exchange(0.0f) / static_cast<float>(sn) : 0.0f, top = g_msSpeedTop.exchange(0.0f);
    float f6b4 = 0.0f, f250 = 0.0f, f6c0 = 0.0f, f6bc = 0.0f;
    uint8_t b1a16 = 0;
    if (const uintptr_t d = g_msDriver)
    {
        Read(d + 0x6B4, &f6b4);
        Read(d + 0x250, &f250);
        Read(d + 0x6C0, &f6c0);
        Read(d + 0x6BC, &f6bc);
        Read(d + 0x1A16, &b1a16);
    }
    const int head = snprintf(out, n, "measured %.2f m/s (top %.2f, %d frames); driver +0x6B4 %.3f +0x250 %.3f +0x6C0 %.3f +0x6BC %.3f +0x1A16 %02X; ",
                              avg, top, sn, f6b4, f250, f6c0, f6bc, b1a16);
    if (head < 0 || static_cast<size_t>(head) >= n)
        return;
    out += head;
    n -= static_cast<size_t>(head);
    snprintf(out, n, "move x%.2f (stick %.2f %.2f, %s; game stats stand %.3f crouch %.3f prone %.3f sprint %.3f ADS %.3f; scaled %d, speed factor "
                     "told hip %d, not it %d); shooter stance %d: graph stance %d flags %d %d, game's %d %d %d level %d, re-set %d; GetStance calls "
                     "(answered/all by GRB.exe+ call, %.2f ms finding them):%s",
             g_moveMult.load(), g_moveStickX.load(), g_moveStickY.load(), CustomAdsActive() ? "custom ADS" : g_adsWant[0].load() == 1 ? "ADS" : "default", g_statLast[0].load(),
             g_statLast[1].load(), g_statLast[2].load(), g_statLast[3].load(), g_statLast[4].load(), g_speedScaled.exchange(0),
             g_speedHipAnswered.exchange(0), g_speedMismatch.exchange(0), GhShooterActive() ? 1 : 0, GhGraphValue(obj, 0), GhGraphValue(obj, 1),
             GhGraphValue(obj, 2), g_ghGame[0].load(), g_ghGame[1].load(), g_ghGame[2].load(), g_ghGame[3].load(), g_ghResets.exchange(0), walkMs, sites);
}

// GRAPH INPUT DIFF (2026-12-06, user: "the 0-1 is the regular ADS speed modifier, not the hip speed" -- the ADS 1 must
// be the hip run). The movement is the graph's root motion x the posture stat (the movement step GRB.exe+3616470); the
// speed controller's rate ctrl+0x30 (desired / animation speed) is used only in desired-table mode 1 (GRB.exe+2A3AB50,
// the mode's only caller), and ADS is mode 2 (09:38 log: "rate 1.000", desired 1.5 unused). In ADS the graph walks even
// with speed level 2 forced, while the hip with the same three stance inputs ran in the ADS pose (the shooter stance
// mask test, masks 5 / 7). So some other graph input differs: every input the game pushes is recorded while moving
// (stick past 0.7, not sprinting) at the hip (bucket 0) and in the game's ADS (bucket 1) -- variables and flags also
// read back from the graph each second -- and the ones that differ are logged every 20 s.
struct GdEntry
{
    std::atomic<uint32_t> id{0};
    std::atomic<int> kind{-1};
    std::atomic<uintptr_t> ret{0};
    std::atomic<unsigned> seen{0};       // bit per bucket
    std::atomic<uint32_t> last[2]{};     // variables / flags: the last value
    std::atomic<float> lo[2]{}, hi[2]{}; // floats: the range
};
constexpr int kGdSlots = 2048;
GdEntry g_gd[kGdSlots];
std::atomic<int> g_gdRecords[2]{};

int GdBucket()
{
    if (g_ghGame[3].load(std::memory_order_relaxed) == 3 || MoveStickLength() < 0.7f)
        return -1;
    return g_adsWant[0].load(std::memory_order_relaxed) == 1 ? 1 : 0;
}

GdEntry* GdFind(uint32_t id, int kind, bool add)
{
    const unsigned h = (id * 2654435761u) >> 21;
    for (int k = 0; k < 64; ++k)
    {
        GdEntry& e = g_gd[(h + k) & (kGdSlots - 1)];
        uint32_t cur = e.id.load(std::memory_order_acquire);
        if (cur == 0)
        {
            if (!add)
                return nullptr;
            if (e.id.compare_exchange_strong(cur, id))
            {
                e.kind.store(kind);
                return &e;
            }
        }
        if (cur == id && e.kind.load(std::memory_order_relaxed) == kind)
            return &e;
    }
    return nullptr;
}

void GdStore(GdEntry& e, int b, int kind, uint32_t bits)
{
    if (kind == 1)
    {
        float x = 0.0f;
        memcpy(&x, &bits, 4);
        if (!(e.seen.load(std::memory_order_relaxed) & (1u << b)))
            e.lo[b].store(x), e.hi[b].store(x);
        else
        {
            if (x < e.lo[b].load(std::memory_order_relaxed))
                e.lo[b].store(x);
            if (x > e.hi[b].load(std::memory_order_relaxed))
                e.hi[b].store(x);
        }
    }
    e.last[b].store(bits, std::memory_order_relaxed);
    e.seen.fetch_or(1u << b, std::memory_order_relaxed);
}

// A push (kinds 0-2, after GhOnPush's rewrite: what the graph gets).
void GdPush(uint32_t id, int kind, const uint8_t* frame)
{
    const int b = GdBucket();
    if (b < 0)
        return;
    GdEntry* e = GdFind(id, kind, true);
    if (!e)
        return;
    uint32_t bits = 0;
    if (kind == 1)
        memcpy(&bits, frame + 0x50, 4);
    else
    {
        const uint64_t r8 = *reinterpret_cast<const uint64_t*>(frame + 0xF0);
        bits = kind == 2 ? static_cast<uint32_t>(static_cast<uint8_t>(r8) != 0) : static_cast<uint32_t>(r8);
    }
    uintptr_t none = 0;
    e->ret.compare_exchange_strong(none, *reinterpret_cast<const uintptr_t*>(frame + 0xD8));
    GdStore(*e, b, kind, bits);
    g_gdRecords[b].fetch_add(1, std::memory_order_relaxed);
}

// Each frame from GhApply: the graph's variables / flags read back once a second; the differences every 20 s.
void GdFrame(uintptr_t obj)
{
    static unsigned long long nextRead = 0, nextDump = 0;
    static int dumps = 0, lastRecords[2] = {};
    const unsigned long long now = GetTickCount64();
    const int b = GdBucket();
    if (b >= 0 && now >= nextRead && obj)
    {
        nextRead = now + 1000;
        using ReadFn = uint64_t (*)(uintptr_t, uint32_t, void*);
        for (GdEntry& e : g_gd)
        {
            const uint32_t id = e.id.load(std::memory_order_acquire);
            const int kind = e.kind.load(std::memory_order_relaxed);
            if (!id || (kind != 0 && kind != 2))
                continue;
            const uintptr_t cell = g_sigOrigCell[kind == 2 ? 4 : 3];
            if (!cell)
                continue;
            if (kind == 2)
            {
                uint8_t v = 0xFF;
                reinterpret_cast<ReadFn>(cell)(obj, id, &v);
                if (v != 0xFF)
                    GdStore(e, b, kind, v != 0);
            }
            else
            {
                int32_t v = INT32_MIN;
                reinterpret_cast<ReadFn>(cell)(obj, id, &v);
                if (v != INT32_MIN)
                    GdStore(e, b, kind, static_cast<uint32_t>(v));
            }
        }
    }
    if (now < nextDump || dumps >= 8)
        return;
    const int r0 = g_gdRecords[0].load(), r1 = g_gdRecords[1].load();
    if (r0 - lastRecords[0] < 200 || r1 - lastRecords[1] < 200)
        return;
    nextDump = now + 20000;
    lastRecords[0] = r0, lastRecords[1] = r1;
    ++dumps;
    char line[1800];
    size_t used = 0;
    int listed = 0, part = 0, same = 0;
    auto flush = [&](bool last) {
        if (used || last)
            BPVR_LOG("graph input diff #%d part %d (hip / ADS, running; floats as ranges): %s%s", dumps, ++part, line,
                     last ? (used ? "; end" : "end") : "");
        used = 0;
        line[0] = 0;
    };
    line[0] = 0;
    for (GdEntry& e : g_gd)
    {
        const uint32_t id = e.id.load(std::memory_order_acquire);
        if (!id)
            continue;
        const int kind = e.kind.load(std::memory_order_relaxed);
        const unsigned seen = e.seen.load(std::memory_order_relaxed);
        char a[48] = "-", c[48] = "-";
        bool differs = seen != 3;
        if (kind == 1)
        {
            const float l0 = e.lo[0].load(), h0 = e.hi[0].load(), l1 = e.lo[1].load(), h1 = e.hi[1].load();
            if (seen & 1)
                snprintf(a, sizeof(a), "%.3g..%.3g", l0, h0);
            if (seen & 2)
                snprintf(c, sizeof(c), "%.3g..%.3g", l1, h1);
            if (seen == 3)
            {
                const float eps = 0.02f * (1.0f + std::max(std::max(fabsf(l0), fabsf(h0)), std::max(fabsf(l1), fabsf(h1))));
                differs = h0 < l1 - eps || h1 < l0 - eps || fabsf((h0 - l0) - (h1 - l1)) > 10.0f * eps;
            }
        }
        else
        {
            const uint32_t v0 = e.last[0].load(), v1 = e.last[1].load();
            if (seen & 1)
                snprintf(a, sizeof(a), "%d", static_cast<int>(v0));
            if (seen & 2)
                snprintf(c, sizeof(c), "%d", static_cast<int>(v1));
            if (seen == 3)
                differs = v0 != v1;
        }
        if (!differs)
        {
            ++same;
            continue;
        }
        const uintptr_t r = e.ret.load();
        char item[200];
        const int n = snprintf(item, sizeof(item), "0x%08X %c %s / %s (GRB.exe+%llX)", id, "vfF"[kind == 0 ? 0 : kind == 2 ? 1 : 2], a, c,
                               r >= Base() ? static_cast<unsigned long long>(r - Base()) : 0ull);
        if (used + static_cast<size_t>(n) + 8 >= sizeof(line))
            flush(false);
        used += static_cast<size_t>(snprintf(line + used, sizeof(line) - used, "%s%s", used ? ", " : "", item));
        ++listed;
    }
    flush(true);
    BPVR_LOG("graph input diff #%d: %d inputs differ or seen on one side only, %d the same (v variable, f flag, F float; records hip %d ADS %d)",
             dumps, listed, same, r0, r1);
}

// The logging window.
struct SigKey
{
    int kind;
    uint32_t id;
    uintptr_t ret;
    uint64_t val;
    int n;
};
std::mutex g_sigMutex;
std::atomic<unsigned long long> g_sigWinAt{0};
char g_sigWinLabel[48] = "";
std::vector<SigKey> g_sigKeys;
int g_sigWinLogs = 0, g_sigWinStacks = 0;

std::atomic<unsigned> g_sigWinMs{1500}; // (RECORD ANIMATION INPUTS: the window's length)
void SigOpenWindow(const char* label, unsigned ms)
{
    std::lock_guard<std::mutex> lock(g_sigMutex);
    snprintf(g_sigWinLabel, sizeof(g_sigWinLabel), "%s", label);
    g_sigKeys.clear();
    g_sigWinLogs = g_sigWinStacks = 0;
    g_sigWinMs.store(ms);
    g_sigWinAt.store(GetTickCount64());
}

// The reload action that is the player's, in the registers or on the stack at the request, 0 if none.
uintptr_t SigFindAction(const uintptr_t* regs, uintptr_t stackFrom)
{
    const uintptr_t vA = Base() + kReloadActionVts[0], vB = Base() + kReloadActionVts[1];
    const uintptr_t comp = g_raIds[0].load(std::memory_order_relaxed);
    auto check = [&](uintptr_t q) -> uintptr_t {
        uintptr_t vt = 0;
        if (!LikelyHeap(q) || !RtSafeQword(q, &vt) || (vt != vA && vt != vB && vt != g_mdVtCopy.load(std::memory_order_relaxed)))
            return 0;
        const uintptr_t c = vt == vB ? q - 8 : q;
        uintptr_t cvt = 0;
        if (!RtSafeQword(c, &cvt) || (cvt != vA && cvt != g_mdVtCopy.load(std::memory_order_relaxed)))
            return 0;
        return !comp || ResolveHandle(c + 0x120) == comp ? c : 0;
    };
    for (int i = 0; i < 8; ++i)
        if (const uintptr_t c = check(regs[i]))
            return c;
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    for (uintptr_t a = stackFrom; a + 8 <= hi && a < stackFrom + 0x400; a += 8)
        if (const uintptr_t c = check(*reinterpret_cast<const uintptr_t*>(a)))
            return c;
    return 0;
}

// The stubs' call. frame: the stub's frame (+0x30 xmm0-5, +0x90 rbx rbp rsi rdi r12-r15, +0xD8 the return address,
// +0xE0.. the caller's home area rcx rdx r8 r9, +0x100 the fifth argument). Nonzero = drop it (the stub returns 0).
int SigHit(uintptr_t obj, uint32_t id, const uint8_t* frame, int kind)
{
    const uintptr_t ret = *reinterpret_cast<const uintptr_t*>(frame + 0xD8);
    const unsigned long long now = GetTickCount64();
    const unsigned long long win = g_sigWinAt.load(std::memory_order_relaxed);
    if (win && now >= win && now - win < g_sigWinMs.load(std::memory_order_relaxed))
    {
        const uint64_t a3 = *reinterpret_cast<const uint64_t*>(frame + 0xF0), a4 = *reinterpret_cast<const uint64_t*>(frame + 0xF8);
        float x2 = 0.0f;
        memcpy(&x2, frame + 0x50, 4);
        uint32_t bits2 = 0;
        memcpy(&bits2, &x2, 4);
        const uintptr_t p5 = *reinterpret_cast<const uintptr_t*>(frame + 0x100);
        uint32_t v5 = 0;
        const bool have5 = p5 > 0x10000 && Read(p5, &v5);
        const uint64_t val = a3 ^ (static_cast<uint64_t>(bits2) << 32) ^ (have5 ? v5 : 0);
        bool log = false, stack = false;
        int n = 0;
        char label[48];
        {
            std::lock_guard<std::mutex> lock(g_sigMutex);
            if (g_sigWinAt.load() == win)
            {
                SigKey* k = nullptr;
                for (SigKey& x : g_sigKeys)
                    if (x.kind == kind && x.id == id && x.ret == ret)
                        k = &x;
                if (!k && g_sigKeys.size() < 512)
                {
                    g_sigKeys.push_back({kind, id, ret, val, 0});
                    k = &g_sigKeys.back();
                    log = true;
                }
                else if (k && k->val != val)
                {
                    k->val = val;
                    log = true;
                }
                if (k)
                    n = ++k->n;
                if (log && g_sigWinLogs++ >= (g_sigWinMs.load(std::memory_order_relaxed) > 1500 ? 800 : 200))
                    log = false;
                stack = log && g_sigWinStacks++ < 40;
                memcpy(label, g_sigWinLabel, sizeof(label));
            }
        }
        if (log)
        {
            char st[600] = "";
            if (stack)
            {
                uintptr_t frames[12];
                const int nf = RtWalk(frames, 12);
                size_t used = 0;
                for (int i = 2; i < nf && used + 40 < sizeof(st); ++i)
                    if (frames[i] >= Base() && frames[i] < Base() + 0x8000000)
                        used += snprintf(st + used, sizeof(st) - used, "%sGRB.exe+%llX", used ? " <- " : "; stack ", static_cast<unsigned long long>(frames[i] - Base()));
            }
            BPVR_LOG("animation requests (%s): +%llu ms %s 0x%08X = %llX (xmm2 %.3f, r9 %llX, [p5] %s%X) #%d from GRB.exe+%llX%s", label, now - win,
                     kSigKindName[kind], id, static_cast<unsigned long long>(a3), x2, static_cast<unsigned long long>(a4), have5 ? "" : "none ", v5, n,
                     ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull, st);
        }
    }
    if (kind == 0 || kind == 2)
    {
        const uint64_t r8 = *reinterpret_cast<const uint64_t*>(frame + 0xF0); // the game's value (before the graph test's rewrite)
        GhOnPush(id, kind, const_cast<uint8_t*>(frame));
        GdPush(id, kind, frame); // (GRAPH INPUT DIFF: what the graph gets)
        for (int i = 0; i < 4; ++i)
            if (id == kAdsStanceIds[i] && kind == kAdsStanceKind[i])
            {
                const int v = kind == 2 ? static_cast<int>(static_cast<uint8_t>(r8) != 0) : static_cast<int>(static_cast<uint32_t>(r8));
                const int prev = g_adsWant[i].exchange(v);
                static std::atomic<int> logs{0};
                if (prev != v && logs.fetch_add(1) < 60)
                    BPVR_DETAIL("ADS stance: the game asks for %s 0x%08X = %d (was %d) from GRB.exe+%llX", kSigKindName[kind], id, v, prev,
                                ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull);
                if (i == 0)
                    MoveSpeedWatch(obj, frame);
                return 0;
            }
        return 0;
    }
    if (kind == 1)
        GdPush(id, kind, frame); // (GRAPH INPUT DIFF)
    if (kind == 1)
        for (int i = 0; i < kAimInCount; ++i)
            if (id == kAimInIds[i])
            {
                float x = 0.0f;
                memcpy(&x, frame + 0x50, 4);
                g_aimIn[i].store(x, std::memory_order_relaxed);
                if (i == 0)
                {
                    GhApply(obj);              // (each frame)
                    MoveSpeedWatch(obj, frame); // (each frame; the stance push only on changes)
                    MoveSpeedFrame();           // (CUSTOM MOVE SPEEDS; needs the driver MoveSpeedWatch found)
                }
                return 0;
            }
    if (kind != 1 || id != kReloadAnimSignal)
        return 0;
    const unsigned long long pull = g_raPullAt.load(std::memory_order_relaxed);
    if (!(settings::kManualReload && settings::kReloadAnimBlock && settings::FirstPersonFeatures() && pull && now >= pull && now - pull < 1000))
        return 0;
    const uintptr_t* regs = reinterpret_cast<const uintptr_t*>(frame + 0x90);
    const uintptr_t act = SigFindAction(regs, reinterpret_cast<uintptr_t>(frame) + 0xE0);
    if (!act)
    {
        BPVR_LOG("reload animation: +%llu ms the reload's request 0x%08X (from GRB.exe+%llX) NOT dropped: no player reload action in its registers "
                 "(rbx %p rbp %p rsi %p rdi %p r12 %p r13 %p r14 %p r15 %p) or on the stack",
                 now - pull, id, ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull, reinterpret_cast<void*>(regs[0]),
                 reinterpret_cast<void*>(regs[1]), reinterpret_cast<void*>(regs[2]), reinterpret_cast<void*>(regs[3]), reinterpret_cast<void*>(regs[4]),
                 reinterpret_cast<void*>(regs[5]), reinterpret_cast<void*>(regs[6]), reinterpret_cast<void*>(regs[7]));
        return 0;
    }
    uintptr_t animComp = 0;
    Read(act + 0x140, &animComp);
    g_sigBlockedAction.store(act);
    g_mdAction.store(act); // (MAGAZINE DROP HOLD / FINISH AT THE SEAT use it)
    BPVR_LOG("reload animation: +%llu ms DROPPED the reload's animation request 0x%08X (from GRB.exe+%llX); its action %p (animation component %p, "
             "ours %p)",
             now - pull, id, ret >= Base() ? static_cast<unsigned long long>(ret - Base()) : 0ull, reinterpret_cast<void*>(act),
             reinterpret_cast<void*>(animComp), reinterpret_cast<void*>(g_compHookObject()));
    return 1;
}

// The read stubs' call, after the game's read (kind 3 variable -> int, 4 flag -> byte). SHOOTER STANCE: a read of an
// input it forces is answered with the game's own value; any other read of those inputs is the game's value too
// (recorded). (The old "strafe facing" test answered the reads the same way but only rewrote the game's pushes, which
// at the hip never happen -- so it never reached the graph.) Then GETSTANCE PER CALLER: inside a GetStance call that
// the settings change, its answer.
void SigRead(uintptr_t obj, uint32_t id, void* out, int kind)
{
    (void)obj;
    if (!out)
        return;
    const int i = GhIndex(id);
    if (i >= 0 && (kind == 4) == kGhIsFlag[i])
    {
        if (!g_ghForced[i].load(std::memory_order_relaxed))
        {
            const int v = kGhIsFlag[i] ? static_cast<int>(*static_cast<const uint8_t*>(out) != 0) : *static_cast<const int32_t*>(out);
            if (v >= 0 && v <= 16) // (a failed read leaves the caller's buffer as it was)
                g_ghGame[i].store(v, std::memory_order_relaxed);
        }
        else if (const int game = g_ghGame[i].load(std::memory_order_relaxed); game >= 0)
        {
            if (kGhIsFlag[i])
                *static_cast<uint8_t*>(out) = static_cast<uint8_t>(game != 0);
            else
                *static_cast<int32_t*>(out) = game;
        }
    }
    // GetStance reads flag 0x76E084B5 first: find its caller there -- after a posture speed stat (CUSTOM MOVE SPEEDS, the
    // speed factor's call) or for the facing test.
    if (kind == 4 && id == 0x76E084B5)
    {
        const bool speed = t_speedPending;
        t_speedPending = false;
        const bool need = speed && RealAdsHipSpeed(); // (the OPTIC ADS TEST conditions, retired 2026-12-09: tools/diagnostics/optic_tests.cpp)
        int site = -1;
        if (need)
        {
            LARGE_INTEGER t0, t1;
            QueryPerformanceCounter(&t0);
            site = GhFindSite();
            QueryPerformanceCounter(&t1);
            g_ghWalkTicks.fetch_add(t1.QuadPart - t0.QuadPart, std::memory_order_relaxed);
            if (site >= 0)
                g_ghSiteHits[site].fetch_add(1, std::memory_order_relaxed);
            if (speed && (site < 0 || kGhSites[site].group != 1))
                g_speedMismatch.fetch_add(1, std::memory_order_relaxed);
        }
        t_ghSite = site;
    }
    const int site = t_ghSite;
    if (site < 0)
        return;
    const bool isVar = kind == 3 && id == 0x4898B86A;
    if (!isVar && !(kind == 4 && (id == 0x76E084B5 || id == 0x23793BFD)))
        return;
    const int answer = GhSiteAnswer(site);
    if (answer == 1 && isVar)
        *static_cast<int32_t*>(out) = 2; // hip (GetStance: variable 2 -> 1)
    else if (answer == 3)
    {
        if (isVar)
            *static_cast<int32_t*>(out) = 1; // ADS (with the aiming flag -> 3)
        else if (id == 0x76E084B5)
            *static_cast<uint8_t*>(out) = 1;
    }
    if (isVar)
    {
        if (answer > 0)
            g_ghSiteAnswered[site].fetch_add(1, std::memory_order_relaxed);
        if (answer == 1)
            g_speedHipAnswered.fetch_add(1, std::memory_order_relaxed);
        t_ghSite = -1;
    }
}

// The stubs (one block): requests (kinds 0-2) keep the argument registers in the caller's home area, xmm0-5 and the
// nonvolatile registers in the frame; SigHit(obj, id, frame, kind); dropped -> return 0, else on through the kind's cell.
// Reads (kinds 3-4) call the kind's cell, then SigRead(obj, id, out, kind), and return the game's result.
bool SigInit()
{
    if (g_sigStub[0])
        return true;
    uint8_t* blk = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!blk)
        return false;
    memset(blk, 0xCC, 0x1000);
    auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(blk + 0x820);
    const uint8_t unwind[8] = {1, 0x1B, 2, 0, 0x1B, 0x01, 0xD8 / 8, 0}; // UWOP_ALLOC_LARGE 0xD8 at the end of the sub
    memcpy(blk + 0x800, unwind, sizeof(unwind));
    const uint8_t unwindRead[8] = {1, 0x18, 1, 0, 0x18, 0x62, 0, 0}; // UWOP_ALLOC_SMALL 0x38 at the end of the sub
    memcpy(blk + 0x810, unwindRead, sizeof(unwindRead));
    for (int kind = 0; kind < kSigKinds; ++kind)
    {
        uint8_t* p = blk + kind * 0x140;
        size_t n = 0;
        auto b = [&](std::initializer_list<uint8_t> bytes) {
            for (uint8_t x : bytes)
                p[n++] = x;
        };
        auto d = [&](uint32_t v) {
            memcpy(p + n, &v, 4);
            n += 4;
        };
        auto q = [&](uint64_t v) {
            memcpy(p + n, &v, 8);
            n += 8;
        };
        if (kind >= kSigWriteKinds)
        {
            b({0x48, 0x89, 0x4C, 0x24, 0x08}); // mov [rsp+8], rcx
            b({0x48, 0x89, 0x54, 0x24, 0x10}); // mov [rsp+10h], rdx
            b({0x4C, 0x89, 0x44, 0x24, 0x18}); // mov [rsp+18h], r8
            b({0x4C, 0x89, 0x4C, 0x24, 0x20}); // mov [rsp+20h], r9
            b({0x48, 0x83, 0xEC, 0x38});       // sub rsp, 38h (end of the prolog, 0x18)
            b({0x48, 0xB8});                   // mov rax, &g_sigOrigCell[kind]
            q(reinterpret_cast<uint64_t>(&g_sigOrigCell[kind]));
            b({0x48, 0x8B, 0x00});             // mov rax, [rax]
            b({0xFF, 0xD0});                   // call rax (the game's read, its arguments untouched)
            b({0x48, 0x89, 0x44, 0x24, 0x28}); // mov [rsp+28h], rax
            b({0x48, 0x8B, 0x4C, 0x24, 0x40}); // mov rcx, [rsp+40h]
            b({0x48, 0x8B, 0x54, 0x24, 0x48}); // mov rdx, [rsp+48h]
            b({0x4C, 0x8B, 0x44, 0x24, 0x50}); // mov r8, [rsp+50h]
            b({0x41, 0xB9});                   // mov r9d, kind
            d(static_cast<uint32_t>(kind));
            b({0x48, 0xB8}); // mov rax, SigRead
            q(reinterpret_cast<uint64_t>(&SigRead));
            b({0xFF, 0xD0});                   // call rax
            b({0x48, 0x8B, 0x44, 0x24, 0x28}); // mov rax, [rsp+28h]
            b({0x48, 0x83, 0xC4, 0x38});       // add rsp, 38h
            b({0xC3});                         // ret
            rf[kind].BeginAddress = static_cast<DWORD>(kind * 0x140);
            rf[kind].EndAddress = static_cast<DWORD>(kind * 0x140 + n);
            rf[kind].UnwindData = 0x810;
            continue;
        }
        b({0x48, 0x89, 0x4C, 0x24, 0x08});    // mov [rsp+8], rcx
        b({0x48, 0x89, 0x54, 0x24, 0x10});    // mov [rsp+10h], rdx
        b({0x4C, 0x89, 0x44, 0x24, 0x18});    // mov [rsp+18h], r8
        b({0x4C, 0x89, 0x4C, 0x24, 0x20});    // mov [rsp+20h], r9
        b({0x48, 0x81, 0xEC, 0xD8, 0, 0, 0}); // sub rsp, 0D8h (end of the prolog, 0x1B)
        for (int k = 0; k < 6; ++k)
        {
            b({0x0F, 0x11, static_cast<uint8_t>(0x84 + 8 * k), 0x24}); // movups [rsp+30h+16k], xmmk
            d(0x30 + 16 * k);
        }
        static const uint8_t regs[8][2] = {{0x48, 0x9C}, {0x48, 0xAC}, {0x48, 0xB4}, {0x48, 0xBC}, {0x4C, 0xA4}, {0x4C, 0xAC}, {0x4C, 0xB4}, {0x4C, 0xBC}};
        for (int k = 0; k < 8; ++k)
        {
            b({regs[k][0], 0x89, regs[k][1], 0x24}); // mov [rsp+90h+8k], rbx rbp rsi rdi r12-r15
            d(0x90 + 8 * k);
        }
        b({0x4C, 0x8D, 0x04, 0x24}); // lea r8, [rsp] (the frame)
        b({0x41, 0xB9});             // mov r9d, kind
        d(static_cast<uint32_t>(kind));
        b({0x48, 0xB8}); // mov rax, SigHit
        q(reinterpret_cast<uint64_t>(&SigHit));
        b({0xFF, 0xD0}); // call rax
        for (int k = 0; k < 6; ++k)
        {
            b({0x0F, 0x10, static_cast<uint8_t>(0x84 + 8 * k), 0x24}); // movups xmmk, [rsp+30h+16k]
            d(0x30 + 16 * k);
        }
        b({0x48, 0x81, 0xC4, 0xD8, 0, 0, 0}); // add rsp, 0D8h
        b({0x85, 0xC0});                      // test eax, eax
        b({0x74, 0x03});                      // jz on
        b({0x31, 0xC0});                      // xor eax, eax
        b({0xC3});                            // ret (dropped)
        b({0x48, 0x8B, 0x4C, 0x24, 0x08});    // on: mov rcx, [rsp+8]
        b({0x48, 0x8B, 0x54, 0x24, 0x10});    // mov rdx, [rsp+10h]
        b({0x4C, 0x8B, 0x44, 0x24, 0x18});    // mov r8, [rsp+18h]
        b({0x4C, 0x8B, 0x4C, 0x24, 0x20});    // mov r9, [rsp+20h]
        b({0x48, 0xB8});                      // mov rax, &g_sigOrigCell[kind]
        q(reinterpret_cast<uint64_t>(&g_sigOrigCell[kind]));
        b({0x48, 0x8B, 0x00}); // mov rax, [rax]
        b({0xFF, 0xE0});       // jmp rax
        if (n > 0x140)
        {
            BPVR_LOG("animation requests: stub %d is %zu bytes (over 0x140): not installed", kind, n);
            return false;
        }
        rf[kind].BeginAddress = static_cast<DWORD>(kind * 0x140);
        rf[kind].EndAddress = static_cast<DWORD>(kind * 0x140 + n);
        rf[kind].UnwindData = 0x800;
    }
    if (!RtlAddFunctionTable(rf, kSigKinds, reinterpret_cast<DWORD64>(blk)))
        BPVR_LOG("animation requests: the stubs' unwind records didn't register");
    FlushInstructionCache(GetCurrentProcess(), blk, 0x800);
    for (int kind = 0; kind < kSigKinds; ++kind)
        g_sigStub[kind] = reinterpret_cast<uintptr_t>(blk + kind * 0x140);
    BPVR_LOG("animation requests: stubs at %p", blk);
    return true;
}

// Each frame: ADS edges open a logging window; the player's animation component's [+0x110] gets the stubs (our copy of
// its table, or, when its table is already one of our copies, that copy's slots). One original per slot: a different
// one is logged, not hooked.
void AnimRequestFrame()
{
    if (!settings::FirstPersonFeatures())
        return; // (installed stubs pass everything on)
    {
        static bool was = false;
        static int edges = 0;
        vrinput::PadState pad;
        const bool lt = (vrinput::GetPad(&pad) && pad.leftTrigger > 100) || AdsWanted();
        if (lt != was)
        {
            was = lt;
            if (edges < 12)
            {
                ++edges;
                char label[48];
                snprintf(label, sizeof(label), "ADS %s %d", lt ? "press" : "release", edges);
                SigOpenWindow(label);
            }
        }
    }
    const uintptr_t comp = g_compHookObject();
    uintptr_t obj = 0, vt = 0, slot[kSigKinds] = {};
    if (!comp || !Read(comp + 0x110, &obj) || !obj || !Read(obj, &vt) || !vt || !SigInit())
        return;
    for (int k = 0; k < kSigKinds; ++k)
        if (!Read(vt + kSigSlotOff[k], &slot[k]))
            return;
    if (slot[1] == g_sigStub[1])
    {
        g_sigObject.store(obj);
        return;
    }
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    static int warned = 0;
    for (int k = 0; k < kSigKinds; ++k)
        if (g_sigOrigCell[k] && g_sigOrigCell[k] != slot[k])
        {
            if (warned++ < 3)
                BPVR_LOG("animation requests: the object %p (table %p) has slot +0x%X = %p, not the hooked %p: not hooking it", reinterpret_cast<void*>(obj),
                         reinterpret_cast<void*>(vt), kSigSlotOff[k], reinterpret_cast<void*>(slot[k]), reinterpret_cast<void*>(g_sigOrigCell[k]));
            return;
        }
    if (vt >= Base() && vt < imageEnd)
    {
        if (!g_sigVtOrig)
        {
            int n = 0;
            uintptr_t f = 0;
            {
                std::lock_guard<std::mutex> lock(g_rtMutex);
                while (n < kSigSlots && Read(vt + 8 * static_cast<uintptr_t>(n), &f) && RtIsGameCode(f))
                    ++n;
            }
            if (n <= kSigSlotOff[kSigKinds - 1] / 8 || !ReadBytes(vt - 8, g_sigVt, static_cast<size_t>(n + 1) * 8))
            {
                if (warned++ < 3)
                    BPVR_LOG("animation requests: the object %p's table GRB.exe+%llX has %d slots: not hooking it", reinterpret_cast<void*>(obj),
                             static_cast<unsigned long long>(vt - Base()), n);
                return;
            }
            for (int k = 0; k < kSigKinds; ++k)
            {
                g_sigOrigCell[k] = slot[k];
                g_sigVt[1 + kSigSlotOff[k] / 8] = g_sigStub[k];
            }
            g_sigVtOrig = vt;
            BPVR_LOG("animation requests: the input object %p (animation component %p +0x110; table GRB.exe+%llX, %d slots, graph %s): slots "
                     "+0x20 = GRB.exe+%llX, +0x28 = GRB.exe+%llX, +0x30 = GRB.exe+%llX, reads +0x90 = GRB.exe+%llX, +0xA0 = GRB.exe+%llX hooked "
                     "through a table copy",
                     reinterpret_cast<void*>(obj), reinterpret_cast<void*>(comp), static_cast<unsigned long long>(vt - Base()), n,
                     obj == g_graphHookObject() ? "IS this object" : "is another", static_cast<unsigned long long>(slot[0] - Base()),
                     static_cast<unsigned long long>(slot[1] - Base()), static_cast<unsigned long long>(slot[2] - Base()),
                     static_cast<unsigned long long>(slot[3] - Base()), static_cast<unsigned long long>(slot[4] - Base()));
        }
        else if (vt != g_sigVtOrig)
        {
            if (warned++ < 3)
                BPVR_LOG("animation requests: the object %p's table is GRB.exe+%llX now (hooked +%llX): not hooking it", reinterpret_cast<void*>(obj),
                         static_cast<unsigned long long>(vt - Base()), static_cast<unsigned long long>(g_sigVtOrig - Base()));
            return;
        }
        const uintptr_t mine = reinterpret_cast<uintptr_t>(&g_sigVt[1]);
        WriteBytes(obj, &mine, sizeof(mine));
    }
    else
    {
        // Another of our table copies (the pose edits', a trace's): its slots, in place.
        for (int k = 0; k < kSigKinds; ++k)
        {
            g_sigOrigCell[k] = slot[k];
            const uintptr_t stub = g_sigStub[k];
            WriteBytes(vt + kSigSlotOff[k], &stub, sizeof(stub));
        }
        BPVR_LOG("animation requests: the input object %p (animation component %p +0x110, graph %s) already has a table copy %p: its slots hooked in "
                 "place",
                 reinterpret_cast<void*>(obj), reinterpret_cast<void*>(comp), obj == g_graphHookObject() ? "IS this object" : "is another",
                 reinterpret_cast<void*>(vt));
    }
    g_sigObject.store(obj);
}

// The entity and each of its components, labelled.
void RtTraceEntity(uintptr_t ent, const char* who)
{
    if (!ent)
        return;
    RtTrace(ent, std::string(who) + " entity");
    uintptr_t list = 0;
    unsigned short count = 0;
    if (!Read(ent + 0x90, &list) || !list || !Read(ent + 0x9A, &count))
        return;
    const uintptr_t meshVt = Base() + 0x45E2BD0;
    for (unsigned i = 0; i < count && i < 128; ++i)
    {
        uintptr_t c = 0, vt = 0;
        if (!Read(list + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt))
            continue;
        char name[160];
        if (vt == meshVt)
            snprintf(name, sizeof(name), "%s mesh piece [%u] (id %llX)", who, i, static_cast<unsigned long long>(MeshResourceId(c)));
        else
            snprintf(name, sizeof(name), "%s component [%u] (GRB.exe+%llX)", who, i, vt >= Base() ? static_cast<unsigned long long>(vt - Base()) : 0ull);
        RtTrace(c, name);
    }
}

// Puts every traced object back on the game's own vtable (the setting turned off).
void RtUntraceAll()
{
    std::lock_guard<std::mutex> lock(g_rtMutex);
    for (const auto& [obj, label] : g_rtLabels)
    {
        uintptr_t vt = 0;
        if (!Read(obj, &vt))
            continue;
        for (const RtVt& v : g_rtVts)
            if (vt == reinterpret_cast<uintptr_t>(v.copy + 1))
                WriteBytes(obj, &v.orig, sizeof(v.orig));
    }
    g_rtLabels.clear();
}

void ReloadTraceDropped(uintptr_t ent)
{
    if (settings::kReloadTrace)
        RtTraceEntity(ent, "dropped magazine");
}

void ReloadTraceFrame(uintptr_t item, uintptr_t comp, uintptr_t gunEnt, uintptr_t entity)
{
    static bool was = false;
    static unsigned long long lastAt = 0;
    static uintptr_t lastItem = 0, lastGun = 0, lastEntity = 0;
    const unsigned long long now = GetTickCount64();
    if (!settings::kReloadTrace && settings::kMagDropHold == 0) // MAGAZINE DROP HOLD needs the STACK CATCH
    {
        if (was)
        {
            RtUntraceAll();
            g_rtWinAt.store(0);
            BPVR_LOG("reload trace: off, the objects are back on their own vtables");
        }
        was = false;
        return;
    }
    was = true;
    // The window's end.
    const unsigned long long w = g_rtWinAt.load();
    if (w && now - w > kRtWindowMs)
    {
        g_rtWinAt.store(0);
        BPVR_LOG("reload trace: window closed, %d calls logged (%d stub calls in the window; %d stack scans, %d other reload actions seen; the player's %s)",
                 std::min(g_rtWinLogs.load(), 200), g_rtWinHits.load(), g_rtWinScans.load(), g_rtWinOthers.load(),
                 g_raCaughtWin.load() == w ? "CAUGHT" : "not caught");
    }
    // (Re)trace on a change, and every 2 s for components that came later.
    if (item == lastItem && gunEnt == lastGun && entity == lastEntity && now - lastAt < 2000)
        return;
    lastItem = item;
    lastGun = gunEnt;
    lastEntity = entity;
    lastAt = now;
    RtTraceEntity(gunEnt, "gun");
    if (item)
    {
        RtTrace(item, "weapon item");
        const uintptr_t firing = ResolveHandle(item + 0x190);
        if (firing)
            RtTrace(firing, "firing component");
    }
    if (comp)
        RtTrace(comp, "weapon component");
    if (entity)
        RtTrace(entity, "player entity");
}

// SCOPE GLASS (settings::kScopeGlassDist, 2026-12-07). Live 09:29-09:30 (optic LOD detail): between the hip and the
// game's ADS only the optic mesh resource's LOD 0 distance changes -- [node+0x28] +0x180[0] 0 -> 0.10 (+0x180[1] = 20,
// [2] = 250 ...). The LOD picker GRB.exe+4AD1C0 takes the first level whose distance is above the metric (object +0x150 x
// renderer +0x1480), so at 0 the optic never reaches LOD 0, the model with the see-through glass; at 0.10 it does when
// the eye is ~80 cm behind the muzzle. The optic = the gun piece whose node is above LOD 0 at the hip with that 0 (found
// per gun); its LOD 0 distance gets the setting while the setting is larger. The optic body vanishing very close is a
// separate cut (the bit-12 test reached it at metric 0, 09:20), so the body stays at normal distances.
std::atomic<unsigned long long> g_opticResId{0}; // OPTIC PROFILES: the optic found on the gun in the hands (0 none yet)
void ScopeGlassFrame(uintptr_t gunEnt)
{
    static uintptr_t cachedGun = 0, opticMesh = 0, wroteMesh = 0, opticNode = 0;
    static float wrote = -1.0f;
    static unsigned long long nextFind = 0;
    const unsigned long long now = GetTickCount64();
    const bool gameAds = g_adsWant[0].load(std::memory_order_relaxed) == 1;
    auto restore = [&]() {
        float cur = 0.0f;
        if (wroteMesh && !gameAds && Read(wroteMesh + 0x180, &cur) && cur == wrote)
            Write(wroteMesh + 0x180, 0.0f); // (the game's hip value)
        wroteMesh = 0;
        wrote = -1.0f;
    };
    if (gunEnt != cachedGun)
    {
        restore();
        cachedGun = gunEnt;
        opticMesh = 0;
        opticNode = 0;
        g_opticResId.store(0, std::memory_order_relaxed);
        nextFind = 0;
    }
    if (!gunEnt)
        return;
    if (!opticMesh && !gameAds && now >= nextFind)
    {
        nextFind = now + 500;
        uintptr_t comps = 0;
        unsigned short count = 0;
        if (Read(gunEnt + 0x90, &comps) && comps && Read(gunEnt + 0x9A, &count))
            for (unsigned i = 0; i < count && i < 128 && !opticMesh; ++i)
            {
                uintptr_t c = 0, vt = 0, node = 0, mesh = 0;
                uint16_t lod = 0;
                float d[2] = {};
                if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &vt) || vt != Base() + 0x45E2BD0)
                    continue;
                if (!Read(c + 0x40, &node) || !node || !Read(node + 0x74, &lod) || !Read(node + 0x28, &mesh) || !mesh || !ReadBytes(mesh + 0x180, d, sizeof(d)))
                    continue;
                if ((lod & 7) != 0 && (d[0] == 0.0f || d[0] == settings::kScopeGlassDist) && d[1] > 0.0f && d[1] < 10000.0f)
                {
                    opticMesh = mesh;
                    g_opticResId.store(MeshResourceId(c), std::memory_order_relaxed); // (OPTIC PROFILES: the optic's id)
                    opticNode = node;
                    BPVR_LOG("scope glass: the optic is gun piece resource id %llX (node %p, mesh %p, LOD %d at the hip, LOD distances %g / %g)",
                             static_cast<unsigned long long>(MeshResourceId(c)), reinterpret_cast<void*>(node), reinterpret_cast<void*>(mesh), lod & 7, d[0], d[1]);
                }
            }
    }
    if (!opticMesh)
        return;
    const float want = settings::kScopeGlassDist;
    float cur = 0.0f;
    if (!Read(opticMesh + 0x180, &cur))
        return;
    if (want != 0.0f) // (2026-12-07: below the game's too, and negative -- the picker adds a margin to the threshold, so 0.01 still cleared far out)
    {
        if (cur != want)
        {
            Write(opticMesh + 0x180, want);
            if (wroteMesh != opticMesh || wrote != want)
                BPVR_LOG("scope glass: optic LOD 0 distance %g -> %g (the glass clears inside it)", cur, want);
            wroteMesh = opticMesh;
            wrote = want;
        }
    }
    else if (wroteMesh)
        restore();
}

// OPTICS (settings.h OPTIC PROFILES / SCOPE VIEW, 2026-12-09). Game thread, each frame after the gun is placed
// (UpdateGunAim): the optic profile follows the optic found on the gun (SCOPE GLASS; none within 3 s of a new gun = the
// default profile), and the window / zero for the frames stamped next (ScopeForStamp -> scopeview.cpp at Present):
//   window centre = wb-Scope + kOpticLensCm (right / forward / up in the gun's frame), radius kOpticLensRadiusCm, in the
//   gun's right / up plane;
//   zero = the shot line (wb-Muzzle along the barrel, as the shots go: VR AIM) at kOpticZeroM, moved down / left by the
//   elevation / windage (the shots then land that much up / right of the reticle).
constexpr uint32_t kHashScope = 0x63E0810E; // wb-Scope
std::mutex g_scopeMutex;
vr::ScopeStamp g_scope;
void OpticsFrame(uintptr_t gunEnt, bool inHands, const double gunPos[3], const float gunRot[4])
{
    {
        static uintptr_t lastGun = 0;
        static unsigned long long since = 0, applied = ~0ull;
        const unsigned long long now = GetTickCount64();
        if (gunEnt != lastGun)
        {
            lastGun = gunEnt;
            since = now;
            applied = ~0ull;
        }
        const unsigned long long id = g_opticResId.load(std::memory_order_relaxed);
        const unsigned long long want = id ? id : (gunEnt && now - since > 3000 ? 0ull : ~0ull);
        if (want != ~0ull && want != applied)
        {
            applied = want;
            settings::SetActiveOptic(want);
        }
    }
    vr::ScopeStamp s;
    GunAim a;
    {
        std::lock_guard<std::mutex> lock(g_aimMutex);
        a = g_gunAim;
    }
    Xf scope;
    if (gunEnt && inHands && settings::kOpticSight > 0 && a.valid && GetTickCount64() - a.tick < 250 &&
        GunBoneInGunFrame(gunEnt, kHashScope, &scope, nullptr))
    {
        float sw[3], right[3];
        QuatRotate(gunRot, scope.p, sw);
        // The gun's right = forward x up (x right, y forward, z up).
        right[0] = a.dir[1] * a.up[2] - a.dir[2] * a.up[1];
        right[1] = a.dir[2] * a.up[0] - a.dir[0] * a.up[2];
        right[2] = a.dir[0] * a.up[1] - a.dir[1] * a.up[0];
        const float* off = settings::kOpticLensCm;
        for (int k = 0; k < 3; ++k)
        {
            s.lens[k] = gunPos[k] + sw[k] + (right[k] * off[0] + a.dir[k] * off[1] + a.up[k] * off[2]) * 0.01;
            s.lensRight[k] = right[k];
            s.lensUp[k] = a.up[k];
            s.lensFwd[k] = a.dir[k];
            s.zero[k] = static_cast<double>(a.origin[k]) + static_cast<double>(a.dir[k]) * settings::kOpticZeroM -
                        (static_cast<double>(a.up[k]) * settings::kOpticElevCm + static_cast<double>(right[k]) * settings::kOpticWindCm) * 0.01;
        }
        s.type = settings::kOpticSight;
        s.mag = settings::kOpticSight == 2 ? std::max(1.0f, settings::kOpticMag) : 1.0f;
        s.lensRadius = settings::kOpticLensRadiusCm * 0.01f;
        s.dotMoa = settings::kOpticDotMoa;
        s.tube = settings::kOpticSight == 2 ? settings::kOpticTubeCm * 0.01f : 0.0f;
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            BPVR_LOG("optics: window at wb-Scope (%.1f %.1f %.1f cm in the gun's frame) + (%.1f %.1f %.1f) cm, radius %.2f cm; zero %.0f m on the shot line",
                     scope.p[0] * 100.0f, scope.p[1] * 100.0f, scope.p[2] * 100.0f, off[0], off[1], off[2], settings::kOpticLensRadiusCm, settings::kOpticZeroM);
        }
    }
    std::lock_guard<std::mutex> lock(g_scopeMutex);
    g_scope = s;
}

void ScopeForStampImpl(vr::ScopeStamp* out)
{
    if (!out)
        return;
    std::lock_guard<std::mutex> lock(g_scopeMutex);
    *out = g_scope;
}

void FireGateFrame(uintptr_t item, uintptr_t entity, uintptr_t comp)
{
    InstallFiringTrace(item);
    {
        // FIRE TRACE: a new pull starts a new trace.
        static bool tWas = false;
        vrinput::PadState tp;
        const bool td = vrinput::GetPad(&tp) && tp.rightTrigger > 100;
        if (td && !tWas)
        {
            g_traceLogged.store(0);
            g_traceFails.store(0);
            g_tracePullAt.store(GetTickCount64());
        }
        tWas = td;
    }
    FireActionFrame(item, entity, comp); // FIRE ACTION (above)
    // (Live 13:36 answered the gate question, so the per-change gate lines are gone: one line per pull now, the
    // pull -> first shot delay. The stance diff and the stance-state test were removed 2026-11-29: the +0x268 lead
    // read 0 all of the next session.)
    static bool wasDown = false, watching = false;
    static unsigned long long pullAt = 0;
    static long long shotsAtPull = 0;
    static int pulls = 0;
    vrinput::PadState pad;
    const bool havePad = vrinput::GetPad(&pad);
    const bool down = havePad && pad.rightTrigger > 100;
    const unsigned long long now = GetTickCount64();
    uintptr_t hd = 0;
    if (entity)
        Read(entity + 0x148, &hd);
    // RAISE WINDOW (AfterUsCheck; the SKIP RAISE setting that used it was removed 2026-12-06): a fire pull until its shot, an ADS press until
    // the game's ADS flag; 0.6 s at most.
    {
        static bool ltWas = false, firePending = false, adsPending = false;
        static unsigned long long fireAt = 0, adsAt = 0;
        static long long fireShots = 0;
        const bool lt = (havePad && pad.leftTrigger > 100) || AdsWanted();
        if (down && !wasDown && item)
        {
            firePending = true;
            fireAt = now;
            fireShots = g_shotsTotal.load();
        }
        if (lt && !ltWas && !hd)
        {
            adsPending = true;
            adsAt = now;
        }
        ltWas = lt;
        if (firePending && (g_shotsTotal.load() != fireShots || now - fireAt > 600))
        {
            firePending = false;
        }
        if (adsPending && (hd || !lt || now - adsAt > 600))
        {
            adsPending = false;
        }
        const unsigned long long from = firePending && adsPending ? std::min(fireAt, adsAt) : firePending ? fireAt : adsAt;
        g_raiseUntil.store(firePending || adsPending ? from + 600 : 0, std::memory_order_relaxed);
    }
    if (down && !wasDown && item && !watching)
    {
        ++pulls;
        watching = true;
        pullAt = now;
        shotsAtPull = g_shotsTotal.load();
    }
    wasDown = down;
    long long firstShotMs = -1;
    if (watching && g_shotsTotal.load() != shotsAtPull)
    {
        firstShotMs = static_cast<long long>(now - pullAt);
        if (pulls <= 60)
        {
            const FireGates g = ReadFireGates(item);
            BPVR_LOG("fire gates: pull %d fired after %lld ms (game ADS %s; blocked %d, CanFire %d)", pulls, firstShotMs, hd ? "on" : "off",
                     g.blocked, g.canFire);
        }
        watching = false;
    }
    else if (watching && now - pullAt > 3000)
    {
        if (pulls <= 60)
            BPVR_LOG("fire gates: pull %d: no shot within 3 s", pulls);
        watching = false;
    }
    (void)firstShotMs;
}

// ADS FROM ALIGNMENT (settings::kAdsFromAlignment, 2026-11-29, user: for online, "trigger the ADS state when ... the
// weapon comes into alignment" -- "for now just use the weapon alignment, we'll insert the 'when optic is visible /
// aligned' later"). The sight line = the bore (wb-Muzzle along the barrel) raised kAdsSightHeightCm along the gun's up.
// Aligned = an eye (stereo.cpp SetEyeWorld) within kAdsAlignCm of that line and 5..100 cm behind the muzzle; it lets go
// past 1.5x that (no flicker at the edge). While aligned the virtual pad holds LT (hooks.cpp AddVrPad): the game's ADS
// (its hold mode). Game thread; the flag is read by the XInput hook.
double g_eyeWorld[2][3] = {};
unsigned long long g_eyeTick = 0;

void AdsAlignFrame(bool inHands)
{
    using namespace settings;
    g_holdInHands.store(inHands, std::memory_order_relaxed); // (HOLD ADS STANCE)
    g_holdInHandsTick.store(GetTickCount64(), std::memory_order_relaxed);
    GunAim a;
    {
        std::lock_guard<std::mutex> lock(g_aimMutex);
        a = g_gunAim;
    }
    const unsigned long long now = GetTickCount64();
    float best = -1.0f, bestT = 0.0f;
    int bestEye = -1;
    if (kAdsFromAlignment && inHands && a.valid && now - a.tick <= 250 && g_eyeTick && now - g_eyeTick <= 250)
    {
        const float h = kAdsSightHeightCm * 0.01f;
        for (int e = 0; e < 2; ++e)
        {
            float v[3];
            for (int k = 0; k < 3; ++k)
                v[k] = static_cast<float>(g_eyeWorld[e][k] - (a.origin[k] + a.up[k] * h));
            const float t = v[0] * a.dir[0] + v[1] * a.dir[1] + v[2] * a.dir[2]; // < 0: behind the muzzle
            if (t > -0.05f || t < -1.0f)
                continue;
            float d2 = 0.0f;
            for (int k = 0; k < 3; ++k)
                d2 += (v[k] - t * a.dir[k]) * (v[k] - t * a.dir[k]);
            const float d = std::sqrt(d2);
            if (best < 0.0f || d < best)
            {
                best = d;
                bestEye = e;
                bestT = t;
            }
        }
    }
    g_eyeBehindCm.store(best >= 0.0f ? -bestT * 100.0f : -1.0f, std::memory_order_relaxed); // (OPTIC GLASS WATCH)
    g_eyeOffCm.store(best >= 0.0f ? best * 100.0f : -1.0f, std::memory_order_relaxed);
    const bool was = g_adsWanted.load();
    const float tol = kAdsAlignCm * 0.01f;
    const bool want = best >= 0.0f && best <= (was ? tol * 1.5f : tol);
    if (want != was)
    {
        g_adsWanted.store(want);
        static int logged = 0;
        if (logged++ < 60)
            BPVR_LOG("ads from alignment: %s (the %s eye %.1f cm from the sight line)", want ? (kShooterStance ? "aligned (Shooter Stance: no LT)" : "aligned, holding LT") : "released",
                     bestEye == 1 ? "right" : bestEye == 0 ? "left" : "-", best * 100.0f);
    }
    if (!kAdsFromAlignment)
        snprintf(gAdsNote, sizeof(gAdsNote), "off");
    else if (best < 0.0f)
        snprintf(gAdsNote, sizeof(gAdsNote), "%s", inHands ? "no eye behind the gun" : "draw a gun");
    else
        snprintf(gAdsNote, sizeof(gAdsNote), "%s eye %.1f cm off%s", bestEye ? "right" : "left", best * 100.0f, want ? ": ADS" : "");
}

// HAND BASE (2026-11-29, user: "is there a different calculation space for the rotation offset? Right now I have to
// try and manipulate all 3 axis"). The hand bone's own axes are arbitrary, so the hand rotation settings start from a
// base that lines the hand up with the controller: the fingers (wrist -> middle knuckle) along the controller's
// forward, the back of the hand outward (right hand +X, left -X; palm in, as on a grip). From the reference pose
// [owner+0x1F0]: the finger direction and the back-of-hand normal (fingers x pinky->index knuckles) in the hand bone's
// own frame. Then hand = controller * pitch/yaw/roll (about the controller's axes) * base.
void ComputeHandBase(IkShared& s, int n)
{
    uintptr_t rp = 0;
    PoseHeader rh;
    std::vector<float> ref, model;
    s.haveHandBase[0] = s.haveHandBase[1] = false;
    if (!Read(s.owner + 0x1F0, &rp) || !rp || !ReadExactPose(rp, &rh) || rh.count != n || static_cast<int>(s.parents.size()) != n)
        return;
    ref.resize(static_cast<size_t>(n) * 8);
    if (!ReadBytes(rh.bones, ref.data(), ref.size() * sizeof(float)))
        return;
    WalkParents(s.parents, ref, &model);
    // HEAD BASE (2026-11-29, user: recentering "doesn't put the camera in the same position every time" -- "our head
    // bones seem to be affected by the idle animation ... pitch is"). The head lock turns the head bone to view * neck
    // offset * NEUTRAL, and the neutral was the head's ANIMATED model rotation taken at the recenter: the idle's nod at
    // that moment, different every time. Like the hand base, the head's own rotation in the reference pose [owner+0x1F0]
    // is the same every time (settings::kHeadBaseFromBindPose).
    s.haveRefHead = false;
    s.haveRefHeadLocal = s.head > 0 && s.head < n && s.neck > 0 && s.neck < n;
    if (s.haveRefHeadLocal)
    {
        memcpy(s.refHeadLocal, &ref[8 * static_cast<size_t>(s.head)], sizeof(s.refHeadLocal));
        memcpy(s.refNeckLocal, &ref[8 * static_cast<size_t>(s.neck)], sizeof(s.refNeckLocal));
    }
    if (s.head >= 0 && s.head < n)
    {
        memcpy(s.refHead, &model[8 * static_cast<size_t>(s.head) + 4], sizeof(s.refHead));
        NormalizeQuat(s.refHead);
        s.haveRefHead = true;
        const float fwd[3] = {0.0f, 1.0f, 0.0f};
        float f[3];
        QuatRotate(s.refHead, fwd, f);
        BPVR_LOG("head base: head bone %d from the reference pose (its +Y points %.2f %.2f %.2f in model space)", s.head, f[0], f[1], f[2]);
    }
    const char* side[2] = {"Left", "Right"};
    for (int k = 0; k < 2; ++k)
    {
        char nm[48];
        snprintf(nm, sizeof(nm), "%sHand", side[k]);
        const int hand = BoneByName(nm, n);
        snprintf(nm, sizeof(nm), "%sHandMiddle1", side[k]);
        const int middle = BoneByName(nm, n);
        snprintf(nm, sizeof(nm), "%sHandIndex1", side[k]);
        const int index = BoneByName(nm, n);
        snprintf(nm, sizeof(nm), "%sHandPinky1", side[k]);
        const int pinky = BoneByName(nm, n);
        if (hand < 0 || middle < 0 || index < 0 || pinky < 0)
        {
            BPVR_LOG("hand base: %s hand bones not all found (hand %d, middle %d, index %d, pinky %d): the raw controller mapping", side[k], hand,
                     middle, index, pinky);
            continue;
        }
        auto P = [&](int b) { return &model[8 * static_cast<size_t>(b)]; };
        float d[3], a[3], u[3];
        for (int j = 0; j < 3; ++j)
        {
            d[j] = P(middle)[j] - P(hand)[j];
            a[j] = P(index)[j] - P(pinky)[j]; // toward the thumb side
        }
        // Back of the hand: right d x a, left a x d (palm down: right thumb -X, left thumb +X).
        const float* x = k ? d : a;
        const float* y = k ? a : d;
        u[0] = x[1] * y[2] - x[2] * y[1];
        u[1] = x[2] * y[0] - x[0] * y[2];
        u[2] = x[0] * y[1] - x[1] * y[0];
        // In the hand bone's frame.
        float hi[4], fl[3], ul[3];
        QConj(P(hand) + 4, hi);
        QuatRotate(hi, d, fl);
        QuatRotate(hi, u, ul);
        // Target: fingers -> +Y (forward), back of the hand -> +X (right) / -X (left). base maps the bone frame's
        // (fl, ul) onto those: base = targetFrame * conj(sourceFrame), frames from (forward, side) pairs.
        auto frame = [](const float f[3], const float sideAxis[3], float out[4]) {
            // Columns: X = side, Y = forward (orthogonalised), Z = X x Y.
            float y0[3] = {f[0], f[1], f[2]}, x0[3] = {sideAxis[0], sideAxis[1], sideAxis[2]};
            float l = std::sqrt(y0[0] * y0[0] + y0[1] * y0[1] + y0[2] * y0[2]);
            for (float& v : y0)
                v /= l;
            const float dp = x0[0] * y0[0] + x0[1] * y0[1] + x0[2] * y0[2];
            for (int j = 0; j < 3; ++j)
                x0[j] -= dp * y0[j];
            l = std::sqrt(x0[0] * x0[0] + x0[1] * x0[1] + x0[2] * x0[2]);
            for (float& v : x0)
                v /= l;
            const float z0[3] = {x0[1] * y0[2] - x0[2] * y0[1], x0[2] * y0[0] - x0[0] * y0[2], x0[0] * y0[1] - x0[1] * y0[0]};
            const float m[12] = {x0[0], y0[0], z0[0], 0, x0[1], y0[1], z0[1], 0, x0[2], y0[2], z0[2], 0}; // rows
            MatrixQuat(m, true, out); // m[4i + j] = a[i][j]: the rows above
        };
        const float outward[3] = {k ? 1.0f : -1.0f, 0.0f, 0.0f}, fwd[3] = {0.0f, 1.0f, 0.0f};
        float src[4], dst[4], srcInv[4];
        frame(fl, ul, src);
        frame(fwd, outward, dst);
        QConj(src, srcInv);
        QuatMul(dst, srcInv, s.handBase[k]);
        NormalizeQuat(s.handBase[k]);
        s.haveHandBase[k] = true;
        BPVR_LOG("hand base: %s hand (bone %d): fingers along the controller, back of the hand outward", side[k], hand);
    }
}

// Any body offset set (they need the pose hook).
bool BodyEditsOn()
{
    using namespace settings;
    return kBodyRight != 0.0f || kBodyUp != 0.0f || kBodyForward != 0.0f || kTorsoTurnDeg != 0.0f || kNeckPitchDeg != 0.0f || kNeckYawDeg != 0.0f ||
           kNeckRollDeg != 0.0f || kShoulderOutCm[0] != 0.0f || kShoulderUpCm[0] != 0.0f || kShoulderForwardCm[0] != 0.0f ||
           kShoulderOutCm[1] != 0.0f || kShoulderUpCm[1] != 0.0f || kShoulderForwardCm[1] != 0.0f;
}

// ==== THE GUN (2026-11-28) ====
// Live 17:35: Prop_RightHand (400, child of RightHand, no children) sat at the controller and held through the frame
// callback, and the gun stayed put, so the gun isn't hung from that bone in the pose we edit. The gun is its own
// entity. From the game's code (analysis/weapon_muzzle.txt, weapon_matrix.txt, weapon_attached.txt, weapon_link.txt):
//   - current weapon item: GRB.exe+2153240(entity) = the component [[entity+0x90] + 8 * u16 [[entity+0xA8]+0x46]]
//     (GRB.exe+20A70D0), then (if [comp+0x3C0] == 0) the handle at comp+0x1B0 (GRB.exe+2143060 / GRB.exe+1214300).
//   - its entity: the handle at item+0xD0 (GRB.exe+2149BD0; the shot provider's muzzle fallback GRB.exe+214BB50).
//     A handle: p = [at]; object = [p] when the int at p+0xC is negative.
//   - its world: GRB.exe+28FD20 -- [e+0x10] == 0: doubles at e+0x20, the 3x4 rotation at e+0x40 (lock at +0x70);
//     else GRB.exe+28FE40 -> GRB.exe+298370(link) refreshes node [link] from its attachment first.
//   - the ATTACHMENT LINK [e+0x10] (GRB.exe+2923B0 dirty test, GRB.exe+290020 parent matrix, GRB.exe+2949F0 compose):
//     +0x08 type (1 = to an entity, handle +0x10; 2 = to a bone: parent handle +0x18, +0x20 / short +0x24 handed to
//     the attach system [GRB.exe+597F398] method +0x48, +0x24 != -1 required -- most likely the bone index), +0x38 the
//     compose mode (0..5), +0x50 the local offset.
// The engine route (user: "If there is a flag in engine we should just set that and let the engine handle moving the
// gun"). Live 17:57 (17:50 build): writing the gun's node directly never held (0 of ~130 checks: the engine rebuilds it
// from its attachment every frame). The attachment: type 2, parent = the OWNER (our animated object), +0x20 =
// 0x48674E6D = the skeleton record hash of bone 509, +0x24 = 509, compose mode 0, local identity. Bone 509 is a leaf
// of the gear rig off the spine (509 < 508 < 507 < 498 < 497 < 496 < 495 < 75; the user's backpack bones 528-530 hang
// off 527 < 498), so at that moment the gun was most likely slung. So the gun follows a BONE OF OUR POSE: we move that
// bone and the engine carries the gun. With "Gun follows the controller", the gun's bone (re-read every frame: the
// link changes when the gun is drawn or slung) gets the model transform Prop_RightHand (as we leave it) * (the bone's
// offset from Prop_RightHand as animated, this frame) -- only while the animated bone is within 0.35 m of the
// animated Prop_RightHand (in the hand, not slung), and not when it already rides the right hand (in its subtree).
uintptr_t ResolveHandle(uintptr_t at)
{
    uintptr_t p = 0, o = 0;
    int f = 0;
    if (!Read(at, &p) || p < 0x10000 || !Read(p + 0xC, &f) || f >= 0 || !Read(p, &o))
        return 0;
    return o;
}

struct GunPath
{
    uintptr_t comp = 0, item = 0, ent = 0, link = 0, node = 0;
};

bool FindGun(uintptr_t entity, GunPath* g)
{
    uintptr_t desc = 0, comps = 0;
    unsigned short idx = 0xFFFF, count = 0;
    if (!entity || !Read(entity + 0xA8, &desc) || desc < 0x10000 || !Read(desc + 0x46, &idx) || idx == 0xFFFF ||
        !Read(entity + 0x90, &comps) || comps < 0x10000 || !Read(entity + 0x9A, &count) || idx >= count)
        return false;
    int busy = 0;
    if (!Read(comps + 8 * static_cast<uintptr_t>(idx), &g->comp) || g->comp < 0x10000 || !Read(g->comp + 0x3C0, &busy) || busy)
        return false;
    g->item = ResolveHandle(g->comp + 0x1B0);
    g->ent = g->item ? ResolveHandle(g->item + 0xD0) : 0;
    if (!g->ent || !Read(g->ent + 0x10, &g->link))
        return false;
    if (g->link)
        Read(g->link, &g->node);
    else
        g->node = g->ent;
    return g->node >= 0x10000;
}

// GUN BONES (2026-11-29, user: the attach point is at the back of every weapon -- "look into the weapon bones and see
// if there is a better transform that states grip for the hands"). The gun entity has its own animated owner (a
// component with the body owner's vtable GRB.exe+4645E28): its pose [owner+0x1F8], skeleton [pose+0x240] (records at
// +0x70: word 0 parent, words 6-7 the name hash = CRC32 of the bone's name). Appended to bpvr_gun_bones.txt each
// time the current weapon changes: every bone's parent, hash, local position and position in the gun's own frame
// (the gun root = the gun entity), for the names to be matched against the game's strings.
void DumpGunSkeleton(uintptr_t gunEnt, uintptr_t item)
{
    uintptr_t comps = 0, owner = 0;
    unsigned short count = 0;
    if (!gunEnt || !Read(gunEnt + 0x90, &comps) || !comps || !Read(gunEnt + 0x9A, &count))
        return;
    const uintptr_t ownerVt = Base() + 0x4645E28;
    for (unsigned i = 0; i < count && i < 128 && !owner; ++i)
    {
        uintptr_t c = 0, vt = 0;
        if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && ReadVt(c, &vt) && vt == ownerVt)
            owner = c;
    }
    uintptr_t pose = 0, bones = 0, skel = 0, recs = 0;
    unsigned short n = 0;
    unsigned flags = 0;
    const std::string path = ModuleFolder() + "bpvr_gun_bones.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "a") || !f)
        return;
    fprintf(f, "\n=== gun entity %p, item %p, its animated owner %p\n", reinterpret_cast<void*>(gunEnt), reinterpret_cast<void*>(item),
            reinterpret_cast<void*>(owner));
    if (!owner || !Read(owner + 0x1F8, &pose) || !pose || !Read(pose + kPoseBones, &bones) || !Read(pose + kPoseFlags, &flags) ||
        !Read(pose + 0x240, &skel) || !skel || !Read(skel + 0x62, &n) || !n || n > 1000 || !Read(skel + 0x70, &recs) || !recs)
    {
        fprintf(f, "no pose / skeleton (pose %p, skeleton %p, %u bones)\n", reinterpret_cast<void*>(pose), reinterpret_cast<void*>(skel), n);
        fclose(f);
        BPVR_LOG("gun bones: the gun's skeleton not readable (owner %p)", reinterpret_cast<void*>(owner));
        return;
    }
    std::vector<uint16_t> rec(static_cast<size_t>(n) * 8), parents(n);
    std::vector<float> raw(static_cast<size_t>(n) * 8), model;
    if (!ReadBytes(recs, rec.data(), rec.size() * sizeof(uint16_t)) || !ReadBytes(bones, raw.data(), raw.size() * sizeof(float)))
    {
        fclose(f);
        return;
    }
    for (int b = 0; b < n; ++b)
        parents[b] = rec[8 * static_cast<size_t>(b)];
    const bool parentRelative = (flags & (1u << 26)) != 0;
    if (parentRelative)
        WalkParents(parents, raw, &model);
    else
        model = raw;
    fprintf(f, "%u bones, flags %08X (%s); columns: index parent hash | local x y z | in the gun's frame x y z | rotation x y z w\n", n, flags,
            parentRelative ? "parent-relative, walked" : "as stored");
    for (int b = 0; b < n; ++b)
    {
        const uint32_t hash = rec[8 * static_cast<size_t>(b) + 6] | (static_cast<uint32_t>(rec[8 * static_cast<size_t>(b) + 7]) << 16);
        const float* l = &raw[8 * static_cast<size_t>(b)];
        const float* m = &model[8 * static_cast<size_t>(b)];
        fprintf(f, "%3d %5d %08X | %7.3f %7.3f %7.3f | %7.3f %7.3f %7.3f | %6.3f %6.3f %6.3f %6.3f\n", b, parents[b] == 0xFFFF ? -1 : parents[b], hash,
                l[0], l[1], l[2], m[0], m[1], m[2], m[4], m[5], m[6], m[7]);
    }
    fclose(f);
    BPVR_LOG("gun bones: %u bones of gun %p appended to %s", n, reinterpret_cast<void*>(gunEnt), path.c_str());
}

const char* NamedBone(const IkShared& s, int b, char* buf, size_t size); // (below)

// BONE MOTION LOG (settings::kBoneMotionLog, test, 2026-12-03; user: the game has no head facing of its own, so "there
// must be a layer of bones for the head that follows movement direction that isn't tied to the root"; the logger
// "should start from the head and capture down the furthest parent that moved"). At the capture point, on the
// animation's own pose (before our edits), for each bone from the head down its parent chain to the root: its OWN
// rotation against the reference pose, as model-space yaw -- P * (L * Lref^-1) * P^-1 about up, P = its parent's
// animated model rotation, so a parent's turn isn't counted again -- averaged per movement sector (IkFrame), and how
// much its local rotation / position changes per frame, still vs moving. The 5 s log prints the chain from the head
// down to the furthest bone that moved. Holds g_ikMutex (the caller's).
float YawDeg(const float q[4])
{
    return std::atan2(2.0f * (q[3] * q[2] + q[0] * q[1]), 1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2])) * 57.29578f;
}

void BoneMotionCapture(IkShared& s, const std::vector<float>& raw, int count)
{
    if (s.head < 0 || s.head >= count || static_cast<int>(s.parents.size()) != count)
        return;
    if (s.headChain.empty() || s.headChain[0].bone != s.head)
    {
        s.headChain.clear();
        for (int b = s.head, k = 0; b >= 0 && b < count && k < 64; ++k)
        {
            IkShared::ChainMotion c;
            c.bone = b;
            s.headChain.push_back(c);
            const uint16_t p = s.parents[b];
            b = p == 0xFFFF ? -1 : p;
        }
        memset(s.chainN, 0, sizeof(s.chainN));
        memset(s.chainMoveN, 0, sizeof(s.chainMoveN));
    }
    // The reference locals of the chain.
    uintptr_t rp = 0;
    PoseHeader rh;
    if (!Read(s.owner + 0x1F0, &rp) || !rp || !ReadExactPose(rp, &rh) || rh.count != count)
        return;
    const int n = static_cast<int>(s.headChain.size());
    const int sector = s.moveSector;
    const int moving = s.moveSpeed > 1.0f ? 1 : s.moveSpeed < 0.2f ? 0 : -1;
    // The animated model rotations down the chain, root first.
    std::vector<float> model(static_cast<size_t>(n) * 4);
    for (int i = n - 1; i >= 0; --i)
    {
        const float* lq = &raw[8 * static_cast<size_t>(s.headChain[i].bone) + 4];
        if (i == n - 1)
            memcpy(&model[4 * static_cast<size_t>(i)], lq, 4 * sizeof(float));
        else
            QuatMul(&model[4 * static_cast<size_t>(i + 1)], lq, &model[4 * static_cast<size_t>(i)]);
    }
    for (int i = 0; i < n; ++i)
    {
        IkShared::ChainMotion& c = s.headChain[i];
        const float* l = &raw[8 * static_cast<size_t>(c.bone)];
        float ref[8];
        if (!ReadBytes(rh.bones + 0x20 * static_cast<uintptr_t>(c.bone), ref, sizeof(ref)))
            return;
        float ri[4], rel[4], own[4], pinv[4], tmp[4];
        QConj(ref + 4, ri);
        QuatMul(l + 4, ri, rel);
        if (i + 1 < n)
        {
            const float* pm = &model[4 * static_cast<size_t>(i + 1)];
            QConj(pm, pinv);
            QuatMul(pm, rel, tmp);
            QuatMul(tmp, pinv, own);
        }
        else
            memcpy(own, rel, sizeof(own));
        if (sector >= 0)
            c.yaw[sector] += YawDeg(own);
        if (c.have && moving >= 0)
        {
            const float d = std::fabs(l[4] * c.lastQ[0] + l[5] * c.lastQ[1] + l[6] * c.lastQ[2] + l[7] * c.lastQ[3]);
            c.turn[moving] += 2.0f * std::acos(std::fmin(1.0f, d)) * 57.29578f;
            const float dx = l[0] - c.lastP[0], dy = l[1] - c.lastP[1], dz = l[2] - c.lastP[2];
            c.shift[moving] += std::sqrt(dx * dx + dy * dy + dz * dz) * 100.0f;
        }
        memcpy(c.lastQ, l + 4, sizeof(c.lastQ));
        memcpy(c.lastP, l, sizeof(c.lastP));
        c.have = true;
    }
    if (sector >= 0)
    {
        s.chainCapsule[sector] += s.capsuleYawRel;
        ++s.chainN[sector];
    }
    if (moving >= 0)
        ++s.chainMoveN[moving];
}

// The 5 s lines: the whole chain from the head down (6 bones live 08:47: Head 160, Neck 159, Spine2 75, Spine1 74,
// Spine 73, the root 0 -- no Hips bone in it), the capsule's yaw against the camera per direction, and two marks: the
// furthest parent that moved at all (turns > 0.05 deg or shifts > 0.02 cm per frame while moving: in a run that is
// every bone, the run cycle) and the furthest whose OWN yaw depends on the direction (> 2 deg between sectors seen).
void BoneMotionLog(IkShared& s)
{
    const int n = static_cast<int>(s.headChain.size());
    if (!n)
        return;
    auto avg = [](double sum, long long cnt) { return cnt ? sum / static_cast<double>(cnt) : 0.0; };
    auto cell = [&](char* out, size_t size, double sum, long long cnt) {
        if (cnt >= 10)
            snprintf(out, size, "%+.1f", avg(sum, cnt));
        else
            snprintf(out, size, "-");
    };
    int moved = 0, directional = -1;
    for (int i = 0; i < n; ++i)
    {
        const IkShared::ChainMotion& c = s.headChain[i];
        double lo = 1e9, hi = -1e9;
        for (int k = 0; k < 5; ++k)
            if (s.chainN[k] >= 10)
            {
                lo = std::fmin(lo, avg(c.yaw[k], s.chainN[k]));
                hi = std::fmax(hi, avg(c.yaw[k], s.chainN[k]));
            }
        if (avg(c.turn[1], s.chainMoveN[1]) > 0.05 || avg(c.shift[1], s.chainMoveN[1]) > 0.02)
            moved = i;
        if (hi > lo && hi - lo > 2.0)
            directional = i;
    }
    char cap[5][16];
    for (int k = 0; k < 5; ++k)
        cell(cap[k], sizeof(cap[k]), s.chainCapsule[k], s.chainN[k]);
    BPVR_LOG("bone motion (head down its parents, 5 s; directions against the game camera): frames still %lld, forward %lld, left %lld, "
             "right %lld, back %lld (moving = over 1 m/s). The capsule's yaw from the camera: still %s / fwd %s / left %s / right %s / back "
             "%s deg (+ left). Furthest parent that moved: %d %s; furthest whose own yaw follows the direction: %s",
             s.chainN[0], s.chainN[1], s.chainN[2], s.chainN[3], s.chainN[4], cap[0], cap[1], cap[2], cap[3], cap[4], s.headChain[moved].bone,
             BoneName(s.headChain[moved].bone), directional >= 0 ? BoneName(s.headChain[directional].bone) : "none");
    for (int i = 0; i < n; ++i)
    {
        const IkShared::ChainMotion& c = s.headChain[i];
        char yaw[5][16];
        for (int k = 0; k < 5; ++k)
            cell(yaw[k], sizeof(yaw[k]), c.yaw[k], s.chainN[k]);
        char buf[64] = "";
        BPVR_LOG("  %d %s: own yaw still %s / fwd %s / left %s / right %s / back %s deg; turns %.2f deg per frame moving, %.2f still; "
                 "shifts %.3f cm per frame moving, %.3f still",
                 c.bone, *BoneName(c.bone) ? BoneName(c.bone) : NamedBone(s, c.bone, buf, sizeof(buf)), yaw[0], yaw[1], yaw[2], yaw[3], yaw[4],
                 avg(c.turn[1], s.chainMoveN[1]), avg(c.turn[0], s.chainMoveN[0]), avg(c.shift[1], s.chainMoveN[1]),
                 avg(c.shift[0], s.chainMoveN[0]));
    }
    for (IkShared::ChainMotion& c : s.headChain)
    {
        memset(c.yaw, 0, sizeof(c.yaw));
        memset(c.turn, 0, sizeof(c.turn));
        memset(c.shift, 0, sizeof(c.shift));
    }
    memset(s.chainN, 0, sizeof(s.chainN));
    memset(s.chainMoveN, 0, sizeof(s.chainMoveN));
    memset(s.chainCapsule, 0, sizeof(s.chainCapsule));
}

// SHOOTER STANCE LEGS (2026-12-05, user: with the shooter stance and "Lock root to camera forward" "the feet walk at a
// slight angle since the root is normally slightly rotated right in shooter stance ... counter rotate the hips down from
// the root's desired rotation that we overwrite"). No setting: while the shooter stance is on and the root's rotation is
// replaced by the camera's, the legs rig (bone Hips, the root's other child; the upper body is under Spine) gets the
// difference back, D = camera root^-1 * animated root, about the root's origin (its local position and rotation turned
// by D), so the legs and feet stay where the animation put them while the upper body faces the camera. The turn is
// capped at 90 deg.
std::atomic<int> g_legsCountered{0};
std::atomic<float> g_legsCounterDeg{0.0f};
void ShooterLegsCounter(const IkShared& s, uintptr_t bones, std::vector<float>& raw, const float animQ[4], const float faceQ[4], int count)
{
    if (!g_ghForced[0].load(std::memory_order_relaxed) || s.legs <= 0 || s.legs >= count)
        return;
    float inv[4], d[4];
    QConj(faceQ, inv);
    QuatMul(inv, animQ, d);
    NormalizeQuat(d);
    if (d[3] < 0.0f)
        for (float& c : d)
            c = -c;
    float ang = 2.0f * std::acos(std::fmin(1.0f, d[3]));
    const float cap = 1.5707963f;
    if (ang > cap)
    {
        // Same axis, 90 deg.
        const float sn = std::sqrt(std::fmax(1e-12f, 1.0f - d[3] * d[3]));
        const float h = 0.5f * cap, k = std::sin(h) / sn;
        d[0] *= k, d[1] *= k, d[2] *= k, d[3] = std::cos(h);
        ang = cap;
    }
    float* L = &raw[8 * static_cast<size_t>(s.legs)];
    // Still our own last write (not re-animated since): not turned twice. (Rotation only: ROOT MODE 3 moves this bone's
    // position after us and keeps its own "still ours" check.)
    static float lastRot[4] = {};
    if (memcmp(L + 4, lastRot, sizeof(lastRot)) == 0)
        return;
    float p[3], q[4];
    QuatRotate(d, L, p);
    QuatMul(d, L + 4, q);
    NormalizeQuat(q);
    memcpy(L, p, sizeof(p));
    memcpy(L + 4, q, sizeof(q));
    WriteBytes(bones + 0x20 * static_cast<uintptr_t>(s.legs), p, sizeof(p));
    WriteBytes(bones + 0x20 * static_cast<uintptr_t>(s.legs) + 0x10, q, sizeof(q));
    memcpy(lastRot, q, sizeof(lastRot));
    g_legsCountered.fetch_add(1, std::memory_order_relaxed);
    g_legsCounterDeg.store(ang * 57.29578f, std::memory_order_relaxed);
}


// MOVEMENT FOLLOWS THE HEAD + BODY FACES MOVEMENT (2026-12-10; settings::kMoveFollowsHead, kRootFacesCamera 3). The game
// moves the player relative to its camera's yaw (stereo.cpp SetRawCameraYaw); the XInput hook (hooks.cpp) turns the
// left stick by head yaw - camera yaw, so forward = where the head looks, and notes the way the player is moving (world
// yaw) for the root to face; it is kept when the stick is let go.
std::atomic<float> g_rawCamYaw{0.0f};
std::atomic<unsigned long long> g_rawCamYawTick{0};
std::atomic<float> g_moveFaceYaw{0.0f};
std::atomic<bool> g_haveMoveFace{false};
std::atomic<unsigned long long> g_moveFaceTick{0}; // (HEAD DIRECTION: when the stick last moved the player)

bool HeadYawNow(float* yaw)
{
    if (!g_headTargetTick || GetTickCount64() - g_headTargetTick > 250)
        return false;
    float q[4], f[3];
    memcpy(q, g_headTarget, sizeof(q));
    const float fwd[3] = {0.0f, 1.0f, 0.0f};
    QuatRotate(q, fwd, f);
    if (f[0] * f[0] + f[1] * f[1] < 1e-4f)
        return false;
    *yaw = std::atan2(-f[0], f[1]);
    return true;
}
bool HandsCenterYaw(float* yaw); // BODY FACES THE HANDS (kRootFacesCamera 4), below the world hands
extern float g_hipsModel[3]; // (BODY FACES THE HANDS: the hips as posed, below)
extern bool g_haveHips;
// TIMED BODY TURN (2026-12-10, user: "a wide curve over 5 seconds would have most of the body movement near the end of
// that 5 seconds rather than linear"; later: the chest's follow time too). A new facing (over 15 deg from the one being
// turned to) starts a turn from where it is now, over `seconds` along kBodyTurnCurve (t^2 / t^3: slow start, most of it
// at the end); smaller changes move the end of the turn under way. The result never moves faster than maxRate (rad/s,
// at least the curve's own top speed), so a moved end or a restart can't jump (a jump read as a stutter).
struct TimedYaw
{
    float from = 0.0f, to = 0.0f, out = 0.0f;
    bool have = false;
    std::chrono::steady_clock::time_point start, last;

    float Update(float target, float seconds, float maxRate)
    {
        const auto now = std::chrono::steady_clock::now();
        const float turnS = std::fmax(0.0f, seconds);
        if (!have)
        {
            from = to = out = target;
            start = now - std::chrono::seconds(60);
            last = now;
            have = true;
            return out;
        }
        const float dt = static_cast<float>(std::fmin(0.1, std::chrono::duration<double>(now - last).count()));
        last = now;
        if (std::fabs(std::remainder(target - to, 6.2831853f)) > 0.26f)
        {
            from = out;
            to = target;
            start = now;
        }
        else
            to = target;
        float t = turnS > 0.0f ? static_cast<float>(std::chrono::duration<double>(now - start).count() / turnS) : 1.0f;
        t = std::fmin(1.0f, std::fmax(0.0f, t));
        switch (settings::kBodyTurnCurve)
        {
        case 1: t = t * t; break;                                       // relaxed: most of it late
        case 2: t = t * t * t; break;                                   // more relaxed
        case 3: t = 1.0f - (1.0f - t) * (1.0f - t); break;              // steep: most of it early
        case 4: t = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t); break; // more steep
        default: break;                                                 // linear
        }
        const float want = std::remainder(from + std::remainder(to - from, 6.2831853f) * t, 6.2831853f);
        const float span = std::fabs(std::remainder(to - from, 6.2831853f));
        const float rate = turnS > 0.0f ? std::fmax(maxRate, 3.0f * span / turnS * 1.2f) : 1000.0f;
        const float step = std::remainder(want - out, 6.2831853f);
        const float maxStep = rate * std::fmax(dt, 0.001f);
        out = std::remainder(out + std::fmax(-maxStep, std::fmin(maxStep, step)), 6.2831853f);
        return out;
    }
};
TimedYaw g_legsTurn, g_chestTurn;
TimedYaw g_hbLegsTurn, g_hbChestTurn; // (HEAD DIRECTION, game.cpp HeadBoneIk)
// (HEAD DIRECTION) A turn of the whole facing at once (the right stick turning our yaw W): from, to and out all move by d.
float g_hbLegsHeldShift = 0.0f; // (HEAD DIRECTION: the right stick's turn for the held legs facing, applied where it lives)
void ShiftTimedYaw(TimedYaw& t, float d)
{
    if (!t.have)
        return;
    t.from = std::remainder(t.from + d, 6.2831853f);
    t.to = std::remainder(t.to + d, 6.2831853f);
    t.out = std::remainder(t.out + d, 6.2831853f);
}

// ROOT FACES THE CAMERA (settings::kRootFacesCamera): the camera's yaw in the character's (capsule's) frame, radians,
// +left (1 the game camera, 2 the headset). False when off or the source is stale. The root's rotation is then the
// base facing turned by it; the head lock's turn limit is measured from it (the body's facing is no longer the capsule's).
static bool RootFaceYaw(const float frameRot[4], float* yaw)
{
    const int faceMode = std::clamp(settings::kRootFacesCamera, 0, 5);
    if (!faceMode)
        return false;
    const unsigned long long tnow = GetTickCount64();
    float wq[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (faceMode == 1 && tnow - g_cameraYawTick.load(std::memory_order_relaxed) < 250)
    {
        const float y = g_cameraYaw.load(std::memory_order_relaxed);
        wq[2] = std::sin(0.5f * y);
        wq[3] = std::cos(0.5f * y);
    }
    else if (faceMode == 2 && g_headTargetTick && tnow - g_headTargetTick < 250)
        memcpy(wq, g_headTarget, sizeof(wq));
    else if (faceMode >= 3)
    {
        // The way the player moves (kept when stopping) / between the hands; before any, the head. Turned to as timed below.
        static float smooth = 0.0f;
        static bool have = false;
        static std::chrono::steady_clock::time_point last;
        const auto now = std::chrono::steady_clock::now();
        float target = 0.0f;
        static float held = 0.0f;
        static bool haveHeld = false;
        if (faceMode == 4 && HandsCenterYaw(&target))
        {
            // (CHEST TURN LIMIT: at most kChestTurnLimitDeg either side of the head, staying on its side past it.)
            float head4 = 0.0f;
            if (HeadYawNow(&head4))
            {
                static float lastRel = 0.0f;
                const float lim = settings::kChestTurnLimitDeg * 0.0174533f;
                const float rel = std::remainder(target - head4, 6.2831853f);
                float c = std::fmax(-lim, std::fmin(lim, rel));
                if (std::fabs(rel) > lim && (c > 0.0f) != (lastRel > 0.0f) && std::fabs(lastRel) > 0.5f * lim)
                    c = lastRel > 0.0f ? lim : -lim;
                lastRel = c;
                target = std::remainder(head4 + c, 6.2831853f);
            }
            held = target; // (4: between the hands; held while they're down)
            haveHeld = true;
        }
        else if (faceMode == 4 && haveHeld)
            target = held;
        else if ((faceMode == 3 || faceMode == 5) && g_haveMoveFace.load(std::memory_order_relaxed)) // (5: the legs)
        {
            target = g_moveFaceYaw.load(std::memory_order_relaxed);
            // (2026-12-10, user: "feet facing need a limit. Start with 90 to either side of forward, once reached, they need
            // to rotate in inverse so they don't spin around the body") Past kLegsFaceLimitDeg from the head's facing (10 deg
            // either way of it to switch back and forth), the legs face the opposite way: moving backward, not turning round.
            static bool backward = false;
            float head = 0.0f;
            if (settings::kLegsFaceLimitDeg < 179.0f && HeadYawNow(&head))
            {
                const float rel = std::fabs(std::remainder(target - head, 6.2831853f)) * 57.29578f;
                if (!backward && rel > settings::kLegsFaceLimitDeg + 10.0f)
                    backward = true;
                else if (backward && rel < settings::kLegsFaceLimitDeg - 10.0f)
                    backward = false;
            }
            else
                backward = false;
            if (backward)
                target = std::remainder(target + 3.14159265f, 6.2831853f);
        }
        else if (!HeadYawNow(&target))
            return false;
        smooth = g_legsTurn.Update(target, settings::kBodyTurnSeconds, 3.1416f); // TIMED BODY TURN (above)
        have = true;
        last = now;
        wq[2] = std::sin(0.5f * smooth);
        wq[3] = std::cos(0.5f * smooth);
    }
    else
        return false;
    float inv[4], rel[4], f[3];
    const float fwd[3] = {0.0f, 1.0f, 0.0f}; // forward: +Y in the world and the character's frame
    QConj(frameRot, inv);
    QuatMul(inv, wq, rel);
    QuatRotate(rel, fwd, f);
    if (f[0] * f[0] + f[1] * f[1] <= 1e-4f)
        return false;
    *yaw = std::atan2(-f[0], f[1]);
    return true;
}

// ADS BONE TRACE (2026-12-03, user: with "No game ADS animation" on movement locks, so cancel parts of the animation
// instead -- "the body moves back and down, so the hands become stretched and pull back due to IK"; trace every bone
// translation the ADS animation has). The game's own local pose [owner+0x1F8], read BEFORE our edits, at two stages:
// GRAPH (the capture stage, graph +0x58) and FINAL (the last stage, component +0x168, after the model-space pass is
// converted back -- the raise / ADS blend lives there, AFTER US 18:34). Baseline = the average of the 16 frames before
// each ADS press (the game asking for ADS, ours or LT). Window: up to 2 s, or until released. Per bone, against the
// baseline, in the CHARACTER frame (x right, y fwd, z up, cm / deg): its OWN move (local translation change, turned
// by the parent's model rotation), its OWN turn (rotation vector, pitch x / roll y / yaw z), and where it ends up in the
// model (walked). "settled" = the average from 0.8 s on, "peak" = the biggest. Rows: any bone whose own move > 0.2 cm,
// own turn > 0.5 deg or model move > 0.5 cm at either stage, in skeleton order (indented by depth). The first 6 presses,
// appended to bpvr_ads_bones.txt (game folder; emptied at the first press of the session), a top-10 summary logged.
// Holds g_ikMutex (the caller's).
namespace
{
struct AdsBoneStage
{
    std::vector<float> ring[16];
    int ringNext = 0, ringN = 0;
    std::vector<float> base, baseModel;           // averaged locals, walked
    std::vector<double> sumMove, sumTurn, sumPos; // n*3 each, frames from 0.8 s
    std::vector<float> peakMove, peakTurn, peakPos; // n (lengths)
    int settledN = 0, frames = 0;
};
struct AdsBoneTraceState
{
    AdsBoneStage stage[2];
    bool active = false, adsWas = false;
    unsigned long long t0 = 0;
    int windows = 0, n = 0;
} g_adsBones;

void RotVecDeg(const float q[4], float out[3])
{
    float w = q[3], x = q[0], y = q[1], z = q[2];
    if (w < 0.0f)
    {
        w = -w;
        x = -x;
        y = -y;
        z = -z;
    }
    const float sl = std::sqrt(x * x + y * y + z * z);
    const float a = 2.0f * std::atan2(sl, w) * 57.29578f;
    const float k = sl > 1e-7f ? a / sl : 0.0f;
    out[0] = x * k;
    out[1] = y * k;
    out[2] = z * k;
}

// own move (char frame), own turn (char frame rot vec) and model position delta of bone b, now vs the baseline
void AdsBoneDelta(const IkShared& s, const AdsBoneStage& st, const std::vector<float>& now, const std::vector<float>& nowModel, int b,
                  float move[3], float turn[3], float pos[3])
{
    const float* l = &now[8 * static_cast<size_t>(b)];
    const float* l0 = &st.base[8 * static_cast<size_t>(b)];
    const uint16_t p = s.parents[b];
    const float ident[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float* pq = p == 0xFFFF || p >= b ? ident : &st.baseModel[8 * static_cast<size_t>(p) + 4];
    const float d[3] = {l[0] - l0[0], l[1] - l0[1], l[2] - l0[2]};
    QuatRotate(pq, d, move);
    float inv[4], rel[4], pinv[4], tmp[4], own[4];
    QConj(l0 + 4, inv);
    QuatMul(l + 4, inv, rel);
    QConj(pq, pinv);
    QuatMul(pq, rel, tmp);
    QuatMul(tmp, pinv, own);
    RotVecDeg(own, turn);
    for (int a = 0; a < 3; ++a)
    {
        move[a] *= 100.0f;
        pos[a] = (nowModel[8 * static_cast<size_t>(b) + a] - st.baseModel[8 * static_cast<size_t>(b) + a]) * 100.0f;
    }
}

void AdsBoneReport(const IkShared& s, unsigned long long ms)
{
    AdsBoneTraceState& t = g_adsBones;
    const int n = t.n;
    FILE* f = nullptr;
    if (fopen_s(&f, (bpvr::ModuleFolder() + "bpvr_ads_bones.txt").c_str(), t.windows == 1 ? "w" : "a") || !f)
        return;
    if (t.windows == 1)
        fprintf(f, "ADS BONE TRACE: the game's own local pose (before our edits) against the 16 frames before each ADS press.\n"
                   "Character frame, x right / y fwd / z up. move = the bone's OWN translation change (cm, turned into the character frame by its parent),\n"
                   "turn = its OWN rotation change (deg, rotation vector: x pitch, y roll, z yaw), model = where it ends up (cm, walked).\n"
                   "GRAPH = graph +0x58 stage, FINAL = the last stage (component +0x168, after the model-space blend). settled = avg from 0.8 s, peak = largest.\n");
    fprintf(f, "\n===== ADS press %d: %llu ms, frames GRAPH %d / FINAL %d, settled frames %d / %d\n", t.windows, ms, t.stage[0].frames, t.stage[1].frames,
            t.stage[0].settledN, t.stage[1].settledN);
    std::vector<int> depth(n, 0);
    for (int b = 0; b < n; ++b)
        depth[b] = s.parents[b] == 0xFFFF || s.parents[b] >= b ? 0 : depth[s.parents[b]] + 1;
    struct Top
    {
        int b;
        float v;
        int st;
    };
    std::vector<Top> tops;
    for (int b = 0; b < n; ++b)
    {
        bool show = false;
        for (int k = 0; k < 2; ++k)
        {
            const AdsBoneStage& st = t.stage[k];
            if (st.peakMove.size() != static_cast<size_t>(n))
                continue;
            show |= st.peakMove[b] > 0.2f || st.peakTurn[b] > 0.5f || st.peakPos[b] > 0.5f;
        }
        if (!show)
            continue;
        char nb[64];
        const char* name = NamedBone(s, b, nb, sizeof(nb));
        const int part = static_cast<int>(s.part.size()) == n ? s.part[b] : -1;
        fprintf(f, "%*s%d %s (parent %d, part %d)\n", 2 * std::min(depth[b], 30), "", b, name, s.parents[b] == 0xFFFF ? -1 : s.parents[b], part);
        for (int k = 0; k < 2; ++k)
        {
            const AdsBoneStage& st = t.stage[k];
            if (st.peakMove.size() != static_cast<size_t>(n))
                continue;
            const size_t i = 3 * static_cast<size_t>(b);
            if (st.settledN)
            {
                const double c = 1.0 / st.settledN;
                fprintf(f, "%*s  %s settled: move %+6.1f %+6.1f %+6.1f | turn %+6.1f %+6.1f %+6.1f | model %+6.1f %+6.1f %+6.1f", 2 * std::min(depth[b], 30), "",
                        k ? "FINAL" : "GRAPH", st.sumMove[i] * c, st.sumMove[i + 1] * c, st.sumMove[i + 2] * c, st.sumTurn[i] * c, st.sumTurn[i + 1] * c,
                        st.sumTurn[i + 2] * c, st.sumPos[i] * c, st.sumPos[i + 1] * c, st.sumPos[i + 2] * c);
                const float mv = static_cast<float>(std::sqrt(st.sumMove[i] * st.sumMove[i] + st.sumMove[i + 1] * st.sumMove[i + 1] +
                                                              st.sumMove[i + 2] * st.sumMove[i + 2]) * c);
                if (b > 0 && mv > 0.2f)
                    tops.push_back({b, mv, k});
            }
            else
                fprintf(f, "%*s  %s settled: -", 2 * std::min(depth[b], 30), "", k ? "FINAL" : "GRAPH");
            fprintf(f, " || peak move %.1f turn %.1f model %.1f\n", st.peakMove[b], st.peakTurn[b], st.peakPos[b]);
        }
    }
    fclose(f);
    std::sort(tops.begin(), tops.end(), [](const Top& a, const Top& b) { return a.v > b.v; });
    char line[900];
    int len = 0;
    for (size_t i = 0; i < tops.size() && i < 10 && len < static_cast<int>(sizeof(line)) - 64; ++i)
    {
        char nb[64];
        len += snprintf(line + len, sizeof(line) - len, "%s%s %d %s %.1f", i ? ", " : "", tops[i].st ? "FINAL" : "GRAPH", tops[i].b,
                        NamedBone(s, tops[i].b, nb, sizeof(nb)), tops[i].v);
    }
    BPVR_LOG("ads bones %d (%llu ms): biggest own translations settled (cm): %s -- full table in bpvr_ads_bones.txt", t.windows, ms,
             tops.empty() ? "none" : line);
}

// stage 0 = GRAPH (capture point), 1 = FINAL (last edit point); called before any edit of that stage.
void AdsBoneTrace(IkShared& s, int stageIdx)
{
    AdsBoneTraceState& t = g_adsBones;
    const int n = static_cast<int>(s.parents.size());
    if (t.windows >= 6 && !t.active)
        return;
    uintptr_t pose = 0;
    PoseHeader h;
    if (!n || !Read(s.owner + 0x1F8, &pose) || !ReadExactPose(pose, &h) || h.count != n || !h.Global())
        return;
    static std::vector<float> now, nowModel;
    now.resize(static_cast<size_t>(n) * 8);
    if (!ReadBytes(h.bones, now.data(), now.size() * sizeof(float)))
        return;
    if (t.n != n)
    {
        t = AdsBoneTraceState{};
        t.n = n;
    }
    const unsigned long long ms = GetTickCount64();
    AdsBoneStage& st = t.stage[stageIdx];
    if (stageIdx == 0)
    {
        vrinput::PadState pad;
        const bool ads = g_adsWant[0].load(std::memory_order_relaxed) == 1 || AdsWanted() || (vrinput::GetPad(&pad) && pad.leftTrigger > 100);
        const bool press = ads && !t.adsWas;
        t.adsWas = ads;
        if (t.active && (ms - t.t0 >= 2000 || (!ads && ms - t.t0 >= 300)))
        {
            t.active = false;
            AdsBoneReport(s, ms - t.t0);
        }
        if (press && !t.active && t.windows < 6 && t.stage[0].ringN >= 16 && t.stage[1].ringN >= 16)
        {
            ++t.windows;
            t.active = true;
            t.t0 = ms;
            for (AdsBoneStage& g : t.stage)
            {
                // baseline: average of the ring (quaternions sign-aligned to the first, normalised)
                g.base.assign(static_cast<size_t>(n) * 8, 0.0f);
                for (int r = 0; r < 16; ++r)
                    for (int b = 0; b < n; ++b)
                    {
                        const float* x = &g.ring[r][8 * static_cast<size_t>(b)];
                        const float* x0 = &g.ring[0][8 * static_cast<size_t>(b)];
                        float* o = &g.base[8 * static_cast<size_t>(b)];
                        const float sg = x[4] * x0[4] + x[5] * x0[5] + x[6] * x0[6] + x[7] * x0[7] < 0.0f ? -1.0f : 1.0f;
                        for (int a = 0; a < 3; ++a)
                            o[a] += x[a] / 16.0f;
                        for (int a = 4; a < 8; ++a)
                            o[a] += sg * x[a];
                    }
                for (int b = 0; b < n; ++b)
                {
                    float* o = &g.base[8 * static_cast<size_t>(b)];
                    const float l = std::sqrt(o[4] * o[4] + o[5] * o[5] + o[6] * o[6] + o[7] * o[7]);
                    for (int a = 4; a < 8; ++a)
                        o[a] = l > 1e-6f ? o[a] / l : (a == 7 ? 1.0f : 0.0f);
                }
                WalkParents(s.parents, g.base, &g.baseModel);
                g.sumMove.assign(static_cast<size_t>(n) * 3, 0.0);
                g.sumTurn.assign(static_cast<size_t>(n) * 3, 0.0);
                g.sumPos.assign(static_cast<size_t>(n) * 3, 0.0);
                g.peakMove.assign(n, 0.0f);
                g.peakTurn.assign(n, 0.0f);
                g.peakPos.assign(n, 0.0f);
                g.settledN = g.frames = 0;
            }
        }
    }
    if (!t.active)
    {
        st.ring[st.ringNext] = now;
        st.ringNext = (st.ringNext + 1) % 16;
        st.ringN = std::min(st.ringN + 1, 16);
        return;
    }
    if (st.base.size() != now.size())
        return;
    WalkParents(s.parents, now, &nowModel);
    const bool settled = ms - t.t0 >= 800;
    ++st.frames;
    if (settled)
        ++st.settledN;
    for (int b = 0; b < n; ++b)
    {
        float mv[3], tu[3], ps[3];
        AdsBoneDelta(s, st, now, nowModel, b, mv, tu, ps);
        auto len = [](const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
        st.peakMove[b] = std::max(st.peakMove[b], len(mv));
        st.peakTurn[b] = std::max(st.peakTurn[b], len(tu));
        st.peakPos[b] = std::max(st.peakPos[b], len(ps));
        if (settled)
            for (int a = 0; a < 3; ++a)
            {
                st.sumMove[3 * static_cast<size_t>(b) + a] += mv[a];
                st.sumTurn[3 * static_cast<size_t>(b) + a] += tu[a];
                st.sumPos[3 * static_cast<size_t>(b) + a] += ps[a];
            }
    }
}
} // namespace

// HAND-OFF (settings.h kHandoff*; 2026-12-10, user: "like in MOHW, we want to grant full animation control (including head)
// such as entering vehicles ... disable our overrides for animation from the shoulders down, so our arms still work but
// the rest is resting in the pose expected. There may also be a ragdoll state"). The level for this frame: 1 = below the
// shoulders (no body facing / split, lean, crouch IK, body offset, torso turn, Animation off), 2 = everything (head, arms
// and the gun too). From the vehicle's phase (vehicle.cpp). (Ragdoll: a guess from the hips' distance to the capsule was
// removed the same day -- user: "disable this until we can find a concrete ragdoll state".)
int BodyHandoffLevel()
{
    int level = 0;
    const char* why = "";
    switch (vehicle::CurrentPhase())
    {
    case vehicle::Phase::Boarding:
    case vehicle::Phase::Leaving:
        level = settings::kHandoffBoarding;
        why = vehicle::CurrentPhase() == vehicle::Phase::Boarding ? "boarding" : "leaving";
        break;
    case vehicle::Phase::Seated:
        level = settings::kHandoffSeated;
        why = "seated";
        break;
    default:
        break;
    }
    level = std::clamp(level, 0, 2);
    static int lastLevel = -1;
    if (level != lastLevel)
    {
        lastLevel = level;
        static int logs = 0;
        if (logs++ < 80)
            BPVR_LOG("hand-off: %s%s%s", settings::kHandoffNames[level], level ? " to the game -- " : "", why);
        snprintf(settings::gHandoffNote, sizeof(settings::gHandoffNote), "now: %s%s%s", settings::kHandoffNames[level], level ? ", " : "", why);
    }
    return level;
}

void ChestWatch(const IkShared& s, int n, const std::vector<float>& locals, int where); // CHEST WATCH (below)
// HEAD BONE BODY IK (settings::kHeadBoneIk, view profile 3; 2026-12-11, user: "head movement in the real world, instead of
// moving the camera, moves the neck bone and down through our full body ik ... Then we have the camera attached but still
// get real world movement"; head turns with the headset; past the spine's reach the hips move and the legs bend). At the
// last edit stage, on the game's own animated pose (nothing else edits it in this mode):
//  - the head's target = the animated Head + the headset's PIVOT movement since the recenter (stereo.cpp: the headset's
//    position less the eye offset turned with it, against the standing reference -- nodding doesn't count twice);
//  - the spine (its first bone, pivot) leans toward it, up to kHbMaxLeanDeg of horizontal reach; beyond that the hips
//    shift sideways / forward (up to kHbMaxHipShiftCm); the height comes from the hips dropping (up to kHbMaxCrouchCm);
//  - the legs: two-bone IK putting each foot back where the animation had it (rotation kept);
//  - the head: the headset's rotation in the character's frame times a constant taken at the neutral (first frame /
//    recenter), so the head bone keeps its own axes;
//  - the whole model pose mirrored into [owner+0x200].
// The camera (stereo.cpp / HeadBoneEye) reads the Head bone back, so it rides the solved head.
namespace {
std::mutex g_hbIkMutex;
float g_hbIkDelta[3] = {};
float g_hbIkRot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
unsigned long long g_hbIkTick = 0;
bool g_hbIkReset = true;
float g_hbAnimHead[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // (the animated Head's world rotation, before our turn: the view's base)
unsigned long long g_hbAnimTick = 0;
// HEAD DIRECTION (2026-12-12): the chest's world yaw as posed (the head's parent body facing) with the head above, and
// whether the body is decoupled from the view (on foot with "Body follows hands and movement"): the view is then built
// from our yaw W + the headset, and the head counter-twists on the neck by W - this yaw.
float g_hbAnimBodyYaw = 0.0f;
bool g_hbDecoupled = false;
} // namespace

} // namespace (HEAD BONE BODY IK: these two are called from stereo.cpp)
void SetHeadBoneIkTarget(const float deltaWorld[3], const float headRotWorld[4])
{
    std::lock_guard<std::mutex> lock(g_hbIkMutex);
    memcpy(g_hbIkDelta, deltaWorld, sizeof(g_hbIkDelta));
    memcpy(g_hbIkRot, headRotWorld, sizeof(g_hbIkRot));
    g_hbIkTick = GetTickCount64();
}

// HEAD BONE VIEW (2026-12-12, user: "The camera should be following the head bone exactly"): the animated Head's world
// rotation from the last solve (before the headset's turn); false when older than 0.25 s.
bool HeadBoneAnimRotation(float q[4], float* bodyYaw, bool* decoupled)
{
    std::lock_guard<std::mutex> lock(g_hbIkMutex);
    if (!g_hbAnimTick || GetTickCount64() - g_hbAnimTick > 250)
        return false;
    memcpy(q, g_hbAnimHead, sizeof(g_hbAnimHead));
    if (bodyYaw)
        *bodyYaw = g_hbAnimBodyYaw;
    if (decoupled)
        *decoupled = g_hbDecoupled;
    return true;
}

bool HeadBoneBodyYaw(float* yaw)
{
    std::lock_guard<std::mutex> lock(g_hbIkMutex);
    if (!g_hbDecoupled || !g_hbAnimTick || GetTickCount64() - g_hbAnimTick > 250)
        return false;
    *yaw = g_hbAnimBodyYaw;
    return true;
}

void ResetHeadBoneIkNeutral()
{
    std::lock_guard<std::mutex> lock(g_hbIkMutex);
    g_hbIkReset = true;
}
namespace {

namespace {
void HbFromTo(const float* u, const float* v, float* q)
{
    const float lu = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]), lv = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    q[0] = q[1] = q[2] = 0.0f;
    q[3] = 1.0f;
    if (lu < 1e-6f || lv < 1e-6f)
        return;
    q[0] = u[1] * v[2] - u[2] * v[1];
    q[1] = u[2] * v[0] - u[0] * v[2];
    q[2] = u[0] * v[1] - u[1] * v[0];
    q[3] = lu * lv + (u[0] * v[0] + u[1] * v[1] + u[2] * v[2]);
    if (q[3] < 1e-6f * lu * lv)
        q[0] = q[1] = q[2] = 0.0f, q[3] = 1.0f;
    NormalizeQuat(q);
}

// HANDS ON THE GUN (see ApplyPoseEdits): each hand in the gun's frame on the pose in raw, low-passed. (2026-12-12: a function, so
// the head bone mode can learn it from the animation BEFORE a cancelled / adjusted arm -- user: cancelling the right arm put
// the right hand "way below the actual grip": it was learnt from the cancelled pose.)
void LearnAnimHands(IkShared& s, const std::vector<float>& raw, int count)
{
        static std::vector<float> animModel;
        WalkParents(s.parents, raw, &animModel);
        const int gb = s.gunDriveBone;
        const Xf gun = XfOf(&animModel[8 * static_cast<size_t>(gb)], &animModel[8 * static_cast<size_t>(gb) + 4]);
        const Xf gunInv = XfInv(gun);
        for (int side = 0; side < 2; ++side)
        {
            const int hb = s.hand[side];
            if (hb < 0 || hb >= count)
                continue;
            const Xf rel = XfMul(gunInv, XfOf(&animModel[8 * static_cast<size_t>(hb)], &animModel[8 * static_cast<size_t>(hb) + 4]));
            float* r = s.animHandRel[side];
            if (!s.animHandRelValid[side])
            {
                memcpy(r, rel.p, sizeof(rel.p));
                memcpy(r + 3, rel.q, sizeof(rel.q));
                s.animHandRelValid[side] = true;
                continue;
            }
            const float a = 0.25f;
            float q[4];
            memcpy(q, rel.q, sizeof(q));
            if (q[0] * r[3] + q[1] * r[4] + q[2] * r[5] + q[3] * r[6] < 0.0f)
                for (float& c : q)
                    c = -c;
            for (int k = 0; k < 3; ++k)
                r[k] += (rel.p[k] - r[k]) * a;
            for (int k = 0; k < 4; ++k)
                r[3 + k] += (q[k] - r[3 + k]) * a;
            NormalizeQuat(r + 3);
        }
}

// ADJUST ANIMATION FOR (settings::kHbAnim, view profile 3; 2026-12-12). Before the head bone IK, on the game's animated pose:
// each bone's local motion away from the static reference pose [owner+0x1F0] (the root: its base facing at the origin) is
// scaled per part and per axis -- position component by component, rotation as a rotation vector (log of anim *
// conj(ref), in the parent's axes) component by component -- 1 = as animated, 0 = the reference. The hands' grip on the
// gun is learnt first, from the animation as it is (user: an adjusted right arm put the hand "way below the actual grip").
// SPECIAL MOVES (kHbAnimBoost): an action of a class listed in actionwatch::kSpecialClasses running (2026-12-12: the first
// guess -- stance / root offset -- caught most idles) -- every strength goes toward 1 over kHbAnimBoostSeconds, and the
// smoothing (kHbAnimSmooth, per part: a low-pass on each bone's adjusted local rotation / position) toward off.
namespace {
void QLog(const float q[4], float v[3])
{
    float w = std::clamp(q[3], -1.0f, 1.0f);
    const float s = std::sqrt(std::fmax(0.0f, 1.0f - w * w));
    const float a = 2.0f * std::atan2(s, w);
    const float k = s > 1e-6f ? a / s : 2.0f;
    v[0] = q[0] * k;
    v[1] = q[1] * k;
    v[2] = q[2] * k;
}
void QExp(const float v[3], float q[4])
{
    const float a = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    const float s = a > 1e-6f ? std::sin(0.5f * a) / a : 0.5f;
    q[0] = v[0] * s;
    q[1] = v[1] * s;
    q[2] = v[2] * s;
    q[3] = std::cos(0.5f * a);
}
float g_hbBoost = 0.0f;
} // namespace

void HbAdjustAnimation(IkShared& s)
{
    const int n = static_cast<int>(s.parents.size());
    if (!n || static_cast<int>(s.part.size()) != n)
        return;
    uintptr_t pose = 0, rp = 0;
    PoseHeader h, rh;
    if (!Read(s.owner + 0x1F8, &pose) || !ReadExactPose(pose, &h) || h.count != n || !h.Global())
        return;
    static std::vector<float> raw, ref;
    raw.resize(static_cast<size_t>(n) * 8);
    if (!ReadBytes(h.bones, raw.data(), raw.size() * sizeof(float)))
        return;
    // the grip, from the animation as it is
    if (settings::kHandsOnGun && s.gunGripValid && s.gunDriveBone >= 0 && s.gunDriveBone < n)
        LearnAnimHands(s, raw, n);
    if (vehicle::CurrentPhase() != vehicle::Phase::None)
        return; // (vehicles: the game's whole animation, arms only -- user: vehicles are exempt)
    int root = -1;
    for (int b = 0; b < n && root < 0; ++b)
        if (s.parents[b] == 0xFFFF)
            root = b;
    static unsigned long long lastMs = 0;
    const unsigned long long nowMs = GetTickCount64();
    const float dt = lastMs ? std::fmin(0.1f, (nowMs - lastMs) * 0.001f) : 0.0f;
    lastMs = nowMs;
    // SPECIAL MOVES: an action of a special class running (ACTION WATCH; the stance / root guess is gone -- 2026-12-12, user:
    // it "was capturing pretty much every idle animation")
    {
        const bool special = settings::kHbAnimBoost && vehicle::CurrentPhase() == vehicle::Phase::None && actionwatch::g_special.load(std::memory_order_relaxed);
        const float tau = std::fmax(0.01f, settings::kHbAnimBoostSeconds);
        g_hbBoost += ((special ? 1.0f : 0.0f) - g_hbBoost) * std::fmin(1.0f, dt / tau);
        static int lastSpecial = -1;
        if (static_cast<int>(special) != lastSpecial)
        {
            lastSpecial = special;
            BPVR_LOG("adjust animation: special move %s", special ? "ON: fuller" : "off");
        }
        snprintf(settings::gHbAnimNote, sizeof(settings::gHbAnimNote), "special move %.0f%%", g_hbBoost * 100.0f);
    }
    const float boost = g_hbBoost;
    bool any = false;
    for (int p = 0; p < settings::kHbAnimParts; ++p)
    {
        for (float w : settings::kHbAnim[p])
            any = any || w < 0.999f;
        any = any || settings::kHbAnimSmooth[p][0] > 0.0f || settings::kHbAnimSmooth[p][1] > 0.0f;
    }
    // SMOOTHING state, per bone (reset with the skeleton)
    static std::vector<float> sm;
    static std::vector<uint8_t> smHave;
    static uintptr_t smOwner = 0;
    if (smOwner != s.owner || static_cast<int>(smHave.size()) != n || !any)
    {
        sm.assign(static_cast<size_t>(n) * 8, 0.0f);
        smHave.assign(static_cast<size_t>(n), 0);
        smOwner = s.owner;
    }
    if (!any)
        return;
    const bool haveRef = Read(s.owner + 0x1F0, &rp) && rp && rp != pose && ReadExactPose(rp, &rh) && rh.count == n && rh.Global();
    if (haveRef)
    {
        ref.resize(raw.size());
        if (!ReadBytes(rh.bones, ref.data(), ref.size() * sizeof(float)))
            return;
    }
    for (int b = 0; b < n; ++b)
    {
        const int part = b == root ? 0 : 1 + std::clamp(static_cast<int>(s.part[b]), 0, 9);
        const float pb = boost * std::clamp(settings::kHbAnimFull[part], 0.0f, 1.0f); // (this part's share of the full animation)
        float w[6];
        bool all = true;
        for (int k = 0; k < 6; ++k)
        {
            w[k] = std::clamp(settings::kHbAnim[part][k], 0.0f, 1.0f);
            w[k] += (1.0f - w[k]) * pb;
            all = all && w[k] >= 0.999f;
        }
        const float tauR = settings::kHbAnimSmooth[part][0] * (1.0f - pb), tauP = settings::kHbAnimSmooth[part][1] * (1.0f - pb);
        const bool smooth = tauR > 0.001f || tauP > 0.001f;
        if (all && !smooth)
        {
            smHave[b] = 0;
            continue;
        }
        const float* a = &raw[8 * static_cast<size_t>(b)];
        float np[3] = {a[0], a[1], a[2]}, nq[4] = {a[4], a[5], a[6], a[7]};
        if (!all)
        {
            float rp3[3], rq[4];
            bool ok = true;
            if (b == root)
            {
                rp3[0] = rp3[1] = rp3[2] = 0.0f;
                rq[0] = rq[1] = 0.0f;
                rq[2] = std::sin(0.5f * kRootBaseFacing);
                rq[3] = std::cos(0.5f * kRootBaseFacing);
            }
            else if (haveRef)
            {
                memcpy(rp3, &ref[8 * static_cast<size_t>(b)], sizeof(rp3));
                memcpy(rq, &ref[8 * static_cast<size_t>(b) + 4], sizeof(rq));
            }
            else
                ok = false;
            if (ok)
            {
                for (int k = 0; k < 3; ++k)
                    np[k] = rp3[k] + (a[k] - rp3[k]) * w[3 + k];
                float rqi[4], d[4], v[3], e[4];
                QConj(rq, rqi);
                QuatMul(a + 4, rqi, d); // the animation's turn from the reference, in the parent's axes
                if (d[3] < 0.0f)
                    for (float& c : d)
                        c = -c;
                QLog(d, v);
                for (int k = 0; k < 3; ++k)
                    v[k] *= w[k];
                QExp(v, e);
                QuatMul(e, rq, nq);
            }
        }
        if (smooth)
        {
            float* sp = &sm[8 * static_cast<size_t>(b)];
            if (!smHave[b] || dt <= 0.0f)
            {
                memcpy(sp, np, sizeof(np));
                memcpy(sp + 4, nq, sizeof(nq));
                smHave[b] = 1;
            }
            else
            {
                const float ap = tauP > 0.001f ? 1.0f - std::exp(-dt / tauP) : 1.0f;
                const float ar = tauR > 0.001f ? 1.0f - std::exp(-dt / tauR) : 1.0f;
                for (int k = 0; k < 3; ++k)
                    sp[k] += (np[k] - sp[k]) * ap;
                float q[4];
                memcpy(q, nq, sizeof(q));
                if (q[0] * sp[4] + q[1] * sp[5] + q[2] * sp[6] + q[3] * sp[7] < 0.0f)
                    for (float& c : q)
                        c = -c;
                for (int k = 0; k < 4; ++k)
                    sp[4 + k] += (q[k] - sp[4 + k]) * ar;
                NormalizeQuat(sp + 4);
            }
            memcpy(np, sp, sizeof(np));
            memcpy(nq, sp + 4, sizeof(nq));
        }
        else
            smHave[b] = 0;
        WriteLocalPos(h.bones, raw, b, np);
        WriteLocalRot(h.bones, raw, b, nq);
    }
}


// SPLIT BODY TURN (Body faces 5 and HEAD DIRECTION): the chest turned by delta (radians, about the model's up) from where
// the legs face -- the hips take kBodySplitHips of it, the rest spread evenly up the spine to the chest; the legs under the
// hips turned back so they keep their facing. Each turn about the model's up axis: local' = conj(parent) * Rz * parent * local.
void SplitBodyTurn(IkShared& s, uintptr_t bones, std::vector<float>& raw, int count, float delta)
{
    if (!(s.hips > 0 && s.spine > 0 && s.hips < count && s.spine < count && s.parents[s.spine] == s.hips))
        return;
    static std::vector<float> split;
    WalkParents(s.parents, raw, &split);
    const float hipShare = std::fmax(0.0f, std::fmin(1.0f, settings::kBodySplitHips));
    auto turn = [&](int b, float th) {
        const int p = s.parents[b];
        if (p < 0 || p >= count)
            return;
        const float* pq = &split[8 * static_cast<size_t>(p) + 4];
        const float rz[4] = {0.0f, 0.0f, std::sin(0.5f * th), std::cos(0.5f * th)};
        float pc[4], t1[4], d[4], nl[4];
        QConj(pq, pc);
        QuatMul(rz, pq, t1);
        QuatMul(pc, t1, d);
        QuatMul(d, &raw[8 * static_cast<size_t>(b) + 4], nl);
        WriteLocalRot(bones, raw, b, nl);
    };
    turn(s.hips, hipShare * delta);
    int chain[16];
    int nChain = 0;
    for (int b = s.chest; b >= 0 && b < count && b != s.hips && nChain < 16; b = s.parents[b] == 0xFFFF ? -1 : s.parents[b])
        chain[nChain++] = b;
    if (nChain == 0 || s.parents[chain[nChain - 1]] != s.hips)
    {
        chain[0] = s.spine; // (the chest isn't above the spine: the spine alone, as before)
        nChain = 1;
    }
    for (int i = 0; i < nChain; ++i)
        turn(chain[i], (1.0f - hipShare) * delta / static_cast<float>(nChain));
    for (int c = 0; c < count; ++c)
        if (s.parents[c] == s.hips && c != s.spine)
            turn(c, -hipShare * delta); // the legs under the hips: back to their facing
}

void HeadBoneIk(IkShared& s)
{
    float delta[3], hq[4];
    bool reset = false;
    {
        std::lock_guard<std::mutex> lock(g_hbIkMutex);
        if (!g_hbIkTick || GetTickCount64() - g_hbIkTick > 250)
            return;
        memcpy(delta, g_hbIkDelta, sizeof(delta));
        memcpy(hq, g_hbIkRot, sizeof(hq));
        reset = g_hbIkReset;
    }
    const int n = static_cast<int>(s.parents.size());
    auto valid = [&](int b) { return b >= 0 && b < n; };
    if (!valid(s.head) || !valid(s.spine) || !valid(s.hips) || !valid(s.parents[s.head]))
        return;
    uintptr_t pose = 0;
    PoseHeader h;
    if (!Read(s.owner + 0x1F8, &pose) || !ReadExactPose(pose, &h) || h.count != n || !h.Global())
        return;
    static std::vector<float> raw, model;
    raw.resize(static_cast<size_t>(n) * 8);
    if (!ReadBytes(h.bones, raw.data(), raw.size() * sizeof(float)))
        return;
    // 0) HEAD DIRECTION (settings::kHbBodyFacesCamera "Body follows hands and movement", 2026-12-12; user: "how can we get
    // head based direction working? I really liked our chest following the hands system and feet always forward"; design
    // agreed: our turn W from the right stick only, the body's facing from the room, the view never from the body's yaw):
    //   chest C = toward the point between the hands (HandsCenterYaw: world, from the hips; the hands are placed from W and
    //     the headset only, so turning the body can't move them -- no loop), at most kChestTurnLimitDeg either side of the
    //     head's yaw, held while the hands are down, timed (kChestTurnSeconds);
    //   legs Lg = the way the player moves (the stick, turned to the head by MoveStick) -- past kLegsFaceLimitDeg from the
    //     head: backward; standing: held, until the chest is twisted past its limit from them, then they turn to the chest
    //     (the stand-in for the game's turn in place); timed (kBodyTurnSeconds, kBodyTurnCurve);
    //   the root turned to Lg against the capsule AND the root's own animated yaw (no double turn when the game's turn in
    //   place plays), the chest turned on by C - Lg (SplitBodyTurn: hips share, spine rest, legs back).
    // The game camera is steered to the chest's yaw (stereo.cpp CAMERA STEER, HeadBoneBodyYaw), so the capsule and the
    // shooter stance face where the hands point. Not in a vehicle (arms only there; user: vehicles are exempt).
    const bool onFoot = vehicle::CurrentPhase() == vehicle::Phase::None;
    bool decoupled = false;
    float bodyYaw = 0.0f;
    {
        int root = -1;
        for (int b = 0; b < n && root < 0; ++b)
            if (s.parents[b] == 0xFFFF)
                root = b;
        float fwd[3];
        const float y[3] = {0.0f, 1.0f, 0.0f};
        QuatRotate(s.frameRot, y, fwd);
        const float capsuleYaw = std::atan2(-fwd[0], fwd[1]);
        float animYaw = 0.0f; // the root's own animated turn about up, from its base facing
        if (root >= 0)
        {
            const float* rq = &raw[8 * static_cast<size_t>(root) + 4];
            animYaw = std::remainder(2.0f * std::atan2(rq[2], rq[3]) - kRootBaseFacing, 6.2831853f);
        }
        bodyYaw = std::remainder(capsuleYaw + animYaw, 6.2831853f);
        float head = 0.0f;
        const bool haveHead = HeadYawNow(&head);
        if (settings::kHbBodyFacesCamera && onFoot && root >= 0 && haveHead && fwd[0] * fwd[0] + fwd[1] * fwd[1] > 1e-4f)
        {
            const unsigned long long nowMs = GetTickCount64();
            const float lim = settings::kChestTurnLimitDeg * 0.0174533f;
            // the chest's target
            static float chestHeld = 0.0f, lastRel = 0.0f;
            static bool haveChest = false;
            float hands = 0.0f;
            if (HandsCenterYaw(&hands))
            {
                const float rel = std::remainder(hands - head, 6.2831853f);
                float c = std::fmax(-lim, std::fmin(lim, rel));
                if (std::fabs(rel) > lim && (c > 0.0f) != (lastRel > 0.0f) && std::fabs(lastRel) > 0.5f * lim)
                    c = lastRel > 0.0f ? lim : -lim; // past the limit it stays on the side it was on
                lastRel = c;
                chestHeld = std::remainder(head + c, 6.2831853f);
                haveChest = true;
            }
            else if (!haveChest)
            {
                chestHeld = head;
                haveChest = true;
            }
            // (2026-12-12, user: "Turning the camera via right stick no longer moves anything except movement direction")
            // The right stick turns our yaw W; the body turns with it at once -- the held chest and legs facings and their
            // timed turns all move by W's change (the hands follow W by themselves).
            static float lastW = 0.0f;
            static bool haveW = false;
            float dW = 0.0f;
            if (nowMs - g_cameraYawTick.load(std::memory_order_relaxed) < 250)
            {
                const float wNow = g_cameraYaw.load(std::memory_order_relaxed);
                if (haveW)
                    dW = std::remainder(wNow - lastW, 6.2831853f);
                lastW = wNow;
                haveW = true;
            }
            if (std::fabs(dW) > 1e-5f && std::fabs(dW) < 0.6f)
            {
                chestHeld = std::remainder(chestHeld + dW, 6.2831853f);
                ShiftTimedYaw(g_hbChestTurn, dW);
                ShiftTimedYaw(g_hbLegsTurn, dW);
                g_hbLegsHeldShift += dW;
            }
            const float C = g_hbChestTurn.Update(chestHeld, settings::kChestTurnSeconds, 6.2832f);
            // the legs' target
            static float legsHeld = 0.0f;
            static bool haveLegs = false, backward = false;
            legsHeld = std::remainder(legsHeld + g_hbLegsHeldShift, 6.2831853f); // (the right stick's turn, above)
            g_hbLegsHeldShift = 0.0f;
            const bool moving = g_haveMoveFace.load(std::memory_order_relaxed) && nowMs - g_moveFaceTick.load(std::memory_order_relaxed) < 150;
            if (moving)
            {
                float t = g_moveFaceYaw.load(std::memory_order_relaxed);
                if (settings::kLegsFaceLimitDeg < 179.0f)
                {
                    const float relDeg = std::fabs(std::remainder(t - head, 6.2831853f)) * 57.29578f;
                    if (!backward && relDeg > settings::kLegsFaceLimitDeg + 10.0f)
                        backward = true;
                    else if (backward && relDeg < settings::kLegsFaceLimitDeg - 10.0f)
                        backward = false;
                }
                else
                    backward = false;
                legsHeld = backward ? std::remainder(t + 3.14159265f, 6.2831853f) : t;
                haveLegs = true;
            }
            else if (!haveLegs || std::fabs(std::remainder(C - legsHeld, 6.2831853f)) > lim)
            {
                legsHeld = C; // standing, twisted past the chest's limit: the feet turn to the chest
                haveLegs = true;
            }
            const float Lg = g_hbLegsTurn.Update(legsHeld, settings::kBodyTurnSeconds, 3.1416f);
            const float dRoot = std::remainder(Lg - capsuleYaw - animYaw, 6.2831853f);
            const float qz[4] = {0.0f, 0.0f, std::sin(0.5f * dRoot), std::cos(0.5f * dRoot)};
            float q[4];
            QuatMul(qz, &raw[8 * static_cast<size_t>(root) + 4], q);
            WriteLocalRot(h.bones, raw, root, q);
            static float lastDelta = 0.0f;
            const float want = std::remainder(C - Lg, 6.2831853f);
            float delta = std::fmax(-lim, std::fmin(lim, want));
            if (std::fabs(want) > lim && (delta > 0.0f) != (lastDelta > 0.0f) && std::fabs(lastDelta) > 0.5f * lim)
                delta = lastDelta > 0.0f ? lim : -lim;
            lastDelta = delta;
            SplitBodyTurn(s, h.bones, raw, n, delta);
            bodyYaw = std::remainder(Lg + delta, 6.2831853f);
            decoupled = true;
            static unsigned long long nextLog = 0;
            if (nowMs >= nextLog)
            {
                nextLog = nowMs + 2000;
                BPVR_LOG("head direction: W %.0f, head %.0f, chest %.0f (target %.0f), legs %.0f (target %.0f, %s%s), capsule %.0f, root anim %+.0f deg",
                         g_cameraYaw.load(std::memory_order_relaxed) * 57.2958f,
                         head * 57.2958f, C * 57.2958f, chestHeld * 57.2958f, Lg * 57.2958f, legsHeld * 57.2958f, moving ? "moving" : "standing",
                         backward && moving ? ", backward" : "", capsuleYaw * 57.2958f, animYaw * 57.2958f);
            }
        }
    }
    WalkParents(s.parents, raw, &model);
    auto M = [&](int b) { return &model[8 * static_cast<size_t>(b)]; };
    // inputs in the model's frame
    float inv[4], d[3], hm[4];
    QConj(s.frameRot, inv);
    QuatRotate(inv, delta, d);
    QuatMul(inv, hq, hm);
    if (!onFoot)
        d[0] = d[1] = d[2] = 0.0f; // (vehicles: arms only -- no body IK in a seat)
    if (valid(s.hips))
    {
        memcpy(g_hipsModel, M(s.hips), sizeof(g_hipsModel)); // (HandsCenterYaw's origin)
        g_haveHips = true;
    }
    // the animation's own: head (place, rotation), spine pivot, feet
    float H0[3], S0[3], headRot0[4];
    memcpy(H0, M(s.head), sizeof(H0));
    memcpy(headRot0, M(s.head) + 4, sizeof(headRot0));
    {
        float aw[4];
        QuatMul(s.frameRot, headRot0, aw);
        NormalizeQuat(aw);
        std::lock_guard<std::mutex> lock(g_hbIkMutex);
        memcpy(g_hbAnimHead, aw, sizeof(aw));
        g_hbAnimBodyYaw = bodyYaw;
        g_hbDecoupled = decoupled;
        g_hbAnimTick = GetTickCount64();
    }
    memcpy(S0, M(s.spine), sizeof(S0));
    bool legsOk = true;
    float footPos[2][3] = {}, footRot[2][4] = {};
    for (int side = 0; side < 2 && legsOk; ++side)
    {
        const int up = s.upLeg[side], kn = s.leg[side], ft = s.foot[side];
        if (!valid(up) || !valid(kn) || !valid(ft) || s.parents[kn] != up || s.parents[ft] != kn || !valid(s.parents[up]))
            legsOk = false;
        else
        {
            memcpy(footPos[side], M(ft), sizeof(footPos[side]));
            memcpy(footRot[side], M(ft) + 4, sizeof(footRot[side]));
        }
    }
    const float u[3] = {H0[0] - S0[0], H0[1] - S0[1], H0[2] - S0[2]};
    const float L = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    if (L < 0.2f)
        return;
    float T[3] = {H0[0] + d[0], H0[1] + d[1], H0[2] + d[2]};
    // horizontal: the spine's lean first, then the hips
    const float hx = T[0] - S0[0], hy = T[1] - S0[1], hxy = std::sqrt(hx * hx + hy * hy);
    const float uxy = std::sqrt(u[0] * u[0] + u[1] * u[1]);
    const float leanReach = std::fmax(uxy, L * std::sin(std::clamp(settings::kHbMaxLeanDeg, 0.0f, 80.0f) * 0.0174533f));
    float shift[2] = {0.0f, 0.0f};
    if (legsOk && hxy > leanReach && hxy > 1e-5f)
    {
        const float extra = std::fmin(hxy - leanReach, std::fmax(0.0f, settings::kHbMaxHipShiftCm) * 0.01f);
        shift[0] = hx / hxy * extra;
        shift[1] = hy / hxy * extra;
    }
    const float Sx = S0[0] + shift[0], Sy = S0[1] + shift[1];
    float dx = T[0] - Sx, dy = T[1] - Sy;
    float dxy = std::sqrt(dx * dx + dy * dy);
    const float cap = std::fmax(uxy, leanReach) > 0.95f * L ? 0.95f * L : std::fmax(uxy, leanReach);
    if (dxy > cap && dxy > 1e-5f)
    {
        dx *= cap / dxy;
        dy *= cap / dxy;
        dxy = cap;
    }
    // vertical: the hips drop (never rise above the animation's)
    const float pivotZ = T[2] - std::sqrt(std::fmax(0.0f, L * L - dxy * dxy));
    const float drop = legsOk ? std::clamp(S0[2] - pivotZ, 0.0f, std::fmax(0.0f, settings::kHbMaxCrouchCm) * 0.01f) : 0.0f;
    const float v[3] = {dx, dy, T[2] - (S0[2] - drop)};
    // the lean: two tilts from straight up (no twist about the vertical: the shoulders stay square)
    float leanQ[4];
    {
        const float zUp[3] = {0.0f, 0.0f, 1.0f};
        float qu[4], qv[4], qui[4];
        HbFromTo(zUp, u, qu);
        HbFromTo(zUp, v, qv);
        QConj(qu, qui);
        QuatMul(qv, qui, leanQ);
        NormalizeQuat(leanQ);
    }
    // 1) the hips
    if (shift[0] != 0.0f || shift[1] != 0.0f || drop > 0.0f)
    {
        const float mv[3] = {shift[0], shift[1], -drop};
        float l[3] = {mv[0], mv[1], mv[2]};
        const uint16_t p = s.parents[s.hips];
        if (p != 0xFFFF && p < n)
        {
            float pi[4];
            QConj(M(p) + 4, pi);
            QuatRotate(pi, mv, l);
        }
        const float* base = &raw[8 * static_cast<size_t>(s.hips)];
        const float np[3] = {base[0] + l[0], base[1] + l[1], base[2] + l[2]};
        WriteLocalPos(h.bones, raw, s.hips, np);
        WalkParents(s.parents, raw, &model);
    }
    // 2) the spine's lean, in the model frame at its own pivot
    {
        const int sp = s.parents[s.spine];
        if (valid(sp))
        {
            float pi[4], a[4], b[4];
            QConj(M(sp) + 4, pi);
            QuatMul(leanQ, M(s.spine) + 4, a); // the spine's new model rotation
            QuatMul(pi, a, b);
            WriteLocalRot(h.bones, raw, s.spine, b);
            WalkParents(s.parents, raw, &model);
        }
    }
    // 3) the legs: each foot back where the animation had it
    if (legsOk && (drop > 0.0005f || shift[0] != 0.0f || shift[1] != 0.0f))
    {
        for (int side = 0; side < 2; ++side)
        {
            const int up = s.upLeg[side], kn = s.leg[side], ft = s.foot[side];
            const float* A = M(up);
            const float* B = M(kn);
            const float* C = M(ft);
            const float* F = footPos[side];
            const float AB[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]}, BC[3] = {C[0] - B[0], C[1] - B[1], C[2] - B[2]};
            const float a = std::sqrt(AB[0] * AB[0] + AB[1] * AB[1] + AB[2] * AB[2]), b = std::sqrt(BC[0] * BC[0] + BC[1] * BC[1] + BC[2] * BC[2]);
            const float AF[3] = {F[0] - A[0], F[1] - A[1], F[2] - A[2]};
            float dd = std::sqrt(AF[0] * AF[0] + AF[1] * AF[1] + AF[2] * AF[2]);
            if (a < 0.05f || b < 0.05f || dd < 1e-4f)
                continue;
            const float dir[3] = {AF[0] / dd, AF[1] / dd, AF[2] / dd};
            dd = std::fmax(std::fabs(a - b) + 0.001f, std::fmin(a + b - 0.001f, dd));
            const float cosA = std::fmax(-1.0f, std::fmin(1.0f, (a * a + dd * dd - b * b) / (2.0f * a * dd)));
            const float sinA = std::sqrt(std::fmax(0.0f, 1.0f - cosA * cosA));
            const float along = AB[0] * dir[0] + AB[1] * dir[1] + AB[2] * dir[2];
            float pole[3] = {AB[0] - dir[0] * along, AB[1] - dir[1] * along, AB[2] - dir[2] * along};
            float pl = std::sqrt(pole[0] * pole[0] + pole[1] * pole[1] + pole[2] * pole[2]);
            if (pl < 1e-4f)
            {
                // a straight leg: the knee goes the model's forward (+Y)
                const float al = dir[1];
                pole[0] = -dir[0] * al;
                pole[1] = 1.0f - dir[1] * al;
                pole[2] = -dir[2] * al;
                pl = std::sqrt(pole[0] * pole[0] + pole[1] * pole[1] + pole[2] * pole[2]);
                if (pl < 1e-4f)
                    continue;
            }
            float knee[3], kneeRel[3];
            for (int k = 0; k < 3; ++k)
            {
                knee[k] = A[k] + dir[k] * a * cosA + pole[k] / pl * a * sinA;
                kneeRel[k] = knee[k] - A[k];
            }
            float q1[4], thighRot[4], parentInv[4], local[4];
            HbFromTo(AB, kneeRel, q1);
            QuatMul(q1, M(up) + 4, thighRot);
            QConj(M(s.parents[up]) + 4, parentInv);
            QuatMul(parentInv, thighRot, local);
            WriteLocalRot(h.bones, raw, up, local);
            float calfRot1[4], cRel[3], kf[3], q2[4], calfRot2[4], thighInv[4];
            QuatMul(q1, M(kn) + 4, calfRot1);
            QuatRotate(q1, BC, cRel);
            for (int k = 0; k < 3; ++k)
                kf[k] = F[k] - knee[k];
            HbFromTo(cRel, kf, q2);
            QuatMul(q2, calfRot1, calfRot2);
            QConj(thighRot, thighInv);
            QuatMul(thighInv, calfRot2, local);
            WriteLocalRot(h.bones, raw, kn, local);
            float calfInv[4];
            QConj(calfRot2, calfInv);
            QuatMul(calfInv, footRot[side], local);
            WriteLocalRot(h.bones, raw, ft, local);
        }
        WalkParents(s.parents, raw, &model);
    }
    // 4) the head (2026-12-12, user: "accept all head bone motion, including rotation, and just layer our rotation on
    // top" -- the old neutral-matched head sat ~30 deg right of the view and didn't roll): the animation's own head
    // rotation (before our lean), with the headset's turn layered on top in the head's own frame (below).
    if (reset)
    {
        std::lock_guard<std::mutex> lock(g_hbIkMutex);
        g_hbIkReset = false;
    }
    if (settings::kHbHeadTurns)
    {
        // (2026-12-12, user: with the camera turned behind the body the head's rotation went inverse -- the turn was in the
        // game camera's frame) The headset's turn arrives in the head bone's own axes (stereo.cpp: K * R * conj(K)): the
        // animated head's model rotation * it, so it always turns about the head's own axes.
        float want[4], pi[4], local[4];
        // (HEAD DIRECTION) the head counter-twists on the neck by W - the chest's yaw, so the body turning under it never turns
        // the head (or the view): model up = world up.
        float yawOff = 0.0f;
        if (decoupled && GetTickCount64() - g_cameraYawTick.load(std::memory_order_relaxed) < 250)
            yawOff = std::remainder(g_cameraYaw.load(std::memory_order_relaxed) - bodyYaw, 6.2831853f);
        const float qo[4] = {0.0f, 0.0f, std::sin(0.5f * yawOff), std::cos(0.5f * yawOff)};
        float hr[4];
        QuatMul(qo, headRot0, hr);
        QuatMul(hr, hq, want);
        QConj(M(s.parents[s.head]) + 4, pi);
        QuatMul(pi, want, local);
        WriteLocalRot(h.bones, raw, s.head, local);
        WalkParents(s.parents, raw, &model);
    }
    // 5) the whole pose into the model-space pose
    {
        uintptr_t mp = 0;
        PoseHeader mh;
        if (Read(s.owner + 0x200, &mp) && mp && mp != pose && ReadExactPose(mp, &mh) && mh.count == n && !mh.Global())
            for (int b = 0; b < n; ++b)
            {
                const float* m = M(b);
                WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(b), m, 3 * sizeof(float));
                WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(b) + 0x10, m + 4, 4 * sizeof(float));
            }
    }
    static unsigned long long nextLog = 0;
    if (GetTickCount64() >= nextLog)
    {
        nextLog = GetTickCount64() + 2000;
        const float* Hn = M(s.head);
        const float miss = std::sqrt((Hn[0] - T[0]) * (Hn[0] - T[0]) + (Hn[1] - T[1]) * (Hn[1] - T[1]) + (Hn[2] - T[2]) * (Hn[2] - T[2]));
        BPVR_LOG("head bone ik: headset pivot %+.0f %+.0f %+.0f cm (model x / y / z) -> hips %+.0f %+.0f cm, down %.0f cm, lean %.0f deg; head %.1f cm "
                 "from its target (legs %s)",
                 d[0] * 100.0f, d[1] * 100.0f, d[2] * 100.0f, shift[0] * 100.0f, shift[1] * 100.0f, drop * 100.0f,
                 2.0f * std::acos(std::fmin(1.0f, std::fabs(leanQ[3]))) * 57.2958f, miss * 100.0f, legsOk ? "bent" : "NOT FOUND");
    }
}
} // namespace

void ApplyPoseEdits(int point)
{
    std::lock_guard<std::mutex> lock(g_ikMutex);
    IkShared& s = g_ik;
    ++g_pointCalls[point];
    const bool capture = point == 0;
    if (capture)
        ++s.calls;
    if (!s.owner || s.parents.empty())
        return;
    if (capture || point == kLastEditPoint)
        AdsBoneTrace(s, capture ? 0 : 1); // ADS BONE TRACE: the game's own pose at this stage, before our edits
    // EDIT AT THE LAST STAGE ONLY (2026-12-03, permanent; user: "limit our bone adjustments to the
    // bare minimum and all done at the same time"). Every edit is solved and written once per frame, at the last stage
    // (component +0x168: the frame's order is 1 2 | 0 3 | 4 5 6, live 22:31). The capture stage (graph +0x58) still
    // runs the steps before the capture DRY -- into a scratch copy, nothing written to the game -- so the clean head /
    // hands / root it keeps are what they were (with Animation off: the reference head). Other stages: nothing.
    const bool dry = point != kLastEditPoint;
    // FIRST PERSON HEAD BONE (view profile 3, 2026-12-11): the head bone body IK at the last stage, then (2026-12-12, user: "add
    // arm IK") only the arms and the gun below -- run with the hand-off at least at level 1, which keeps every body edit off
    // (facing, lean, crouch, body offset, torso turn, Animation off); nothing at the other stages.
    if (settings::kHeadBoneView)
    {
        if (dry)
            return;
        HbAdjustAnimation(s); // (ADJUST ANIMATION FOR: first, so the IK works on what is left)
        if (settings::kHeadBoneIk)
            HeadBoneIk(s);
        if (!s.armsOn && !s.weaponOn)
            return;
    }
    if (dry && !capture)
        return;
    const int handoff = settings::kHeadBoneView ? std::max(BodyHandoffLevel(), 1) : BodyHandoffLevel(); // HAND-OFF: 1 below the shoulders, 2 everything
                                                                                                    // back to the game (head bone mode: at least 1)
    const bool animOff = settings::kAnimationOff && handoff == 0;
    // ROOT FACES THE CAMERA (settings::kRootFacesCamera, test, 2026-12-03): the root's rotation = the base facing turned
    // by the camera's yaw in the character's frame (1 the game camera, 2 the headset); its position is left alone.
    float faceQ[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float faceYaw = 0.0f;
    const bool faceCam = handoff == 0 && RootFaceYaw(s.frameRot, &faceYaw);
    if (faceCam)
    {
        const float a = faceYaw + kRootBaseFacing;
        faceQ[2] = std::sin(0.5f * a);
        faceQ[3] = std::cos(0.5f * a);
        // (2026-12-10, user: "a hard stutter when turning and moving at times, kind of like how the root anim used to flash
        // when it passed 180 degrees") The angle wraps at +-180 deg from the capsule (walking backward with Body faces 3 / 5),
        // which flips the quaternion's sign: the same rotation, but blended against last frame's it passes through nothing.
        // Kept on the same side as the last one written.
        static float lastFaceQ[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        if (faceQ[2] * lastFaceQ[2] + faceQ[3] * lastFaceQ[3] < 0.0f)
        {
            faceQ[2] = -faceQ[2];
            faceQ[3] = -faceQ[3];
        }
        if (!dry)
            memcpy(lastFaceQ, faceQ, sizeof(lastFaceQ));
    }
    const bool bodyEdits = BodyEditsOn() || s.relRoot.have || s.relSpine.have || s.relShoulder[0].have || s.relShoulder[1].have || s.relHead.have ||
                           s.relHips.have || settings::kCrouchIk;
    if (!capture && !(s.headOn || s.armsOn || s.weaponOn || animOff || bodyEdits || faceCam))
        return;
    uintptr_t pose = 0;
    PoseHeader h;
    if (!Read(s.owner + 0x1F8, &pose) || !ReadExactPose(pose, &h) || h.count != static_cast<int>(s.parents.size()) || !h.Global())
        return;
    static std::vector<float> raw, model, scratch;
    raw.resize(static_cast<size_t>(h.count) * 8);
    if (!ReadBytes(h.bones, raw.data(), raw.size() * sizeof(float)))
        return;
    // HANDS ON THE GUN: at the LAST stage before any edit -- the game's own final pose, its hand IK onto the gun included
    // (2026-12-10, user: the off hand "doesn't seem to be the exact grip the game has": the capture stage was before that
    // IK) -- each hand in the gun's
    // frame (the gun = its drive bone's place), low-passed over ~0.15 s so the walk's sway doesn't shake the grip.
    if (!dry && point == kLastEditPoint && !settings::kHeadBoneView && settings::kHandsOnGun && s.gunGripValid && s.gunDriveBone >= 0 && s.gunDriveBone < h.count)
        LearnAnimHands(s, raw, h.count);
    if (capture && settings::kBoneMotionLog)
        BoneMotionCapture(s, raw, h.count); // BONE MOTION LOG (test): the animation's own pose, before our edits
    if (dry)
    {
        // The dry run's writes land in a scratch copy of the bones (same layout, 0x20 per bone), never the game's.
        scratch.assign(raw.begin(), raw.end());
        h.bones = reinterpret_cast<uintptr_t>(scratch.data());
    }
    // ANIMATION OFF (settings::kAnimationOff): every bone but the root (its local carries the model's 90 degree facing,
    // the reference's is identity) gets the static reference pose [owner+0x1F0] (same layout; live 16:43 build:
    // identical every sample), at every edit point, so only our edits move the body. Same count and parent-relative,
    // else not applied (logged).
    if (animOff)
    {
        uintptr_t rp = 0;
        PoseHeader rh;
        static std::vector<float> ref;
        bool ok = Read(s.owner + 0x1F0, &rp) && rp && rp != pose && ReadExactPose(rp, &rh) && rh.count == h.count && rh.Global();
        if (ok)
        {
            ref.resize(raw.size());
            ok = ReadBytes(rh.bones, ref.data(), ref.size() * sizeof(float));
        }
        // REFERENCE WATCH (test, 2026-12-05): camera vs chest locals showed Spine1 / Spine2's own rotation latching after
        // each move with every part off, where both come from this "static" reference pose. Is it static? Each bone of
        // the chest chain against the first copy seen (deg / cm), per 2 s.
        if (ok && capture)
        {
            static std::vector<float> first;
            static uintptr_t firstOwner = 0;
            static float maxDeg[6] = {}, maxCm[6] = {};
            static unsigned long long nextLog = 0;
            static int logs = 0;
            if (firstOwner != s.owner || first.size() != ref.size())
            {
                first = ref;
                firstOwner = s.owner;
            }
            const int bs[6] = {0, s.hips, s.spine, s.chest, s.neck, s.head};
            for (int i = 0; i < 6; ++i)
            {
                const int b = bs[i];
                if (b < 0 || b >= h.count)
                    continue;
                const float* a = &first[8 * static_cast<size_t>(b)];
                const float* c = &ref[8 * static_cast<size_t>(b)];
                const float dot = std::fabs(a[4] * c[4] + a[5] * c[5] + a[6] * c[6] + a[7] * c[7]);
                maxDeg[i] = std::fmax(maxDeg[i], 2.0f * std::acos(std::fmin(1.0f, dot)) * 57.29578f);
                maxCm[i] = std::fmax(maxCm[i], std::sqrt((a[0] - c[0]) * (a[0] - c[0]) + (a[1] - c[1]) * (a[1] - c[1]) + (a[2] - c[2]) * (a[2] - c[2])) * 100.0f);
            }
            const unsigned long long now = GetTickCount64();
            if (now >= nextLog && logs < 90)
            {
                nextLog = now + 2000;
                ++logs;
                BPVR_LOG("reference watch (2 s): the reference pose [owner+0x1F0] against its first copy: root %.1f deg %.1f cm | %d %.1f deg %.1f cm | "
                         "%d %.1f deg %.1f cm | %d %.1f deg %.1f cm | neck %d %.1f deg %.1f cm | head %d %.1f deg %.1f cm; our spine lean / turn edit on: %d",
                         maxDeg[0], maxCm[0], bs[1], maxDeg[1], maxCm[1], bs[2], maxDeg[2], maxCm[2], bs[3], maxDeg[3], maxCm[3], bs[4], maxDeg[4], maxCm[4],
                         bs[5], maxDeg[5], maxCm[5], s.relSpine.have ? 1 : 0);
                for (int i = 0; i < 6; ++i)
                    maxDeg[i] = maxCm[i] = 0.0f;
            }
        }
        if (ok)
        {
            // BODY PARTS: the parts ticked under "Animation off: keep" keep the animation's values.
            const bool parts = static_cast<int>(s.part.size()) == h.count;
            for (int b = 1; b < h.count; ++b)
                if (!parts || !settings::kAnimKeep[s.part[b]])
                    memcpy(&raw[8 * static_cast<size_t>(b)], &ref[8 * static_cast<size_t>(b)], 8 * sizeof(float));
            ok = WriteBytes(h.bones + 0x20, raw.data() + 8, (raw.size() - 8) * sizeof(float));
            // THE ROOT (2026-12-06 settings refactor: root mode, root height smoothing, root off and hold root in shooter
            // stance removed -- the root stays animated, only its rotation turned to the camera with ROOT FACES THE CAMERA).
            {
                float* rq = raw.data();
                // The animation's root: at the capture point (the frame's first edit point) as the graph left it; where it
                // still holds our own last root write (held, held while firing, body offsets), the capture's (live
                // 21:26-21:29: the smoothed height read 96 cm, above the animation's 94 cm max -- our write read back).
                if (s.haveAnimRoot && s.haveRootLastOut && memcmp(rq, s.rootLastOut, sizeof(s.rootLastOut)) == 0)
                    memcpy(rq, s.animRoot, sizeof(s.animRoot));
                else if (capture)
                {
                    memcpy(s.animRoot, rq, sizeof(s.animRoot));
                    s.haveAnimRoot = true;
                }
                const float x = rq[4], y = rq[5], z = rq[6], w = rq[7];
                // The facing: the model's base facing, a constant (2026-12-03; it was the nearest quarter turn of the
                // live root, switched once within 20 deg of a new one -- a one-frame 90 deg snap after a long enough
                // turn; the base has been 90 deg in every log). ROOT FACES THE CAMERA replaces it with the camera's.
                s.rootFacing = kRootBaseFacing;
                s.haveRootFacing = true;
                const float bq[4] = {0.0f, 0.0f, std::sin(0.5f * kRootBaseFacing), std::cos(0.5f * kRootBaseFacing)};
                if (capture)
                {
                    for (int k = 0; k < 3; ++k)
                    {
                        s.rootMin[k] = std::fmin(s.rootMin[k], rq[k]);
                        s.rootMax[k] = std::fmax(s.rootMax[k], rq[k]);
                    }
                    const float d = std::fabs(x * bq[0] + y * bq[1] + z * bq[2] + w * bq[3]);
                    s.rootTurnMax = std::fmax(s.rootTurnMax, 2.0f * std::acos(std::fmin(1.0f, d)) * 57.29578f);
                }
                // ROOT FACES THE CAMERA: the root's rotation now, so a held hold / mode 3 start from it (mode 3's D then
                // has no turn, only the position).
                if (faceCam)
                {
                    float animQ[4];
                    memcpy(animQ, rq + 4, sizeof(animQ));
                    memcpy(rq + 4, faceQ, sizeof(faceQ));
                    WriteBytes(h.bones + 0x10, faceQ, sizeof(faceQ));
                    ++g_rootFaced;
                    ShooterLegsCounter(s, h.bones, raw, animQ, faceQ, h.count); // SHOOTER STANCE LEGS
                }
            }
        }
        if (ok)
            ++s.animOffApplied;
        else
            ++s.animOffFailed;
    }
    // ROOT FACES THE CAMERA without Animation off (with it, the root block above writes it).
    if (faceCam && !animOff)
    {
        float animQ[4];
        memcpy(animQ, &raw[4], sizeof(animQ));
        WriteLocalRot(h.bones, raw, 0, faceQ);
        ++g_rootFaced;
        ShooterLegsCounter(s, h.bones, raw, animQ, faceQ, h.count); // SHOOTER STANCE LEGS
    }
    // SPLIT BODY FACING (Body faces 5, 2026-12-10, user: "legs follow movement direction, chest follows hands, and hips
    // blend between the two"): the root faces the way the player moves (as mode 3, timed); the chest is turned on to the
    // hands' facing (mode 4's, held while the hands are down; timed: kChestTurnSeconds on the same curve, at most 90 deg):
    // the hips take kBodySplitHips of that turn (their legs turned back, so the legs keep the movement facing), the rest is
    // spread evenly up the spine to the chest (user: "the stomach shows blending back to the hips").
    // Each turn is about the model's up axis: local' = conj(parent) * Rz * parent * local.
    if (faceCam && settings::kRootFacesCamera == 5 && s.hips > 0 && s.spine > 0 && s.parents[s.spine] == s.hips)
    {
        static float held = 0.0f;
        static bool haveHeld = false;
        float handsWorld = 0.0f;
        if (HandsCenterYaw(&handsWorld))
        {
            held = handsWorld;
            haveHeld = true;
        }
        if (haveHeld)
        {
            float f[3];
            const float fwd[3] = {0.0f, 1.0f, 0.0f};
            QuatRotate(s.frameRot, fwd, f);
            const float capsuleYaw = std::atan2(-f[0], f[1]);
            const float chestWorld = g_chestTurn.Update(held, settings::kChestTurnSeconds, 6.2832f);
            float want = std::remainder(chestWorld - capsuleYaw - faceYaw, 6.2831853f);
            // Past 90 deg either way it stays on the side it was on (at +-180 the sign would flip from one frame to the next).
            static float lastDelta = 0.0f;
            const float lim = settings::kChestTurnLimitDeg * 0.0174533f;
            float delta = std::fmax(-lim, std::fmin(lim, want));
            if (std::fabs(want) > lim && (delta > 0.0f) != (lastDelta > 0.0f) && std::fabs(lastDelta) > 0.5f * lim)
                delta = lastDelta > 0.0f ? lim : -lim;
            lastDelta = delta;
            SplitBodyTurn(s, h.bones, raw, h.count, delta);
        }
    }
    WalkParents(s.parents, raw, &model);
    if (s.hips >= 0 && s.hips < h.count)
    {
        memcpy(g_hipsModel, &model[8 * static_cast<size_t>(s.hips)], sizeof(g_hipsModel)); // (BODY FACES THE HANDS: the origin)
        g_haveHips = true;
    }
    if (capture)
    {
        if (s.head >= 0)
        {
            memcpy(s.cleanHead, &model[8 * static_cast<size_t>(s.head) + 4], sizeof(s.cleanHead));
            s.cleanHeadZ = model[8 * static_cast<size_t>(s.head) + 2];
        }
        for (int side = 0; side < 2; ++side)
            if (s.hand[side] >= 0)
            {
                memcpy(s.cleanHandPos[side], &model[8 * static_cast<size_t>(s.hand[side])], sizeof(s.cleanHandPos[side]));
                memcpy(s.cleanHandRot[side], &model[8 * static_cast<size_t>(s.hand[side]) + 4], sizeof(s.cleanHandRot[side]));
            }
        if (s.prop >= 0)
        {
            memcpy(s.cleanPropPos, &model[8 * static_cast<size_t>(s.prop)], sizeof(s.cleanPropPos));
            memcpy(s.cleanPropRot, &model[8 * static_cast<size_t>(s.prop) + 4], sizeof(s.cleanPropRot));
        }
        s.cleanTick = GetTickCount64();
    }
    if (dry)
        return; // EDIT AT THE LAST STAGE ONLY: the capture is all the capture stage does
    bool edited = false;
    // BODY OFFSETS (settings: Body right / up / forward, Torso turn, shoulders, Neck pitch / yaw / roll). Character
    // frame: +X right, +Y forward, +Z up (the model's; live 16:43: model forward = +Y). Relative edits, so each one
    // starts from the bone's local before ours (IkShared::RelEdit); switched off, the bone gets that local back.
    {
        auto get7 = [&](int b, float o[7]) {
            memcpy(o, &raw[8 * static_cast<size_t>(b)], 3 * sizeof(float));
            memcpy(o + 3, &raw[8 * static_cast<size_t>(b) + 4], 4 * sizeof(float));
        };
        auto applyRel = [&](IkShared::RelEdit& r, int b, bool active, auto&& make) {
            if (b < 0 || b >= h.count || (!active && !r.have))
                return false;
            float cur[7], base[7];
            get7(b, cur);
            float d = 0.0f;
            for (int k = 0; k < 7; ++k)
                d += std::fabs(cur[k] - r.written[k]);
            if (r.have && d < 1e-5f)
                memcpy(base, r.base, sizeof(base)); // still our write: start from the remembered local
            else
                memcpy(base, cur, sizeof(base));
            memcpy(r.base, base, sizeof(base));
            float out[7];
            memcpy(out, base, sizeof(out));
            if (active)
                make(base, out);
            WriteLocalPos(h.bones, raw, b, out);
            WriteLocalRot(h.bones, raw, b, out + 3);
            get7(b, r.written);
            r.have = active;
            return true;
        };
        // THE BODY'S FRAME (2026-12-06, chest leak watch, user: with the root locked to the headset and weapons stowed,
        // "that deforming chest bone pushing the shoulders in the direction of the game's forward movement direction").
        // These offsets were in the CAPSULE's frame, which turns to the movement (and holds after a stop); with the root
        // turned to the camera, the shoulders' 9 cm "forward" pushed them toward the movement (live 10:40-10:43: the
        // shoulders' midpoint ~10 cm off, on a circle following the capsule's angle, every chest rotation unchanged).
        // Now they are turned by the root's yaw off its base facing: forward = the way the body faces.
        float bodyQ[4], bodyQi[4];
        {
            const float* rr = &raw[4];
            const float rootYaw = std::atan2(2.0f * (rr[3] * rr[2] + rr[0] * rr[1]), 1.0f - 2.0f * (rr[1] * rr[1] + rr[2] * rr[2]));
            const float fy = std::remainder(rootYaw - kRootBaseFacing, 6.2831853f);
            bodyQ[0] = bodyQ[1] = 0.0f;
            bodyQ[2] = std::sin(0.5f * fy);
            bodyQ[3] = std::cos(0.5f * fy);
            QConj(bodyQ, bodyQi);
        }
        const float bodyIn[3] = {settings::kBodyRight, settings::kBodyForward, settings::kBodyUp};
        float body[3];
        QuatRotate(bodyQ, bodyIn, body);
        // (The ADS head hold's body shift was added here until 2026-12-03: removed, ADS is to be stopped at the game's
        // own ADS functions instead.)
        const bool bodyOn = handoff == 0 && (body[0] != 0.0f || body[1] != 0.0f || body[2] != 0.0f);
        // Root (no parent: its local is in the character's frame). The head point gets it taken off (ExactHeadPoint),
        // so the view stays and the body moves under it (MOHW).
        bool moved = applyRel(s.relRoot, 0, bodyOn, [&](const float* base, float* out) {
            for (int k = 0; k < 3; ++k)
                out[k] = base[k] + body[k];
        });
        memcpy(s.rootLastOut, raw.data(), sizeof(s.rootLastOut)); // ROOT MODE: the root as our edits leave it
        s.haveRootLastOut = true;
        for (int k = 0; k < 3; ++k)
            s.bodyOffApplied[k] = bodyOn ? body[k] : 0.0f;
        s.bodyOffTick = GetTickCount64();
        // Torso turn: the spine (the hips' child toward the chest) about the character's up, at its own pivot.
        const float turn = handoff ? 0.0f : settings::kTorsoTurnDeg * 0.0174533f;
        // UPPER BODY LEAN (2026-12-02; stereo.cpp LEAN): the spine also tips toward the player's head offset (world, from
        // the headset, clamped to the camera radius) by the angle that moves the head that far: asin(offset / the
        // spine-to-head distance), about the axis up x lean direction. The camera rides the head bone, so it follows.
        float leanQ[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        bool leaning = false;
        {
            std::lock_guard<std::mutex> lock(g_leanMutex);
            if (handoff == 0 && g_leanTick && GetTickCount64() - g_leanTick < 250 && s.spine >= 0 && s.head >= 0)
            {
                float inv[4], m[3];
                QConj(s.frameRot, inv);
                QuatRotate(inv, g_leanWorld, m);
                m[2] = 0.0f;
                const float len = std::sqrt(m[0] * m[0] + m[1] * m[1]);
                const float* sp = &model[8 * static_cast<size_t>(s.spine)];
                const float* hp = &model[8 * static_cast<size_t>(s.head)];
                const float L = std::sqrt((hp[0] - sp[0]) * (hp[0] - sp[0]) + (hp[1] - sp[1]) * (hp[1] - sp[1]) + (hp[2] - sp[2]) * (hp[2] - sp[2]));
                if (len > 0.005f && L > 0.2f)
                {
                    const float ang = std::asin(std::fmin(0.9f, len / L));
                    const float axis[3] = {-m[1] / len, m[0] / len, 0.0f}; // up x direction
                    const float sh = std::sin(0.5f * ang);
                    leanQ[0] = axis[0] * sh;
                    leanQ[1] = axis[1] * sh;
                    leanQ[2] = 0.0f;
                    leanQ[3] = std::cos(0.5f * ang);
                    leaning = true;
                }
            }
        }
        // CROUCH IK (settings.h). The head's target = its place now + the lean's horizontal offset + the headset's height
        // change (character frame). The spine pivot keeps its distance L to the head: it drops (never rises; at most
        // kCrouchMaxCm, and only with the legs found) to T.z - sqrt(L^2 - horizontal^2), and the torso is turned rigidly at
        // it toward T (this replaces the lean's tip). The feet's places are kept for the legs, below.
        auto fromTo = [](const float* u, const float* v, float* q) {
            const float lu = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]), lv = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            q[0] = q[1] = q[2] = 0.0f;
            q[3] = 1.0f;
            if (lu < 1e-6f || lv < 1e-6f)
                return;
            q[0] = u[1] * v[2] - u[2] * v[1];
            q[1] = u[2] * v[0] - u[0] * v[2];
            q[2] = u[0] * v[1] - u[1] * v[0];
            q[3] = lu * lv + (u[0] * v[0] + u[1] * v[1] + u[2] * v[2]);
            if (q[3] < 1e-6f * lu * lv)
                q[0] = q[1] = q[2] = 0.0f, q[3] = 1.0f; // (opposite: not reached here)
            NormalizeQuat(q);
        };
        // (LEAN + CROUCH SHIFT, for the view anchor: the head before the lean / crouch edits.)
        WalkParents(s.parents, raw, &model);
        float headBefore[3] = {};
        if (s.head >= 0)
            memcpy(headBefore, &model[8 * static_cast<size_t>(s.head)], sizeof(headBefore));
        bool crouchOn = false, legsOk = false;
        float crouchDrop = 0.0f, crouchHeadZ = 0.0f;
        float footPos[2][3] = {}, footRot[2][4] = {};
        if (handoff == 0 && settings::kCrouchIk && settings::kFirstPerson && settings::PositionalHeadOn() && s.spine >= 0 && s.hips >= 0 && s.head >= 0 &&
            GetTickCount64() - g_crouchTick.load(std::memory_order_relaxed) < 250)
        {
            WalkParents(s.parents, raw, &model);
            legsOk = true;
            for (int side = 0; side < 2 && legsOk; ++side)
            {
                const int up = s.upLeg[side], kn = s.leg[side], ft = s.foot[side];
                if (up < 0 || kn < 0 || ft < 0 || up >= h.count || kn >= h.count || ft >= h.count || s.parents[kn] != up || s.parents[ft] != kn)
                    legsOk = false;
                else
                {
                    memcpy(footPos[side], &model[8 * static_cast<size_t>(ft)], sizeof(footPos[side]));
                    memcpy(footRot[side], &model[8 * static_cast<size_t>(ft) + 4], sizeof(footRot[side]));
                }
            }
            float lw[3] = {0.0f, 0.0f, g_crouchDz.load(std::memory_order_relaxed)};
            {
                std::lock_guard<std::mutex> lock(g_leanMutex);
                if (g_leanTick && GetTickCount64() - g_leanTick < 250)
                {
                    lw[0] = g_leanWorld[0];
                    lw[1] = g_leanWorld[1];
                }
            }
            float inv[4], off[3];
            QConj(s.frameRot, inv);
            QuatRotate(inv, lw, off);
            const float* S = &model[8 * static_cast<size_t>(s.spine)];
            const float* H = &model[8 * static_cast<size_t>(s.head)];
            float T[3] = {H[0] + off[0], H[1] + off[1], H[2] + off[2]};
            const float u[3] = {H[0] - S[0], H[1] - S[1], H[2] - S[2]};
            const float L = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
            crouchHeadZ = H[2];
            if (L > 0.2f)
            {
                float dx = T[0] - S[0], dy = T[1] - S[1];
                float dxy = std::sqrt(dx * dx + dy * dy);
                const float maxXY = 0.9f * L;
                if (dxy > maxXY)
                {
                    T[0] = S[0] + dx * maxXY / dxy;
                    T[1] = S[1] + dy * maxXY / dxy;
                    dxy = maxXY;
                }
                const float pivotZ = T[2] - std::sqrt(L * L - dxy * dxy);
                crouchDrop = legsOk ? std::fmax(0.0f, std::fmin(settings::kCrouchMaxCm * 0.01f, S[2] - pivotZ)) : 0.0f;
                const float v[3] = {T[0] - S[0], T[1] - S[1], T[2] - (S[2] - crouchDrop)};
                // (2026-12-10, user: looking down and left, "the left shoulder comes forward and right shoulder goes backward")
                // The shortest turn from u to v twists about the vertical when u leans (u x v has an up part): built instead
                // as two tilts from straight up -- up -> v after the inverse of up -> u -- which never turns the shoulders.
                {
                    const float zUp[3] = {0.0f, 0.0f, 1.0f};
                    float qu[4], qv[4], qui[4];
                    fromTo(zUp, u, qu);
                    fromTo(zUp, v, qv);
                    QConj(qu, qui);
                    QuatMul(qv, qui, leanQ);
                    NormalizeQuat(leanQ);
                }
                leaning = true;
                crouchOn = true;
            }
        }
        // The hips' drop: down the model's up axis, in the hips' parent's frame.
        moved |= applyRel(s.relHips, s.hips, crouchOn && crouchDrop > 0.0005f, [&](const float* base, float* out) {
            const uint16_t p = s.parents[s.hips];
            const float d[3] = {0.0f, 0.0f, -crouchDrop};
            float l[3] = {d[0], d[1], d[2]};
            if (p != 0xFFFF && p < h.count)
            {
                float pi[4];
                QConj(&model[8 * static_cast<size_t>(p) + 4], pi);
                QuatRotate(pi, d, l);
            }
            for (int k = 0; k < 3; ++k)
                out[k] = base[k] + l[k];
            memcpy(out + 3, base + 3, 4 * sizeof(float));
        });
        if (s.spine >= 0 && s.hips >= 0)
            moved |= applyRel(s.relSpine, s.spine, turn != 0.0f || leaning, [&](const float* base, float* out) {
                const float qt[4] = {0.0f, 0.0f, std::sin(0.5f * turn), std::cos(0.5f * turn)};
                float q[4];
                QuatMul(leanQ, qt, q);
                const float* pm = &model[8 * static_cast<size_t>(s.hips) + 4];
                float pi[4], a[4], b[4], c[4];
                QConj(pm, pi);
                QuatMul(q, pm, a);
                QuatMul(a, base + 3, b);
                QuatMul(pi, b, c);
                memcpy(out + 3, c, sizeof(c));
            });
        if (moved)
            WalkParents(s.parents, raw, &model);
        // CROUCH IK, the legs: each thigh / calf turned (two-bone IK, the knee bending the way it bent) so the foot is back
        // where it was before the hips dropped, with its rotation kept.
        if (crouchOn && legsOk && crouchDrop > 0.0005f)
        {
            for (int side = 0; side < 2; ++side)
            {
                const int up = s.upLeg[side], kn = s.leg[side], ft = s.foot[side];
                const float* A = &model[8 * static_cast<size_t>(up)];
                const float* B = &model[8 * static_cast<size_t>(kn)];
                const float* C = &model[8 * static_cast<size_t>(ft)];
                const float* F = footPos[side];
                const float AB[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]}, BC[3] = {C[0] - B[0], C[1] - B[1], C[2] - B[2]};
                const float a = std::sqrt(AB[0] * AB[0] + AB[1] * AB[1] + AB[2] * AB[2]), b = std::sqrt(BC[0] * BC[0] + BC[1] * BC[1] + BC[2] * BC[2]);
                float AF[3] = {F[0] - A[0], F[1] - A[1], F[2] - A[2]};
                float d = std::sqrt(AF[0] * AF[0] + AF[1] * AF[1] + AF[2] * AF[2]);
                if (a < 0.05f || b < 0.05f || d < 1e-4f)
                    continue;
                const float dir[3] = {AF[0] / d, AF[1] / d, AF[2] / d};
                d = std::fmax(std::fabs(a - b) + 0.001f, std::fmin(a + b - 0.001f, d));
                const float cosA = std::fmax(-1.0f, std::fmin(1.0f, (a * a + d * d - b * b) / (2.0f * a * d)));
                const float sinA = std::sqrt(std::fmax(0.0f, 1.0f - cosA * cosA));
                const float along = AB[0] * dir[0] + AB[1] * dir[1] + AB[2] * dir[2];
                float pole[3] = {AB[0] - dir[0] * along, AB[1] - dir[1] * along, AB[2] - dir[2] * along};
                float pl = std::sqrt(pole[0] * pole[0] + pole[1] * pole[1] + pole[2] * pole[2]);
                if (pl < 1e-4f)
                {
                    // A straight leg: the knee goes the body's forward.
                    const float fw[3] = {0.0f, 1.0f, 0.0f};
                    QuatRotate(bodyQ, fw, pole);
                    const float al = pole[0] * dir[0] + pole[1] * dir[1] + pole[2] * dir[2];
                    for (int k = 0; k < 3; ++k)
                        pole[k] -= dir[k] * al;
                    pl = std::sqrt(pole[0] * pole[0] + pole[1] * pole[1] + pole[2] * pole[2]);
                    if (pl < 1e-4f)
                        continue;
                }
                float knee[3], kneeRel[3];
                for (int k = 0; k < 3; ++k)
                {
                    knee[k] = A[k] + dir[k] * a * cosA + pole[k] / pl * a * sinA;
                    kneeRel[k] = knee[k] - A[k];
                }
                float q1[4], thighRot[4], parentInv[4], local[4];
                fromTo(AB, kneeRel, q1);
                QuatMul(q1, &model[8 * static_cast<size_t>(up) + 4], thighRot);
                QConj(&model[8 * static_cast<size_t>(s.parents[up]) + 4], parentInv);
                QuatMul(parentInv, thighRot, local);
                WriteLocalRot(h.bones, raw, up, local);
                float calfRot1[4], cRel[3], kf[3], q2[4], calfRot2[4], thighInv[4];
                QuatMul(q1, &model[8 * static_cast<size_t>(kn) + 4], calfRot1);
                QuatRotate(q1, BC, cRel);
                for (int k = 0; k < 3; ++k)
                    kf[k] = F[k] - knee[k];
                fromTo(cRel, kf, q2);
                QuatMul(q2, calfRot1, calfRot2);
                QConj(thighRot, thighInv);
                QuatMul(thighInv, calfRot2, local);
                WriteLocalRot(h.bones, raw, kn, local);
                float calfInv[4];
                QConj(calfRot2, calfInv);
                QuatMul(calfInv, footRot[side], local);
                WriteLocalRot(h.bones, raw, ft, local);
            }
            WalkParents(s.parents, raw, &model);
        }
        // The camera's share (stereo.cpp): how far the body has lowered the head.
        {
            const float drop = crouchOn && s.head >= 0 ? std::fmax(0.0f, crouchHeadZ - model[8 * static_cast<size_t>(s.head) + 2]) : 0.0f;
            s.crouchDrop = drop;
            g_crouchDropOut.store(drop, std::memory_order_relaxed);
            for (int k = 0; k < 3; ++k)
                s.leanShift[k] = s.head >= 0 ? model[8 * static_cast<size_t>(s.head) + k] - headBefore[k] : 0.0f;
            static unsigned long long nextLog = 0;
            if (crouchOn && crouchDrop > 0.02f && GetTickCount64() >= nextLog)
            {
                nextLog = GetTickCount64() + 2000;
                BPVR_LOG("crouch ik: headset %+.0f cm -> hips down %.0f cm, head down %.0f cm (legs %s)", g_crouchDz.load() * 100.0f, crouchDrop * 100.0f,
                         drop * 100.0f, legsOk ? "bent" : "NOT FOUND");
            }
        }
        // Shoulders: outward (away from the body), up, forward in the body's frame (above).
        bool shouldersMoved = false;
        for (int side = 0; side < 2 && handoff < 2; ++side)
        {
            const int b = s.shoulder[side];
            const float offIn[3] = {(side ? 1.0f : -1.0f) * settings::kShoulderOutCm[side] * 0.01f, settings::kShoulderForwardCm[side] * 0.01f,
                                    settings::kShoulderUpCm[side] * 0.01f};
            float off[3];
            QuatRotate(bodyQ, offIn, off);
            if (b >= 0 && s.parents[b] != 0xFFFF)
                shouldersMoved |= applyRel(s.relShoulder[side], b, off[0] != 0.0f || off[1] != 0.0f || off[2] != 0.0f,
                                           [&](const float* base, float* out) {
                                               float pi[4], l[3];
                                               QConj(&model[8 * static_cast<size_t>(s.parents[b]) + 4], pi);
                                               QuatRotate(pi, off, l);
                                               for (int k = 0; k < 3; ++k)
                                                   out[k] = base[k] + l[k];
                                           });
        }
        // Neck turn without the head lock (with it, it goes into the lock's target below): the head about the
        // character's axes at its pivot.
        if (s.head >= 0 && s.neck >= 0)
        {
            float e[4], et[4];
            NeckOffset(et);
            {
                float t[4];
                QuatMul(bodyQ, et, t);
                QuatMul(t, bodyQi, e); // (in the body's frame, above)
            }
            const bool neckOn = handoff < 2 && !s.headOn && (settings::kNeckPitchDeg != 0.0f || settings::kNeckYawDeg != 0.0f || settings::kNeckRollDeg != 0.0f);
            shouldersMoved |= applyRel(s.relHead, s.head, neckOn, [&](const float* base, float* out) {
                const float* nm = &model[8 * static_cast<size_t>(s.neck) + 4];
                float ni[4], a[4], b[4], c[4];
                QConj(nm, ni);
                QuatMul(e, nm, a);
                QuatMul(a, base + 3, b);
                QuatMul(ni, b, c);
                memcpy(out + 3, c, sizeof(c));
            });
            if (s.headOn)
                s.relHead.have = false; // the lock writes the head absolutely
        }
        if (shouldersMoved)
            WalkParents(s.parents, raw, &model);
        edited |= moved || shouldersMoved;
    }
    if (handoff < 2 && s.headOn && s.haveNeutral && s.head >= 0 && s.neck >= 0)
    {
        // Rotation: rel * neck offset * D^s * neutral (D = the animation's own turn, from point 0).
        float inv[4], d[4], ds[4], tmp[4], tmp2[4], target[4], neckInv[4], local[4], e[4];
        NeckOffset(e);
        QConj(s.neutral, inv);
        QuatMul(s.cleanHead, inv, d);
        QScale(d, s.animShare, ds);
        QuatMul(s.headRel, e, tmp2);
        QuatMul(tmp2, ds, tmp);
        QuatMul(tmp, s.neutral, target);
        QConj(&model[8 * static_cast<size_t>(s.neck) + 4], neckInv);
        QuatMul(neckInv, target, local);
        edited |= WriteLocalRot(h.bones, raw, s.head, local);
    }
    // HEAD STICKS TO THE VIEW (settings::kHeadSticks, 2026-12-02, user: "I could see the mesh moving around my own head,
    // we may need to allow separation of our attach bone from the rest"). The camera rides the head point read from an
    // earlier pose than the one drawn, so body motion showed as the head drifting around the view. At the last stage the
    // head is put exactly at this frame's camera pivot (stereo.cpp SetHeadPivot); the camera reads the head's rest place
    // from the bones below the one we move (ExactHeadPoint), not this. Only with Animation off and the head part not kept.
    //  1: the HEAD bone moves (separating from the neck). Live 18:09 (user): the helmet then showed the animation
    //     while moving and settling after a stop -- the neck stays animated under the pinned head, and what the
    //     helmet is weighted to / hangs from moved with it (the neck's attachment bones 366-373 riding the head
    //     changed nothing).
    //  2: the NECK moves (its local position under its parent), the head keeping its own place under it: the head and
    //     everything on the neck move as one, separating at the neck's base instead.
    // Live 19:5x (user): mode 2 = mode 1, Root, hips off changed nothing, and the helmet has always turned with the head:
    // the head look rotation is written at EVERY edit point, this was only at the last (point 6), so whatever places
    // the helmet from an earlier stage got our rotation but the head's position before this. Now at every edit point too.
    // (VIEW ANCHOR: also with the head part kept -- its rotation is the headset's anyway, its place is pinned.)
    if (settings::HeadSticksMode() > 0 && settings::FirstPersonFeatures() && !settings::kHeadBoneView && animOff && s.head > 0 && s.neck > 0 && s.haveRefHeadLocal &&
        static_cast<int>(s.part.size()) == h.count && (settings::ViewAnchorOn() || !settings::kAnimKeep[s.part[s.head]]))
    {
        double pivot[3];
        unsigned long long tick = 0;
        {
            std::lock_guard<std::mutex> lock(g_headPivotMutex);
            memcpy(pivot, g_headPivot, sizeof(pivot));
            tick = g_headPivotTick;
        }
        const bool neckMode = settings::HeadSticksMode() == 2 && s.parents[s.neck] != 0xFFFF && s.parents[s.neck] < h.count;
        if (tick && GetTickCount64() - tick < 100)
        {
            WalkParents(s.parents, raw, &model);
            float inv[4], wrel[3], target[3], d[3], lpos[3];
            for (int k = 0; k < 3; ++k)
                wrel[k] = static_cast<float>(pivot[k]); // relative to the player's position already (stereo.cpp)
            QConj(s.frameRot, inv);
            QuatRotate(inv, wrel, target);
            const float* nm = &model[8 * static_cast<size_t>(s.neck)];
            const int moved = neckMode ? s.neck : s.head;
            const float* rest = neckMode ? s.refNeckLocal : s.refHeadLocal;
            const float* pm = neckMode ? &model[8 * static_cast<size_t>(s.parents[s.neck])] : nm; // the moved bone's parent
            if (neckMode)
            {
                // The neck where the head (at its own local under the neck) lands on the target.
                float hoff[3];
                QuatRotate(nm + 4, &raw[8 * static_cast<size_t>(s.head)], hoff);
                for (int k = 0; k < 3; ++k)
                    target[k] -= hoff[k];
            }
            float pInv[4];
            for (int k = 0; k < 3; ++k)
                d[k] = target[k] - pm[k];
            QConj(pm + 4, pInv);
            QuatRotate(pInv, d, lpos);
            // A bound: no more than 40 cm from its rest place (the real crouch / stand-up goes this far).
            float dl[3] = {lpos[0] - rest[0], lpos[1] - rest[1], lpos[2] - rest[2]};
            const float len = std::sqrt(dl[0] * dl[0] + dl[1] * dl[1] + dl[2] * dl[2]);
            if (len > 0.40f)
                for (int k = 0; k < 3; ++k)
                    lpos[k] = rest[k] + dl[k] * (0.40f / len);
            edited |= WriteLocalPos(h.bones, raw, moved, lpos);
            ++s.headStuck;
            s.headOffMax = std::max(s.headOffMax, std::min(len, 0.40f));
        }
    }
    bool armsEdited = false;
    if (s.armsOn && handoff < 2) // (HAND-OFF everything: the game's arms)
        for (int side = 0; side < 2; ++side)
            if (s.target[side].valid && !vehicle::HandOnControls(side)) // (VEHICLES: a hand on the controls is the game's)
                armsEdited |= ArmIk(s, side, model, raw, h.bones);
    edited |= armsEdited;
    // (2026-12-03, user: removed) The WEAPON SOCKET -- Prop_RightHand put at the controller when Arm IK was off -- is
    // gone: the gun doesn't hang from that bone (live 2026-11-28 17:35); the GUN DRIVE below moves the gun.
    // GUN DRIVE (IkFrame): only after the last stage, so the game's graph and IK never see it; the game's own local is
    // kept (the first write since the last put-back) for the frame callback to restore.
    bool gunDriven = false;
    const int gb = s.gunDriveBone;
    if (point == 6 && handoff < 2 && s.weaponOn && gb >= 0 && gb < h.count && s.gunAttach >= 0 && s.gunAttach < h.count && s.parents[gb] != 0xFFFF)
    {
        if (s.gunSavedBone != gb)
        {
            memcpy(s.gunSaved, &raw[8 * static_cast<size_t>(gb)], sizeof(s.gunSaved));
            s.gunSavedBone = gb;
        }
        WalkParents(s.parents, raw, &model);
        const Xf A = XfOf(&model[8 * static_cast<size_t>(s.gunAttach)], &model[8 * static_cast<size_t>(s.gunAttach) + 4]);
        const Xf parent = XfOf(&model[8 * static_cast<size_t>(s.parents[gb])], &model[8 * static_cast<size_t>(s.parents[gb]) + 4]);
        Xf root;
        if (s.gunGripValid)
        {
            // GUN GRIP: root = hand * inv(grip) * the offset in the gun's own axes, turning about the grip:
            // {o + g - R g, R} (move by o, turn by R about the grip point g).
            const Xf G = XfOf(s.gunGrip, s.gunGrip + 3);
            Xf adj;
            memcpy(adj.q, s.gunOffRot, sizeof(adj.q));
            float rg[3];
            QuatRotate(adj.q, G.p, rg);
            for (int k = 0; k < 3; ++k)
                adj.p[k] = s.gunOffPos[k] + G.p[k] - rg[k];
            root = XfMul(XfMul(A, XfInv(G)), adj);
        }
        else
            root = XfMul(A, XfOf(s.gunOffPos, s.gunOffRot)); // the root on the bone, the offset in the bone's axes
        // TWO-HANDED GRIP (frame function): the gun turned about its grip point so its wb-HandLeft points at the off
        // hand's target (the shortest turn, so the weapon hand's roll stays); a pistol isn't turned.
        const int off = 1 - s.weaponSide;
        const bool twoHand = s.twoHanded && s.gunGripValid && s.gunHandLeftValid && s.target[off].valid;
        if (twoHand)
        {
            float gp[3], hlNow[3];
            QuatRotate(root.q, s.gunGrip, gp);
            QuatRotate(root.q, s.gunHandLeft, hlNow);
            float span[3], want[3];
            for (int k = 0; k < 3; ++k)
            {
                gp[k] += root.p[k];
                span[k] = hlNow[k] + root.p[k] - gp[k];
                want[k] = s.target[off].pos[k] - gp[k];
            }
            const float spanLen = std::sqrt(span[0] * span[0] + span[1] * span[1] + span[2] * span[2]);
            const float wantLen = std::sqrt(want[0] * want[0] + want[1] * want[1] + want[2] * want[2]);
            if (spanLen >= 0.12f && wantLen >= 0.08f) // not a pistol, hands apart
            {
                float q[4], nq[4], rel[3], rr[3];
                QFromTo(span, want, q);
                QuatMul(q, root.q, nq);
                NormalizeQuat(nq);
                for (int k = 0; k < 3; ++k)
                    rel[k] = root.p[k] - gp[k];
                QuatRotate(q, rel, rr);
                for (int k = 0; k < 3; ++k)
                    root.p[k] = gp[k] + rr[k];
                memcpy(root.q, nq, sizeof(nq));
            }
        }
        memcpy(s.gunRoot, root.p, sizeof(root.p));
        memcpy(s.gunRoot + 3, root.q, sizeof(root.q));
        s.gunRootValid = true;
        const Xf local = XfMul(XfInv(parent), root);
        WriteLocalPos(h.bones, raw, gb, local.p);
        gunDriven = WriteLocalRot(h.bones, raw, gb, local.q);
        memcpy(s.gunWritten, &raw[8 * static_cast<size_t>(gb)], sizeof(s.gunWritten));
        ++s.gunDrives;
        edited |= gunDriven;
        // HANDS ON THE GUN (settings::kHandsOnGun): the weapon hand -- and the off hand while it holds the gun -- go where
        // the game's animation holds the gun (learnt at the capture stage), rotation too; the gun stays where the
        // controller put it (re-written under its possibly moved parent).
        const bool socketHands = settings::kHandsOnGun && s.armsOn;
        if (socketHands)
        {
            bool handMoved = false;
            for (int side = 0; side < 2; ++side)
            {
                if (!s.animHandRelValid[side] || !s.target[side].valid || (side != s.weaponSide && !twoHand))
                    continue;
                Xf hand = XfMul(root, XfOf(s.animHandRel[side], s.animHandRel[side] + 3));
                // (2026-12-10, user: "the left places the hand on the weapon at the wrist") The off hand: the animation's
                // rotation, but placed so its PALM (Prop_LeftHand / Prop_RightHand) sits on the gun's wb-HandLeft, not its
                // wrist bone.
                const int palm = side ? s.prop : s.propLeft;
                if (side != s.weaponSide && s.gunHandLeftValid && palm >= 0 && palm < h.count && s.parents[palm] == s.hand[side])
                {
                    float sock[3], palmOff[3];
                    QuatRotate(root.q, s.gunHandLeft, sock);
                    QuatRotate(hand.q, &raw[8 * static_cast<size_t>(palm)], palmOff);
                    for (int k = 0; k < 3; ++k)
                        hand.p[k] = root.p[k] + sock[k] - palmOff[k];
                }
                const IkHand saved = s.target[side];
                memcpy(s.target[side].pos, hand.p, sizeof(hand.p));
                memcpy(s.target[side].rot, hand.q, sizeof(hand.q));
                s.target[side].rotValid = true;
                WalkParents(s.parents, raw, &model);
                handMoved |= ArmIk(s, side, model, raw, h.bones);
                s.target[side] = saved;
            }
            if (handMoved)
            {
                WalkParents(s.parents, raw, &model);
                const Xf parent2 = XfOf(&model[8 * static_cast<size_t>(s.parents[gb])], &model[8 * static_cast<size_t>(s.parents[gb]) + 4]);
                const Xf local2 = XfMul(XfInv(parent2), root);
                WriteLocalPos(h.bones, raw, gb, local2.p);
                WriteLocalRot(h.bones, raw, gb, local2.q);
                memcpy(s.gunWritten, &raw[8 * static_cast<size_t>(gb)], sizeof(s.gunWritten));
                edited = true;
            }
        }
        // The off hand onto the gun's wb-HandLeft: its arm IK solved again with that target (the hand keeps the
        // controller's rotation), then the real target back for the next frame's grab test.
        if (twoHand && s.armsOn && !(socketHands && s.animHandRelValid[off]))
        {
            const IkHand saved = s.target[off];
            float hp[3];
            QuatRotate(root.q, s.gunHandLeft, hp);
            for (int k = 0; k < 3; ++k)
                s.target[off].pos[k] = root.p[k] + hp[k];
            WalkParents(s.parents, raw, &model);
            edited |= ArmIk(s, off, model, raw, h.bones);
            s.target[off] = saved;
        }
    }
    // MANUAL RELOAD: the chest and the body's axes in the character's frame, as this frame's pose leaves them.
    if (point == 6 && settings::kManualReload && s.spine2 >= 0 && s.spine2 < h.count && s.hips >= 0 && s.hips < h.count && s.neck >= 0 &&
        s.neck < h.count)
    {
        WalkParents(s.parents, raw, &model);
        auto at = [&](int b) { return &model[8 * static_cast<size_t>(b)]; };
        float up[3], fwd[3] = {}, len = 0.0f;
        for (int k = 0; k < 3; ++k)
            up[k] = at(s.neck)[k] - at(s.hips)[k];
        len = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        if (len > 0.1f)
        {
            for (int k = 0; k < 3; ++k)
                up[k] /= len;
            for (int side = 0; side < 2; ++side)
                if (s.foot[side] >= 0 && s.toe[side] >= 0 && s.foot[side] < h.count && s.toe[side] < h.count)
                    for (int k = 0; k < 3; ++k)
                        fwd[k] += at(s.toe[side])[k] - at(s.foot[side])[k];
            const float dot = fwd[0] * up[0] + fwd[1] * up[1] + fwd[2] * up[2];
            for (int k = 0; k < 3; ++k)
                fwd[k] -= dot * up[k];
            const float fl = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
            if (fl > 0.01f)
            {
                for (int k = 0; k < 3; ++k)
                {
                    s.bodyFwd[k] = fwd[k] / fl;
                    s.bodyUp[k] = up[k];
                    s.chestPos[k] = at(s.spine2)[k];
                    if (s.holsterChest >= 0 && s.holsterChest < h.count)
                        s.holsterChestPos[k] = at(s.holsterChest)[k];
                }
                s.chestValid = true;
            }
        }
    }
    // BODY SLOTS (settings.h): each slot box's centre in the character's frame, as this frame's pose leaves its bone,
    // and the boxes' rotation = the body's facing (the root's yaw off its base facing, as the body offsets use).
    if (point == 6 && static_cast<int>(s.parents.size()) == h.count)
    {
        WalkParents(s.parents, raw, &model);
        const float* rr = &raw[4];
        const float rootYaw = std::atan2(2.0f * (rr[3] * rr[2] + rr[0] * rr[1]), 1.0f - 2.0f * (rr[1] * rr[1] + rr[2] * rr[2]));
        const float fy = std::remainder(rootYaw - kRootBaseFacing, 6.2831853f);
        const float q[4] = {0.0f, 0.0f, std::sin(0.5f * fy), std::cos(0.5f * fy)};
        // (2026-12-10, user: "Grip slots for the body need to follow the chest exactly") The upper body's slots (spine,
        // chest, shoulders) turn with the CHEST: its frame from the shoulders (right) and the spine to the neck (up), so
        // they follow its turn and lean; the hip slots with the hips (right from thigh to thigh, up = the model's).
        float chestQ[4], hipsQ[4];
        memcpy(chestQ, q, sizeof(chestQ));
        memcpy(hipsQ, q, sizeof(hipsQ));
        auto basis = [&](const float* rightIn, const float* upIn, float* out) {
            float rt[3] = {rightIn[0], rightIn[1], rightIn[2]}, up[3] = {upIn[0], upIn[1], upIn[2]};
            auto norm = [](float* v) {
                const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                if (l < 1e-5f)
                    return false;
                for (int k = 0; k < 3; ++k)
                    v[k] /= l;
                return true;
            };
            if (!norm(rt) || !norm(up))
                return false;
            float fw[3] = {up[1] * rt[2] - up[2] * rt[1], up[2] * rt[0] - up[0] * rt[2], up[0] * rt[1] - up[1] * rt[0]}; // up x right
            if (!norm(fw))
                return false;
            const float rt2[3] = {fw[1] * up[2] - fw[2] * up[1], fw[2] * up[0] - fw[0] * up[2], fw[0] * up[1] - fw[1] * up[0]}; // fwd x up
            const float ey[3] = {0.0f, 1.0f, 0.0f}, ex[3] = {1.0f, 0.0f, 0.0f};
            float q1[4], x1[3], q2[4];
            QFromTo(ey, fw, q1);
            QuatRotate(q1, ex, x1);
            QFromTo(x1, rt2, q2);
            QuatMul(q2, q1, out);
            NormalizeQuat(out);
            return true;
        };
        auto at = [&](int b) { return &model[8 * static_cast<size_t>(b)]; };
        if (s.shoulder[0] > 0 && s.shoulder[1] > 0 && s.neck > 0 && s.spine > 0 && s.shoulder[0] < h.count && s.shoulder[1] < h.count &&
            s.neck < h.count && s.spine < h.count)
        {
            float rt[3], up[3];
            for (int k = 0; k < 3; ++k)
            {
                rt[k] = at(s.shoulder[1])[k] - at(s.shoulder[0])[k];
                up[k] = at(s.neck)[k] - at(s.spine)[k];
            }
            if (!basis(rt, up, chestQ))
                memcpy(chestQ, q, sizeof(chestQ));
        }
        if (s.upLeg[0] > 0 && s.upLeg[1] > 0 && s.upLeg[0] < h.count && s.upLeg[1] < h.count)
        {
            float rt[3];
            const float up[3] = {0.0f, 0.0f, 1.0f};
            for (int k = 0; k < 3; ++k)
                rt[k] = at(s.upLeg[1])[k] - at(s.upLeg[0])[k];
            if (!basis(rt, up, hipsQ))
                memcpy(hipsQ, q, sizeof(hipsQ));
        }
        const int hipBone = s.legs > 0 ? s.legs : s.hips;
        const int anchor[settings::kSlotCount] = {s.spine, s.spine, s.chest, s.chest, hipBone, hipBone, s.shoulder[0], s.shoulder[1], s.chest};
        bool ok = true;
        for (int i = 0; i < settings::kSlotCount && ok; ++i)
        {
            const int b = anchor[i];
            if (b <= 0 || b >= h.count)
            {
                ok = false;
                break;
            }
            float off[3], r[3];
            for (int k = 0; k < 3; ++k)
                off[k] = settings::kSlotOffCm[i][k] * 0.01f;
            const float* sq = (i == 4 || i == 5) ? hipsQ : chestQ;
            QuatRotate(sq, off, r);
            memcpy(s.slotQ[i], sq, sizeof(s.slotQ[i]));
            for (int k = 0; k < 3; ++k)
                s.slotCenter[i][k] = model[8 * static_cast<size_t>(b) + k] + r[k];
        }
        s.slotValid = ok;
    }
    if ((edited || (animOff && settings::kModelPoseWhole)) && kPointMirrorsModel[point])
    {
        // Mirror the edited subtrees (head, arms, the gun's socket) into the model-space pose [owner+0x200].
        uintptr_t mp = 0;
        PoseHeader mh;
        if (Read(s.owner + 0x200, &mp) && mp && ReadExactPose(mp, &mh))
        {
            s.modelCount = mh.count;
            s.modelFlags = mh.flags;
            if (mh.count == h.count && !mh.Global() && static_cast<int>(s.desc.size()) == h.count)
            {
                WalkParents(s.parents, raw, &model);
                auto mirror = [&](int root) {
                    if (root < 0 || root >= h.count)
                        return;
                    const int last = std::min(h.count - 1, root + static_cast<int>(s.desc[root]));
                    for (int b = root; b <= last; ++b)
                    {
                        const float* m = &model[8 * static_cast<size_t>(b)];
                        WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(b), m, 3 * sizeof(float));
                        WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(b) + 0x10, m + 4, 4 * sizeof(float));
                    }
                };
                // WHOLE BODY (settings::kModelPoseWhole, 2026-11-29). Live 18:34 (AFTER US): [owner+0x200] was off our
                // locals in ~45 bones at rest but 278 during each raise / ADS transition (54 once ADS was on) -- the
                // transition is blended in this model-space pose, which only got our head / arm / gun subtrees, so it
                // showed (user: "the hands get pulled in and the torso rotates"). Our whole pose goes in: the game's
                // aim state is untouched (other players still see it), only its local blend is overwritten.
                if (settings::kModelPoseWhole && (animOff || s.headOn || armsEdited))
                    for (int b = 0; b < h.count; ++b)
                    {
                        const float* m = &model[8 * static_cast<size_t>(b)];
                        WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(b), m, 3 * sizeof(float));
                        WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(b) + 0x10, m + 4, 4 * sizeof(float));
                    }
                else
                {
                    if (s.headOn)
                        mirror(s.head);
                    if (armsEdited)
                        for (int side = 0; side < 2; ++side)
                            mirror(s.arm[side]);
                    if (gunDriven)
                        mirror(gb);
                }
                ++s.mirrored;
            }
        }
    }
    if (edited && point == kLastEditPoint)
        ++s.edits;
    if (point == kLastEditPoint)
    {
        ChestWatch(s, h.count, raw, 0); // CHEST WATCH (test, 2026-12-04)
        s.haveEditPlayer = s.entity && ReadBytes(s.entity + 0x20, s.editPlayer, sizeof(s.editPlayer)); // BODY VS CAMERA TIMING
    }
    // AFTER US (frame callback): the local pose as this point left it.
    s.lastRaw = raw;
    s.lastRawPoint = point;
    s.lastRawTick = GetTickCount64();
}

// BODY VS CAMERA TIMING (test, 2026-12-04 22:40, user: whatever moves the chest "pulls our hand back, it has to be
// skeletal"). The chest watch found the drawn pose = our locals (0.0 cm) and the gun check the drawn transform = ours
// at the callback, so the remaining suspect is time: the body is posed (and its hand targets turned into the model) at
// our last pose edit, the eyes and the hand targets are built from the head-point read. If the player's position
// moves in between, the body trails (or leads) the camera by that much along the movement -- chest and hands together.
// Per 5 s: frames moving (over 0.5 cm a frame) and standing, the average speed, and the position change between the
// last edit and this read, along / across the movement (cm; + = the read is ahead of the edit).
void BodyCameraTiming(IkShared& s, const double player[3])
{
    static unsigned long long nextLog = 0;
    static int logs = 0;
    if (s.haveCbPrev)
    {
        const double v[2] = {player[0] - s.cbPrevPlayer[0], player[1] - s.cbPrevPlayer[1]};
        const double sp = std::sqrt(v[0] * v[0] + v[1] * v[1]);
        if (s.haveEditPlayer)
        {
            const double g[2] = {player[0] - s.editPlayer[0], player[1] - s.editPlayer[1]};
            if (sp > 0.005)
            {
                const double along = (g[0] * v[0] + g[1] * v[1]) / sp, across = (g[1] * v[0] - g[0] * v[1]) / sp;
                ++s.timingMoving;
                s.timingSpeed += sp;
                s.timingAlong += along;
                s.timingAcross += std::fabs(across);
                s.timingAlongMax = std::fmax(s.timingAlongMax, std::fabs(along));
            }
            else
            {
                ++s.timingStill;
                s.timingStillGap += std::sqrt(g[0] * g[0] + g[1] * g[1]);
            }
        }
    }
    memcpy(s.cbPrevPlayer, player, sizeof(s.cbPrevPlayer));
    s.haveCbPrev = true;
    s.haveEditPlayer = false;
    const unsigned long long now = GetTickCount64();
    if (now < nextLog)
        return;
    nextLog = now + 5000;
    if (s.timingMoving + s.timingStill > 0 && logs < 60)
    {
        ++logs;
        const double m = s.timingMoving ? static_cast<double>(s.timingMoving) : 1.0;
        BPVR_LOG("body vs camera timing (5 s): %lld frames moving (avg %.1f cm a frame), %lld standing; the player's position "
                 "between our last pose edit and the head-point read: moving avg %+.1f cm along the movement (largest %.1f), %.1f "
                 "across; standing avg %.2f cm",
                 s.timingMoving, s.timingSpeed / m * 100.0, s.timingStill, s.timingAlong / m * 100.0, s.timingAlongMax * 100.0,
                 s.timingAcross / m * 100.0, s.timingStill ? s.timingStillGap / s.timingStill * 100.0 : 0.0);
    }
    s.timingMoving = s.timingStill = 0;
    s.timingSpeed = s.timingAlong = s.timingAcross = s.timingAlongMax = s.timingStillGap = 0.0;
}

// CHEST WATCH (2026-12-04 21:50, user: with every part's animation off and the root's x / y on the legs, "the upper
// portion moves around to the direction of the original forward direction ... somehow the chest still leaks through").
// Our locals can't carry it (every chest-chain local is the reference pose's), so the question is whether the game's
// MODEL-space pose [owner+0x200] -- what the body is drawn from -- holds the chest where our locals put it. Per bone:
// the model pose's position minus our locals walked (cm), in the capsule's frame (x right, y forward, z up; the capsule
// faces the movement), and the chest's rotation difference. Taken right after our last write (point 6) and at the frame
// callback (end of the frame's stages). Once a second each, while Animation off is on; 150 lines at most each.
void ChestWatch(const IkShared& s, int n, const std::vector<float>& locals, int where)
{
    if (!settings::kAnimationOff || where < 0 || where > 1)
        return;
    static unsigned long long next[2] = {};
    static int logs[2] = {};
    const unsigned long long now = GetTickCount64();
    if (now < next[where] || logs[where] >= 150 || static_cast<int>(locals.size()) != n * 8 || static_cast<int>(s.parents.size()) != n)
        return;
    uintptr_t mp = 0;
    PoseHeader mh;
    if (!Read(s.owner + 0x200, &mp) || !mp || !ReadExactPose(mp, &mh) || mh.count != n || mh.Global())
        return;
    next[where] = now + 1000;
    ++logs[where];
    std::vector<float> mine, theirs(static_cast<size_t>(n) * 8);
    WalkParents(s.parents, locals, &mine);
    if (!ReadBytes(mh.bones, theirs.data(), theirs.size() * sizeof(float)))
        return;
    const int bones[] = {0, s.hips, s.spine, s.chest, s.shoulder[0], s.shoulder[1], s.neck, s.head, s.hand[0], s.hand[1]};
    char line[1400];
    size_t u = 0;
    line[0] = 0;
    for (int b : bones)
    {
        if (b < 0 || b >= n || u + 90 > sizeof(line))
            continue;
        const float* x = &theirs[8 * static_cast<size_t>(b)];
        const float* y = &mine[8 * static_cast<size_t>(b)];
        const float dot = std::fabs(x[4] * y[4] + x[5] * y[5] + x[6] * y[6] + x[7] * y[7]);
        u += snprintf(line + u, sizeof(line) - u, " | %d %s %+.1f %+.1f %+.1f cm, %.1f deg", b, BoneName(b), (x[0] - y[0]) * 100.0f, (x[1] - y[1]) * 100.0f,
                      (x[2] - y[2]) * 100.0f, 2.0f * std::acos(std::fmin(1.0f, dot)) * 57.29578f);
    }
    BPVR_LOG("chest watch (%s): capsule %s%.0f deg from the camera; model pose [owner+0x200] minus our locals walked (x right / y fwd / z up "
             "in the capsule's frame):%s",
             where == 0 ? "after our last write" : "frame callback", s.capsuleYawRelValid ? "" : "(no camera) ", s.capsuleYawRel, line);
}

// CHEST LEAK WATCH (test, 2026-12-06, user: in Erewhon -- weapons stowed, no shooter stance, the root facing the
// headset -- "there is that deforming chest bone pushing the shoulders in the direction of the game's forward movement
// direction. So we still need to find how that bone is slipping through our locks"). With the shooter stance the root
// is held and the ADS pose keeps the torso forward; without it the hip locomotion's torso animation plays under a root
// turned off the capsule. At the frame callback, per chest-chain bone: its rotation against the root, minus the same in
// the reference pose [owner+0x1F0] (locals, walked), split into the twist about up (+ left) and the tilt (deg; the
// rotation vector's x / y parts in the root's frame), min..max a second; the shoulders' midpoint against Spine's in the
// root's frame (cm, minus the reference's); and the drawn pose [owner+0x200] against ours (max deg / cm). Only while the
// root faces the camera and the shooter stance isn't forced, moving or within 3 s of it; 300 lines.
void ChestLeakWatch(const IkShared& s, int n, const std::vector<float>& locals)
{
    struct Track
    {
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        void add(int k, float v) { lo[k] = std::fmin(lo[k], v), hi[k] = std::fmax(hi[k], v); }
    };
    constexpr int kBones = 6;
    static Track tr[kBones], mid, capsule;
    static float drawnDeg = 0.0f, drawnCm = 0.0f;
    static int frames = 0, logs = 0, moving = 0;
    static unsigned long long nextLog = 0, movedAt = 0;
    const unsigned long long now = GetTickCount64();
    if (logs >= 300 || settings::kRootFacesCamera == 0 || !settings::FirstPersonFeatures() || g_ghForced[0].load(std::memory_order_relaxed))
        return;
    if (s.moveSpeed > 0.5f)
        movedAt = now;
    if (now - movedAt > 3000 || static_cast<int>(locals.size()) != n * 8 || static_cast<int>(s.parents.size()) != n)
        return;
    uintptr_t rp = 0, mp = 0;
    PoseHeader rh, mh;
    if (!Read(s.owner + 0x1F0, &rp) || !rp || !ReadExactPose(rp, &rh) || rh.count != n)
        return;
    static std::vector<float> refLocal, ref, mine, drawn;
    refLocal.resize(static_cast<size_t>(n) * 8);
    if (!ReadBytes(rh.bones, refLocal.data(), refLocal.size() * sizeof(float)))
        return;
    WalkParents(s.parents, refLocal, &ref);
    WalkParents(s.parents, locals, &mine);
    if (static_cast<int>(ref.size()) != n * 8 || static_cast<int>(mine.size()) != n * 8)
        return;
    const int bones[kBones] = {s.hips, s.spine, s.chest, s.shoulder[0], s.shoulder[1], s.neck};
    float rootInv[4], refRootInv[4];
    QConj(&mine[4], rootInv);
    QConj(&ref[4], refRootInv);
    for (int i = 0; i < kBones; ++i)
    {
        const int b = bones[i];
        if (b <= 0 || b >= n)
            continue;
        float rel[4], relRef[4], relRefInv[4], d[4];
        QuatMul(rootInv, &mine[8 * static_cast<size_t>(b) + 4], rel);
        QuatMul(refRootInv, &ref[8 * static_cast<size_t>(b) + 4], relRef);
        QConj(relRef, relRefInv);
        QuatMul(rel, relRefInv, d); // in the root's frame
        if (d[3] < 0.0f)
            for (float& c : d)
                c = -c;
        const float twist = 2.0f * std::atan2(d[2], d[3]);
        const float tw[4] = {0.0f, 0.0f, -std::sin(0.5f * twist), std::cos(0.5f * twist)}; // twist^-1
        float sw[4];
        QuatMul(d, tw, sw);
        if (sw[3] < 0.0f)
            for (float& c : sw)
                c = -c;
        const float vl = std::sqrt(sw[0] * sw[0] + sw[1] * sw[1] + sw[2] * sw[2]);
        const float scale = vl > 1e-7f ? 2.0f * std::atan2(vl, sw[3]) * 57.29578f / vl : 0.0f;
        tr[i].add(0, std::remainder(twist * 57.29578f, 360.0f));
        tr[i].add(1, sw[0] * scale);
        tr[i].add(2, sw[1] * scale);
    }
    if (s.hips > 0 && s.shoulder[0] > 0 && s.shoulder[1] > 0 && s.shoulder[0] < n && s.shoulder[1] < n && s.hips < n)
    {
        float m[3], r[3];
        for (int k = 0; k < 3; ++k)
        {
            m[k] = 0.5f * (mine[8 * static_cast<size_t>(s.shoulder[0]) + k] + mine[8 * static_cast<size_t>(s.shoulder[1]) + k]) -
                   mine[8 * static_cast<size_t>(s.hips) + k];
            r[k] = 0.5f * (ref[8 * static_cast<size_t>(s.shoulder[0]) + k] + ref[8 * static_cast<size_t>(s.shoulder[1]) + k]) -
                   ref[8 * static_cast<size_t>(s.hips) + k];
        }
        float mr[3], rr[3];
        QuatRotate(rootInv, m, mr);
        QuatRotate(refRootInv, r, rr);
        for (int k = 0; k < 3; ++k)
            mid.add(k, (mr[k] - rr[k]) * 100.0f);
    }
    if (s.capsuleYawRelValid)
        capsule.add(0, s.capsuleYawRel);
    if (s.moveSpeed > 0.5f)
        ++moving;
    if (Read(s.owner + 0x200, &mp) && mp && ReadExactPose(mp, &mh) && mh.count == n && !mh.Global())
    {
        drawn.resize(static_cast<size_t>(n) * 8);
        if (ReadBytes(mh.bones, drawn.data(), drawn.size() * sizeof(float)))
            for (int i = 0; i < kBones; ++i)
            {
                const int b = bones[i];
                if (b < 0 || b >= n)
                    continue;
                const float* x = &drawn[8 * static_cast<size_t>(b)];
                const float* y = &mine[8 * static_cast<size_t>(b)];
                const float dot = std::fabs(x[4] * y[4] + x[5] * y[5] + x[6] * y[6] + x[7] * y[7]);
                drawnDeg = std::fmax(drawnDeg, 2.0f * std::acos(std::fmin(1.0f, dot)) * 57.29578f);
                drawnCm = std::fmax(drawnCm, std::sqrt((x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2])) * 100.0f);
            }
    }
    ++frames;
    if (now < nextLog)
        return;
    nextLog = now + 1000;
    ++logs;
    char line[1500];
    int u = snprintf(line, sizeof(line), "chest leak watch (1 s, %d frames, %d moving; capsule %+.0f..%+.0f deg from the camera; lean %d, torso keep %d, "
                                         "legs keep %d): against the root, minus the reference pose (twist + left / tilt x / tilt y, deg):",
                     frames, moving, capsule.lo[0], capsule.hi[0], s.relSpine.have ? 1 : 0, settings::kAnimKeep[2] ? 1 : 0, settings::kAnimKeep[1] ? 1 : 0);
    for (int i = 0; i < kBones && u > 0 && u < static_cast<int>(sizeof(line)) - 140; ++i)
        if (bones[i] > 0 && tr[i].lo[0] < 1e8f)
            u += snprintf(line + u, sizeof(line) - u, " | %d %s %+.1f..%+.1f / %+.1f..%+.1f / %+.1f..%+.1f", bones[i], BoneName(bones[i]), tr[i].lo[0],
                          tr[i].hi[0], tr[i].lo[1], tr[i].hi[1], tr[i].lo[2], tr[i].hi[2]);
    if (u > 0 && u < static_cast<int>(sizeof(line)) - 220)
        snprintf(line + u, sizeof(line) - u, "; shoulders' midpoint off Spine minus the reference (root frame, cm) %+.1f..%+.1f %+.1f..%+.1f %+.1f..%+.1f; "
                                             "drawn [owner+0x200] vs ours max %.1f deg %.1f cm",
                 mid.lo[0], mid.hi[0], mid.lo[1], mid.hi[1], mid.lo[2], mid.hi[2], drawnDeg, drawnCm);
    BPVR_LOG("%s", line);
    for (Track& t : tr)
        t = Track{};
    mid = Track{};
    capsule = Track{};
    drawnDeg = drawnCm = 0.0f;
    frames = moving = 0;
}

// AFTER US (2026-11-29, user: in ADS / the raise "the hands get pulled in and the torso rotates" with Animation off --
// "the animation comes through in some other layer"; cancel it, but keep the game's aim state, which other players
// see). Which bones does the game change AFTER our last edit point, and where: at the frame callback, (a) the local
// pose [owner+0x1F8] against what the last point left, (b) the model-space pose [owner+0x200] against our locals
// walked (that pose only gets our head / arms / gun subtrees mirrored), (c) the character's own facing. Logged once a
// second while the raise / ADS is on (the ADS flag, LT or the skip-raise window), and every 10 s as a baseline.
void AfterUsCheck(IkShared& s, uintptr_t entity, int n, const std::vector<float>& raw, const PoseHeader& frame)
{
    const unsigned long long now = GetTickCount64();
    uintptr_t hd = 0;
    if (entity)
        Read(entity + 0x148, &hd);
    vrinput::PadState pad;
    const bool lt = vrinput::GetPad(&pad) && pad.leftTrigger > 100;
    const bool active = hd || lt || AdsWanted() || now < g_raiseUntil.load();
    static unsigned long long nextLog = 0, activeSince = 0;
    static float yawBefore = 0.0f;
    const float yaw = std::atan2(2.0f * (frame.rot[3] * frame.rot[2] + frame.rot[0] * frame.rot[1]),
                                 1.0f - 2.0f * (frame.rot[1] * frame.rot[1] + frame.rot[2] * frame.rot[2])) * 57.29578f;
    if (!active)
    {
        activeSince = 0;
        yawBefore = yaw;
    }
    else if (!activeSince)
        activeSince = now;
    if (now < nextLog || static_cast<int>(s.lastRaw.size()) != n * 8 || static_cast<int>(raw.size()) != n * 8)
        return;
    nextLog = now + (active ? 1000 : 10000);
    static int logs = 0;
    if (logs++ > 150)
        return;
    struct Diff
    {
        int b;
        float v;
    };
    auto top = [&](std::vector<Diff>& d, char* out, size_t size) {
        std::sort(d.begin(), d.end(), [](const Diff& x, const Diff& y) { return x.v > y.v; });
        size_t used = 0;
        for (size_t i = 0; i < d.size() && i < 8 && used < size; ++i)
        {
            const int part = static_cast<int>(s.part.size()) == n ? s.part[d[i].b] : -1;
            used += snprintf(out + used, size - used, "%s%d %s (part %d) %.1f", i ? ", " : "", d[i].b, BoneName(d[i].b), part, d[i].v);
        }
        if (d.empty())
            snprintf(out, size, "none");
    };
    // (a) locals: rotation change (deg) or position change (cm), whichever is bigger.
    std::vector<Diff> local;
    for (int b = 1; b < n; ++b)
    {
        const float* x = &raw[8 * static_cast<size_t>(b)];
        const float* y = &s.lastRaw[8 * static_cast<size_t>(b)];
        const float dp = std::sqrt((x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2])) * 100.0f;
        const float dot = std::fabs(x[4] * y[4] + x[5] * y[5] + x[6] * y[6] + x[7] * y[7]);
        const float da = 2.0f * std::acos(std::fmin(1.0f, dot)) * 57.29578f;
        const float v = std::fmax(dp, da);
        if (v > 0.5f)
            local.push_back({b, v});
    }
    // (b) the model-space pose against our locals walked: position change, cm.
    std::vector<Diff> modelD;
    int modelN = -1;
    uintptr_t mp = 0;
    PoseHeader mh;
    if (Read(s.owner + 0x200, &mp) && mp && ReadExactPose(mp, &mh) && mh.count == n && !mh.Global())
    {
        std::vector<float> mine, theirs(static_cast<size_t>(n) * 8);
        WalkParents(s.parents, s.lastRaw, &mine);
        for (int b = 0; b < n; ++b)
            ReadBytes(mh.bones + 0x20 * static_cast<uintptr_t>(b), &theirs[8 * static_cast<size_t>(b)], 3 * sizeof(float));
        modelN = 0;
        for (int b = 1; b < n; ++b)
        {
            const float* x = &theirs[8 * static_cast<size_t>(b)];
            const float* y = &mine[8 * static_cast<size_t>(b)];
            const float dp = std::sqrt((x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2])) * 100.0f;
            if (dp > 1.0f)
                modelD.push_back({b, dp});
        }
        modelN = static_cast<int>(modelD.size());
    }
    char a[640], m[640];
    const size_t localN = local.size();
    top(local, a, sizeof(a));
    top(modelD, m, sizeof(m));
    BPVR_LOG("after us (%s%s): the local pose differs from the last edit point's (point %d, %llu ms before) in %zu bones: %s | the model pose "
             "[owner+0x200] is off our locals in %d bones (cm): %s | facing %.1f deg (%+.1f since the start)",
             active ? "raise / ADS" : "baseline", hd ? ", game ADS on" : "", s.lastRawPoint, now - s.lastRawTick, localN, a, modelN,
             modelN >= 0 ? m : "not read", yaw, active ? yaw - yawBefore : 0.0f);
}

// SPINE WATCH (2026-12-04 19:50, user: "Whatever bone is in the middle of the spine from the stomach up still follows the
// old forward animation ... even when root is frozen and all mesh portions have animation turned off. It also stops and
// sits in the last 'facing' direction of that movement"). With Animation off every local but the root's is the reference
// pose's, so at this callback (the pose as the game left it, after its last stage) each bone's local against the
// reference [owner+0x1F0] says who moved it: the chain from the head down to the root, then the biggest anywhere off
// the arms / fingers. Per bone: its own move (cm, in its parent's frame) and turn (deg), and its model position's offset
// from its parent (x right, y fwd, z up, character frame). With the capsule's yaw against the camera (the "facing").
// Once a second, 120 lines at most.
void SpineWatch(const IkShared& s, int n, const std::vector<float>& raw, const std::vector<float>& model)
{
    if (!settings::kAnimationOff)
        return;
    static unsigned long long next = 0;
    static int logs = 0;
    const unsigned long long now = GetTickCount64();
    if (now < next || logs >= 120 || static_cast<int>(raw.size()) != n * 8 || static_cast<int>(s.parents.size()) != n || s.head < 0 || s.head >= n)
        return;
    next = now + 1000;
    static std::vector<float> ref;
    static uintptr_t refOwner = 0;
    if (refOwner != s.owner || static_cast<int>(ref.size()) != n * 8)
    {
        uintptr_t rp = 0;
        PoseHeader rh;
        ref.assign(static_cast<size_t>(n) * 8, 0.0f);
        if (!Read(s.owner + 0x1F0, &rp) || !rp || !ReadExactPose(rp, &rh) || rh.count != n || !ReadBytes(rh.bones, ref.data(), ref.size() * sizeof(float)))
            return;
        refOwner = s.owner;
    }
    ++logs;
    auto diff = [&](int b, float* dp, float* da) {
        const float* x = &raw[8 * static_cast<size_t>(b)];
        const float* y = &ref[8 * static_cast<size_t>(b)];
        *dp = std::sqrt((x[0] - y[0]) * (x[0] - y[0]) + (x[1] - y[1]) * (x[1] - y[1]) + (x[2] - y[2]) * (x[2] - y[2])) * 100.0f;
        const float dot = std::fabs(x[4] * y[4] + x[5] * y[5] + x[6] * y[6] + x[7] * y[7]);
        *da = 2.0f * std::acos(std::fmin(1.0f, dot)) * 57.29578f;
    };
    char chain[1400];
    size_t u = 0;
    chain[0] = 0;
    int guard = 0;
    for (int b = s.head; b >= 0 && b < n && guard < 40 && u + 120 < sizeof(chain); ++guard)
    {
        float dp = 0, da = 0;
        diff(b, &dp, &da);
        const int p = s.parents[b];
        float off[3] = {};
        if (p < n)
            for (int k = 0; k < 3; ++k)
                off[k] = (model[8 * static_cast<size_t>(b) + k] - model[8 * static_cast<size_t>(p) + k]) * 100.0f;
        u += snprintf(chain + u, sizeof(chain) - u, " | %d %s: %.1f cm %.1f deg, at %+.0f %+.0f %+.0f", b, BoneName(b), dp, da, off[0], off[1], off[2]);
        if (p >= n)
            break;
        b = p;
    }
    // Anywhere else (not the arms 5 / 6, fingers 8 / 9): the biggest locals off the reference.
    struct D
    {
        int b;
        float v;
    };
    std::vector<D> other;
    const bool parts = static_cast<int>(s.part.size()) == n;
    for (int b = 1; b < n; ++b)
    {
        if (parts && (s.part[b] == 5 || s.part[b] == 6 || s.part[b] == 8 || s.part[b] == 9))
            continue;
        float dp = 0, da = 0;
        diff(b, &dp, &da);
        const float v = std::fmax(dp, da);
        if (v > 0.5f)
            other.push_back({b, v});
    }
    std::sort(other.begin(), other.end(), [](const D& x, const D& y) { return x.v > y.v; });
    char oth[600];
    size_t w = 0;
    oth[0] = 0;
    for (size_t i = 0; i < other.size() && i < 8 && w + 60 < sizeof(oth); ++i)
        w += snprintf(oth + w, sizeof(oth) - w, "%s%d %s (part %d) %.1f", i ? ", " : "", other[i].b, BoneName(other[i].b), parts ? s.part[other[i].b] : -1,
                      other[i].v);
    BPVR_LOG("spine watch: capsule %s%.0f deg from the camera; head -> root (own move / turn vs the reference, model offset from the parent cm):%s",
             s.capsuleYawRelValid ? "" : "(no camera) ", s.capsuleYawRel, chain);
    BPVR_LOG("spine watch:   off the reference elsewhere (not arms / fingers; max of cm / deg), %zu bones: %s", other.size(), other.empty() ? "none" : oth);
}

// ADS WATCH (2026-12-03, user: "The arm bones bring the rifle to center on the camera. The animation isn't important, we
// need to find the logic in the functions to neutralize"). Live 10:55 (SHOT MOTION, ADS press): at the frame callback
// both hands stayed within 2 cm of their controller targets in the character frame, so what moves the rifle on screen
// is not in those numbers. Everything here is measured from the EYES (stereo.cpp SetEyeWorld, what the user sees from)
// in the world, every frame: the right / left hand bone (the local pose now, walked, placed with the character's
// transform), their targets, the head bone, the gun's NODE (the entity the engine renders, [node+0x20]) and the game
// bone it hangs from, and the eyes' distance off the bore line (g_gunAim). From 0.3 s before each ADS press (LT, ours
// or the controller's) or the game's ADS flag turning on, to 1.2 s after; the first 6 presses. Whichever distance
// changes while the controllers stay put is the thing that moves: hand vs its target = a stage after ours moves the
// arms; target vs eye = our own input moves; node vs bone = the engine places the gun itself in ADS; head vs eye = the
// camera moves to the gun.
void AdsWatchFrame(IkShared& s, uintptr_t entity, int n, const std::vector<float>& model, const PoseHeader& frame, const double player[3],
                   uintptr_t gunNode, int gunBone)
{
    struct Row
    {
        unsigned long long t;
        bool ads, lt;
        float handR, targetR, handTgtR, handL, targetL, handTgtL, head, node, nodeBone, bore, boreAng;
    };
    static Row ring[24];
    static int ringN = 0, ringAt = 0;
    static std::vector<Row> rows;
    static bool active = false, ltWas = false, adsWas = false;
    static int presses = 0;
    static unsigned long long t0 = 0;
    const unsigned long long now = GetTickCount64();
    if (presses >= 6 && !active)
        return;
    if (static_cast<int>(model.size()) != n * 8 || !g_eyeTick || now - g_eyeTick > 250)
        return;
    double eye[3];
    for (int k = 0; k < 3; ++k)
        eye[k] = (g_eyeWorld[0][k] + g_eyeWorld[1][k]) * 0.5;
    auto world = [&](const float* m, double out[3]) {
        float w[3];
        QuatRotate(frame.rot, m, w);
        for (int k = 0; k < 3; ++k)
            out[k] = player[k] + w[k];
    };
    auto dist = [](const double* a, const double* b) {
        return static_cast<float>(std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2])) * 100.0);
    };
    Row r{};
    r.t = now;
    uintptr_t hd = 0;
    if (entity)
        Read(entity + 0x148, &hd);
    vrinput::PadState pad;
    r.lt = (vrinput::GetPad(&pad) && pad.leftTrigger > 100) || AdsWanted();
    r.ads = hd != 0;
    for (int side = 0; side < 2; ++side)
    {
        float* hand = side ? &r.handR : &r.handL;
        float* target = side ? &r.targetR : &r.targetL;
        float* gap = side ? &r.handTgtR : &r.handTgtL;
        *hand = *target = *gap = -1.0f;
        double hw[3], tw[3];
        const int h = s.hand[side];
        if (h >= 0 && h < n)
        {
            world(&model[8 * static_cast<size_t>(h)], hw);
            *hand = dist(hw, eye);
            if (s.target[side].valid)
            {
                world(s.target[side].pos, tw);
                *target = dist(tw, eye);
                *gap = dist(hw, tw);
            }
        }
    }
    r.head = -1.0f;
    if (s.head >= 0 && s.head < n)
    {
        double hw[3];
        world(&model[8 * static_cast<size_t>(s.head)], hw);
        r.head = dist(hw, eye);
    }
    r.node = r.nodeBone = -1.0f;
    double gp[3];
    if (gunNode && ReadBytes(gunNode + 0x20, gp, sizeof(gp)))
    {
        r.node = dist(gp, eye);
        if (gunBone >= 0 && gunBone < n)
        {
            double bw[3];
            world(&model[8 * static_cast<size_t>(gunBone)], bw);
            r.nodeBone = dist(gp, bw);
        }
    }
    r.bore = r.boreAng = -1.0f;
    {
        GunAim a;
        {
            std::lock_guard<std::mutex> lock(g_aimMutex);
            a = g_gunAim;
        }
        if (a.valid && now - a.tick <= 250)
        {
            double v[3];
            for (int k = 0; k < 3; ++k)
                v[k] = eye[k] - a.origin[k];
            const double t = v[0] * a.dir[0] + v[1] * a.dir[1] + v[2] * a.dir[2];
            double p2 = 0.0;
            for (int k = 0; k < 3; ++k)
                p2 += (v[k] - t * a.dir[k]) * (v[k] - t * a.dir[k]);
            r.bore = static_cast<float>(std::sqrt(p2) * 100.0);
            // the angle between the bore and the line from the eyes to the muzzle (0 = looking straight down the barrel)
            const double len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (len > 1e-4)
                r.boreAng = static_cast<float>(std::acos(std::fmin(1.0, std::fmax(-1.0, -t / len))) * 57.29578);
        }
    }
    const bool ltEdge = r.lt && !ltWas, adsEdge = r.ads && !adsWas;
    ltWas = r.lt;
    adsWas = r.ads;
    if (!active)
    {
        ring[ringAt] = r;
        ringAt = (ringAt + 1) % 24;
        ringN = std::min(ringN + 1, 24);
        if (ltEdge || adsEdge)
        {
            active = true;
            ++presses;
            t0 = now;
            rows.clear();
            for (int i = 0; i < ringN; ++i)
            {
                const Row& o = ring[(ringAt - ringN + i + 24) % 24];
                if (now - o.t <= 300)
                    rows.push_back(o);
            }
            BPVR_LOG("ads watch %d: %s -- from the eyes, cm: R hand / its target / hand-target gap, L the same, head bone, gun node, node "
                     "from its bone (%d), eyes off the bore line, angle off the barrel (deg)",
                     presses, ltEdge ? "LT pressed" : "the game's ADS flag on", gunBone);
        }
        return;
    }
    rows.push_back(r);
    if (now - t0 < 1200 && rows.size() < 160)
        return;
    active = false;
    ringN = 0;
    for (size_t i = 0; i < rows.size(); ++i)
    {
        const Row& o = rows[i];
        // every frame around the edge, every 3rd after
        const long long dt = static_cast<long long>(o.t) - static_cast<long long>(t0);
        if (dt > 150 && i % 3 && i + 1 != rows.size())
            continue;
        BPVR_LOG("ads watch %d %+5lld ms%s%s: R %.1f / %.1f / %.1f  L %.1f / %.1f / %.1f  head %.1f  node %.1f (bone %.1f)  bore %.1f cm %.1f deg",
                 presses, dt, o.lt ? " LT" : "", o.ads ? " ADS" : "", o.handR, o.targetR, o.handTgtR, o.handL, o.targetL, o.handTgtL, o.head,
                 o.node, o.nodeBone, o.bore, o.boreAng);
    }
}

// SHOT MOTION CAPTURE (2026-12-02, user: "What bone is it rotating that causes the motion when we fire?" -- "Yes,
// capture it"). The 1 Hz AFTER US check is too coarse for the moment of the shot. From each VR trigger pull and each
// ADS press (LT, ours or the controller's) for 0.7 s, every frame at the frame callback: every bone's model-space
// position in (A) the local pose as it is now [owner+0x1F8] walked, (B) the model-space pose [owner+0x200] (the one we
// overwrite whole at the last stage), (C) what our last edit point left (walked); both hands' distance from their
// controller targets; the character's facing. At the end: per source the bones that moved most from the first frame
// (cm), named (or under their nearest named ancestor), with their body part; the hands' worst drift; the facing range.
// The first 8 pulls / presses.
const char* NamedBone(const IkShared& s, int b, char* buf, size_t size)
{
    const char* own = BoneName(b);
    if (*own)
        return own;
    int p = b;
    for (int k = 0; k < 64 && p >= 0 && p < static_cast<int>(s.parents.size()) && s.parents[p] != 0xFFFF; ++k)
    {
        p = s.parents[p];
        if (*BoneName(p))
        {
            snprintf(buf, size, "under %s", BoneName(p));
            return buf;
        }
    }
    return "";
}

// ADS AIM BEHAVIOR (2026-12-03; settings::kCancelAdsCamera "Cancel ADS camera"). Log 18:25: every ADS press / release
// turned the game camera (aim quat = look dir = camera forward) 1-14 deg in one step; no bone and no aim angle source
// moved. Static (analysis/aim_main_update.txt, aim_behavior_switch.txt, aim_behavior_ctor.txt, aim_behavior_enter.txt):
// the aim component's main update GRB.exe+36E6D70 (component = aim interface - 0x20) asks the object behind the handle
// at component +0x28, vtable slot +0xC8 (object, [component +0x10], &descriptor), which aim behavior is wanted. When
// that differs from the current one (handle +0x48) it builds the new behavior (GRB.exe+36B35E0 / class GRB.exe+4A503B8;
// base vtable GRB.exe+4A50008) and a blend from the old one (class GRB.exe+4A501E0, set up by GRB.exe+36CB8E0 ->
// new vt+0x8 = GRB.exe+36D0A90 (old) -> GRB.exe+36DA140, which pushes the behavior's camera setup (data +0x190, tag
// 0x824a23ba) onto the character's camera stack). So each behavior brings its own camera: hip -> over-the-shoulder.
// That object gets its own vtable copy (a data pointer swap) with +0xC8 wrapped: the original answers, the answer is
// logged when it changes, and the hip / ADS descriptors are noted. settings::kCancelAdsCamera (the old "ADS camera" mode 3,
// 18:38 build): while the game asks for ADS the answer is replaced with the hip one -- no switch at all. User: no jump
// (the movement lock seen then was the ADS stance drop, removed in v0.75). The swaps of the behaviors' camera setups
// (data +0x190, old modes 1 / 2) were removed in v0.75.
using AimDescFn = uintptr_t (*)(void* object, uintptr_t owner, uintptr_t* descriptor, void* extra);
constexpr int kAimDescSlots = 256;
uintptr_t g_aimDescVtCopy[kAimDescSlots + 1] = {};
uintptr_t g_aimDescVtOrig = 0;
AimDescFn g_origAimDesc = nullptr;
std::atomic<uintptr_t> g_aimDescObject{0}, g_aimDescOwner{0};
std::atomic<uintptr_t> g_aimDescHip{0}, g_aimDescAds{0}, g_aimDescLast{0}, g_aimDescRight{0};
std::atomic<long long> g_aimDescHeld{0};
// ADS BEHAVIOR DIFF: every descriptor the chooser has picked (first = the hip one), for AimBehaviorDump.
constexpr int kAimDescSeen = 8;
std::atomic<uintptr_t> g_aimDescSeen[kAimDescSeen] = {};

uintptr_t AimDescHook(void* object, uintptr_t owner, uintptr_t* descriptor, void* extra)
{
    const uintptr_t r = g_origAimDesc(object, owner, descriptor, extra);
    if (reinterpret_cast<uintptr_t>(object) != g_aimDescObject.load(std::memory_order_relaxed) ||
        owner != g_aimDescOwner.load(std::memory_order_relaxed) || !descriptor)
        return r;
    const uintptr_t picked = *descriptor;
    for (int i = 0; picked && i < kAimDescSeen; ++i)
    {
        uintptr_t expected = 0;
        if (g_aimDescSeen[i].load(std::memory_order_relaxed) == picked ||
            g_aimDescSeen[i].compare_exchange_strong(expected, picked, std::memory_order_relaxed))
            break;
    }
    const bool ads = g_adsWant[0].load(std::memory_order_relaxed) == 1;
    const uintptr_t hip = g_aimDescHip.load(std::memory_order_relaxed);
    // SHOULDER SWAP CAMERA (settings::kHoldShoulderCamera): the first hip behavior this chooser answers is the
    // right-shoulder one (the game starts there); a different hip answer is the other shoulder's (live 09:30: each RB press
    // switched 16143085AA0 <-> 16142FCCE00 while the animation root moved ~25 cm sideways). Kept at the right one.
    static uintptr_t rightFor = 0;
    if (rightFor != reinterpret_cast<uintptr_t>(object))
    {
        rightFor = reinterpret_cast<uintptr_t>(object);
        g_aimDescRight.store(0, std::memory_order_relaxed);
    }
    if (!ads && picked && !g_aimDescRight.load(std::memory_order_relaxed))
        g_aimDescRight.store(picked, std::memory_order_relaxed);
    const uintptr_t right = g_aimDescRight.load(std::memory_order_relaxed);
    const bool swapped = settings::kHoldShoulderCamera && right && picked && !ads && picked != right;
    const bool hold = (settings::kCancelAdsCamera && ads && hip && picked && picked != hip) || swapped; // (third person too, 2026-12-06)
    const uintptr_t holdTo = settings::kHoldShoulderCamera && right ? right : hip;
    if (!ads && picked)
        g_aimDescHip.store(picked, std::memory_order_relaxed);
    else if (ads && picked && hip && picked != hip)
        g_aimDescAds.store(picked, std::memory_order_relaxed);
    const uintptr_t last = g_aimDescLast.exchange(picked, std::memory_order_relaxed);
    if (picked != last)
    {
        static std::atomic<int> logs{0};
        uintptr_t data = 0;
        if (picked)
            Read(picked + 0x50, &data);
        if (logs.fetch_add(1) < 80)
            BPVR_LOG("aim behavior: the game picks %p (data %p, was %p), ADS asked %d -> %s", reinterpret_cast<void*>(picked),
                     reinterpret_cast<void*>(data), reinterpret_cast<void*>(last), ads ? 1 : 0,
                     swapped ? "HELD at the right-shoulder one (shoulder swap)" : hold ? "HELD at the hip one (no switch)" : "passed on");
    }
    if (hold)
    {
        *descriptor = holdTo;
        ++g_aimDescHeld;
    }
    return r;
}

// ADS BEHAVIOR DIFF (investigation, log only): writes bpvr_ads_behavior.txt in the game folder whenever something new
// is known -- every descriptor the chooser picked (column 0 = the first, the hip one), side by side, only the rows that
// differ: the descriptor (0x100), its data (descriptor +0x50, 0x400), the live behavior object (component +0x628, 0x120,
// snapshot taken once that behavior has run 60 frames) and the class behind component +0x618 (the camera interface QI
// 0xd88dc792 the behaviors read their aim frame from). Where all columns of a differing row are heap pointers, 0x100
// bytes behind each are diffed one level down.
namespace
{
struct AimBehSnap
{
    uintptr_t desc = 0, beh = 0, behVt = 0;
    uint8_t bytes[0x120] = {};
    bool have = false;
};
AimBehSnap g_aimBehSnap[kAimDescSeen];

bool IsHeapPtr(uintptr_t v)
{
    return v >= 0x10000 && v < 0x7FF000000000ull && (v & 7) == 0;
}

void DescribeQword(char* out, size_t n, uintptr_t v)
{
    float f[2];
    memcpy(f, &v, sizeof(f));
    auto ok = [](float x) { return x == 0.0f || (std::fabs(x) > 1e-4f && std::fabs(x) < 1e5f); };
    if (v >= Base() && v < Base() + 0x8000000)
        snprintf(out, n, "GRB.exe+%llX", static_cast<unsigned long long>(v - Base()));
    else if (IsHeapPtr(v) && (v >> 32) != 0)
        snprintf(out, n, "%016llX", static_cast<unsigned long long>(v));
    else if (ok(f[0]) && ok(f[1]) && v)
        snprintf(out, n, "%016llX (%.4g, %.4g)", static_cast<unsigned long long>(v), f[0], f[1]);
    else
        snprintf(out, n, "%016llX", static_cast<unsigned long long>(v));
}

void DiffBlocks(FILE* f, const char* name, const std::vector<std::vector<uint8_t>>& blocks, int depth)
{
    if (blocks.empty())
        return;
    size_t len = blocks[0].size();
    for (const auto& b : blocks)
        len = std::min(len, b.size());
    int rows = 0;
    for (size_t off = 0; off + 8 <= len; off += 8)
    {
        uintptr_t v[kAimDescSeen] = {};
        bool differ = false, allPtr = true;
        for (size_t k = 0; k < blocks.size(); ++k)
        {
            memcpy(&v[k], blocks[k].data() + off, 8);
            differ |= v[k] != v[0];
            allPtr &= IsHeapPtr(v[k]) && (v[k] >> 32) != 0;
        }
        if (!differ)
            continue;
        ++rows;
        fprintf(f, "%*s%s +0x%03zX:", depth * 4, "", name, off);
        for (size_t k = 0; k < blocks.size(); ++k)
        {
            char s[64];
            DescribeQword(s, sizeof(s), v[k]);
            fprintf(f, "  [%zu] %-34s", k, s);
        }
        fprintf(f, "\n");
        if (allPtr && depth == 0)
        {
            std::vector<std::vector<uint8_t>> sub;
            for (size_t k = 0; k < blocks.size(); ++k)
            {
                std::vector<uint8_t> b(0x100);
                if (!ReadBytes(v[k], b.data(), b.size()))
                    break;
                sub.push_back(std::move(b));
            }
            if (sub.size() == blocks.size())
            {
                char subName[48];
                snprintf(subName, sizeof(subName), "  [%s +0x%03zX]", name, off);
                DiffBlocks(f, subName, sub, depth + 1);
            }
        }
    }
    if (!rows)
        fprintf(f, "%*s%s: all %zu bytes the same\n", depth * 4, "", name, len);
}

void AimBehaviorDump(uintptr_t comp)
{
    static int writes = 0;
    static uintptr_t lastKey = 0;
    static uintptr_t stableBeh = 0;
    static int stableFrames = 0;
    if (writes >= 24)
        return;
    // the live behavior: snapshot it per descriptor once it has run 60 frames
    uintptr_t beh = 0, picked = g_aimDescLast.load(std::memory_order_relaxed);
    Read(comp + 0x628, &beh);
    stableFrames = beh && beh == stableBeh ? stableFrames + 1 : 0;
    stableBeh = beh;
    bool changed = false;
    if (stableFrames == 60 && picked)
        for (int i = 0; i < kAimDescSeen; ++i)
            if (g_aimDescSeen[i].load(std::memory_order_relaxed) == picked)
            {
                AimBehSnap& s = g_aimBehSnap[i];
                if (!s.have && ReadBytes(beh, s.bytes, sizeof(s.bytes)))
                {
                    s.desc = picked;
                    s.beh = beh;
                    Read(beh, &s.behVt);
                    s.have = changed = true;
                }
                break;
            }
    uintptr_t key = 0;
    int count = 0;
    for (int i = 0; i < kAimDescSeen; ++i)
        if (const uintptr_t d = g_aimDescSeen[i].load(std::memory_order_relaxed))
        {
            key = key * 31 + d;
            ++count;
        }
    if (count < 2 || (!changed && key == lastKey))
        return;
    lastKey = key;
    ++writes;
    FILE* f = nullptr;
    if (fopen_s(&f, (bpvr::ModuleFolder() + "bpvr_ads_behavior.txt").c_str(), "w") || !f)
        return;
    fprintf(f, "ADS BEHAVIOR DIFF (write %d). Column [0] = the first descriptor picked (hip). Only differing qwords.\n", writes);
    fprintf(f, "aim component %p | GRB.exe base %p\n", reinterpret_cast<void*>(comp), reinterpret_cast<void*>(Base()));
    const uintptr_t cam = ResolveHandle(comp + 0x618);
    uintptr_t camVt = 0;
    Read(cam, &camVt);
    fprintf(f, "camera interface object (component +0x618): %p vtable %s%llX (known: GRB.exe+4A520A0 entity transform, +48244F8 A, "
               "+486ADF0 B, +487A070/+487AE30/+487B458 C, +48A7058/+48A74A0 D)\n",
            reinterpret_cast<void*>(cam), camVt >= Base() && camVt < Base() + 0x8000000 ? "GRB.exe+" : "",
            static_cast<unsigned long long>(camVt >= Base() ? camVt - Base() : camVt));
    if (cam)
    {
        uintptr_t q[8] = {};
        ReadBytes(cam, q, sizeof(q));
        for (int i = 0; i < 8; ++i)
        {
            char s[64];
            DescribeQword(s, sizeof(s), q[i]);
            fprintf(f, "    +0x%02X %s\n", i * 8, s);
        }
    }
    uintptr_t flagsBase = 0;
    uint8_t flags[4] = {};
    if (Read(Base() + 0x5B59838, &flagsBase) && flagsBase)
        ReadBytes(flagsBase + 0x149, flags, sizeof(flags));
    fprintf(f, "global [GRB.exe+5B59838] +0x149..0x14C (behavior evaluate flags): %d %d %d %d\n\n", flags[0], flags[1], flags[2], flags[3]);
    std::vector<std::vector<uint8_t>> descs, datas, behs;
    for (int i = 0; i < kAimDescSeen; ++i)
    {
        const uintptr_t d = g_aimDescSeen[i].load(std::memory_order_relaxed);
        if (!d)
            continue;
        uintptr_t data = 0, parent = 0;
        uint8_t ads = 0;
        Read(d + 0x50, &data);
        Read(d + 0x10, &parent);
        Read(d + 0x5C, &ads);
        fprintf(f, "[%d] descriptor %p data %p (+0x10 %p, +0x5C %d)%s%s", i, reinterpret_cast<void*>(d), reinterpret_cast<void*>(data),
                reinterpret_cast<void*>(parent), ads, d == g_aimDescHip.load() ? " = HIP" : "", d == g_aimDescAds.load() ? " = ADS" : "");
        if (g_aimBehSnap[i].have)
            fprintf(f, " | behavior %p vtable GRB.exe+%llX", reinterpret_cast<void*>(g_aimBehSnap[i].beh),
                    static_cast<unsigned long long>(g_aimBehSnap[i].behVt - Base()));
        fprintf(f, "\n");
        std::vector<uint8_t> a(0x100), b(0x400);
        if (ReadBytes(d, a.data(), a.size()))
            descs.push_back(std::move(a));
        if (data && ReadBytes(data, b.data(), b.size()))
            datas.push_back(std::move(b));
        if (g_aimBehSnap[i].have)
            behs.emplace_back(g_aimBehSnap[i].bytes, g_aimBehSnap[i].bytes + sizeof(g_aimBehSnap[i].bytes));
    }
    fprintf(f, "\n== descriptor (0x100)\n");
    DiffBlocks(f, "desc", descs, 0);
    fprintf(f, "\n== data = descriptor +0x50 (0x400)\n");
    DiffBlocks(f, "data", datas, 0);
    fprintf(f, "\n== live behavior = component +0x628 (0x120; columns = the descriptors with a snapshot, in order)\n");
    if (behs.size() >= 2)
        DiffBlocks(f, "beh", behs, 0);
    else
        fprintf(f, "(needs two snapshots: hold hip and ADS for a second each)\n");
    fclose(f);
    BPVR_LOG("ads behavior: bpvr_ads_behavior.txt written (%d descriptors, %zu behavior snapshots)", count, behs.size());
}
} // namespace

// Each frame: the player's aim component (from the VR AIM interface) -> the object at +0x28 gets the vtable copy.
void AimBehaviorFrame()
{
    const uintptr_t iface = g_aimIface.load(std::memory_order_relaxed);
    if (!iface)
        return;
    const uintptr_t comp = iface - 0x20;
    AimBehaviorDump(comp);
    const uintptr_t object = ResolveHandle(comp + 0x28);
    uintptr_t owner = 0, vt = 0;
    if (!object || !Read(comp + 0x10, &owner) || !Read(object, &vt) || !vt)
        return;
    g_aimDescOwner.store(owner, std::memory_order_relaxed);
    const uintptr_t mine = reinterpret_cast<uintptr_t>(&g_aimDescVtCopy[1]);
    if (vt == mine)
    {
        g_aimDescObject.store(object, std::memory_order_relaxed);
        return;
    }
    if (vt < Base() || vt >= Base() + 0x8000000)
        return;
    if (g_aimDescVtOrig && g_aimDescVtOrig != vt)
    {
        static int warned = 0;
        if (warned++ < 3)
            BPVR_LOG("aim behavior: the chooser's vtable is now GRB.exe+%llX (copy made of GRB.exe+%llX): not hooking it",
                     static_cast<unsigned long long>(vt - Base()), static_cast<unsigned long long>(g_aimDescVtOrig - Base()));
        return;
    }
    if (!g_aimDescVtOrig)
    {
        uintptr_t copy[kAimDescSlots + 1];
        if (!ReadBytes(vt - 8, copy, sizeof(copy)))
            return;
        g_origAimDesc = reinterpret_cast<AimDescFn>(copy[1 + 0xC8 / 8]);
        copy[1 + 0xC8 / 8] = reinterpret_cast<uintptr_t>(&AimDescHook);
        memcpy(g_aimDescVtCopy, copy, sizeof(copy));
        g_aimDescVtOrig = vt;
    }
    g_aimDescObject.store(object, std::memory_order_relaxed);
    if (WriteBytes(object, &mine, sizeof(mine)))
        BPVR_LOG("aim behavior: the chooser %p (aim component %p +0x28, vtable GRB.exe+%llX, slot +0xC8 = GRB.exe+%llX) now goes through ours",
                 reinterpret_cast<void*>(object), reinterpret_cast<void*>(comp), static_cast<unsigned long long>(vt - Base()),
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_origAimDesc) - Base()));
}

// ADS AIM TRACE (2026-12-03; log 16:42: the game camera's yaw steps 2-6 deg one way at every ADS press / release, and
// "Lock root to camera forward" turns the body with it). Which aim value steps: the player's aim interface
// (g_aimIface) -- the aim quaternion +0x180, the body quaternion +0x730, the look direction +0x210 (= the camera
// forward) as yaws, and every entry of the angle array +0x4B0 [layer 2][source 11][axis 3] that moved since the
// window opened (deg). The camera snapshot GRB.exe+5B5D8C0 (forward) beside them. (No Recoil zeroes layer 0/1
// source 0 every frame callback, so a step there shows as a one-frame blip at most.)
void AdsAimTrace(bool start, int window, unsigned long long ms)
{
    static float base[66] = {};
    static float baseYaw[4] = {};
    static bool have = false;
    const uintptr_t iface = g_aimIface.load(std::memory_order_relaxed);
    auto qYaw = [](const float* q) {
        return std::atan2(2.0f * (q[3] * q[2] + q[0] * q[1]), 1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2])) * 57.29578f;
    };
    auto dYaw = [](const float* d) { return std::atan2(-d[0], d[1]) * 57.29578f; };
    auto wrap = [](float a) {
        while (a > 180.0f)
            a -= 360.0f;
        while (a < -180.0f)
            a += 360.0f;
        return a;
    };
    float ang[66] = {}, aimQ[4] = {}, bodyQ[4] = {}, look[4] = {}, camF[4] = {};
    if (!iface || !ReadBytes(iface + 0x4B0, ang, sizeof(ang)) || !ReadBytes(iface + 0x180, aimQ, sizeof(aimQ)) ||
        !ReadBytes(iface + 0x730, bodyQ, sizeof(bodyQ)) || !ReadBytes(iface + 0x210, look, sizeof(look)))
    {
        if (start)
            BPVR_LOG("ads aim %d: no aim interface (%p)", window, reinterpret_cast<void*>(iface));
        have = false;
        return;
    }
    ReadBytes(Base() + 0x5B5D8C0, camF, sizeof(camF));
    const float yaw[4] = {qYaw(aimQ), qYaw(bodyQ), dYaw(look), dYaw(camF)};
    if (start || !have)
    {
        memcpy(base, ang, sizeof(base));
        memcpy(baseYaw, yaw, sizeof(baseYaw));
        have = true;
        BPVR_LOG("ads aim %d: start | aim quat yaw %.1f | body quat yaw %.1f | look dir yaw %.1f | camera fwd yaw %.1f | dirty %d",
                 window, yaw[0], yaw[1], yaw[2], yaw[3], [&] { uint8_t d = 0; Read(iface + 0x170, &d); return static_cast<int>(d); }());
        return;
    }
    char moved[512];
    int len = 0;
    moved[0] = 0;
    static const char kAxis[3] = {'y', 'p', 'r'};
    for (int i = 0; i < 66 && len < static_cast<int>(sizeof(moved)) - 40; ++i)
    {
        const float d = (ang[i] - base[i]) * 57.29578f;
        if (std::fabs(d) >= 0.05f)
            len += snprintf(moved + len, sizeof(moved) - len, " L%d s%d %c %+.2f (now %.2f)", i / 33, (i % 33) / 3, kAxis[i % 3], d,
                            ang[i] * 57.29578f);
    }
    BPVR_LOG("ads aim %d +%llu ms: aim quat %+.2f | body quat %+.2f | look dir %+.2f | camera fwd %+.2f | angles moved:%s", window, ms,
             wrap(yaw[0] - baseYaw[0]), wrap(yaw[1] - baseYaw[1]), wrap(yaw[2] - baseYaw[2]), wrap(yaw[3] - baseYaw[3]),
             len ? moved : " none");
}

// ADS POSITION TRACE (2026-12-03, user: "Why aren't you capturing position? Something is moving, be it the camera or
// one of the bones"). In the character's frame (the capsule's: x right, y forward, z up; bones as the pose is after
// our edits), how far each point moved since the window opened, cm: our eyes' centre, the game camera, the root,
// hips, spine, Spine2, neck, head bone, both shoulders and hands. Then the same for the shoulders / hands / Spine2
// SEEN FROM THE EYES (point - eyes): what the view shows moving.
void AdsPosTrace(bool start, int window, unsigned long long ms, const IkShared& s, int n, const std::vector<float>& model,
                 const PoseHeader& frame)
{
    enum
    {
        kEye,
        kCam,
        kRoot,
        kHips,
        kSpine,
        kSpine2,
        kNeck,
        kHead,
        kShL,
        kShR,
        kHandL,
        kHandR,
        kPoints
    };
    static const char* const kName[kPoints] = {"EYES", "game cam", "root", "hips", "spine", "Spine2", "neck", "head",
                                               "shoulder L", "shoulder R", "hand L", "hand R"};
    static float base[kPoints][3] = {};
    static bool have[kPoints] = {};
    float p[kPoints][3] = {};
    bool ok[kPoints] = {};
    {
        double eye[3], cam[3];
        unsigned long long tick;
        {
            std::lock_guard<std::mutex> lock(g_eyeTraceMutex);
            memcpy(eye, g_eyeTraceRel, sizeof(eye));
            memcpy(cam, g_camTraceRel, sizeof(cam));
            tick = g_eyeTraceTick;
        }
        if (tick && GetTickCount64() - tick < 250)
        {
            float inv[4];
            QConj(frame.rot, inv);
            const float e[3] = {static_cast<float>(eye[0]), static_cast<float>(eye[1]), static_cast<float>(eye[2])};
            const float c[3] = {static_cast<float>(cam[0]), static_cast<float>(cam[1]), static_cast<float>(cam[2])};
            QuatRotate(inv, e, p[kEye]);
            QuatRotate(inv, c, p[kCam]);
            ok[kEye] = ok[kCam] = true;
        }
    }
    const int bones[kPoints] = {-1, -1, 0, s.hips, s.spine, s.chest, s.neck, s.head, s.shoulder[0], s.shoulder[1], s.hand[0], s.hand[1]};
    for (int k = kRoot; k < kPoints; ++k)
        if (bones[k] >= 0 && bones[k] < n && static_cast<int>(model.size()) == n * 8)
        {
            memcpy(p[k], &model[8 * static_cast<size_t>(bones[k])], 3 * sizeof(float));
            ok[k] = true;
        }
    if (start)
    {
        memcpy(base, p, sizeof(base));
        memcpy(have, ok, sizeof(have));
        char line[640];
        int len = 0;
        for (int k = 0; k < kPoints && len < static_cast<int>(sizeof(line)) - 48; ++k)
            if (ok[k])
                len += snprintf(line + len, sizeof(line) - len, " | %s %.1f %.1f %.1f", kName[k], p[k][0] * 100.0f, p[k][1] * 100.0f,
                                p[k][2] * 100.0f);
        BPVR_LOG("ads pos %d: start (cm from the player, character frame x right y fwd z up)%s", window, line);
        return;
    }
    char line[900];
    int len = 0;
    for (int k = 0; k < kPoints && len < static_cast<int>(sizeof(line)) - 48; ++k)
        if (ok[k] && have[k])
            len += snprintf(line + len, sizeof(line) - len, " | %s %+.1f %+.1f %+.1f", kName[k], (p[k][0] - base[k][0]) * 100.0f,
                            (p[k][1] - base[k][1]) * 100.0f, (p[k][2] - base[k][2]) * 100.0f);
    if (ok[kEye] && have[kEye])
    {
        len += snprintf(line + len, sizeof(line) - len, " || from the eyes:");
        const int seen[5] = {kSpine2, kShL, kShR, kHandL, kHandR};
        for (int k : seen)
            if (ok[k] && have[k] && len < static_cast<int>(sizeof(line)) - 48)
            {
                float d[3];
                for (int a = 0; a < 3; ++a)
                    d[a] = ((p[k][a] - p[kEye][a]) - (base[k][a] - base[kEye][a])) * 100.0f;
                len += snprintf(line + len, sizeof(line) - len, " %s %+.1f %+.1f %+.1f |", kName[k], d[0], d[1], d[2]);
            }
    }
    BPVR_LOG("ads pos %d +%llu ms:%s", window, ms, line);
}

void ShotMotionCapture(IkShared& s, uintptr_t entity, int n, const std::vector<float>& model, const PoseHeader& frame)
{
    static int windows = 0;
    static bool active = false, rtWas = false, ltWas = false;
    static const char* kind = "";
    static unsigned long long t0 = 0;
    static std::vector<std::vector<float>> a, b, c; // per frame, n * 3
    static std::vector<float> handL, handR, yaws, rootX, rootY, rootZ, rootYaw;
    static std::vector<double> entX, entY, entZ;
    const unsigned long long now = GetTickCount64();
    vrinput::PadState pad;
    const bool havePad = vrinput::GetPad(&pad);
    const bool rt = havePad && pad.rightTrigger > 100, lt = (havePad && pad.leftTrigger > 100) || AdsWanted();
    const bool rtEdge = rt && !rtWas, ltEdge = lt && !ltWas, ltOff = !lt && ltWas;
    rtWas = rt;
    ltWas = lt;
    static float base0[4][4]; // ADS TORSO TRACE baselines: Spine2, spine, head bone (model), headset (world)
    if (!active && windows < 16 && (rtEdge || ltEdge || ltOff) && static_cast<int>(model.size()) == n * 8)
    {
        active = true;
        ++windows;
        kind = rtEdge ? "hip / trigger pull" : ltEdge ? "ADS press" : "ADS release";
        const int bb[3] = {s.chest, s.spine, s.head};
        for (int k = 0; k < 3; ++k)
            if (bb[k] >= 0 && bb[k] < n)
                memcpy(base0[k], &model[8 * static_cast<size_t>(bb[k]) + 4], 4 * sizeof(float));
        memcpy(base0[3], g_headTarget, 4 * sizeof(float));
        AdsAimTrace(true, windows, 0);
        AdsPosTrace(true, windows, 0, s, n, model, frame);
        t0 = now;
        a.clear();
        b.clear();
        c.clear();
        handL.clear();
        handR.clear();
        yaws.clear();
        rootX.clear();
        rootY.clear();
        rootZ.clear();
        rootYaw.clear();
        entX.clear();
        entY.clear();
        entZ.clear();
    }
    if (!active)
        return;
    auto positions = [&](const std::vector<float>& m) {
        std::vector<float> p(static_cast<size_t>(n) * 3);
        for (int i = 0; i < n; ++i)
            memcpy(&p[3 * static_cast<size_t>(i)], &m[8 * static_cast<size_t>(i)], 3 * sizeof(float));
        return p;
    };
    if (static_cast<int>(model.size()) == n * 8 && a.size() < 240)
    {
        a.push_back(positions(model));
        std::vector<float> mp;
        uintptr_t mpose = 0;
        PoseHeader mh;
        if (Read(s.owner + 0x200, &mpose) && mpose && ReadExactPose(mpose, &mh) && mh.count == n && !mh.Global())
        {
            mp.resize(static_cast<size_t>(n) * 3);
            for (int i = 0; i < n; ++i)
                ReadBytes(mh.bones + 0x20 * static_cast<uintptr_t>(i), &mp[3 * static_cast<size_t>(i)], 3 * sizeof(float));
        }
        b.push_back(mp);
        std::vector<float> ours;
        if (static_cast<int>(s.lastRaw.size()) == n * 8)
        {
            std::vector<float> walked;
            WalkParents(s.parents, s.lastRaw, &walked);
            ours = positions(walked);
        }
        c.push_back(ours);
        auto handDist = [&](int side) {
            const int h = s.hand[side];
            if (h < 0 || h >= n || !s.target[side].valid)
                return -1.0f;
            const float* m = &model[8 * static_cast<size_t>(h)];
            const float* t = s.target[side].pos;
            return std::sqrt((m[0] - t[0]) * (m[0] - t[0]) + (m[1] - t[1]) * (m[1] - t[1]) + (m[2] - t[2]) * (m[2] - t[2])) * 100.0f;
        };
        handL.push_back(handDist(0));
        handR.push_back(handDist(1));
        yaws.push_back(std::atan2(2.0f * (frame.rot[3] * frame.rot[2] + frame.rot[0] * frame.rot[1]),
                                  1.0f - 2.0f * (frame.rot[1] * frame.rot[1] + frame.rot[2] * frame.rot[2])) *
                       57.29578f);
        // ROOT / CAPSULE (2026-12-02, user: hip fire moves "the whole capsule back and slightly rotating right"): the root
        // bone's own local (Animation off never replaces bone 0) and the entity's world position.
        const float* r = &model[0];
        rootX.push_back(r[0]);
        rootY.push_back(r[1]);
        rootZ.push_back(r[2]);
        rootYaw.push_back(std::atan2(2.0f * (r[7] * r[6] + r[4] * r[5]), 1.0f - 2.0f * (r[5] * r[5] + r[6] * r[6])) * 57.29578f);
        // ADS ROOT TRACE (2026-12-03): every other frame of an ADS window, the root beside the aim offset inputs.
        if (kind[0] == 'A' && a.size() % 2 == 1)
        {
            float dw = rootYaw.back() - rootYaw.front();
            while (dw > 180.0f)
                dw -= 360.0f;
            while (dw < -180.0f)
                dw += 360.0f;
            BPVR_LOG("ads root %d +%llu ms: root x %.1f y %.1f z %.1f cm, turned %+.1f | facing %.1f | aim yaw off %.1f (push %.1f) look %.1f | "
                     "pitch %.1f (push %.1f) | 0x098BA06D %.2f | game ADS asked %d",
                     windows, now - t0, r[0] * 100.0f, r[1] * 100.0f, r[2] * 100.0f, dw, yaws.back(), g_aimIn[0].load(), g_aimIn[2].load(),
                     g_aimIn[3].load(), g_aimIn[5].load(), g_aimIn[6].load(), g_aimIn[9].load(), g_adsWant[0].load() == 1 ? 1 : 0);
            // ADS TORSO TRACE (2026-12-03, user: "with ADS their [the arms'] mutual parent follows head look exactly"):
            // since the window began, how far Spine2 (the shoulders' parent), the spine and the head bone turned in the
            // model, and the headset in the world -- each as a turn about up (yaw) and the tip off it (swing), deg --
            // with the lean's head offset (cm, world). Spine2 matching the headset = something drives it from the view.
            auto turnOf = [](const float* q, const float* q0, float* yaw, float* tip) {
                float inv[4], d[4];
                QConj(q0, inv);
                QuatMul(q, inv, d);
                const float tl = std::sqrt(d[2] * d[2] + d[3] * d[3]);
                *yaw = tl > 1e-6f ? 2.0f * std::atan2(d[2], d[3]) * 57.29578f : 0.0f;
                while (*yaw > 180.0f)
                    *yaw -= 360.0f;
                while (*yaw < -180.0f)
                    *yaw += 360.0f;
                const float tw[4] = {0.0f, 0.0f, tl > 1e-6f ? -d[2] / tl : 0.0f, tl > 1e-6f ? d[3] / tl : 1.0f}; // twist^-1
                float sw[4];
                QuatMul(d, tw, sw);
                *tip = 2.0f * std::acos(std::fmin(1.0f, std::fabs(sw[3]))) * 57.29578f;
            };
            const int bb[3] = {s.chest, s.spine, s.head};
            float ty[4] = {}, tt[4] = {};
            for (int k = 0; k < 3; ++k)
                if (bb[k] >= 0 && bb[k] < n)
                    turnOf(&model[8 * static_cast<size_t>(bb[k]) + 4], base0[k], &ty[k], &tt[k]);
            turnOf(g_headTarget, base0[3], &ty[3], &tt[3]);
            float lean[3] = {};
            {
                std::lock_guard<std::mutex> lock(g_leanMutex);
                if (g_leanTick && GetTickCount64() - g_leanTick < 250)
                    memcpy(lean, g_leanWorld, sizeof(lean));
            }
            BPVR_LOG("ads torso %d +%llu ms (%s): Spine2 yaw %+.1f tip %.1f | spine yaw %+.1f tip %.1f | head bone yaw %+.1f tip %.1f | HEADSET yaw "
                     "%+.1f tip %.1f | lean %.1f %.1f cm",
                     windows, now - t0, kind, ty[0], tt[0], ty[1], tt[1], ty[2], tt[2], ty[3], tt[3], lean[0] * 100.0f, lean[1] * 100.0f);
            AdsAimTrace(false, windows, now - t0);
            AdsPosTrace(false, windows, now - t0, s, n, model, frame);
        }
        double wp[3] = {};
        if (entity)
            ReadBytes(entity + 0x20, wp, sizeof(wp));
        entX.push_back(wp[0]);
        entY.push_back(wp[1]);
        entZ.push_back(wp[2]);
    }
    if (now - t0 < (kind[0] == 'A' ? 3000ull : 700ull))
        return;
    active = false;
    const size_t frames = a.size();
    BPVR_LOG("shot motion %d (%s): %zu frames over %llu ms", windows, kind, frames, now - t0);
    auto report = [&](const char* label, const std::vector<std::vector<float>>& src) {
        if (src.empty() || src[0].size() != static_cast<size_t>(n) * 3)
        {
            BPVR_LOG("shot motion %d: %s -- not read", windows, label);
            return;
        }
        struct M
        {
            int b;
            float cm;
            size_t at;
        };
        std::vector<M> moved;
        for (int i = 1; i < n; ++i)
        {
            float best = 0.0f;
            size_t when = 0;
            for (size_t f = 1; f < src.size(); ++f)
            {
                if (src[f].size() != src[0].size())
                    continue;
                const float* p = &src[f][3 * static_cast<size_t>(i)];
                const float* q = &src[0][3 * static_cast<size_t>(i)];
                const float d = std::sqrt((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2])) * 100.0f;
                if (d > best)
                {
                    best = d;
                    when = f;
                }
            }
            if (best > 1.0f)
                moved.push_back({i, best, when});
        }
        std::sort(moved.begin(), moved.end(), [](const M& x, const M& y) { return x.cm > y.cm; });
        char line[1400];
        size_t used = 0;
        line[0] = 0;
        for (size_t k = 0; k < moved.size() && k < 12 && used < sizeof(line) - 120; ++k)
        {
            char nb[64];
            const int part = static_cast<int>(s.part.size()) == n ? s.part[moved[k].b] : -1;
            used += snprintf(line + used, sizeof(line) - used, "%s%d %s (part %d) %.1f cm at frame %zu", k ? ", " : "", moved[k].b,
                             NamedBone(s, moved[k].b, nb, sizeof(nb)), part, moved[k].cm, moved[k].at);
        }
        BPVR_LOG("shot motion %d: %s -- %zu bones moved over 1 cm: %s", windows, label, moved.size(), moved.empty() ? "none" : line);
    };
    report("(A) the local pose now, walked", a);
    report("(B) the model pose [owner+0x200]", b);
    report("(C) what our last edit point left", c);
    auto range = [](const std::vector<float>& v, float* lo, float* hi) {
        *lo = 1e9f;
        *hi = -1e9f;
        for (float x : v)
            if (x >= 0.0f || x < -0.5f)
            {
                *lo = std::fmin(*lo, x);
                *hi = std::fmax(*hi, x);
            }
    };
    float l0, l1, r0, r1, y0, y1;
    range(handL, &l0, &l1);
    range(handR, &r0, &r1);
    range(yaws, &y0, &y1);
    BPVR_LOG("shot motion %d: hands from their controller targets: left %.1f..%.1f cm, right %.1f..%.1f cm; facing %.1f..%.1f deg", windows, l0, l1,
             r0, r1, y0, y1);
    // ROOT / CAPSULE: the largest change from the first frame (root in the character's frame, cm / deg; the entity in
    // the world, cm, split into along / across the facing).
    if (!rootX.empty())
    {
        float dx = 0, dy = 0, dz = 0, dyaw = 0;
        size_t atR = 0, atE = 0;
        double eBack = 0, eSide = 0, eUp = 0, eMax = 0;
        const float fy = yaws[0] * 0.0174533f;
        const double fwd[2] = {-std::sin(fy), std::cos(fy)}; // +Y forward turned by the facing (approx.)
        for (size_t f = 1; f < rootX.size(); ++f)
        {
            const float ddx = rootX[f] - rootX[0], ddy = rootY[f] - rootY[0], ddz = rootZ[f] - rootZ[0];
            if (std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz) > std::sqrt(dx * dx + dy * dy + dz * dz))
            {
                dx = ddx;
                dy = ddy;
                dz = ddz;
                atR = f;
            }
            float dw = rootYaw[f] - rootYaw[0];
            while (dw > 180.0f)
                dw -= 360.0f;
            while (dw < -180.0f)
                dw += 360.0f;
            if (std::fabs(dw) > std::fabs(dyaw))
                dyaw = dw;
            const double ex = entX[f] - entX[0], ey = entY[f] - entY[0], ez = entZ[f] - entZ[0];
            const double em = std::sqrt(ex * ex + ey * ey + ez * ez);
            if (em > eMax)
            {
                eMax = em;
                atE = f;
                eBack = -(ex * fwd[0] + ey * fwd[1]);
                eSide = ex * fwd[1] - ey * fwd[0];
                eUp = ez;
            }
        }
        BPVR_LOG("shot motion %d: ROOT bone (local, never replaced by Animation off) moved up to %.1f / %.1f / %.1f cm (x / y / z) at frame %zu, "
                 "turned up to %+.1f deg; the ENTITY moved up to %.1f cm in the world at frame %zu (%.1f back, %.1f to the side, %.1f up)",
                 windows, dx * 100.0f, dy * 100.0f, dz * 100.0f, atR, dyaw, eMax * 100.0, atE, eBack * 100.0, eSide * 100.0, eUp * 100.0);
    }
}

// THE HOOKS: the player's graph object, animation component and clip-sampler component, each with its own vtable copy.
// (2026-11-28, second round) Live 15:38-15:47: our ForeArm / Hand were still gone by the frame callback after the
// first four points, and the gun socket held there (2-3 cm from the controller) but the gun didn't move. The later
// stages, from the game's code (analysis/comp_slot168.txt, after_cam_seq.txt, fc20_vt.txt):
//   - component slot +0x168 = GRB.exe+AFB730: a SECOND graph pass -- graph slot +0x60 with {owner, [owner+0x200]},
//     then GRB.exe+AB9800([owner+0x200], [owner+0x1F8], lod) converts that model-space pose back over the whole
//     local pose, then graph +0x68. The pass starts from our edited pose (so the head survives) and, most likely,
//     its IK puts the hands back on the gun: the overwrite.
//   - the clip-sampler component (vtable GRB.exe+4646950, [c+0x148] = the owner): slot +0x280 = GRB.exe+AFD000 samples
//     clip tracks straight into the owner's pose (GRB.exe+A89F50 -> GRB.exe+A8EC90) and blends from a saved pose
//     (GRB.exe+A87160). In the per-entity runner GRB.exe+10FA520 it is a direct call (no hook there).
// So four more points: graph +0x60, graph +0x68, component +0x168 and the clip component's +0x280. The order the
// points run in each frame is logged.
using EvalFn = uintptr_t (*)(void*, void*, void*, void*);
constexpr int kVtableSlots = 160;
struct VtableHook
{
    uintptr_t orig = 0;                     // the class's table
    uintptr_t copy[kVtableSlots + 1] = {};  // [0] = the slot before the table (RTTI locator)
    std::atomic<uintptr_t> object{0};
};
VtableHook g_graphHook, g_compHook, g_clipHook;
uintptr_t g_compHookObject() { return g_compHook.object.load(); }
uintptr_t g_graphHookObject() { return g_graphHook.object.load(); }
EvalFn g_origPoint[kEditPoints] = {};
// The order the points ran in during the last full frame (point 0 to the next point 0).
int g_order[32] = {}, g_orderCount = 0, g_lastOrder[32] = {}, g_lastOrderCount = 0;

// GUN MAGAZINE IN THE HAND: the moved bone's local from the target (in the gun's model frame) over its parent as the
// gun's animation left it at this stage, written in the local pose [owner+0x1F8] and, with its subtree, in the model
// pose [owner+0x200] when that one is model space (the skinning's).
void GunMagApply(int point, bool viaPlayer)
{
    uintptr_t owner = 0;
    int b = -1;
    float target[7];
    static std::vector<uint16_t> parents;
    static std::vector<int> restBones;
    static std::vector<float> restLocals;
    {
        std::lock_guard<std::mutex> lock(g_gunMag.m);
        if (!g_gunMag.want || !g_gunMag.owner || g_gunMag.bone <= 0)
            return;
        owner = g_gunMag.owner;
        b = g_gunMag.bone;
        memcpy(target, g_gunMag.target, sizeof(target));
        restBones = g_gunMag.restBones;
        restLocals = g_gunMag.restLocals;
        if (parents.size() != g_gunMag.parents.size() || !std::equal(parents.begin(), parents.end(), g_gunMag.parents.begin()))
            parents = g_gunMag.parents;
    }
    const int n = static_cast<int>(parents.size());
    uintptr_t pose = 0, bones = 0;
    static std::vector<float> local, model;
    local.resize(static_cast<size_t>(n) * 8);
    if (b >= n || !Read(owner + 0x1F8, &pose) || !pose || !Read(pose + kPoseBones, &bones) || !bones ||
        !ReadBytes(bones, local.data(), local.size() * sizeof(float)))
    {
        std::lock_guard<std::mutex> lock(g_gunMag.m);
        ++g_gunMag.failed;
        return;
    }
    WalkParents(parents, local, &model);
    const int p = parents[b];
    const Xf par = p < n ? XfOf(&model[8 * static_cast<size_t>(p)], &model[8 * static_cast<size_t>(p) + 4]) : Xf{};
    const Xf lx = XfMul(XfInv(par), XfOf(target, target + 3));
    float* l = &local[8 * static_cast<size_t>(b)];
    memcpy(l, lx.p, sizeof(lx.p));
    memcpy(l + 4, lx.q, sizeof(lx.q));
    bool ok = WriteBytes(bones + 0x20 * static_cast<uintptr_t>(b), l, 8 * sizeof(float));
    // MAGAZINE FROZEN IN THE HAND: the subtree back at its rest locals (the reload animation off the magazine).
    for (size_t i = 0; ok && i < restBones.size() && 8 * (i + 1) <= restLocals.size(); ++i)
    {
        const int d = restBones[i];
        if (d <= b || d >= n)
            continue;
        memcpy(&local[8 * static_cast<size_t>(d)], &restLocals[8 * i], 8 * sizeof(float));
        WriteBytes(bones + 0x20 * static_cast<uintptr_t>(d), &restLocals[8 * i], 8 * sizeof(float));
    }
    uintptr_t mp = 0;
    PoseHeader mh;
    if (ok && Read(owner + 0x200, &mp) && mp && mp != pose && ReadExactPose(mp, &mh) && mh.count == n && !mh.Global())
    {
        WalkParents(parents, local, &model);
        for (int d = b; d < n; ++d)
        {
            bool under = false;
            for (int c = d; c >= 0 && c < n; c = parents[c] == 0xFFFF ? -1 : parents[c])
                if (c == b)
                {
                    under = true;
                    break;
                }
            if (!under)
                continue;
            const float* m = &model[8 * static_cast<size_t>(d)];
            WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(d), m, 3 * sizeof(float));
            WriteBytes(mh.bones + 0x20 * static_cast<uintptr_t>(d) + 0x10, m + 4, 4 * sizeof(float));
        }
    }
    std::lock_guard<std::mutex> lock(g_gunMag.m);
    if (ok)
    {
        ++(viaPlayer ? g_gunMag.viaPlayer : g_gunMag.applied)[point];
        memcpy(g_gunMag.lastLocal, l, sizeof(g_gunMag.lastLocal));
        g_gunMag.haveLast = true;
        g_gunMag.lastPoint = point;
        g_gunMag.lastViaPlayer = viaPlayer;
    }
    else
        ++g_gunMag.failed;
}

template <int P>
uintptr_t HookedPoint(void* o, void* a, void* b, void* c)
{
    const uintptr_t r = g_origPoint[P](o, a, b, c);
    if (kPointObject[P] == 1 && reinterpret_cast<uintptr_t>(o) == g_gunAnimComp.load(std::memory_order_relaxed))
    {
        GunMagApply(P, false); // GUN MAGAZINE IN THE HAND: the gun's own animation component (the player's vtable copy)
        return r;
    }
    const VtableHook& hook = kPointObject[P] == 0 ? g_graphHook : kPointObject[P] == 1 ? g_compHook : g_clipHook;
    if (reinterpret_cast<uintptr_t>(o) == hook.object.load(std::memory_order_relaxed))
    {
        {
            std::lock_guard<std::mutex> lock(g_ikMutex);
            if (P == 0)
            {
                memcpy(g_lastOrder, g_order, sizeof(g_order));
                g_lastOrderCount = g_orderCount;
                g_orderCount = 0;
            }
            if (g_orderCount < 32)
                g_order[g_orderCount++] = P;
        }
        ApplyPoseEdits(P);
        GunMagApply(P, true); // GUN MAGAZINE IN THE HAND: after the player's stage too (the gun has no animation component)
    }
    return r;
}
const EvalFn kPointHook[kEditPoints] = {&HookedPoint<0>, &HookedPoint<1>, &HookedPoint<2>, &HookedPoint<3>,
                                        &HookedPoint<4>, &HookedPoint<5>, &HookedPoint<6>, &HookedPoint<7>};

// Gives `object` its own copy of its vtable with the listed slots replaced (data pointer swap only).
bool InstallVtableHook(VtableHook& hook, uintptr_t object, const char* what, const int* slots, EvalFn* const* origs, EvalFn const* repl, int count)
{
    uintptr_t vt = 0;
    if (!object || !Read(object, &vt) || !vt)
        return false;
    const uintptr_t mine = reinterpret_cast<uintptr_t>(&hook.copy[1]);
    if (vt == mine)
    {
        hook.object.store(object);
        return true;
    }
    static const uintptr_t imageEnd =
        Base() + reinterpret_cast<const IMAGE_NT_HEADERS*>(Base() + reinterpret_cast<const IMAGE_DOS_HEADER*>(Base())->e_lfanew)->OptionalHeader.SizeOfImage;
    if (vt != hook.orig)
    {
        if (hook.orig)
        {
            static int warned = 0;
            if (warned++ < 3)
                BPVR_LOG("pose edits: the %s's vtable is GRB.exe+%llX now (was +%llX): not hooking it", what,
                         static_cast<unsigned long long>(vt - Base()), static_cast<unsigned long long>(hook.orig - Base()));
            return false; // the copy may still be in use by the old object
        }
        uintptr_t copy[kVtableSlots + 1];
        if (vt < Base() || vt >= imageEnd || !ReadBytes(vt - 8, copy, sizeof(copy)))
            return false;
        for (int i = 0; i < count; ++i)
        {
            const uintptr_t orig = copy[1 + slots[i] / 8];
            if (orig < Base() || orig >= imageEnd)
            {
                BPVR_LOG("pose edits: %s slot +0x%X = %p is not game code: not hooking it", what, slots[i], reinterpret_cast<void*>(orig));
                return false;
            }
        }
        for (int i = 0; i < count; ++i)
        {
            const uintptr_t orig = copy[1 + slots[i] / 8];
            *origs[i] = reinterpret_cast<EvalFn>(orig); // set before the object gets the copy
            copy[1 + slots[i] / 8] = reinterpret_cast<uintptr_t>(repl[i]);
            BPVR_LOG("pose edits: %s %p, vtable GRB.exe+%llX, slot +0x%X = GRB.exe+%llX: hooked through a vtable copy", what,
                     reinterpret_cast<void*>(object), static_cast<unsigned long long>(vt - Base()), slots[i],
                     static_cast<unsigned long long>(orig - Base()));
        }
        memcpy(hook.copy, copy, sizeof(copy));
        hook.orig = vt;
    }
    hook.object.store(object);
    return WriteBytes(object, &mine, sizeof(mine));
}

// Installs the points of one object (0 graph, 1 component, 2 clip component).
bool InstallPoints(VtableHook& hook, uintptr_t object, int which, const char* what)
{
    int slots[kEditPoints];
    EvalFn* origs[kEditPoints];
    EvalFn repl[kEditPoints];
    int count = 0;
    for (int p = 0; p < kEditPoints; ++p)
        if (kPointObject[p] == which)
        {
            slots[count] = kPointSlot[p];
            origs[count] = &g_origPoint[p];
            repl[count] = kPointHook[p];
            ++count;
        }
    return InstallVtableHook(hook, object, what, slots, origs, repl, count);
}

// The player's clip-sampler component: on the entity, vtable GRB.exe+4646950, [c+0x148] = the owner.
uintptr_t FindClipComponent(uintptr_t entity, uintptr_t owner)
{
    uintptr_t comps = 0;
    unsigned short count = 0;
    if (!entity || !Read(entity + 0x90, &comps) || !comps || !Read(entity + 0x9A, &count) || count > 256)
        return 0;
    const uintptr_t want = Base() + 0x4646950, mine = reinterpret_cast<uintptr_t>(&g_clipHook.copy[1]);
    for (unsigned i = 0; i < count; ++i)
    {
        uintptr_t c = 0, vt = 0, o = 0;
        if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && Read(c, &vt) && (vt == want || vt == mine) && Read(c + 0x148, &o) && o == owner)
            return c;
    }
    return 0;
}

// GUN MAGAZINE IN THE HAND: the gun entity's animation component (the engine's getter GRB.exe+1192620: index
// [[entity+0xA8]+0x10] into the components [entity+0x90]; its [+0xF0] = the gun's animated owner) gets the player's
// component vtable copy when it is the same class. Re-checked each frame (cheap); logged once per gun.
bool InstallGunMagHook(uintptr_t gunEnt, uintptr_t owner, uintptr_t playerEnt, uintptr_t playerOwner)
{
    static uintptr_t loggedGun = 0;
    if (!gunEnt || !owner || !g_compHook.orig)
    {
        g_gunAnimComp.store(0);
        return false;
    }
    uintptr_t table = 0, comps = 0, comp = 0, compOwner = 0, vt = 0;
    unsigned short index = 0xFFFF, count = 0;
    const char* why = nullptr;
    if (!Read(gunEnt + 0xA8, &table) || !table || !Read(table + 0x10, &index) || index == 0xFFFF || !Read(gunEnt + 0x90, &comps) || !comps ||
        !Read(gunEnt + 0x9A, &count) || index >= count || !Read(comps + 8 * static_cast<uintptr_t>(index), &comp) || !comp)
        why = "no animation component on the gun entity";
    else if (!Read(comp + 0xF0, &compOwner) || compOwner != owner)
        why = "its animation component's +0xF0 isn't the gun's animated owner";
    else if (!Read(comp, &vt))
        why = "its animation component can't be read";
    else if (vt != g_compHook.orig && vt != reinterpret_cast<uintptr_t>(&g_compHook.copy[1]))
    {
        // The RELOAD TRACE's stub copy (the drop hold's STACK CATCH keeps it on) of the same class is taken over: the
        // trace leaves a non-game vtable alone afterwards.
        uintptr_t traced = 0;
        const int k = g_rtVtCount.load(std::memory_order_acquire);
        for (int i = 0; i < k && !traced; ++i)
            if (g_rtCopyOf[i].load() == vt)
                traced = g_rtOrigOf[i].load();
        if (traced != g_compHook.orig)
            why = "its animation component is another class than the player's";
    }
    const uintptr_t mine = reinterpret_cast<uintptr_t>(&g_compHook.copy[1]);
    if (!why && vt != mine && !WriteBytes(comp, &mine, sizeof(mine)))
        why = "the vtable write failed";
    if (gunEnt != loggedGun)
    {
        loggedGun = gunEnt;
        if (why)
        {
            BPVR_LOG("gun magazine in the hand: gun %p: %s (vtable GRB.exe+%llX): applied after the player's stages instead", reinterpret_cast<void*>(gunEnt), why,
                     vt ? static_cast<unsigned long long>(vt - Base()) : 0ull);
            // WHO POSES THE GUN (diagnostic): every component of the gun and of the player, and the player's animation
            // owner / component / graph, that holds the gun's animated owner in its first 0x800 bytes.
            auto holds = [&](uintptr_t obj, char* out, size_t cap) {
                size_t used = 0;
                out[0] = 0;
                uintptr_t q[0x100];
                if (!obj || !ReadBytes(obj, q, sizeof(q)))
                    return;
                for (int i = 0; i < 0x100 && used + 8 < cap; ++i)
                    if (q[i] == owner)
                        used += snprintf(out + used, cap - used, " +0x%X", i * 8);
            };
            auto listEntity = [&](uintptr_t ent, const char* who) {
                uintptr_t cl = 0;
                unsigned short cn = 0;
                if (!ent || !Read(ent + 0x90, &cl) || !cl || !Read(ent + 0x9A, &cn))
                    return;
                uintptr_t tab = 0;
                unsigned short idx = 0xFFFF;
                if (Read(ent + 0xA8, &tab) && tab)
                    Read(tab + 0x10, &idx);
                BPVR_LOG("who poses the gun: %s entity %p, %u components (animation component index %u)", who, reinterpret_cast<void*>(ent), cn, idx);
                for (unsigned i = 0; i < cn && i < 128; ++i)
                {
                    uintptr_t c = 0, cv = 0;
                    if (!Read(cl + 8 * static_cast<uintptr_t>(i), &c) || !c || !ReadVt(c, &cv))
                        continue;
                    char at[256];
                    holds(c, at, sizeof(at));
                    BPVR_LOG("who poses the gun:   [%u] %p vtable GRB.exe+%llX%s%s", i, reinterpret_cast<void*>(c),
                             cv >= Base() ? static_cast<unsigned long long>(cv - Base()) : 0ull, *at ? "; holds the gun's owner at" : "", at);
                }
            };
            listEntity(gunEnt, "gun");
            const uintptr_t pEnt = playerEnt, pOwner = playerOwner, pComp = g_compHook.object.load(), pGraph = g_graphHook.object.load();
            listEntity(pEnt, "player");
            const std::pair<uintptr_t, const char*> more[] = {{pOwner, "the player's animation owner"}, {pComp, "the player's animation component"},
                                                              {pGraph, "the player's graph"}};
            for (const auto& [obj, name] : more)
            {
                char at[256];
                holds(obj, at, sizeof(at));
                BPVR_LOG("who poses the gun: %s %p %s%s", name, reinterpret_cast<void*>(obj), *at ? "holds the gun's owner at" : "doesn't hold the gun's owner", at);
            }
        }
        else
            BPVR_LOG("gun magazine in the hand: gun %p: animation component %p (owner %p) hooked with the player's component vtable copy", reinterpret_cast<void*>(gunEnt),
                     reinterpret_cast<void*>(comp), reinterpret_cast<void*>(owner));
    }
    g_gunAnimComp.store(why ? 0 : comp);
    {
        // The target is applied after the player's stages either way: the owner and skeleton are kept regardless.
        std::lock_guard<std::mutex> lock(g_gunMag.m);
        const uintptr_t c = why ? 0 : comp;
        if (g_gunMag.comp != c || g_gunMag.owner != owner || g_gunMag.parents.size() != g_gunParents.size())
        {
            g_gunMag.comp = c;
            g_gunMag.owner = owner;
            g_gunMag.parents = g_gunParents;
            g_gunMag.want = false;
        }
    }
    return !why;
}

bool InstallEvalHook(uintptr_t comp, uintptr_t entity, uintptr_t owner)
{
    uintptr_t graph = 0;
    if (!Read(comp + 0xE0, &graph) || !graph)
        return false;
    const bool g = InstallPoints(g_graphHook, graph, 0, "graph");
    InstallPoints(g_compHook, comp, 1, "animation component");
    static uintptr_t loggedOwner = 0;
    const uintptr_t clip = FindClipComponent(entity, owner);
    if (clip)
        InstallPoints(g_clipHook, clip, 2, "clip component");
    InstallGunMagHook(g_gunCachedGun, g_gunCachedOwner, entity, owner); // GUN MAGAZINE IN THE HAND: the gun's, once the player's copy exists
    if (owner != loggedOwner)
    {
        loggedOwner = owner;
        BPVR_LOG("pose edits: clip-sampler component (vtable GRB.exe+4646950, +0x148 = the owner) %s %p", clip ? "found:" : "NOT found on the entity",
                 reinterpret_cast<void*>(clip));
    }
    return g;
}

// Game thread: the head target from stereo (SetHeadLookTarget, declared above ApplyPoseEdits) and the controllers
// (SetHandTargets), in the world.
struct WorldHand
{
    bool valid = false;
    double pos[3] = {};
    float rot[4] = {0, 0, 0, 1};
};
WorldHand g_worldHand[2];
unsigned long long g_handTick = 0;
float g_viewHand[2][3] = {};
bool g_viewHandValid[2] = {};
double g_playerWorld[3] = {}; // (BODY FACES THE HANDS: the capsule's place, set by IkFrame)
float g_frameRotWorld[4] = {0, 0, 0, 1}; // (and the character frame's rotation)
float g_hipsModel[3] = {};               // (the hips in the character frame as last posed)
bool g_haveHips = false;
unsigned long long g_playerWorldTick = 0;

// BODY FACES THE HANDS (kRootFacesCamera 4, experimental; 2026-12-10, user: "an experimental body facing where the body
// adjusts to the center point between the hands"): the world yaw from the head (between the eyes) to the point between
// the two controllers, flat. False when the hands or the eyes are stale or that point is within 8 cm of the head
// (horizontally: hands down at the sides) -- the facing is then held.
bool HandsCenterYaw(float* yaw)
{
    // (2026-12-10) From the BODY, not the eyes (user: looking down "the shoulders still seemed to yaw in the opposite
    // direction of the head" -- the eyes moving left put the hands to their right). The origin = the capsule's place,
    // flat. And (user: hands at the sides of the hips flipped it) the point between the hands is pushed forward along
    // the last facing by how far it is below the eyes past 30 cm (1:1, at most 60 cm), so low hands can't read as behind.
    static float lastYaw = 0.0f;
    static bool haveLast = false;
    const unsigned long long now = GetTickCount64();
    if (!g_worldHand[0].valid || !g_worldHand[1].valid || now - g_handTick > 250 || now - g_eyeTick > 250 || now - g_playerWorldTick > 250)
        return false;
    float fwdYaw = lastYaw;
    if (!haveLast && !HeadYawNow(&fwdYaw))
        fwdYaw = 0.0f;
    const double eyeZ = (g_eyeWorld[0][2] + g_eyeWorld[1][2]) * 0.5;
    const double mid[3] = {(g_worldHand[0].pos[0] + g_worldHand[1].pos[0]) * 0.5, (g_worldHand[0].pos[1] + g_worldHand[1].pos[1]) * 0.5,
                           (g_worldHand[0].pos[2] + g_worldHand[1].pos[2]) * 0.5};
    const double bias = std::fmin(0.6, std::fmax(0.0, (eyeZ - mid[2]) - 0.3));
    // The origin: the hips (as last posed, in the world), else the capsule.
    double origin[2] = {g_playerWorld[0], g_playerWorld[1]};
    if (g_haveHips)
    {
        float hw[3];
        QuatRotate(g_frameRotWorld, g_hipsModel, hw);
        origin[0] += hw[0];
        origin[1] += hw[1];
    }
    const double vx = mid[0] - std::sin(fwdYaw) * bias - origin[0];
    const double vy = mid[1] + std::cos(fwdYaw) * bias - origin[1];
    if (vx * vx + vy * vy < 0.12 * 0.12)
        return false;
    *yaw = static_cast<float>(std::atan2(-vx, vy));
    lastYaw = *yaw;
    haveLast = true;
    return true;
}

// Each frame on the game thread (from ExactHeadPoint): bones, hook, targets. True when the head lock is on (the
// pose read at the callback then holds our head; the neutral learns from the hook's clean copy).
// GUN DRIVE: the game's own local back into the gun's bone at the frame callback (the engine has placed the gun from
// ours by then: live 18:11, the gun's node sat 0.000 m from our bone 460 here), so the next frame's graph and IK start
// from the game's. Only if the bone still holds our write (re-animated = the game's already). Holds g_ikMutex.
void RestoreGunBone(IkShared& s)
{
    if (s.gunSavedBone < 0)
        return;
    const int b = s.gunSavedBone;
    s.gunSavedBone = -1;
    uintptr_t pose = 0;
    PoseHeader h;
    float cur[8];
    if (!s.owner || !Read(s.owner + 0x1F8, &pose) || !ReadExactPose(pose, &h) || b >= h.count ||
        !ReadBytes(h.bones + 0x20 * static_cast<uintptr_t>(b), cur, sizeof(cur)))
        return;
    float d = 0.0f;
    for (int k = 0; k < 8; ++k)
        d += std::fabs(cur[k] - s.gunWritten[k]);
    if (d < 1e-5f)
        WriteBytes(h.bones + 0x20 * static_cast<uintptr_t>(b), s.gunSaved, sizeof(s.gunSaved));
}


bool IkFrame(uintptr_t comp, uintptr_t entity, uintptr_t owner, const ExactPose& e, const PoseHeader& frame, const double player[3])
{
    memcpy(g_playerWorld, player, sizeof(g_playerWorld));
    memcpy(g_frameRotWorld, frame.rot, sizeof(g_frameRotWorld));
    g_playerWorldTick = GetTickCount64();
    const bool headOn = settings::HeadFollowsHeadsetOn(), armsOn = settings::kArmIk, weaponOn = settings::kWeaponToController;
    const bool meshList = settings::ConsumeMeshListButton();
    if (!headOn && !armsOn && !weaponOn && !settings::kAnimationOff && !BodyEditsOn() && !meshList && !settings::kHeadBoneView) // (HEAD BONE BODY IK needs the bones)
    {
        std::lock_guard<std::mutex> lock(g_ikMutex);
        g_ik.headOn = g_ik.armsOn = g_ik.weaponOn = false; // the hook still puts the gun's own socket back
        RestoreGunBone(g_ik); // the game's gun bone back (GUN DRIVE)
        return false;
    }
    const int n = e.count;
    {
        std::lock_guard<std::mutex> lock(g_ikMutex);
        IkShared& s = g_ik;
        if (s.owner != owner || static_cast<int>(s.parents.size()) != n)
        {
            s = IkShared{};
            s.owner = owner;
            s.parents = e.parents;
            {
                // Descendant counts (skeleton record word 1), for mirroring whole subtrees.
                uintptr_t pose = 0, skel = 0, recs = 0;
                std::vector<uint16_t> rec(static_cast<size_t>(n) * 8);
                if (Read(owner + 0x1F8, &pose) && Read(pose + 0x240, &skel) && skel && Read(skel + 0x70, &recs) && recs &&
                    ReadBytes(recs, rec.data(), rec.size() * sizeof(uint16_t)))
                {
                    s.desc.resize(n);
                    s.boneHash.resize(n);
                    for (int i = 0; i < n; ++i)
                    {
                        s.desc[i] = rec[8 * static_cast<size_t>(i) + 1];
                        // The bone's hash (words 6-7; live: bone 509's 0x48674E6D = the slung gun link's +0x20).
                        s.boneHash[i] = rec[8 * static_cast<size_t>(i) + 6] | (static_cast<uint32_t>(rec[8 * static_cast<size_t>(i) + 7]) << 16);
                    }
                    // SKELETON CHANGE (2026-12-02, live 10:20: NVGs put on in the menu grew the skeleton 588 -> 596, eight
                    // bones under the head, every later index +8): the names below must come from THIS skeleton's
                    // records -- BoneByName read the old ones (right arm 373 instead of 381: "shoulders 76 / 159", the
                    // right hand lost, the gun's in-hand bone 460 -> 468 so the gun drive stopped).
                    g_records = rec;
                }
            }
            // The game's in-hand weapon bone by its hash (the gun link's +0x20 when drawn), not by index.
            s.gunInHandBone = -1;
            for (int i = 0; i < static_cast<int>(s.boneHash.size()); ++i)
                if (s.boneHash[i] == kGunInHandHash)
                    s.gunInHandBone = i;
            s.head = BoneByName("Head", n);
            s.neck = s.head >= 0 && s.head < n && e.parents[s.head] != 0xFFFF ? e.parents[s.head] : -1;
            s.prop = BoneByName("Prop_RightHand", n);
            s.propLeft = BoneByName("Prop_LeftHand", n);
            const char* names[2][3] = {{"LeftArm", "LeftForeArm", "LeftHand"}, {"RightArm", "RightForeArm", "RightHand"}};
            for (int side = 0; side < 2; ++side)
            {
                s.arm[side] = BoneByName(names[side][0], n);
                s.fore[side] = BoneByName(names[side][1], n);
                s.hand[side] = BoneByName(names[side][2], n);
            }
            s.spine2 = BoneByName("Spine2", n);

            s.holsterChest = BoneByName("Holster_Chest", n);
            s.foot[0] = BoneByName("LeftFoot", n);
            s.foot[1] = BoneByName("RightFoot", n);
            s.toe[0] = BoneByName("LeftToeBase", n);
            s.toe[1] = BoneByName("RightToeBase", n);
            s.upLeg[0] = BoneByName("LeftUpLeg", n);
            s.upLeg[1] = BoneByName("RightUpLeg", n);
            s.leg[0] = BoneByName("LeftLeg", n);
            s.leg[1] = BoneByName("RightLeg", n);
            BPVR_LOG("manual reload: Spine2 %d, Holster_Chest %d, feet %d / %d, toes %d / %d", s.spine2, s.holsterChest, s.foot[0],
                     s.foot[1], s.toe[0], s.toe[1]);
            BPVR_LOG("pose edits: owner %p, %d bones, Head %d (neck %d); left arm %d / %d / %d, right arm %d / %d / %d; Prop_RightHand %d, the "
                     "game's in-hand weapon bone %d",
                     reinterpret_cast<void*>(owner), n, s.head, s.neck, s.arm[0], s.fore[0], s.hand[0], s.arm[1], s.fore[1], s.hand[1], s.prop,
                     s.gunInHandBone);
            BuildBodyParts(s, n);
            // THE HAT (2026-12-02, user: "What bone is the hat mesh attached to?"): the headgear entity hung from the bone
            // with hash A8D41082 in the 2026-11-28 mesh list (bone 358 then); its index, parent chain and body part now.
            for (int i = 0; i < static_cast<int>(s.boneHash.size()); ++i)
                if (s.boneHash[i] == 0xA8D41082u)
                {
                    char chain[160] = "";
                    size_t used = 0;
                    for (int c = s.parents[i] == 0xFFFF ? -1 : s.parents[i], k = 0; c >= 0 && c < n && k < 12 && used < sizeof(chain); ++k)
                    {
                        used += snprintf(chain + used, sizeof(chain) - used, " %d", c);
                        c = s.parents[c] == 0xFFFF ? -1 : s.parents[c];
                    }
                    BPVR_LOG("the hat's bone (hash A8D41082): %d, body part %d; its parents:%s (neck %d, head %d)", i,
                             i < static_cast<int>(s.part.size()) ? s.part[i] : -1, chain, s.neck, s.head);
                }
            ComputeHandBase(s, n);
        }
    }
    static uintptr_t hookedComp = 0;
    const bool hooked = InstallEvalHook(comp, entity, owner);
    if (hooked != (hookedComp == comp))
        hookedComp = hooked ? comp : 0;
    const unsigned long long now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_ikMutex);
    IkShared& s = g_ik;
    const bool clean = s.cleanTick && now - s.cleanTick < 250;
    // HAND BONES (user: "I need a bone selection for the hands"): the IK's end bone per side from the dashboard (-1 =
    // LeftHand / RightHand by name); the chain is it, its parent, its grandparent. The notes name them.
    static int ikChecked[2] = {}, ikHeld[2] = {};
    for (int side = 0; side < 2; ++side)
    {
        int hand = settings::kIkHandBone[side];
        if (hand < 0 || hand >= n)
            hand = BoneByName(side ? "RightHand" : "LeftHand", n);
        const int fore = hand >= 0 && e.parents[hand] != 0xFFFF ? e.parents[hand] : -1;
        const int arm = fore >= 0 && e.parents[fore] != 0xFFFF ? e.parents[fore] : -1;
        if (hand != s.hand[side] || fore != s.fore[side] || arm != s.arm[side])
        {
            s.hand[side] = hand;
            s.fore[side] = fore;
            s.arm[side] = arm;
            s.haveWrittenFore[side] = false;
        }
        auto nm = [](int b) {
            const char* x = b >= 0 ? BoneName(b) : "";
            return *x ? x : "?";
        };
        snprintf(settings::gIkHandNote[side], sizeof(settings::gIkHandNote[side]), "%d %s < %d %s < %d %s", hand, nm(hand), fore, nm(fore), arm,
                 nm(arm));
        // Is our forearm still in the pose at this callback? (Not = something after the graph rewrote the arm.)
        uintptr_t pose = 0;
        PoseHeader ph;
        float cur[4];
        if (s.armsOn && s.haveWrittenFore[side] && fore >= 0 && Read(owner + 0x1F8, &pose) && ReadExactPose(pose, &ph) &&
            ReadBytes(ph.bones + 0x20 * static_cast<uintptr_t>(fore) + 0x10, cur, sizeof(cur)))
        {
            ++ikChecked[side];
            if (std::fabs(cur[0] - s.writtenFore[side][0]) + std::fabs(cur[1] - s.writtenFore[side][1]) +
                    std::fabs(cur[2] - s.writtenFore[side][2]) + std::fabs(cur[3] - s.writtenFore[side][3]) < 1e-4f)
                ++ikHeld[side];
        }
    }
    // HEAD: the neutral from the animation's own head (the hook's clean copy), rel from the view.
    s.headOn = headOn && hooked;
    if (s.headOn && clean && s.head >= 0)
    {
        UpdateHeadTurnQ(owner, -1, s.head, s.cleanHead, s.cleanHeadZ, frame, player, true, false);
        s.haveNeutral = g_turn.haveNeutral;
        memcpy(s.neutral, g_turn.neutral, sizeof(s.neutral));
        if (settings::kHeadBaseFromBindPose && s.haveRefHead && g_turn.haveNeutral) // HEAD BASE: not the idle's nod
        {
            // Live 14:19: the reference pose's head +Y points to the model's +X (0.98, 0, -0.21) -- the head came out
            // turned 90 deg right. So the base is turned about the model's up by the whole quarter turns between its
            // forward and the animated head's (the neutral at the recenter): a convention offset, no idle in it.
            const float fwd[3] = {0.0f, 1.0f, 0.0f};
            float fb[3], fa[3];
            QuatRotate(s.refHead, fwd, fb);
            QuatRotate(g_turn.neutral, fwd, fa);
            const float diff = std::atan2(fa[1], fa[0]) - std::atan2(fb[1], fb[0]);
            const float snap = std::round(diff / 1.5707963f) * 1.5707963f;
            const float rz[4] = {0.0f, 0.0f, std::sin(0.5f * snap), std::cos(0.5f * snap)};
            QuatMul(rz, s.refHead, s.neutral);
            NormalizeQuat(s.neutral);
            s.haveNeutral = true;
            static float loggedSnap = 999.0f;
            if (snap != loggedSnap)
            {
                loggedSnap = snap;
                BPVR_LOG("head base: the reference head turned %.0f deg about the model's up (the animated head was %.1f deg from it)",
                         snap * 57.29578f, diff * 57.29578f);
            }
        }
        s.animShare = settings::ViewAnchorOn() ? 0.0f : settings::kHeadRotationStrength; // (VIEW ANCHOR: none) // with the head lock: how much animation stays on the head (user)
        if (g_headTargetTick && now - g_headTargetTick < 250)
        {
            float bInv[4], rel[4];
            QConj(frame.rot, bInv);
            QuatMul(bInv, g_headTarget, rel);
            NormalizeQuat(rel);
            if (rel[3] < 0.0f)
                for (float& v : rel)
                    v = -v;
            // (The head turn limit -- from the body's facing -- was removed 2026-12-06, user: "not needed in any mode".)
            memcpy(s.headRel, rel, sizeof(rel));
        }
    }
    // HANDS: the controllers in the character's frame (HAND ROTATION below).
    s.armsOn = armsOn && hooked;
    const bool handsFresh = g_handTick && now - g_handTick < 250;
    for (int side = 0; side < 2; ++side)
    {
        IkHand& t = s.target[side];
        t.valid = false;
        g_viewHandValid[side] = false;
        if (!handsFresh || !g_worldHand[side].valid)
            continue;
        float bInv[4], rel[3], cpos[3], crot[4];
        QConj(frame.rot, bInv);
        for (int k = 0; k < 3; ++k)
            rel[k] = static_cast<float>(g_worldHand[side].pos[k] - player[k]);
        QuatRotate(bInv, rel, cpos);
        QuatMul(bInv, g_worldHand[side].rot, crot);
        NormalizeQuat(crot);
        // HAND ROTATION (2026-11-29, user: "Yes, fixed mapping"): a fixed controller -> hand rotation, the hand's
        // pitch / yaw / roll settings about the controller's own axes, the same every launch (MOHW / AvP). It replaced
        // Calibrate hands (conj(controller) * the animated hand at the press: different at every press and launch).
        memcpy(t.pos, cpos, sizeof(t.pos));
        {
            // GRAB POINT (2026-12-12, user: grips "only use the position of the controller, not the ik itself"; then: "the
            // wrist of the controller, not the mesh, so the halfway is always halfway the length of the controller"): the
            // midpoint of the controller itself -- halfway from its render model's "base" (its bottom end) to its "tip"
            // (vr::ControllerBase / ControllerTip; OpenVR x right / y up / z back -> ours x right / y forward / z up) --
            // plus the adjustment, in the controller's axes. The hand offsets (the wrist target, only where the hand is
            // drawn) don't move it. A model without a "base": halfway from the wrist target to the tip, as before; without
            // a tip either: 7 cm back from the tracking origin.
            const float sgn = side ? 1.0f : -1.0f;
            float wrist[3];
            WristInController(side, wrist); // (the wrist target stereo placed: the controller's base, or the hand offsets)
            (void)sgn;
            auto toOurs = [](const float v[3], float o[3]) {
                o[0] = v[0];
                o[1] = -v[2];
                o[2] = v[1];
            };
            float tipVr[3], baseVr[3], mid[3] = {0.0f, -0.07f, 0.0f}; // (the controller's frame, from its origin)
            if (vr::ControllerTip(side, tipVr))
            {
                float tip[3], base[3];
                toOurs(tipVr, tip);
                if (vr::ControllerBase(side, baseVr))
                    toOurs(baseVr, base);
                else
                    memcpy(base, wrist, sizeof(base));
                for (int k = 0; k < 3; ++k)
                    mid[k] = 0.5f * (tip[k] + base[k]);
            }
            // cpos is the wrist target = the controller's origin + wrist (controller axes): back to the origin, then out.
            const float local[3] = {mid[0] - wrist[0], mid[1] - wrist[1] + settings::kGrabForwardCm * 0.01f, mid[2] - wrist[2] + settings::kGrabUpCm * 0.01f};
            float d[3];
            QuatRotate(crot, local, d);
            for (int k = 0; k < 3; ++k)
                t.grab[k] = cpos[k] + d[k];
        }
        t.rotValid = true;
        float hr[4];
        QEuler(settings::kHandPitchDeg[side], settings::kHandYawDeg[side], settings::kHandRollDeg[side], hr);
        {
            // HAND BASE: the hand lined up with the controller first, then the settings about the controller's axes.
            float ch[4];
            QuatMul(crot, hr, ch);
            if (s.haveHandBase[side])
                QuatMul(ch, s.handBase[side], t.rot);
            else
                memcpy(t.rot, ch, sizeof(ch));
        }
        NormalizeQuat(t.rot);
        t.valid = true;
        memcpy(g_viewHand[side], t.pos, sizeof(g_viewHand[side]));
        g_viewHandValid[side] = true;
    }
    // GUN DRIVE on (Weapon to controller). (The no-arm-IK weapon socket target that was built here went 2026-12-03.)
    s.weaponOn = weaponOn && hooked && s.prop >= 0;
    const int wside = settings::kLeftHanded ? 0 : 1;
    // THE GUN (above ApplyPoseEdits): the weapon entity and the bone its attachment hangs from, read every frame (the
    // link changes when the gun is drawn or slung) and logged on every change.
    s.entity = entity;
    memcpy(s.frameRot, frame.rot, sizeof(s.frameRot));
    // BONE MOTION LOG: the player's movement this frame against the GAME CAMERA's yaw (+x right, +y forward): speed and
    // sector (still under 0.2 m/s; over 1 m/s: forward within 30 deg, left / right 60-120 deg, back past 150 deg).
    // (08:28 build: against the character's own facing -- live 08:47 every moving frame was "forward": outside ADS
    // the capsule turns to face the way it moves.) Also the capsule's yaw against the camera.
    {
        static double lastPos[3] = {};
        static std::chrono::steady_clock::time_point lastAt;
        static bool haveLast = false;
        const auto tnow = std::chrono::steady_clock::now();
        int sector = -1;
        float speed = 0.0f;
        // The camera's yaw (stereo.cpp SetCameraYaw), else the capsule's own.
        const float fwd[3] = {0.0f, 1.0f, 0.0f};
        float cf[3];
        QuatRotate(frame.rot, fwd, cf);
        const float capsuleYaw = std::atan2(-cf[0], cf[1]);
        const bool haveCam = GetTickCount64() - g_cameraYawTick.load(std::memory_order_relaxed) < 250;
        const float camYaw = haveCam ? g_cameraYaw.load(std::memory_order_relaxed) : capsuleYaw;
        s.capsuleYawRel = std::remainder(capsuleYaw - camYaw, 6.2831853f) * 57.29578f;
        s.capsuleYawRelValid = haveCam;
        if (haveLast)
        {
            const double dt = std::chrono::duration<double>(tnow - lastAt).count();
            if (dt > 0.001 && dt < 0.25)
            {
                const float w[3] = {static_cast<float>((player[0] - lastPos[0]) / dt), static_cast<float>((player[1] - lastPos[1]) / dt), 0.0f};
                const float inv[4] = {0.0f, 0.0f, std::sin(-0.5f * camYaw), std::cos(-0.5f * camYaw)};
                float v[3];
                QuatRotate(inv, w, v);
                speed = std::sqrt(v[0] * v[0] + v[1] * v[1]);
                const float dir = std::atan2(-v[0], v[1]) * 57.29578f; // + = left
                if (speed < 0.2f)
                    sector = 0;
                else if (speed > 1.0f)
                    sector = std::fabs(dir) < 30.0f ? 1 : (dir > 60.0f && dir < 120.0f) ? 2 : (dir < -60.0f && dir > -120.0f) ? 3 : std::fabs(dir) > 150.0f ? 4 : -1;
            }
        }
        memcpy(lastPos, player, sizeof(lastPos));
        lastAt = tnow;
        haveLast = true;
        s.moveSpeed = speed;
        if (speed > 0.5f) // (the 1 s move speed log: the measured speed while moving)
        {
            g_msSpeedSum.store(g_msSpeedSum.load(std::memory_order_relaxed) + speed, std::memory_order_relaxed);
            g_msSpeedN.fetch_add(1, std::memory_order_relaxed);
            if (speed > g_msSpeedTop.load(std::memory_order_relaxed))
                g_msSpeedTop.store(speed, std::memory_order_relaxed);
        }
        s.moveSector = sector;
    }
    GunPath gun;
    const bool haveGun = FindGun(entity, &gun);
    // ALTERNATING EYE IN VEHICLES (2026-12-10, user: "find where a vehicle ... becomes our controlled mesh, or something
    // more reliable" than the weapon going away). Boarding attaches the player's entity to the vehicle: its attachment
    // link [entity+0x10] (FUNCTION_MAP "Attachment link": +0x08 type, 1 = to an entity, handle +0x10; 2 = to a bone,
    // parent handle +0x18; the gun is type 2 to the owner) gets a parent. On foot the player's link only holds its own
    // transform block. In a vehicle = a type 1 / 2 link whose parent isn't the player itself, for 0.1 s; out = 0.5 s
    // without. Every change of the link's type / parent is logged (with whether a weapon is current, for comparison).
    {
        uintptr_t link = 0, parent = 0;
        int type = 0;
        if (Read(entity + 0x10, &link) && link > 0x10000 && Read(link + 0x08, &type) && (type == 1 || type == 2))
            parent = ResolveHandle(link + (type == 1 ? 0x10 : 0x18));
        // HELICOPTERS ONLY (2026-12-10, user: "Trace for helicopters only"): the game's Steam Input action set. The input
        // object [GRB.exe+59651C8] (made by GRB.exe+1CA590, init GRB.exe+1D4A90) keeps the current set at +0x9F0, written
        // by SetActionSet GRB.exe+1E28A0 (which also activates it in Steam Input). Sets (names at +0xEB8 + 8 * n, from
        // GRB.exe+1D4F60): 0 Empty, 1 OnFoot, 2 FastTuning, 3 Binoculars, 4 VehiclePassenger, 5 Vehicle, 6 Helicopter,
        // 7 Airplane, 8 Drone, 9 SquadTactics, 10 (start / menus), 11 PopUp. Driving a ground vehicle (5) or riding (4) keeps
        // two-view; everything else attached (helicopter, airplane, or a set that never updates)
        // gets alternating eye.
        // (2026-12-10 evening, fixed: live, [GRB.exe+59651C8] +0x9F0 never read -- that object is 0x338 bytes. Its +0x2E0 is
        // the Steam Input manager (vtable GRB.exe+456E7A0, 0xA00 bytes, made in GRB.exe+1D4A90 with +0x9F0 = 10), which
        // SetActionSet (GRB.exe+1E28A0, via GRB.exe+1E2880 taking the 0x338 object) writes, devices or not.)
        int actionSet = -1;
        {
            uintptr_t input = 0, mgr = 0;
            int v = -1;
            if (Read(Base() + 0x59651C8, &input) && input > 0x10000 && Read(input + 0x2E0, &mgr) && mgr > 0x10000 && Read(mgr + 0x9F0, &v) && v >= 0 &&
                v < 16)
                actionSet = v;
        }
        static int lastSet = -2;
        if (actionSet != lastSet)
        {
            static const char* const kSetNames[12] = {"Empty", "OnFoot", "FastTuning", "Binoculars", "VehiclePassenger", "Vehicle",
                                                      "Helicopter", "Airplane", "Drone", "SquadTactics", "start/menus", "PopUp"};
            static int setLogs = 0;
            if (setLogs++ < 80)
                BPVR_LOG("vehicle check: the game's input action set %d (%s)", actionSet,
                         actionSet >= 0 && actionSet < 12 ? kSetNames[actionSet] : "unread");
            lastSet = actionSet;
        }
        const bool attached = parent && parent != entity && parent != owner;
        // (HELICOPTERS ONLY: not driving a ground vehicle (5), not a passenger (4) -- user: "I accidentally boarded as passenger
        // first and had no crash")
        // (DRONE, user: "assume drone is aer only as well to be safe": the drone set (8) on its own, attached or not.)
        // (2026-12-10 night: ALL VEHICLES again -- user: a dirt bike crashed in two-view at the same game address as the
        // helicopter (GRB.exe+0x2597C2), about 1.5 min in, no NVG. Ground vehicles and passenger seats only crash later.)
        const bool aerVehicle = attached || actionSet == 8;
        // VEHICLES (vehicle.cpp): the vehicle's key once per seat, and the state every frame. Boarding / leaving open a 6 s
        // animation input recording (what the game's graph gets then: the hand-off's states).
        {
            static uintptr_t keySeat = 0;
            static unsigned long long vehKey = 0;
            if (attached && parent != keySeat)
            {
                keySeat = parent;
                vehKey = VehicleKey(parent);
            }
            static bool wasAttached = false;
            if (attached != wasAttached)
            {
                static int windows = 0;
                if (windows++ < 12)
                    SigOpenWindow(attached ? "boarding" : "leaving the seat", 6000);
                wasAttached = attached;
            }
            if (!attached)
                keySeat = 0;
            vehicle::Frame(attached, attached ? parent : 0, actionSet, attached ? vehKey : 0);
        }
        // RECORD ANIMATION INPUTS (the dashboard's Diagnostics button): 10 s of every graph input that changes.
        // COVER WATCH (2026-12-11; user found a rock that auto-covers -- facing left of it also swaps the shoulder): the
        // recording window also guard-watches the character animation driver's +0x654, which the cover entry sets to 2
        // (graph variable 0x6C7B0D3C = 2) through the setter GRB.exe+2A1E0C0 (22 callers). Each distinct caller is
        // logged with the value and its stack: the one writing 2 is the gameplay code that decided on cover.
        {
            static unsigned long long coverUntil = 0;
            if (settings::ConsumeRecordInputsButton())
            {
                BPVR_LOG("animation inputs: recording 10 s (dashboard button)");
                SigOpenWindow("recording", 10000);
                // (2026-12-11, second build: the shoulder side flag when it's known -- the automatic swap going into cover
                // is what to find; the driver's +0x654 otherwise. User: "We do stop the automatic switches".)
                const uintptr_t side = g_sideAddr.load();
                if ((side || g_msDriver) && !nvgsearch::g_wActive.load())
                {
                    nvgsearch::g_armWhere = side ? "shoulder side flag (cover)" : "animation driver +0x654 (cover)";
                    nvgsearch::g_armBase = side ? side - 0x80 : g_msDriver;
                    const uintptr_t at = side ? side : g_msDriver + 0x654;
                    const bool ok = nvgsearch::WatchStart(at, at + 4);
                    BPVR_LOG("cover watch: %s %p %s", nvgsearch::g_armWhere.c_str(), reinterpret_cast<void*>(at), ok ? "guarded for 10 s" : "NOT guarded");
                    if (ok)
                        coverUntil = GetTickCount64() + 10000;
                }
                else
                    BPVR_LOG("cover watch: %s", (side || g_msDriver) ? "another watch is running" : "nothing known to watch yet");
            }
            if (coverUntil && GetTickCount64() >= coverUntil)
            {
                coverUntil = 0;
                nvgsearch::WatchStop();
                nvgsearch::WatchReport();
            }
        }
        static int lastType = -1;
        static uintptr_t lastParent = ~uintptr_t{0};
        static int linkLogs = 0;
        if ((type != lastType || parent != lastParent) && linkLogs++ < 60)
        {
            uintptr_t pvt = 0;
            if (parent)
                Read(parent, &pvt);
            BPVR_LOG("vehicle check: player link %p type %d, parent %p (vtable %s+%llX)%s; weapon %s", reinterpret_cast<void*>(link), type,
                     reinterpret_cast<void*>(parent), pvt >= Base() && pvt < Base() + 0x8000000 ? "GRB.exe" : "?",
                     static_cast<unsigned long long>(pvt >= Base() ? pvt - Base() : pvt), attached ? " -> attached (in a vehicle)" : "",
                     haveGun ? "current" : "none");
        }
        lastType = type;
        lastParent = parent;
        static unsigned long long since = 0;
        const unsigned long long nowV = GetTickCount64();
        if (aerVehicle != settings::gInVehicle)
        {
            if (!since)
                since = nowV;
            if (nowV - since >= (aerVehicle ? 100ull : 500ull)) // (on after 0.1 s; every vehicle now)
            {
                settings::gInVehicle = aerVehicle;
                since = 0;
                BPVR_LOG("vehicle: %s (input set %d): %s", aerVehicle ? (actionSet == 8 ? "flying the drone" : "in a vehicle") : "left (no parent)", actionSet,
                         !settings::kAerInVehicles || settings::kAlternatingEye ? "rendering unchanged"
                                                                                : (aerVehicle ? "alternating eye on" : "alternating eye back off"));
            }
        }
        else
            since = 0;
    }
    int gunType = 0, gunMode = 0;
    short gunLinkBone = -1;
    uintptr_t gunParent = 0;
    if (haveGun && gun.link)
    {
        Read(gun.link + 0x08, &gunType);
        Read(gun.link + 0x24, &gunLinkBone);
        Read(gun.link + 0x38, &gunMode);
        Read(gun.link + 0x20, &s.gunGameHash); // the bone's hash (for the mesh list's search)
        gunParent = ResolveHandle(gun.link + (gunType == 1 ? 0x10 : 0x18));
        if (gunType == 2 && gunParent == owner)
            Read(gun.link + 0x18, &s.ownerHandle); // the handle every attachment to the owner points at (MESH LIST)
    }
    // GUN DRIVE (above ApplyPoseEdits, THE GUN). History: 18:11 (2026-11-28) moving the gun's bone (460) at every edit
    // point made the gun follow, but the game's IK / aim layers saw our bone (460 isn't re-animated, so it also carried
    // into the next frame) and the mesh jerked; 21:47 - 08:07 re-pointing the attachment link (and its cached record)
    // didn't move the gun at all. Now: while the game holds the gun on its in-hand weapon bone (hash 0x08B4DDD5),
    // that bone gets Prop_RightHand (or the grip's hand) * our offset ONLY after the last animation stage (component
    // +0x168, point 6) -- the engine places the gun from the pose after it -- and the game's own local is put back at
    // the frame callback (below), so the next frame's graph and IK never see ours.
    const short gunGameBone = gunLinkBone;
    {
        // GUN GRIP: with "Hold the gun by its grip", the gun's wb-HandRight goes onto the weapon hand's IK bone.
        Xf grip;
        s.gunGripValid = settings::kGunUseGrip && haveGun && GunBoneInGunFrame(gun.ent, kHashHandRight, &grip, nullptr);
        if (s.gunGripValid)
        {
            memcpy(s.gunGrip, grip.p, sizeof(grip.p));
            memcpy(s.gunGrip + 3, grip.q, sizeof(grip.q));
        }
        // TWO-HANDED GRIP (2026-12-02, from MOHW VR's vr_hands.cpp OnBarrel / AimAtOffHand). The off hand's grip, pressed
        // with that hand near the barrel line (TwoHandReach along it from the weapon hand's grip, within TwoHandGrabRadius
        // of it), holds the gun with both hands until released: the gun turns about its grip so its own wb-HandLeft
        // points at the off hand (no per-weapon offset: the gun's skeleton says where the support hand goes), and the
        // off hand's arm IK goes onto wb-HandLeft. A pistol (wb-HandLeft within 12 cm of wb-HandRight: the support
        // hand cups the grip) keeps the weapon hand's aim; only the off hand goes onto the gun (MOHW's PISTOLS rule).
        {
            Xf hl;
            s.gunHandLeftValid = s.gunGripValid && GunBoneInGunFrame(gun.ent, kHashHandLeft, &hl, nullptr);
            if (s.gunHandLeftValid)
            {
                memcpy(s.gunHandLeft, hl.p, sizeof(hl.p));
                memcpy(s.gunHandLeft + 3, hl.q, sizeof(hl.q));
            }
            s.weaponSide = wside;
            const int off = 1 - wside;
            static bool gripWas = false;
            const bool grip = vrinput::GripDown(off);
            const bool usable = settings::kTwoHandedGrip && (settings::FirstPersonFeatures() || settings::kHeadBoneView) && s.gunHandLeftValid && s.gunRootValid &&
                                s.target[off].valid && s.target[wside].valid && s.gunDriveBone >= 0;
            // MANUAL RELOAD: the magazine first; while it has the off hand the two-handed grip doesn't take the press.
            const bool magBusy = ManualReloadFrame(s, haveGun && GunInHand(s, gunLinkBone) ? gun.ent : 0, off, grip, grip && !gripWas);
            if (magBusy && s.twoHanded)
            {
                s.twoHanded = false;
                BPVR_LOG("two-handed grip: off (the hand took the magazine)");
            }
            // WEAPON PROFILES: the secondary grip box on wb-HandLeft (gun frame) as the gun is placed now, in the gun's
            // frame (the grip, and the slots view); and the weapon's profile when the weapon changes.
            if (s.gunHandLeftValid && s.gunRootValid)
            {
                const Xf root = XfOf(s.gunRoot, s.gunRoot + 3);
                float base[3];
                QuatRotate(root.q, s.gunHandLeft, base);
                for (int k = 0; k < 3; ++k)
                    base[k] += root.p[k];
                GunBoxCentre(base, root.q, settings::kGripBoxOffCm, s.gunBoxCenter[1]);
                memcpy(s.gunBoxQ[1], root.q, sizeof(s.gunBoxQ[1]));
                s.gunBoxTick[1] = GetTickCount64();
            }
            {
                static uintptr_t lastGun = 0;
                static unsigned lastKey = 0;
                if (gun.ent != lastGun || !lastKey)
                {
                    const unsigned key = GunSkeletonKey();
                    if (key && key != lastKey)
                    {
                        lastKey = key;
                        settings::SetActiveWeapon(key);
                    }
                    lastGun = key ? gun.ent : 0;
                }
            }
            if (grip && !gripWas && usable && !magBusy)
            {
                // WEAPON PROFILES: the off hand inside the secondary grip box (it replaced the barrel line's radius / reach).
                const bool onBarrel = InGunBox(s.gunBoxCenter[1], s.gunBoxQ[1], settings::kGripBoxSizeCm, s.target[off].grab);
                s.twoHanded = onBarrel;
                float d[3];
                for (int k = 0; k < 3; ++k)
                    d[k] = s.target[off].grab[k] - s.gunBoxCenter[1][k];
                BPVR_LOG("two-handed grip: %s (%s hand %.1f cm from the grip box's centre)", onBarrel ? "ON" : "not in the grip box",
                         off ? "right" : "left", std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) * 100.0f);
            }
            else if ((!grip || !usable) && s.twoHanded)
            {
                s.twoHanded = false;
                BPVR_LOG("two-handed grip: off (%s)", !grip ? "grip released" : "gun or tracking lost");
            }
            gripWas = grip;
        }
        // (2026-12-02: by name / hash, not the old index settings 400 / 460 -- gear such as NVGs shifts the indices.)
        const int want = s.gunGripValid ? s.hand[wside] : s.prop;
        const bool onBody = haveGun && gun.link && gunType == 2 && gunParent == owner && gunLinkBone >= 0 && gunLinkBone < n;
        const bool drive = s.weaponOn && onBody && want >= 0 && want < n && want != gunLinkBone && GunInHand(s, gunLinkBone);
        if (s.gunDriveBone != (drive ? gunLinkBone : -1))
            BPVR_LOG("gun drive: %s", drive ? "the gun's bone follows the attach bone" : "off (the game's own placement)");
        s.gunDriveBone = drive ? gunLinkBone : -1;
        s.gunAttach = want;
        s.gunOffPos[0] = settings::kGunOffsetCm[0] * 0.01f;
        s.gunOffPos[1] = settings::kGunOffsetCm[1] * 0.01f;
        s.gunOffPos[2] = settings::kGunOffsetCm[2] * 0.01f;
        QEuler(settings::kGunRotDeg[0], settings::kGunRotDeg[2], settings::kGunRotDeg[1], s.gunOffRot); // about X, Z, Y
    }
    heathunt::g_gun = haveGun ? gun.ent : uintptr_t{0}; // (HEAT HUNT compare: the gun's mesh pieces)
    if (meshList)
    {
        const std::array<double, 3> p = {player[0], player[1], player[2]};
        std::thread(MeshListThread, entity, owner, s.ownerHandle, p, n, haveGun ? gun.ent : uintptr_t{0}, s.gunGameHash, gun.link, gunGameBone).detach();
        BPVR_LOG("mesh list: writing bpvr_meshes.txt (scanning for what hangs on the body)");
    }
    {
        static uintptr_t lastNode = 1, lastLink = 1, lastParent = 1;
        static int lastType = -1, lastBone = -2, gunLogs = 0;
        if (gun.node != lastNode || gun.link != lastLink || gunParent != lastParent || gunType != lastType || gunGameBone != lastBone)
        {
            const bool newGun = gun.node != lastNode;
            lastNode = gun.node;
            lastLink = gun.link;
            lastParent = gunParent;
            lastType = gunType;
            lastBone = gunGameBone;
            if (gunLogs++ < 40) // a flickering lookup can't flood the log
            {
                if (!haveGun)
                    BPVR_LOG("gun: no current weapon found (the weapon component's item / entity)");
                else if (!gun.link)
                    BPVR_LOG("gun: item %p, entity %p: no attachment link (its own transform)", reinterpret_cast<void*>(gun.item),
                             reinterpret_cast<void*>(gun.ent));
                else
                {
                    const char* name = gunGameBone >= 0 && gunGameBone < n ? BoneName(gunGameBone) : "";
                    const int parentBone = gunGameBone >= 0 && gunGameBone < n && e.parents[gunGameBone] != 0xFFFF ? e.parents[gunGameBone] : -1;
                    int id = 0;
                    Read(gun.link + 0x20, &id);
                    BPVR_LOG("gun: item %p, entity %p, link %p: attachment type %d (1 entity, 2 bone), parent %p%s, bone %d %s (parent %d), +0x20 = "
                             "%08X, compose mode %d",
                             reinterpret_cast<void*>(gun.item), reinterpret_cast<void*>(gun.ent), reinterpret_cast<void*>(gun.link), gunType,
                             reinterpret_cast<void*>(gunParent),
                             gunParent == owner ? " = the owner" : gunParent == entity ? " = the player entity" : gunParent == comp ? " = the animation component" : "",
                             gunGameBone, *name ? name : "?", parentBone, static_cast<unsigned>(id), gunMode);
                    if (newGun)
                    {
                        LogQwords("gun attachment link", gun.link, 0xA0 / 8);
                        DumpGunSkeleton(gun.ent, gun.item); // GUN BONES: for a grip bone
                    }
                }
            }
        }
    }
    s.gunNode = haveGun ? gun.node : 0;
    // The bone the gun hangs from (the game's; driven by GUN DRIVE above) and the dashboard note.
    const int gunNowBone = haveGun && gunType == 2 && gunParent == owner ? gunGameBone : -1;
    {
        char what[72];
        if (!haveGun)
            snprintf(what, sizeof(what), "no gun found");
        else if (gunNowBone < 0)
            snprintf(what, sizeof(what), "gun not on a bone of the body");
        else if (s.gunDriveBone >= 0)
            snprintf(what, sizeof(what), "game's bone %d follows bone %d", gunGameBone, s.gunAttach);
        else
            snprintf(what, sizeof(what), "on the game's bone %d", gunGameBone);
        snprintf(settings::gWeaponNote, sizeof(settings::gWeaponNote), "%s", what);
    }
    // At this callback (after every stage): is our gun socket still there, and how far are the bones from the
    // controllers? (Average over the log period.)
    static int measured = 0, gunChecked = 0, gunHeld = 0, gunNodeN = 0;
    static double handDist[2] = {}, gunNodeDist = 0.0;
    bool haveGunFrame = false; // VR AIM
    double gunWorldPos[3] = {};
    float gunWorldRot[4] = {0, 0, 0, 1};
    if (s.armsOn || s.weaponOn || settings::kAimFromGun)
    {
        uintptr_t pose = 0;
        PoseHeader ph;
        static std::vector<float> raw, model;
        raw.resize(static_cast<size_t>(n) * 8);
        if (Read(owner + 0x1F8, &pose) && ReadExactPose(pose, &ph) && ph.count == n && ReadBytes(ph.bones, raw.data(), raw.size() * sizeof(float)))
        {
            WalkParents(e.parents, raw, &model);
            AfterUsCheck(s, entity, n, raw, frame);
            ChestWatch(s, n, s.lastRaw, 1); // CHEST WATCH (test, 2026-12-04; replaces SPINE WATCH, which read the next frame's locals)
            ChestLeakWatch(s, n, s.lastRaw); // CHEST LEAK WATCH (test, 2026-12-06)
            BodyCameraTiming(s, player);
            ShotMotionCapture(s, entity, n, model, frame);
            AdsWatchFrame(s, entity, n, model, frame, player, gunNowBone >= 0 ? s.gunNode : 0, gunNowBone); // ADS WATCH
            auto dist = [&](int b, const float* p) {
                const float* m = &model[8 * static_cast<size_t>(b)];
                return std::sqrt((m[0] - p[0]) * (m[0] - p[0]) + (m[1] - p[1]) * (m[1] - p[1]) + (m[2] - p[2]) * (m[2] - p[2]));
            };
            if (gunNowBone >= 0 && gunNowBone < n)
            {
                // VR AIM: the gun's frame = its bone in the world (the character's position and rotation).
                const float* gbm = &model[8 * static_cast<size_t>(gunNowBone)];
                float w[3];
                QuatRotate(frame.rot, gbm, w);
                for (int k = 0; k < 3; ++k)
                    gunWorldPos[k] = player[k] + w[k];
                QuatMul(frame.rot, gbm + 4, gunWorldRot);
                NormalizeQuat(gunWorldRot);
                haveGunFrame = true;
            }
            if (gunNowBone >= 0 && gunNowBone < n && s.gunNode)
            {
                // THE GUN: how far is its node from the bone it hangs from (as the pose is now)? ~0 with no offset =
                // the engine places it from that bone of this pose; with ours, about the offset's length.
                double gp[3];
                if (ReadBytes(s.gunNode + 0x20, gp, sizeof(gp)))
                {
                    float w[3];
                    QuatRotate(frame.rot, &model[8 * static_cast<size_t>(gunNowBone)], w);
                    double d2 = 0.0;
                    for (int k = 0; k < 3; ++k)
                        d2 += (gp[k] - (player[k] + w[k])) * (gp[k] - (player[k] + w[k]));
                    gunNodeDist += std::sqrt(d2);
                    ++gunNodeN;
                }
            }
            if (s.target[0].valid && s.target[1].valid && s.hand[0] >= 0 && s.hand[1] >= 0)
            {
                ++measured;
                for (int side = 0; side < 2; ++side)
                    handDist[side] += dist(s.hand[side], s.target[side].pos);
            }
        }
    }
    // VR AIM: the provider wrapped, and the muzzle / barrel as the engine has placed the gun by now.
    if (haveGun)
    {
        InstallShotHook(gun.item);
        InstallAimTargetHook(gun.item); // AIM TARGET: the shot's end point
        if (haveGunFrame && GunInHand(s, gunNowBone)) // in the hands, not slung
            UpdateGunAim(gun.ent, gunWorldPos, gunWorldRot);
    }
    AdsAlignFrame(haveGun && haveGunFrame && GunInHand(s, gunNowBone));
    OpticsFrame(haveGun ? gun.ent : 0, haveGun && haveGunFrame && GunInHand(s, gunNowBone), gunWorldPos, gunWorldRot); // OPTICS: profile + window / zero
    BodySlotsFrame(s, player, frame.rot); // BODY SLOTS: grips in the slot boxes, their actions, the view
    FireGateFrame(haveGun ? gun.item : 0, entity, haveGun ? gun.comp : 0);
    ScopeGlassFrame(haveGun ? gun.ent : 0); // SCOPE GLASS
    ReloadTraceFrame(haveGun ? gun.item : 0, haveGun ? gun.comp : 0, haveGun ? gun.ent : 0, entity); // RELOAD TRACE
    ReloadActionFrame(haveGun ? gun.item : 0, haveGun ? gun.comp : 0, haveGun ? gun.ent : 0, entity); // RELOAD ACTION WATCH
    ToggleWatchFrame(entity, haveGun ? gun.ent : 0, haveGun ? gun.item : 0, haveGun ? gun.comp : 0, g_graphHook.object.load(), g_compHook.object.load()); // TOGGLE WATCH (magazine piece, ADS high-res)
    NvgStateSearchFrame(entity); // NVG STATE SEARCH (the NVG button trace)
    SideFlagFrame(haveGun ? gun.item : 0); // SHOULDER SIDE
    {
        unsigned opticSig = 0;
        int kept = 0, opticBones = 0;
        const unsigned wkey = haveGun && g_gunCachedGun == gun.ent ? GunSkeletonKey(&opticSig, &kept, &opticBones) : 0;
        GunPartsFrame(haveGun ? gun.ent : 0, wkey, opticSig, opticBones, kept); // GUN PARTS / OPTICS
    }
    AnimRequestFrame(); // ANIMATION REQUESTS (no game reload / ADS animation, request log)
    NoRecoilFrame(); // NO RECOIL: after the game's update ran the recoil
    AimBehaviorFrame(); // NO GAME ADS CAMERA: the aim behavior chooser through ours
    NoSpreadFrame(); // NO SPREAD: setting 0x3b kept at 0
    snprintf(settings::gAimNote, sizeof(settings::gAimNote), "%s", !haveGun ? "draw a gun" : g_shotsAimed.load() ? "shots from the muzzle" : "fire to check");
    RestoreGunBone(s); // GUN DRIVE: after the measurement above, the game's own local back
    static unsigned long long nextLog = 0;
    if (now >= nextLog)
    {
        if (nextLog && (s.headOn || s.armsOn || s.weaponOn || settings::kAnimationOff))
        {
            char points[512] = {}, order[160] = {};
            size_t used = 0;
            for (int p = 0; p < kEditPoints && used < sizeof(points); ++p)
                used += snprintf(points + used, sizeof(points) - used, "%s%s %lld", p ? ", " : "", kEditPointNames[p], g_pointCalls[p]);
            used = 0;
            for (int i = 0; i < g_lastOrderCount && used < sizeof(order); ++i)
                used += snprintf(order + used, sizeof(order) - used, "%s%d", i ? " " : "", g_lastOrder[i]);
            BPVR_LOG("pose edits: hook ran %lld times, edited %lld (head %s, arms %s, gun %s; hands %s / %s); edit points: %s; last frame's "
                     "order: %s; root faces the camera: %s (%lld writes); shooter stance legs turned back %d times (last %.1f deg)",
                     s.calls, s.edits, s.headOn ? "on" : "off", s.armsOn ? "on" : "off", s.weaponOn ? "on" : "off", s.target[0].valid ? "tracked" : "-",
                     s.target[1].valid ? "tracked" : "-", points, order,
                     settings::kRootFacesCamera == 1 ? "game camera" : settings::kRootFacesCamera == 2 ? "headset" : "off", g_rootFaced.exchange(0), g_legsCountered.exchange(0), g_legsCounterDeg.load());
            BPVR_LOG("pose edits: model-space pose [owner+0x200]: %d bones, flags %08X (%s); our edits mirrored into it %lld times", s.modelCount,
                     s.modelFlags, s.modelCount < 0 ? "not read" : (s.modelFlags & 0x4000000) ? "parent-relative" : "model space", s.mirrored);
            s.mirrored = 0;
            if (settings::kBoneMotionLog)
                BoneMotionLog(s); // BONE MOTION LOG (test)
            if (settings::kAnimationOff || s.animOffApplied || s.animOffFailed)
                BPVR_LOG("animation off: the reference pose [owner+0x1F0] written at %lld edit points, not at %lld (missing, other size or "
                         "not parent-relative); the root held (firing / aiming) at %lld; head sticks (mode %d) placed it in %lld frames, "
                         "up to %.1f cm off its rest place",
                         s.animOffApplied, s.animOffFailed, s.rootHeld, settings::HeadSticksMode(), s.headStuck, s.headOffMax * 100.0f);
            if (settings::kAnimationOff && s.rootMin[0] < 1e8f)
            {
                BPVR_LOG("root: the animation's root position %.1f..%.1f / %.1f..%.1f / %.1f..%.1f cm (x / y / z), turned up to %.1f deg off the "
                         "facing (%.0f deg)",
                         s.rootMin[0] * 100.0f, s.rootMax[0] * 100.0f, s.rootMin[1] * 100.0f, s.rootMax[1] * 100.0f, s.rootMin[2] * 100.0f,
                         s.rootMax[2] * 100.0f, s.rootTurnMax, s.rootFacing * 57.29578f);
            }
            for (int k = 0; k < 3; ++k)
            {
                s.rootMin[k] = 1e9f;
                s.rootMax[k] = -1e9f;
            }
            s.rootTurnMax = 0.0f;
            s.animOffApplied = s.animOffFailed = s.rootHeld = s.headStuck = 0;
            s.headOffMax = 0.0f;
            if (s.armsOn)
                for (int side = 0; side < 2; ++side)
                    BPVR_LOG("arm IK %s (%s): solved %lld, failed %lld, reach %.2f of the arm; our forearm still in the pose at the frame "
                             "callback in %d of %d checks",
                             side ? "right" : "left", settings::gIkHandNote[side], s.ikSolved[side], s.ikFailed[side], s.ikReach[side],
                             ikHeld[side], ikChecked[side]);
            if (measured)
                BPVR_LOG("at the frame callback (avg of %d): left hand %.2f m, right hand %.2f m from their targets", measured, handDist[0] / measured,
                         handDist[1] / measured);
            if (s.weaponOn)
                BPVR_LOG("gun (%s): its bone driven in %lld frames; at the frame callback the gun's node %.3f m from that bone (avg of %d: ~0 = "
                         "the engine placed it from our bone)",
                         settings::gWeaponNote, s.gunDrives, gunNodeN ? gunNodeDist / gunNodeN : -1.0, gunNodeN);
        }
        // VR AIM: the shots since the last line (any shot, not only while the IK is on).
        {
            const long long seen = g_shotsSeen.exchange(0), aimed = g_shotsAimed.exchange(0);
            if (seen)
            {
                GunAim a;
                {
                    std::lock_guard<std::mutex> aimLock(g_aimMutex);
                    a = g_gunAim;
                }
                BPVR_LOG("vr aim: %lld shots, %lld sent from the gun's muzzle along its barrel, %lld target points moved onto it, %lld aim rays from the muzzle (the last one %.1f deg from the game's own "
                         "direction); muzzle %.2f %.2f %.2f from the player, barrel %.2f %.2f %.2f (the gun entity matrix's +Y %.0f deg from it); "
                         "spread setting 0x3b zeroed in %lld frames (read %.3f), recoil cleared in %lld frames (the largest %.2f deg)",
                         seen, aimed, g_aimPointCalls.exchange(0), g_aimRayCalls.exchange(0), g_lastShotTurnDeg.load(), a.origin[0] - player[0], a.origin[1] - player[1], a.origin[2] - player[2], a.dir[0],
                         a.dir[1], a.dir[2], g_aimMatrixDeg, g_spreadZeroed.exchange(0), g_spreadSeen.load(), g_recoilDropped.exchange(0), g_recoilMaxDeg.exchange(0.0f));
            }
        }
        s.gunDrives = 0;
        gunChecked = gunHeld = gunNodeN = 0;
        gunNodeDist = 0.0;
        measured = 0;
        handDist[0] = handDist[1] = 0.0;
        nextLog = now + 5000;
        s.calls = s.edits = 0;
        for (long long& c : g_pointCalls)
            c = 0;
        for (int side = 0; side < 2; ++side)
        {
            s.ikSolved[side] = s.ikFailed[side] = 0;
            ikChecked[side] = ikHeld[side] = 0;
        }
    }
    return s.headOn;
}

// Each frame after the head point: the Head bone note, the viewer's snapshot (while the viewer is on), the bone list.
void SkeletonTools(uintptr_t owner, uintptr_t local, const ExactPose& e, const PoseHeader& frame, const std::vector<float>* bones,
                   int sel, const char* sourceLabel, const double player[3], const double* eyeWorld, int single)
{
    const int n = e.count;
    if (single >= 0)
    {
        const uint16_t p = single < static_cast<int>(e.parents.size()) ? e.parents[single] : 0xFFFF;
        const char* name = BoneName(single);
        snprintf(settings::gHeadBoneNote, sizeof(settings::gHeadBoneNote), "%s%sparent %d, %s, LOD %d", name, *name ? ", " : "",
                 p == 0xFFFF ? -1 : static_cast<int>(p), BoneKind(BoneType(single)), BoneLod(single));
    }
    else
        snprintf(settings::gHeadBoneNote, sizeof(settings::gHeadBoneNote), "-1 auto: %d bones around %d", e.head.count, e.head.top);
    if (settings::ConsumeBoneListButton())
        WriteBoneList(owner, local, e, bones, sourceLabel);
    if (!settings::kSkeletonViewer || !bones || static_cast<int>(bones->size()) < n * 8)
        return;
    SkeletonView& v = g_viewBuild;
    v.valid = true;
    v.tick = GetTickCount64();
    v.bones = n;
    v.pos.resize(static_cast<size_t>(n) * 3);
    for (int b = 0; b < n; ++b)
        for (int k = 0; k < 3; ++k)
            v.pos[3 * static_cast<size_t>(b) + k] = (*bones)[8 * static_cast<size_t>(b) + k];
    v.parents = e.parents;
    v.parents.resize(n, 0xFFFF);
    v.type.resize(n);
    for (int b = 0; b < n; ++b)
        v.type[b] = BoneType(b);
    v.source = sel;
    v.sources = static_cast<int>(g_sources.size());
    snprintf(v.sourceLabel, sizeof(v.sourceLabel), "%s", sourceLabel);
    v.bone = single;
    v.headTop = e.head.top;
    v.headCount = e.head.count;
    v.turnDeg = g_headTurnDeg;
    v.turnBone = single >= 0 ? single : e.head.top;
    for (int side = 0; side < 2; ++side)
    {
        v.handValid[side] = (settings::kArmIk || settings::kWeaponToController) && g_viewHandValid[side];
        memcpy(v.hand[side], g_viewHand[side], sizeof(v.hand[side]));
    }
    if (eyeWorld)
    {
        const float inv[4] = {-frame.rot[0], -frame.rot[1], -frame.rot[2], frame.rot[3]};
        const float rel[3] = {static_cast<float>(eyeWorld[0] - player[0]), static_cast<float>(eyeWorld[1] - player[1]),
                              static_cast<float>(eyeWorld[2] - player[2])};
        QuatRotate(inv, rel, v.eye);
    }
    if (single >= 0)
        memcpy(v.point, &v.pos[3 * static_cast<size_t>(single)], sizeof(v.point));
    else
        memcpy(v.point, v.eye, sizeof(v.point));
    // The traced bone's chain to the root and its children.
    {
        const int b0 = single >= 0 ? single : e.head.top;
        int len = snprintf(v.boneLabel, sizeof(v.boneLabel), "%s %d:", single >= 0 ? "bone" : "auto, top bone", b0);
        for (int b = b0, guard = 0; b >= 0 && b < n && guard < 12 && len < static_cast<int>(sizeof(v.boneLabel)) - 8; ++guard)
        {
            const uint16_t p = v.parents[b];
            if (p == 0xFFFF)
                break;
            len += snprintf(v.boneLabel + len, sizeof(v.boneLabel) - len, " < %d", p);
            b = p;
        }
        len += snprintf(v.boneLabel + len, sizeof(v.boneLabel) - len, " | children");
        int shown = 0;
        for (int c = 0; c < n && shown < 10 && len < static_cast<int>(sizeof(v.boneLabel)) - 8; ++c)
            if (v.parents[c] == b0)
            {
                len += snprintf(v.boneLabel + len, sizeof(v.boneLabel) - len, " %d", c);
                ++shown;
            }
    }
    SkeletonView::Sample& s = v.history[v.historyNext];
    s.tick = v.tick;
    s.y = v.point[1];
    s.z = v.point[2];
    v.historyNext = (v.historyNext + 1) % SkeletonView::kHistory;
    v.historyCount = std::min(v.historyCount + 1, SkeletonView::kHistory);
    std::lock_guard<std::mutex> lock(g_viewMutex);
    g_view = v;
}

// CAMERA VS CHEST (test, 2026-12-04 22:55, user: with the root's rotation forced to the camera, "moving left shifts
// the upper body and its children to the left and leaves them there until I move in a different direction"; with
// Root off -- bone 0 frozen whole, x / y 0 -- the offset just made stays with the mesh as it turns to the movement).
// So it is not bone 0's value. What the user sees is the body against the camera: here, from the very pose and moment
// the camera's head point was built from, each bone's world position minus that head point, in the root's facing
// frame (bone 0's rotation = the camera facing: x right, y forward, z up, cm), as min..max per second, with the head
// point's own motion in that frame (cm a frame, avg) and the capsule's angle from the facing. If the chest's x / y
// jumps with the movement and holds, the offset is in the pose under the root; if it stays put while the user sees the
// shift, it is on the camera / drawing side.
void CameraChestWatch(const PoseHeader& modelH, const std::vector<float>& model, const double head[3])
{
    struct Track
    {
        int bone = -1;
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
    };
    static Track tracks[6];
    // Each joint's own local (from the model pose: the child in its parent's frame), position cm and rotation vector deg.
    struct LocalTrack
    {
        int bone = -1;
        float lo[6] = {1e9f, 1e9f, 1e9f, 1e9f, 1e9f, 1e9f}, hi[6] = {-1e9f, -1e9f, -1e9f, -1e9f, -1e9f, -1e9f};
    };
    static LocalTrack locals[6];
    int localBones[6] = {0, -1, -1, -1, -1, -1}, localParents[6] = {-1, -1, -1, -1, -1, -1};
    static double prevHead[3] = {};
    static bool havePrev = false;
    static double motion[3] = {};
    static int frames = 0, logs = 0;
    static float capsuleLo = 1e9f, capsuleHi = -1e9f;
    static unsigned long long nextLog = 0;
    int bones[6] = {-1, -1, -1, -1, -1, -1};
    {
        std::lock_guard<std::mutex> lock(g_ikMutex);
        bones[0] = g_ik.hips;    // 73 Spine
        bones[1] = g_ik.spine;   // 74 Spine1
        bones[2] = g_ik.chest;   // 75 Spine2
        bones[3] = g_ik.shoulder[0];
        bones[4] = g_ik.shoulder[1];
        bones[5] = g_ik.neck;
        localBones[1] = g_ik.hips;
        localBones[2] = g_ik.spine;
        localBones[3] = g_ik.chest;
        localBones[4] = g_ik.neck;
        localBones[5] = g_ik.head;
        for (int i = 1; i < 6; ++i)
            if (localBones[i] > 0 && localBones[i] < static_cast<int>(g_ik.parents.size()) && g_ik.parents[localBones[i]] != 0xFFFF)
                localParents[i] = g_ik.parents[localBones[i]];
    }
    const int n = static_cast<int>(model.size() / 8);
    if (n < 1 || logs >= 120)
        return;
    // The facing frame in the world: the character's rotation times bone 0's (its local is its model transform).
    float rw[4], inv[4];
    QuatMul(modelH.rot, &model[4], rw);
    NormalizeQuat(rw);
    QConj(rw, inv);
    const float* rq = &model[4];
    const float rootYaw = std::atan2(2.0f * (rq[3] * rq[2] + rq[0] * rq[1]), 1.0f - 2.0f * (rq[1] * rq[1] + rq[2] * rq[2])) * 57.29578f;
    const float capsule = std::remainder(rootYaw - 90.0f, 360.0f); // the root's base facing is 90 deg in the capsule
    capsuleLo = std::fmin(capsuleLo, capsule);
    capsuleHi = std::fmax(capsuleHi, capsule);
    for (int i = 0; i < 6; ++i)
    {
        Track& t = tracks[i];
        t.bone = bones[i];
        if (bones[i] < 0 || bones[i] >= n)
            continue;
        double w[3];
        BoneWorld(modelH, &model[8 * static_cast<size_t>(bones[i])], w);
        const float d[3] = {static_cast<float>(w[0] - head[0]), static_cast<float>(w[1] - head[1]), static_cast<float>(w[2] - head[2])};
        float f[3];
        QuatRotate(inv, d, f);
        for (int k = 0; k < 3; ++k)
        {
            t.lo[k] = std::fmin(t.lo[k], f[k] * 100.0f);
            t.hi[k] = std::fmax(t.hi[k], f[k] * 100.0f);
        }
    }
    for (int i = 0; i < 6; ++i)
    {
        LocalTrack& t = locals[i];
        const int b = localBones[i], p = localParents[i];
        t.bone = b;
        if (b < 0 || b >= n || (i > 0 && (p < 0 || p >= n)))
            continue;
        const float* bm = &model[8 * static_cast<size_t>(b)];
        float lp[3], lq[4];
        if (i == 0)
        {
            memcpy(lp, bm, sizeof(lp));
            memcpy(lq, bm + 4, sizeof(lq));
        }
        else
        {
            const float* pm = &model[8 * static_cast<size_t>(p)];
            float pi[4];
            QConj(pm + 4, pi);
            const float d[3] = {bm[0] - pm[0], bm[1] - pm[1], bm[2] - pm[2]};
            QuatRotate(pi, d, lp);
            QuatMul(pi, bm + 4, lq);
        }
        if (lq[3] < 0.0f)
            for (float& c : lq)
                c = -c;
        const float vl = std::sqrt(lq[0] * lq[0] + lq[1] * lq[1] + lq[2] * lq[2]);
        const float ang = vl > 1e-7f ? 2.0f * std::atan2(vl, lq[3]) * 57.29578f / vl : 0.0f;
        const float v[6] = {lp[0] * 100.0f, lp[1] * 100.0f, lp[2] * 100.0f, lq[0] * ang, lq[1] * ang, lq[2] * ang};
        for (int k = 0; k < 6; ++k)
        {
            t.lo[k] = std::fmin(t.lo[k], v[k]);
            t.hi[k] = std::fmax(t.hi[k], v[k]);
        }
    }
    if (havePrev)
    {
        const float d[3] = {static_cast<float>(head[0] - prevHead[0]), static_cast<float>(head[1] - prevHead[1]), static_cast<float>(head[2] - prevHead[2])};
        float f[3];
        QuatRotate(inv, d, f);
        for (int k = 0; k < 3; ++k)
            motion[k] += f[k] * 100.0f;
        ++frames;
    }
    memcpy(prevHead, head, sizeof(prevHead));
    havePrev = true;
    const unsigned long long now = GetTickCount64();
    if (now < nextLog)
        return;
    nextLog = now + 1000;
    if (frames > 0)
    {
        ++logs;
        char line[1600];
        int u = snprintf(line, sizeof(line), "camera vs chest (1 s): head point moving %+.1f / %+.1f / %+.1f cm a frame, capsule %+.0f..%+.0f deg from the "
                                             "facing; bone minus the camera's head point, facing frame (x right / y fwd / z up, cm):",
                         motion[0] / frames, motion[1] / frames, motion[2] / frames, capsuleLo, capsuleHi);
        for (const Track& t : tracks)
            if (t.bone >= 0 && t.lo[0] < 1e8f && u > 0 && u < static_cast<int>(sizeof(line)) - 120)
                u += snprintf(line + u, sizeof(line) - u, " | %d %s x %+.1f..%+.1f y %+.1f..%+.1f z %+.1f..%+.1f", t.bone, BoneName(t.bone), t.lo[0], t.hi[0],
                              t.lo[1], t.hi[1], t.lo[2], t.hi[2]);
        BPVR_LOG("%s", line);
        u = snprintf(line, sizeof(line), "camera vs chest locals (1 s; position cm, rotation vector deg, in the parent's frame):");
        for (const LocalTrack& t : locals)
            if (t.bone >= 0 && t.lo[0] < 1e8f && u > 0 && u < static_cast<int>(sizeof(line)) - 150)
                u += snprintf(line + u, sizeof(line) - u, " | %d %s p %+.1f..%+.1f %+.1f..%+.1f %+.1f..%+.1f r %+.1f..%+.1f %+.1f..%+.1f %+.1f..%+.1f", t.bone,
                              BoneName(t.bone), t.lo[0], t.hi[0], t.lo[1], t.hi[1], t.lo[2], t.hi[2], t.lo[3], t.hi[3], t.lo[4], t.hi[4], t.lo[5], t.hi[5]);
        BPVR_LOG("%s", line);
    }
    for (Track& t : tracks)
        for (int k = 0; k < 3; ++k)
        {
            t.lo[k] = 1e9f;
            t.hi[k] = -1e9f;
        }
    for (LocalTrack& t : locals)
        for (int k = 0; k < 6; ++k)
        {
            t.lo[k] = 1e9f;
            t.hi[k] = -1e9f;
        }
    motion[0] = motion[1] = motion[2] = 0.0;
    frames = 0;
    capsuleLo = 1e9f;
    capsuleHi = -1e9f;
}

// FIRST PERSON HEAD BONE (settings::kHeadBoneView, view profile 3): the Head bone's world position and its rotation (model
// space, and the character frame that places the model), from each read of the player's pose (ExactHeadPoint, mode 2).
double g_headBonePos[3] = {};
float g_headBoneModelRot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
float g_headBoneFrameRot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
unsigned long long g_headBoneAt = 0;
uintptr_t g_headBoneOwner = 0;

bool ExactHeadPoint(uintptr_t entity, int bone, const double player[3], double out[3], const char** source)
{
    uintptr_t owner = 0, comp = 0;
    const uintptr_t local = ExactLocalPose(entity, &owner, &comp);
    if (!local)
        return false;
    PoseHeader lh;
    const bool isPose = ReadExactPose(local, &lh);
    {
        // Once per owner: what is there, and the rig-graph part of the bone dump whatever it is.
        static uintptr_t described = 0;
        if (owner != described)
        {
            described = owner;
            BPVR_LOG("first person (exact path): component %p, owner %p, [owner+0x1F8] = %p: origin %.2f %.2f %.2f, rotation %.3f %.3f %.3f "
                     "%.3f, flags %08X, bones %p, %d bones (the skeleton's) -> %s",
                     reinterpret_cast<void*>(comp), reinterpret_cast<void*>(owner), reinterpret_cast<void*>(local), lh.origin[0], lh.origin[1],
                     lh.origin[2], lh.rot[0], lh.rot[1], lh.rot[2], lh.rot[3], lh.flags, reinterpret_cast<void*>(lh.bones), lh.count,
                     isPose ? "pose-shaped" : "NOT pose-shaped");
            if (!isPose)
                LogQwords("[owner+0x1F8]", local, 0x260 / 8);
            DumpRigGraph(comp, owner);
        }
    }
    if (!isPose)
        return false;
    static std::vector<float> raw, model;
    raw.resize(static_cast<size_t>(lh.count) * 8);
    if (!ReadBytes(lh.bones, raw.data(), raw.size() * sizeof(float)))
        return false;
    // Placed in THE CHARACTER'S FRAME (above): the entity's position and rotation, never the pose header's (leaving
    // Erewhon, live 13:06, its origin put the eyes 459 m under the map). With a parent (a vehicle seat?) the entity's
    // +0x40 rotation is not the world one: the header's rotation stays then.
    {
        float q[4];
        const bool framed = EntityRotation(entity, g_frameColumns, q);
        for (int k = 0; k < 3; ++k)
            lh.origin[k] = player[k];
        if (framed)
            memcpy(lh.rot, q, sizeof(q));
        static int lastFramed = -1;
        if (static_cast<int>(framed) != lastFramed)
        {
            lastFramed = framed;
            BPVR_LOG("first person (exact path): %s (rotation %.3f %.3f %.3f %.3f)",
                     framed ? "bones placed with the character's position and rotation" : "the character's transform block has no rotation (see the character transform line): pose rotation",
                     lh.rot[0], lh.rot[1], lh.rot[2], lh.rot[3]);
        }
        CheckFacing(entity, player);
    }
    // The three readings: 0 the bones as world positions; 1 origin + rotation * bone; 2 walked through the parents, then
    // origin + rotation * model. (Flag bit 26 is set on this pose. The engine's AB9800 -- model space -> parent-relative,
    // read from the decompile -- sets it on what it writes, so bit 26 = PARENT-RELATIVE, whatever PoseHeader::Global
    // calls it; the body test agrees: through the parents.)
    PoseHeader worldH = lh, modelH = lh;
    worldH.flags |= 1u << 26;
    modelH.flags &= ~(1u << 26);
    ExactPose& e = g_exact;
    const unsigned long long now = GetTickCount64();
    const bool retry = e.owner == owner && e.count == lh.count && e.mode == -2 && now >= e.retryAt;
    if (e.owner != owner || e.count != lh.count || retry)
    {
        // A new owner or skeleton (load, respawn, a gear change): the player's own pose, read through the parents
        // ([owner+0x1F8] is parent-relative: every log since 2026-11-28), the head = the bone named Head in THIS
        // skeleton's records (words 6-7 = the name's CRC32). (2026-12-11, user: "If we are searching for a named head
        // bone we shouldn't be picking a bone based on height" -- the old body test and height-picked head cluster are
        // gone: after a gear change the test rejected the player's own pose and the cluster jumped bone 361 -> 526.)
        // Rejected only when unreadable: no parent table, no Head record, or non-finite bones.
        e = ExactPose{};
        e.owner = owner;
        e.count = lh.count;
        e.mode = -2;
        e.retryAt = now + 2000;
        const bool haveParents = SkeletonParents(local, lh.count, &e.parents);
        int head = -1;
        {
            uintptr_t skel = 0, recs = 0;
            std::vector<uint16_t> rec(static_cast<size_t>(lh.count) * 8);
            if (Read(local + 0x240, &skel) && skel && Read(skel + 0x70, &recs) && recs && ReadBytes(recs, rec.data(), rec.size() * sizeof(uint16_t)))
            {
                const uint32_t want = Crc32("Head");
                for (int b = 0; b < lh.count; ++b)
                    if ((rec[8 * static_cast<size_t>(b) + 6] | (static_cast<uint32_t>(rec[8 * static_cast<size_t>(b) + 7]) << 16)) == want)
                    {
                        head = b;
                        break;
                    }
            }
        }
        bool finite = haveParents;
        if (finite)
        {
            WalkParents(e.parents, raw, &model);
            for (size_t i = 0; i < model.size() && finite; ++i)
                finite = std::isfinite(model[i]);
        }
        if (haveParents && head >= 0 && finite)
        {
            e.mode = 2;
            e.head.top = head;
            e.head.bones[0] = head;
            e.head.count = 1;
        }
        if (!retry || e.mode >= 0) // a failed retry (every 2 s) stays quiet
        {
            double hz = 0.0;
            if (e.mode >= 0)
            {
                // The Head bone's height above the player's position (the eye offsets Eye forward / up go on top).
                const float* m = &model[8 * static_cast<size_t>(head)];
                float r[3];
                QuatRotate(modelH.rot, m, r);
                hz = r[2];
            }
            BPVR_LOG("first person (exact path): local pose %p, %d bones, flags %08X, parents %s, Head bone %d%s%s", reinterpret_cast<void*>(local),
                     lh.count, lh.flags, haveParents ? "read" : "NOT read", head, !finite ? ", bones NOT finite" : "",
                     e.mode >= 0 ? "" : " -> not usable yet (retrying every 2 s)");
            if (e.mode >= 0)
                BPVR_LOG("first person (exact path): head point = the bone named Head (%d), %.2f m above the player's position", head, hz);
        }
        static bool dumped = false;
        if (!dumped && e.mode >= 0)
        {
            dumped = true;
            DumpBones(comp, owner, local, lh, e.parents);
        }
    }
    if (e.mode < 0)
        return false;
    uintptr_t skel = 0;
    Read(local + 0x240, &skel);
    if (skel && (g_sourcesOwner != owner || g_sourcesSkel != skel || g_sourcesCount != lh.count))
        FindPoseSources(comp, owner, local, skel, lh.count);
    const int single = bone >= 0 && bone < lh.count ? bone : -1;
    bool ok = false;
    const std::vector<float>* bonesModel = nullptr; // the chosen pose in the character's frame, for the tools
    const int sel = settings::kPoseSource;
    char sourceLabel[96];
    // POSE EDITS (head lock, arm IK; above): the hook edits the pose right after the graph; here the targets. With
    // the head lock on, this read already holds our head, so the neutral learns from the hook's clean copy instead.
    bool headLocked = false;
    MeshHideFrame(entity);   // MESH HIDE: the body pieces asked for, every frame
    if (e.mode == 2)
        headLocked = IkFrame(comp, entity, owner, e, modelH, player);
    MagDropFrame(); // MAGAZINE DROP HOLD (g_ikMutex free: it calls the game's bone readers)
    if (sel < 0)
    {
        // The animation graph's output, [owner+0x1F8], read the way the body test chose.
        if (e.mode == 0)
            ok = CentroidRaw(worldH, raw, e.head.bones, e.head.count, single, out);
        else if (e.mode == 1)
        {
            ok = CentroidRaw(modelH, raw, e.head.bones, e.head.count, single, out);
            bonesModel = &raw;
        }
        else
        {
            WalkParents(e.parents, raw, &model);
            ok = CentroidRaw(modelH, model, e.head.bones, e.head.count, single, out);
            if (ok && e.head.top >= 0 && e.head.top < lh.count) // (FIRST PERSON HEAD BONE: the Head bone's world pose this read)
            {
                const float* hb = &model[8 * static_cast<size_t>(e.head.top)];
                BoneWorld(modelH, hb, g_headBonePos);
                memcpy(g_headBoneModelRot, hb + 4, sizeof(g_headBoneModelRot));
                memcpy(g_headBoneFrameRot, modelH.rot, sizeof(g_headBoneFrameRot));
                g_headBoneAt = GetTickCount64();
                g_headBoneOwner = owner;
            }
            bonesModel = &model;
            // HEAD STICKS TO THE VIEW (settings::kHeadSticks): the moved bone is placed at the camera at the last stage,
            // so the camera can't read it back (that would feed on itself): the head point here is the head's rest place
            // built from the bone below the moved one -- mode 1 the neck + the head's rest offset, mode 2 the neck's
            // parent + the neck's rest offset + the head's (rotated with the neck).
            if (ok && settings::HeadSticksMode() > 0 && settings::FirstPersonFeatures() && !settings::kHeadBoneView)
            {
                std::lock_guard<std::mutex> lock(g_ikMutex);
                const IkShared& s = g_ik;
                const int np = s.neck > 0 && s.neck < static_cast<int>(s.parents.size()) ? s.parents[s.neck] : 0xFFFF;
                // Any camera bone under the moved one (Head bone set to a face bone: live 18:35-18:38 the user's sweep
                // fed our own move back into the camera and the head ran to the 40 cm bound): the moved bone's rest place
                // less where it is (we only move positions, so a translation for its whole subtree).
                const int moved = settings::HeadSticksMode() == 2 ? s.neck : s.head;
                const bool under = moved >= 0 && moved < static_cast<int>(s.desc.size()) && single >= moved && single <= moved + static_cast<int>(s.desc[moved]);
                if (s.owner == owner && s.haveRefHeadLocal && under && s.neck >= 0 && static_cast<int>(model.size()) > 8 * std::max(s.head, s.neck) + 7)
                {
                    const float* nm = &model[8 * static_cast<size_t>(s.neck)];
                    const float* hm = &model[8 * static_cast<size_t>(s.head)];
                    float neckPos[3] = {nm[0], nm[1], nm[2]};
                    if (settings::HeadSticksMode() == 2 && np != 0xFFFF && static_cast<int>(model.size()) > 8 * np + 7)
                    {
                        const float* pm = &model[8 * static_cast<size_t>(np)];
                        float o[3];
                        QuatRotate(pm + 4, s.refNeckLocal, o);
                        for (int k = 0; k < 3; ++k)
                            neckPos[k] = pm[k] + o[k];
                    }
                    float off[3], d[3], w[3];
                    QuatRotate(nm + 4, s.refHeadLocal, off);
                    for (int k = 0; k < 3; ++k)
                        d[k] = neckPos[k] + off[k] - hm[k];
                    QuatRotate(modelH.rot, d, w);
                    for (int k = 0; k < 3; ++k)
                        out[k] += w[k];
                }
            }
            // BODY OFFSETS: the root offset in the pose taken back off the head point, so the view stays and the body
            // moves under it (MOHW's body offset).
            if (ok)
            {
                std::lock_guard<std::mutex> lock(g_ikMutex);
                if (g_ik.owner == owner && GetTickCount64() - g_ik.bodyOffTick < 250)
                {
                    float w[3];
                    QuatRotate(modelH.rot, g_ik.bodyOffApplied, w);
                    for (int k = 0; k < 3; ++k)
                        out[k] -= w[k];
                }
            }
            // VIEW ANCHOR (settings::kViewAnchor): the head place relative to the player smoothed over
            // kViewAnchorSmoothMs (time-based, so a second call in the same frame changes nothing; restarted after a
            // gap or a jump over 1 m, e.g. a teleport or a seat). 0 = as is. The head is pinned to the camera built from
            // this (head sticks 2), so the head follows the smoothed place, not the walk bob.
            {
                static double sm[3] = {};
                static std::chrono::steady_clock::time_point at;
                static bool have = false;
                // (2026-12-10 night: off in a vehicle -- user: driving let the head fall way behind the mesh.)
                if (ok && settings::ViewAnchorOn() && vehicle::CurrentPhase() == vehicle::Phase::None && !settings::gInVehicle)
                {
                    // (2026-12-10) The lean / crouch IK's own head shift is kept out of the smoothing and added back as is: the
                    // view follows the lean at once (the anchor only smooths the animation).
                    float shiftW[3] = {};
                    QuatRotate(modelH.rot, g_ik.leanShift, shiftW);
                    const double rel[3] = {out[0] - shiftW[0] - player[0], out[1] - shiftW[1] - player[1], out[2] - shiftW[2] - player[2]};
                    const auto now = std::chrono::steady_clock::now();
                    const double dt = have ? std::chrono::duration<double>(now - at).count() : 1.0;
                    const double jump = std::sqrt((rel[0] - sm[0]) * (rel[0] - sm[0]) + (rel[1] - sm[1]) * (rel[1] - sm[1]) + (rel[2] - sm[2]) * (rel[2] - sm[2]));
                    const double tau = std::max(0, settings::kViewAnchorSmoothMs) / 1000.0;
                    if (!have || dt > 0.5 || jump > 1.0 || tau <= 0.0)
                        memcpy(sm, rel, sizeof(sm));
                    else
                    {
                        const double a = 1.0 - std::exp(-dt / tau);
                        for (int k = 0; k < 3; ++k)
                            sm[k] += (rel[k] - sm[k]) * a;
                    }
                    at = now;
                    have = true;
                    for (int k = 0; k < 3; ++k)
                        out[k] = player[k] + sm[k] + shiftW[k];
                }
                else
                    have = false;
            }
        }
        snprintf(sourceLabel, sizeof(sourceLabel), "-1: graph output owner+0x1F8, flags %02X", lh.flags >> 24);
    }
    else if (sel < static_cast<int>(g_sources.size()))
    {
        // A pose the skeleton tools found (SKELETON TOOLS above): the same head cluster / bone, in that pose.
        static std::vector<float> raw2, model2;
        uintptr_t p = 0;
        PoseHeader hs{};
        Read(g_sources[sel].where, &p);
        bonesModel = SourceBones(p, lh.count, e.parents, raw2, model2, &hs);
        if (bonesModel)
        {
            ok = CentroidRaw(modelH, *bonesModel, e.head.bones, e.head.count, single, out);
            snprintf(sourceLabel, sizeof(sourceLabel), "%d: %s, flags %02X, %s%s", sel, g_sources[sel].label, hs.flags >> 24,
                     hs.Global() ? "walked" : "model space", p == local ? " (= graph output)" : "");
        }
        else
            snprintf(sourceLabel, sizeof(sourceLabel), "%d: %s, empty now", sel, g_sources[sel].label);
    }
    else
        snprintf(sourceLabel, sizeof(sourceLabel), "%d: none (%d sources found)", sel, static_cast<int>(g_sources.size()));
    snprintf(settings::gPoseSourceNote, sizeof(settings::gPoseSourceNote), "%s", sourceLabel);
    if (bonesModel && !headLocked)
        UpdateHeadTurn(owner, sel, single >= 0 ? single : e.head.top, *bonesModel, modelH, player);
    SkeletonTools(owner, local, e, modelH, bonesModel, sel, sourceLabel, player, ok ? out : nullptr, single);
    if (ok)
    {
        // A head point more than 3 m from the player's position is not the head (the game camera is used instead).
        const double d = std::sqrt((out[0] - player[0]) * (out[0] - player[0]) + (out[1] - player[1]) * (out[1] - player[1]) +
                                   (out[2] - player[2]) * (out[2] - player[2]));
        static bool tooFar = false;
        if ((d > 3.0) != tooFar)
        {
            tooFar = d > 3.0;
            BPVR_LOG("first person (exact path): the head point is %.2f m from the player's position: %s", d,
                     tooFar ? "not using it" : "using it again");
        }
        if (tooFar)
            return false;
    }
    if (ok && bonesModel)
        CameraChestWatch(modelH, *bonesModel, out); // CAMERA VS CHEST (test, 2026-12-04)
    if (ok)
        *source = single >= 0 ? "one bone of the player's pose (exact path)" : "the head point of the player's pose (exact path)";
    return ok;
}

} // namespace

bool HeadAnimationRotation(float q[4], float model[4])
{
    if (!g_headDeltaTick || GetTickCount64() - g_headDeltaTick > 250)
        return false;
    memcpy(q, g_headDelta, 4 * sizeof(float));
    if (model)
        memcpy(model, g_headDeltaModel, 4 * sizeof(float));
    return true;
}

// HAND REBASE (2026-12-04, user: "why are our hand attachments being affected by any animation? When I move around I see
// them (and the weapon) bouncing around with each step, and moving backwards pulls the left hands back quite a ways").
// The eyes and the hand targets both hang off the animated head point, but not the same frame's: stereo built the
// hands' world positions from the head point it read, and IkFrame (inside the NEXT head-point read) turned those
// positions into the character's frame with that later read's player position -- so each frame's movement (its speed
// times a frame) and the head's bob since then showed up as the hands moving against the view. Now stereo also gives
// each hand as an offset from the raw head point it used, and right after PlayerHeadPoint has the head point of the
// pose being read (the one the eyes take), the targets are rebuilt from it with the same player position and rotation.
double g_handRel[2][3] = {};
bool g_handRelValid[2] = {};
unsigned long long g_handRelTick = 0;

void SetHandHeadOffsets(const bool valid[2], const double rel[2][3])
{
    for (int side = 0; side < 2; ++side)
    {
        g_handRelValid[side] = valid[side];
        memcpy(g_handRel[side], rel[side], sizeof(g_handRel[side]));
    }
    g_handRelTick = GetTickCount64();
}

void RebaseHandTargets(const double head[3], const double player[3])
{
    const unsigned long long now = GetTickCount64();
    if (!g_handRelTick || now - g_handRelTick > 250)
        return;
    static float maxShift[2] = {};
    static unsigned long long nextLog = 0;
    static int logs = 0;
    {
        std::lock_guard<std::mutex> lock(g_ikMutex);
        IkShared& s = g_ik;
        float inv[4];
        QConj(s.frameRot, inv);
        for (int side = 0; side < 2; ++side)
        {
            IkHand& t = s.target[side];
            if (!t.valid || !g_handRelValid[side])
                continue;
            float rel[3], pos[3];
            for (int k = 0; k < 3; ++k)
                rel[k] = static_cast<float>(head[k] + g_handRel[side][k] - player[k]);
            QuatRotate(inv, rel, pos);
            const float d = std::sqrt((pos[0] - t.pos[0]) * (pos[0] - t.pos[0]) + (pos[1] - t.pos[1]) * (pos[1] - t.pos[1]) +
                                      (pos[2] - t.pos[2]) * (pos[2] - t.pos[2]));
            maxShift[side] = std::fmax(maxShift[side], d);
            for (int k = 0; k < 3; ++k)
                t.grab[k] += pos[k] - t.pos[k]; // (GRAB POINT: the same controller, re-anchored with it)
            memcpy(t.pos, pos, sizeof(pos));
            memcpy(g_viewHand[side], pos, sizeof(pos));
        }
    }
    if (now >= nextLog)
    {
        if (nextLog && logs < 200 && (maxShift[0] > 0.005f || maxShift[1] > 0.005f))
        {
            ++logs;
            BPVR_LOG("hand rebase: the hand targets moved up to %.1f cm (left) / %.1f cm (right) onto this frame's head point (last 5 s)",
                     maxShift[0] * 100.0f, maxShift[1] * 100.0f);
        }
        maxShift[0] = maxShift[1] = 0.0f;
        nextLog = now + 5000;
    }
}

// WRIST AT THE CONTROLLER'S BASE (always since 2026-12-13; the toggle is gone): the wrist target in the controller's own
// frame from its tracking origin (ours: x right, y forward, z up; m) -- the render model's "base" + the hand offsets
// (outward mirrored per hand); a model without "base": the offsets from the origin. stereo.cpp places the hand targets; the grab point
// undoes it.
void WristInController(int side, float out[3])
{
    const float sgn = side ? 1.0f : -1.0f;
    float base[3] = {0.0f, 0.0f, 0.0f}, baseVr[3];
    if (vr::ControllerBase(side, baseVr))
    {
        base[0] = baseVr[0];
        base[1] = -baseVr[2];
        base[2] = baseVr[1];
    }
    out[0] = base[0] + sgn * settings::kHandOutCm[side] * 0.01f;
    out[1] = base[1] + settings::kHandForwardCm[side] * 0.01f;
    out[2] = base[2] + settings::kHandUpCm[side] * 0.01f;
}

void SetHandTargets(const bool valid[2], const double pos[2][3], const float rot[2][4])
{
    for (int side = 0; side < 2; ++side)
    {
        g_worldHand[side].valid = valid[side];
        memcpy(g_worldHand[side].pos, pos[side], sizeof(g_worldHand[side].pos));
        memcpy(g_worldHand[side].rot, rot[side], sizeof(g_worldHand[side].rot));
        if (valid[side])
            PushHandSample(side, pos[side], rot[side]); // HAND HISTORY: the throw
    }
    g_handTick = GetTickCount64();
}

// MOVEMENT FOLLOWS THE HEAD (above RootFaceYaw): stereo.cpp's game camera yaw; the XInput hook's stick turned to the
// head and the way the player moves noted for the body (kRootFacesCamera 3).
void SetRawCameraYaw(float yaw)
{
    g_rawCamYaw.store(yaw, std::memory_order_relaxed);
    g_rawCamYawTick.store(GetTickCount64(), std::memory_order_relaxed);
}
void MoveStick(float* x, float* y)
{
    float head = 0.0f;
    if (!settings::kMoveFollowsHead || !x || !y || !HeadYawNow(&head) ||
        GetTickCount64() - g_rawCamYawTick.load(std::memory_order_relaxed) > 250) // (head bone mode too since HEAD DIRECTION)
        return;
    const float d = std::remainder(head - g_rawCamYaw.load(std::memory_order_relaxed), 6.2831853f);
    const float c = std::cos(d), s = std::sin(d);
    const float nx = *x * c - *y * s, ny = *x * s + *y * c;
    *x = nx;
    *y = ny;
}
void NoteMoveInput(float x, float y)
{
    if (x * x + y * y < 0.09f || GetTickCount64() - g_rawCamYawTick.load(std::memory_order_relaxed) > 250)
        return;
    g_moveFaceYaw.store(std::remainder(g_rawCamYaw.load(std::memory_order_relaxed) + std::atan2(-x, y), 6.2831853f), std::memory_order_relaxed);
    g_haveMoveFace.store(true, std::memory_order_relaxed);
    g_moveFaceTick.store(GetTickCount64(), std::memory_order_relaxed);
}
void ScopeForStamp(vr::ScopeStamp* out) { ScopeForStampImpl(out); } // (OPTICS)
bool GunAimDir(float out[3]) { return GunAimDirection(out); } // (world markers: game-camera check)

void SetEyeWorld(const double eyes[2][3])
{
    memcpy(g_eyeWorld, eyes, sizeof(g_eyeWorld));
    g_eyeTick = GetTickCount64();
}

bool AdsWanted() { return settings::kAdsFromAlignment && g_adsWanted.load(std::memory_order_relaxed); }
void SetMoveStick(float x, float y) { StoreMoveStick(x, y); } // CUSTOM MOVE SPEEDS (hooks.cpp AddVrPad: the stick the game gets)
unsigned short SlotPadButtons() { return g_slotPadMask.load(std::memory_order_relaxed); } // BODY SLOTS (hooks.cpp AddVrPad)

bool ManualReloadPad(bool* pressReload)
{
    *pressReload = GetTickCount64() < g_reloadPressUntil.load(std::memory_order_relaxed);
    return g_reloadBlockFire.load(std::memory_order_relaxed);
}

// HUD SIZE (settings::kHudScale, 2026-12-02, user: "try to center the in game hud"). The UI is Ubisoft's Phoenix
// (static, analysis/viewport_event_refs.txt, ui_viewport_rect.txt, ui_mgr_setup.txt): the job "PhoenixPostAIUpdate"
// runs GRB.exe+B0FE80 with the manager [GRB.exe+5A52388]. It walks its movies (handles at [mgr+0x5C], u16 count
// [mgr+0x66]; object = [h] when int [h+0xC] < 0) and, for one with flags +0x8C bit 0x10 set and 0x20 clear, calls
// GRB.exe+B165A0: with +0x8C bit 0x02 (rect changed) it lays the movie's player [obj+0x48] out in the rect at +0x7C
// (x, y, w, h, floats; GRB.exe+B08170 fits it by the scale mode +0x20, 2 = keep the movie's aspect) and sends the
// movie a ViewportInfoEvent (vtable GRB.exe+4B3BBF0); then sets 0x20. So while in stereo every movie's rect is shrunk
// about its centre by kHudScale and marked changed (0x02 set, 0x20 cleared); the game's own rect is put back when
// the setting is 1 or stereo stops. A rect the game writes again is taken as its new own one.
// 2026-12-03 (user: the HUD size "never worked"; static, analysis/ui_layout2.txt, ui_player.txt, ui_player2.txt): the
// layout only runs while the player's state ([[obj+0x48]+8] +0x3C8, low byte) is 4 / 7 / 8. It hands the fitted rect
// to the player's core [player+8]: position GRB.exe+3E0E1C0 -> core +0x328 / +0x32C (ints, dirty bit 0x02 of +0x3CC),
// size GRB.exe+3E0E250 -> core +0x318 / +0x31C (dirty bit 0x04); the core's own native size is +0x320 / +0x324. The
// core's update GRB.exe+3E2A790 turns those into the stage's translation (GRB.exe+3E13400) and scale = size / native
// (GRB.exe+3E13500). So the rect path is real; what's unknown is whether the HUD movies honour it. HUD ELEMENTS (the
// pick, the list) answer that live: the note shows the core's applied position / size next to our rect. Our marks are
// re-applied for a few frames (the job's own read-modify-write of +0x8C can drop one).
namespace
{
// A printable ASCII or UTF-16 string (>= 4 characters) at p.
bool ReadUiString(uintptr_t p, char* out, size_t n)
{
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || n < 8)
        return false;
    unsigned char b[96] = {};
    size_t got = sizeof(b);
    if (!ReadBytes(p, b, got))
    {
        got = 24;
        if (!ReadBytes(p, b, got))
            return false;
    }
    auto ok = [](unsigned char c) { return c >= 0x20 && c < 0x7F; };
    size_t k = 0;
    while (k < got && ok(b[k]))
        ++k;
    if (k >= 4 && (k == got || b[k] == 0))
    {
        const size_t m = std::min(k, n - 1);
        memcpy(out, b, m);
        out[m] = 0;
        return true;
    }
    k = 0;
    while (2 * k + 1 < got && ok(b[2 * k]) && b[2 * k + 1] == 0)
        ++k;
    if (k >= 4 && (2 * k + 1 >= got || (b[2 * k] == 0 && b[2 * k + 1] == 0)))
    {
        const size_t m = std::min(k, n - 1);
        for (size_t i = 0; i < m; ++i)
            out[i] = static_cast<char>(b[2 * i]);
        out[m] = 0;
        return true;
    }
    return false;
}

bool LooksLikeName(const char* s)
{
    bool letter = false;
    for (const char* c = s; *c; ++c)
        if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z'))
            letter = true;
    return letter && strlen(s) >= 4;
}

// The strings in a movie's objects: pointers in the movie object (and one level below), in its player and the player's
// core. found(where, text) for each; returns the best guess for a name (a path / file-like one first).
template <typename F> std::string FindUiStrings(uintptr_t obj, uintptr_t player, uintptr_t core, F found)
{
    std::string best, any;
    auto consider = [&](const char* where, const char* s) {
        found(where, s);
        if (!LooksLikeName(s))
            return;
        if (any.empty())
            any = s;
        if (best.empty() && (strchr(s, '.') || strchr(s, '/') || strchr(s, '\\') || strchr(s, ':')))
            best = s;
    };
    struct Area
    {
        const char* name;
        uintptr_t base;
        size_t size;
        bool deeper;
    } areas[] = {{"movie", obj, 0x100, true}, {"player", player, 0x80, true}, {"core", core, 0x3D0, false}};
    char s[100], where[48];
    for (const Area& a : areas)
    {
        if (!a.base)
            continue;
        for (size_t off = 0; off < a.size; off += 8)
        {
            uintptr_t q = 0;
            if (!Read(a.base + off, &q))
                break;
            if (ReadUiString(q, s, sizeof(s)))
            {
                snprintf(where, sizeof(where), "%s +0x%zX", a.name, off);
                consider(where, s);
                continue;
            }
            if (!a.deeper)
                continue;
            for (size_t off2 = 0; off2 < 0x20; off2 += 8)
            {
                uintptr_t q2 = 0;
                if (q < 0x10000 || !Read(q + off2, &q2))
                    break;
                if (ReadUiString(q2, s, sizeof(s)))
                {
                    snprintf(where, sizeof(where), "%s +0x%zX -> +0x%zX", a.name, off, off2);
                    consider(where, s);
                }
            }
        }
    }
    return best.empty() ? any : best;
}

// ASKER WATCH (2026-12-04, user: "Keep tracing 0x17C"). Action 0x17C (HUD toggle) is asked every gameplay frame, but no
// code passes it as a constant, so its asker reads the id from data. IsActive (GRB.exe+124CA10) first touches the
// manager at GRB.exe+124CA45 (MOV EAX,[RAX] = the "asked" bitmap dword), with EBX = the id and the caller's return
// address at [RSP+0x78] (SUB RSP,0x68 + 2 pushes). For a few seconds the manager page holding 0x17C's bitmap dword is a
// guard page (data only, no code touched): each hit is checked for that RIP and EBX == 0x17C (caller recorded), then the
// thread single-steps one instruction and the page is guarded again.
namespace asker {
constexpr int kMaxCallers = 8;
constexpr int kStack = 64;
constexpr int kMaxRips = 24;
struct Caller
{
    uintptr_t ret;
    uintptr_t regs[8]; // rbp rsi rdi r12 r13 r14 r15 rcx
    uintptr_t stack[kStack]; // from the caller's RSP
    DWORD thread;
};
std::atomic<bool> g_active{false};
std::atomic<uintptr_t> g_page{0};
DWORD g_protect = 0;
std::atomic<uintptr_t> g_ipAddr{0}; // GRB.exe+124CA45
std::atomic<unsigned> g_target{0x17C};
std::atomic<long> g_hits{0}, g_targetHits{0};
std::atomic<int> g_nCallers{0};
Caller g_callers[kMaxCallers];
std::atomic<uintptr_t> g_rips[kMaxRips];
std::atomic<long> g_ripCount[kMaxRips];
thread_local bool t_rearm = false;
bool g_installed = false;
// WRITER WATCH (2026-12-04 17:12): writes into [g_wLo, g_wHi) on the guarded page (a HUD entry's rect +0x7C..+0x8C,
// rewritten by the game every frame): each distinct writing instruction, with its stack.
constexpr int kMaxWriters = 8;
struct Writer
{
    uintptr_t rip;
    long count;
    uintptr_t rsp;
    uintptr_t stack[kStack];
    uintptr_t regs[8]; // rcx rdx r8 r9 rbx rsi rdi rbp
};
std::atomic<uintptr_t> g_wLo{0}, g_wHi{0};
std::atomic<int> g_nWriters{0};
Writer g_writers[kMaxWriters];

LONG CALLBACK Veh(EXCEPTION_POINTERS* info)
{
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    CONTEXT* c = info->ContextRecord;
    if (code == STATUS_SINGLE_STEP && t_rearm)
    {
        t_rearm = false;
        c->EFlags &= ~0x100u;
        if (g_active.load())
        {
            DWORD old = 0;
            VirtualProtect(reinterpret_cast<void*>(g_page.load()), 0x1000, g_protect | PAGE_GUARD, &old);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != STATUS_GUARD_PAGE_VIOLATION || info->ExceptionRecord->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t page = g_page.load();
    const uintptr_t at = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
    if (!page || (at & ~0xFFFull) != page)
        return EXCEPTION_CONTINUE_SEARCH;
    g_hits.fetch_add(1);
    const uintptr_t rip = static_cast<uintptr_t>(c->Rip);
    for (int i = 0; i < kMaxRips; ++i)
    {
        uintptr_t cur = g_rips[i].load();
        if (cur == rip || (cur == 0 && g_rips[i].compare_exchange_strong(cur, rip)) || cur == rip)
        {
            g_ripCount[i].fetch_add(1);
            break;
        }
    }
    if (at >= g_wLo.load() && at < g_wHi.load() && info->ExceptionRecord->ExceptionInformation[0] == 1)
    {
        const int n = g_nWriters.load();
        int found = -1;
        for (int i = 0; i < n; ++i)
            if (g_writers[i].rip == rip)
                found = i;
        if (found >= 0)
            ++g_writers[found].count;
        else if (n < kMaxWriters)
        {
            Writer& w = g_writers[n];
            w.rip = rip;
            w.count = 1;
            w.rsp = c->Rsp;
            memset(w.stack, 0, sizeof(w.stack));
            ReadBytes(c->Rsp, w.stack, sizeof(w.stack));
            const uintptr_t r[8] = {c->Rcx, c->Rdx, c->R8, c->R9, c->Rbx, c->Rsi, c->Rdi, c->Rbp};
            memcpy(w.regs, r, sizeof(r));
            g_nWriters.store(n + 1);
        }
    }
    if (rip == g_ipAddr.load() && static_cast<uint32_t>(c->Rbx) == g_target.load())
    {
        g_targetHits.fetch_add(1);
        uintptr_t ret = 0;
        ReadBytes(c->Rsp + 0x78, &ret, sizeof(ret));
        const int n = g_nCallers.load();
        bool known = false;
        for (int i = 0; i < n; ++i)
            known |= g_callers[i].ret == ret;
        if (!known && n < kMaxCallers)
        {
            Caller& k = g_callers[n];
            k.ret = ret;
            const uintptr_t r[8] = {c->Rbp, c->Rsi, c->Rdi, c->R12, c->R13, c->R14, c->R15, c->Rcx};
            memcpy(k.regs, r, sizeof(r));
            memset(k.stack, 0, sizeof(k.stack));
            ReadBytes(c->Rsp + 0x80, k.stack, sizeof(k.stack));
            k.thread = GetCurrentThreadId();
            g_nCallers.store(n + 1);
        }
    }
    // The guard is gone after this hit: step one instruction, then guard again.
    t_rearm = true;
    c->EFlags |= 0x100u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool Start(uintptr_t watchAddr, uintptr_t ip)
{
    if (!g_installed)
    {
        AddVectoredExceptionHandler(1, Veh);
        g_installed = true;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    const uintptr_t page = watchAddr & ~0xFFFull;
    if (!VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
        return false;
    g_protect = mbi.Protect;
    g_ipAddr.store(ip);
    g_page.store(page);
    g_active.store(true);
    DWORD old = 0;
    return VirtualProtect(reinterpret_cast<void*>(page), 0x1000, g_protect | PAGE_GUARD, &old) != 0;
}

void Stop()
{
    g_active.store(false);
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void*>(g_page.load()), 0x1000, g_protect, &old);
    // g_page stays set: a hit already raised on another thread is still recognised (and stepped) after this.
}
} // namespace asker
} // namespace

void HudScaleFrame(bool stereo)
{
    (void)stereo; // 2026-12-04: applied in and out of stereo -- the HUD is shown (laid out) right as a menu closes, before stereo is back
    struct Movie
    {
        uintptr_t obj = 0, core = 0;
        float game[4] = {}, ours[4] = {};
        bool applied = false, seen = false;
        // LIVE: the core's play time (+0x390, advanced by its update GRB.exe+3E2A790) changed within the last second.
        long long lastT = 0;
        unsigned long long changedAt = 0;
        // UI WATCH: the last flags (+0x8C without 0x02 / 0x04 / 0x20, +0x9C), state and live seen.
        uint32_t sig = 0;
        bool sigKnown = false, wasLive = false;
        // SHOW LOG: +0x8C 0x10 is set only while the entry is shown (the HUD toggle, a menu closing) or re-laid out by us;
        // that is when the layout job (B165A0) runs for it, so the rect it had and the core's result ~150 ms later are logged.
        uint8_t last8c = 0;
        bool last8cKnown = false;
        unsigned long long showCheckAt = 0;
        // RE-LAYOUT: when we last asked the game to lay this entry out again.
        unsigned long long relayoutAt = 0;
        bool relayoutOurs = false;
        // PENDING (2026-12-04): a rect we wrote that the game has not laid out yet. Written at a show (0x10 set), the layout
        // already ran with the game's own rect, so it is laid out again once the show is over (16:56 log: only #64 took).
        bool pendingLayout = false;
        // HUD FLAG: the game's own +0x25 before we set it (-1 = not ours).
        int orig25 = -1;
    };
    static std::vector<Movie> movies;
    static int watchLogs = 0, showLogs = 0;
    static unsigned short lastCount = 0;
    const unsigned long long now = GetTickCount64();
    uintptr_t mgr = 0, list = 0;
    unsigned short count = 0;
    if (!Read(Base() + 0x5A52388, &mgr) || !mgr || !Read(mgr + 0x5C, &list) || !list || !Read(mgr + 0x66, &count) || count > 512)
    {
        snprintf(settings::gHudNote, sizeof(settings::gHudNote), "no UI manager");
        hudeye::SetHudInGame(false);
        return;
    }
    // Every UI entry the same: its rect shrunk about its centre by the HUD size, then moved by the offsets (% of its own size).
    const float s = std::fmin(1.0f, std::fmax(0.3f, settings::kHudScale));
    const float ox = std::fmin(50.0f, std::fmax(-50.0f, settings::kHudOffsetX)) * 0.01f;
    const float oy = std::fmin(50.0f, std::fmax(-50.0f, settings::kHudOffsetY)) * 0.01f;
    const bool change = s < 0.999f || ox != 0.0f || oy != 0.0f;
    // HUD SHOWN (below): the HUD manager's own show / hide rule, logged on every change.
    bool hudShown = false;
    {
        uintptr_t hm = 0;
        uint32_t ctx = 0;
        uint8_t b58 = 0;
        if (Read(Base() + 0x5B5D628, &hm) && hm && Read(hm + 0x78, &ctx) && Read(hm + 0x58, &b58))
        {
            const bool hide = (ctx == 0x2C || ctx == 0xB || b58 == 0) && (ctx > 0xC || ((0x1301u >> (ctx & 0x1F)) & 1u) == 0);
            hudShown = !hide;
            static uint32_t lastCtx = 0xFFFFFFFF;
            static uint8_t lastB58 = 0xFF;
            static int ctxLogs = 0;
            if ((ctx != lastCtx || b58 != lastB58) && ctxLogs < 200)
            {
                ++ctxLogs;
                BPVR_LOG("hud context: [hud+0x78] %u (0x%X), [hud+0x58] %u -> HUD %s", ctx, ctx, b58, hudShown ? "shown" : "hidden");
            }
            lastCtx = ctx;
            lastB58 = b58;
        }
    }
    // IN-GAME HUD ONLY (2026-12-04 20:20, user: the 19:59 build scaled every HUD element, "but it still affects some menu
    // pages (but not all)"). The HUD manager's own rule says "shown" behind every menu (live 20:09: the back menu = context
    // 9, the title / main menu 9 and 8, gameplay 0x2A -- all "shown"), so menus whose entries sit in the HUD manager's
    // groups were scaled too. Now also: no menu page up and no back menu (the same test that takes stereo off).
    {
        const int page = MenuPageId();
        const bool back = BackMenuOpen();
        const int why = !hudShown ? 1 : back ? 2 : page != 0 ? 3 : 0;
        static int lastWhy = -1, whyLogs = 0;
        if (why != lastWhy && whyLogs < 200)
        {
            ++whyLogs;
            BPVR_LOG("hud scale: %s (page 0x%X)", why == 0 ? "on, in-game HUD" : why == 1 ? "off, the HUD manager hides the HUD" : why == 2 ? "off, back menu open" : "off, a menu page is up",
                     page);
            lastWhy = why;
        }
        hudShown = why == 0;
        // HUD PER EYE: the in-game HUD, and a menu page that stays in stereo (2026-12-06, user: talking to a vendor "still
        // isn't ipd offset" -- page 0x17, the NPC conversation, keeps the eyes (stereo.cpp) but its dialog was drawn
        // unshifted, flat in both eyes): the conversation always, any page while Flat while a menu page is up is off.
        // (The HUD scale stays off on pages.)
        const bool stereoPage = why == 3 && (page == 0x17 || !settings::kFlatOnMenuPage);
        hudeye::SetHudInGame(hudShown || stereoPage);
    }
    // SAFE ZONE (2026-12-04 19:20; writer watch 19:02 -> GRB.exe+B16880, the manager's per-frame update): every frame each
    // entry's rect (+0x7C) is set to the manager rect [mgr+0xDC..+0xE8] (x, y, w, h) -- or, for entries with +0x25 set (the
    // HUD), the safe-zone rect: w' = w * [mgr+0xB0], h' = h * [mgr+0xB4], centred ((w - w') * 0.5 + x); a changed rect
    // gets +0x8C 0x02 (laid out again). So the HUD size scales [mgr+0xB0] / [mgr+0xB4] (the game's own values kept), and
    // only the HUD changes, centred. No offset term exists there (x, y are shared with the menus).
    {
        static float gameSafe[2] = {}, ourSafe[2] = {};
        static bool haveSafe = false;
        static int safeLogs = 0;
        float cur[2] = {};
        if (ReadBytes(mgr + 0xB0, cur, sizeof(cur)) && std::isfinite(cur[0]) && std::isfinite(cur[1]) && cur[0] > 0.05f && cur[1] > 0.05f &&
            cur[0] <= 2.0f && cur[1] <= 2.0f)
        {
            if (!haveSafe || cur[0] != ourSafe[0] || cur[1] != ourSafe[1])
            {
                gameSafe[0] = cur[0];
                gameSafe[1] = cur[1];
                haveSafe = true;
                if (safeLogs < 40)
                {
                    ++safeLogs;
                    float scr[4] = {};
                    ReadBytes(mgr + 0xDC, scr, sizeof(scr));
                    BPVR_LOG("hud safe zone: the game's %.3f x %.3f (manager %p, screen rect %.0f, %.0f, %.0f x %.0f); HUD size %.2f", cur[0], cur[1],
                             reinterpret_cast<void*>(mgr), scr[0], scr[1], scr[2], scr[3], s);
                }
            }
            // HUD SHOWN only (2026-12-04 19:55, user: the safe zone moved only the compass in the HUD, and the menu
            // content under its tabs): applied only while the HUD manager shows the HUD -- its own rule (GRB.exe+25F71C0):
            // hidden when (context [hud+0x78] is 0x2C or 0xB, or byte [hud+0x58] is 0) and the context is not 0, 8, 9 or
            // 12. The HUD manager's own entries get +0x25 set below (HUD FLAG) so they all take the safe-zone rect.
            // BASE 1.0 (2026-12-04 22:10, user: the menus stuck at 0.5 and the HUD size did nothing): the game now loads 0.5
            // as its own value (an earlier write of ours kept in its options), so the learned value is only logged and the
            // full screen (1.0) is the base: menus 1.0, the HUD the HUD size.
            const float k = hudShown ? s : 1.0f;
            const float want[2] = {k, k};
            if (cur[0] != want[0] || cur[1] != want[1])
                WriteBytes(mgr + 0xB0, want, sizeof(want));
            ourSafe[0] = want[0];
            ourSafe[1] = want[1];
        }
    }
    const bool writeList = settings::ConsumeUiListButton();
    FILE* f = nullptr;
    if (writeList)
    {
        const std::string path = ModuleFolder() + "bpvr_ui.txt";
        if (fopen_s(&f, path.c_str(), "w") != 0)
            f = nullptr;
        if (f)
            fprintf(f, "UI entries (Phoenix manager %p, %u handles). index: entry object, player, core | LIVE (the core's play time +0x390 "
                       "moved in the last second) | state, scale mode, flags +0x8C +0x9C +0x78 | the game's rect, the rect now (x, y, w, h) "
                       "| the core's applied position, size, native size\n"
                       "+0x8C: 0x02 rect changed (pending), 0x10 being laid out (show), 0x20 laid out, 0xC0 displayed (cleared = hidden "
                       "by the HUD toggle); state 4 / 7 / 8 = running\n\n",
                    reinterpret_cast<void*>(mgr), count);
    }
    for (Movie& m : movies)
        m.seen = false;
    int active = 0, changed = 0, live = 0, relayouts = 0;
    static struct
    {
        long seen, changed, wrote, rewritten, relayouts, hidden, showing, notRunning;
        int rewriteLogs, logs;
        unsigned long long next;
    } hudTr = {};
    if (now >= hudTr.next)
    {
        if (hudTr.next && hudTr.seen && hudTr.changed && hudTr.logs < 200)
        {
            ++hudTr.logs;
            BPVR_LOG("hud trace (2 s, HUD-manager entries, frames x entries): seen %ld, changed %ld, wrote %ld, game rewrote ours %ld, re-laid out %ld | "
                     "no re-layout because hidden (+0x8C 0xC0 clear) %ld, showing (0x10) %ld, state not 7 %ld",
                     hudTr.seen, hudTr.changed, hudTr.wrote, hudTr.rewritten, hudTr.relayouts, hudTr.hidden, hudTr.showing, hudTr.notRunning);
        }
        const int rl = hudTr.rewriteLogs, lg = hudTr.logs;
        hudTr = {};
        hudTr.rewriteLogs = rl;
        hudTr.logs = lg;
        hudTr.next = now + 2000;
    }
    // WRITER WATCH run (2026-12-04 17:12, the trace: the game rewrites every HUD entry's rect every frame): once, 3 s of
    // guard page on the first HUD entry whose rect was seen rewritten; every instruction writing its +0x7C..+0x8C.
    static uintptr_t hudRewriteObj = 0;
    {
        static int wState = 2; // off: answered 19:02 (writer GRB.exe+B169FF in GRB.exe+B16880)
        static unsigned long long wEnd = 0;
        if (wState == 0 && hudRewriteObj)
        {
            asker::g_wLo.store(hudRewriteObj + 0x7C);
            asker::g_wHi.store(hudRewriteObj + 0x8C);
            const bool ok = asker::Start(hudRewriteObj + 0x7C, 0);
            BPVR_LOG("hud writer watch: HUD entry %p, guard on page %p for 3 s: %s", reinterpret_cast<void*>(hudRewriteObj),
                     reinterpret_cast<void*>((hudRewriteObj + 0x7C) & ~0xFFFull), ok ? "on" : "FAILED");
            wState = ok ? 1 : 2;
            wEnd = now + 3000;
        }
        else if (wState == 1 && now >= wEnd)
        {
            asker::Stop();
            wState = 2;
            const uintptr_t imgLo = Base(), imgHi = Base() + 0x8000000;
            auto off = [&](uintptr_t p) { return static_cast<unsigned long long>(p >= imgLo && p < imgHi ? p - imgLo : p); };
            BPVR_LOG("hud writer watch: done, %ld guard hits, %d writing instructions", asker::g_hits.load(), asker::g_nWriters.load());
            for (int k = 0; k < asker::g_nWriters.load(); ++k)
            {
                const asker::Writer& w = asker::g_writers[k];
                char chain[900] = "";
                size_t v = 0;
                for (int j = 0; j < asker::kStack && v + 40 < sizeof(chain); ++j)
                    if (w.stack[j] >= imgLo && w.stack[j] < imgHi)
                        v += snprintf(chain + v, sizeof(chain) - v, " [+0x%X] GRB.exe+%llX", j * 8, off(w.stack[j]));
                BPVR_LOG("hud writer watch: writer %d at GRB.exe+%llX x%ld; rcx %llX rdx %llX r8 %llX r9 %llX rbx %llX rsi %llX rdi %llX rbp %llX", k,
                         off(w.rip), w.count, static_cast<unsigned long long>(w.regs[0]), static_cast<unsigned long long>(w.regs[1]),
                         static_cast<unsigned long long>(w.regs[2]), static_cast<unsigned long long>(w.regs[3]), static_cast<unsigned long long>(w.regs[4]),
                         static_cast<unsigned long long>(w.regs[5]), static_cast<unsigned long long>(w.regs[6]), static_cast<unsigned long long>(w.regs[7]));
                BPVR_LOG("hud writer watch:   writer %d stack GRB.exe pointers (from RSP):%s", k, v ? chain : " none");
            }
        }
    }
    // The entries: the Phoenix manager's list (#0..), then the HUD's own (#1000..), which that list does not hold.
    // HUD MANAGER (2026-12-04, asker watch: IsActive(0x17C) is called only by GRB.exe+25BB250 = the HUD manager's
    // update): the HUD manager is the singleton [GRB.exe+5B5D628] (ctor GRB.exe+2510810, vtable GRB.exe+4876A80; +0x2B58
    // the toggle action 0x17C, +0x88 the HUD option store, property 0x8A = HUD on). Its UI: a group by handle at +0x28
    // ([[h+0x18]], tag [+0xC] < 0) and groups at +0x10 (u16 count +0x1A); a group's UI entries at +0x3C (u16 count +0x46),
    // the same entry class as the Phoenix list (GRB.exe+B15200 sets +0x20 = layout mode 2 / 4 by aspect, +0x8C |= 0x02).
    struct Ent
    {
        uintptr_t obj;
        unsigned idx;
        bool hud; // in the HUD manager's groups: the only entries the HUD settings change (the menus are left as the game lays them out)
    };
    std::vector<Ent> ents;
    for (unsigned i = 0; i < count; ++i)
    {
        uintptr_t h = 0, obj = 0;
        int tag = 0;
        if (Read(list + 8 * static_cast<uintptr_t>(i), &h) && h && Read(h + 0xC, &tag) && tag < 0 && Read(h, &obj) && obj)
            ents.push_back({obj, i, false});
    }
    {
        static std::vector<uintptr_t> lastHud;
        std::vector<uintptr_t> hudEnts, groups;
        uintptr_t hudMgr = 0;
        if (Read(Base() + 0x5B5D628, &hudMgr) && hudMgr)
        {
            uintptr_t h = 0, p = 0, g = 0;
            int tag = 0;
            if (Read(hudMgr + 0x28, &h) && h && Read(h + 0x18, &p) && p && Read(p + 0xC, &tag) && tag < 0 && Read(p, &g) && g)
                groups.push_back(g);
            uintptr_t gl = 0;
            unsigned short ng = 0;
            if (Read(hudMgr + 0x10, &gl) && gl && Read(hudMgr + 0x1A, &ng) && ng < 64)
                for (unsigned k = 0; k < ng; ++k)
                    if (Read(gl + 8 * k, &g) && g && std::find(groups.begin(), groups.end(), g) == groups.end())
                        groups.push_back(g);
            for (uintptr_t grp : groups)
            {
                uintptr_t el = 0;
                unsigned short ne = 0;
                if (!Read(grp + 0x3C, &el) || !el || !Read(grp + 0x46, &ne) || ne > 256)
                    continue;
                for (unsigned k = 0; k < ne; ++k)
                {
                    uintptr_t e = 0;
                    if (Read(el + 8 * k, &e) && e && std::find(hudEnts.begin(), hudEnts.end(), e) == hudEnts.end())
                        hudEnts.push_back(e);
                }
            }
        }
        if (hudEnts != lastHud)
        {
            lastHud = hudEnts;
            uintptr_t vt = 0;
            Read(hudMgr, &vt);
            BPVR_LOG("hud manager: %p (vtable GRB.exe+%llX), %zu groups, %zu UI entries", reinterpret_cast<void*>(hudMgr),
                     static_cast<unsigned long long>(vt ? vt - Base() : 0), groups.size(), hudEnts.size());
            for (uintptr_t grp : groups)
            {
                uintptr_t gvt = 0, el = 0;
                unsigned short ne = 0;
                Read(grp, &gvt);
                Read(grp + 0x3C, &el);
                Read(grp + 0x46, &ne);
                BPVR_LOG("hud manager:   group %p vtable GRB.exe+%llX, %u entries", reinterpret_cast<void*>(grp),
                         static_cast<unsigned long long>(gvt ? gvt - Base() : 0), ne);
            }
            unsigned n = 0;
            for (uintptr_t e : hudEnts)
            {
                int inList = -1;
                for (const Ent& x : ents)
                    if (x.obj == e)
                        inList = static_cast<int>(x.idx);
                uintptr_t evt = 0, pl = 0;
                int mode = 0;
                uint8_t f8c = 0;
                float r[4] = {};
                Read(e, &evt);
                Read(e + 0x48, &pl);
                Read(e + 0x20, &mode);
                Read(e + 0x8C, &f8c);
                ReadBytes(e + 0x7C, r, sizeof(r));
                BPVR_LOG("hud manager:   #%u entry %p vtable GRB.exe+%llX player %p, %s, mode %d, +0x8C %02X, rect %.0f, %.0f, %.0f x %.0f", 1000 + n,
                         reinterpret_cast<void*>(e), static_cast<unsigned long long>(evt ? evt - Base() : 0), reinterpret_cast<void*>(pl),
                         inList >= 0 ? "ALSO in the Phoenix list" : "not in the Phoenix list", mode, f8c, r[0], r[1], r[2], r[3]);
                ++n;
            }
        }
        unsigned k = 0;
        for (uintptr_t e : hudEnts)
        {
            bool inList = false;
            for (Ent& x : ents)
                if (x.obj == e)
                {
                    x.hud = true;
                    inList = true;
                }
            if (!inList)
                ents.push_back({e, 1000 + k, true});
            ++k;
        }
    }
    for (const Ent& ent : ents)
    {
        const unsigned i = ent.idx;
        const uintptr_t obj = ent.obj;
        uintptr_t player = 0;
        if (!Read(obj + 0x48, &player) || !player)
            continue;
        float r[4];
        if (!ReadBytes(obj + 0x7C, r, sizeof(r)) || !std::isfinite(r[0]) || !std::isfinite(r[1]) || !(r[2] > 1.0f) || !(r[3] > 1.0f) ||
            r[2] > 100000.0f || r[3] > 100000.0f)
            continue;
        ++active;
        Movie* m = nullptr;
        for (Movie& x : movies)
            if (x.obj == obj)
                m = &x;
        if (!m)
        {
            movies.push_back(Movie{});
            m = &movies.back();
            m->obj = obj;
        }
        m->seen = true;
        uintptr_t core = 0;
        Read(player + 8, &core);
        if (core != m->core)
        {
            m->core = core;
            m->lastT = 0;
            m->changedAt = 0;
        }
        long long t = 0;
        if (core && Read(core + 0x390, &t) && t != m->lastT)
        {
            if (m->lastT)
                m->changedAt = now;
            m->lastT = t;
        }
        const bool isLive = m->changedAt && now - m->changedAt < 1000;
        if (isLive)
            ++live;
        uint8_t w8c = 0, w9c = 0;
        int wst = 0;
        Read(obj + 0x8C, &w8c);
        Read(obj + 0x9C, &w9c);
        if (core)
            Read(core + 0x3C8, &wst);
        const uint8_t read8c = w8c;
        {
            // UI WATCH (2026-12-04): every change of an entry's flags / state / live, with the ADS state. 0x04 (+0x8C) flips
            // every few frames on animating entries: left out.
            const uint32_t sig = (w8c & ~0x26u) | (static_cast<uint32_t>(w9c) << 8) | (static_cast<uint32_t>(wst & 0xFF) << 16);
            if (m->sigKnown && (sig != m->sig || isLive != m->wasLive) && watchLogs < 1500)
            {
                ++watchLogs;
                BPVR_LOG("hud watch: #%u (entry %p core %p) %sflags %02X %02X -> %02X %02X, state %u -> %u (ADS: stance %d, LT's ADS %d)", i,
                            reinterpret_cast<void*>(obj), reinterpret_cast<void*>(core),
                            isLive != m->wasLive ? (isLive ? "LIVE now, " : "idle now, ") : "", m->sig & 0xFF, (m->sig >> 8) & 0xFF, sig & 0xFF,
                            (sig >> 8) & 0xFF, (m->sig >> 16) & 0xFF, (sig >> 16) & 0xFF, g_adsWant[0].load(std::memory_order_relaxed),
                            AdsWanted() ? 1 : 0);
            }
            m->sig = sig;
            m->sigKnown = true;
            m->wasLive = isLive;
        }
        auto coreRect = [core](int c4[4]) {
            if (!core)
                return;
            Read(core + 0x328, &c4[0]);
            Read(core + 0x32C, &c4[1]);
            Read(core + 0x318, &c4[2]);
            Read(core + 0x31C, &c4[3]);
        };
        if (m->last8cKnown && !(m->last8c & 0x10) && (w8c & 0x10) && showLogs < 300)
        {
            ++showLogs;
            int c4[4] = {};
            coreRect(c4);
            BPVR_LOG("hud show: #%u core %p %s, +0x8C %02X state %u, rect %.0f, %.0f, %.0f x %.0f (size %.2f, offset %.0f%% %.0f%%); core before: "
                     "at %d, %d size %d x %d",
                     i, reinterpret_cast<void*>(core), m->relayoutOurs ? "re-laid out by us" : "shown by the game", w8c, wst & 0xFF, r[0], r[1],
                     r[2], r[3], s, ox * 100.0f, oy * 100.0f, c4[0], c4[1], c4[2], c4[3]);
            m->showCheckAt = now + 150;
        }
        if (m->showCheckAt && now >= m->showCheckAt)
        {
            m->showCheckAt = 0;
            int c4[4] = {};
            float rn[4] = {};
            ReadBytes(obj + 0x7C, rn, sizeof(rn));
            coreRect(c4);
            BPVR_LOG("hud show: #%u core %p after: +0x8C %02X state %u, rect %.0f, %.0f, %.0f x %.0f; core at %d, %d size %d x %d", i,
                     reinterpret_cast<void*>(core), w8c, wst & 0xFF, rn[0], rn[1], rn[2], rn[3], c4[0], c4[1], c4[2], c4[3]);
        }
        // HUD TRACE (2026-12-04 17:05, user: "No hud effect"): per HUD entry, what happened each frame, counted over 2 s.
        if (ent.hud)
        {
            ++hudTr.seen;
            if (m->applied && memcmp(r, m->ours, sizeof(r)))
            {
                ++hudTr.rewritten;
                if (!hudRewriteObj && (w8c & 0xC0) == 0xC0 && (wst & 0xFF) == 7)
                    hudRewriteObj = obj; // a shown, running one
                if (hudTr.rewriteLogs < 6)
                {
                    ++hudTr.rewriteLogs;
                    BPVR_LOG("hud trace: #%u entry %p: the game rewrote our rect %.0f, %.0f, %.0f x %.0f -> %.0f, %.0f, %.0f x %.0f (+0x8C %02X state %u)", i,
                             reinterpret_cast<void*>(obj), m->ours[0], m->ours[1], m->ours[2], m->ours[3], r[0], r[1], r[2], r[3], w8c, wst & 0xFF);
                }
            }
            if ((w8c & 0xC0) != 0xC0)
                ++hudTr.hidden;
            else if (w8c & 0x10)
                ++hudTr.showing;
            else if ((wst & 0xFF) != 7)
                ++hudTr.notRunning;
        }
        if (!(m->applied && !memcmp(r, m->ours, sizeof(r))))
        {
            memcpy(m->game, r, sizeof(r)); // a rect the game wrote is its new own one
            m->applied = false;
        }
        float want[4];
        memcpy(want, m->game, sizeof(want));
        // Only the HUD manager's entries are changed; a menu entry changed by an older build gets the game's rect back.
        // 2026-12-04 19:20: no per-entry rects any more. Every frame GRB.exe+B16880 sets each entry rect to the manager rect
        // (+0xDC) or, for HUD entries (+0x25), the safe-zone rect -- so HUD size is applied there (SAFE ZONE above).
        const bool chg = false;
        // HUD FLAG (2026-12-04 19:55): the HUD manager's own entries get +0x25 (take the safe-zone rect) while the HUD
        // size is set and the HUD is shown; the game's own value is put back otherwise (and kept per entry).
        {
            uint8_t f25 = 0;
            if (Read(obj + 0x25, &f25))
            {
                const bool want25 = ent.hud && change && hudShown;
                if (want25 && f25 != 1)
                {
                    if (m->orig25 < 0)
                        m->orig25 = f25;
                    Write(obj + 0x25, static_cast<uint8_t>(1));
                }
                else if (!want25 && m->orig25 >= 0)
                {
                    if (f25 != static_cast<uint8_t>(m->orig25))
                        Write(obj + 0x25, static_cast<uint8_t>(m->orig25));
                    m->orig25 = -1;
                }
            }
        }
        if (chg)
            ++hudTr.changed;
        if (chg)
        {
            want[2] = m->game[2] * s;
            want[3] = m->game[3] * s;
            want[0] = m->game[0] + (m->game[2] - want[2]) * 0.5f + ox * m->game[2];
            want[1] = m->game[1] + (m->game[3] - want[3]) * 0.5f + oy * m->game[3];
            ++changed;
        }
        bool wrote = false;
        if (memcmp(r, want, sizeof(r)))
        {
            WriteBytes(obj + 0x7C, want, sizeof(want));
            wrote = true;
            m->pendingLayout = true;
            if (ent.hud)
                ++hudTr.wrote;
        }
        memcpy(m->ours, want, sizeof(want));
        m->applied = chg;
        // RE-LAYOUT (2026-12-04, live: the layout only runs while +0x8C 0x10 is set, i.e. while the game shows the entry; an
        // entry the game re-showed with 0x10 at state 7 was laid out and kept 0x10 only until then): a rect we changed on a
        // displayed (0xC0), running (state 7) entry is followed by 0x10 + 0x02 set and 0x20 cleared, so the job lays it out
        // now instead of at its next show. Hidden entries (0xC0 clear) are left for their next show (0x10 is what shows them).
        // At most every 500 ms per entry, in case the game keeps writing its rect. PENDING: also on later frames, so a rect
        // written during a show (laid out with the game's own) is laid out again once the show is over.
        if (m->pendingLayout && (w8c & 0xC0) == 0xC0 && !(w8c & 0x10) && (wst & 0xFF) == 7 && now - m->relayoutAt > 500)
        {
            Write(obj + 0x8C, static_cast<uint8_t>((w8c | 0x12u) & ~0x20u));
            m->relayoutAt = now;
            m->relayoutOurs = true;
            m->pendingLayout = false;
            ++relayouts;
            if (ent.hud)
                ++hudTr.relayouts;
            w8c = static_cast<uint8_t>((w8c | 0x12u) & ~0x20u);
        }
        else if (wrote)
        {
            uint8_t fl = 0;
            if (Read(obj + 0x8C, &fl))
                Write(obj + 0x8C, static_cast<uint8_t>((fl | 0x02u) & ~0x20u)); // picked up at its next show
        }
        if (!(w8c & 0x10) && m->relayoutOurs && now - m->relayoutAt > 2000)
            m->relayoutOurs = false;
        if (m->last8cKnown && (m->last8c & 0x10) && !(read8c & 0x10))
            m->relayoutOurs = false;
        m->last8c = read8c;
        m->last8cKnown = true;
        if (f)
        {
            int mode = 0, c4[4] = {}, native[2] = {};
            uint8_t f78 = 0;
            Read(obj + 0x20, &mode);
            Read(obj + 0x78, &f78);
            coreRect(c4);
            if (core)
            {
                Read(core + 0x320, &native[0]);
                Read(core + 0x324, &native[1]);
            }
            fprintf(f, "#%u: entry %p, player %p, core %p | %s | state %d, mode %d, flags %02X %02X %02X | game %.0f, %.0f, %.0f x %.0f, now "
                       "%.0f, %.0f, %.0f x %.0f | core at %d, %d size %d x %d native %d x %d | play time %lld\n",
                    i, reinterpret_cast<void*>(obj), reinterpret_cast<void*>(player), reinterpret_cast<void*>(core), isLive ? "LIVE" : "idle",
                    wst & 0xFF, mode, w8c, w9c, f78, m->game[0], m->game[1], m->game[2], m->game[3], want[0], want[1], want[2], want[3], c4[0],
                    c4[1], c4[2], c4[3], native[0], native[1], m->lastT);
            FindUiStrings(obj, 0, core, [f](const char* where, const char* text) { fprintf(f, "    %s: \"%s\"\n", where, text); });
        }
    }
    {
        // FIND UI PLAYERS (2026-12-04, user: the 81-entry list "is not the hud, it's the main menu. The hud was not affected in
        // any way"). Phoenix is the game's one UI system (its shaders sg_Phoenix_*), so the HUD is most likely Phoenix players
        // that no manager entry owns. The button scans memory for every object starting with one of the listed cores'
        // vtables; each that looks like a core (sizes, state) and isn't a listed one is kept. Those get the HUD size / offset
        // written to the core itself (position +0x328 / +0x32C, size +0x318 / +0x31C, dirty bits 0x02 / 0x04 of +0x3CC, which
        // the core's update GRB.exe+3E2A790 turns into the stage transform), every frame while it differs. Whether anything
        // consumes the dirty bits is logged (+0x3CC 0x06 still set 200 ms after the write = nothing updated it).
        struct Extra
        {
            uintptr_t core = 0, vt = 0;
            int base[4] = {}, ours[4] = {};
            bool applied = false;
            long long lastT = 0;
            unsigned long long changedAt = 0, checkAt = 0;
        };
        static std::vector<Extra> extras;
        static std::vector<uint64_t> coreVts;
        static unsigned long long scanFileAt = 0;
        static int dirtyLogs = 0;
        for (const Movie& m : movies)
        {
            uintptr_t vt = 0;
            if (m.seen && m.core && Read(m.core, &vt) && vt > Base() && vt < Base() + 0x8000000 &&
                std::find(coreVts.begin(), coreVts.end(), vt) == coreVts.end() && coreVts.size() < 32)
            {
                coreVts.push_back(vt);
                BPVR_LOG("hud: Phoenix core vtable GRB.exe+%llX (%zu known)", static_cast<unsigned long long>(vt - Base()), coreVts.size());
            }
        }
        auto looksLikeCore = [](uintptr_t c) {
            int v[6] = {};
            uint32_t st = 0;
            if (!Read(c + 0x318, &v[0]) || !Read(c + 0x31C, &v[1]) || !Read(c + 0x320, &v[2]) || !Read(c + 0x324, &v[3]) ||
                !Read(c + 0x328, &v[4]) || !Read(c + 0x32C, &v[5]) || !Read(c + 0x3C8, &st))
                return false;
            for (int k = 0; k < 4; ++k)
                if (v[k] < 0 || v[k] > 20000)
                    return false;
            return v[4] > -20000 && v[4] < 20000 && v[5] > -20000 && v[5] < 20000 && (st & 0xFF) < 16;
        };
        if (settings::ConsumeUiScanButton())
        {
            if (coreVts.empty())
                snprintf(settings::gUiScanNote, sizeof(settings::gUiScanNote), "no listed core yet (no vtable to look for)");
            else
            {
                const unsigned long long t0 = GetTickCount64();
                std::vector<uintptr_t> found;
                ScanQwords(coreVts, [&](uintptr_t p) {
                    if (found.size() < 2000)
                        found.push_back(p);
                });
                int listed = 0, kept = 0;
                for (uintptr_t c : found)
                {
                    bool inList = false;
                    for (const Movie& m : movies)
                        if (m.core == c)
                            inList = true;
                    if (inList)
                    {
                        ++listed;
                        continue;
                    }
                    if (!looksLikeCore(c))
                        continue;
                    bool known = false;
                    for (const Extra& x : extras)
                        if (x.core == c)
                            known = true;
                    if (known)
                        continue;
                    Extra x;
                    x.core = c;
                    Read(c, &x.vt);
                    extras.push_back(x);
                    ++kept;
                }
                BPVR_LOG("hud: UI player scan: %zu objects with a core vtable, %d listed (menu), %d new others, %zu others in all (%llu ms)",
                         found.size(), listed, kept, extras.size(), GetTickCount64() - t0);
                snprintf(settings::gUiScanNote, sizeof(settings::gUiScanNote), "%zu others found (+%d), %d menu; list in 2 s", extras.size(), kept,
                         listed);
                scanFileAt = GetTickCount64() + 2000; // the list after 2 s, so LIVE is known
            }
        }
        int extraLive = 0, extraChanged = 0;
        for (Extra& x : extras)
        {
            uintptr_t vt = 0;
            if (!Read(x.core, &vt) || vt != x.vt || !looksLikeCore(x.core))
            {
                x.core = 0; // freed / reused
                continue;
            }
            long long t = 0;
            if (Read(x.core + 0x390, &t) && t != x.lastT)
            {
                if (x.lastT)
                    x.changedAt = now;
                x.lastT = t;
            }
            if (x.changedAt && now - x.changedAt < 1000)
                ++extraLive;
            int cur[4] = {};
            Read(x.core + 0x328, &cur[0]);
            Read(x.core + 0x32C, &cur[1]);
            Read(x.core + 0x318, &cur[2]);
            Read(x.core + 0x31C, &cur[3]);
            if (!(x.applied && !memcmp(cur, x.ours, sizeof(cur))))
            {
                memcpy(x.base, cur, sizeof(cur)); // the game's own (new) values
                x.applied = false;
            }
            int want[4];
            memcpy(want, x.base, sizeof(want));
            if (change)
            {
                want[2] = static_cast<int>(std::lround(x.base[2] * s));
                want[3] = static_cast<int>(std::lround(x.base[3] * s));
                want[0] = x.base[0] + (x.base[2] - want[2]) / 2 + static_cast<int>(std::lround(ox * x.base[2]));
                want[1] = x.base[1] + (x.base[3] - want[3]) / 2 + static_cast<int>(std::lround(oy * x.base[3]));
                ++extraChanged;
            }
            if (memcmp(cur, want, sizeof(cur)))
            {
                Write(x.core + 0x328, want[0]);
                Write(x.core + 0x32C, want[1]);
                Write(x.core + 0x318, want[2]);
                Write(x.core + 0x31C, want[3]);
                uint8_t d = 0;
                if (Read(x.core + 0x3CC, &d))
                    Write(x.core + 0x3CC, static_cast<uint8_t>(d | 0x06u));
                if (dirtyLogs < 40)
                    x.checkAt = now + 200;
            }
            memcpy(x.ours, want, sizeof(want));
            x.applied = change;
            if (x.checkAt && now >= x.checkAt)
            {
                x.checkAt = 0;
                ++dirtyLogs;
                uint8_t d = 0;
                Read(x.core + 0x3CC, &d);
                BPVR_LOG("hud: other UI player core %p: wrote at %d, %d size %d x %d (from %d, %d %d x %d); 200 ms later dirty bits %02X (%s)",
                         reinterpret_cast<void*>(x.core), want[0], want[1], want[2], want[3], x.base[0], x.base[1], x.base[2], x.base[3], d & 0x06,
                         (d & 0x06) ? "NOT taken: nothing updated it" : "taken");
            }
        }
        extras.erase(std::remove_if(extras.begin(), extras.end(), [](const Extra& x) { return !x.core; }), extras.end());
        if (scanFileAt && now >= scanFileAt)
        {
            scanFileAt = 0;
            FILE* sf = nullptr;
            const std::string path = ModuleFolder() + "bpvr_ui_scan.txt";
            if (fopen_s(&sf, path.c_str(), "w") == 0 && sf)
            {
                fprintf(sf, "Phoenix player cores NOT in the menu list (%zu). core, vtable | LIVE (play time +0x390 moved in the last second) | "
                            "state +0x3C8, dirty +0x3CC | position, size (as written now), native size | play time\n\n",
                        extras.size());
                for (const Extra& x : extras)
                {
                    int v[6] = {};
                    uint32_t st = 0;
                    uint8_t d = 0;
                    Read(x.core + 0x328, &v[0]);
                    Read(x.core + 0x32C, &v[1]);
                    Read(x.core + 0x318, &v[2]);
                    Read(x.core + 0x31C, &v[3]);
                    Read(x.core + 0x320, &v[4]);
                    Read(x.core + 0x324, &v[5]);
                    Read(x.core + 0x3C8, &st);
                    Read(x.core + 0x3CC, &d);
                    fprintf(sf, "core %p, vt GRB.exe+%llX | %s | state %u, dirty %02X | at %d, %d size %d x %d (game's %d, %d %d x %d) native %d x %d | play "
                                "time %lld\n",
                            reinterpret_cast<void*>(x.core), static_cast<unsigned long long>(x.vt - Base()),
                            x.changedAt && now - x.changedAt < 1000 ? "LIVE" : "idle", st & 0xFF, d, v[0], v[1], v[2], v[3], x.base[0], x.base[1],
                            x.base[2], x.base[3], v[4], v[5], x.lastT);
                    FindUiStrings(0, 0, x.core, [sf](const char* where, const char* text) { fprintf(sf, "    %s: \"%s\"\n", where, text); });
                }
                fclose(sf);
                BPVR_LOG("hud: bpvr_ui_scan.txt written (%zu other UI players)", extras.size());
            }
        }
        if (!coreVts.empty() && extras.size())
            snprintf(settings::gUiScanNote, sizeof(settings::gUiScanNote), "%zu other players, %d live, %d changed", extras.size(), extraLive,
                     extraChanged);
    }
    {
        // INPUT ACTIONS (2026-12-04, user: "Can we trace where the input from the steam action goes via static?"). Static:
        // Steam Input (GRB.exe+1D4F60 / update GRB.exe+1E6A70) fills 92 digital actions per controller (toggleHud = 16), but
        // our pad is XInput; both feed the game's action layer, read by IsActive(mgr [GRB.exe+5A67238], id) GRB.exe+124CA10
        // (402 call sites; analysis/input_queries_all.txt lists every caller with its ids). Which id the HUD toggle is comes
        // from the bindings (data). 11:45 build: asking IsActive for every id 60 ms after a button change found nothing in
        // gameplay (only 0x236 in a menu) -- the per-frame cache is likely gone by then, or gameplay asks another manager.
        // So now, passively, every frame: the manager's "asked" bitmap (+0x688) and result bitmap (+0x634), 21 dwords each
        // (672 ids), ORed over the 400 ms after each button change; logged with the ids on with the buttons and not in the
        // last no-button window, and the ids asked at all (does gameplay use this manager?).
        static constexpr int kWords = 21;
        static unsigned short lastButtons = 0;
        static unsigned long long windowEnd = 0;
        static unsigned short windowButtons = 0;
        static uint32_t winOn[kWords] = {}, winAsked[kWords] = {}, baseOn[kWords] = {};
        static bool haveBase = false;
        static int actionLogs = 0;
        const unsigned short buttons = hooks::LastPadButtons();
        uintptr_t inMgr = 0;
        Read(Base() + 0x5A67238, &inMgr);
        auto flush = [&]() {
            if (!windowEnd)
                return;
            windowEnd = 0;
            auto ids = [](const uint32_t* bits, const uint32_t* minus, char* out, size_t n) {
                size_t u = 0;
                int count = 0;
                out[0] = 0;
                for (int w = 0; w < kWords; ++w)
                    for (int k = 0; k < 32; ++k)
                        if ((bits[w] >> k) & 1u && !(minus && ((minus[w] >> k) & 1u)))
                        {
                            ++count;
                            if (u + 8 < n)
                                u += snprintf(out + u, n - u, " %X", w * 32 + k);
                        }
                return count;
            };
            char extra[600], on[900], asked[1400];
            const int nExtra = ids(winOn, haveBase ? baseOn : nullptr, extra, sizeof(extra));
            const int nOn = ids(winOn, nullptr, on, sizeof(on));
            const int nAsked = ids(winAsked, nullptr, asked, sizeof(asked));
            if (actionLogs < 300)
            {
                ++actionLogs;
                BPVR_LOG("input actions: pad buttons %04X%s (400 ms, manager %p): on and not in the last no-button window (%d):%s | on (%d):%s | "
                         "asked (%d):%s",
                         windowButtons, (windowButtons & 0x0002) ? " (D-pad DOWN)" : "", reinterpret_cast<void*>(inMgr), nExtra,
                         haveBase ? extra : " (no baseline yet)", nOn, on, nAsked, asked);
            }
            if (windowButtons == 0)
            {
                memcpy(baseOn, winOn, sizeof(baseOn));
                haveBase = true;
            }
        };
        if (buttons != lastButtons)
        {
            flush();
            lastButtons = buttons;
            windowButtons = buttons;
            windowEnd = now + 400;
            memset(winOn, 0, sizeof(winOn));
            memset(winAsked, 0, sizeof(winAsked));
        }
        if (windowEnd && inMgr)
        {
            uint32_t r[kWords], a[kWords];
            if (ReadBytes(inMgr + 0x634, r, sizeof(r)) && ReadBytes(inMgr + 0x688, a, sizeof(a)))
                for (int w = 0; w < kWords; ++w)
                {
                    winOn[w] |= r[w];
                    winAsked[w] |= a[w];
                }
        }
        if (windowEnd && now >= windowEnd)
            flush();
        // HUD TOGGLE CONTEXT (2026-12-04, user: "Keep tracing 0x17C"). The 12:07 log: D-pad down's release turns on action
        // 0x17C, asked every frame, but no code passes 0x17C as a constant. The manager's structure (static,
        // analysis/inmgr_ctx.txt): [mgr+0x718] = layers (12 bytes: qword list of contexts, u16 count at +0xA; u16 layer
        // count [mgr+0x722]); a context has its id at +8 (GRB.exe+1248030 = "is context <id> pushed"), its bindings at
        // [+0x18] (u16 count +0x22; 32-byte entries: u32 action id, +4 qword list of binding objects with u16 count at +0xE,
        // +0x10 the current one) and a blocker at +0x28. Whoever pushed the context holding 0x17C is the HUD toggle's owner:
        // once it is found (again whenever it changes, 3 times at most) it is dumped, and memory is searched for
        // pointers to it, with the nearest GRB.exe pointer before each (the owner's vtable).
        static uintptr_t lastCtx = 0;
        static int ctxDumps = 0;
        if (inMgr && ctxDumps < 3)
        {
            static unsigned long long nextLook = 0;
            if (now >= nextLook)
            {
                nextLook = now + 1000;
                uintptr_t layers = 0;
                unsigned short nLayers = 0;
                uintptr_t found = 0, foundEntry = 0;
                int foundLayer = -1;
                if (Read(inMgr + 0x718, &layers) && layers && Read(inMgr + 0x722, &nLayers) && nLayers < 64)
                    for (int li = 0; li < nLayers && !found; ++li)
                    {
                        uintptr_t list = 0;
                        unsigned short n = 0;
                        if (!Read(layers + 0xC * li, &list) || !list || !Read(layers + 0xC * li + 0xA, &n) || n > 256)
                            continue;
                        for (int ci = 0; ci < n && !found; ++ci)
                        {
                            uintptr_t ctx = 0, binds = 0;
                            unsigned short nb = 0;
                            if (!Read(list + 8 * ci, &ctx) || !ctx || !Read(ctx + 0x18, &binds) || !binds || !Read(ctx + 0x22, &nb) || nb > 1024)
                                continue;
                            for (int bi = 0; bi < nb; ++bi)
                            {
                                uint32_t id = 0;
                                if (Read(binds + 32 * bi, &id) && id == 0x17C)
                                {
                                    found = ctx;
                                    foundEntry = binds + 32 * bi;
                                    foundLayer = li;
                                    break;
                                }
                            }
                        }
                    }
                if (found && found != lastCtx)
                {
                    lastCtx = found;
                    ++ctxDumps;
                    const uintptr_t imgLo = Base(), imgHi = Base() + 0x8000000;
                    auto off = [&](uintptr_t p) { return p >= imgLo && p < imgHi ? static_cast<unsigned long long>(p - imgLo) : 0ull; };
                    uintptr_t vt = 0, binds = 0;
                    int ctxId = 0;
                    unsigned short nb = 0;
                    Read(found, &vt);
                    Read(found + 8, &ctxId);
                    Read(found + 0x18, &binds);
                    Read(found + 0x22, &nb);
                    char ids[900] = "";
                    size_t u = 0;
                    for (int bi = 0; bi < nb && u + 8 < sizeof(ids); ++bi)
                    {
                        uint32_t id = 0;
                        Read(binds + 32 * bi, &id);
                        u += snprintf(ids + u, sizeof(ids) - u, " %X", id);
                    }
                    BPVR_LOG("hud toggle: action 0x17C is in context %p (layer %d), vtable GRB.exe+%llX, context id %d (0x%X), %u actions:%s", reinterpret_cast<void*>(found),
                             foundLayer, off(vt), ctxId, ctxId, nb, ids);
                    for (int k = 0; k < 0x80; k += 0x20)
                    {
                        uint64_t q[4] = {};
                        ReadBytes(found + k, q, sizeof(q));
                        BPVR_LOG("hud toggle:   context +0x%02X: %016llX %016llX %016llX %016llX", k, q[0], q[1], q[2], q[3]);
                    }
                    // In case the context is a member of its owner: the GRB.exe pointers in the 0x400 bytes before it.
                    {
                        char before[600] = "";
                        size_t v = 0;
                        for (uintptr_t a = found - 8; a + 0x400 > found && v + 40 < sizeof(before); a -= 8)
                        {
                            uintptr_t q = 0;
                            if (Read(a, &q) && q >= imgLo && q < imgHi)
                                v += snprintf(before + v, sizeof(before) - v, " -0x%llX: GRB.exe+%llX", static_cast<unsigned long long>(found - a), off(q));
                        }
                        BPVR_LOG("hud toggle:   GRB.exe pointers before the context:%s", v ? before : " none");
                    }
                    // The 0x17C entry's binding objects.
                    uintptr_t bl = 0, cur = 0;
                    unsigned short nbo = 0;
                    ReadBytes(foundEntry + 4, &bl, sizeof(bl));
                    Read(foundEntry + 0xE, &nbo);
                    Read(foundEntry + 0x10, &cur);
                    for (int k = 0; k < nbo && k < 6; ++k)
                    {
                        uintptr_t b = 0, bvt = 0;
                        if (!Read(bl + 8 * k, &b) || !b)
                            continue;
                        Read(b, &bvt);
                        uint64_t q[16] = {};
                        ReadBytes(b, q, sizeof(q));
                        BPVR_LOG("hud toggle:   binding %d%s %p vtable GRB.exe+%llX: %llX %llX %llX %llX %llX %llX %llX %llX | %llX %llX %llX %llX %llX %llX %llX %llX", k,
                                 b == cur ? " (current)" : "", reinterpret_cast<void*>(b), off(bvt), q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8],
                                 q[9], q[10], q[11], q[12], q[13], q[14], q[15]);
                    }
                    // Who points at the context: each hit and the nearest GRB.exe pointer at or before it (within 0x300).
                    const unsigned long long t0 = GetTickCount64();
                    std::vector<uintptr_t> hits;
                    ScanQwords({static_cast<uint64_t>(found)}, [&](uintptr_t p) {
                        if (hits.size() < 40)
                            hits.push_back(p);
                    });
                    BPVR_LOG("hud toggle: %zu pointers to the context (%llu ms)", hits.size(), GetTickCount64() - t0);
                    for (uintptr_t h : hits)
                    {
                        uintptr_t ownerVt = 0, at = 0;
                        for (uintptr_t a = h & ~7ull; a + 0x300 > h && a > 0x10000; a -= 8)
                        {
                            uintptr_t q = 0;
                            if (Read(a, &q) && q >= imgLo && q < imgHi)
                            {
                                ownerVt = q;
                                at = a;
                                break;
                            }
                        }
                        BPVR_LOG("hud toggle:   pointer at %p: nearest GRB.exe pointer before it %s%llX at -0x%llX (object %p?)", reinterpret_cast<void*>(h),
                                 ownerVt ? "GRB.exe+" : "none ", off(ownerVt), static_cast<unsigned long long>(ownerVt ? h - at : 0),
                                 reinterpret_cast<void*>(at));
                    }
                }
            }
        }
        // ASKER WATCH run: once, 5 s after the context is first found (in gameplay), for 3 s.
        {
            static int watchState = 2; // 0 waiting, 1 running, 2 done. Off: answered at 16:41 (caller GRB.exe+25BB250)
            static unsigned long long watchAt = 0;
            if (watchState == 0 && lastCtx && inMgr)
            {
                if (!watchAt)
                    watchAt = now + 5000;
                else if (now >= watchAt)
                {
                    const uintptr_t dw = inMgr + 0x688 + 4 * (0x17C >> 5);
                    const bool ok = asker::Start(dw, Base() + 0x124CA45);
                    BPVR_LOG("hud toggle asker: guard on manager page %p (0x17C's asked dword %p): %s", reinterpret_cast<void*>(dw & ~0xFFFull),
                             reinterpret_cast<void*>(dw), ok ? "on for 3 s" : "FAILED");
                    watchState = ok ? 1 : 2;
                    watchAt = now + 3000;
                }
            }
            else if (watchState == 1 && now >= watchAt)
            {
                asker::Stop();
                watchState = 2;
                const uintptr_t imgLo = Base(), imgHi = Base() + 0x8000000;
                BPVR_LOG("hud toggle asker: done, %ld guard hits, %ld at IsActive with id 0x17C, %d distinct callers", asker::g_hits.load(),
                         asker::g_targetHits.load(), asker::g_nCallers.load());
                char rips[900] = "";
                size_t u = 0;
                for (int i = 0; i < asker::kMaxRips && u + 48 < sizeof(rips); ++i)
                {
                    const uintptr_t r = asker::g_rips[i].load();
                    if (!r)
                        break;
                    if (r >= imgLo && r < imgHi)
                        u += snprintf(rips + u, sizeof(rips) - u, " GRB.exe+%llX x%ld", static_cast<unsigned long long>(r - imgLo), asker::g_ripCount[i].load());
                    else
                        u += snprintf(rips + u, sizeof(rips) - u, " %p x%ld", reinterpret_cast<void*>(r), asker::g_ripCount[i].load());
                }
                BPVR_LOG("hud toggle asker: instructions touching the page:%s", rips);
                for (int i = 0; i < asker::g_nCallers.load(); ++i)
                {
                    const asker::Caller& k = asker::g_callers[i];
                    char chain[700] = "";
                    size_t v = 0;
                    for (int j = 0; j < asker::kStack && v + 40 < sizeof(chain); ++j)
                        if (k.stack[j] >= imgLo && k.stack[j] < imgHi)
                            v += snprintf(chain + v, sizeof(chain) - v, " [+0x%X] GRB.exe+%llX", j * 8, static_cast<unsigned long long>(k.stack[j] - imgLo));
                    BPVR_LOG("hud toggle asker: caller %d thread %lu returns to GRB.exe+%llX; rbp %llX rsi %llX rdi %llX r12 %llX r13 %llX r14 %llX r15 %llX rcx %llX",
                             i, k.thread, static_cast<unsigned long long>(k.ret >= imgLo && k.ret < imgHi ? k.ret - imgLo : k.ret),
                             static_cast<unsigned long long>(k.regs[0]), static_cast<unsigned long long>(k.regs[1]), static_cast<unsigned long long>(k.regs[2]),
                             static_cast<unsigned long long>(k.regs[3]), static_cast<unsigned long long>(k.regs[4]), static_cast<unsigned long long>(k.regs[5]),
                             static_cast<unsigned long long>(k.regs[6]), static_cast<unsigned long long>(k.regs[7]));
                    BPVR_LOG("hud toggle asker:   caller %d stack GRB.exe pointers (from the caller's RSP):%s", i, v ? chain : " none");
                    for (int j = 0; j < 16; j += 4)
                        BPVR_LOG("hud toggle asker:   caller %d stack +0x%02X: %016llX %016llX %016llX %016llX", i, j * 8,
                                 static_cast<unsigned long long>(k.stack[j]), static_cast<unsigned long long>(k.stack[j + 1]),
                                 static_cast<unsigned long long>(k.stack[j + 2]), static_cast<unsigned long long>(k.stack[j + 3]));
                }
            }
        }
    }
    if (f)
    {
        fclose(f);
        BPVR_LOG("hud: bpvr_ui.txt written (%d UI entries, %d live)", active, live);
    }
    if (relayouts)
        BPVR_DETAIL("hud: %d UI entries re-laid out (size %.2f, offset %.0f%% %.0f%%)", relayouts, s, ox * 100.0f, oy * 100.0f);
    if (count != lastCount && watchLogs < 1500)
    {
        ++watchLogs;
        BPVR_LOG("hud watch: %u UI handles (was %u), %d listed, %d live (ADS: stance %d)", count, lastCount, active, live,
                    g_adsWant[0].load(std::memory_order_relaxed));
    }
    lastCount = count;
    movies.erase(std::remove_if(movies.begin(), movies.end(), [](const Movie& m) { return !m.seen; }), movies.end());
    snprintf(settings::gHudNote, sizeof(settings::gHudNote), "%d UI entries, %d live, %d changed", active, live, changed);
}

void SetEyeTrace(const double eyeRel[3], const double camRel[3])
{
    std::lock_guard<std::mutex> lock(g_eyeTraceMutex);
    memcpy(g_eyeTraceRel, eyeRel, sizeof(g_eyeTraceRel));
    memcpy(g_camTraceRel, camRel, sizeof(g_camTraceRel));
    g_eyeTraceTick = GetTickCount64();
}

void SetHeadPivot(const double rel[3])
{
    std::lock_guard<std::mutex> lock(g_headPivotMutex);
    memcpy(g_headPivot, rel, sizeof(g_headPivot));
    g_headPivotTick = GetTickCount64();
}

void SetLean(const float world[3], float stickX, float stickY)
{
    {
        std::lock_guard<std::mutex> lock(g_leanMutex);
        memcpy(g_leanWorld, world, sizeof(g_leanWorld));
        g_leanTick = GetTickCount64();
    }
    g_leanStickX.store(stickX, std::memory_order_relaxed);
    g_leanStickY.store(stickY, std::memory_order_relaxed);
    g_leanStickTick.store(GetTickCount64(), std::memory_order_relaxed);
}

// CROUCH IK (stereo.cpp): the headset's height change in, the body's head drop out.
void SetCrouchTarget(float dz)
{
    g_crouchDz.store(dz, std::memory_order_relaxed);
    g_crouchTick.store(GetTickCount64(), std::memory_order_relaxed);
}
float CrouchDrop() { return settings::kCrouchIk ? g_crouchDropOut.load(std::memory_order_relaxed) : 0.0f; }

bool LeanStick(float* x, float* y)
{
    if (GetTickCount64() - g_leanStickTick.load(std::memory_order_relaxed) > 250)
        return false;
    *x = g_leanStickX.load(std::memory_order_relaxed);
    *y = g_leanStickY.load(std::memory_order_relaxed);
    return *x != 0.0f || *y != 0.0f;
}

void SetCameraYaw(float yaw)
{
    g_cameraYaw.store(yaw, std::memory_order_relaxed);
    g_cameraYawTick.store(GetTickCount64(), std::memory_order_relaxed);
}

void ResetHeadNeutral() { g_resetNeutral = true; }

void SetHeadLookTarget(const float q[4])
{
    memcpy(g_headTarget, q, 4 * sizeof(float));
    g_headTargetTick = GetTickCount64();
}

bool GetSkeletonView(SkeletonView* out)
{
    std::lock_guard<std::mutex> lock(g_viewMutex);
    if (!g_view.valid)
        return false;
    *out = g_view;
    return true;
}

bool PlayerHeadPoint(uintptr_t entity, int bone, double out[3], const char** source)
{
    // The exact path only: the player's own animation component -> owner -> live pose, the head from the bone named
    // Head. (2026-12-11, user: "If we know the player why are we polling nearby skeletons?" -- the old search for
    // pose-shaped memory near the player, the fallback when the exact path failed, is no longer used: without the
    // player's pose the eyes stay on the game camera for that frame.)
    *source = "";
    double player[3];
    if (entity && ReadBytes(entity + 0x20, player, sizeof(player)) && ExactHeadPoint(entity, bone, player, out, source))
    {
        // (2026-12-12, FIRST PERSON HEAD BONE: stereo gives the hands as offsets from the Head bone -- HeadBoneEye's headPos --
        // so they go back onto the Head bone, not this head point: the gap between the two was a fixed world offset on
        // both hands and the grab point; user: "the offset from the controllers doesn't make any sense", the grip box missed.)
        const bool hbAnchor = settings::kHeadBoneView && g_headBoneAt && GetTickCount64() - g_headBoneAt < 250;
        RebaseHandTargets(hbAnchor ? g_headBonePos : out, player); // HAND REBASE: the hands onto this head point
        return true;
    }
    return false;
}

// FIRST PERSON HEAD BONE (settings::kHeadBoneView): the eyes' centre = the bone named Head + kHeadBoneEyeCm (right /
// forward / up in the model's frame: +X right, +Y forward, +Z up) turned by the head's rotation since its neutral (model
// space; the neutral taken at the first reading of this skeleton and at each recenter), placed with the character's frame.
// False (the eyes stay on the game camera) until the player's pose has been read in the last 0.2 s.
bool HeadBoneEye(uintptr_t entity, double eye[3], double headPos[3], bool readPose)
{
    double hp[3];
    const char* source = "";
    // (2026-12-12) Only one pose read per frame: the read runs the frame callback (IkFrame), and a second run measured the
    // gun bone after the first had put the game's own back -- the shots followed the game's held gun, not ours (user: only
    // the chest's direction changed where shots landed), and the hand rebase / gun drive ran twice.
    if (!entity || (readPose && !PlayerHeadPoint(entity, -1, hp, &source)))
        return false;
    const unsigned long long now = GetTickCount64();
    if (!g_headBoneAt || now - g_headBoneAt > 200)
        return false;
    static float neutral[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    static uintptr_t neutralOwner = 0;
    if (neutralOwner != g_headBoneOwner || settings::gHeadBoneNeutralReset)
    {
        BPVR_LOG("first person head bone: the head's neutral taken (%s; model rotation %.3f %.3f %.3f %.3f)",
                 neutralOwner != g_headBoneOwner ? "a new skeleton" : "recenter", g_headBoneModelRot[0], g_headBoneModelRot[1], g_headBoneModelRot[2],
                 g_headBoneModelRot[3]);
        memcpy(neutral, g_headBoneModelRot, sizeof(neutral));
        neutralOwner = g_headBoneOwner;
        settings::gHeadBoneNeutralReset = false;
    }
    const float conjN[4] = {-neutral[0], -neutral[1], -neutral[2], neutral[3]};
    float turn[4];
    QuatMul(g_headBoneModelRot, conjN, turn);
    const float off[3] = {settings::kHeadBoneEyeCm[0] * 0.01f, settings::kHeadBoneEyeCm[1] * 0.01f, settings::kHeadBoneEyeCm[2] * 0.01f};
    float m[3], w[3];
    QuatRotate(turn, off, m);
    QuatRotate(g_headBoneFrameRot, m, w);
    for (int k = 0; k < 3; ++k)
        eye[k] = g_headBonePos[k] + w[k];
    if (headPos)
        memcpy(headPos, g_headBonePos, sizeof(g_headBonePos));
    static unsigned long long nextLog = 0;
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        double player[3] = {};
        ReadBytes(entity + 0x20, player, sizeof(player));
        BPVR_DETAIL("first person head bone: eyes %.2f m above the player's position, the head's turn from neutral %.1f deg", eye[2] - player[2],
                    2.0 * std::acos(std::fmin(1.0, std::fabs(static_cast<double>(turn[3])))) * 57.29578);
    }
    return true;
}

void PoseRenderTest(uintptr_t entity, int mode)
{
    static int lastMode = 0;
    static uintptr_t lastPose = 0;
    static float written[3] = {};
    static bool haveWritten = false;
    static long long frames = 0, applied = 0;
    static unsigned long long nextLog = 0;
    if (mode != lastMode)
    {
        BPVR_LOG(mode == 1   ? "IK render test: raising every bone of the GLOBAL pose 0.3 m"
                 : mode == 2 ? "IK render test: raising the LOCAL pose's root bone 0.3 m"
                             : "IK render test off");
        lastMode = mode;
        haveWritten = false;
        frames = applied = 0;
    }
    if (mode <= 0)
        return;
    // Picks the body (and refreshes its global pose) also when first person is off -- the way to watch this test.
    double headPoint[3];
    const char* source = "";
    PlayerHeadPoint(entity, -1, headPoint, &source);
    PlayerSkeleton sk;
    if (g_chosenRef < 0 || !PlayerSkeletonFor(entity, &sk) || g_chosenRef >= sk.refCount)
        return;
    const PlayerSkeleton::Ref& r = sk.refs[g_chosenRef];
    if (!RefValid(r))
        return;
    uintptr_t pose = r.local;
    if (mode == 1 && !Read(r.instance + 0x10, &pose))
        return;
    PoseHeader h;
    float b0[3];
    if (!pose || !ReadPoseHeader(pose, &h) || h.count != r.bones || !ReadBytes(h.bones, b0, sizeof(b0)))
        return;
    if (pose != lastPose)
    {
        haveWritten = false;
        lastPose = pose;
    }
    ++frames;
    // Still holding what we wrote (the engine hasn't rewritten the pose since): leave it, or it would climb every frame.
    if (!(haveWritten && memcmp(b0, written, sizeof(b0)) == 0))
    {
        // Global: every bone (world or entity space, z up either way). Local: the root -- every other bone hangs off it.
        const int n = mode == 1 ? h.count : 1;
        for (int b = 0; b < n; ++b)
        {
            const uintptr_t at = h.bones + 0x20 * static_cast<uintptr_t>(b) + 8;
            float z = 0.0f;
            if (Read(at, &z))
                Write(at, z + 0.3f);
        }
        ReadBytes(h.bones, written, sizeof(written));
        haveWritten = true;
        ++applied;
    }
    const unsigned long long now = GetTickCount64();
    if (now >= nextLog)
    {
        nextLog = now + 5000;
        BPVR_DETAIL("IK render test %d: pose %p, raised again in %lld of %lld frames (the others still held our values)", mode,
                 reinterpret_cast<void*>(pose), applied, frames);
        frames = applied = 0;
    }
}

namespace {

constexpr uintptr_t kBackMenuVtable = 0x481E2F8, kMercBackMenuVtable = 0x481BDE0;
constexpr uintptr_t kBackMenuState = 0x1C68, kMercBackMenuState = 0x6B70, kStateActive = 0x50;
std::atomic<uintptr_t> g_stateManager{0};

bool ManagerValid(uintptr_t mgr)
{
    uintptr_t vt = 0, back = 0, vt2 = 0;
    return mgr && Read(mgr + kBackMenuState, &vt) && vt == Base() + kBackMenuVtable && Read(mgr + kBackMenuState + 8, &back) &&
           back == mgr && Read(mgr + kMercBackMenuState, &vt2) && vt2 == Base() + kMercBackMenuVtable;
}

// Finds the back-menu state object by its vtable in the game's private read-write memory.
uintptr_t ScanForManager()
{
    const uintptr_t needle = Base() + kBackMenuVtable;
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t address = 0x10000;
    std::vector<uintptr_t> buffer(0x100000 / sizeof(uintptr_t));
    while (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == sizeof(mbi))
    {
        const uintptr_t start = reinterpret_cast<uintptr_t>(mbi.BaseAddress), size = mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE)
        {
            for (uintptr_t chunk = start; chunk < start + size; chunk += 0x100000)
            {
                const size_t bytes = static_cast<size_t>(std::min<uintptr_t>(0x100000, start + size - chunk));
                if (!ReadBytes(chunk, buffer.data(), bytes))
                    continue;
                for (size_t i = 0, n = bytes / sizeof(uintptr_t); i < n; ++i)
                    if (buffer[i] == needle)
                    {
                        const uintptr_t object = chunk + i * sizeof(uintptr_t);
                        if (ManagerValid(object - kBackMenuState))
                            return object - kBackMenuState;
                    }
            }
        }
        address = start + size;
        if (address < start)
            break;
    }
    return 0;
}

// The manager through its global (manager + 0x30), when that checks out.
uintptr_t ManagerFromGlobal()
{
    uintptr_t p = 0;
    if (!Read(Base() + kStateManagerGlobal, &p) || p < 0x10000 + 0x30)
        return 0;
    return ManagerValid(p - 0x30) ? p - 0x30 : 0;
}

void MenuWatchThread()
{
    for (;;)
    {
        if (!ManagerValid(g_stateManager.load()))
        {
            if (g_stateManager.load())
                BPVR_LOG("menu watch: state-flow manager went away, searching again");
            g_stateManager.store(0);
            const unsigned long long t0 = GetTickCount64();
            uintptr_t mgr = ManagerFromGlobal();
            if (mgr)
                BPVR_LOG("menu watch: state-flow manager from the global GRB.exe+%IX", kStateManagerGlobal);
            else
                mgr = ScanForManager();
            if (mgr)
            {
                g_stateManager.store(mgr);
                BPVR_LOG("menu watch: state-flow manager %p (back menu state at +0x%IX), found in %llu ms", reinterpret_cast<void*>(mgr),
                         kBackMenuState, GetTickCount64() - t0);
            }
        }
        for (int i = 0; i < 20 && !g_skelRequested.load(); ++i)
            Sleep(g_stateManager.load() ? 100 : 250);
        if (g_skelRequested.exchange(false))
            SearchSkeleton();
    }
}

} // namespace

void StartMenuWatch()
{
    static std::once_flag once;
    std::call_once(once, [] { std::thread(MenuWatchThread).detach(); });
}

bool BackMenuOpen()
{
    const uintptr_t mgr = g_stateManager.load();
    unsigned char a = 0, b = 0;
    if (!mgr || !Read(mgr + kBackMenuState + kStateActive, &a) || !Read(mgr + kMercBackMenuState + kStateActive, &b))
        return false;
    return a != 0 || b != 0;
}

int MenuPageId()
{
    const uintptr_t mgr = g_stateManager.load();
    uintptr_t holder = 0, page = 0;
    unsigned id = 0;
    if (!mgr || !Read(mgr + 0x208, &holder) || !holder || !Read(holder + 0x08, &page))
        return -1;
    if (!page)
        return 0;
    return Read(page + 0x1C, &id) ? static_cast<int>(id & 0x7FFFFFFF) : -1;
}

const char* MenuPageName(int id)
{
    switch (id)
    {
    case 0x01: return "main menu";
    case 0x02: return "prepare campaign";
    case 0x03: return "redeploy / wait for the world";
    case 0x04: return "return to title screen";
    case 0x09: return "join session (LAN)";
    case 0x0A: return "join session";
    case 0x0B: return "PvP join session";
    case 0x0F: return "back menu";
    case 0x11:
    case 0x14: return "first-time tutorial";
    case 0x12: return "title screen";
    case 0x13: return "bivouac";
    case 0x16: return "raid join server";
    case 0x17: return "NPC conversation";
    case 0x18: return "NPC menu (the vendor's shop)";
    case 0x19: return "PvP landing";
    case 0x1A: return "PvP lobby";
    case 0x1C: return "PvP prepare game";
    case 0x24: return "PvP glance view";
    case 0x25: return "skirmish glance view";
    case 0x26: return "PvP leave session";
    case 0x27: return "PvP session check";
    case 0x28: return "Ubisoft Connect";
    case 0x2D:
    case 0x31: return "benchmark menu";
    case 0x32: return "photo mode";
    case 0x35: return "PvP incursion end";
    case 0x36: return "PvP in game";
    case 0x37: return "live patch";
    case 0x38: return "joining session";
    case 0x39: return "PvP enter session";
    case 0x3A: return "PvP map voting";
    case 0x3B: return "accept invite";
    case 0x3C: return "PvP fast load";
    case 0x4C: return "game over";
    case 0xF0: return "PvP back menu";
    default: return "not one of the states' pages (UI code: the shop?)";
    }
}

int PoseBoneCount(uintptr_t pose)
{
    unsigned short count = 0;
    return Read(pose + kPoseBoneCount, &count) ? count : 0;
}

bool BoneWorldTransform(uintptr_t pose, int bone, double pos[3], float rot[4])
{
    if (!pose || bone < 0 || bone >= PoseBoneCount(pose))
        return false;
    alignas(16) float p[4] = {}, r[4] = {};
    __try
    {
        reinterpret_cast<void (*)(uintptr_t, unsigned short, float*, float*)>(Base() + kGlobalBoneTransform)(
            pose, static_cast<unsigned short>(bone), p, r);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
    pos[0] = p[0];
    pos[1] = p[1];
    pos[2] = p[2];
    for (int i = 0; i < 4; ++i)
        rot[i] = r[i];
    return true;
}

void SetOutputSize(uintptr_t output, float width, float height)
{
    float rect[4] = {0.0f, 0.0f, width, height};
    reinterpret_cast<void (*)(uintptr_t, float*)>(Base() + kOutputSetRect)(output, rect);
}

namespace {

// A live render-settings sub-block's change observer, called the way the settings' own apply methods call it:
// observer->vfunc +0x50(hash).
bool NotifyObserver(uintptr_t observer, uint32_t hash)
{
    __try
    {
        const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(observer);
        reinterpret_cast<void (*)(uintptr_t, uint32_t)>(*reinterpret_cast<const uintptr_t*>(vtable + 0x50))(observer, hash);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// One value the DLL can force to 0. While forced, `saved` is the game's own value (it may write a new one -- a menu
// change -- which is saved and forced off again); when the toggle goes back on, the saved value is put back.
struct Forced
{
    const char* name;
    bool forcing = false;
    uint32_t saved = 0;
};

template <typename T> void ForceOff(Forced& f, uintptr_t address, bool allow, uintptr_t observer, uint32_t hash)
{
    T v = 0;
    if (!address || !Read(address, &v))
        return;
    if (!allow)
    {
        if (v != 0)
        {
            if (!f.forcing)
                BPVR_LOG("game effects: %s forced off (the game had %u)", f.name, static_cast<unsigned>(v));
            f.saved = v;
            Write<T>(address, 0);
            if (observer)
                NotifyObserver(observer, hash);
        }
        else if (!f.forcing)
            BPVR_LOG("game effects: %s off (already off in the game)", f.name);
        f.forcing = true;
    }
    else if (f.forcing)
    {
        f.forcing = false;
        if (f.saved && v == 0)
        {
            Write<T>(address, static_cast<T>(f.saved));
            if (observer)
                NotifyObserver(observer, hash);
        }
        BPVR_LOG("game effects: %s back to the game's value (%u)", f.name, static_cast<unsigned>(f.saved ? f.saved : v));
    }
}

// The quality presets' values of a field, for the log (records at +0x18 + q * 0x2A0, the live one is q = 6).
void LogPresets(uintptr_t records, const char* name, uintptr_t offset, int count)
{
    char line[600];
    int len = snprintf(line, sizeof(line), "game effects: %s presets 0-5 / live (+0x%IX, %d values):", name, offset, count);
    for (int q = 0; q <= 6 && len < 560; ++q)
    {
        len += snprintf(line + len, sizeof(line) - len, q == 6 ? " | live" : " |");
        for (int k = 0; k < count && len < 560; ++k)
        {
            uint32_t v = 0;
            Read(records + 0x18 + 0x2A0 * static_cast<uintptr_t>(q) + offset + 4 * static_cast<uintptr_t>(k), &v);
            float fv;
            memcpy(&fv, &v, sizeof(fv));
            // Small integers as integers, everything else as a float.
            if (v < 0x10000)
                len += snprintf(line + len, sizeof(line) - len, " %u", v);
            else
                len += snprintf(line + len, sizeof(line) - len, " %.3g", fv);
        }
    }
    BPVR_LOG("%s", line);
}

} // namespace

void ApplyGameEffects(bool antiAliasing, bool reflections, bool lensFlare, bool globalIllumination, bool volumetricFog,
                      bool screenSpaceShadows)
{
    static Forced fog{"volumetric fog"}, sss{"screen-space shadows"};
    static Forced aa{"anti-aliasing"}, injection{"Temporal Injection"}, ssr{"screen-space reflections"}, flare{"lens flare"},
        gi{"global illumination"};
    static bool loggedOnce = false;
    uintptr_t records = 0;
    const uintptr_t live = Read(Base() + kRenderSettingsGlobal, &records) && records ? records + 0xFD8 : 0;
    const uintptr_t display = Base() + kDisplaySettings;
    if (!loggedOnce && live)
    {
        loggedOnce = true;
        unsigned char ssrOn = 0, flareOn = 0, aaOn = 0, sharpOn = 0, ti = 0;
        float level = 0.0f;
        Read(live + 0x1AC, &ssrOn);
        Read(live + 0x1AD, &flareOn);
        Read(display + 0xC0, &aaOn);
        Read(display + 0xBF, &sharpOn);
        Read(display + 0xAC, &ti);
        Read(display + 0xB4, &level);
        BPVR_LOG("game effects as the game has them: anti-aliasing %u, Temporal Injection %u, sharpening %u (level %.2f), "
                 "screen-space reflections %u, lens flare %u (GRB.ini should agree on the first four)",
                 aaOn, ti, sharpOn, level, ssrOn, flareOn);
        // The hidden quality settings, so their scales can be read off: GI (one value), clouds (8), water (4).
        LogPresets(records, "global illumination", 0x110, 1);
        LogPresets(records, "clouds", 0xE0, 8);
        LogPresets(records, "water", 0x280, 4);
        LogPresets(records, "volumetric fog", 0x19C, 1);
        float supersampling = 0.0f;
        Read(display + 0xB0, &supersampling);
        BPVR_LOG("game effects: supersampling %.2f in the game (GRB.ini value at launch)", supersampling);
    }
    ForceOff<unsigned char>(aa, display + 0xC0, antiAliasing, 0, 0);
    ForceOff<unsigned char>(injection, display + 0xAC, antiAliasing, 0, 0);
    if (live)
    {
        ForceOff<unsigned char>(ssr, live + 0x1AC, reflections, live + 0x138, 0xF5756E4C);
        ForceOff<unsigned char>(flare, live + 0x1AD, lensFlare, live + 0x138, 0xDF1CC853);
        ForceOff<uint32_t>(gi, live + 0x110, globalIllumination, live + 0x100, 0xB2F1C35E);
        ForceOff<uint32_t>(fog, live + 0x19C, volumetricFog, live + 0x138, 0x210DD8EB);
        ForceOff<unsigned char>(sss, live + 0x1A6, screenSpaceShadows, live + 0x138, 0xB7FE1E0E);
    }
}

} // namespace bpvr::game

namespace bpvr::game {

float CurrentSupersampling()
{
    float current = 0.0f;
    Read(Base() + kDisplaySettings + 0xB0, &current);
    return current;
}

// SHOULDER SIDE: hooks.cpp's pad notes each RB press (to tell RB's swap from an automatic one).
void RbPressed() { NoteRbPress(); }

} // namespace bpvr::game
