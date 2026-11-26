#include "control_layout.h"

namespace bpvr {

const char* ControlName(Control c)
{
    switch (c)
    {
    case Control::Fire: return "Fire";
    case Control::Aim: return "Aim";
    case Control::Reload: return "Reload";
    case Control::Jump: return "Jump";
    case Control::Crouch: return "Crouch";
    case Control::Interact: return "Interact";
    case Control::Sprint: return "Sprint";
    case Control::Melee: return "Melee";
    case Control::Map: return "Map";
    default: return "?";
    }
}

LayoutSettings::LayoutSettings()
{
    // Right-handed defaults: weapon hand = right controller.
    bindings = {
        {Control::Fire, Role::WeaponHand, Button::Trigger},
        {Control::Aim, Role::OffHand, Button::Trigger},
        {Control::Jump, Role::WeaponHand, Button::Primary},       // A
        {Control::Reload, Role::WeaponHand, Button::Secondary},   // B
        {Control::Interact, Role::OffHand, Button::Primary},      // X
        {Control::Crouch, Role::OffHand, Button::Secondary},      // Y
        {Control::Sprint, Role::OffHand, Button::StickClick},
        {Control::Melee, Role::WeaponHand, Button::StickClick},
        {Control::Map, Role::OffHand, Button::Menu},
    };
}

namespace {

bool ButtonDown(const ControllerState& c, Button b)
{
    switch (b)
    {
    case Button::Trigger: return c.trigger;
    case Button::Primary: return c.primaryButton;
    case Button::Secondary: return c.secondaryButton;
    case Button::StickClick: return c.stickClick;
    case Button::Menu: return c.menuButton;
    }
    return false;
}

bool AnyLayoutButtonHeld(const ControllerState& c)
{
    return c.trigger || c.primaryButton || c.secondaryButton || c.stickClick || c.menuButton;
}

} // namespace

void ControlLayout::Resolve(const ControllerState hands[2], Hand gripHand, Hand defaultHand,
                            const LayoutSettings& settings, ControlState* out)
{
    *out = ControlState{};
    Hand wanted = Hand::Right;
    if (settings.flip == LayoutFlip::FollowHandedness)
        wanted = defaultHand;
    else if (settings.flip == LayoutFlip::FollowGrip)
        wanted = gripHand;

    if (!haveSide_)
    {
        side_ = wanted;
        haveSide_ = true;
    }
    else if (wanted != side_)
    {
        if (AnyLayoutButtonHeld(hands[0]) || AnyLayoutButtonHeld(hands[1]))
            out->flipPending = true;
        else
            side_ = wanted;
    }

    const ControllerState& weapon = hands[HandIndex(side_)];
    const ControllerState& off = hands[HandIndex(OtherHand(side_))];
    for (const ButtonBinding& b : settings.bindings)
    {
        const ControllerState& c = b.role == Role::WeaponHand ? weapon : off;
        if (c.tracked && ButtonDown(c, b.button))
            out->down[static_cast<int>(b.control)] = true;
    }
    if (settings.flipSticks)
    {
        out->move = off.stick;
        out->look = weapon.stick;
    }
    else
    {
        out->move = hands[HandIndex(Hand::Left)].stick;
        out->look = hands[HandIndex(Hand::Right)].stick;
    }
    out->weaponSide = side_;
}

} // namespace bpvr
