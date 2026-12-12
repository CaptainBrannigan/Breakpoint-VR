#include "vehicle.h"

#include "log.h"
#include "settings.h"
#include "vr_input.h"
#include "vr_runtime.h"

#include <windows.h>
#include <Xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

// VEHICLES (vehicle.h). Live 2026-12-10 (helicopter, dirt bike, Humvee): boarding attaches the player to a parent (a
// generic entity, vtable GRB.exe+46A1368, a different object per vehicle) within ~0.1 s, and the game's Steam Input
// action set says what is driven: 4 passenger, 5 ground vehicle, 6 helicopter, 7 airplane, 8 drone.
//
// The controls work in SteamVR tracking space from the grab, so they need no vehicle geometry: grabbing (both grips for
// a wheel or handlebars, the right grip for a flight stick) takes the hands' places as the centre, and the input is how
// far they turned / moved from there. Letting go recentres (a real wheel would spring back; the game's own steering
// does). Not yet: a visible wheel / bars / stick, the hand meshes on them, the vehicle's own controls found in its
// model (the wheel's bone) -- the grab-relative controls don't need them to drive.

namespace bpvr::vehicle {
namespace {

std::atomic<int> g_phase{0};
std::atomic<int> g_type{0};
std::atomic<int> g_scheme{0}; // 0 none, 2 wheel, 3 handlebars, 4 flight stick (settings::kVehicleControlNames)
std::atomic<bool> g_active{false};

constexpr float kPi = 3.14159265f;

struct V3
{
    float x = 0, y = 0, z = 0;
};
V3 Sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Pos(const vr::HeadSample& s) { return {s.m[0][3], s.m[1][3], s.m[2][3]}; }
// A pose's forward (-z column), flat on the floor, normalized; false if it points straight up / down.
bool FlatForward(const vr::HeadSample& s, V3* out)
{
    V3 f{-s.m[0][2], 0.0f, -s.m[2][2]};
    const float l = std::sqrt(f.x * f.x + f.z * f.z);
    if (l < 1e-3f)
        return false;
    *out = {f.x / l, 0.0f, f.z / l};
    return true;
}
V3 RightOf(V3 f) { return {-f.z, 0.0f, f.x}; } // f x up

float Deadzone(float v)
{
    const float dz = std::clamp(settings::kVehicleDeadzone, 0.0f, 0.9f);
    const float a = std::fabs(v);
    if (a <= dz)
        return 0.0f;
    return std::copysign(std::fmin(1.0f, (a - dz) / (1.0f - dz)), v);
}

SHORT Thumb(float v) { return static_cast<SHORT>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)); }

Type ResolveType(int actionSet)
{
    if (actionSet == 4)
        return Type::Passenger;
    if (actionSet == 8)
        return Type::Drone;
    switch (settings::kVehicleType)
    {
    case 1: return Type::Car;
    case 2: return Type::Bike;
    case 3: return Type::Boat;
    case 4: return Type::Helicopter;
    case 5: return Type::Airplane;
    default: break;
    }
    switch (actionSet)
    {
    case 6: return Type::Helicopter;
    case 7: return Type::Airplane;
    default: return Type::Car; // 5, or a set that never updates
    }
}

int ResolveScheme(Type t)
{
    if (t == Type::Passenger || t == Type::None)
        return 0;
    const int c = settings::kVehicleControls;
    if (c == 1)
        return 0;
    if (c >= 2 && c <= 4)
        return c;
    switch (t)
    {
    case Type::Bike: return 3;
    case Type::Helicopter:
    case Type::Airplane:
    case Type::Drone: return 4;
    default: return 2; // car, boat
    }
}

// The controls' grab state (XInput thread only).
struct Grab
{
    int scheme = 0;
    bool wheel = false;     // wheel / handlebars held
    V3 centre, axisRight, axisFwd;
    float last[2] = {};     // per hand, its angle about the centre (wheel) / the bars' yaw (handlebars)
    bool handIn[2] = {};
    float acc = 0.0f;       // the turn since the grab, radians
    bool stick = false;     // flight stick held (right hand)
    V3 stick0, stickFwd, stickRight;
    V3 stickDir0;           // the controller's flat forward at the grab
    bool coll = false;      // collective held (left hand)
    float coll0 = 0.0f;
};
Grab g_grab;

void LogGrab(const char* what)
{
    static int logs = 0;
    if (logs++ < 40)
        BPVR_LOG("vehicle controls: %s", what);
}

} // namespace

const char* TypeName(Type t)
{
    switch (t)
    {
    case Type::Car: return "car";
    case Type::Bike: return "bike";
    case Type::Boat: return "boat";
    case Type::Helicopter: return "helicopter";
    case Type::Airplane: return "airplane";
    case Type::Drone: return "drone";
    case Type::Passenger: return "passenger";
    default: return "none";
    }
}

