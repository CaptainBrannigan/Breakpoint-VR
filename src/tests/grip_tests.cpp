// Standalone tests for the VR hands layer (grip, aim, holsters, layout), against a fake game.
// Build: see build_tests.ps1 next to this file.

#include "../vr/hands_controller.h"

#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <utility>

using namespace bpvr;

namespace {

int g_failures = 0;
int g_checks = 0;
bool g_verbose = false;

#define CHECK(cond, ...)                                                                                              \
    do                                                                                                                \
    {                                                                                                                 \
        ++g_checks;                                                                                                   \
        if (!(cond))                                                                                                  \
        {                                                                                                             \
            ++g_failures;                                                                                             \
            std::printf("  FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond);                                           \
            std::printf(__VA_ARGS__);                                                                                 \
            std::printf("\n");                                                                                        \
        }                                                                                                             \
    } while (0)

bool Near(float a, float b, float tol = 1e-3f) { return std::fabs(a - b) <= tol; }
bool NearV(const Vec3& a, const Vec3& b, float tol = 1e-3f) { return Distance(a, b) <= tol; }
const char* Fmt(const Vec3& v)
{
    static char buf[4][64];
    static int i = 0;
    i = (i + 1) & 3;
    std::snprintf(buf[i], sizeof(buf[i]), "(%.3f, %.3f, %.3f)", v.x, v.y, v.z);
    return buf[i];
}

const float kPi = 3.14159265f;
float Deg(float d) { return d * kPi / 180.0f; }

class FakeGame : public IGameAdapter
{
public:
    bool hasWeapon = true;
    WeaponIdentity weapon;
    std::map<std::pair<int, std::string>, Pose> sockets; // (source, name) -> weapon-local pose
    std::vector<EquipSlot> slots = DefaultEquipSlots();
    std::vector<std::string> pressed;

    bool GetActiveWeapon(WeaponIdentity* out) override
    {
        if (!hasWeapon)
            return false;
        *out = weapon;
        return true;
    }
    bool QuerySocket(uint64_t, SocketSource source, const char* name, Pose* out) override
    {
        auto it = sockets.find({static_cast<int>(source), name});
        if (it == sockets.end())
            return false;
        *out = it->second;
        return true;
    }
    void ListEquipSlots(std::vector<EquipSlot>* out) override { *out = slots; }
    void PressAction(const std::string& action) override { pressed.push_back(action); }
    void Log(const char* message) override
    {
        if (g_verbose)
            std::printf("    log: %s\n", message);
    }

    void SetWeapon(uint64_t id, const char* name, ItemKind kind)
    {
        weapon.id = id;
        weapon.name = name;
        weapon.kind = kind;
        sockets.clear();
    }
    void Socket(SocketSource s, const char* name, const Vec3& p)
    {
        sockets[{static_cast<int>(s), name}] = MakePose(p, Quat{});
    }
};

// A rifle: pistol grip 5 cm under the bore, the game's left-hand IK target 30 cm forward, muzzle 60 cm forward.
void MakeRifle(FakeGame& g, uint64_t id = 1)
{
    g.SetWeapon(id, "rifle", ItemKind::LongGun);
    g.Socket(SocketSource::CharacterBone, "Prop_RightHand", V3(0.0f, 0.0f, -0.05f));
    g.Socket(SocketSource::CharacterBone, "Ik_LeftHand", V3(0.0f, 0.30f, -0.03f));
    g.Socket(SocketSource::WeaponSocket, "Muzzle", V3(0.0f, 0.60f, 0.0f));
}

// A pistol: the support hand's IK target 5 cm from the grip.
void MakePistol(FakeGame& g, uint64_t id = 2)
{
    g.SetWeapon(id, "pistol", ItemKind::Sidearm);
    g.Socket(SocketSource::CharacterBone, "Prop_RightHand", V3(0.0f, 0.0f, -0.05f));
    g.Socket(SocketSource::CharacterBone, "Ik_LeftHand", V3(0.0f, 0.03f, -0.09f));
    g.Socket(SocketSource::WeaponSocket, "Muzzle", V3(0.0f, 0.16f, 0.0f));
}

ControllerState Ctl(const Vec3& p, const Quat& q = Quat{})
{
    ControllerState c;
    c.tracked = true;
    c.grip = MakePose(p, q);
    return c;
}

struct Rig
{
    FakeGame game;
    HandsController hands{game};
    HandsFrameInput in;
    HandsFrameOutput out;
    Rig()
    {
        in.haveHead = true;
        in.head = MakePose(V3(0.0f, 0.0f, 1.7f), Quat{});
        in.hands[0] = Ctl(V3(-0.3f, 0.3f, 1.0f));
        in.hands[1] = Ctl(V3(0.3f, 0.3f, 1.0f));
    }
    void Frames(int n)
    {
        for (int i = 0; i < n; ++i)
            hands.Update(in, &out);
    }
    ControllerState& L() { return in.hands[HandIndex(bpvr::Hand::Left)]; }
    ControllerState& R() { return in.hands[HandIndex(bpvr::Hand::Right)]; }
};

void TestOneHand()
{
    std::printf("one-handed rifle\n");
    Rig r;
    MakeRifle(r.game);
    Vec3 handPos = V3(0.2f, 0.3f, 1.2f);
    r.R() = Ctl(handPos);
    r.Frames(1);
    CHECK(r.out.grip.hasWeapon, "no weapon");
    CHECK(r.out.weaponHand == bpvr::Hand::Right, "weapon hand %d", static_cast<int>(r.out.weaponHand));
    CHECK(NearV(r.out.grip.primaryGrip.position, handPos), "primary grip %s", Fmt(r.out.grip.primaryGrip.position));
    CHECK(NearV(r.out.grip.aimDirection, V3(0, 1, 0)), "aim %s", Fmt(r.out.grip.aimDirection));
    CHECK(NearV(r.out.grip.aimOrigin, handPos + V3(0.0f, 0.60f, 0.05f)), "muzzle %s", Fmt(r.out.grip.aimOrigin));
    CHECK(!r.out.grip.dualGripped && !r.out.grip.twoHandAim, "unexpected secondary grip");

    // Turning the hand 30 degrees left turns the aim with it.
    r.R() = Ctl(handPos, FromAxisAngle(V3(0, 0, 1), Deg(30)));
    r.Frames(1);
    CHECK(NearV(r.out.grip.aimDirection, V3(-std::sin(Deg(30)), std::cos(Deg(30)), 0)), "aim %s",
          Fmt(r.out.grip.aimDirection));
}

void TestTwoHandRifle()
{
    std::printf("two-handed rifle\n");
    Rig r;
    MakeRifle(r.game);
    Vec3 handPos = V3(0.2f, 0.3f, 1.2f);
    r.R() = Ctl(handPos);
    r.Frames(1);
    // Secondary socket in rig space: weapon origin (hand + 5 cm up) + (0, 0.30, -0.03).
    Vec3 secondary = handPos + V3(0.0f, 0.30f, 0.02f);
    r.L() = Ctl(secondary);
    r.L().gripButton = true;
    r.Frames(1);
    CHECK(r.out.grip.dualGripped, "secondary grip did not attach");
    CHECK(r.out.grip.twoHandAim, "two-hand aim off");
    CHECK(NearV(r.out.grip.offHandTarget.position, secondary), "off-hand target %s", Fmt(r.out.grip.offHandTarget.position));

    // Move the support hand 8 cm left: the weapon yaws toward it about the primary grip.
    r.L().grip.position = secondary + V3(-0.08f, 0.0f, 0.0f);
    r.Frames(20); // let the blend finish
    CHECK(Near(r.out.grip.twoHandWeight, 1.0f), "weight %.2f", r.out.grip.twoHandWeight);
    Vec3 socketLine = r.out.grip.offHandTarget.position - r.out.grip.primaryGrip.position;
    Normalize(&socketLine);
    Vec3 handLine = r.L().grip.position - handPos;
    Normalize(&handLine);
    CHECK(NearV(socketLine, handLine), "socket line %s vs hand line %s", Fmt(socketLine), Fmt(handLine));
    CHECK(NearV(r.out.grip.primaryGrip.position, handPos), "primary grip moved %s", Fmt(r.out.grip.primaryGrip.position));
    float yaw = std::atan2(-r.out.grip.aimDirection.x, r.out.grip.aimDirection.y);
    CHECK(Near(yaw, std::atan2(0.08f, 0.30f), 0.01f), "yaw %.3f rad", yaw);

    // Letting go of the grip ends it, blending back to the primary hand.
    r.L().gripButton = false;
    r.Frames(20);
    CHECK(!r.out.grip.dualGripped && !r.out.grip.twoHandAim, "still gripped");
    CHECK(Near(r.out.grip.twoHandWeight, 0.0f), "weight %.2f", r.out.grip.twoHandWeight);
    CHECK(NearV(r.out.grip.aimDirection, V3(0, 1, 0)), "aim %s", Fmt(r.out.grip.aimDirection));
}

void TestPistolDualGrip()
{
    std::printf("pistol: dual grip, aim by the primary hand only\n");
    Rig r;
    MakePistol(r.game);
    Vec3 handPos = V3(0.0f, 0.3f, 1.2f);
    r.R() = Ctl(handPos);
    r.Frames(1);
    Vec3 secondary = handPos + V3(0.0f, 0.03f, -0.04f);
    r.L() = Ctl(secondary);
    r.L().gripButton = true;
    r.Frames(1);
    CHECK(r.out.grip.dualGripped, "support hand did not attach");
    CHECK(!r.out.grip.twoHandAim, "two-hand aim on a pistol");
    r.L().grip.position = secondary + V3(-0.04f, 0.02f, 0.0f); // support hand wobbles
    r.Frames(10);
    CHECK(r.out.grip.dualGripped, "support hand fell off");
    CHECK(NearV(r.out.grip.aimDirection, V3(0, 1, 0)), "aim moved with the support hand %s", Fmt(r.out.grip.aimDirection));
    CHECK(r.out.grip.offHandTargetValid, "no off-hand IK target");
}

void TestBarrelFallback()
{
    std::printf("no secondary socket: barrel line\n");
    Rig r;
    r.game.SetWeapon(3, "shotgun", ItemKind::LongGun);
    r.game.Socket(SocketSource::CharacterBone, "Prop_RightHand", V3(0, 0, 0));
    Vec3 handPos = V3(0.0f, 0.3f, 1.2f);
    r.R() = Ctl(handPos);
    r.Frames(1);
    r.L() = Ctl(handPos + V3(0.0f, 0.25f, 0.0f));
    r.L().gripButton = true;
    r.Frames(1);
    CHECK(r.out.grip.dualGripped && r.out.grip.twoHandAim, "barrel grip did not engage");
    CHECK(NearV(r.out.grip.aimOrigin, handPos + V3(0.0f, 0.45f, 0.06f)), "fallback muzzle %s", Fmt(r.out.grip.aimOrigin));

    // Off the line: no grip.
    Rig r2;
    r2.game.SetWeapon(3, "shotgun", ItemKind::LongGun);
    r2.game.Socket(SocketSource::CharacterBone, "Prop_RightHand", V3(0, 0, 0));
    r2.R() = Ctl(handPos);
    r2.Frames(1);
    r2.L() = Ctl(handPos + V3(0.3f, 0.3f, 0.0f));
    r2.L().gripButton = true;
    r2.Frames(1);
    CHECK(!r2.out.grip.dualGripped, "attached from 30 cm off the barrel");
}

void TestSlideOn()
{
    std::printf("off hand slides onto the secondary grip while held\n");
    Rig r;
    MakeRifle(r.game);
    Vec3 handPos = V3(0.2f, 0.3f, 1.2f);
    r.R() = Ctl(handPos);
    r.Frames(1);
    r.L() = Ctl(handPos + V3(-0.3f, 0.1f, 0.0f));
    r.L().gripButton = true;
    r.Frames(1);
    CHECK(!r.out.grip.dualGripped, "attached too early");
    r.L().grip.position = handPos + V3(0.0f, 0.30f, 0.02f);
    r.Frames(1);
    CHECK(r.out.grip.dualGripped, "did not attach after sliding on");
}

void TestLeftHanded()
{
    std::printf("left-handed: weapon and layout on the left hand\n");
    Rig r;
    MakeRifle(r.game);
    r.hands.settings().leftHanded = true;
    Vec3 handPos = V3(-0.2f, 0.3f, 1.2f);
    r.L() = Ctl(handPos);
    r.Frames(1);
    CHECK(r.out.weaponHand == bpvr::Hand::Left, "weapon hand %s", HandName(r.out.weaponHand));
    CHECK(NearV(r.out.grip.primaryGrip.position, handPos), "primary grip %s", Fmt(r.out.grip.primaryGrip.position));
    r.L().trigger = true;
    r.Frames(1);
    CHECK(r.out.controls.down[static_cast<int>(Control::Fire)], "left trigger is not Fire");
    CHECK(!r.out.controls.down[static_cast<int>(Control::Aim)], "left trigger also Aim");
    r.L().trigger = false;
    r.R().trigger = true;
    r.Frames(1);
    CHECK(r.out.controls.down[static_cast<int>(Control::Aim)], "right trigger is not Aim");

    // A yawed calibration mirrors for the left hand.
    Rig m;
    MakeRifle(m.game);
    m.hands.settings().grip.handCalibration = MakePose(V3(0, 0, 0), FromAxisAngle(V3(0, 0, 1), Deg(10)));
    m.R() = Ctl(V3(0.2f, 0.3f, 1.2f));
    m.Frames(1);
    Vec3 rightAim = m.out.grip.aimDirection;
    m.hands.settings().leftHanded = true;
    m.L() = Ctl(V3(-0.2f, 0.3f, 1.2f));
    m.Frames(1);
    Vec3 leftAim = m.out.grip.aimDirection;
    CHECK(Near(rightAim.x, -leftAim.x) && Near(rightAim.y, leftAim.y), "right %s left %s", Fmt(rightAim), Fmt(leftAim));
    CHECK(rightAim.x < 0.0f, "right-hand calibration yaw should point left: %s", Fmt(rightAim));
}

void TestHolsterAssignment()
{
    std::printf("holster auto-assignment\n");
    Rig r;
    MakeRifle(r.game);
    r.Frames(1);
    auto zoneOf = [&r](const char* action) -> std::string {
        auto& zones = r.hands.holsters().zones();
        for (int i = 0; i < static_cast<int>(zones.size()); ++i)
        {
            const EquipSlot* s = r.hands.holsters().SlotInZone(i);
            if (s && s->action == action)
                return zones[i].name;
        }
        return "(none)";
    };
    CHECK(zoneOf("selectPrimaryWeapon") == "back, dominant shoulder", "%s", zoneOf("selectPrimaryWeapon").c_str());
    CHECK(zoneOf("selectSecondaryWeapon") == "back, off shoulder", "%s", zoneOf("selectSecondaryWeapon").c_str());
    CHECK(zoneOf("selectSidearm") == "hip, dominant side", "%s", zoneOf("selectSidearm").c_str());
    CHECK(zoneOf("selectFragGrenades") == "chest", "%s", zoneOf("selectFragGrenades").c_str());

    // The secondary weapon goes away: its zone empties, the others stay.
    for (EquipSlot& s : r.game.slots)
        if (s.action == "selectSecondaryWeapon")
            s.available = false;
    r.Frames(1);
    CHECK(zoneOf("selectSecondaryWeapon") == "(none)", "%s", zoneOf("selectSecondaryWeapon").c_str());
    CHECK(zoneOf("selectPrimaryWeapon") == "back, dominant shoulder", "%s", zoneOf("selectPrimaryWeapon").c_str());
}

void TestHolsterGrab()
{
    std::printf("holster grabs\n");
    Rig r;
    MakeRifle(r.game);
    r.Frames(1);
    HolsterSystem& h = r.hands.holsters();
    auto zoneIndex = [&h](const char* name) {
        for (int i = 0; i < static_cast<int>(h.zones().size()); ++i)
            if (h.zones()[i].name == name)
                return i;
        return -1;
    };
    // Right hand at the hip draws the sidearm and keeps the weapon hand.
    r.R() = Ctl(h.ZoneCentre(zoneIndex("hip, dominant side")));
    r.R().gripButton = true;
    r.Frames(1);
    CHECK(r.game.pressed.size() == 1 && r.game.pressed[0] == "selectSidearm", "pressed %zu", r.game.pressed.size());
    CHECK(r.out.weaponHand == bpvr::Hand::Right, "weapon hand %s", HandName(r.out.weaponHand));
    r.R().gripButton = false;
    r.Frames(1);

    // Left hand over the off shoulder draws the secondary weapon into the left hand; the layout follows once no
    // button is held.
    r.R().trigger = true; // holding fire with the right hand
    r.L() = Ctl(h.ZoneCentre(zoneIndex("back, off shoulder")));
    r.L().gripButton = true;
    r.Frames(1);
    CHECK(r.game.pressed.size() == 2 && r.game.pressed[1] == "selectSecondaryWeapon", "pressed %s",
          r.game.pressed.empty() ? "" : r.game.pressed.back().c_str());
    CHECK(r.out.weaponHand == bpvr::Hand::Left, "weapon hand %s", HandName(r.out.weaponHand));
    CHECK(r.out.controls.flipPending && r.out.controls.weaponSide == bpvr::Hand::Right, "flip should wait for the trigger");
    r.R().trigger = false;
    r.Frames(1);
    CHECK(!r.out.controls.flipPending && r.out.controls.weaponSide == bpvr::Hand::Left, "layout did not flip");

    // Left-handed mirrors the zones across the body.
    Rig m;
    m.hands.settings().leftHanded = true;
    MakeRifle(m.game);
    m.Frames(1);
    Vec3 c = m.hands.holsters().ZoneCentre(0);
    CHECK(Near(c.x, -0.17f), "dominant shoulder x %.3f", c.x);
}

void TestSecondaryBeatsHolster()
{
    std::printf("secondary grip beats an overlapping holster\n");
    Rig r;
    MakeRifle(r.game);
    // Hold the rifle so its secondary socket sits in the chest zone (head (0,0,1.7) -> chest centre (0, 0.16, 1.32)).
    Vec3 handPos = V3(0.0f, -0.14f, 1.35f);
    r.R() = Ctl(handPos);
    r.Frames(1);
    Vec3 secondary = handPos + V3(0.0f, 0.30f, 0.02f);
    int chest = -1;
    for (int i = 0; i < static_cast<int>(r.hands.holsters().zones().size()); ++i)
        if (r.hands.holsters().zones()[i].name == "chest")
            chest = i;
    CHECK(r.hands.holsters().ZoneAt(secondary) == chest, "secondary socket is not in the chest zone");
    r.L() = Ctl(secondary);
    r.L().gripButton = true;
    r.Frames(1);
    CHECK(r.out.grip.dualGripped, "secondary grip lost to the holster");
    CHECK(r.game.pressed.empty(), "pressed %s", r.game.pressed.empty() ? "" : r.game.pressed[0].c_str());
}

void TestOpenVRConversion()
{
    std::printf("SteamVR pose conversion\n");
    float identity[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 2}, {0, 0, 1, 3}};
    Pose p = PoseFromOpenVR(identity);
    CHECK(NearV(p.position, V3(1, -3, 2)), "position %s", Fmt(p.position));
    CHECK(NearV(ForwardOf(p.rotation), V3(0, 1, 0)) && NearV(UpOf(p.rotation), V3(0, 0, 1)), "axes %s %s",
          Fmt(ForwardOf(p.rotation)), Fmt(UpOf(p.rotation)));
    // Facing SteamVR -X (a 90 degree left turn about +Y): columns X -> (0,0,1)... built as a yaw matrix.
    float c = std::cos(Deg(90)), s = std::sin(Deg(90));
    float yawLeft[3][4] = {{c, 0, s, 0}, {0, 1, 0, 0}, {-s, 0, c, 0}};
    Pose q = PoseFromOpenVR(yawLeft);
    CHECK(NearV(ForwardOf(q.rotation), V3(-1, 0, 0)), "forward %s", Fmt(ForwardOf(q.rotation)));
}

} // namespace

int main(int argc, char** argv)
{
    g_verbose = argc > 1 && std::string(argv[1]) == "-v";
    TestOneHand();
    TestTwoHandRifle();
    TestPistolDualGrip();
    TestBarrelFallback();
    TestSlideOn();
    TestLeftHanded();
    TestHolsterAssignment();
    TestHolsterGrab();
    TestSecondaryBeatsHolster();
    TestOpenVRConversion();
    std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
