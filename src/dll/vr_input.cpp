// Ported from the MOHW mod's openvr_direct/vr_input.cpp (manifest, per-controller default bindings, grip and thumbrest
// gestures), without its keyboard actions, magazine set, holsters and vehicles.

#include "vr_input.h"

#include "log.h"
#include "settings.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex> // (WEAPON FEEL: the vibration requests)
#include <string>
#include <vector>

namespace bpvr::vrinput {
namespace {

constexpr int kLeft = 0, kRight = 1;
constexpr const char* kManifestFile = "bpvr_actions.json";

enum class Layout
{
    Touch,        // A / B / X / Y and sticks
    MixedReality, // sticks, no face buttons: the trackpads' north / south
    ViveWand,     // no sticks: the trackpads move and turn, and carry the buttons
    SteamFrame,   // a whole gamepad
};
enum class GripInput
{
    Pull,   // analog, "trigger" mode "pull"
    Force,  // Index squeeze force
    Button, // a button grip
};
struct ControllerProfile
{
    const char* type;
    const char* fileName;
    const char* name;
    Layout layout;
    bool indexPaths; // thumbstick for joystick, the left hand's a / b for x / y
    GripInput grip;
    const char* palmPose;
    const char* restInput; // touch-only input for the double-tap bumpers
};
const ControllerProfile kProfiles[] = {
    {"oculus_touch", "bpvr_bindings_oculus_touch.json", "Touch", Layout::Touch, false, GripInput::Pull, "grip", "thumbrest"},
    {"knuckles", "bpvr_bindings_knuckles.json", "Index", Layout::Touch, true, GripInput::Force, "grip", "trackpad"},
    {"pico_controller", "bpvr_bindings_pico.json", "Pico", Layout::Touch, false, GripInput::Pull, "handgrip", nullptr},
    {"vive_focus3_controller", "bpvr_bindings_vive_focus3.json", "Vive Focus 3", Layout::Touch, false, GripInput::Pull,
     "handgrip", nullptr},
    {"hpmotioncontroller", "bpvr_bindings_hp_reverb.json", "HP Reverb G2", Layout::Touch, false, GripInput::Button, nullptr,
     nullptr},
    {"vive_cosmos_controller", "bpvr_bindings_vive_cosmos.json", "Vive Cosmos", Layout::Touch, false, GripInput::Button,
     nullptr, nullptr},
    {"holographic_controller", "bpvr_bindings_wmr.json", "Windows Mixed Reality", Layout::MixedReality, false,
     GripInput::Button, nullptr, nullptr},
    {"vive_controller", "bpvr_bindings_vive.json", "Vive wand", Layout::ViveWand, false, GripInput::Button, "grip", nullptr},
    {"frame_controller", "bpvr_bindings_steam_frame.json", "Steam Frame", Layout::SteamFrame, true, GripInput::Pull,
     "handgrip", nullptr},
};

struct LayoutBinding
{
    const char* pad;
    const char* path;
    const char* mode;
    const char* input;
};
const LayoutBinding kMixedRealityBindings[] = {
    {"A", "/user/hand/right/input/trackpad", "dpad", "south"},
    {"B", "/user/hand/right/input/trackpad", "dpad", "north"},
    {"X", "/user/hand/left/input/trackpad", "dpad", "south"},
    {"Y", "/user/hand/left/input/trackpad", "dpad", "north"},
    {"DpadLeft", "/user/hand/left/input/trackpad", "dpad", "west"},
    {"DpadRight", "/user/hand/left/input/trackpad", "dpad", "east"},
    {"DpadDown", "/user/hand/right/input/trackpad", "dpad", "west"},
    {"DpadUp", "/user/hand/right/input/trackpad", "dpad", "east"},
    {"LeftStick", "/user/hand/left/input/joystick", "joystick", "click"},
    {"RightStick", "/user/hand/right/input/joystick", "joystick", "click"},
    {"Start", "/user/hand/left/input/application_menu", "button", "click"},
    {"Back", "/user/hand/right/input/application_menu", "button", "click"},
};
const LayoutBinding kViveWandBindings[] = {
    {"A", "/user/hand/right/input/trackpad", "dpad", "south"},
    {"B", "/user/hand/right/input/trackpad", "dpad", "north"},
    {"RightStick", "/user/hand/right/input/trackpad", "dpad", "east"},
    {"DpadRight", "/user/hand/right/input/trackpad", "dpad", "west"},
    {"X", "/user/hand/left/input/trackpad", "dpad", "south"},
    {"Y", "/user/hand/left/input/trackpad", "dpad", "north"},
    {"LeftStick", "/user/hand/left/input/trackpad", "dpad", "west"},
    {"DpadLeft", "/user/hand/left/input/trackpad", "dpad", "east"},
    {"Start", "/user/hand/left/input/application_menu", "button", "click"},
    {"DpadUp", "/user/hand/left/input/application_menu", "button", "double"},
    {"Back", "/user/hand/right/input/application_menu", "button", "click"},
    {"DpadDown", "/user/hand/right/input/application_menu", "button", "double"},
};
const LayoutBinding kSteamFrameBindings[] = {
    {"A", "/user/hand/right/input/a", "button", "click"},
    {"B", "/user/hand/right/input/b", "button", "click"},
    {"X", "/user/hand/right/input/x", "button", "click"},
    {"Y", "/user/hand/right/input/y", "button", "click"},
    {"DpadUp", "/user/hand/left/input/dpad_up", "button", "click"},
    {"DpadDown", "/user/hand/left/input/dpad_down", "button", "click"},
    {"DpadLeft", "/user/hand/left/input/dpad_left", "button", "click"},
    {"DpadRight", "/user/hand/left/input/dpad_right", "button", "click"},
    {"LB", "/user/hand/left/input/bumper", "button", "click"},
    {"RB", "/user/hand/right/input/bumper", "button", "click"},
    {"LeftStick", "/user/hand/left/input/thumbstick", "joystick", "click"},
    {"RightStick", "/user/hand/right/input/thumbstick", "joystick", "click"},
    {"Start", "/user/hand/right/input/menu", "button", "click"},
    {"Back", "/user/hand/left/input/view", "button", "click"},
};

struct PadAction
{
    const char* name;
    const char* label;
    unsigned short mask;
    const char* defaultPath;
    const char* defaultMode;
    const char* defaultInput;
};
const PadAction kPadActions[] = {
    {"A", "A", 0x1000, "/user/hand/right/input/a", "button", "click"},
    {"B", "B", 0x2000, "/user/hand/right/input/b", "button", "click"},
    {"X", "X", 0x4000, "/user/hand/left/input/x", "button", "click"},
    {"Y", "Y", 0x8000, "/user/hand/left/input/y", "button", "click"},
    {"LeftStick", "Left stick click", 0x0040, "/user/hand/left/input/joystick", "joystick", "click"},
    {"RightStick", "Right stick click", 0x0080, "/user/hand/right/input/joystick", "joystick", "click"},
    {"DpadUp", "D-pad up", 0x0001, "/user/hand/left/input/y", "button", "double"},
    {"DpadDown", "D-pad down", 0x0002, "/user/hand/right/input/a", "button", "double"},
    {"DpadLeft", "D-pad left", 0x0004, "/user/hand/left/input/x", "button", "double"},
    {"DpadRight", "D-pad right", 0x0008, "/user/hand/right/input/b", "button", "double"},
    // Start: both thumbrests held together (Update), not a long Y: the game treats a held Start as text chat, and a
    // held Y is its own hold interaction. The action stays, unbound, for other controllers.
    {"Start", "Start / menu", 0x0010, nullptr, nullptr, nullptr},
    {"Back", "Back / view", 0x0020, nullptr, nullptr, nullptr},
    // The bumpers also come from the thumbrest (and grip) double taps; these actions let them be bound to a button.
    {"LB", "Left bumper", 0x0100, nullptr, nullptr, nullptr},
    {"RB", "Right bumper", 0x0200, nullptr, nullptr, nullptr},
};
constexpr int kPadActionCount = static_cast<int>(sizeof(kPadActions) / sizeof(kPadActions[0]));

std::string PadActionName(const PadAction& a) { return std::string("/actions/main/in/Pad") + a.name; }

std::string BuildManifest()
{
    std::string s = "{\n  \"default_bindings\": [\n";
    bool first = true;
    for (const ControllerProfile& c : kProfiles)
    {
        s += std::string(first ? "" : ",\n") + "    { \"controller_type\": \"" + c.type + "\", \"binding_url\": \"" + c.fileName + "\" }";
        first = false;
    }
    s += R"(
  ],
  "actions": [
    { "name": "/actions/main/in/RightHandAim", "type": "pose" },
    { "name": "/actions/main/in/LeftHandAim", "type": "pose" },
    { "name": "/actions/main/in/RightHandPalm", "type": "pose" },
    { "name": "/actions/main/in/LeftHandPalm", "type": "pose" },
    { "name": "/actions/main/in/TriggerPullRight", "type": "vector1" },
    { "name": "/actions/main/in/TriggerPullLeft", "type": "vector1" },
    { "name": "/actions/main/in/GripRight", "type": "vector1" },
    { "name": "/actions/main/in/GripLeft", "type": "vector1" },
    { "name": "/actions/main/in/GripButtonRight", "type": "boolean" },
    { "name": "/actions/main/in/GripButtonLeft", "type": "boolean" },
    { "name": "/actions/main/in/ThumbTapRight", "type": "boolean" },
    { "name": "/actions/main/in/ThumbTapLeft", "type": "boolean" },
    { "name": "/actions/main/in/Recenter", "type": "boolean" },
    { "name": "/actions/main/in/Move", "type": "vector2" },
    { "name": "/actions/main/in/Turn", "type": "vector2" },
    { "name": "/actions/main/out/HapticLeft", "type": "vibration" },
    { "name": "/actions/main/out/HapticRight", "type": "vibration" })"; // (WEAPON FEEL, 2026-12-24)
    for (const PadAction& a : kPadActions)
        s += ",\n    { \"name\": \"" + PadActionName(a) + "\", \"type\": \"boolean\" }";
    s += R"(
  ],
  "action_sets": [
    { "name": "/actions/main", "usage": "single" }
  ],
  "localization": [
    {
      "language_tag": "en_US",
      "/actions/main": "Gameplay",
      "/actions/main/in/RightHandAim": "Right hand aim",
      "/actions/main/in/LeftHandAim": "Left hand aim",
      "/actions/main/in/RightHandPalm": "Right hand palm - bind to Grip",
      "/actions/main/in/LeftHandPalm": "Left hand palm - bind to Grip",
      "/actions/main/in/TriggerPullRight": "Trigger - right hand (analog) - RT when it holds the weapon, else LT",
      "/actions/main/in/TriggerPullLeft": "Trigger - left hand (analog) - RT when it holds the weapon, else LT",
      "/actions/main/in/GripRight": "Grip - right hand, pull",
      "/actions/main/in/GripLeft": "Grip - left hand, pull",
      "/actions/main/in/GripButtonRight": "Grip button - right hand: for controllers without an analog grip",
      "/actions/main/in/GripButtonLeft": "Grip button - left hand: for controllers without an analog grip",
      "/actions/main/in/ThumbTapRight": "Thumb rest touch - right hand: double tap = RB",
      "/actions/main/in/ThumbTapLeft": "Thumb rest touch - left hand: double tap = LB",
      "/actions/main/in/Recenter": "Recenter view",
      "/actions/main/in/Move": "Move - left stick",
      "/actions/main/in/Turn": "Turn - right stick",
      "/actions/main/out/HapticLeft": "Vibration - left hand - weapon feel",
      "/actions/main/out/HapticRight": "Vibration - right hand - weapon feel")";
    for (const PadAction& a : kPadActions)
        s += ",\n      \"" + PadActionName(a) + "\": \"Gamepad: " + a.label + "\"";
    s += R"(
    }
  ]
}
)";
    return s;
}