void Frame(bool attached, uintptr_t seat, int actionSet, unsigned long long key)
{
    static bool wasAttached = false;
    static unsigned long long attachAt = 0;
    static bool sawVehicleSet = false;
    static uintptr_t lastSeat = 0;
    const unsigned long long now = GetTickCount64();
    const bool vehicleSet = actionSet >= 4 && actionSet <= 8;
    if (attached && (!wasAttached || seat != lastSeat))
    {
        attachAt = now;
        sawVehicleSet = false;
        if (key)
            settings::SetActiveVehicle(key);
        BPVR_LOG("vehicle: boarded seat %p (vehicle %llX, input set %d)", reinterpret_cast<void*>(seat), key, actionSet);
    }
    if (!attached && wasAttached)
        BPVR_LOG("vehicle: off the seat (input set %d)", actionSet);
    wasAttached = attached;
    lastSeat = attached ? seat : 0;
    if (attached && vehicleSet)
        sawVehicleSet = true;
    Phase phase = Phase::None;
    if (attached)
    {
        if (now - attachAt < static_cast<unsigned long long>(std::fmax(0.0f, settings::kBoardingSeconds) * 1000.0f))
            phase = Phase::Boarding;
        // Leaving: still on the seat, but the game's input set went back to a non-vehicle one after a vehicle one (only
        // then: with a set that never updates, the seat stays "seated").
        else if (sawVehicleSet && !vehicleSet && actionSet != 10 && actionSet != 11)
            phase = Phase::Leaving;
        else
            phase = Phase::Seated;
    }
    const bool active = attached || actionSet == 8;
    const Type type = active ? ResolveType(actionSet) : Type::None;
    const int scheme = active ? ResolveScheme(type) : 0;
    const int prevPhase = g_phase.exchange(static_cast<int>(phase));
    const int prevType = g_type.exchange(static_cast<int>(type));
    const int prevScheme = g_scheme.exchange(scheme);
    g_active.store(active);
    if (prevPhase != static_cast<int>(phase) || prevType != static_cast<int>(type) || prevScheme != scheme)
    {
        static const char* const kPhase[4] = {"none", "boarding", "seated", "leaving"};
        BPVR_LOG("vehicle: %s, %s, controls %s (input set %d)", kPhase[static_cast<int>(phase)], TypeName(type),
                 settings::kVehicleControlNames[scheme == 0 ? 1 : scheme], actionSet);
    }
    if (active)
        snprintf(settings::gVehicleNote, sizeof(settings::gVehicleNote), "%s%s, %s", TypeName(type), settings::kVehicleType == 0 ? " (auto)" : "",
                 phase == Phase::Boarding ? "boarding" : phase == Phase::Leaving ? "leaving" : phase == Phase::Seated ? "seated" : "flying");
    else
        snprintf(settings::gVehicleNote, sizeof(settings::gVehicleNote), "not in a vehicle");
}

bool Seated() { return g_phase.load(std::memory_order_relaxed) != 0; }
Phase CurrentPhase() { return static_cast<Phase>(g_phase.load(std::memory_order_relaxed)); }
Type CurrentType() { return static_cast<Type>(g_type.load(std::memory_order_relaxed)); }

