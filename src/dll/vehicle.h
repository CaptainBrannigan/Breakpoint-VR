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
//  - AUTOMATIC VEHICLE TYPE (2026-12-23, untested; user: "we also need to find a way to automatically identify motorcycles
//    still"): on set 5 (and while boarding, before the set comes) Auto now asks the game (GameVehicle below, read by game.cpp
//    VehicleTypeFrame from the attach on) -- its vehicle agent class,
//    its vehicle data type and the driver's input context: motorbike class / type 2 / context 5 = bike, type 4 / context 8 =
//    boat, anything else read = car. Nothing read: the vehicle's earlier result this session, then the boarding time (the
//    first vehicle input set 0.3-1.3 s after the attach on set 5 = bike: live 0.74-0.86 s on bikes, 1.84-1.87 s in cars),
//    then car. The profile's Type, when set, still always wins.
//  - DRONE PROFILE (2026-12-23, user: "give it it's own profile"): the d-pad drone (set 8 without a seat) has a vehicle
//    profile of its own under settings::kDroneVehicleKey, switched to by Frame as it starts; it stays in force after the
//    drone until the next boarding switches it.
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

// AUTOMATIC VEHICLE TYPE (above): what the game itself says the vehicle is -- game.cpp VehicleTypeFrame reads it (heap data
// only; FUNCTION_MAP "Automatic vehicle type"), Frame's Auto type uses it. The defaults = nothing read (and on foot).
struct GameVehicle
{
    static constexpr int kMaxContexts = 16;
    int agentClass = 0;    // the vehicle entity's agent component class: 0 none found, 1 motorbike (vtable GRB.exe+49C2D08),
                           // 2 land / car-type (+49C50A0), 3 non-land (+49C4058: boats and / or aircraft)
    int dataType = -1;     // the vehicle data's type (int +0x1C8): -1 unread; 2 motorbike, 3 helicopter, 4 boat, 8 airplane,
                           // 1 / 5 / 6 / 7 car-type
    int context = 0;       // the driver's vehicle input context the game pushed: 0 none / unread; 4 car-type, 5 motorbike,
                           // 6 helicopter, 7 airplane, 8 boat (a passenger gets context 3 only)
    int contextCount = -1; // the pushed context ids read at the vehicle input set (for the log): -1 unread
    int contexts[kMaxContexts] = {};
};

// Game thread, every frame. seat = the player's attachment parent (0 = none); key = the vehicle's id (0 = unknown); game =
// GameVehicle (above).
void Frame(bool attached, uintptr_t seat, int actionSet, unsigned long long key, const GameVehicle& game);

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

// ANALOG VEHICLE THROTTLE (2026-12-24, untested; settings.h kVehicleAnalogTriggers; user: "are our triggers being utilized as a
// variable input when driving, or is it 0 or 100 input? ... find a way for us to customize how much throttle a trigger press
// gives"). XInput thread (hooks.cpp AddVrPad), only while in a vehicle (the seat or the drone):
//  - TriggerBytes: the triggers' pull (vr_input.h PadState: 0..1, LT / RT) shaped by the vehicle profile -- dead zone, response
//    curve, start, RT / LT max -- into the pad's 0..255. False = not for this vehicle (a passenger seat, the state stale, or the
//    profile's analog triggers off): the caller keeps the old on / off triggers. analogL / analogR: the pull came from the
//    analog action (logs only).
//  - PulseTriggers: after ApplyPad (the flight stick's collective included), the PULSE fallback when the profile has it on: each
//    trigger's final value becomes on / off at that duty cycle. Nothing when off. The virtual pad only: no game call.
bool TriggerBytes(float ltPull, float rtPull, bool analogL, bool analogR, unsigned char* lt, unsigned char* rt);
void PulseTriggers(_XINPUT_GAMEPAD* pad);
// The last values the pad sent in a driven vehicle, the analog triggers on or off (any thread: game.cpp's throttle probe). pulls
// 0..1, bytes 0..255 (after the pulse); false = none in the last 0.5 s. (2026-12-24 review fix) ltShaped / rtShaped: the bytes
// BEFORE the pulse (= the sent ones when it is off); pulsing: the pulse changed them this poll.
bool SentTriggers(float* ltPull, float* rtPull, int* ltByte, int* rtByte, int* ltShaped = nullptr, int* rtShaped = nullptr,
                  bool* pulsing = nullptr);

} // namespace bpvr::vehicle
