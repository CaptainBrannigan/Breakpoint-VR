#include "vehicle.h"

#include "log.h"
#include "settings.h"
#include "stereo.h" // (2026-12-24, DRONE STEER: the flight stick's twist while the steer owns the right stick)
#include "vr_input.h"
#include "vr_runtime.h"

#include <windows.h>
#include <Xinput.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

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
std::atomic<unsigned> g_attachCount{0}; // (SEAT ZERO: AttachCount)
// VEHICLE STATE AGE (2026-12-15, review SL-3). Frame runs only from the game thread's per-frame code inside a stereo frame
// with a head pose (stereo.cpp UpdateEyesLocked -> game.cpp ExactHeadPoint -> IkFrame -- and not at all when IkFrame returns
// early: Third Person with head look off, or every body feature off), but the XInput hook (hooks.cpp AddVrPad) reads the
// state on every poll, flat too. With stereo off in the dashboard, a flat cutscene (Cutscene view 2) or the head pose lost,
// the last state stuck: after leaving a vehicle unseen the move stick stopped following the head, lean / ADS from
// alignment / the manual reload input stayed off and a grip drove the left stick through the old wheel or bars; after
// boarding unseen the controls stayed dead. The state is now stamped each Frame, and the XInput side reads it as "not in
// a vehicle" once it is older than kStaleMs (as LeanStick does with its own): StateCurrent() for hooks.cpp, and the pad
// controls here (no controls, the grab kept -- a hitch never re-centres a held stick). Seated / CurrentPhase / CurrentType
// stay the last state: their other readers (game.cpp's body hand-off and IK, stereo.cpp's camera steer) run inside the
// stereo frame, some before that frame's Frame -- aged, the first frame after every menu while seated read "on foot".
// 500 ms: past any ordinary frame and most hitches, short against the cases above.
constexpr unsigned long long kStaleMs = 500;
std::atomic<unsigned long long> g_frameMs{0};
bool Fresh()
{
    const unsigned long long t = g_frameMs.load(std::memory_order_relaxed);
    return t && GetTickCount64() - t <= kStaleMs;
}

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

// AUTOMATIC VEHICLE TYPE (vehicle.h; 2026-12-23, user: "we also need to find a way to automatically identify motorcycles still").
// Where a type came from: the first-set log line and the dashboard note ("bike (auto: game)") say it.
enum class TypeSource
{
    None = 0,
    InputSet,     // passenger 4, drone 8, helicopter 6, airplane 7 (as before)
    Manual,       // the profile's Type
    GameClass,    // the vehicle's agent class (game.cpp VehicleGameClass)
    GameType,     // the vehicle data's type
    GameContext,  // the driver's input context
    Remembered,   // this vehicle's earlier result this session (the game's reads failing now)
    BoardingTime, // set 5 under kFastBoardMs after the attach
    Default,      // car, as before
};

const char* SourceName(TypeSource s)
{
    switch (s)
    {
    case TypeSource::InputSet: return "the input set";
    case TypeSource::Manual: return "the profile";
    case TypeSource::GameClass: return "game class";
    case TypeSource::GameType: return "game type";
    case TypeSource::GameContext: return "game context";
    case TypeSource::Remembered: return "this vehicle's earlier boarding";
    case TypeSource::BoardingTime: return "boarding time";
    case TypeSource::Default: return "nothing read: car";
    default: return "none";
    }
}

// The Type row's note after the type, on Auto.
const char* AutoNote(TypeSource s)
{
    switch (s)
    {
    case TypeSource::GameClass:
    case TypeSource::GameType:
    case TypeSource::GameContext: return " (auto: game)";
    case TypeSource::Remembered: return " (auto: remembered)";
    case TypeSource::BoardingTime: return " (auto: boarding time)";
    default: return " (auto)";
    }
}

