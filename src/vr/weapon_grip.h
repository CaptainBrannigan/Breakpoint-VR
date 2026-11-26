#pragma once
// Weapon grip and aim: places the weapon on the primary hand by its primary (right-hand) grip socket, lets the other
// hand take its secondary grip socket, and computes the aim from that.
//
// Rules:
//  - Primary hand: the hand that drew the weapon (or the default hand). The weapon's primary socket sits in that
//    hand's grip frame (GripSettings::handCalibration, mirrored for the left hand); a left-handed grip moves the hand
//    frame, never the weapon, so the gun is not mirrored.
//  - Secondary grip: the other hand's grip button near the secondary socket (or, when the weapon has none, near the
//    barrel line) attaches it. It stays attached until released, tracking is lost, or the hand drifts far away.
//  - Two-hand aim: with the secondary hand attached, the weapon swings about the primary grip so the line primary
//    socket -> secondary socket points at the secondary hand. The primary hand keeps the roll.
//  - Close sockets: when the two sockets are closer than minTwoHandSpan (pistols), the hands may both hold the weapon
//    (dualGripped, the off hand's IK target is valid) but the aim uses the primary hand only.

#include "game_adapter.h"

#include <map>
#include <string>
#include <vector>

namespace bpvr {

struct GripSettings
{
    // The right controller's grip pose -> the frame a pistol grip sits in (+Y along the barrel, +Z the gun's top).
    // The left hand uses its mirror. Tune per controller model.
    Pose handCalibration;

    // Secondary grip.
    float secondaryGrabRadius = 0.10f;  // m: off hand within this of the secondary socket attaches on a grip press
    float secondaryReleaseDistance = 0.30f; // m: an attached off hand further than this lets go
    // When the weapon has no secondary socket: the barrel line from the primary grip, MOHW-style.
    float barrelGrabRadius = 0.07f;     // m off the line
    float barrelGrabStart = 0.05f;      // m along the line
    float barrelGrabReach = 0.75f;      // m along the line

    // Two-hand aim.
    float minTwoHandSpan = 0.12f;       // m between the sockets; below it the aim uses the primary hand only
    float minHandSeparation = 0.08f;    // m; closer hands give no usable direction
    float twoHandBlendSeconds = 0.08f;  // blend in / out of two-hand aim

    // Without a muzzle socket, the aim ray starts here in the weapon's frame.
    Vec3 fallbackMuzzleOffset = V3(0.0f, 0.45f, 0.06f);
};

// Per-weapon corrections on top of the measured sockets (keyed on WeaponIdentity::name). Dashboard-tunable later.
struct WeaponGripOverride
{
    Vec3 primaryOffset;    // added to the primary socket position, weapon frame
    Vec3 secondaryOffset;  // added to the secondary socket position, weapon frame
};

// Socket names tried in order for each socket. Defaults come from names present in GRB.exe (see README).
struct SocketCandidate
{
    SocketSource source;
    std::string name;
};
struct SocketSearch
{
    std::vector<SocketCandidate> primary;
    std::vector<SocketCandidate> secondary;
    std::vector<SocketCandidate> muzzle;
};
SocketSearch DefaultSocketSearch();

// One weapon's sockets in its local frame.
struct WeaponSockets
{
    bool hasPrimary = false;
    Pose primary;           // identity when not found: the weapon's origin is its grip
    std::string primaryFrom;
    bool hasSecondary = false;
    Pose secondary;
    std::string secondaryFrom;
    bool hasMuzzle = false;
    Pose muzzle;
    std::string muzzleFrom;
};

// Looks the sockets up once per weapon id and keeps them.
class WeaponSocketCache
{
public:
    explicit WeaponSocketCache(SocketSearch search = DefaultSocketSearch()) : search_(std::move(search)) {}
    const WeaponSockets& Get(IGameAdapter& game, const WeaponIdentity& weapon);
    void Clear() { cache_.clear(); }

private:
    SocketSearch search_;
    std::map<uint64_t, WeaponSockets> cache_;
};

struct GripResult
{
    bool hasWeapon = false;
    Hand primaryHand = Hand::Right;
    Pose weapon;                // the weapon's origin in rig space
    Pose primaryGrip;           // where the primary hand holds it (the primary hand's IK target)
    bool dualGripped = false;   // the secondary hand is on the weapon
    bool twoHandAim = false;    // and drives the aim (sockets far enough apart)
    float twoHandWeight = 0.0f; // 0..1, the blended share of two-hand aim
    bool offHandTargetValid = false;
    Pose offHandTarget;         // the secondary socket in rig space (the off hand's IK target)
    Pose muzzle;                // muzzle socket (or the fallback point), +Y = shot direction
    Vec3 aimOrigin;
    Vec3 aimDirection;          // unit
};

class GripSolver
{
public:
    // Per frame. offHandGripPressed: the off hand's grip went down this frame and nothing else (holster, magazine)
    // took it. offHandGripHeld: still down.
    void Update(const ControllerState hands[2], Hand primaryHand, const WeaponSockets* sockets,
                const WeaponGripOverride* adjust, const GripSettings& settings, bool offHandGripPressed, float dt,
                GripResult* out);

    // Whether a grip press by the off hand at this point would take the secondary grip. Lets the caller give the
    // weapon precedence over a holster zone that happens to overlap it.
    bool WouldAttach(const Vec3& offHandPoint) const;

    void Reset();
    bool secondaryAttached() const { return attached_; }

private:
    bool attached_ = false;
    bool pendingAttach_ = false; // off-hand press not on the weapon yet: sliding onto it while held attaches
    Vec3 attachedLocal_;         // where the secondary hand holds, weapon frame
    float weight_ = 0.0f;
    Quat lastSwing_;             // the last two-hand swing, kept while blending out
    Hand lastPrimary_ = Hand::Right;
    const WeaponSockets* lastSockets_ = nullptr;
    // From the last Update, for WouldAttach.
    bool haveGeometry_ = false;
    bool haveSecondarySocket_ = false;
    Vec3 secondaryWorld_;
    Vec3 barrelOrigin_;
    Vec3 barrelForward_;
    GripSettings settings_;
};

} // namespace bpvr
