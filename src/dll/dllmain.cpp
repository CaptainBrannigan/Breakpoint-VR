// Breakpoint VR: a dxgi.dll proxy in the game folder. The game (and d3d11) load dxgi.dll by name, so this one loads
// first; its exports pass straight through to the real System32 dxgi.dll. Everything else starts on a background
// thread at the first call, outside the loader lock.
// VULKAN HOST (feature/vulkan, 2026-12-30; analysis/vulkan/entry_interception.md 1.5, module_gating.md 2.1): ONE DLL, two roles. It
// exports dxgi.dll's 5 functions and dinput8.dll's 6 (dxgi.def) and ships twice, as dxgi.dll and as dinput8.dll (build.ps1 copies
// it). A copy is ACTIVE only
//  - as dxgi.dll inside GRB.exe (DX11): exactly as before -- DllMain pins it and patches GRB.ini, the game's first
//    CreateDXGIFactory* starts the init thread;
//  - as dinput8.dll inside GRB_vulkan.exe (the game's own Vulkan renderer, told by the exe's own PE header: game::Host()). The game
//    imports dinput8.dll!DirectInput8Create statically and dinput8 is not a KnownDLL here, so the loader maps this copy before any
//    game code runs, with vulkan-1.dll (another static import) already mapped: DllMain pins it, patches GRB.ini and installs
//    vkhost.cpp's MinHook detours on vulkan-1.dll's exports (vkhost::InstallEarly; measured in a stand-in exe: 19-21 ms, every
//    import-table call hit). The game's first vkCreateInstance (app init vk+373C5E6, its main thread, outside the loader lock)
//    then starts the mod. (Why not the dxgi.dll copy there: the Vulkan build only loads "dxgi" by name in its start-up GPU survey
//    (vk+D4390), and if any module has loaded System32's dxgi.dll before that -- the Vulkan loader does at its first global call, an
//    injected overlay or tool could at any time -- the name binds to it: the mod would silently never load.)
// Every other copy only forwards its exports and stays silent: no GRB.ini patch, no log, no crash log, no settings, no thread, no
// hook. Both occur: GRB.exe imports dinput8.dll too, and GRB_vulkan.exe's survey loads the game folder's dxgi.dll (d3d10 -> d3d11 ->
// dxgi, and LoadLibraryA("dxgi")).
// (verify round, 2026-12-30, integration_review.md D1 / D5 / D7) The one exception to that silence: dinput8.dll in a Vulkan build that
// isn't the analysed one (a game patch) writes ONE bpvr.log line at its first DirectInput8Create, and nothing else (VulkanUnknown).
// dinput8.dll is also the file name of Breakpoint's community plugin loaders: install.ps1 keeps one it finds as
// dinput8.dll.bpvr_original, and every copy forwards dinput8.dll's exports to that one first (RealDi), so both mods run.

#include "crashlog.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "phonewatch.h" // (2026-12-23: the phone watch v2's summary at the game's exit)
#include "settings.h"
#include "stereo.h"
#include "vkhost.h" // (VULKAN HOST: the vulkan-1.dll detours, installed from DllMain)

#include <windows.h>
#include <dxgi.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace {

// VULKAN HOST (feature/vulkan, 2026-12-30): what this copy is, decided once in DllMain (PROCESS_ATTACH) before any export can be
// called, from its own file name and the host. Only an active copy logs, loads the settings, installs anything or starts a thread.
enum class Role
{
    Passive, // any other copy (GRB.exe's dinput8.dll, GRB_vulkan.exe's dxgi.dll, another process's): forwards its exports, nothing else
    Dxgi,    // dxgi.dll in GRB.exe (DX11): the mod as before
    Vulkan,  // dinput8.dll in GRB_vulkan.exe: vkhost.cpp's vulkan-1.dll detours from DllMain, the mod from the first vkCreateInstance
    // (verify round, 2026-12-30, integration_review.md D5: such a copy used to be Passive -- no VR and not one line in bpvr.log, while an
    // unanalysed GRB.exe still logs "build check never passed") dinput8.dll in a Vulkan build that isn't the analysed GRB_vulkan.exe:
    // forwards like Passive and installs nothing (no hook, settings, GRB.ini patch or mod thread); one bpvr.log line at its first
    // DirectInput8Create (NoteUnknownVulkanBuild).
    VulkanUnknown,
};
Role g_role = Role::Passive;
bool g_vkHooked = false; // (VULKAN HOST: vkhost::InstallEarly's answer in DllMain)
HMODULE g_self = nullptr; // (verify round, 2026-12-30: this copy, set first thing in DllMain -- RealDi never chain-loads itself)
uint32_t g_exeStamp = 0, g_exeSize = 0; // (VulkanUnknown: the exe's TimeDateStamp / SizeOfImage, read in DllMain -- the header as on disk)