namespace {
bool ApplyPadImpl(_XINPUT_GAMEPAD* padIn)
{
    XINPUT_GAMEPAD* pad = reinterpret_cast<XINPUT_GAMEPAD*>(padIn);
    Grab& g = g_grab;
    const int scheme = g_active.load(std::memory_order_relaxed) ? g_scheme.load(std::memory_order_relaxed) : 0;
    if (scheme != g.scheme)
        g = Grab{}, g.scheme = scheme;
    if (!scheme || !pad)
        return false;
    vr::HeadSample hands[2], head;
    if (!vr::LatestHands(hands) || !vr::LatestHead(&head) || !head.valid)
        return false;
    const bool grip[2] = {vrinput::GripDown(0) && hands[0].valid, vrinput::GripDown(1) && hands[1].valid};
    V3 fwd;
    if (!FlatForward(head, &fwd))
        return false;
    bool set = false;
    if (scheme == 2 || scheme == 3)
    {
        // STEERING WHEEL / HANDLEBARS. Either hand grabs (2026-12-10, user: "could we make it per arm rather than both?"):
        // the first grip sets the centre between the two controllers (both tracked); each gripping hand then turns it.
        if (!g.wheel && (grip[0] || grip[1]) && hands[0].valid && hands[1].valid)
        {
            g.wheel = true;
            g.acc = 0.0f;
            const V3 a = Pos(hands[0]), b = Pos(hands[1]);
            g.centre = {0.5f * (a.x + b.x), 0.5f * (a.y + b.y), 0.5f * (a.z + b.z)};
            g.axisFwd = fwd;
            g.axisRight = RightOf(fwd);
            g.handIn[0] = g.handIn[1] = false;
            LogGrab(scheme == 2 ? "steering wheel grabbed" : "handlebars grabbed");
        }
        if (g.wheel && !grip[0] && !grip[1])
        {
            g.wheel = false;
            LogGrab("let go: the wheel recentres");
        }
        if (!g.wheel)
            return false;
        const V3 up{0.0f, 1.0f, 0.0f};
        float delta = 0.0f;
        int n = 0;
        for (int side = 0; side < 2; ++side)
        {
            if (!grip[side])
            {
                g.handIn[side] = false;
                continue;
            }
            float ang;
            if (scheme == 2)
            {
                // The wheel faces the driver: its plane = right x up at the grab; a hand's angle about the centre.
                const V3 d = Sub(Pos(hands[side]), g.centre);
                ang = std::atan2(Dot(d, up), Dot(d, g.axisRight));
            }
            else
            {
                // Handlebars: the line between the hands, turned about up (one hand: its own place about the centre).
                const V3 d = grip[0] && grip[1] ? Sub(Pos(hands[1]), Pos(hands[0])) : (side ? Sub(Pos(hands[1]), g.centre) : Sub(g.centre, Pos(hands[0])));
                ang = std::atan2(Dot(d, g.axisFwd) * -1.0f, Dot(d, g.axisRight));
            }
            if (g.handIn[side])
            {
                delta += std::remainder(ang - g.last[side], 2.0f * kPi);
                ++n;
            }
            g.last[side] = ang;
            g.handIn[side] = true;
        }
        if (n)
            g.acc += delta / static_cast<float>(n);
        // Wheel: clockwise (right hand down) turns right, the angle falls. Bars: the right grip back turns right.
        const float lock = (scheme == 2 ? settings::kWheelLockDeg : settings::kBarLockDeg) * (kPi / 180.0f);
        const float x = Deadzone((scheme == 2 ? -g.acc : g.acc) / std::fmax(0.05f, lock));
        pad->sThumbLX = Thumb(x);
        set = true;
    }
    else if (scheme == 4)
    {
        // FLIGHT STICK: the right hand's offset from its grab, in the head's flat frame at the grab: forward = stick up,
        // right = stick right; its twist = the right stick's x. The left hand up / down = RT / LT (the collective).
        if (!g.stick && grip[1])
        {
            g.stick = true;
            g.stick0 = Pos(hands[1]);
            g.stickFwd = fwd;
            g.stickRight = RightOf(fwd);
            if (!FlatForward(hands[1], &g.stickDir0))
                g.stickDir0 = fwd;
            LogGrab("flight stick grabbed");
        }
        if (g.stick && !grip[1])
        {
            g.stick = false;
            LogGrab("flight stick let go: centred");
        }
        if (g.stick)
        {
            const V3 d = Sub(Pos(hands[1]), g.stick0);
            const float throw_ = std::fmax(0.5f, settings::kStickThrowCm) * 0.01f;
            pad->sThumbLX = Thumb(Deadzone(Dot(d, g.stickRight) / throw_));
            pad->sThumbLY = Thumb(Deadzone(Dot(d, g.stickFwd) / throw_));
            V3 c;
            if (settings::kStickTwistDeg > 0.5f && FlatForward(hands[1], &c))
            {
                const float s = g.stickDir0.z * c.x - g.stickDir0.x * c.z; // (c0 x c).y
                const float ang = std::atan2(s, Dot(g.stickDir0, c));
                pad->sThumbRX = Thumb(Deadzone(-ang / (settings::kStickTwistDeg * kPi / 180.0f)));
            }
            set = true;
        }
        if (!g.coll && grip[0])
        {
            g.coll = true;
            g.coll0 = Pos(hands[0]).y;
        }
        if (g.coll && !grip[0])
            g.coll = false;
        if (g.coll && settings::kCollectiveCm > 0.5f)
        {
            const float v = Deadzone((Pos(hands[0]).y - g.coll0) / (settings::kCollectiveCm * 0.01f));
            const BYTE t = static_cast<BYTE>(std::lround(std::fabs(v) * 255.0f));
            if (v > 0.0f)
                pad->bRightTrigger = std::max(pad->bRightTrigger, t);
            else if (v < 0.0f)
                pad->bLeftTrigger = std::max(pad->bLeftTrigger, t);
            set = true;
        }
    }
    return set;
}

std::atomic<bool> g_handOn[2] = {};
} // namespace

bool HandOnControls(int side) { return side >= 0 && side < 2 && g_handOn[side].load(std::memory_order_relaxed); }

bool ApplyPad(_XINPUT_GAMEPAD* pad)
{
    const bool set = ApplyPadImpl(pad);
    // HANDS ON THE CONTROLS: which hands hold them now.
    const Grab& g = g_grab;
    bool on[2] = {};
    if (g.scheme == 2 || g.scheme == 3)
        for (int side = 0; side < 2; ++side)
            on[side] = g.wheel && vrinput::GripDown(side);
    else if (g.scheme == 4)
    {
        on[0] = g.coll;
        on[1] = g.stick;
    }
    for (int side = 0; side < 2; ++side)
        g_handOn[side].store(on[side], std::memory_order_relaxed);
    return set;
}
} // namespace bpvr::vehicle
