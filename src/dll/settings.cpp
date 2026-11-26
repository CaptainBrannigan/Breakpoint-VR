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

std::atomic<bool> g_recenterButton{false}, g_findSkeletonButton{false};
std::mutex g_saveMutex;

// Order = order within each column.
const Entry kEntries[] = {
    // LEFT: technical
    {"Stereo", "Rendering", "Engine stereo (two views)", Column::Technical, Kind::Toggle, &kStereo, 0, 1, 1, 0, "", nullptr},
    {"RenderScale", "Rendering", "Render scale (windowed)", Column::Technical, Kind::Float, &kRenderScale, 1.0f, 2.0f, 0.05f, 2, "x",
     "after a restart"},
    {"GameSupersampling", "Rendering", "Game supersampling", Column::Technical, Kind::Float, &kGameSupersampling, 1.0f, 2.0f, 0.05f, 2,
     "x", "after a restart"},
    {"ProjectionMode", "Rendering", "Off-centre projection", Column::Technical, Kind::Int, &kProjectionMode, 0, 2, 1, 0, "",
     "0 off, 1 up/down only, 2 full"},
    {"AlternatingEye", "Rendering", "Alternating-eye rendering", Column::Technical, Kind::Toggle, &kAlternatingEye, 0, 1, 1, 0,
     "", "one eye per frame"},
    {"GpuOcclusion", "Rendering", "GPU occlusion culling", Column::Technical, Kind::Toggle, &kGpuOcclusion, 0, 1, 1, 0, "",
     "off = no Hi-Z test in stereo"},
    {"SubmitWithPose", "Rendering", "Submit with render pose", Column::Technical, Kind::Toggle, &kSubmitWithPose, 0, 1, 1, 0, "",
     nullptr},
    {"SeparateTaaHistory", "Rendering", "Keep the eyes' TAA apart", Column::Technical, Kind::Toggle, &kSeparateTaaHistory, 0, 1, 1, 0,
     "", "right eye 2 px shorter"},
    {"RenderPoseLagFrames", "Rendering", "Render pose lag", Column::Technical, Kind::Int, &kRenderPoseLagFrames, 0, 3, 1, 0, "frames",
     nullptr},
    {"TaaJitter", "Rendering", "TAA camera jitter", Column::Technical, Kind::Int, &kTaaJitter, 0, 2, 1, 0, "", "0 game, 1 off right, 2 off"},
    {"TaaPerEyeHistory", "Rendering", "TAA: history per eye", Column::Technical, Kind::Toggle, &kTaaPerEyeHistory, 0, 1, 1, 0, "",
     "own history for each eye"},    {"AntiAliasing", "Game effects", "Anti-aliasing", Column::Technical, Kind::Toggle, &kAntiAliasing, 0, 1, 1, 0, "", "off = AA + jitter off"},
    {"Reflections", "Game effects", "Screen-space reflections", Column::Technical, Kind::Toggle, &kReflections, 0, 1, 1, 0, "",
     "off = fully off"},
    {"LensFlare", "Game effects", "Lens flare", Column::Technical, Kind::Toggle, &kLensFlare, 0, 1, 1, 0, "", nullptr},
    {"GlobalIllumination", "Game effects", "Global illumination", Column::Technical, Kind::Toggle, &kGlobalIllumination, 0, 1, 1, 0, "",
     nullptr},
    {"VolumetricFog", "Game effects", "Volumetric fog", Column::Technical, Kind::Toggle, &kVolumetricFog, 0, 1, 1, 0, "", "off = fully off"},
    {"ScreenSpaceShadows", "Game effects", "Screen-space shadows", Column::Technical, Kind::Toggle, &kScreenSpaceShadows, 0, 1, 1, 0, "",
     nullptr},
    {"GateOnSeconds", "Gates", "Stereo starts after", Column::Technical, Kind::Float, &kGateOnSeconds, 0.2f, 5.0f, 0.1f, 1, "s", nullptr},
    {"GateOffSeconds", "Gates", "Stereo stops after", Column::Technical, Kind::Float, &kGateOffSeconds, 0.2f, 5.0f, 0.1f, 1, "s", nullptr},
    {"LoadingAfterMs", "Gates", "Loading screen after", Column::Technical, Kind::Int, &kLoadingAfterMs, 100, 2000, 50, 0, "ms", nullptr},
    {"MenuStereoDelay", "Gates", "Stereo after a menu closes", Column::Technical, Kind::Float, &kMenuStereoDelay, 0.0f, 5.0f, 0.1f, 1, "s",
     nullptr},
    {"FlatOnMenuPage", "Gates", "Flat while a menu page is up", Column::Technical, Kind::Toggle, &kFlatOnMenuPage, 0, 1, 1, 0, "",
     "shop, bivouac (not talk)"},
    {"SecondViewFirstInit", "Diagnostics", "Second view: first-time setup", Column::Technical, Kind::Toggle, &kSecondViewFirstInit, 0,
     1, 1, 0, "", "at stereo start"},
    {"SecondViewPrimary", "Diagnostics", "Second view: primary", Column::Technical, Kind::Toggle, &kSecondViewPrimary, 0, 1, 1, 0, "",
     "at stereo start"},
    {"FindSkeleton", "Diagnostics", "Find player skeleton (log)", Column::Technical, Kind::Button, nullptr, 0, 0, 0, 0, "", nullptr},
    // CENTRE: body and IK
    {"FirstPerson", "First person", "Eyes at the head bone", Column::Body, Kind::Toggle, &kFirstPerson, 0, 1, 1, 0, "", nullptr},
    {"HeadBone", "First person", "Head bone", Column::Body, Kind::Int, &kHeadBone, -1, 2000, 1, 0, "", "-1 = auto head point"},
    {"EyeForward", "First person", "Eyes forward of the head", Column::Body, Kind::Float, &kEyeForward, -0.3f, 0.5f, 0.01f, 2, "m",
     nullptr},
    {"EyeUp", "First person", "Eyes above the head", Column::Body, Kind::Float, &kEyeUp, -0.3f, 0.3f, 0.01f, 2, "m", nullptr},
    {"PositionalHead", "First person", "Head movement moves the view", Column::Body, Kind::Toggle, &kPositionalHead, 0, 1, 1, 0, "",
     nullptr},
    {"Recenter", "First person", "Recenter view", Column::Body, Kind::Button, nullptr, 0, 0, 0, 0, "", nullptr},
    {"LeftHanded", "Hands", "Left-handed", Column::Body, Kind::Toggle, &kLeftHanded, 0, 1, 1, 0, "", nullptr},
    {"IkRenderTest", "IK tests", "Raise the skeleton 0.3 m", Column::Body, Kind::Int, &kIkRenderTest, 0, 2, 1, 0, "",
     "0 off, 1 global, 2 local"},
    // RIGHT: weapons and in-game
    {"ThumbrestBumpers", "Controls", "Thumbrest double tap = LB / RB", Column::Weapons, Kind::Toggle, &kThumbrestBumpers, 0, 1, 1, 0,
     "", nullptr},
    {"GripDoubleTapBumpers", "Controls", "Grip double tap = LB / RB", Column::Weapons, Kind::Toggle, &kGripDoubleTapBumpers, 0, 1, 1,
     0, "", "no thumbrest"},
    {"BothRestsStart", "Controls", "Both thumbrests = Start", Column::Weapons, Kind::Toggle, &kBothRestsStart, 0, 1, 1, 0, "", nullptr},
    {"BothRestsSeconds", "Controls", "Both thumbrests hold", Column::Weapons, Kind::Float, &kBothRestsSeconds, 0.2f, 2.0f, 0.1f, 1, "s",
     nullptr},
    {"StickFullDeflection", "Controls", "Stick full deflection", Column::Weapons, Kind::Float, &kStickFullDeflection, 0.5f, 1.0f,
     0.01f, 2, "", nullptr},
    // Draw walker (drawwalk.cpp): hides the game's draws by number, N = hundreds x 100 + ones.
    {"DrawWalkMode", "Draw walker", "Draw walker mode", Column::Weapons, Kind::Int, &kDrawWalkMode, 0, 3, 1, 0, "",
     "0 off, 1 hide N, 2 N on, 3 before N"},
    {"DrawWalkHundreds", "Draw walker", "Draw number N (hundreds)", Column::Weapons, Kind::Int, &kDrawWalkHundreds, 0, 199, 1, 0,
     "x100", nullptr},
    {"DrawWalkOnes", "Draw walker", "Draw number N (ones)", Column::Weapons, Kind::Int, &kDrawWalkOnes, 0, 99, 1, 0, "", nullptr},
    {"DrawWalkSlotMode", "Draw walker", "Indirect slot mode", Column::Weapons, Kind::Int, &kDrawWalkSlotMode, 0, 3, 1, 0, "",
     "0 off, 1 hide B, 2 B on, 3 before B"},
    {"DrawWalkSlotHundreds", "Draw walker", "Slot B (hundreds)", Column::Weapons, Kind::Int, &kDrawWalkSlotHundreds, 0, 99, 1, 0,
     "x100", nullptr},
    {"DrawWalkSlotOnes", "Draw walker", "Slot B (ones)", Column::Weapons, Kind::Int, &kDrawWalkSlotOnes, 0, 99, 1, 0, "", nullptr},
    // AER tests (stereo.cpp): each switches off one alternating-eye-only difference.
    {"AerTestSameEye", "AER tests", "Same eye twice", Column::Weapons, Kind::Toggle, &kAerTestSameEye, 0, 1, 1, 0, "",
     "left eye on both frames"},
    {"AerTestSecondView", "AER tests", "Second view renders", Column::Weapons, Kind::Toggle, &kAerTestSecondView, 0, 1, 1, 0, "",
     "right eye in view 2 too"},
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
        else if (strcmp(e.key, "FindSkeleton") == 0)
            g_findSkeletonButton.store(true);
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
bool ConsumeFindSkeletonButton() { return g_findSkeletonButton.exchange(false); }

} // namespace bpvr::settings