// A module's file name (no folder), compared without case. nullptr = the exe.
bool FileNameIs(HMODULE module, const wchar_t* name)
{
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (!n || n >= MAX_PATH)
        return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    return _wcsicmp(base ? base + 1 : path, name) == 0;
}

// (verify round, 2026-12-30, integration_review.md D7) A Vulkan build of the game: vulkan-1.dll is a static import of GRB_vulkan.exe
// and never of GRB.exe (analysis\vulkan\entry\vk_original_imports.txt vs dx_original_imports.txt; no DLL in the game folder names it
// either, checked 2026-12-30), so the loader has mapped it before any DllMain of the process runs. GetModuleHandleW only looks it up
// (nothing is loaded): safe in DllMain.
bool VulkanLoaderMapped() { return GetModuleHandleW(L"vulkan-1.dll") != nullptr; }

// (DllMain: only the loader's own module data and the exe's PE header are read -- game::Host(), the analysed builds' TimeDateStamp +
// SizeOfImage. At process start that header is still exactly the one on disk.) dxgi.dll: GRB.exe by its file name, as before --
// an unanalysed GRB.exe build still gets the mod and its "build check never passed" -- but never a Vulkan build: not the analysed
// GRB_vulkan.exe whatever its name (its header), and (verify round, 2026-12-30, D7: that "whatever its name" held for the analysed
// build only -- an unanalysed Vulkan build renamed GRB.exe got the DX11 init) not an unanalysed one either: vulkan-1.dll mapped. The
// analysed GRB.exe is exempt from that test: nothing it loads imports vulkan-1.dll, so a mapped one there is a third party's
// injection, and the mod must not go silently passive for it. dinput8.dll: the analysed GRB_vulkan.exe only (its addresses are the
// table's; another build's vulkan-1.dll calls aren't hooked blind) -- an unanalysed Vulkan build gets VulkanUnknown (D5): by its name,
// or a GRB.exe that isn't the analysed one with vulkan-1.dll mapped.
Role DecideRole(HMODULE self)
{
    using bpvr::game::HostBuild;
    const HostBuild host = bpvr::game::Host();
    if (FileNameIs(self, L"dxgi.dll"))
        return FileNameIs(nullptr, L"GRB.exe") && host != HostBuild::Vulkan && (host == HostBuild::Dx11 || !VulkanLoaderMapped()) ? Role::Dxgi
                                                                                                                             : Role::Passive;
    if (FileNameIs(self, L"dinput8.dll"))
    {
        if (host == HostBuild::Vulkan)
            return Role::Vulkan;
        if (host == HostBuild::Unknown &&
            (FileNameIs(nullptr, L"GRB_vulkan.exe") || (FileNameIs(nullptr, L"GRB.exe") && VulkanLoaderMapped())))
            return Role::VulkanUnknown;
    }
    return Role::Passive;
}

// (VulkanUnknown, DllMain) The exe's identity as game::Host() compares it: FileHeader.TimeDateStamp (e_lfanew + 8),
// OptionalHeader.SizeOfImage (e_lfanew + 0x50) -- read now, while the header is the one on disk.
void ReadExeIdentity()
{
    const auto* b = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
    const int32_t lfanew = *reinterpret_cast<const int32_t*>(b + 0x3C);
    g_exeStamp = *reinterpret_cast<const uint32_t*>(b + lfanew + 8);
    g_exeSize = *reinterpret_cast<const uint32_t*>(b + lfanew + 0x50);
}