// THE BOARDING TIME (Frame, at the first vehicle input set after the attach; the research's 5 bike boardings 0.74-0.86 s, 7
// car-like ones 1.84-1.87 s, passenger seats 1.88-1.90 s, a helicopter 2.12 s): set 5 under kFastBoardMs = a bike. Only when the
// game's own reads gave nothing. Not under kFastBoardMinMs: that is no boarding -- the set already in at the attach (a seat
// link that flickered while driving, a seat change), which would otherwise read as the fastest bike. Game thread only.
constexpr unsigned long long kFastBoardMs = 1300, kFastBoardMinMs = 300;
bool g_fastBoard = false;
long long g_boardDelayMs = -1; // the attach to the first vehicle input set; -1 = none yet
// Per vehicle key, the last type the game's reads (or the helicopter / airplane input sets) gave this session -- used when a
// later boarding's reads fail. Game thread only.
std::unordered_map<unsigned long long, Type> g_known;

// The vehicle's own type from the game, the first rule that applies (the user's Type and the input sets are decided before):
Type GameRules(int actionSet, const GameVehicle& g, unsigned long long key, TypeSource* src)
{
    // Boat: the data type 4 or the boat context 8; or the non-land class on set 5 with the type unread (helicopters get set 6,
    // airplanes set 7).
    if (g.dataType == 4 || g.context == 8 || (g.agentClass == 3 && g.dataType < 0 && actionSet == 5))
    {
        *src = g.dataType == 4 ? TypeSource::GameType : g.context == 8 ? TypeSource::GameContext : TypeSource::GameClass;
        return Type::Boat;
    }
    // Bike: the motorbike class -- the class decides bike or not over the type and the context (a disagreement is logged at the
    // first vehicle set) -- or, with no class found, the type 2 or the motorbike context 5.
    if (g.agentClass == 1)
    {
        *src = TypeSource::GameClass;
        return Type::Bike;
    }
    if (g.agentClass == 0 && (g.dataType == 2 || g.context == 5))
    {
        *src = g.dataType == 2 ? TypeSource::GameType : TypeSource::GameContext;
        return Type::Bike;
    }
    // Helicopter / airplane by the type: what counts while boarding, before their input set (6 / 7, AutoType) arrives.
    if (g.dataType == 3 || g.dataType == 8)
    {
        *src = TypeSource::GameType;
        return g.dataType == 3 ? Type::Helicopter : Type::Airplane;
    }
    // Car: any other class, type or the car-type context 4.
    if (g.agentClass || g.dataType > 0 || g.context == 4)
    {
        *src = g.agentClass ? TypeSource::GameClass : g.dataType > 0 ? TypeSource::GameType : TypeSource::GameContext;
        return Type::Car;
    }
    // Nothing read: this vehicle's earlier result, the boarding time, car (as before).
    if (key)
    {
        const auto it = g_known.find(key);
        if (it != g_known.end())
        {
            *src = TypeSource::Remembered;
            return it->second;
        }
    }
    if (g_fastBoard)
    {
        *src = TypeSource::BoardingTime;
        return Type::Bike;
    }
    *src = TypeSource::Default;
    return Type::Car;
}

// Auto: the input sets that say it (passenger, drone, helicopter, airplane -- unchanged), then the game's own rules.
Type AutoType(int actionSet, const GameVehicle& g, unsigned long long key, TypeSource* src)
{
    *src = TypeSource::InputSet;
    switch (actionSet)
    {
    case 4: return Type::Passenger;
    case 8: return Type::Drone;
    case 6: return Type::Helicopter;
    case 7: return Type::Airplane;
    default: return GameRules(actionSet, g, key, src); // 5, the boarding before the set, or a set that never updates
    }
}

// The profile's Type (1-5), None on Auto.
Type ManualType()
{
    switch (settings::kVehicleType)
    {
    case 1: return Type::Car;
    case 2: return Type::Bike;
    case 3: return Type::Boat;
    case 4: return Type::Helicopter;
    case 5: return Type::Airplane;
    default: return Type::None;
    }
}

// The type in force: passenger (set 4) and drone (set 8) first, then the profile's Type -- the user's Type always wins -- then
// Auto (autoType / autoSrc: AutoType's this frame).
Type ResolveType(int actionSet, Type autoType, TypeSource autoSrc, TypeSource* src)
{
    if (actionSet != 4 && actionSet != 8)
    {
        const Type manual = ManualType();
        if (manual != Type::None)
        {
            *src = TypeSource::Manual;
            return manual;
        }
    }
    *src = autoSrc;
    return autoType;
}

