#include "settings.h"

#include "log.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include <windows.h>

namespace bpvr::settings {
namespace {

std::atomic<bool> g_recenterButton{false};
std::mutex g_saveMutex;

// Order = order within each column. Every note says briefly why the setting is there.
const Entry kEntries[] = {
    // LEFT: technical
    {"Stereo", "Rendering", "Engine stereo", Column::Technical, Kind::Toggle, &kStereo, 0, 1, 1, 0, "", "off: the flat game"},
    {"RenderScale", "Rendering", "Render scale (windowed)", Column::Technical, Kind::Float, &kRenderScale, 1.0f, 2.0f, 0.05f, 2, "x",
     "sharper; restart"},
    {"ProjectionMode", "Rendering", "Off-centre projection", Column::Technical, Kind::Int, &kProjectionMode, 0, 2, 1, 0, "",
     "2 exact, 0 / 1 centred"},
    {"SubmitWithPose", "Rendering", "Submit with render pose", Column::Technical, Kind::Toggle, &kSubmitWithPose, 0, 1, 1, 0, "",
     "steadier image"},
    {"RenderPoseLagFrames", "Rendering", "Render pose lag", Column::Technical, Kind::Int, &kRenderPoseLagFrames, 0, 3, 1, 0, "frames",
     "pose to frame"},
    // Alternating-eye rendering and only what it depends on.
    {"AlternatingEye", "Alternating eye (AER)", "Alternating-eye rendering", Column::Technical, Kind::Toggle, &kAlternatingEye, 0, 1, 1,
     0, "", "one eye a frame"},
    {"WaitForGpuReadbacks", "Alternating eye (AER)", "Wait for GPU readbacks", Column::Technical, Kind::Toggle, &kWaitForGpuReadbacks,
     0, 1, 1, 0, "", "fixes mesh pop-in"},
    {"TaaPerEyeHistory", "Alternating eye (AER)", "TAA history per eye", Column::Technical, Kind::Toggle, &kTaaPerEyeHistory, 0, 1, 1,
     0, "", "no eye ghosting"},
    {"AntiAliasing", "Game effects", "Anti-aliasing", Column::Technical, Kind::Toggle, &kAntiAliasing, 0, 1, 1, 0, "", "off: + jitter"},
    {"Reflections", "Game effects", "Screen-space reflections", Column::Technical, Kind::Toggle, &kReflections, 0, 1, 1, 0, "",
     "menu can't"},
    {"LensFlare", "Game effects", "Lens flare", Column::Technical, Kind::Toggle, &kLensFlare, 0, 1, 1, 0, "", "not in the menu"},
    {"GlobalIllumination", "Game effects", "Global illumination", Column::Technical, Kind::Toggle, &kGlobalIllumination, 0, 1, 1, 0, "",
     "not in the menu"},
    {"VolumetricFog", "Game effects", "Volumetric fog", Column::Technical, Kind::Toggle, &kVolumetricFog, 0, 1, 1, 0, "", "menu can't"},
    {"ScreenSpaceShadows", "Game effects", "Screen-space shadows", Column::Technical, Kind::Toggle, &kScreenSpaceShadows, 0, 1, 1, 0, "",
     "dark patches"},
    {"GateOnSeconds", "Gates", "Stereo starts after", Column::Technical, Kind::Float, &kGateOnSeconds, 0.2f, 5.0f, 0.1f, 1, "s",
     "skip camera cuts"},
    {"GateOffSeconds", "Gates", "Stereo stops after", Column::Technical, Kind::Float, &kGateOffSeconds, 0.2f, 5.0f, 0.1f, 1, "s",
     "ride out cuts"},
    {"LoadingAfterMs", "Gates", "Loading screen after", Column::Technical, Kind::Int, &kLoadingAfterMs, 100, 2000, 50, 0, "ms",
     "loading goes flat"},
    {"MenuStereoDelay", "Gates", "Stereo after a menu closes", Column::Technical, Kind::Float, &kMenuStereoDelay, 0.0f, 5.0f, 0.1f, 1, "s",
     "avoids a crash"},
    {"FlatOnMenuPage", "Gates", "Flat while a menu page is up", Column::Technical, Kind::Toggle, &kFlatOnMenuPage, 0, 1, 1, 0, "",
     "shop, bivouac"},
    {"LogLevel", "Log", "Log level", Column::Technical, Kind::Int, &kLogLevel, 0, 2, 1, 0, "", "0 errors 1 events 2 all"},
    // CENTRE: body
    {"FirstPerson", "First person", "Eyes at the head bone", Column::Body, Kind::Toggle, &kFirstPerson, 0, 1, 1, 0, "",
     "off: game camera"},
    {"HeadBone", "First person", "Head bone", Column::Body, Kind::Int, &kHeadBone, -1, 2000, 1, 0, "", "-1 = auto"},
    {"EyeForward", "First person", "Eyes forward of the head", Column::Body, Kind::Float, &kEyeForward, -0.3f, 0.5f, 0.01f, 2, "m",
     "out of the skull"},
    {"EyeUp", "First person", "Eyes above the head", Column::Body, Kind::Float, &kEyeUp, -0.3f, 0.3f, 0.01f, 2, "m", "eye height"},
    {"PositionalHead", "First person", "Head movement moves the view", Column::Body, Kind::Toggle, &kPositionalHead, 0, 1, 1, 0, "",
     "lean, peek"},
    {"Recenter", "First person", "Recenter view", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "", "forward = here"},
    {"LeftHanded", "Hands", "Left-handed", Column::Body, Kind::Toggle, &kLeftHanded, 0, 1, 1, 0, "", "RT on the left"},
    // RIGHT: weapons and in-game
    {"ThumbrestBumpers", "Controls", "Thumbrest double tap = LB / RB", Column::Weapons, Kind::Toggle, &kThumbrestBumpers, 0, 1, 1, 0,
     "", "spare buttons"},
    {"GripDoubleTapBumpers", "Controls", "Grip double tap = LB / RB", Column::Weapons, Kind::Toggle, &kGripDoubleTapBumpers, 0, 1, 1,
     0, "", "no thumbrest"},
    {"BothRestsStart", "Controls", "Both thumbrests = Start", Column::Weapons, Kind::Toggle, &kBothRestsStart, 0, 1, 1, 0, "",
     "no Start button"},
    {"BothRestsSeconds", "Controls", "Both thumbrests hold", Column::Weapons, Kind::Float, &kBothRestsSeconds, 0.2f, 2.0f, 0.1f, 1, "s",
     "no accidents"},
    {"StickFullDeflection", "Controls", "Stick full deflection", Column::Weapons, Kind::Float, &kStickFullDeflection, 0.5f, 1.0f,
     0.01f, 2, "", "VR sticks fall short"},
};
constexpr int kEntryCount = static_cast<int>(sizeof(kEntries) / sizeof(kEntries[0]));

std::string IniPath() { return ModuleFolder() + "bpvr_settings.ini"; }

void Save()
{
    std::lock_guard<std::mutex> lock(g_saveMutex);
    FILE* f = nullptr;
    if (fopen_s(&f, IniPath().c_str(), "w") != 0 || !f)
        return;
    fprintf(f, "; Breakpoint VR settings, written by the SteamVR dashboard tab. Change them there.\n");
    for (const Entry& e : kEntries)
    {
        if (e.kind == Kind::Button)
            continue;
        if (e.kind == Kind::Toggle)
            fprintf(f, "%s=%d\n", e.key, *static_cast<bool*>(e.value) ? 1 : 0);
        else if (e.kind == Kind::Int)
            fprintf(f, "%s=%d\n", e.key, *static_cast<int*>(e.value));
        else
            fprintf(f, "%s=%.4f\n", e.key, *static_cast<float*>(e.value));
    }
    fclose(f);
}

void Set(const Entry& e, float v)
{
    if (v < e.min)
        v = e.min;
    if (v > e.max)
        v = e.max;
    if (e.kind == Kind::Toggle)
        *static_cast<bool*>(e.value) = v != 0.0f;
    else if (e.kind == Kind::Int)
        *static_cast<int*>(e.value) = static_cast<int>(std::lround(v));
    else if (e.kind == Kind::Float)
        *static_cast<float*>(e.value) = v;
}

} // namespace

int EntryCount() { return kEntryCount; }
const Entry& EntryAt(int i) { return kEntries[i]; }

float ValueOf(const Entry& e)
{
    switch (e.kind)
    {
    case Kind::Toggle: return *static_cast<bool*>(e.value) ? 1.0f : 0.0f;
    case Kind::Int: return static_cast<float>(*static_cast<int*>(e.value));
    case Kind::Float: return *static_cast<float*>(e.value);
    default: return 0.0f;
    }
}

void Adjust(int i, int steps)
{
    if (i < 0 || i >= kEntryCount)
        return;
    const Entry& e = kEntries[i];
    if (e.kind == Kind::Button)
    {
        if (strcmp(e.key, "Recenter") == 0)
            g_recenterButton.store(true);
        BPVR_LOG("dashboard: %s", e.label);
        return;
    }
    if (e.kind == Kind::Toggle)
        Set(e, ValueOf(e) != 0.0f ? 0.0f : 1.0f);
    else
        Set(e, ValueOf(e) + steps * e.step);
    BPVR_LOG("dashboard: %s = %.*f", e.label, e.kind == Kind::Float ? e.decimals : 0, ValueOf(e));
    Save();
}

void Load()
{
    FILE* f = nullptr;
    if (fopen_s(&f, IniPath().c_str(), "r") != 0 || !f)
    {
        BPVR_LOG("settings: no bpvr_settings.ini yet, using defaults");
        gActiveRenderScale = kRenderScale;
        return;
    }
    char line[256];
    int loaded = 0;
    while (fgets(line, sizeof(line), f))
    {
        char* eq = strchr(line, '=');
        if (!eq || line[0] == ';')
            continue;
        *eq = 0;
        for (const Entry& e : kEntries)
            if (e.kind != Kind::Button && strcmp(e.key, line) == 0)
            {
                Set(e, static_cast<float>(atof(eq + 1)));
                ++loaded;
            }
    }
    fclose(f);
    gActiveRenderScale = kRenderScale; // latched: the hooks size the swap chain with it for the whole session
    BPVR_LOG("settings: %d loaded from bpvr_settings.ini (render scale %.2f this session)", loaded, gActiveRenderScale);
}

bool ConsumeRecenterButton() { return g_recenterButton.exchange(false); }

} // namespace bpvr::settings

