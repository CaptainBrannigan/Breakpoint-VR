#pragma once
// What the VR hands layer needs from the game, and the types it shares with it. The layer itself never touches game
// memory: the game side implements IGameAdapter (engine reads, the game's own input actions), the test harness fakes it.

#include "bp_math.h"

#include <cstdint>
#include <string>
#include <vector>

namespace bpvr {

enum class Hand : int
{
    Left = 0,
    Right = 1,
};
inline Hand OtherHand(Hand h) { return h == Hand::Left ? Hand::Right : Hand::Left; }
inline int HandIndex(Hand h) { return static_cast<int>(h); }
inline const char* HandName(Hand h) { return h == Hand::Left ? "left" : "right"; }

// One controller this frame, already in rig space.
struct ControllerState
{
    bool tracked = false;
    Pose grip;                    // the controller's grip pose (palm centre); see GripSettings::handCalibration
    bool gripButton = false;
    bool trigger = false;
    bool primaryButton = false;   // A on the right controller, X on the left
    bool secondaryButton = false; // B / Y
    bool stickClick = false;
    bool menuButton = false;
    Vec2 stick;
};

// What a slot holds, for choosing its holster.
enum class ItemKind : int
{
    LongGun,    // rifles, shotguns, SMGs, snipers, LMGs
    Sidearm,    // pistols
    Throwable,  // frag, flashbang, diversion grenades
    Explosive,  // C4, mines
    Gadget,     // flare gun and similar
    Other,
    Count,
};
inline uint32_t KindBit(ItemKind k) { return 1u << static_cast<int>(k); }
const char* ItemKindName(ItemKind k);

// Something the character can equip with one of the game's own input actions (a hotkey).
struct EquipSlot
{
    std::string action;   // the game's input action name, e.g. "selectSidearm"
    std::string label;    // for logs and the dashboard
    ItemKind kind = ItemKind::Other;
    bool isWeapon = false; // drawn into the hand that grabbed it (throwables and explosives are not held as weapons)
    bool available = true; // the character has something in this slot
    int priority = 100;    // lower = assigned to a holster first
};

// The weapon in the character's hands.
struct WeaponIdentity
{
    uint64_t id = 0;       // changes when the weapon changes (entity / item id)
    std::string name;      // per-weapon overrides are keyed on this
    ItemKind kind = ItemKind::LongGun;
};

// Where a socket comes from, tried in order by SocketSearch (weapon_grip.h).
enum class SocketSource : int
{
    WeaponSocket,    // a named socket / bone on the weapon model, read in the weapon's frame
    CharacterBone,   // a character bone (e.g. Prop_RightHand, Ik_LeftHand) measured in the weapon's frame, from the
                     // game's own animated pose -- where the game's animation puts the hand on this gun
};

class IGameAdapter
{
public:
    virtual ~IGameAdapter() = default;

    // The weapon in the character's hands; false when nothing is held.
    virtual bool GetActiveWeapon(WeaponIdentity* out) = 0;

    // A socket for the weapon, as a pose in the weapon's local frame (+Y forward, +Z up). False if it doesn't exist.
    // CharacterBone measurements must come from the game's pose, before the VR layer moves any bone.
    virtual bool QuerySocket(uint64_t weaponId, SocketSource source, const char* name, Pose* outWeaponLocal) = 0;

    // Everything equippable right now. Until the inventory is traced, DefaultEquipSlots() (holsters.h) stands in.
    virtual void ListEquipSlots(std::vector<EquipSlot>* out) = 0;

    // Press one of the game's own input actions (press, hold the minimum time, release).
    virtual void PressAction(const std::string& action) = 0;

    // Optional log sink.
    virtual void Log(const char* /*message*/) {}
};

} // namespace bpvr