// (the first-set log) The family each of the game's signals says -- 1 motorbike, 2 car-type, 3 non-land, 0 none -- and whether
// two of them differ.
int FamilyOfType(int t) { return t == 2 ? 1 : (t == 1 || (t >= 5 && t <= 7)) ? 2 : (t == 3 || t == 4 || t == 8) ? 3 : 0; }
int FamilyOfContext(int c) { return c == 5 ? 1 : c == 4 ? 2 : (c >= 6 && c <= 8) ? 3 : 0; }
void Disagreement(const GameVehicle& g, char* out, size_t n)
{
    static const char* const kClass[4] = {"none", "motorbike", "car-type", "non-land"};
    const int f[3] = {g.agentClass, FamilyOfType(g.dataType), FamilyOfContext(g.context)};
    bool differ = false;
    for (int a = 0; a < 3; ++a)
        for (int b = a + 1; b < 3; ++b)
            differ = differ || (f[a] && f[b] && f[a] != f[b]);
    if (differ)
        snprintf(out, n, " -- the game's signals DISAGREE (class %s, type %d, context %d)", kClass[std::clamp(g.agentClass, 0, 3)], g.dataType, g.context);
    else
        out[0] = 0;
}

void FormatContexts(const GameVehicle& g, char* out, size_t n)
{
    if (g.contextCount < 0)
    {
        snprintf(out, n, "unread");
        return;
    }
    size_t used = static_cast<size_t>(snprintf(out, n, "{"));
    for (int i = 0; i < g.contextCount && used + 16 < n; ++i)
        used += static_cast<size_t>(snprintf(out + used, n - used, "%s%d", i ? " " : "", g.contexts[i]));
    snprintf(out + used, n - used, "} (driver context %d)", g.context);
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

void Frame(bool attached, uintptr_t seat, int actionSet, unsigned long long key, const GameVehicle& game)
{
    static bool wasAttached = false;
    static unsigned long long attachAt = 0;
    static bool sawVehicleSet = false;
    static uintptr_t lastSeat = 0;
    // SEAT TYPE HELD (2026-12-15, review SL-9): the type resolved at this seat's last vehicle input set (4-8).
    static Type seatType = Type::None;
    static TypeSource seatSrc = TypeSource::None; // (AUTOMATIC VEHICLE TYPE: where seatType came from)
    const unsigned long long now = GetTickCount64();
    const bool vehicleSet = actionSet >= 4 && actionSet <= 8;
    if (attached && (!wasAttached || seat != lastSeat))
    {
        attachAt = now;
        sawVehicleSet = false;
        seatType = Type::None;
        seatSrc = TypeSource::None;
        g_fastBoard = false; // (AUTOMATIC VEHICLE TYPE: this boarding's time comes at its first vehicle input set)
        g_boardDelayMs = -1;
        if (key)
            settings::SetActiveVehicle(key);
        const unsigned n = g_attachCount.fetch_add(1, std::memory_order_relaxed) + 1; // (SEAT ZERO)
        BPVR_LOG("vehicle: boarded seat %p (vehicle %llX, input set %d; seat attach #%u)", reinterpret_cast<void*>(seat), key, actionSet, n);
    }
    if (!attached && wasAttached)
        BPVR_LOG("vehicle: off the seat (input set %d)", actionSet);
    wasAttached = attached;
    lastSeat = attached ? seat : 0;
    // DRONE PROFILE (settings.h kDroneVehicleKey; 2026-12-23, user: "give it it's own profile"): only a new seat switched the
    // vehicle profile, so the d-pad drone (input set 8 without a seat) flew on whichever vehicle's was last in force. It has its
    // own now, switched to as the drone starts -- before this frame's ResolveScheme reads its Controls. When the drone ends the
    // profile stays in force, as a vehicle's does after its seat, until the next boarding switches it: the drone's key is never a
    // real vehicle's, so a boarding with a vehicle key always does (one whose key wasn't found switches nothing, as before). So
    // the dashboard still names the drone after it lands, to tune it then, and a menu or pop-up mid-flight (input set 10 / 11,
    // then 8 again) doesn't swap the profiles back and forth. The drone flown from a seat, if the game allows it, keeps the
    // seat's profile (the seat logic is unchanged).
    static bool wasDrone = false;
    const bool drone = !attached && actionSet == 8;
    if (drone && !wasDrone)
    {
        settings::SetActiveVehicle(settings::kDroneVehicleKey);
        static int droneLogs = 0;
        if (droneLogs++ < 40)
            BPVR_LOG("vehicle: the drone's own profile (input set 8, no seat)");
    }
    wasDrone = drone;
    // AUTOMATIC VEHICLE TYPE: the boarding time, at the first vehicle input set after the attach (before ResolveType below uses it).
    const bool firstSet = attached && vehicleSet && !sawVehicleSet;
    if (firstSet)
    {
        g_boardDelayMs = static_cast<long long>(now - attachAt);
        g_fastBoard = actionSet == 5 && now - attachAt >= kFastBoardMinMs && now - attachAt < kFastBoardMs;
    }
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
    // SEAT TYPE HELD (above). ResolveType sends every set but 4 / 6 / 7 / 8 to "car" on Auto, so the game's UI set (10:
    // conversations and cutscenes, which stay in stereo; 11: pop-ups) and the leaving sets (2, 3, 9) while seated turned a
    // helicopter or a plane into a car and back -- the scheme 4 -> 2 -> 4, which resets the grab: a held flight stick
    // re-centred wherever the hand was and the collective reset; a passenger briefly got the wheel. Once this seat has had
    // a vehicle set, a non-vehicle set keeps the type resolved there (and so its scheme).
    // (AUTOMATIC VEHICLE TYPE: Auto's answer every frame, the game's reads included -- the profile's Type still wins in ResolveType.)
    const unsigned long long typeKey = attached ? key : 0;
    TypeSource autoSrc = TypeSource::None, src = TypeSource::None;
    const Type autoType = active ? AutoType(actionSet, game, typeKey, &autoSrc) : Type::None;
    Type type = active ? ResolveType(actionSet, autoType, autoSrc, &src) : Type::None;
    if (attached && vehicleSet)
        seatType = type, seatSrc = src;
    else if (attached && sawVehicleSet && seatType != Type::None)
        type = seatType, src = seatSrc;
    // Remembered per vehicle once its input set is in: the game's own answer (or the helicopter / airplane set), for a later
    // boarding of this vehicle whose reads fail.
    // (2026-12-23 review finding 2: a bike found only by its boarding time is remembered too -- measured once, at the first vehicle
    // set of a real boarding -- so a one-frame link drop or a seat change mid-ride (which measures ~0 s) keeps the handlebars
    // instead of falling to car and resetting the grab.)
    if (typeKey && vehicleSet &&
        (autoSrc == TypeSource::GameClass || autoSrc == TypeSource::GameType || autoSrc == TypeSource::GameContext ||
         (autoSrc == TypeSource::InputSet && (autoType == Type::Helicopter || autoType == Type::Airplane)) ||
         (firstSet && autoSrc == TypeSource::BoardingTime && autoType == Type::Bike)))
        g_known[typeKey] = autoType;
    // The first vehicle input set's line (40 a session): the boarding time, the game's contexts, what Auto says and from what,
    // and the profile's Type against it.
    if (firstSet)
    {
        static int logs = 0;
        if (logs++ < 40)
        {
            char ctx[128], disagree[128], profile[96], vehicleNote[96] = "";
            FormatContexts(game, ctx, sizeof(ctx));
            Disagreement(game, disagree, sizeof(disagree));
            const char* typeName = settings::kVehicleTypeNames[std::clamp(settings::kVehicleType, 0, 5)];
            const Type manual = ManualType();
            if (actionSet == 4 || actionSet == 8)
                snprintf(profile, sizeof(profile), "%s (not used: %s)", typeName, actionSet == 4 ? "a passenger seat" : "the drone's set");
            else if (manual == Type::None)
                snprintf(profile, sizeof(profile), "Auto");
            else
                snprintf(profile, sizeof(profile), "%s (manual) -- %s", typeName, manual == autoType ? "agrees" : "DISAGREES");
            if (actionSet == 4)
            {
                // A passenger seat: what the vehicle itself is (a bike's pillion should stay "passenger").
                TypeSource vs = TypeSource::None;
                const Type vt = GameRules(5, game, typeKey, &vs);
                snprintf(vehicleNote, sizeof(vehicleNote), "; the vehicle itself: %s (from %s)", TypeName(vt), SourceName(vs));
            }
            const char* rule = actionSet != 5 ? "not used off set 5"
                               : g_boardDelayMs < static_cast<long long>(kFastBoardMinMs) ? "not used: under 0.3 s, no boarding"
                               : g_fastBoard ? "bike, under 1.3 s"
                                             : "car, 1.3 s or more";
            BPVR_LOG("vehicle: input set %d %.2f s after the attach (boarding-time rule: %s); game input contexts %s; auto type %s (from %s)%s%s; "
                     "the profile's Type %s",
                     actionSet, g_boardDelayMs / 1000.0, rule, ctx, TypeName(autoType), SourceName(autoSrc), vehicleNote, disagree, profile);
        }
    }
    const int scheme = active ? ResolveScheme(type) : 0;
    const int prevPhase = g_phase.exchange(static_cast<int>(phase));
    const int prevType = g_type.exchange(static_cast<int>(type));
    const int prevScheme = g_scheme.exchange(scheme);
    g_active.store(active);
    // VEHICLE STATE AGE: logged when the state comes back after going stale (once per stale spell, 20 a session).
    {
        static int staleLogs = 0;
        const unsigned long long was = g_frameMs.exchange(now, std::memory_order_relaxed);
        if (was && now - was > kStaleMs && (active || prevPhase != 0) && staleLogs++ < 20)
            BPVR_LOG("vehicle: the state is current again after %.1f s without the vehicle check (stereo off / no head pose); the pad "
                     "read it as not in a vehicle meanwhile", (now - was) / 1000.0);
    }
    if (prevPhase != static_cast<int>(phase) || prevType != static_cast<int>(type) || prevScheme != scheme)
    {
        static const char* const kPhase[4] = {"none", "boarding", "seated", "leaving"};
        BPVR_LOG("vehicle: %s, %s, controls %s (input set %d)", kPhase[static_cast<int>(phase)], TypeName(type),
                 settings::kVehicleControlNames[scheme == 0 ? 1 : scheme], actionSet);
    }
    // (AUTOMATIC VEHICLE TYPE: on Auto the note says where the type came from -- "bike (auto: game)", "(auto: boarding time)",
    // "(auto: remembered)"; "(auto)" for the input sets and the plain car.)
    if (active)
        snprintf(settings::gVehicleNote, sizeof(settings::gVehicleNote), "%s%s, %s", TypeName(type), src != TypeSource::Manual ? AutoNote(src) : "",
                 phase == Phase::Boarding ? "boarding" : phase == Phase::Leaving ? "leaving" : phase == Phase::Seated ? "seated" : "flying");
    else
        snprintf(settings::gVehicleNote, sizeof(settings::gVehicleNote), "not in a vehicle");
}

bool Seated() { return g_phase.load(std::memory_order_relaxed) != 0; }
unsigned AttachCount() { return g_attachCount.load(std::memory_order_relaxed); } // (SEAT ZERO; declared in vehicle.h)
Phase CurrentPhase() { return static_cast<Phase>(g_phase.load(std::memory_order_relaxed)); }
Type CurrentType() { return static_cast<Type>(g_type.load(std::memory_order_relaxed)); }
// VEHICLE STATE AGE (above): the state was updated in the last kStaleMs. (Declared in vehicle.h.)
bool StateCurrent() { return Fresh(); }

namespace {
bool ApplyPadImpl(_XINPUT_GAMEPAD* padIn)
{
    XINPUT_GAMEPAD* pad = reinterpret_cast<XINPUT_GAMEPAD*>(padIn);
    Grab& g = g_grab;
    // (VEHICLE STATE AGE: a stale state = no vehicle controls, the grab kept as it was -- only a real scheme change resets it.)
    if (!Fresh())
        return false;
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
                const float twist = Deadzone(-ang / (settings::kStickTwistDeg * kPi / 180.0f));
                // (2026-12-24, DRONE STEER: while the drone camera is steered to where you look, the twist turns the view base like the
                // right stick -- stereo.cpp -- instead of overwriting the steer's stick)
                if (stereo::DroneSteerOwnsYaw())
                    stereo::NoteDroneTwist(twist);
                else
                    pad->sThumbRX = Thumb(twist);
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
    const bool current = Fresh(); // (VEHICLE STATE AGE: no hand on the controls while the state is stale)
    if (current && (g.scheme == 2 || g.scheme == 3))
        for (int side = 0; side < 2; ++side)
            on[side] = g.wheel && vrinput::GripDown(side);
    else if (current && g.scheme == 4)
    {
        on[0] = g.coll;
        on[1] = g.stick;
    }
    for (int side = 0; side < 2; ++side)
        g_handOn[side].store(on[side], std::memory_order_relaxed);
    return set;
}

// ==== ANALOG VEHICLE THROTTLE (vehicle.h, settings.h kVehicleAnalogTriggers; 2026-12-24, untested) ====
// User (2026-12-24): "Also are our triggers being utilized as a variable input when driving, or is it 0 or 100 input? If it's
// just being used as a button press please fix that, but if the game ignores the variable amount I'd like you to trace into the
// vehicle driving system and find a way for us to customize how much throttle a trigger press gives".
// They were on / off: vr_input.cpp sent the trigger's click as 0 or 255. The game's side (static only, FUNCTION_MAP "Analog
// vehicle throttle"): actions 0x26 (RT, throttle) / 0x25 (LT, brake / reverse) are read as floats by the shared agent input
// handler GRB.exe+353D2E0, clamped at 0 and copied unthresholded into the vehicle's input module (component +0x5A0, +0xE4 / +0xE8);
// the physics' driver input class is Havok's analog one (accelerator = the pedal position, unscaled). So the analog pull should
// give a partial throttle; the throttle probe (game.cpp VehicleThrottleProbe) logs the game's values against ours to prove it, and
// the PULSE fallback is there if it turns out on / off after all. Everything here is the virtual pad: no game call, no write.
namespace {
std::atomic<float> g_sentPull[2] = {}; // [0] LT, [1] RT
std::atomic<int> g_sentByte[2] = {};
std::atomic<int> g_shapedByte[2] = {}; // (2026-12-24 review fix) before the pulse: the probe's change test while the pulse runs
std::atomic<bool> g_sentPulse{false};
std::atomic<unsigned long long> g_sentMs{0};
thread_local bool t_shaped = false; // TriggerBytes shaped this poll's triggers (PulseTriggers reads and clears it)
thread_local bool t_driven = false; // TriggerBytes found a driven vehicle this poll, shaped or not (the analog triggers off)
thread_local float t_pull[2] = {};

// A driven vehicle: the state current, active (a seat or the drone), and not a passenger seat.
bool DrivenNow()
{
    if (!Fresh() || !g_active.load(std::memory_order_relaxed))
        return false;
    const Type t = static_cast<Type>(g_type.load(std::memory_order_relaxed));
    return t != Type::None && t != Type::Passenger;
}

// out = 0 at or below the dead zone, else Start + (Max - Start) * t^Curve, t = (pull - dz) / (kTriggerFull - dz). Start >= Max = Max.
// (2026-12-24 review fix) Top saturation: some controllers report a full trigger pull a little under 1.0 (0.97 or so), which never
// reached the profile's max and, with the pulse on, never reached the solid 250 -- a held trigger dropped out for 35 ms every
// second. A pull of kTriggerFull or more now counts as a full pull ("the throttle to answer the trigger").
constexpr float kTriggerFull = 0.97f;
float ShapeTrigger(float pull, float maxOut)
{
    const float dz = std::clamp(settings::kVehicleTriggerDeadzone, 0.0f, 0.5f);
    if (!(pull > dz))
        return 0.0f;
    float t = std::fmin(1.0f, (pull - dz) / std::fmax(0.01f, kTriggerFull - dz));
    t = std::pow(t, std::clamp(settings::kVehicleTriggerCurve, 0.25f, 4.0f));
    const float m = std::clamp(maxOut, 0.0f, 1.0f);
    const float s = std::clamp(settings::kVehicleTriggerStart, 0.0f, 0.6f);
    return s >= m ? m : s + (m - s) * t;
}

unsigned char TriggerByte(float v) { return static_cast<unsigned char>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }

// THE PULSE (PWM): on for duty x period, off for the rest. Each phase lasts at least kPulseMinMs (the game samples the pad once a
// frame -- a shorter phase could fall between two polls), the other one stretched to keep the duty; no phase over kPulseMaxMs (a
// tiny duty would otherwise wait seconds). 250 / 255 and up = solidly on, 0 = off.
// (2026-12-24 review fix) The phase keeps its START, and its length is recomputed from the CURRENT value on every poll: a pull that
// changes mid-phase ends the phase as soon as the new length has passed, instead of waiting out up to 1 s of a phase computed for
// the old duty (a light pull's long off phase delayed a harder pull -- the user wants the throttle to answer the trigger).
constexpr double kPulseMinMs = 35.0, kPulseMaxMs = 1000.0;
struct Pulse
{
    bool on = false;
    bool running = false; // a phase is under way (start valid)
    double start = 0.0;   // when the current phase began
};
Pulse g_pulse[2]; // (XInput thread)

double NowMs()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

unsigned char PulseOne(Pulse& p, unsigned char value, double now)
{
    if (value == 0)
    {
        p = Pulse{};
        return 0;
    }
    if (value >= 250)
    {
        p.on = true; // (solidly on; a drop below continues this on phase from the last solid poll)
        p.running = true;
        p.start = now;
        return 255;
    }
    if (!p.running)
    {
        p.on = true; // (a fresh pull starts with its on phase)
        p.running = true;
        p.start = now;
        return 255;
    }
    // The current phase's length for the value NOW.
    const double d = value / 255.0;
    const double period = std::clamp(static_cast<double>(settings::kVehicleThrottlePulseMs), 40.0, 500.0);
    double onMs = d * period, offMs = (1.0 - d) * period;
    if (onMs < kPulseMinMs)
    {
        offMs *= kPulseMinMs / onMs;
        onMs = kPulseMinMs;
    }
    if (offMs < kPulseMinMs)
    {
        onMs *= kPulseMinMs / offMs;
        offMs = kPulseMinMs;
    }
    if (now >= p.start + std::fmin(kPulseMaxMs, p.on ? onMs : offMs))
    {
        p.on = !p.on;
        p.start = now;
    }
    return p.on ? 255 : 0;
}
} // namespace

bool TriggerBytes(float ltPull, float rtPull, bool analogL, bool analogR, unsigned char* lt, unsigned char* rt)
{
    t_shaped = false;
    t_driven = DrivenNow() && lt && rt;
    t_pull[0] = ltPull;
    t_pull[1] = rtPull;
    if (!t_driven || !settings::kVehicleAnalogTriggers)
        return false; // (a driven vehicle with the analog triggers off: still noted for the logs and the probe -- the A / B test)
    *lt = TriggerByte(ShapeTrigger(ltPull, settings::kVehicleBrakeMax));
    *rt = TriggerByte(ShapeTrigger(rtPull, settings::kVehicleThrottleMax));
    t_shaped = true;
    // The profile's trigger rows, logged when they change (20 a session) -- with the pull's source.
    {
        static float last[7] = {-1, -1, -1, -1, -1, -1, -1};
        static int logs = 0;
        const float now[7] = {settings::kVehicleTriggerDeadzone, settings::kVehicleTriggerCurve, settings::kVehicleTriggerStart,
                              settings::kVehicleThrottleMax,     settings::kVehicleBrakeMax,     settings::kVehicleThrottlePulse ? 1.0f : 0.0f,
                              settings::kVehicleThrottlePulseMs};
        if (memcmp(last, now, sizeof(now)) != 0 && logs < 20)
        {
            ++logs;
            memcpy(last, now, sizeof(now));
            char pulse[48];
            if (settings::kVehicleThrottlePulse)
                snprintf(pulse, sizeof(pulse), "on, %.0f ms period", settings::kVehicleThrottlePulseMs);
            else
                snprintf(pulse, sizeof(pulse), "off");
            BPVR_LOG("vehicle triggers: analog (%s) -- dead zone %.2f, curve %.2f, start %.2f, RT max %.2f, LT max %.2f, pulse %s; pull source LT %s, RT %s",
                     TypeName(CurrentType()), now[0], now[1], now[2], now[3], now[4], pulse, analogL ? "analog" : "CLICK (pull not bound)",
                     analogR ? "analog" : "CLICK (pull not bound)");
        }
    }
    return true;
}

void PulseTriggers(_XINPUT_GAMEPAD* padIn)
{
    XINPUT_GAMEPAD* pad = reinterpret_cast<XINPUT_GAMEPAD*>(padIn);
    const bool shaped = t_shaped, driven = t_driven;
    t_shaped = t_driven = false;
    if (!driven || !pad)
    {
        g_pulse[0] = g_pulse[1] = Pulse{};
        return;
    }
    const unsigned char before[2] = {pad->bLeftTrigger, pad->bRightTrigger};
    const bool pulse = shaped && settings::kVehicleThrottlePulse; // (the pulse only on the analog triggers: its row shows with them)
    if (pulse)
    {
        const double now = NowMs();
        pad->bLeftTrigger = PulseOne(g_pulse[0], before[0], now);
        pad->bRightTrigger = PulseOne(g_pulse[1], before[1], now);
    }
    else
        g_pulse[0] = g_pulse[1] = Pulse{};
    const unsigned long long ms = GetTickCount64();
    g_sentPull[0].store(t_pull[0], std::memory_order_relaxed);
    g_sentPull[1].store(t_pull[1], std::memory_order_relaxed);
    g_sentByte[0].store(pad->bLeftTrigger, std::memory_order_relaxed);
    g_sentByte[1].store(pad->bRightTrigger, std::memory_order_relaxed);
    g_shapedByte[0].store(before[0], std::memory_order_relaxed);
    g_shapedByte[1].store(before[1], std::memory_order_relaxed);
    g_sentPulse.store(pulse, std::memory_order_relaxed);
    g_sentMs.store(ms, std::memory_order_relaxed);
    // DIAGNOSTIC (150 lines a session): the pull and what the game gets, when either trigger's value (before the pulse) moves by
    // 20 / 255 or reaches 0 / 255, at most every 150 ms.
    static int lastLogged[2] = {-1000, -1000};
    static unsigned long long lastAt = 0;
    static int logs = 0;
    if (logs >= 150 || ms - lastAt < 150)
        return;
    bool move = false;
    for (int i = 0; i < 2; ++i)
    {
        const int v = before[i], d = std::abs(v - lastLogged[i]);
        move = move || d >= 20 || (d > 0 && (v == 0 || v == 255));
    }
    if (!move)
        return;
    ++logs;
    lastAt = ms;
    lastLogged[0] = before[0];
    lastLogged[1] = before[1];
    char pulseNote[64] = "";
    if (pulse)
        snprintf(pulseNote, sizeof(pulseNote), " (pulse duty %.0f%% / %.0f%%)", before[0] / 2.55, before[1] / 2.55);
    BPVR_LOG("vehicle triggers: pull LT %.2f RT %.2f -> pad LT %d RT %d%s (%s%s)", t_pull[0], t_pull[1], static_cast<int>(before[0]),
             static_cast<int>(before[1]), pulseNote,
             TypeName(CurrentType()), shaped ? "" : "; analog triggers OFF: on / off");
}

bool SentTriggers(float* ltPull, float* rtPull, int* ltByte, int* rtByte, int* ltShaped, int* rtShaped, bool* pulsing)
{
    const unsigned long long t = g_sentMs.load(std::memory_order_relaxed);
    if (!t || GetTickCount64() - t > 500)
        return false;
    if (ltPull)
        *ltPull = g_sentPull[0].load(std::memory_order_relaxed);
    if (rtPull)
        *rtPull = g_sentPull[1].load(std::memory_order_relaxed);
    if (ltByte)
        *ltByte = g_sentByte[0].load(std::memory_order_relaxed);
    if (rtByte)
        *rtByte = g_sentByte[1].load(std::memory_order_relaxed);
    if (ltShaped)
        *ltShaped = g_shapedByte[0].load(std::memory_order_relaxed);
    if (rtShaped)
        *rtShaped = g_shapedByte[1].load(std::memory_order_relaxed);
    if (pulsing)
        *pulsing = g_sentPulse.load(std::memory_order_relaxed);
    return true;
}
} // namespace bpvr::vehicle
