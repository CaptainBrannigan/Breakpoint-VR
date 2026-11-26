// Offline check of the skeleton search (src/dll/game.cpp) on synthetic poses laid out like the game's:
// a global body pose (world bones, origin 0), the same body as a local pose (origin + rotation), a held weapon
// (62 bones, origin near the player) and a far-away pose. Build: build_skeleton_test.ps1.
#include <array>

#include "../dll/game.cpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace bpvr::game;

namespace {

int g_failures = 0;
void Check(bool ok, const char* what)
{
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        ++g_failures;
}

struct FakePose
{
    alignas(16) unsigned char header[0x300] = {};
    std::vector<float> bones; // 8 floats per bone
    void Set(const double origin[3], const float q[4], bool global, const std::vector<std::array<float, 3>>& positions)
    {
        bones.assign(positions.size() * 8, 0.0f);
        for (size_t i = 0; i < positions.size(); ++i)
        {
            bones[8 * i + 0] = positions[i][0];
            bones[8 * i + 1] = positions[i][1];
            bones[8 * i + 2] = positions[i][2];
            bones[8 * i + 7] = 1.0f; // bone rotation w
        }
        memcpy(header, origin, 3 * sizeof(double));
        memcpy(header + 0x20, q, 4 * sizeof(float));
        const uint32_t flags = global ? (1u << 26) : 0u;
        memcpy(header + kPoseFlags, &flags, sizeof(flags));
        const uintptr_t p = reinterpret_cast<uintptr_t>(bones.data());
        memcpy(header + kPoseBones, &p, sizeof(p));
        const unsigned short count = static_cast<unsigned short>(positions.size());
        memcpy(header + kPoseBoneCount, &count, sizeof(count));
    }
    uintptr_t Address() const { return reinterpret_cast<uintptr_t>(header); }
};

// A standing character in entity space (feet at 0, facing +Y): legs, spine, arms, neck, skull, a dense face, and a
// backpack antenna that sticks up higher than the head behind it.
std::vector<std::array<float, 3>> Body(double* faceCentre)
{
    std::vector<std::array<float, 3>> b;
    for (int i = 0; i < 10; ++i) // legs
    {
        b.push_back({-0.12f, 0.0f, 0.1f * i});
        b.push_back({0.12f, 0.0f, 0.1f * i});
    }
    for (int i = 0; i < 6; ++i) // spine 1.0 .. 1.5
        b.push_back({0.0f, -0.02f, 1.0f + 0.1f * i});
    for (int side = -1; side <= 1; side += 2) // arms: shoulder, elbow, hand, fingers (hands forward holding a rifle)
    {
        b.push_back({0.2f * side, 0.0f, 1.45f});
        b.push_back({0.3f * side, 0.15f, 1.2f});
        b.push_back({0.15f * side, 0.45f, 1.25f});
        for (int f = 0; f < 5; ++f)
            b.push_back({0.15f * side + 0.01f * f, 0.5f, 1.25f});
    }
    b.push_back({0.0f, 0.0f, 1.58f}); // neck
    b.push_back({0.0f, 0.0f, 1.65f}); // head (skull base)
    b.push_back({0.0f, 0.0f, 1.80f}); // head top
    double sum[3] = {};
    int n = 0;
    for (int i = 0; i < 40; ++i) // face: brows, eyes, nose, cheeks, lips
    {
        const float x = -0.05f + 0.1f * (i % 8) / 7.0f, z = 1.62f + 0.11f * (i / 8) / 4.0f;
        b.push_back({x, 0.09f, z});
        sum[0] += x;
        sum[1] += 0.09;
        sum[2] += z;
        ++n;
    }
    for (int k = 0; k < 3; ++k)
        faceCentre[k] = sum[k] / n;
    b.push_back({0.05f, -0.25f, 1.6f}); // antenna base on the backpack
    b.push_back({0.05f, -0.25f, 2.0f}); // antenna tip, above the head
    return b;
}

void Rotate(const float q[4], const float v[3], double out[3])
{
    PoseHeader h{};
    memcpy(h.rot, q, sizeof(h.rot));
    BoneWorld(h, v, out);
}

} // namespace