namespace bpvr::settings {

// NOT LOGGED HERE (2026-11-25): logging from DllMain opened bpvr.log in the game's launcher process, which loads this
// DLL too and kept the file locked -- the real game's whole log was lost. The note is logged later (InitThread).
char g_patchNote[200] = "";
const char* PatchGameIniNote() { return g_patchNote; }

void PatchGameIni()
{
    float want = kGameSupersampling; // the default when bpvr_settings.ini has no value yet
    FILE* f = nullptr;
    if (fopen_s(&f, IniPath().c_str(), "r") == 0 && f)
    {
        char line[256];
        while (fgets(line, sizeof(line), f))
            if (strncmp(line, "GameSupersampling=", 18) == 0)
                want = static_cast<float>(atof(line + 18));
        fclose(f);
    }
    if (!(want >= 1.0f && want <= 2.0f))
        want = 1.0f;
    wchar_t profile[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return;
    const std::wstring path = std::wstring(profile) + L"/Documents/My Games/Ghost Recon Breakpoint/GRB.ini";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        snprintf(g_patchNote, sizeof(g_patchNote), "game supersampling: no GRB.ini in Documents/My Games/Ghost Recon Breakpoint, nothing set");
        return;
    }
    wchar_t current[64] = L"";
    GetPrivateProfileStringW(L"Quality And Performance", L"Supersampling", L"", current, 64, path.c_str());
    const float now = static_cast<float>(_wtof(current));
    // An override (> 1), or undoing an earlier one (back to 1.00); a value the game's own slider set (<= 1) stays.
    if ((want > 1.001f || now > 1.001f) && std::fabs(now - want) > 0.001f)
    {
        wchar_t value[32];
        swprintf(value, 32, L"%.5f", want);
        const BOOL ok = WritePrivateProfileStringW(L"Quality And Performance", L"Supersampling", value, path.c_str());
        snprintf(g_patchNote, sizeof(g_patchNote), "game supersampling: GRB.ini %.2f -> %.2f%s", now, want, ok ? "" : " (write FAILED)");
    }
    else
        snprintf(g_patchNote, sizeof(g_patchNote), "game supersampling: GRB.ini has %.2f, left as is", now);
}

} // namespace bpvr::settings