// (verify round, 2026-12-30, integration_review.md D5) VulkanUnknown's one line, at its first DirectInput8Create: the game's thread,
// outside the loader lock (the log opens here, with its writer thread -- the only thread this copy ever starts). The exe's identity
// against the analysed build's, so a game update shows in bpvr.log instead of a silent game without VR.
void NoteUnknownVulkanBuild()
{
    static std::once_flag once;
    std::call_once(once, [] {
        uint32_t stamp = 0, size = 0;
        for (const bpvr::game::HostIdentity& id : bpvr::game::kHostIdentities)
            if (id.build == bpvr::game::HostBuild::Vulkan)
            {
                stamp = id.timeDateStamp;
                size = id.sizeOfImage;
            }
        wchar_t exe[MAX_PATH] = L"?";
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* name = wcsrchr(exe, L'\\');
        BPVR_ERROR("Breakpoint VR: %ls (TimeDateStamp 0x%08X, SizeOfImage 0x%X) is not the analysed GRB_vulkan.exe build (0x%08X, 0x%X): "
                   "VR stays off -- the mod's Vulkan entry (dinput8.dll) only forwards DirectInput8Create in this build",
                   name ? name + 1 : exe, g_exeStamp, g_exeSize, stamp, size);
    });
}

HMODULE RealDxgi()
{
    static HMODULE real = [] {
        char dir[MAX_PATH] = {};
        GetSystemDirectoryA(dir, MAX_PATH);
        HMODULE h = LoadLibraryA((std::string(dir) + "\\dxgi.dll").c_str());
        return h;
    }();
    return real;
}

template <typename Fn> Fn Real(const char* name)
{
    HMODULE h = RealDxgi();
    return h ? reinterpret_cast<Fn>(GetProcAddress(h, name)) : nullptr;
}

// dinput8.dll's exports (VULKAN HOST, 2026-12-30): the real one by its full path, at the first call -- never in DllMain, and never by
// its base name (that would be this copy, in the game folder).
HMODULE RealDinput8()
{
    static HMODULE real = [] {
        char dir[MAX_PATH] = {};
        GetSystemDirectoryA(dir, MAX_PATH);
        HMODULE h = LoadLibraryA((std::string(dir) + "\\dinput8.dll").c_str());
        return h;
    }();
    return real;
}

// (verify round, 2026-12-30, integration_review.md D1) ANOTHER MOD'S dinput8.dll comes first: Breakpoint's community plugin loaders
// (Fox7 Plugin Loader, Priler's GRB Tweaks -- src\aimod\NOTES.md) use the same file name, and install.ps1 keeps one it finds as
// dinput8.dll.bpvr_original beside this copy (before: overwritten without a word -- in GRB.exe too, where the VR mod only ever took
// dxgi.dll). Chain-loaded here by its full path, at the first forwarded call (never in DllMain), so it still runs and gets the game's
// calls, in both exes -- from the game's first DirectInput8Create on, not from process start (a loader that must start with the
// process, or that goes by its own file name, may not work this way: install.ps1's warning says to move the file away then). Never this
// copy itself: one of ours kept under that name forwards to System32's instead of to itself. Without the file: System32's, as before.
HMODULE LoadChainedDinput8()
{
    wchar_t path[MAX_PATH + 32] = {};
    const DWORD n = GetModuleFileNameW(g_self, path, MAX_PATH);
    wchar_t* slash = n && n < MAX_PATH ? wcsrchr(path, L'\\') : nullptr;
    if (!slash)
        return nullptr;
    wcscpy_s(slash + 1, sizeof(path) / sizeof(path[0]) - static_cast<size_t>(slash + 1 - path), L"dinput8.dll.bpvr_original");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
        return nullptr;
    HMODULE h = LoadLibraryW(path);
    return h != g_self ? h : nullptr;
}