int main()
{
    const double player[3] = {-3836.80, 3052.26, 459.09};
    double face[3];
    const std::vector<std::array<float, 3>> local = Body(face);

    // Rotation 30 deg about z, (x, y, z, w).
    const float half = 0.5f * 30.0f * 3.14159265f / 180.0f;
    const float q[4] = {0.0f, 0.0f, std::sin(half), std::cos(half)};
    const float identity[4] = {0, 0, 0, 1};
    {
        const float v[3] = {1, 0, 0};
        double r[3];
        Rotate(q, v, r);
        Check(std::fabs(r[0] - std::cos(2 * half)) < 1e-5 && std::fabs(r[1] - std::sin(2 * half)) < 1e-5, "quaternion rotates +X by +30 deg about Z");
    }

    // Global body: world bones = player + rotated local bones; origin 0.
    std::vector<std::array<float, 3>> world;
    for (const auto& p : local)
    {
        double r[3];
        Rotate(q, p.data(), r);
        world.push_back({static_cast<float>(player[0] + r[0]), static_cast<float>(player[1] + r[1]), static_cast<float>(player[2] + r[2])});
    }
    const double zero[3] = {0, 0, 0};
    FakePose globalBody, localBody, weapon, faraway;
    globalBody.Set(zero, identity, true, world);
    localBody.Set(player, q, false, local);
    std::vector<std::array<float, 3>> gun;
    for (int i = 0; i < 62; ++i)
        gun.push_back({0.01f * (i % 10), 0.06f * (i / 10), 0.02f * (i % 5)});
    const double gunOrigin[3] = {player[0] + 0.2, player[1] + 0.6, player[2] + 1.2};
    weapon.Set(gunOrigin, identity, false, gun);
    const double farOrigin[3] = {player[0] + 40.0, player[1], player[2]};
    faraway.Set(farOrigin, identity, false, local);

    PageCache pages;
    std::vector<float> raw;
    Candidate c;
    Check(ScoreCandidate(globalBody.Address(), player, &c, &raw, &pages) && IsBody(c), "global body pose is body-shaped");
    LogCandidate(c, " (global body)");
    Check(ScoreCandidate(localBody.Address(), player, &c, &raw, &pages) && IsBody(c), "local body pose is body-shaped");
    Check(ScoreCandidate(weapon.Address(), player, &c, &raw, &pages) && !IsBody(c), "weapon pose is rejected (too short)");
    Check(ScoreCandidate(faraway.Address(), player, &c, &raw, &pages) && !IsBody(c), "far-away pose is rejected");

    // NaN origin: not pose-shaped.
    FakePose nanPose;
    const double nanOrigin[3] = {std::nan(""), player[1], player[2]};
    nanPose.Set(nanOrigin, identity, false, local);
    Check(!ScoreCandidate(nanPose.Address(), player, &c, &raw, &pages), "NaN origin is not pose-shaped");


    // Head choice on both readings of the body: the head and face, not the hands (forward of the body at chest
    // height) or the antenna (behind, above the head, alone).
    double faceWorld[3];
    {
        const float f[3] = {static_cast<float>(face[0]), static_cast<float>(face[1]), static_cast<float>(face[2])};
        Rotate(q, f, faceWorld);
    }
    for (const FakePose* pose : {&globalBody, &localBody})
    {
        ScoreCandidate(pose->Address(), player, &c, &raw, &pages);
        HeadCluster head;
        const int n = ChooseHead(c, raw, player, &head, true);
        double centroid[3] = {};
        for (int i = 0; i < n; ++i)
        {
            double w[3];
            BoneWorld(c.h, raw.data() + 8 * head.bones[i], w);
            for (int k = 0; k < 3; ++k)
                centroid[k] += (w[k] - player[k]) / n;
        }
        const double dx = centroid[0] - faceWorld[0], dy = centroid[1] - faceWorld[1], dz = centroid[2] - faceWorld[2];
        printf("      head cluster %d bones, centroid %.3f %.3f %.3f (face centre %.3f %.3f %.3f)\n", n, centroid[0], centroid[1],
               centroid[2], faceWorld[0], faceWorld[1], faceWorld[2]);
        Check(n >= 5 && std::sqrt(dx * dx + dy * dy + dz * dz) < 0.12 && centroid[2] > 1.6,
              c.h.Global() ? "global body: head point at the head" : "local body: head point at the head");
    }

    // THE STRUCTURAL CHAIN: entity -> components -> animation owner ([owner+0x228] = pose pool: +0x08 skeleton with the
    // bone count at +0x62, +0x18 entries with the pose at +0x08, count u16 +0x22) -> animation instance ([+0] owner,
    // [+8] local pose, [+0x10] global pose, u16 [+0x510] bone count, on the heap). The body's owner sits two pointers
    // into component 1; the held weapon's owner (62 bones) one pointer into component 0.
    auto zeroed = [](size_t n) { return reinterpret_cast<uintptr_t>(new unsigned char[n]()); };
    auto put = [](uintptr_t at, const void* v, size_t n) { memcpy(reinterpret_cast<void*>(at), v, n); };
    auto put64 = [&](uintptr_t at, uintptr_t v) { put(at, &v, 8); };
    auto put16 = [&](uintptr_t at, unsigned short v) { put(at, &v, 2); };
    std::vector<std::array<float, 3>> gunWorld;
    for (const auto& p : gun)
        gunWorld.push_back({static_cast<float>(gunOrigin[0] + p[0]), static_cast<float>(gunOrigin[1] + p[1]), static_cast<float>(gunOrigin[2] + p[2])});
    FakePose weaponGlobal;
    weaponGlobal.Set(zero, identity, true, gunWorld);
    struct Chain
    {
        uintptr_t skeleton, arr, pool, owner, instance;
    };
    auto makeChain = [&](const FakePose& localPose, const FakePose& globalPose, unsigned short bones) {
        Chain ch;
        ch.skeleton = zeroed(0x100);
        put16(ch.skeleton + 0x62, bones);
        ch.arr = zeroed(0x20);
        put64(ch.arr + 0x08, localPose.Address());
        put64(ch.arr + 0x18, globalPose.Address());
        ch.pool = zeroed(0x40);
        put64(ch.pool + 0x08, ch.skeleton);
        put64(ch.pool + 0x18, ch.arr);
        put16(ch.pool + 0x22, 2);
        ch.owner = zeroed(0x300);
        put64(ch.owner + 0x228, ch.pool);
        ch.instance = zeroed(0x600);
        put64(ch.instance + 0x00, ch.owner);
        put64(ch.instance + 0x08, localPose.Address());
        put64(ch.instance + 0x10, globalPose.Address());
        put16(ch.instance + 0x510, bones);
        return ch;
    };
    const Chain body = makeChain(localBody, globalBody, static_cast<unsigned short>(local.size()));
    const Chain rifle = makeChain(weapon, weaponGlobal, static_cast<unsigned short>(gun.size()));
    // A decoy pointer to the body's owner whose +0x08 isn't a pose of its skeleton.
    const uintptr_t decoy = zeroed(0x600);
    put64(decoy, body.owner);
    put64(decoy + 0x08, weapon.Address());

    alignas(16) static unsigned char entity[0x200] = {}, comp0[0x1000] = {}, comp1[0x1000] = {}, holder[0x400] = {};
    memcpy(entity + 0x20, player, sizeof(player));
    uintptr_t compList[2] = {reinterpret_cast<uintptr_t>(comp0), reinterpret_cast<uintptr_t>(comp1)};
    put64(reinterpret_cast<uintptr_t>(entity) + 0x90, reinterpret_cast<uintptr_t>(compList));
    put16(reinterpret_cast<uintptr_t>(entity) + 0x9A, 2);
    put64(reinterpret_cast<uintptr_t>(comp0) + 0x40, rifle.owner);
    put64(reinterpret_cast<uintptr_t>(holder) + 0x188, body.owner);
    put64(reinterpret_cast<uintptr_t>(comp1) + 0xA88, reinterpret_cast<uintptr_t>(holder));
    const uintptr_t entityAddress = reinterpret_cast<uintptr_t>(entity);

    PlayerSkeleton sk;
    Check(!PlayerSkeletonFor(entityAddress, &sk), "nothing known before the search");
    Check(g_skelRequested.load(), "the first call requested a search");
    g_skelRequested.store(false);
    SearchSkeleton(); // what the background thread runs
    Check(PlayerSkeletonFor(entityAddress, &sk) && sk.refCount == 2, "search found both skeletons with their instances");
    Check(sk.refs[0].instance == body.instance && sk.refs[0].owner == body.owner && sk.refs[0].local == localBody.Address(),
          "biggest first: the body's instance (the decoy pointer skipped)");
    Check(sk.refs[1].instance == rifle.instance, "then the weapon's");

    // The body test on each global pose (what PlayerHeadPoint does after GetGlobalPose), and the head point.
    PoseHeader gh, lh;
    Tested t;
    t.instance = rifle.instance;
    ReadPoseHeader(weaponGlobal.Address(), &gh);
    ReadPoseHeader(weapon.Address(), &lh);
    TestGlobal(&t, weaponGlobal.Address(), gh, lh, player);
    Check(t.done && !t.body, "the weapon's global pose isn't a body");
    t = Tested{};
    t.instance = body.instance;
    ReadPoseHeader(globalBody.Address(), &gh);
    ReadPoseHeader(localBody.Address(), &lh);
    TestGlobal(&t, globalBody.Address(), gh, lh, player);
    double headPoint[3];
    Check(t.body && t.space == Space::Stored && Centroid(InSpace(gh, lh, t.space), t.head.bones, t.head.count, -1, headPoint) &&
              headPoint[2] - player[2] > 1.6 && headPoint[2] - player[2] < 1.85,
          "the body's global pose reads as stored, head point at head height");

    // The instance no longer points at that local pose (re-used for something else): invalid, a new search wanted --
    // at most every 10 s.
    put64(body.instance + 0x08, weapon.Address());
    put64(rifle.instance + 0x08, localBody.Address());
    Check(!PlayerSkeletonFor(entityAddress, &sk), "a changed instance is no longer accepted");
    Check(!g_skelRequested.load(), "re-search throttled within 10 s of the last one");

    // FALLBACK: an entity whose components reach no owner. The body's local pose sits at the entity's position and its
    // instance already has a global pose: found through the pose; the weapon's (1.36 m away) is not.
    put64(body.instance + 0x08, localBody.Address());
    put64(rifle.instance + 0x08, weapon.Address());
    alignas(16) static unsigned char entity2[0x200] = {};
    memcpy(entity2 + 0x20, player, sizeof(player));
    g_skelEntity.store(reinterpret_cast<uintptr_t>(entity2));
    SearchSkeleton();
    {
        std::lock_guard<std::mutex> lock(g_skelMutex);
        Check(g_skel.refCount == 1 && g_skel.refs[0].instance == body.instance && g_skel.refs[0].local == localBody.Address(),
              "fallback: the body's instance found through its local pose at the player");
    }
    // Without a global pose yet, the fallback must not accept the instance (GetGlobalPose would have to make one).
    put64(body.instance + 0x10, 0);
    SearchSkeleton();
    {
        std::lock_guard<std::mutex> lock(g_skelMutex);
        Check(g_skel.refCount == 0, "fallback: an instance without a global pose is not used");
    }

    // PATH DISCOVERY: an entity whose component 0 holds, at +0x100, an object with the local pose pointer at +0x30 (no
    // owner reachable). The log must name [[component 0 +0x100] +0x30].
    put64(body.instance + 0x10, globalBody.Address());
    const uintptr_t holder2 = zeroed(0x100);
    put64(holder2 + 0x30, localBody.Address());
    alignas(16) static unsigned char entity3[0x200] = {}, comp3[0x1000] = {};
    memcpy(entity3 + 0x20, player, sizeof(player));
    uintptr_t compList3[1] = {reinterpret_cast<uintptr_t>(comp3)};
    put64(reinterpret_cast<uintptr_t>(entity3) + 0x90, reinterpret_cast<uintptr_t>(compList3));
    put16(reinterpret_cast<uintptr_t>(entity3) + 0x9A, 1);
    put64(reinterpret_cast<uintptr_t>(comp3) + 0x100, holder2);
    g_skelEntity.store(reinterpret_cast<uintptr_t>(entity3));
    SearchSkeleton();
    {
        std::lock_guard<std::mutex> lock(g_skelMutex);
        Check(g_skel.refCount == 1 && g_skel.refs[0].instance == body.instance, "path test: the instance still found through the local pose");
    }
    printf("      (the log below must show PATH: ... [[component 0 (...) +0x100] +0x30])\n");

    printf("\n%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}

