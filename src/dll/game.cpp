#include "game.h"

#include "log.h"

#include <windows.h>

#include <algorithm>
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
bool ScoreHeader(uintptr_t p, const PoseHeader& h, const double player[3], Candidate* c, std::vector<float>* raw)
{
    *c = Candidate{};
    c->pose = p;
    c->h = h;
    raw->resize(static_cast<size_t>(c->h.count) * 8);
    if (!ReadBytes(c->h.bones, raw->data(), raw->size() * sizeof(float)))
        return false;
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
    return true;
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
    BPVR_LOG("    pose %p%s: %d bones, %s, flags %08X, origin %.2f m from the player, %d inside the body (height %.2f..%.2f m), "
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
        BPVR_LOG("head: no bone within 0.25 m of the player's position");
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
    BPVR_LOG("head: top bone %d at %.2f m (%d neighbours), head point = centroid of %d bones, %.2f m above the player's position, "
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
        BPVR_LOG("%s", line);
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
        BPVR_LOG("    owner %p: its pool's poses have %d bones, u16 [skeleton+0x62] says %u", reinterpret_cast<void*>(o), bones, skelBones);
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
        BPVR_LOG("skeleton search (fallback): no local pose near the player (%llu ms)", GetTickCount64() - t0);
        return;
    }
    for (const Found& f : poses)
        BPVR_LOG("    local pose %p, %.2f m from the player, %d bones", reinterpret_cast<void*>(f.pose), f.distance, f.count);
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
            BPVR_LOG("    pointer to local pose %p at %p: [-8] %p%s, u16 [+0x508] %u, [+8] %p%s -> %s", reinterpret_cast<void*>(f.pose),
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
            BPVR_LOG("skeleton search (fallback): candidate %d = owner %p, instance %p, local pose %p, global pose %p, %d bones", sk->refCount,
                     reinterpret_cast<void*>(owner), reinterpret_cast<void*>(inst), reinterpret_cast<void*>(f.pose), reinterpret_cast<void*>(global),
                     f.count);
        }
    }
    BPVR_LOG("skeleton search (fallback): %zu local pose(s) near the player, %zu pointer(s) to them, %d instance(s), %llu ms", poses.size(),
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
            BPVR_LOG("PATH: local pose %p = [component %u (%s) +0x%IX]", reinterpret_cast<void*>(m.pose->pose), c, vt, m.k);
        else if (depth == 1)
            BPVR_LOG("PATH: local pose %p = [[component %u (%s) +0x%X] +0x%IX]", reinterpret_cast<void*>(m.pose->pose), c, vt, off, m.k);
        else
            BPVR_LOG("PATH: local pose %p = [[[component %u (%s) +0x%X] +0x%X] +0x%IX]", reinterpret_cast<void*>(m.pose->pose), c, vt, off,
                     off2, m.k);
    }
    BPVR_LOG("skeleton search: path discovery over %zu reachable objects: %zu pointer location(s) inside one, %llu ms", reach.size(),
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
                        const bool ok = pages->Ok(inst, 0x518) && Read(inst + 0x08, &local) && ReadPoseHeader(local, &h, pages) && !h.Global() &&
                                        h.count == o.bones && Read(inst + 0x510, &count) && count == o.bones;
                        if (verbose && hits < 12)
                            BPVR_LOG("    pointer to owner %p at %p: local pose %p, bone count %u -> %s", reinterpret_cast<void*>(o.owner),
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
    BPVR_LOG("skeleton search: instances for %zu of %zu owner(s), %d pointer(s) checked, %llu ms", owners->size() - remaining, owners->size(),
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
        BPVR_LOG("skeleton search: local player %p (vtable %s), position %.2f %.2f %.2f, %u components", reinterpret_cast<void*>(entity),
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
            BPVR_LOG("    near miss %p = %s: +0x228 looks like a pose pool (%p) but none of its entries is a pose", reinterpret_cast<void*>(o),
                     where, reinterpret_cast<void*>(pool));
            return;
        }
        owners.push_back(info);
        if (verbose)
            BPVR_LOG("    animation owner %p = %s: skeleton %p, %d bones, %d pose(s) in its pool", reinterpret_cast<void*>(o), where,
                     reinterpret_cast<void*>(info.skeleton), info.bones, info.poses);
    };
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
    BPVR_LOG("skeleton search: %zu animation owner(s) reachable from the player's components, %llu ms", owners.size(), GetTickCount64() - t0);
    if (!owners.empty())
        FindInstances(&owners, &pages, verbose);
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
        BPVR_LOG("skeleton search: no animation instance found (eyes stay on the game camera; searching again in 10 s)");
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
            BPVR_LOG("first person: the global pose's bones changed in %lld of %lld frames", changed, frames);
        nextLog = now + 10000;
        frames = changed = 0;
    }
}

} // namespace

bool PlayerHeadPoint(uintptr_t entity, int bone, double out[3], const char** source)
{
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
        BPVR_LOG("IK render test %d: pose %p, raised again in %lld of %lld frames (the others still held our values)", mode,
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

void EnforceSupersampling(float value)
{
    if (!(value > 1.001f))
        return;
    const uintptr_t at = Base() + kDisplaySettings + 0xB0;
    float current = 0.0f;
    if (Read(at, &current) && current < value - 0.001f)
    {
        Write(at, value);
        BPVR_LOG("game supersampling: the game had %.2f at stereo start, set to %.2f", current, value);
    }
}

} // namespace bpvr::game
