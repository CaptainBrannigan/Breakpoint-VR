#include "game.h"

#include "log.h"
#include "settings.h"
#include "vr_input.h"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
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
    int prop = -1;
    bool weaponOn = false;
    IkHand weapon;                       // model-space target (the weapon hand's controller, HAND ROTATION)
    float cleanPropRot[4] = {0, 0, 0, 1};
    float origProp[8] = {};              // the prop's local before our first write (restored when the toggle goes off)
    bool haveOrigProp = false, propDirty = false;
    float writtenProp[3] = {};
    bool haveWrittenProp = false;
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
    float restRoot[8] = {};              // HOLD ROOT WHILE FIRING: the root's local from before the shot / aim
    bool haveRestRoot = false;
    long long rootHeld = 0;              // edit points where it was held (log)
    int gunInHandBone = -1;              // the bone with kGunInHandHash (the game's in-hand weapon bone) in this skeleton
    long long animOffApplied = 0, animOffFailed = 0; // ANIMATION OFF: edit points where the reference pose went in / didn't
    // BODY PARTS (settings::kAnimKeep): each bone's part, from the skeleton's structure (BuildBodyParts).
    std::vector<uint8_t> part;
    int hips = -1, spine = -1, chest = -1, shoulder[2] = {-1, -1};
    // BODY OFFSETS: relative edits (root position, spine turn, shoulder positions, head turn) are applied at every
    // edit point, so each remembers the local it started from and what it wrote: a bone that still holds our write
    // (not re-animated since) starts from the remembered base, not from our own result.
    struct RelEdit
    {
        bool have = false;
        float written[7] = {}, base[7] = {}; // pos xyz, rot xyzw
    };
    RelEdit relRoot, relSpine, relShoulder[2], relHead;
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
    // HAND BASE (ComputeHandBase): per hand, the bone rotation that lines the hand up with the controller.
    bool haveHandBase[2] = {};
    float handBase[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    bool haveRefHead = false;           // HEAD BASE: the head bone's model rotation in the reference pose
    float refHead[4] = {0, 0, 0, 1};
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
    s.hips = s.spine = s.chest = -1;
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
        mark(legs, 1);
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
        }
    }
}