struct DefaultBinding
{
    std::string path, mode, input, output;
};

// A button with a double press only reports its click after the double-press window, as a pulse; binding the click's
// action to "long" as well keeps a held press held (MOHW, live 2026-09-29).
constexpr const char* kHoldLongPressDelay = "0.3";

std::string IndexPath(std::string path)
{
    const auto swap = [&path](const char* from, const char* to) {
        const size_t at = path.rfind(from);
        if (at != std::string::npos && at + strlen(from) == path.size())
            path = path.substr(0, at) + to;
    };
    swap("/input/x", "/input/a");
    swap("/input/y", "/input/b");
    swap("/input/joystick", "/input/thumbstick");
    return path;
}

std::string BuildBindings(const ControllerProfile& c)
{
    const bool index = c.indexPaths;
    const auto path = [index](const char* touchPath) { return index ? IndexPath(touchPath) : std::string(touchPath); };
    const bool gripButton = c.grip == GripInput::Button;
    const std::string gripMode = c.grip == GripInput::Force ? "force_sensor" : gripButton ? "button" : "trigger";
    const std::string gripInput = c.grip == GripInput::Force ? "force" : gripButton ? "click" : "pull";
    const std::string gripAction = gripButton ? "/actions/main/in/GripButton" : "/actions/main/in/Grip";
    // ONE ANALOG TRIGGER (2026-12-24, user: "I still had two separate controls on the trigger, a click and an analog"): each trigger
    // is bound once, its pull -- the click actions (FireRight / FireLeft) are gone from the manifest and the defaults.
    std::vector<DefaultBinding> bindings = {
        {"/user/hand/right/input/trigger", "trigger", "pull", "/actions/main/in/TriggerPullRight"},
        {"/user/hand/left/input/trigger", "trigger", "pull", "/actions/main/in/TriggerPullLeft"},
        {"/user/hand/right/input/grip", gripMode, gripInput, gripAction + "Right"},
        {"/user/hand/left/input/grip", gripMode, gripInput, gripAction + "Left"},
    };
    if (c.layout == Layout::ViveWand)
    {
        bindings.push_back({"/user/hand/left/input/trackpad", "trackpad", "position", "/actions/main/in/Move"});
        bindings.push_back({"/user/hand/right/input/trackpad", "trackpad", "position", "/actions/main/in/Turn"});
    }
    else
    {
        bindings.push_back({path("/user/hand/left/input/joystick"), "joystick", "position", "/actions/main/in/Move"});
        bindings.push_back({path("/user/hand/right/input/joystick"), "joystick", "position", "/actions/main/in/Turn"});
    }
    if (c.restInput)
    {
        bindings.push_back({std::string("/user/hand/right/input/") + c.restInput, "button", "touch", "/actions/main/in/ThumbTapRight"});
        bindings.push_back({std::string("/user/hand/left/input/") + c.restInput, "button", "touch", "/actions/main/in/ThumbTapLeft"});
    }
    const auto addLayout = [&bindings](const LayoutBinding* table, size_t count) {
        for (size_t i = 0; i < count; ++i)
            bindings.push_back({table[i].path, table[i].mode, table[i].input, std::string("/actions/main/in/Pad") + table[i].pad});
    };
    if (c.layout == Layout::MixedReality)
        addLayout(kMixedRealityBindings, sizeof(kMixedRealityBindings) / sizeof(kMixedRealityBindings[0]));
    else if (c.layout == Layout::ViveWand)
        addLayout(kViveWandBindings, sizeof(kViveWandBindings) / sizeof(kViveWandBindings[0]));
    else if (c.layout == Layout::SteamFrame)
        addLayout(kSteamFrameBindings, sizeof(kSteamFrameBindings) / sizeof(kSteamFrameBindings[0]));
    else
        for (const PadAction& a : kPadActions)
            if (a.defaultPath)
                bindings.push_back({path(a.defaultPath), a.defaultMode, a.defaultInput, PadActionName(a)});

    std::string sources;
    std::vector<bool> done(bindings.size(), false);
    for (size_t i = 0; i < bindings.size(); ++i)
    {
        if (done[i])
            continue;
        std::string inputs, clickOutput;
        bool hasDouble = false, hasLong = false;
        for (size_t j = i; j < bindings.size(); ++j)
            if (!done[j] && bindings[j].path == bindings[i].path && bindings[j].mode == bindings[i].mode)
            {
                done[j] = true;
                if (!inputs.empty())
                    inputs += ", ";
                inputs += "\"" + bindings[j].input + "\": { \"output\": \"" + bindings[j].output + "\" }";
                if (bindings[j].input == "click")
                    clickOutput = bindings[j].output;
                hasDouble = hasDouble || bindings[j].input == "double";
                hasLong = hasLong || bindings[j].input == "long";
            }
        std::string parameters;
        if (bindings[i].mode == "button" && hasDouble && !hasLong && !clickOutput.empty())
        {
            inputs += ", \"long\": { \"output\": \"" + clickOutput + "\" }";
            parameters = std::string(",\n          \"parameters\": { \"long_press_delay\": \"") + kHoldLongPressDelay + "\" }";
        }
        if (bindings[i].mode == "dpad")
            parameters = ",\n          \"parameters\": { \"sub_mode\": \"click\" }";
        if (!sources.empty())
            sources += ",\n";
        sources += "        {\n          \"path\": \"" + bindings[i].path + "\",\n          \"mode\": \"" + bindings[i].mode +
                   "\",\n          \"inputs\": { " + inputs + " }" + parameters + "\n        }";
    }

    std::string s = std::string("{\n  \"controller_type\": \"") + c.type + R"(",
  "name": "Breakpoint VR defaults",
  "description": "Default Breakpoint VR bindings for )" + c.name + R"( controllers",
  "bindings": {
    "/actions/main": {
      "poses": [
        { "output": "/actions/main/in/RightHandAim", "path": "/user/hand/right/pose/tip" },
        { "output": "/actions/main/in/LeftHandAim", "path": "/user/hand/left/pose/tip" })";
    if (c.palmPose)
        s += std::string(",\n        { \"output\": \"/actions/main/in/RightHandPalm\", \"path\": \"/user/hand/right/pose/") + c.palmPose +
             "\" },\n        { \"output\": \"/actions/main/in/LeftHandPalm\", \"path\": \"/user/hand/left/pose/" + c.palmPose + "\" }";
    // WEAPON FEEL (2026-12-24): the vibration outputs on each hand's haptic component.
    s += R"(
      ],
      "haptics": [
        { "output": "/actions/main/out/HapticLeft", "path": "/user/hand/left/output/haptic" },
        { "output": "/actions/main/out/HapticRight", "path": "/user/hand/right/output/haptic" }
      ],
      "sources": [
)";
    s += sources;
    s += R"(
      ]
    }
  }
}
)";
    return s;
}