// (Once, without a wait: while it is being loaded, a call -- the other mod's own start-up calling back into dinput8.dll, which is this
// copy by name, or another thread -- goes to System32's instead of blocking on a half-made static.)
HMODULE ChainedDinput8()
{
    static std::atomic<int> state{0}; // 0 not looked at, 1 being loaded, 2 done
    static HMODULE chained = nullptr;
    int expected = 0;
    if (state.compare_exchange_strong(expected, 1))
    {
        chained = LoadChainedDinput8();
        state.store(2, std::memory_order_release);
    }
    return state.load(std::memory_order_acquire) == 2 ? chained : nullptr;
}

// (verify round: the kept dinput8.dll's export first; one it doesn't have, System32's)
template <typename Fn> Fn RealDi(const char* name)
{
    if (HMODULE chained = ChainedDinput8())
        if (FARPROC f = GetProcAddress(chained, name))
            return reinterpret_cast<Fn>(f);
    HMODULE h = RealDinput8();
    return h ? reinterpret_cast<Fn>(GetProcAddress(h, name)) : nullptr;
}

// The start of the init (once): the banner, what PatchGameIni did, the crash logger, the settings. GRB.exe: on the init thread, as
// before. VULKAN HOST: on the game's own thread, at its first vkCreateInstance -- before the device and the window output exist, so
// the settings are loaded when the engine's first surface-caps call asks for the eye-sized buffer (hooks::VulkanBufferSize reads the
// latched stereo method; that call comes later on this same thread).
void StartOnce()
{
    static std::once_flag once;
    std::call_once(once, [] {
        BPVR_LOG("Breakpoint VR loaded (%s)", bpvr::ModuleFolder().c_str());
        if (g_role == Role::Vulkan)
            BPVR_LOG("host: GRB_vulkan.exe (Vulkan) -- entered as dinput8.dll; vulkan-1.dll's exports hooked in DllMain (vkhost.cpp); only the "
                     "engine-level mod runs: no Direct3D 11 features (settings.h VulkanHost)");
        if (*bpvr::settings::PatchGameIniNote())
            BPVR_LOG("%s", bpvr::settings::PatchGameIniNote());
        bpvr::crashlog::Install();
        bpvr::settings::Load();
    });
}

void InitThread()
{
    StartOnce(); // (VULKAN HOST: already done on the game's thread -- StartVulkanHost)
    bpvr::hooks::InstallAll();
    // The code is only readable as analysed once the protection has unpacked it: check for a while before giving up.
    for (int attempt = 1; attempt <= 30; ++attempt)
    {
        if (bpvr::game::VerifyBuild())
        {
            bpvr::stereo::InstallFrameCallback();
            return;
        }
        Sleep(1000);
    }
    if (g_role == Role::Vulkan)
        BPVR_ERROR("build check never passed: VR stays off (this GRB_vulkan.exe isn't the analysed build)");
    else
        BPVR_ERROR("build check never passed: VR stays off (this GRB.exe isn't the analysed build)");
}

void EnsureInitialized()
{
    static std::once_flag once;
    std::call_once(once, [] { std::thread(InitThread).detach(); });
}

