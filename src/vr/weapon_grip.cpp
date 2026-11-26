#include "weapon_grip.h"

#include <algorithm>
#include <cstdio>

namespace bpvr {

SocketSearch DefaultSocketSearch()
{
    // Names found in GRB.exe's strings (2026-11-17). Character bones are measured in the weapon's frame from the
    // game's own animated pose, so they say where the game's animation holds this particular gun.
    SocketSearch s;
    s.primary = {
        {SocketSource::CharacterBone, "Prop_RightHand"},   // the right hand's prop / weapon attach bone
        {SocketSource::CharacterBone, "Ik_RightHand"},
        {SocketSource::CharacterBone, "RightHandEffector"},
    };
    s.secondary = {
        {SocketSource::CharacterBone, "Ik_LeftHand"},      // where the game's animation puts the support hand
        {SocketSource::CharacterBone, "LeftHandEffector"},
        {SocketSource::CharacterBone, "Prop_LeftHand"},
        {SocketSource::WeaponSocket, "Underbarrel"},       // the attachment slot a foregrip mounts on
    };
    s.muzzle = {
        {SocketSource::WeaponSocket, "Muzzle"},
    };
    return s;
}

namespace {

bool FindFirst(IGameAdapter& game, uint64_t id, const std::vector<SocketCandidate>& list, Pose* out, std::string* from)
{
    for (const SocketCandidate& c : list)
    {
        if (game.QuerySocket(id, c.source, c.name.c_str(), out))
        {
            *from = (c.source == SocketSource::WeaponSocket ? "weapon socket " : "character bone ") + c.name;
            return true;
        }
    }
    return false;
}

} // namespace

const WeaponSockets& WeaponSocketCache::Get(IGameAdapter& game, const WeaponIdentity& weapon)
{
    auto it = cache_.find(weapon.id);
    if (it != cache_.end())
        return it->second;

    WeaponSockets s;
    s.hasPrimary = FindFirst(game, weapon.id, search_.primary, &s.primary, &s.primaryFrom);
    s.hasSecondary = FindFirst(game, weapon.id, search_.secondary, &s.secondary, &s.secondaryFrom);
    s.hasMuzzle = FindFirst(game, weapon.id, search_.muzzle, &s.muzzle, &s.muzzleFrom);

    char line[512];
    std::snprintf(line, sizeof(line),
                  "sockets for %s (id %llx): primary %s, secondary %s, muzzle %s", weapon.name.c_str(),
                  static_cast<unsigned long long>(weapon.id), s.hasPrimary ? s.primaryFrom.c_str() : "none (origin)",
                  s.hasSecondary ? s.secondaryFrom.c_str() : "none (barrel line)",
                  s.hasMuzzle ? s.muzzleFrom.c_str() : "none (fallback offset)");
    game.Log(line);
    return cache_.emplace(weapon.id, s).first->second;
}

void GripSolver::Reset()
{
    attached_ = false;
    pendingAttach_ = false;
    weight_ = 0.0f;
    haveGeometry_ = false;
    lastSockets_ = nullptr;
}

bool GripSolver::WouldAttach(const Vec3& offHandPoint) const
{
    if (!haveGeometry_)
        return false;
    if (haveSecondarySocket_)
        return Distance(offHandPoint, secondaryWorld_) <= settings_.secondaryGrabRadius;
    Vec3 to = offHandPoint - barrelOrigin_;
    float along = Dot(to, barrelForward_);
    float perp = Length(to - barrelForward_ * along);
    return along >= settings_.barrelGrabStart && along <= settings_.barrelGrabReach && perp <= settings_.barrelGrabRadius;
}

void GripSolver::Update(const ControllerState hands[2], Hand primaryHand, const WeaponSockets* sockets,
                        const WeaponGripOverride* adjust, const GripSettings& st, bool offHandGripPressed, float dt,
                        GripResult* out)
{
    settings_ = st;
    *out = GripResult{};
    out->primaryHand = primaryHand;

    // A new weapon or a new primary hand starts with the secondary hand off it.
    if (primaryHand != lastPrimary_ || sockets != lastSockets_)
    {
        attached_ = false;
        pendingAttach_ = false;
        weight_ = 0.0f;
        lastPrimary_ = primaryHand;
        lastSockets_ = sockets;
    }

    const ControllerState& ph = hands[HandIndex(primaryHand)];
    const ControllerState& oh = hands[HandIndex(OtherHand(primaryHand))];
    haveGeometry_ = false;
    if (!sockets || !ph.tracked)
    {
        attached_ = false;
        pendingAttach_ = false;
        weight_ = 0.0f;
        return;
    }

    Pose primarySock = sockets->hasPrimary ? sockets->primary : Pose{};
    Pose secondarySock = sockets->secondary;
    if (adjust)
    {
        primarySock.position = primarySock.position + adjust->primaryOffset;
        secondarySock.position = secondarySock.position + adjust->secondaryOffset;
    }

    // The weapon on the primary hand alone: its primary socket in the hand's grip frame.
    Pose calibration = primaryHand == Hand::Right ? st.handCalibration : MirrorX(st.handCalibration);
    Pose primaryGrip = Compose(ph.grip, calibration);
    Pose oneHand = Compose(primaryGrip, Inverse(primarySock));

    // Where the secondary hand would take hold, and whether it can from where it is.
    Vec3 offPoint = oh.grip.position; // position only: the support hand's rotation doesn't steer the gun
    bool canReach = false;
    Vec3 attachLocal;
    Vec3 barrelForward = ForwardOf(oneHand.rotation);
    if (sockets->hasSecondary)
    {
        Vec3 secondaryWorld = TransformPoint(oneHand, secondarySock.position);
        canReach = oh.tracked && Distance(offPoint, secondaryWorld) <= st.secondaryGrabRadius;
        attachLocal = secondarySock.position;
        secondaryWorld_ = secondaryWorld;
    }
    else
    {
        // No socket: anywhere along the barrel line, kept at the point where the hand took hold.
        Vec3 to = offPoint - primaryGrip.position;
        float along = Dot(to, barrelForward);
        float perp = Length(to - barrelForward * along);
        canReach = oh.tracked && along >= st.barrelGrabStart && along <= st.barrelGrabReach && perp <= st.barrelGrabRadius;
        attachLocal = primarySock.position + V3(0.0f, along, 0.0f);
    }
    haveGeometry_ = true;
    haveSecondarySocket_ = sockets->hasSecondary;
    barrelOrigin_ = primaryGrip.position;
    barrelForward_ = barrelForward;

    // Attach / release.
    if (offHandGripPressed)
        pendingAttach_ = true;
    if (!oh.gripButton || !oh.tracked)
        pendingAttach_ = false;
    if (!attached_ && pendingAttach_ && canReach)
    {
        attached_ = true;
        pendingAttach_ = false;
        attachedLocal_ = attachLocal;
    }

    float span = Distance(attachedLocal_, primarySock.position);
    bool aimSpan = span >= st.minTwoHandSpan;
    if (attached_)
    {
        if (!oh.gripButton || !oh.tracked)
            attached_ = false;
        else if (aimSpan)
        {
            // The weapon follows the hand line, so the off hand's distance from the primary grip is what can drift.
            float separation = Distance(offPoint, primaryGrip.position);
            if (std::fabs(separation - span) > st.secondaryReleaseDistance)
                attached_ = false;
        }
        else if (Distance(offPoint, TransformPoint(oneHand, attachedLocal_)) > st.secondaryReleaseDistance)
            attached_ = false;
    }

    // Two-hand aim: swing the weapon about the primary grip so its socket line points at the secondary hand.
    bool twoHand = attached_ && aimSpan;
    bool twoHandValid = false;
    if (twoHand)
    {
        Vec3 desired = offPoint - primaryGrip.position;
        Vec3 socketLine = attachedLocal_ - primarySock.position;
        if (Normalize(&desired, st.minHandSeparation) && Normalize(&socketLine))
        {
            lastSwing_ = FromTo(Rotate(oneHand.rotation, socketLine), desired);
            twoHandValid = true;
        }
    }
    float target = twoHandValid ? 1.0f : 0.0f;
    float step = st.twoHandBlendSeconds > 0.0f ? dt / st.twoHandBlendSeconds : 1.0f;
    weight_ = target > weight_ ? std::min(target, weight_ + step) : std::max(target, weight_ - step);

    Pose weapon = oneHand;
    if (weight_ > 0.0f)
    {
        // Blending out keeps the last swing, applied to the current one-hand pose.
        Quat twoHandRotation = NormalizeQ(Mul(lastSwing_, oneHand.rotation));
        weapon.rotation = Slerp(oneHand.rotation, twoHandRotation, weight_);
        weapon.position = primaryGrip.position - Rotate(weapon.rotation, primarySock.position);
    }

    out->hasWeapon = true;
    out->weapon = weapon;
    out->primaryGrip = Compose(weapon, primarySock);
    out->dualGripped = attached_;
    out->twoHandAim = twoHandValid;
    out->twoHandWeight = weight_;
    out->offHandTargetValid = attached_;
    if (attached_)
        out->offHandTarget = Compose(weapon, MakePose(attachedLocal_, sockets->hasSecondary ? secondarySock.rotation : Quat{}));
    Pose muzzleLocal = sockets->hasMuzzle ? sockets->muzzle : MakePose(st.fallbackMuzzleOffset, Quat{});
    out->muzzle = Compose(weapon, muzzleLocal);
    out->aimOrigin = out->muzzle.position;
    out->aimDirection = ForwardOf(out->muzzle.rotation);
}

} // namespace bpvr
