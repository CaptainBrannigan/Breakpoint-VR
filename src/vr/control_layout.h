#pragma once
// Button layout by role. Bindings name a role (weapon hand / off hand) rather than a controller, so flipping the
// layout is just choosing which controller plays the weapon-hand role:
//   Off              - the right controller always (the layout never flips)
//   FollowHandedness - the default hand from the LeftHanded setting
//   FollowGrip       - whichever hand holds the weapon's primary grip right now
// A pending flip waits until no bound button is held on either controller, so a press never jumps hands mid-hold.
// The grip buttons are not part of the layout: they belong to holsters and the secondary grip.

#include "game_adapter.h"

#include <vector>

namespace bpvr {

enum class Control : int
{
    Fire,
    Aim,
    Reload,
    Jump,
    Crouch,
    Interact,
    Sprint,
    Melee,
    Map,
    Count,
};
const char* ControlName(Control c);

enum class Role : int
{
    WeaponHand,
    OffHand,
};

enum class Button : int
{
    Trigger,
    Primary,    // A / X
    Secondary,  // B / Y
    StickClick,
    Menu,
};

struct ButtonBinding
{
    Control control;
    Role role;
    Button button;
};

enum class LayoutFlip : int
{
    Off,
    FollowHandedness,
    FollowGrip,
};

struct LayoutSettings
{
    LayoutFlip flip = LayoutFlip::FollowGrip;
    bool flipSticks = true; // with the buttons, move to the off hand's stick and look to the weapon hand's
    std::vector<ButtonBinding> bindings;
    LayoutSettings();
};

struct ControlState
{
    bool down[static_cast<int>(Control::Count)] = {};
    Vec2 move;
    Vec2 look;
    Hand weaponSide = Hand::Right; // the controller currently playing the weapon-hand role
    bool flipPending = false;
};

class ControlLayout
{
public:
    void Resolve(const ControllerState hands[2], Hand gripHand, Hand defaultHand, const LayoutSettings& settings,
                 ControlState* out);
    Hand weaponSide() const { return side_; }

private:
    Hand side_ = Hand::Right;
    bool haveSide_ = false;
};

} // namespace bpvr