// VULKAN HOST: the mod started from the game's thread, once -- normally at its first vkCreateInstance (OnFirstVulkanInstance, from
// vkhost.cpp's detour: before the instance is made), else at its first DirectInput8Create (app init calls it after vkCreateInstance,
// vk+373C666), so a session where the hook never called back still says why in bpvr.log. Without vulkan-1.dll's hooks nothing of the
// mod can work in this host (no frame driver, no eye-sized surface): only that is logged.
void StartVulkanHost(bool fromInstance)
{
    static std::once_flag once;
    std::call_once(once, [fromInstance] {
        if (!g_vkHooked)
        {
            BPVR_LOG("Breakpoint VR loaded (%s)", bpvr::ModuleFolder().c_str());
            BPVR_ERROR("host: GRB_vulkan.exe (Vulkan) -- vulkan-1.dll's exports could not be hooked at start (vkhost::InstallEarly failed): "
                       "the mod stays off in this session");
            return;
        }
        StartOnce();
        if (!fromInstance)
        {
            BPVR_ERROR("Vulkan host: the game's DirectInput8Create came before its first vkCreateInstance reached the hook -- the mod starts "
                       "here, late (vkhost.cpp saw no instance being made)");
            // (verify round, 2026-12-30, integration_review.md D6) The hook report this session needs most: which detours went in, and
            // whether the game's import slots hold vulkan-1.dll's exports. Once-guarded (vkhost.cpp: the first vkCreateInstance writes it
            // otherwise).
            bpvr::vkhost::ReportInstall();
        }
        // (verify round, 2026-12-30, integration_review.md D2) The engine's window-size filter now, on the game's thread -- MinHook is
        // initialised (vkhost::InstallEarly), the game's import slots are filled (it is calling through them) -- in force before its
        // device and window exist and before the init thread starts (whose InstallAll no longer installs it here): the caps detour
        // reports no eye-sized surface without it (hooks.cpp VulkanBufferSize).
        bpvr::hooks::InstallEngineWindowFilterEarly(fromInstance);
        EnsureInitialized(); // the rest -- hooks, build check, frame callback -- on the init thread, as in GRB.exe
    });
}

void OnFirstVulkanInstance()
{
    StartVulkanHost(true);
}

} // namespace

// (VULKAN HOST, 2026-12-30: the init only from the active dxgi.dll copy, GRB.exe's -- GRB_vulkan.exe's survey calls these too, on
// the passive copy: forwarded, nothing else)
extern "C" HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** factory)
{
    if (g_role == Role::Dxgi)
        EnsureInitialized();
    auto fn = Real<HRESULT(WINAPI*)(REFIID, void**)>("CreateDXGIFactory");
    return fn ? fn(riid, factory) : E_FAIL;
}

extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** factory)
{
    if (g_role == Role::Dxgi)
        EnsureInitialized();
    auto fn = Real<HRESULT(WINAPI*)(REFIID, void**)>("CreateDXGIFactory1");
    return fn ? fn(riid, factory) : E_FAIL;
}

extern "C" HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void** factory)
{
    if (g_role == Role::Dxgi)
        EnsureInitialized();
    auto fn = Real<HRESULT(WINAPI*)(UINT, REFIID, void**)>("CreateDXGIFactory2");
    return fn ? fn(flags, riid, factory) : E_FAIL;
}

extern "C" HRESULT WINAPI DXGIDeclareAdapterRemovalSupport()
{
    auto fn = Real<HRESULT(WINAPI*)()>("DXGIDeclareAdapterRemovalSupport");
    return fn ? fn() : S_OK;
}

extern "C" HRESULT WINAPI DXGIGetDebugInterface1(UINT flags, REFIID riid, void** debug)
{
    auto fn = Real<HRESULT(WINAPI*)(UINT, REFIID, void**)>("DXGIGetDebugInterface1");
    return fn ? fn(flags, riid, debug) : E_NOINTERFACE;
}

// ---- dinput8.dll's exports (VULKAN HOST, feature/vulkan 2026-12-30; entry_interception.md 1.5 step 1) ----
// The six of System32's dinput8.dll 10.0.26100.1 (dumpbin /exports), forwarded to it (RealDinput8) -- (verify round, 2026-12-30) or
// first to another mod's dinput8.dll kept beside this copy (RealDi, ChainedDinput8). The games use only DirectInput8Create
// (GRB_vulkan.exe: app init vk+373C666 and app run vk+373E076, both after its first vkCreateInstance; GRB.exe imports it too, on the
// passive copy). The COM four are PRIVATE in dxgi.def (not in the import library).
extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE instance, DWORD version, REFIID riid, LPVOID* out, LPUNKNOWN outer)
{
    if (g_role == Role::Vulkan)
        StartVulkanHost(false); // (nothing once vkCreateInstance's hook started the mod: StartVulkanHost runs once)
    else if (g_role == Role::VulkanUnknown)
        NoteUnknownVulkanBuild(); // (verify round, D5: its one bpvr.log line, once)
    auto fn = RealDi<HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN)>("DirectInput8Create");
    return fn ? fn(instance, version, riid, out, outer) : E_FAIL;
}

