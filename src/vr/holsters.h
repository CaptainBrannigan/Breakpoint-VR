#pragma once
// Body holsters. Each zone sits at an offset from the head in a body frame that follows the head's yaw lazily, and
// holds one equip slot (one of the game's own "select..." input actions). A grip press inside a zone presses that
// action; for weapons, the hand that grabbed becomes the primary hand.
//
// Auto assignment: whenever the equippable slots change (a weapon picked up or dropped, or the list first arrives),
// every available slot goes to the first free zone that accepts its kind, in zone order. Pinned zones keep their slot.
// Left-handed mirrors the whole layout across the body.

#include "game_adapter.h"

#include <string>
#include <vector>

namespace bpvr {

struct HolsterZone
{
    std::string name;
    Vec3 offset;            // from the head, body frame: +X toward the right-handed dominant side, +Y forward, +Z up
    float radius = 0.14f;   // m
    uint32_t accepts = 0;   // KindBit mask
    std::string engineBone; // a character bone that marks this holster in the game (e.g. Holster_Chest), for later
    int slot = -1;          // index into the slot list, -1 = empty
    bool pinned = false;    // set by the user; auto assignment leaves it alone
};

struct HolsterSettings
{
    float bodyYawSlackDegrees = 40.0f; // the body turns with the head only past this
};

// The game's own equip actions (names from GRB.exe). Stand-in until the inventory is read from the game.
std::vector<EquipSlot> DefaultEquipSlots();
// Zones in preference order, right-handed.
std::vector<HolsterZone> DefaultHolsterZones();

struct HolsterGrab
{
    Hand hand = Hand::Right;
    int zone = -1;
    int slot = -1; // -1: the zone is empty
};

class HolsterSystem
{
public:
    HolsterSystem();

    // Replaces the slot list; re-assigns the zones when the set of available slots changed. Returns true if it did.
    bool SetSlots(const std::vector<EquipSlot>& slots, IGameAdapter* logTo = nullptr);
    // Clears every unpinned zone and assigns the available slots again.
    void AutoAssign(IGameAdapter* logTo = nullptr);

    // Per frame, before ZoneAt: moves the body frame with the head.
    void UpdateBody(const Pose& head, bool leftHanded, const HolsterSettings& settings);
    // The zone a hand is in (nearest centre within its radius), or -1.
    int ZoneAt(const Vec3& handPosition) const;
    Vec3 ZoneCentre(int zone) const;

    std::vector<HolsterZone>& zones() { return zones_; }
    const std::vector<EquipSlot>& slots() const { return slots_; }
    const EquipSlot* SlotInZone(int zone) const;
    bool haveBody() const { return haveBody_; }

private:
    std::vector<HolsterZone> zones_;
    std::vector<EquipSlot> slots_;
    std::string signature_;
    bool haveBody_ = false;
    float bodyYaw_ = 0.0f; // radians, atan2(forward.x, forward.y) in the rig's horizontal plane
    Vec3 headPosition_;
    bool leftHanded_ = false;
};

} // namespace bpvr