bool WriteTextFile(const std::string& path, const std::string& text)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0 || !f)
        return false;
    bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    return ok;
}

vr::IVRInput* g_input = nullptr;
vr::IVRSystem* g_system = nullptr;
vr::VRActionSetHandle_t g_mainSet = 0;
vr::VRActionHandle_t g_grip[2] = {}, g_gripButton[2] = {}, g_thumbTap[2] = {}; // (2026-12-24: the trigger's click action g_fire removed)
vr::VRActionHandle_t g_triggerPull[2] = {}; // (ANALOG VEHICLE THROTTLE, 2026-12-24)
vr::VRActionHandle_t g_recenter = 0, g_move = 0, g_turn = 0;
vr::VRActionHandle_t g_pad[kPadActionCount] = {};
// WEAPON FEEL (2026-12-24): the vibration outputs, and per hand the request not sent yet (any thread -> the worker's Update).
vr::VRActionHandle_t g_haptic[2] = {};
struct HapticRequest
{
    bool pending = false, legacy = false;
    float seconds = 0.0f, frequency = 0.0f, amplitude = 0.0f;
};
std::mutex g_hapticMutex;
HapticRequest g_hapticReq[2];
std::atomic<long long> g_hapticSent{0}, g_hapticFailed{0};
std::atomic<int> g_hapticLastError{0};