extern "C" HRESULT WINAPI DllCanUnloadNow()
{
    auto fn = RealDi<HRESULT(WINAPI*)()>("DllCanUnloadNow");
    return fn ? fn() : S_FALSE;
}

extern "C" HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* out)
{
    auto fn = RealDi<HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*)>("DllGetClassObject");
    return fn ? fn(clsid, riid, out) : CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT WINAPI DllRegisterServer()
{
    auto fn = RealDi<HRESULT(WINAPI*)()>("DllRegisterServer");
    return fn ? fn() : E_FAIL;
}

extern "C" HRESULT WINAPI DllUnregisterServer()
{
    auto fn = RealDi<HRESULT(WINAPI*)()>("DllUnregisterServer");
    return fn ? fn() : E_FAIL;
}

// (LPCDIDATAFORMAT GetdfDIJoystick(void): the joystick data format; dinput.h isn't included -- a pointer either way)
extern "C" const void* WINAPI GetdfDIJoystick()
{
    auto fn = RealDi<const void*(WINAPI*)()>("GetdfDIJoystick");
    return fn ? fn() : nullptr;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    // (2026-12-23, PHONE WATCH V2 ENDS; user: "Pressed phone watch v2 and then investigated, still no phone showing" -- the watch
    // had not written anything when the game was quit) The process exiting (reserved != null: every other thread already gone):
    // an armed phone watch v2 writes its summary in place. (The module is pinned: no FreeLibrary detach.)
    // (VULKAN HOST, 2026-12-30: the active copy only -- a passive one never ran a watch and must stay silent; verify round: nor did a
    // VulkanUnknown one)
    if (reason == DLL_PROCESS_DETACH && reserved)
    {
        if (g_role == Role::Dxgi || g_role == Role::Vulkan)
            bpvr::phonewatch::OnProcessExit();
        return TRUE;
    }
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = module; // (verify round, 2026-12-30: every copy -- RealDi's chain-load compares with it)
        DisableThreadLibraryCalls(module);
        // Pinned: a FreeLibrary("dxgi.dll") by the game must not unload the mod with its hooks in place (MOHW, live).
        // (VULKAN HOST: every copy, as before -- GRB_vulkan.exe's survey frees its dxgi.dll handle, and d3d11.dll may have bound to
        // the passive copy as its dxgi.dll import by then)
        HMODULE pinned = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCSTR>(&DllMain), &pinned);
        g_role = DecideRole(module);
        if (g_role == Role::VulkanUnknown)
            ReadExeIdentity(); // (verify round, D5: for its one line, later)
        if (g_role == Role::Passive || g_role == Role::VulkanUnknown)
            return TRUE; // (forwards only: silent -- VulkanUnknown: one line at its first DirectInput8Create)
        // (VULKAN HOST: set before anything reads a setting -- the settings' masks, Load's method latch, hooks.cpp's choice of hooks)
        if (g_role == Role::Vulkan)
            bpvr::settings::gVulkanHost = true;
        // Before the game reads GRB.ini: our supersampling override (file I/O only, nothing that loads a module).
        bpvr::settings::PatchGameIni();
        // VULKAN HOST: vulkan-1.dll's export detours, before any game code can make a Vulkan call (loader lock held: MinHook only --
        // no LoadLibrary, no D3D, no OpenVR, no wait; vkhost.h). The mod itself starts at the game's first vkCreateInstance.
        if (g_role == Role::Vulkan)
            g_vkHooked = bpvr::vkhost::InstallEarly(&OnFirstVulkanInstance);
    }
    return TRUE;
}
