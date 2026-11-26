#pragma once
// Per-frame hands logic: which hand holds the weapon, holster grabs, the secondary grip, the aim, and the button
// layout. Call Update once per frame with rig-space controller and head poses; act on the output.
//
// Grip-press precedence (one press does one thing):
//   1. the off hand on the weapon's secondary grip (beats a holster zone that overlaps the gun)
//   2. a holster zone: presses its equip action; a weapon goes to the hand that grabbed it
//   3. any other off-hand press: may still take the secondary grip by sliding onto it while held

#include "control_layout.h"
#include "holsters.h"
#include "weapon_grip.h"

#include <map>
#include <string>
#include <vector>

namespace bpvr {

struct HandsSettings
{
    bool leftHanded = false; // default weapon hand, and mirrors the holster layout
    // false: a weapon drawn with the other hand stays there until the next draw. true: only while its grip is held,
    // then it goes back to the default hand.
    bool holdToKeep = false;
    GripSettings grip;
    HolsterSettings holsters;
    LayoutSettings layout;
};

struct HandsFrameInput
{
    ControllerState hands[2]; // index HandIndex(Hand::Left / Hand::Right)
    bool haveHead = false;
    Pose head;
    float dt = 1.0f / 90.0f;
};

struct HandsFrameOutput
{
    Hand weaponHand = Hand::Right;   // the hand on the primary grip
    GripResult grip;
    ControlState controls;
    std::vector<std::string> actionsPressed; // game actions sent this frame (equips)
    int grabbedZone[2] = {-1, -1};           // zone a grip press landed in this frame, per hand
};

class HandsController
{
public:
    explicit HandsController(IGameAdapter& game);

    void Update(const HandsFrameInput& in, HandsFrameOutput* out);

    HandsSettings& settings() { return settings_; }
    HolsterSystem& holsters() { return holsters_; }
    WeaponSocketCache& sockets() { return sockets_; }
    void SetWeaponOverride(const std::string& weaponName, const WeaponGripOverride& o) { overrides_[weaponName] = o; }
    Hand weaponHand() const { return weaponHand_; }

private:
    IGameAdapter& game_;
    HandsSettings settings_;
    HolsterSystem holsters_;
    WeaponSocketCache sockets_;
    GripSolver solver_;
    ControlLayout layout_;
    std::map<std::string, WeaponGripOverride> overrides_;
    std::vector<EquipSlot> slotScratch_;

    Hand weaponHand_ = Hand::Right;
    bool haveHandedness_ = false;
    bool lastLeftHanded_ = false;
    int grabbedBy_ = -1; // hand that drew the weapon from a holster, for holdToKeep
    bool prevGrip_[2] = {false, false};
};

} // namespace bpvr