void MeshListThread(uintptr_t entity, uintptr_t owner, uintptr_t handle, std::array<double, 3> playerPos, int boneCount, uintptr_t gunEntity,
                    uint32_t gunHash, uintptr_t gunLink, short gunBone)
{
    const double* player = playerPos.data();
    const std::string path = ModuleFolder() + "bpvr_meshes.txt";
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
// where we set it. Pieces are numbered in their order on the entity.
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
    int piece = 0;
    for (unsigned i = 0; i < count && i < 256 && piece < kMeshPieces; ++i)
    {
        uintptr_t c = 0, vt = 0;
        if (!Read(comps + 8 * static_cast<uintptr_t>(i), &c) || !c || !Read(c, &vt) || vt != meshVt)
            continue;
        uint32_t flags = 0;
        if (Read(c + 0x58, &flags))
        {
            const int slot = MeshSlot(c, piece); // MESH IDS
            const bool want = kHideBodyAll || (slot >= 0 && slot < kMeshPieces && !kMeshShown[slot]);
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
            else if (kAdsKeepBody && (flags & 4u))
                Write(c + 0x58, flags & ~4u); // ADS FROM ALIGNMENT: the game's ADS body hide undone for the pieces shown
        }
        ++piece;
    }
    snprintf(gMeshNote, sizeof(gMeshNote), "%d pieces on the player", piece);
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
bool GunBoneInGunFrame(uintptr_t gunEnt, uint32_t hash, Xf* out, int* index)
{
    static uintptr_t cachedGun = 0, cachedOwner = 0;
    static std::vector<uint16_t> parents;
    static std::vector<uint32_t> hashes;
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
                if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && Read(c, &vt) && vt == Base() + 0x4645E28)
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
void TraceStage(int bit, const char* what, long long code); // FIRE TRACE, below
std::atomic<unsigned long long> g_raiseUntil{0}; // SKIP RAISE (HookedPoint): extra graph steps until this tick
std::atomic<unsigned long long> g_bodyHoldUntil{0}; // HOLD ROOT WHILE FIRING: firing / aiming + 1.5 s
std::atomic<long long> g_raiseExtraCalls{0};
std::mutex g_adsShiftMutex;             // ADS HEAD HOLD: the body moved under the held head (world, m)
float g_adsShiftWorld[3] = {};
unsigned long long g_adsShiftTick = 0;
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

void FireGateFrame(uintptr_t item, uintptr_t entity, uintptr_t comp)
{
    {
        // HOLD ROOT WHILE FIRING: the window -- the VR trigger, LT (ours or the controller's) or the game's ADS flag,
        // and 1.5 s after the last of them.
        vrinput::PadState hp;
        const bool havePad = vrinput::GetPad(&hp);
        uintptr_t ads = 0;
        if (entity)
            Read(entity + 0x148, &ads);
        if (item && ((havePad && (hp.rightTrigger > 100 || hp.leftTrigger > 100)) || AdsWanted() || ads))
            g_bodyHoldUntil.store(GetTickCount64() + 1500, std::memory_order_relaxed);
    }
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
    // SKIP RAISE window (HookedPoint): a fire pull until its shot, an ADS press (LT, ours or the controller's) until
    // the game's ADS flag; 0.6 s at most.
    {
        static bool ltWas = false, firePending = false, adsPending = false;
        static unsigned long long fireAt = 0, adsAt = 0;
        static long long fireShots = 0, callsAt = 0;
        static int logs = 0;
        const bool lt = (havePad && pad.leftTrigger > 100) || AdsWanted();
        if (down && !wasDown && item)
        {
            firePending = true;
            fireAt = now;
            fireShots = g_shotsTotal.load();
            callsAt = g_raiseExtraCalls.load();
        }
        if (lt && !ltWas && !hd)
        {
            adsPending = true;
            adsAt = now;
            callsAt = g_raiseExtraCalls.load();
        }
        ltWas = lt;
        if (firePending && (g_shotsTotal.load() != fireShots || now - fireAt > 600))
        {
            firePending = false;
            if (settings::kRaiseFastForward > 0 && logs++ < 60)
                BPVR_LOG("skip raise: shot %s %llu ms after the pull (%lld extra animation updates)", g_shotsTotal.load() != fireShots ? "fired" : "NOT fired",
                         now - fireAt, g_raiseExtraCalls.load() - callsAt);
        }
        if (adsPending && (hd || !lt || now - adsAt > 600))
        {
            adsPending = false;
            if (settings::kRaiseFastForward > 0 && logs++ < 60)
                BPVR_LOG("skip raise: ADS %s %llu ms after the press (%lld extra animation updates)", hd ? "on" : "not on", now - adsAt,
                         g_raiseExtraCalls.load() - callsAt);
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
    GunAim a;
    {
        std::lock_guard<std::mutex> lock(g_aimMutex);
        a = g_gunAim;
    }
    const unsigned long long now = GetTickCount64();
    float best = -1.0f;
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
            }
        }
    }
    const bool was = g_adsWanted.load();
    const float tol = kAdsAlignCm * 0.01f;
    const bool want = best >= 0.0f && best <= (was ? tol * 1.5f : tol);
    if (want != was)
    {
        g_adsWanted.store(want);
        static int logged = 0;
        if (logged++ < 60)
            BPVR_LOG("ads from alignment: %s (the %s eye %.1f cm from the sight line)", want ? "aligned, holding LT" : "released",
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
        if (Read(comps + 8 * static_cast<uintptr_t>(i), &c) && c && Read(c, &vt) && vt == ownerVt)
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
    const bool animOff = settings::kAnimationOff;
    const bool bodyEdits = BodyEditsOn() || s.relRoot.have || s.relSpine.have || s.relShoulder[0].have || s.relShoulder[1].have || s.relHead.have;
    if (!capture && !(s.headOn || s.armsOn || s.weaponOn || s.propDirty || animOff || bodyEdits))
        return;
    uintptr_t pose = 0;
    PoseHeader h;
    if (!Read(s.owner + 0x1F8, &pose) || !ReadExactPose(pose, &h) || h.count != static_cast<int>(s.parents.size()) || !h.Global())
        return;
    static std::vector<float> raw, model;
    raw.resize(static_cast<size_t>(h.count) * 8);
    if (!ReadBytes(h.bones, raw.data(), raw.size() * sizeof(float)))
        return;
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
        if (ok)
        {
            // BODY PARTS: the parts ticked under "Animation off: keep" keep the animation's values.
            const bool parts = static_cast<int>(s.part.size()) == h.count;
            for (int b = 1; b < h.count; ++b)
                if (!parts || !settings::kAnimKeep[s.part[b]])
                    memcpy(&raw[8 * static_cast<size_t>(b)], &ref[8 * static_cast<size_t>(b)], 8 * sizeof(float));
            // HIPS HEIGHT ONLY (settings::kHipsHeightOnly, 2026-11-29; user: with Animation off "there is some other pose
            // work that still affects the torso ... a slight amount of animation ... on movement"). The torso's hip
            // bone (the root's child on the spine chain) is in the Root part, so with Root kept it carried its whole
            // animation -- the walk sway, lean, the ADS dip -- and the reference torso rode on it. Kept, it now takes
            // only its animated HEIGHT (crouch / prone); its rotation and the rest of its position are the reference's.
            if (parts && settings::kHipsHeightOnly && s.hips > 0 && s.hips < h.count && settings::kAnimKeep[s.part[s.hips]])
            {
                float* hp = &raw[8 * static_cast<size_t>(s.hips)];
                const float* rp = &ref[8 * static_cast<size_t>(s.hips)];
                const float z = hp[2];
                memcpy(hp, rp, 8 * sizeof(float));
                hp[2] = z;
            }
            ok = WriteBytes(h.bones + 0x20, raw.data() + 8, (raw.size() - 8) * sizeof(float));
            // HOLD ROOT WHILE FIRING (settings::kHoldRootWhileFiring, 2026-12-02; user: with the keeps off, hip fire still
            // moves "the whole capsule back and slightly rotating right" -- the root bone, the one bone Animation off
            // never replaces, and everything rides it). While firing / aiming and 1.5 s after (g_bodyHoldUntil), the
            // root keeps its value from just before; otherwise its current value is remembered.
            if (settings::kHoldRootWhileFiring && settings::FirstPersonFeatures())
            {
                if (GetTickCount64() >= g_bodyHoldUntil.load(std::memory_order_relaxed))
                {
                    memcpy(s.restRoot, raw.data(), sizeof(s.restRoot));
                    s.haveRestRoot = true;
                }
                else if (s.haveRestRoot)
                {
                    memcpy(raw.data(), s.restRoot, sizeof(s.restRoot));
                    WriteBytes(h.bones, raw.data(), sizeof(s.restRoot));
                    ++s.rootHeld;
                }
            }
        }
        if (ok)
            ++s.animOffApplied;
        else
            ++s.animOffFailed;
    }
    WalkParents(s.parents, raw, &model);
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
            if (!s.haveOrigProp && !s.propDirty)
            {
                memcpy(s.origProp, &raw[8 * static_cast<size_t>(s.prop)], sizeof(s.origProp));
                s.haveOrigProp = true;
            }
        }
        s.cleanTick = GetTickCount64();
    }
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
        float body[3] = {settings::kBodyRight, settings::kBodyForward, settings::kBodyUp};
        // ADS HEAD HOLD (stereo.cpp HeadAnchor): live 14:19, the game's aim pose drops the upper body ~17 cm back, 6 down
        // and 7 right as soon as LT is pressed (legs / hips kept animated); with the eyes and the hands held, the arms
        // reached up and left from the dropped shoulders. The hold's held - live head point (world) moves the root by
        // the same, so the body stays under the eyes; the head point has it taken off like the other body offsets.
        {
            std::lock_guard<std::mutex> lock(g_adsShiftMutex);
            if (g_adsShiftTick && GetTickCount64() - g_adsShiftTick < 250)
            {
                float inv[4], m[3];
                QConj(s.frameRot, inv);
                QuatRotate(inv, g_adsShiftWorld, m);
                for (int k = 0; k < 3; ++k)
                    body[k] += m[k];
            }
        }
        const bool bodyOn = body[0] != 0.0f || body[1] != 0.0f || body[2] != 0.0f;
        // Root (no parent: its local is in the character's frame). The head point gets it taken off (ExactHeadPoint),
        // so the view stays and the body moves under it (MOHW).
        bool moved = applyRel(s.relRoot, 0, bodyOn, [&](const float* base, float* out) {
            for (int k = 0; k < 3; ++k)
                out[k] = base[k] + body[k];
        });
        for (int k = 0; k < 3; ++k)
            s.bodyOffApplied[k] = bodyOn ? body[k] : 0.0f;
        s.bodyOffTick = GetTickCount64();
        // Torso turn: the spine (the hips' child toward the chest) about the character's up, at its own pivot.
        const float turn = settings::kTorsoTurnDeg * 0.0174533f;
        if (s.spine >= 0 && s.hips >= 0)
            moved |= applyRel(s.relSpine, s.spine, turn != 0.0f, [&](const float* base, float* out) {
                const float q[4] = {0.0f, 0.0f, std::sin(0.5f * turn), std::cos(0.5f * turn)};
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
        // Shoulders: outward (away from the body), up, forward in the character's frame.
        bool shouldersMoved = false;
        for (int side = 0; side < 2; ++side)
        {
            const int b = s.shoulder[side];
            const float off[3] = {(side ? 1.0f : -1.0f) * settings::kShoulderOutCm[side] * 0.01f, settings::kShoulderForwardCm[side] * 0.01f,
                                  settings::kShoulderUpCm[side] * 0.01f};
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
            float e[4];
            NeckOffset(e);
            const bool neckOn = !s.headOn && (settings::kNeckPitchDeg != 0.0f || settings::kNeckYawDeg != 0.0f || settings::kNeckRollDeg != 0.0f);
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
    if (s.headOn && s.haveNeutral && s.head >= 0 && s.neck >= 0)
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
    bool armsEdited = false;
    if (s.armsOn)
        for (int side = 0; side < 2; ++side)
            if (s.target[side].valid)
                armsEdited |= ArmIk(s, side, model, raw, h.bones);
    edited |= armsEdited;
    const int propParent = s.prop >= 0 ? s.parents[s.prop] : 0xFFFF;
    // The socket goes to the controller only without the arm IK; with it, Prop_RightHand rides the IK'd hand.
    const bool socketOn = s.weaponOn && !s.armsOn;
    if (socketOn && s.weapon.valid && propParent != 0xFFFF)
    {
        if (armsEdited)
            WalkParents(s.parents, raw, &model); // the hand (the prop's parent) moved
        const float* pp = &model[8 * static_cast<size_t>(propParent)];
        float inv[4], rel[3], lpos[3], lrot[4];
        QConj(pp + 4, inv);
        for (int k = 0; k < 3; ++k)
            rel[k] = s.weapon.pos[k] - pp[k];
        QuatRotate(inv, rel, lpos);
        QuatMul(inv, s.weapon.rotValid ? s.weapon.rot : &model[8 * static_cast<size_t>(s.prop) + 4], lrot);
        WriteLocalPos(h.bones, raw, s.prop, lpos);
        edited |= WriteLocalRot(h.bones, raw, s.prop, lrot);
        memcpy(s.writtenProp, lpos, sizeof(lpos));
        s.haveWrittenProp = true;
        s.propDirty = true;
    }
    else if (!socketOn && s.propDirty && s.haveOrigProp && s.prop >= 0)
    {
        // Toggled off: the prop's own local back (the graph may not rewrite it).
        WriteLocalPos(h.bones, raw, s.prop, s.origProp);
        WriteLocalRot(h.bones, raw, s.prop, s.origProp + 4);
        s.propDirty = false;
        s.haveWrittenProp = false;
    }
    // GUN DRIVE (IkFrame): only after the last stage, so the game's graph and IK never see it; the game's own local is
    // kept (the first write since the last put-back) for the frame callback to restore.
    bool gunDriven = false;
    const int gb = s.gunDriveBone;
    if (point == 6 && s.weaponOn && gb >= 0 && gb < h.count && s.gunAttach >= 0 && s.gunAttach < h.count && s.parents[gb] != 0xFFFF)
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
        const Xf local = XfMul(XfInv(parent), root);
        WriteLocalPos(h.bones, raw, gb, local.p);
        gunDriven = WriteLocalRot(h.bones, raw, gb, local.q);
        memcpy(s.gunWritten, &raw[8 * static_cast<size_t>(gb)], sizeof(s.gunWritten));
        ++s.gunDrives;
        edited |= gunDriven;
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
                    if (socketOn)
                        mirror(s.prop);
                    if (gunDriven)
                        mirror(gb);
                }
                ++s.mirrored;
            }
        }
    }
    if (edited && capture)
        ++s.edits;
    // AFTER US (frame callback): the local pose as this point left it.
    s.lastRaw = raw;
    s.lastRawPoint = point;
    s.lastRawTick = GetTickCount64();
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
    const bool rtEdge = rt && !rtWas, ltEdge = lt && !ltWas;
    rtWas = rt;
    ltWas = lt;
    if (!active && windows < 8 && (rtEdge || ltEdge) && static_cast<int>(model.size()) == n * 8)
    {
        active = true;
        ++windows;
        kind = rtEdge ? "hip / trigger pull" : "ADS press";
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
    if (static_cast<int>(model.size()) == n * 8 && a.size() < 120)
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
        double wp[3] = {};
        if (entity)
            ReadBytes(entity + 0x20, wp, sizeof(wp));
        entX.push_back(wp[0]);
        entY.push_back(wp[1]);
        entZ.push_back(wp[2]);
    }
    if (now - t0 < 700)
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
EvalFn g_origPoint[kEditPoints] = {};
// The order the points ran in during the last full frame (point 0 to the next point 0).
int g_order[32] = {}, g_orderCount = 0, g_lastOrder[32] = {}, g_lastOrderCount = 0;