std::atomic<bool> g_havePad{false};
std::atomic<unsigned> g_buttons{0}, g_lt{0}, g_rt{0};
std::atomic<float> g_moveX{0}, g_moveY{0}, g_turnX{0}, g_turnY{0};
std::atomic<bool> g_recenterRequested{false};
// ANALOG VEHICLE THROTTLE (2026-12-24, vr_input.h PadState): the triggers' pull, LT / RT as g_lt / g_rt (the gun hand's = RT), and
// whether each came from the analog pull action (else the click as 0 / 1).
std::atomic<float> g_ltPull{0}, g_rtPull{0};
std::atomic<bool> g_ltAnalog{false}, g_rtAnalog{false};

// Grips: analog pull with hysteresis; a short press followed within 300 ms by another = that hand's bumper, only on
// controllers with neither a thumbrest bumper nor real bumpers.
constexpr float kGripOn = 0.30f, kGripOff = 0.10f, kGripOnForce = 0.50f, kGripOffForce = 0.30f;
constexpr unsigned long long kGripDoubleTapMs = 300, kGripTapMaxMs = 300;
struct GripGesture
{
    bool down = false, bumper = false;
    unsigned long long pressedAt = 0, lastTapRelease = 0;
};
GripGesture g_gripGesture[2];
std::atomic<bool> g_gripDownPub[2] = {}; // GripDown (two-handed grip, 2026-12-02)
bool g_isIndex[2] = {}, g_hasThumbrest[2] = {}, g_hasRealBumper[2] = {};
// VR HUD (PadButtonHand, any thread): each hand's controller profile (kProfiles index, -1 unknown), set by
// RefreshControllerTypes on the worker.
std::atomic<int> g_profilePub[2] = {-1, -1};
std::atomic<bool> g_originsReport{false}; // (RequestOriginsReport -> ServiceReport)
vr::IVRRenderModels* g_models = nullptr;   // (SetRenderModels: the report's component lists; worker thread)

bool UpdateGrip(int hand, float pull, bool* bumper)
{
    GripGesture& g = g_gripGesture[hand];
    unsigned long long now = GetTickCount64();
    float on = g_isIndex[hand] ? kGripOnForce : kGripOn, off = g_isIndex[hand] ? kGripOffForce : kGripOff;
    bool down = g.down ? pull > off : pull >= on;
    bool taps = settings::kGripDoubleTapBumpers && !g_hasRealBumper[hand] && !(g_hasThumbrest[hand] && settings::kThumbrestBumpers);
    if (down && !g.down)
    {
        g.pressedAt = now;
        g.bumper = taps && g.lastTapRelease != 0 && now - g.lastTapRelease <= kGripDoubleTapMs;
        g.lastTapRelease = 0;
        if (g.bumper)
            BPVR_DETAIL("grip double tap (%s) -> %s", hand == kLeft ? "left" : "right", hand == kLeft ? "LB" : "RB");
    }
    else if (!down && g.down)
    {
        g.lastTapRelease = (!g.bumper && now - g.pressedAt <= kGripTapMaxMs) ? now : 0;
        g.bumper = false;
    }
    g.down = down;
    *bumper = g.bumper;
    return down;
}

// Thumbrest double tap (MOHW / AvP timing): a tap = a touch under 300 ms after 40 ms off the rest; the second touch
// within 450 ms of the first holds the bumper while it lasts. LB also outlasts the touch while the left stick is in use
// (lean = LB + stick under the same thumb), for 600 ms and then while the stick is off centre.
constexpr unsigned long long kTapMaxMs = 300, kTapGapMs = 40, kDoubleTapMs = 450, kStickReachMs = 600;
constexpr float kStickInUse = 0.15f;
struct ThumbTap
{
    bool touched = false, bumper = false, heldByTouch = false;
    unsigned long long touchSince = 0, releasedAt = 0, tapAt = 0, reachUntil = 0;
};
ThumbTap g_thumb[2];

bool UpdateThumbTap(int hand, bool touched, float stick)
{
    ThumbTap& t = g_thumb[hand];
    unsigned long long now = GetTickCount64();
    if (touched && !t.touched)
    {
        bool afterGap = t.releasedAt == 0 || now - t.releasedAt >= kTapGapMs;
        if (t.tapAt != 0 && afterGap && now - t.tapAt <= kDoubleTapMs)
        {
            t.bumper = t.heldByTouch = true;
            t.tapAt = 0;
            t.touchSince = 0;
            BPVR_DETAIL("thumbrest double tap (%s) -> %s", hand == kLeft ? "left" : "right", hand == kLeft ? "LB" : "RB");
        }
        else
            t.touchSince = afterGap ? now : 0;
    }
    else if (!touched && t.touched)
    {
        t.releasedAt = now;
        if (t.touchSince != 0 && now - t.touchSince <= kTapMaxMs && !t.bumper)
            t.tapAt = t.touchSince;
        t.touchSince = 0;
        if (t.heldByTouch)
        {
            t.heldByTouch = false;
            t.reachUntil = hand == kLeft ? now + kStickReachMs : now;
        }
    }
    if (t.tapAt != 0 && now - t.tapAt > kDoubleTapMs)
        t.tapAt = 0;
    t.touched = touched;
    if (t.bumper && !t.heldByTouch && now >= t.reachUntil && !(hand == kLeft && stick > kStickInUse))
        t.bumper = false;
    return t.bumper;
}

