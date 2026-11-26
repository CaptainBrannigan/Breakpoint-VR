#include "hands_controller.h"

#include <cstdio>

namespace bpvr {

HandsController::HandsController(IGameAdapter& game) : game_(game) {}

void HandsController::Update(const HandsFrameInput& in, HandsFrameOutput* out)
{
    *out = HandsFrameOutput{};
    char line[256];

    Hand defaultHand = settings_.leftHanded ? Hand::Left : Hand::Right;
    if (!haveHandedness_ || settings_.leftHanded != lastLeftHanded_)
    {
        weaponHand_ = defaultHand;
        grabbedBy_ = -1;
        solver_.Reset();
        haveHandedness_ = true;
        lastLeftHanded_ = settings_.leftHanded;
        std::snprintf(line, sizeof(line), "weapon hand: %s (default, %s-handed)", HandName(weaponHand_),
                      settings_.leftHanded ? "left" : "right");
        game_.Log(line);
    }

    // Equippable slots -> holsters (re-assigned only when the set changes).
    slotScratch_.clear();
    game_.ListEquipSlots(&slotScratch_);
    holsters_.SetSlots(slotScratch_, &game_);
    if (in.haveHead)
        holsters_.UpdateBody(in.head, settings_.leftHanded, settings_.holsters);

    WeaponIdentity weapon;
    const WeaponSockets* sockets = nullptr;
    const WeaponGripOverride* adjust = nullptr;
    if (game_.GetActiveWeapon(&weapon))
    {
        sockets = &sockets_.Get(game_, weapon);
        auto it = overrides_.find(weapon.name);
        if (it != overrides_.end())
            adjust = &it->second;
    }

    // Grip presses, in precedence order.
    bool offHandPressed = false;
    for (int h = 0; h < 2; ++h)
    {
        Hand hand = static_cast<Hand>(h);
        const ControllerState& c = in.hands[h];
        bool pressed = c.gripButton && !prevGrip_[h];
        bool released = !c.gripButton && prevGrip_[h];
        prevGrip_[h] = c.gripButton;
        bool isOff = hand == OtherHand(weaponHand_);

        if (pressed && c.tracked)
        {
            if (isOff && sockets && solver_.WouldAttach(c.grip.position))
            {
                offHandPressed = true;
            }
            else
            {
                int zone = in.haveHead ? holsters_.ZoneAt(c.grip.position) : -1;
                const EquipSlot* slot = holsters_.SlotInZone(zone);
                if (zone >= 0)
                {
                    out->grabbedZone[h] = zone;
                    std::snprintf(line, sizeof(line), "holster: %s hand grip in %s -> %s", HandName(hand),
                                  holsters_.zones()[zone].name.c_str(), slot ? slot->action.c_str() : "(empty)");
                    game_.Log(line);
                }
                if (slot)
                {
                    game_.PressAction(slot->action);
                    out->actionsPressed.push_back(slot->action);
                    if (slot->isWeapon && weaponHand_ != hand)
                    {
                        weaponHand_ = hand; // GripSolver detaches the secondary grip on the hand change
                        std::snprintf(line, sizeof(line), "weapon hand: %s (drew %s)", HandName(hand), slot->label.c_str());
                        game_.Log(line);
                    }
                    if (slot->isWeapon)
                        grabbedBy_ = h;
                }
                else if (isOff && zone < 0)
                {
                    offHandPressed = true; // may still slide onto the secondary grip while held
                }
            }
        }
        if (released)
        {
            if (settings_.holdToKeep && grabbedBy_ == h && weaponHand_ == hand && hand != defaultHand)
            {
                weaponHand_ = defaultHand;
                std::snprintf(line, sizeof(line), "weapon hand: back to %s (grip released, hold-to-keep)",
                              HandName(weaponHand_));
                game_.Log(line);
            }
            if (grabbedBy_ == h)
                grabbedBy_ = -1;
        }
    }

    solver_.Update(in.hands, weaponHand_, sockets, adjust, settings_.grip, offHandPressed, in.dt, &out->grip);
    layout_.Resolve(in.hands, weaponHand_, defaultHand, settings_.layout, &out->controls);
    out->weaponHand = weaponHand_;
}

} // namespace bpvr