// SKIP RAISE (settings::kRaiseFastForward, 2026-11-29, user: "why don't we just cancel the animation that plays for
// them and immediately trigger their states?"). Hip fire from the relaxed stance waits ~320 ms and ADS ~350 ms for the
// shouldering animation (every weapon gate open meanwhile; the ADS flag [player+0x148] sets at its end), so the game
// logic waits on the animation graph's own progress. The graph advances in the animation component's main update
// (slot +0x270 -> GRB.exe+AFBC30(comp, 0); the step = the WORLD clock's dt, [[comp+0x10]+0x18]+0xF50, shared by
// everything, so not scaled). So while a raise is pending (from a fire pull / an ADS press until the shot or the ADS
// flag, at most 0.6 s), that update runs kRaiseFastForward extra times per frame for the player only: the transition
// plays out in a frame or two and the graph's own "raised" sends the game on. The nested points skip our edits.
thread_local bool g_inRaiseStep = false;

template <int P>
uintptr_t HookedPoint(void* o, void* a, void* b, void* c)
{
    const uintptr_t r = g_origPoint[P](o, a, b, c);
    if (g_inRaiseStep)
        return r; // an extra step of SKIP RAISE: no edits in between
    const VtableHook& hook = kPointObject[P] == 0 ? g_graphHook : kPointObject[P] == 1 ? g_compHook : g_clipHook;
    if (reinterpret_cast<uintptr_t>(o) == hook.object.load(std::memory_order_relaxed))
    {
        if (P == 2 && settings::kRaiseFastForward > 0 && GetTickCount64() < g_raiseUntil.load(std::memory_order_relaxed))
        {
            g_inRaiseStep = true;
            for (int k = 0; k < settings::kRaiseFastForward && k < 12; ++k)
                g_origPoint[P](o, a, b, c);
            g_inRaiseStep = false;
            g_raiseExtraCalls.fetch_add(settings::kRaiseFastForward, std::memory_order_relaxed);
        }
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
    if (owner != loggedOwner)
    {
        loggedOwner = owner;
        BPVR_LOG("pose edits: clip-sampler component (vtable GRB.exe+4646950, +0x148 = the owner) %s %p", clip ? "found:" : "NOT found on the entity",
                 reinterpret_cast<void*>(clip));
    }
    return g;
}

// Game thread: the head target from stereo (SetHeadLookTarget) and the controllers (SetHandTargets), in the world.
float g_headTarget[4] = {0, 0, 0, 1};
unsigned long long g_headTargetTick = 0;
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
    const bool headOn = settings::kHeadFollowsHeadset, armsOn = settings::kArmIk, weaponOn = settings::kWeaponToController;
    const bool meshList = settings::ConsumeMeshListButton();
    if (!headOn && !armsOn && !weaponOn && !settings::kAnimationOff && !BodyEditsOn() && !meshList)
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
            const char* names[2][3] = {{"LeftArm", "LeftForeArm", "LeftHand"}, {"RightArm", "RightForeArm", "RightHand"}};
            for (int side = 0; side < 2; ++side)
            {
                s.arm[side] = BoneByName(names[side][0], n);
                s.fore[side] = BoneByName(names[side][1], n);
                s.hand[side] = BoneByName(names[side][2], n);
            }
            BPVR_LOG("pose edits: owner %p, %d bones, Head %d (neck %d); left arm %d / %d / %d, right arm %d / %d / %d; Prop_RightHand %d, the "
                     "game's in-hand weapon bone %d",
                     reinterpret_cast<void*>(owner), n, s.head, s.neck, s.arm[0], s.fore[0], s.hand[0], s.arm[1], s.fore[1], s.hand[1], s.prop,
                     s.gunInHandBone);
            BuildBodyParts(s, n);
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
        s.animShare = settings::kHeadRotationStrength; // with the head lock: how much animation stays on the head (user)
        if (g_headTargetTick && now - g_headTargetTick < 250)
        {
            float bInv[4], rel[4];
            QConj(frame.rot, bInv);
            QuatMul(bInv, g_headTarget, rel);
            NormalizeQuat(rel);
            if (rel[3] < 0.0f)
                for (float& v : rel)
                    v = -v;
            const float angle = 2.0f * std::acos(std::min(1.0f, rel[3])) * 57.29578f;
            if (angle > settings::kHeadLookMaxDeg)
                QScale(rel, settings::kHeadLookMaxDeg / angle, rel);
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
    // WEAPON SOCKET (no arm IK): Prop_RightHand at the weapon hand's controller, turned like that hand (HAND ROTATION).
    s.weaponOn = weaponOn && hooked && s.prop >= 0;
    const int wside = settings::kLeftHanded ? 0 : 1;
    s.weapon.valid = false;
    if (s.prop >= 0 && handsFresh && g_worldHand[wside].valid)
    {
        float bInv[4], rel[3], cpos[3], crot[4], hr[4];
        QConj(frame.rot, bInv);
        for (int k = 0; k < 3; ++k)
            rel[k] = static_cast<float>(g_worldHand[wside].pos[k] - player[k]);
        QuatRotate(bInv, rel, cpos);
        QuatMul(bInv, g_worldHand[wside].rot, crot);
        NormalizeQuat(crot);
        memcpy(s.weapon.pos, cpos, sizeof(cpos));
        QEuler(settings::kHandPitchDeg[wside], settings::kHandYawDeg[wside], settings::kHandRollDeg[wside], hr);
        {
            float ch[4];
            QuatMul(crot, hr, ch);
            if (s.haveHandBase[wside])
                QuatMul(ch, s.handBase[wside], s.weapon.rot);
            else
                memcpy(s.weapon.rot, ch, sizeof(ch));
        }
        NormalizeQuat(s.weapon.rot);
        s.weapon.rotValid = true;
        s.weapon.valid = true;
    }
    // THE GUN (above ApplyPoseEdits): the weapon entity and the bone its attachment hangs from, read every frame (the
    // link changes when the gun is drawn or slung) and logged on every change.
    s.entity = entity;
    memcpy(s.frameRot, frame.rot, sizeof(s.frameRot));
    GunPath gun;
    const bool haveGun = FindGun(entity, &gun);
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
    static int propChecked = 0, propHeld = 0, measured = 0, gunChecked = 0, gunHeld = 0, gunNodeN = 0;
    static double handDist[2] = {}, gunDist = 0.0, gunNodeDist = 0.0;
    const bool socketOnNow = s.weaponOn && !s.armsOn; // ApplyPoseEdits places the socket only without the arm IK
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
            ShotMotionCapture(s, entity, n, model, frame);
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
            if (socketOnNow && s.haveWrittenProp)
            {
                ++propChecked;
                const float* lp = &raw[8 * static_cast<size_t>(s.prop)];
                if (std::fabs(lp[0] - s.writtenProp[0]) + std::fabs(lp[1] - s.writtenProp[1]) + std::fabs(lp[2] - s.writtenProp[2]) < 1e-4f)
                    ++propHeld;
            }
            if (s.target[0].valid && s.target[1].valid && s.hand[0] >= 0 && s.hand[1] >= 0 && (!socketOnNow || s.weapon.valid))
            {
                ++measured;
                for (int side = 0; side < 2; ++side)
                    handDist[side] += dist(s.hand[side], s.target[side].pos);
                if (socketOnNow)
                    gunDist += dist(s.prop, s.weapon.pos);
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
    FireGateFrame(haveGun ? gun.item : 0, entity, haveGun ? gun.comp : 0);
    NoRecoilFrame(); // NO RECOIL: after the game's update ran the recoil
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
                     "order: %s",
                     s.calls, s.edits, s.headOn ? "on" : "off", s.armsOn ? "on" : "off", s.weaponOn ? "on" : "off", s.target[0].valid ? "tracked" : "-",
                     s.target[1].valid ? "tracked" : "-", points, order);
            BPVR_LOG("pose edits: model-space pose [owner+0x200]: %d bones, flags %08X (%s); our edits mirrored into it %lld times", s.modelCount,
                     s.modelFlags, s.modelCount < 0 ? "not read" : (s.modelFlags & 0x4000000) ? "parent-relative" : "model space", s.mirrored);
            s.mirrored = 0;
            if (settings::kAnimationOff || s.animOffApplied || s.animOffFailed)
                BPVR_LOG("animation off: the reference pose [owner+0x1F0] written at %lld edit points, not at %lld (missing, other size or "
                         "not parent-relative); the root held (firing / aiming) at %lld",
                         s.animOffApplied, s.animOffFailed, s.rootHeld);
            s.animOffApplied = s.animOffFailed = s.rootHeld = 0;
            if (s.armsOn)
                for (int side = 0; side < 2; ++side)
                    BPVR_LOG("arm IK %s (%s): solved %lld, failed %lld, reach %.2f of the arm; our forearm still in the pose at the frame "
                             "callback in %d of %d checks",
                             side ? "right" : "left", settings::gIkHandNote[side], s.ikSolved[side], s.ikFailed[side], s.ikReach[side],
                             ikHeld[side], ikChecked[side]);
            if (socketOnNow)
                BPVR_LOG("weapon socket (%s): our gun socket still in the pose at the frame callback in %d of %d checks", settings::gWeaponNote,
                         propHeld, propChecked);
            if (measured)
                BPVR_LOG("at the frame callback (avg of %d): left hand %.2f m, right hand %.2f m from their targets", measured, handDist[0] / measured,
                         handDist[1] / measured);
            if (measured && socketOnNow)
                BPVR_LOG("at the frame callback: gun socket %.2f m from the %s controller", gunDist / measured, wside ? "right" : "left");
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
        propChecked = propHeld = measured = 0;
        handDist[0] = handDist[1] = gunDist = 0.0;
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
        // A new owner (load, respawn): test the readings, keep the first that is a body standing on the player's
        // position. Through the parents first: [owner+0x1F8] is the parent-relative pose (live 12:39: through the
        // parents 0.00..1.92 m, all 588 bones in the body; origin + rotation -0.96..0.96 m also passed the plain body
        // test -- the bones' offsets from their parents, around the feet -- and put the eyes at the floor).
        e = ExactPose{};
        e.owner = owner;
        e.count = lh.count;
        const bool haveParents = SkeletonParents(local, lh.count, &e.parents);
        Candidate c[3];
        ScoreRaw(local, worldH, raw, player, &c[0]);
        ScoreRaw(local, modelH, raw, player, &c[1]);
        if (haveParents)
        {
            WalkParents(e.parents, raw, &model);
            ScoreRaw(local, modelH, model, player, &c[2]);
        }
        e.mode = -2;
        e.retryAt = now + 2000;
        static const int order[3] = {2, 0, 1};
        for (int m : order)
            if (e.mode < 0 && (m < 2 || haveParents) && IsBody(c[m]) && c[m].low > -0.3 && c[m].low < 0.3 &&
                ChooseHead(c[m], m == 2 ? model : raw, player, &e.head, true) > 0)
                e.mode = m;
        if (!retry || e.mode >= 0) // a failed retry (every 2 s) stays quiet
            BPVR_LOG("first person (exact path): local pose %p, %d bones, flags %08X, parents %s. Inside the body / height: as world %d, "
                 "%.2f..%.2f m; origin + rotation %d, %.2f..%.2f m; through the parents %d, %.2f..%.2f m -> %s",
                 reinterpret_cast<void*>(local), lh.count, lh.flags, haveParents ? "read" : "NOT read", c[0].inside,
                 c[0].inside ? c[0].low : 0.0, c[0].inside ? c[0].high : 0.0, c[1].inside, c[1].inside ? c[1].low : 0.0,
                 c[1].inside ? c[1].high : 0.0, c[2].inside, c[2].inside ? c[2].low : 0.0, c[2].inside ? c[2].high : 0.0,
                 e.mode == 0 ? "following it as world positions" : e.mode == 1 ? "following it through its origin"
                 : e.mode == 2 ? "following it through the parents" : "none is a body standing on the player's position");
        if (e.mode >= 0)
            BPVR_LOG("first person (exact path): head point = centroid of %d bones around bone %d", e.head.count, e.head.top);
        static bool dumped = false;
        if (!dumped)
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
            bonesModel = &model;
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

void SetHandTargets(const bool valid[2], const double pos[2][3], const float rot[2][4])
{
    for (int side = 0; side < 2; ++side)
    {
        g_worldHand[side].valid = valid[side];
        memcpy(g_worldHand[side].pos, pos[side], sizeof(g_worldHand[side].pos));
        memcpy(g_worldHand[side].rot, rot[side], sizeof(g_worldHand[side].rot));
    }
    g_handTick = GetTickCount64();
}

void SetEyeWorld(const double eyes[2][3])
{
    memcpy(g_eyeWorld, eyes, sizeof(g_eyeWorld));
    g_eyeTick = GetTickCount64();
}

bool AdsWanted() { return settings::kAdsFromAlignment && g_adsWanted.load(std::memory_order_relaxed); }

void SetAdsBodyShift(const double world[3])
{
    std::lock_guard<std::mutex> lock(g_adsShiftMutex);
    for (int k = 0; k < 3; ++k)
        g_adsShiftWorld[k] = static_cast<float>(world[k]);
    g_adsShiftTick = GetTickCount64();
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
    {
        // The exact path first (the animation component's owner and its live pose); the old search's skeleton after.
        double player[3];
        if (entity && ReadBytes(entity + 0x20, player, sizeof(player)) && ExactHeadPoint(entity, bone, player, out, source))
            return true;
        // A pose source picked by hand (skeleton tools) that is empty: the game camera, not the old search.
        if (settings::kPoseSource >= 0)
            return false;
    }
    Tested* tested = g_tested;
    g_chosenRef = -1;
    *source = "";
    PlayerSkeleton sk;
    double player[3];
    if (!PlayerSkeletonFor(entity, &sk) || !ReadBytes(entity + 0x20, player, sizeof(player)))
        return false;
    for (int i = 0; i < sk.refCount; ++i)
    {
        const PlayerSkeleton::Ref& r = sk.refs[i];
        Tested& t = tested[i];
        if (t.instance != r.instance)
            t = Tested{};
        t.instance = r.instance;
        if (t.done && !t.body)
            continue; // not a body: don't ask the engine for its pose every frame
        if (!RefValid(r))
            continue;
        // The animated skeleton, fresh: GetGlobalPose converts only when the local pose is dirty.
        const uintptr_t g = EngineGlobalPose(r.instance);
        PoseHeader gh, lh;
        if (!g || !ReadPoseHeader(g, &gh) || !gh.Global() || gh.count != r.bones || !ReadPoseHeader(r.local, &lh))
            continue;
        if (!t.done || t.global != g)
        {
            t.global = g;
            TestGlobal(&t, g, gh, lh, player);
            if (!t.body)
                continue;
        }
        if (Centroid(InSpace(gh, lh, t.space), t.head.bones, t.head.count, bone < r.bones ? bone : -1, out))
        {
            *source = bone >= 0 && bone < r.bones ? "one bone of the player's global pose" : "the head point of the player's global pose";
            g_chosenRef = i;
            CountRefresh(g);
            return true;
        }
    }
    return false;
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

} // namespace bpvr::game