namespace bpvr::settings {

// NOT LOGGED HERE (2026-11-25): logging from DllMain opened bpvr.log in the game's launcher process, which loads this
// DLL too and kept the file locked -- the real game's whole log was lost. The note is logged later (InitThread).
char g_patchNote[300] = "";
const char* PatchGameIniNote() { return g_patchNote; }

// GAME SUPERSAMPLING (removed 2026-11-26). The mod used to write a value above the menu's 100% into GRB.ini at launch.
// Live it rendered per axis (2.25 at render scale 1.00: 4320x4860 per eye) but was shrunk back to the back buffer's
// half (1920x2160) before SteamVR saw it, while SteamVR asked for 2064x2208. Render scale, which raises what SteamVR
// gets, looked far clearer (user, render scale 2.00), so the setting went. Only the mod ever wrote a value above 1.00,
// so at launch one is put back to the game's 100%.
void PatchGameIni()
{
    wchar_t profile[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return;
    const std::wstring path = std::wstring(profile) + L"/Documents/My Games/Ghost Recon Breakpoint/GRB.ini";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    wchar_t current[64] = L"";
    GetPrivateProfileStringW(L"Quality And Performance", L"Supersampling", L"", current, 64, path.c_str());
    const float now = static_cast<float>(_wtof(current));
    if (now > 1.001f)
    {
        const BOOL ok = WritePrivateProfileStringW(L"Quality And Performance", L"Supersampling", L"1.00000", path.c_str());
        snprintf(g_patchNote, sizeof(g_patchNote), "game supersampling: GRB.ini had %.2f from the mod's old setting, back to 1.00%s",
                 now, ok ? "" : " (write FAILED)");
    }
}

} // namespace bpvr::settings