void RefreshControllerTypes()
{
    static unsigned long long next = 0;
    static std::string known[2];
    unsigned long long now = GetTickCount64();
    if (now < next || !g_system)
        return;
    next = now + 2000;
    for (int h = 0; h < 2; ++h)
    {
        vr::TrackedDeviceIndex_t index = g_system->GetTrackedDeviceIndexForControllerRole(
            h == kLeft ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
        if (index == vr::k_unTrackedDeviceIndexInvalid)
            continue;
        char type[64] = "";
        g_system->GetStringTrackedDeviceProperty(index, vr::Prop_ControllerType_String, type, sizeof(type));
        if (known[h] == type)
            continue;
        known[h] = type;
        g_isIndex[h] = known[h] == "knuckles";
        g_hasThumbrest[h] = known[h] == "oculus_touch";
        g_hasRealBumper[h] = known[h] == "frame_controller";
        bool haveBinding = false;
        int profile = -1;
        for (int p = 0; p < static_cast<int>(sizeof(kProfiles) / sizeof(kProfiles[0])); ++p)
            if (known[h] == kProfiles[p].type)
            {
                haveBinding = true;
                profile = p;
            }
        g_profilePub[h].store(profile, std::memory_order_relaxed); // (VR HUD: PadButtonHand's labels and layout)
        BPVR_LOG("%s controller: %s%s", h == kLeft ? "left" : "right", type, haveBinding ? "" : " (no default binding: bind it in SteamVR)");
    }
}

bool Digital(vr::VRActionHandle_t action)
{
    if (!action)
        return false;
    vr::InputDigitalActionData_t d{};
    return g_input->GetDigitalActionData(action, &d, sizeof(d), vr::k_ulInvalidInputValueHandle) == vr::VRInputError_None &&
           d.bActive && d.bState;
}

bool Analog(vr::VRActionHandle_t action, vr::InputAnalogActionData_t* d)
{
    *d = vr::InputAnalogActionData_t{};
    return action && g_input->GetAnalogActionData(action, d, sizeof(*d), vr::k_ulInvalidInputValueHandle) == vr::VRInputError_None &&
           d->bActive;
}

// VR HUD (PadButtonHand): a pad action's physical button name on a Touch-style layout (Index: the left hand's x / y are its
// a / b); other layouts get the pad's short name.
const char* PadLabel(const PadAction& a, bool touch, bool indexLeft)
{
    struct Name
    {
        const char* pad;
        const char* touch;
        const char* indexLeft;
        const char* other;
    };
    static const Name kNames[] = {
        {"A", "A", "A", "A"},          {"B", "B", "B", "B"},          {"X", "X", "A", "X"},          {"Y", "Y", "B", "Y"},
        {"LeftStick", "LS", "LS", "LS"}, {"RightStick", "RS", "RS", "RS"}, {"DpadUp", "2xY", "2xB", "DU"}, {"DpadDown", "2xA", "2xA", "DD"},
        {"DpadLeft", "2xX", "2xA", "DL"}, {"DpadRight", "2xB", "2xB", "DR"}, {"LB", "LB", "LB", "LB"},   {"RB", "RB", "RB", "RB"},
    };
    for (const Name& n : kNames)
        if (strcmp(n.pad, a.name) == 0)
            return !touch ? n.other : indexLeft ? n.indexLeft : n.touch;
    return "?";
}

// VR HUD REPORT (RequestOriginsReport, serviced in ServiceReport on the worker, after the frame's Submit): every pad action's
// origins -- the device and the render model component SteamVR says the binding is on -- and each controller model's
// component names.
void OriginsReport()
{
    for (int i = 0; i < kPadActionCount; ++i)
    {
        if (!g_pad[i])
        {
            BPVR_LOG("vrhud report: Pad%s: no action handle", kPadActions[i].name);
            continue;
        }
        vr::VRInputValueHandle_t origins[8] = {};
        const vr::EVRInputError e = g_input->GetActionOrigins(g_mainSet, g_pad[i], origins, 8);
        if (e != vr::VRInputError_None)
        {
            BPVR_LOG("vrhud report: Pad%s origins: error %d", kPadActions[i].name, e);
            continue;
        }
        int found = 0;
        for (vr::VRInputValueHandle_t o : origins)
        {
            if (o == vr::k_ulInvalidInputValueHandle)
                continue;
            ++found;
            vr::InputOriginInfo_t info{};
            const vr::EVRInputError ie = g_input->GetOriginTrackedDeviceInfo(o, &info, sizeof(info));
            char name[128] = "";
            g_input->GetOriginLocalizedName(o, name, sizeof(name), vr::VRInputString_All);
            if (ie == vr::VRInputError_None)
                BPVR_LOG("vrhud report: Pad%s origin: device %u, component '%s' (%s)", kPadActions[i].name, info.trackedDeviceIndex,
                         info.rchRenderModelComponentName, name);
            else
                BPVR_LOG("vrhud report: Pad%s origin: device info error %d (%s)", kPadActions[i].name, ie, name);
        }
        if (!found)
            BPVR_LOG("vrhud report: Pad%s: not bound", kPadActions[i].name);
    }
    if (!g_system)
        return;
    for (int h = 0; h < 2; ++h)
    {
        const vr::TrackedDeviceIndex_t d =
            g_system->GetTrackedDeviceIndexForControllerRole(h == kLeft ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
        if (d >= vr::k_unMaxTrackedDeviceCount)
        {
            BPVR_LOG("vrhud report: %s hand: no controller", h == kLeft ? "left" : "right");
            continue;
        }
        char model[256] = "";
        g_system->GetStringTrackedDeviceProperty(d, vr::Prop_RenderModelName_String, model, sizeof(model));
        if (!g_models || !model[0])
        {
            BPVR_LOG("vrhud report: model '%s' (%s hand, device %u): no render models interface", model, h == kLeft ? "left" : "right", d);
            continue;
        }
        const uint32_t n = g_models->GetComponentCount(model);
        std::string list;
        for (uint32_t c = 0; c < n && list.size() < 1500; ++c)
        {
            char comp[128] = "";
            g_models->GetComponentName(model, c, comp, sizeof(comp));
            if (!list.empty())
                list += ", ";
            list += comp;
        }
        BPVR_LOG("vrhud report: model '%s' (%s hand, device %u) components (%u): %s", model, h == kLeft ? "left" : "right", d, n, list.c_str());
    }
}

} // namespace

bool Init(vr::IVRInput* input, vr::IVRSystem* system)
{
    g_input = input;
    g_system = system;
    if (!input)
        return false;
    std::string manifest = ModuleFolder() + kManifestFile;
    bool wrote = WriteTextFile(manifest, BuildManifest());
    for (const ControllerProfile& c : kProfiles)
        wrote = WriteTextFile(ModuleFolder() + c.fileName, BuildBindings(c)) && wrote;
    if (!wrote)
    {
        BPVR_ERROR("could not write the action manifest / bindings to %s", ModuleFolder().c_str());
        return false;
    }
    // IPCError: vrserver was busy but usually took the manifest (MOHW, live): retry, then carry on.
    vr::EVRInputError err = vr::VRInputError_None;
    for (int attempt = 1; attempt <= 5; ++attempt)
    {
        err = input->SetActionManifestPath(manifest.c_str());
        BPVR_LOG("SetActionManifestPath(%s) = %d (attempt %d)", manifest.c_str(), err, attempt);
        if (err != vr::VRInputError_IPCError)
            break;
        Sleep(750);
    }
    if (err != vr::VRInputError_None && err != vr::VRInputError_IPCError)
        return false;

    auto handle = [input](const char* name, vr::VRActionHandle_t* out) {
        vr::EVRInputError e = input->GetActionHandle(name, out);
        if (e != vr::VRInputError_None)
        {
            BPVR_LOG("action %s: error %d", name, e);
            *out = 0;
        }
    };
    input->GetActionSetHandle("/actions/main", &g_mainSet);
    handle("/actions/main/in/TriggerPullLeft", &g_triggerPull[kLeft]);
    handle("/actions/main/in/TriggerPullRight", &g_triggerPull[kRight]);
    handle("/actions/main/in/GripLeft", &g_grip[kLeft]);
    handle("/actions/main/in/GripRight", &g_grip[kRight]);
    handle("/actions/main/in/GripButtonLeft", &g_gripButton[kLeft]);
    handle("/actions/main/in/GripButtonRight", &g_gripButton[kRight]);
    handle("/actions/main/in/ThumbTapLeft", &g_thumbTap[kLeft]);
    handle("/actions/main/in/ThumbTapRight", &g_thumbTap[kRight]);
    handle("/actions/main/in/Recenter", &g_recenter);
    handle("/actions/main/in/Move", &g_move);
    handle("/actions/main/in/Turn", &g_turn);
    for (int i = 0; i < kPadActionCount; ++i)
        handle(PadActionName(kPadActions[i]).c_str(), &g_pad[i]);
    handle("/actions/main/out/HapticLeft", &g_haptic[kLeft]); // (WEAPON FEEL, 2026-12-24)
    handle("/actions/main/out/HapticRight", &g_haptic[kRight]);
    BPVR_LOG("SteamVR Input ready (action set %llu; vibration outputs %s / %s)", static_cast<unsigned long long>(g_mainSet),
             g_haptic[kLeft] ? "left" : "-", g_haptic[kRight] ? "right" : "-");
    return g_mainSet != 0;
}

void Update()
{
    if (!g_input || !g_mainSet)
        return;
    vr::VRActiveActionSet_t set{};
    set.ulActionSet = g_mainSet;
    vr::EVRInputError err = g_input->UpdateActionState(&set, sizeof(set), 1);
    static int lastErr = 0;
    if (err != lastErr)
    {
        BPVR_LOG("UpdateActionState = %d", err);
        lastErr = err;
    }
    if (err != vr::VRInputError_None)
        return;
    RefreshControllerTypes();
    // (VR HUD report: serviced in ServiceReport, after the frame's Submit -- review L6)

    vr::InputAnalogActionData_t move{}, turn{};
    float mx = 0, my = 0, tx = 0, ty = 0;
    if (Analog(g_move, &move))
    {
        mx = move.x;
        my = move.y;
    }
    if (Analog(g_turn, &turn))
    {
        tx = turn.x;
        ty = turn.y;
    }

    const unsigned long long now = GetTickCount64();
    // Every press is held at least 100 ms: the game samples the pad slower than SteamVR's shortest pulses.
    constexpr unsigned long long kMinHoldMs = 100;
    static unsigned long long heldUntil[kPadActionCount] = {};
    unsigned buttons = 0;
    for (int i = 0; i < kPadActionCount; ++i)
    {
        bool down = Digital(g_pad[i]);
        if (down && now >= heldUntil[i])
            heldUntil[i] = now + kMinHoldMs;
        if (down || now < heldUntil[i])
            buttons |= kPadActions[i].mask;
    }
    const float stick[2] = {std::sqrt(mx * mx + my * my), std::sqrt(tx * tx + ty * ty)};
    constexpr unsigned short kBumper[2] = {0x0100, 0x0200};
    static unsigned long long bumperUntil[2] = {};
    bool trigger[2] = {};
    float triggerPull[2] = {};   // (ANALOG VEHICLE THROTTLE: each trigger's pull, 0..1)
    bool pullAnalog[2] = {};     // (from the pull action; else the click as 0 / 1)
    bool clickLive[2] = {};      // (the click action active: the hand's input is live)
    bool restTouched[2] = {};
    for (int h = 0; h < 2; ++h)
    {
        vr::InputAnalogActionData_t pull{};
        float p = Digital(g_gripButton[h]) ? 1.0f : Analog(g_grip[h], &pull) ? pull.x : 0.0f;
        bool gripBumper = false;
        g_gripDownPub[h].store(UpdateGrip(h, p, &gripBumper), std::memory_order_relaxed);
        bool touched = settings::kThumbrestBumpers && Digital(g_thumbTap[h]);
        restTouched[h] = Digital(g_thumbTap[h]);
        bool bumper = UpdateThumbTap(h, touched, stick[h]) || gripBumper;
        if (bumper && now >= bumperUntil[h])
            bumperUntil[h] = now + kMinHoldMs;
        if (bumper || now < bumperUntil[h])
            buttons |= kBumper[h];
        // ONE ANALOG TRIGGER (2026-12-24): the trigger's only action is its pull (vector1). Inactive = not bound (a custom SteamVR
        // binding saved before it existed): that trigger does nothing until the binding is reset (the note / log say so).
        vr::InputAnalogActionData_t tp{};
        pullAnalog[h] = Analog(g_triggerPull[h], &tp);
        triggerPull[h] = pullAnalog[h] ? std::fmin(1.0f, std::fmax(0.0f, tp.x)) : 0.0f;
        trigger[h] = triggerPull[h] * 255.0f > static_cast<float>(vrinput::kTriggerOn);
        // (whether the hand's input is live at all -- its grip action active: with it inactive too -- the controller off, SteamVR's
        // dashboard up -- the pull's absence says nothing about its binding, and the note / log below leave that hand alone)
        vr::InputAnalogActionData_t gd{};
        clickLive[h] = Analog(g_grip[h], &gd) || Digital(g_gripButton[h]);
    }
    // (the pull's source per hand: logged when it changes, 20 a session; the dashboard row's note)
    {
        static int lastSource[2] = {-1, -1};
        static int sourceLogs = 0;
        bool changed = false;
        for (int h = 0; h < 2; ++h)
            if ((pullAnalog[h] || clickLive[h]) && lastSource[h] != (pullAnalog[h] ? 1 : 0))
            {
                lastSource[h] = pullAnalog[h] ? 1 : 0;
                changed = true;
                if (sourceLogs++ < 20)
                    BPVR_LOG("trigger pull (%s hand): %s", h == kLeft ? "left" : "right",
                             pullAnalog[h] ? "analog (the TriggerPull action is bound)"
                                           : "NOT bound -- this trigger does nothing; reset this controller's SteamVR binding to the "
                                             "Breakpoint VR defaults, or bind \"Trigger\" (analog) to the trigger's pull");
            }
        if (changed)
        {
            // (lastSource: 1 analog, 0 not bound, -1 that hand not seen live yet)
            const int l = lastSource[kLeft], r = lastSource[kRight];
            if (l != 0 && r != 0)
                snprintf(settings::gVehicleTriggerNote, sizeof(settings::gVehicleTriggerNote), "trigger pull: analog%s",
                         l == 1 && r == 1 ? ", both hands" : "");
            else if (l == 0 && r == 0)
                snprintf(settings::gVehicleTriggerNote, sizeof(settings::gVehicleTriggerNote), "triggers NOT bound: reset SteamVR bindings");
            else
                snprintf(settings::gVehicleTriggerNote, sizeof(settings::gVehicleTriggerNote), "%s trigger NOT bound: reset SteamVR bindings",
                         l == 0 ? "left" : "right");
        }
    }
    // START = both thumbrests held together for kBothRestsMs: one short tap (a held Start opens the game's text chat).
    {
        constexpr unsigned long long kStartTapMs = 150;
        const unsigned long long kBothRestsMs = static_cast<unsigned long long>(settings::kBothRestsSeconds * 1000.0f);
        static unsigned long long bothSince = 0, startUntil = 0;
        static bool fired = false;
        if (settings::kBothRestsStart && restTouched[kLeft] && restTouched[kRight])
        {
            if (bothSince == 0)
                bothSince = now;
            if (!fired && now - bothSince >= kBothRestsMs)
            {
                fired = true;
                startUntil = now + kStartTapMs;
                BPVR_DETAIL("both thumbrests held -> Start");
            }
        }
        else
        {
            bothSince = 0;
            fired = false;
        }
        if (now < startUntil)
            buttons |= 0x0010;
    }
    // LEFT-HAND SWITCHING (settings.h gWeaponHand): RT on the gun hand's trigger, LT on the other; with the gun in the
    // left hand and kMirrorControls, the rest of the layout mirrors too -- the sticks (move on the right, turn on the left),
    // A <-> X, B <-> Y, the stick clicks and the bumpers.
    const int weapon = settings::gWeaponHand == 0 ? kLeft : kRight;
    if (weapon == kLeft && settings::kMirrorControls)
    {
        std::swap(mx, tx);
        std::swap(my, ty);
        auto swapBits = [&](unsigned a, unsigned b) {
            const bool ha = (buttons & a) != 0, hb = (buttons & b) != 0;
            buttons &= ~(a | b);
            if (ha)
                buttons |= b;
            if (hb)
                buttons |= a;
        };
        swapBits(0x1000, 0x4000); // A <-> X
        swapBits(0x2000, 0x8000); // B <-> Y
        swapBits(0x0040, 0x0080); // left <-> right stick click
        swapBits(0x0100, 0x0200); // LB <-> RB
    }
    // ONE ANALOG TRIGGER (2026-12-24, user: "do we really need to have 2 separate trigger controls? The game should just be expecting a
    // regular analog trigger so shooting and driving should be accounted for it, the only thing we need to do is swap which does what
    // on primary grip"): RT / LT are each trigger's real pull everywhere, as a real pad's (the gun hand's = RT, above) -- the game
    // thresholds its own fire / aim; the mod's on / off readers test past vrinput::kTriggerOn (XInput's threshold) like the game. With
    // the pull action not bound (an old custom SteamVR binding) the click stands in as 0 / 255.
    auto byteOf = [](float pull) { return static_cast<unsigned>(std::lround(std::fmin(1.0f, std::fmax(0.0f, pull)) * 255.0f)); };
    g_rt.store(byteOf(triggerPull[weapon]), std::memory_order_relaxed);
    g_lt.store(byteOf(triggerPull[1 - weapon]), std::memory_order_relaxed);
    (void)trigger;
    // ANALOG VEHICLE THROTTLE (2026-12-24): the pulls on the same hands, for the vehicle profile's shaping (hooks.cpp AddVrPad).
    g_rtPull.store(triggerPull[weapon], std::memory_order_relaxed);
    g_ltPull.store(triggerPull[1 - weapon], std::memory_order_relaxed);
    g_rtAnalog.store(pullAnalog[weapon], std::memory_order_relaxed);
    g_ltAnalog.store(pullAnalog[1 - weapon], std::memory_order_relaxed);
    g_buttons.store(buttons, std::memory_order_relaxed);
    g_moveX.store(mx, std::memory_order_relaxed);
    g_moveY.store(my, std::memory_order_relaxed);
    g_turnX.store(tx, std::memory_order_relaxed);
    g_turnY.store(ty, std::memory_order_relaxed);
    g_havePad.store(true, std::memory_order_release);

    static unsigned lastButtons = 0;
    if (buttons != lastButtons)
    {
        BPVR_DETAIL("pad buttons 0x%04X", buttons);
        lastButtons = buttons;
    }
    vr::InputDigitalActionData_t rc{};
    if (g_recenter && g_input->GetDigitalActionData(g_recenter, &rc, sizeof(rc), vr::k_ulInvalidInputValueHandle) == vr::VRInputError_None &&
        rc.bActive && rc.bChanged && rc.bState)
        g_recenterRequested.store(true);
    // WEAPON FEEL (2026-12-24): the vibration requests since the last Update. The action's own path first (unless the legacy pulse is
    // asked for); an action that is missing or answers with an error falls back to the legacy pulse on that hand's controller.
    HapticRequest req[2];
    {
        std::lock_guard<std::mutex> lock(g_hapticMutex);
        for (int h = 0; h < 2; ++h)
        {
            req[h] = g_hapticReq[h];
            g_hapticReq[h].pending = false;
        }
    }
    for (int h = 0; h < 2; ++h)
    {
        if (!req[h].pending)
            continue;
        const HapticRequest& q = req[h];
        static int logs = 0;
        bool ok = false;
        int err = 0;
        const char* via = "action";
        if (!q.legacy && g_haptic[h])
        {
            const vr::EVRInputError e =
                g_input->TriggerHapticVibrationAction(g_haptic[h], 0.0f, q.seconds, q.frequency, q.amplitude, vr::k_ulInvalidInputValueHandle);
            ok = e == vr::VRInputError_None;
            err = static_cast<int>(e);
        }
        if (!ok && g_system)
        {
            via = q.legacy ? "legacy pulse" : "legacy pulse (the action failed)";
            const vr::TrackedDeviceIndex_t d =
                g_system->GetTrackedDeviceIndexForControllerRole(h == kLeft ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
            if (d < vr::k_unMaxTrackedDeviceCount)
            {
                // (one pulse of at most 3999 us -- its length is the strength the old API gives)
                const float us = std::fmin(3999.0f, 400.0f + 3600.0f * std::fmin(1.0f, std::fmax(0.0f, q.amplitude)));
                g_system->TriggerHapticPulse(d, 0, static_cast<unsigned short>(us));
                ok = true;
            }
        }
        if (ok)
            g_hapticSent.fetch_add(1, std::memory_order_relaxed);
        else
        {
            g_hapticFailed.fetch_add(1, std::memory_order_relaxed);
            g_hapticLastError.store(err, std::memory_order_relaxed);
        }
        if (logs < 12)
        {
            ++logs;
            BPVR_LOG("weapon feel: vibration %s hand %.0f ms %.0f Hz amplitude %.2f via %s: %s (input error %d)", h == kLeft ? "left" : "right",
                     q.seconds * 1000.0f, q.frequency, q.amplitude, via, ok ? "sent" : "NOT sent", err);
        }
    }
}

void Haptic(int hand, float seconds, float frequency, float amplitude, bool legacy)
{
    if (hand < 0 || hand > 1 || !(amplitude > 0.0f) || !(seconds > 0.0f))
        return;
    std::lock_guard<std::mutex> lock(g_hapticMutex);
    HapticRequest& r = g_hapticReq[hand];
    if (r.pending && r.amplitude >= amplitude)
        return; // (a stronger one is waiting)
    r.pending = true;
    r.legacy = legacy;
    r.seconds = std::fmin(seconds, 0.5f);
    r.frequency = frequency;
    r.amplitude = std::fmin(amplitude, 1.0f);
}

void HapticStats(long long* sent, long long* failed, int* lastError)
{
    if (sent)
        *sent = g_hapticSent.load(std::memory_order_relaxed);
    if (failed)
        *failed = g_hapticFailed.load(std::memory_order_relaxed);
    if (lastError)
        *lastError = g_hapticLastError.load(std::memory_order_relaxed);
}

void Shutdown()
{
    g_havePad.store(false);
    g_buttons.store(0);
    g_lt.store(0);
    g_rt.store(0);
    g_haptic[kLeft] = g_haptic[kRight] = 0; // (WEAPON FEEL)
    g_ltPull.store(0.0f);
    g_rtPull.store(0.0f);
    g_input = nullptr;
    g_system = nullptr;
    g_mainSet = 0;
}

bool GetPad(PadState* out)
{
    if (!g_havePad.load(std::memory_order_acquire))
        return false;
    out->buttons = static_cast<unsigned short>(g_buttons.load(std::memory_order_relaxed));
    out->leftTrigger = static_cast<unsigned char>(g_lt.load(std::memory_order_relaxed));
    out->rightTrigger = static_cast<unsigned char>(g_rt.load(std::memory_order_relaxed));
    out->moveX = g_moveX.load(std::memory_order_relaxed);
    out->moveY = g_moveY.load(std::memory_order_relaxed);
    out->turnX = g_turnX.load(std::memory_order_relaxed);
    out->turnY = g_turnY.load(std::memory_order_relaxed);
    out->leftTriggerPull = g_ltPull.load(std::memory_order_relaxed); // (ANALOG VEHICLE THROTTLE)
    out->rightTriggerPull = g_rtPull.load(std::memory_order_relaxed);
    out->leftTriggerAnalog = g_ltAnalog.load(std::memory_order_relaxed);
    out->rightTriggerAnalog = g_rtAnalog.load(std::memory_order_relaxed);
    return true;
}

bool ConsumeRecenter()
{
    return g_recenterRequested.exchange(false);
}

bool GripDown(int hand)
{
    return hand >= 0 && hand < 2 && g_gripDownPub[hand].load(std::memory_order_relaxed);
}

void SetRenderModels(vr::IVRRenderModels* models)
{
    g_models = models;
}

void RequestOriginsReport()
{
    g_originsReport.store(true);
}

void ServiceReport()
{
    // (worker thread, after the frame's Submit; IVRInput only on this thread. Without SteamVR Input the request waits.)
    if (!g_input || !g_mainSet)
        return;
    if (g_originsReport.exchange(false))
        OriginsReport();
}

// VR HUD (vr_input.h). The physical button: Update's mirror swaps (their own inverse) undone; then its hand from the layout's
// binding -- kPadActions' default path on Touch-style controllers, the layout's own table on the others; the bumpers come
// from their own hand's thumbrest / grip double tap. (A binding changed in SteamVR's binding UI is not followed: the report's
// origins show where SteamVR has it.)
bool PadButtonHand(unsigned short gameBit, int* hand, const char** label)
{
    // (2026-12-16) the triggers' pseudo bits (vr_input.h): Update sends the gun hand's trigger as RT and the other's as LT,
    // whatever the mirror -- so the hand follows the gun hand, nothing to undo.
    if (gameBit == kPadBitLT || gameBit == kPadBitRT)
    {
        const int gun = settings::gWeaponHand == 0 ? kLeft : kRight;
        if (hand)
            *hand = gameBit == kPadBitRT ? gun : 1 - gun;
        if (label)
            *label = gameBit == kPadBitRT ? "RT" : "LT";
        return true;
    }
    unsigned short bit = gameBit;
    if (settings::gWeaponHand == 0 && settings::kMirrorControls)
    {
        static const unsigned short kPairs[4][2] = {{0x1000, 0x4000}, {0x2000, 0x8000}, {0x0040, 0x0080}, {0x0100, 0x0200}};
        for (const auto& p : kPairs)
            if (bit == p[0] || bit == p[1])
            {
                bit = bit == p[0] ? p[1] : p[0];
                break;
            }
    }
    const PadAction* a = nullptr;
    for (const PadAction& pa : kPadActions)
        if (pa.mask == bit)
        {
            a = &pa;
            break;
        }
    if (!a)
        return false;
    int profile = g_profilePub[kRight].load(std::memory_order_relaxed);
    if (profile < 0)
        profile = g_profilePub[kLeft].load(std::memory_order_relaxed);
    const Layout layout = profile >= 0 ? kProfiles[profile].layout : Layout::Touch;
    int h = -1;
    if (bit == 0x0100)
        h = kLeft;
    else if (bit == 0x0200)
        h = kRight;
    else
    {
        const LayoutBinding* table = nullptr;
        size_t count = 0;
        if (layout == Layout::MixedReality)
            table = kMixedRealityBindings, count = sizeof(kMixedRealityBindings) / sizeof(kMixedRealityBindings[0]);
        else if (layout == Layout::ViveWand)
            table = kViveWandBindings, count = sizeof(kViveWandBindings) / sizeof(kViveWandBindings[0]);
        else if (layout == Layout::SteamFrame)
            table = kSteamFrameBindings, count = sizeof(kSteamFrameBindings) / sizeof(kSteamFrameBindings[0]);
        const char* path = table ? nullptr : a->defaultPath;
        for (size_t i = 0; i < count && !path; ++i)
            if (strcmp(table[i].pad, a->name) == 0)
                path = table[i].path;
        if (path && strncmp(path, "/user/hand/left/", 16) == 0)
            h = kLeft;
        else if (path && strncmp(path, "/user/hand/right/", 17) == 0)
            h = kRight;
    }
    if (h < 0)
        return false;
    const int handProfile = g_profilePub[h].load(std::memory_order_relaxed);
    const bool indexLeft = h == kLeft && handProfile >= 0 && kProfiles[handProfile].indexPaths && layout == Layout::Touch;
    if (hand)
        *hand = h;
    if (label)
        *label = PadLabel(*a, layout == Layout::Touch, indexLeft);
    return true;
}

} // namespace bpvr::vrinput
