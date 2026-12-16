#pragma once
// VEHICLES (vehicle.cpp, 2026-12-10, user: "on vehicle entry I'd like to create a vehicle control module with per vehicle
// type settings. Like a dirtbike we'd simulate handlebars on grip, cars need a steering wheel, and a helicopter a flight
// stick").
//  - State, from the game thread (game.cpp's vehicle check): seated = the player attached to a parent (a seat); the
//    game's Steam Input action set; the vehicle's key (its body's first mesh piece id, stable across launches).
//  - Phase: boarding (the first kBoardingSeconds after the attach), seated, leaving (still attached, the action set no
//    longer a vehicle one).
//  - Type: the vehicle profile's "Type" (per vehicle key, settings.cpp "V<key>.<setting>"), Auto = from the action set
//    (5 car, 6 helicopter, 7 airplane, 8 drone, 4 passenger). Car / bike / boat all use set 5: set the type once per
//    vehicle in the dashboard.
//  - Controls, on the pad (XInput thread): steering wheel (either grip: the hands' angle about the wheel's axis),
//    handlebars (either grip: the hands' turn about up), flight stick (right grip: the hand's offset from where it
//    grabbed = the left stick, its twist = the right stick's x; left grip: up / down = RT / LT). Released = the normal
//    sticks.

#include <cstdint>

struct _XINPUT_GAMEPAD;

namespace bpvr::vehicle {

enum class Type
{
    None = 0,
    Car,
    Bike,
    Boat,
    Helicopter,
    Airplane,
    Drone,
    Passenger,
};

enum class Phase
{
    None = 0,
    Boarding,
    Seated,
    Leaving,
};

// Game thread, every frame. seat = the player's attachment parent (0 = none); key = the vehicle's id (0 = unknown).
void Frame(bool attached, uintptr_t seat, int actionSet, unsigned long long key);

bool Seated();                 // attached to a seat (any phase but None)
// SEAT ZERO (stereo.cpp, 2026-12-15 batch 3): the seat attaches so far -- bumped at each "vehicle: boarded seat" (a new attach or
// another seat), so a once-per-boarding step can key on it. Any thread.
unsigned AttachCount();
// VEHICLE STATE AGE (vehicle.cpp): the state was updated in the last 0.5 s. Any thread (the XInput side, hooks.cpp).
bool StateCurrent();
Phase CurrentPhase();
Type CurrentType();
const char* TypeName(Type t);

// HANDS ON THE CONTROLS (2026-12-10, user: "attach our hands to the controls on grip ... or maybe it's purely animation
// driven and we just need to allow full control of the gripped hands"): a hand holding the wheel / bars / stick is left to
// the game's animation (game.cpp skips its arm IK), which holds the vehicle's controls. Any thread.
bool HandOnControls(int side);
// XInput thread: the vehicle controls on the pad. True if they set the sticks (the caller skips its own).
bool ApplyPad(_XINPUT_GAMEPAD* pad);

} // namespace bpvr::vehicle
