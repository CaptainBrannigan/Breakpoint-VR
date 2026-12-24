// Breakpoint VR: a dxgi.dll proxy in the game folder. The game (and d3d11) load dxgi.dll by name, so this one loads
// first; its exports pass straight through to the real System32 dxgi.dll. Everything else starts on a background
// thread at the first call, outside the loader lock.

#include "crashlog.h"
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "phonewatch.h" // (2026-12-23: the phone watch v2's summary at the game's exit)
#include "settings.h"
#include "stereo.h"

#include <windows.h>
#include <dxgi.h>

#include <mutex>
#include <string>
#include <thread>

namespace {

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

void InitThread()
{
    BPVR_LOG("Breakpoint VR loaded (%s)", bpvr::ModuleFolder().c_str());
    if (*bpvr::settings::PatchGameIniNote())
        BPVR_LOG("%s", bpvr::settings::PatchGameIniNote());
    bpvr::crashlog::Install();
    bpvr::settings::Load();
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* name = strrchr(exe, '\\');
    name = name ? name + 1 : exe;
    if (_stricmp(name, "GRB.exe") != 0)
    {
        BPVR_LOG("host is %s, not GRB.exe (DX11): staying passive", exe);
        return;
    }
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
    BPVR_ERROR("build check never passed: VR stays off (this GRB.exe isn't the analysed build)");
}

void EnsureInitialized()
{
    static std::once_flag once;
    std::call_once(once, [] { std::thread(InitThread).detach(); });
}

} // namespace

extern "C" HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** factory)
{
    EnsureInitialized();
    auto fn = Real<HRESULT(WINAPI*)(REFIID, void**)>("CreateDXGIFactory");
    return fn ? fn(riid, factory) : E_FAIL;
}

extern "C" HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** factory)
{
    EnsureInitialized();
    auto fn = Real<HRESULT(WINAPI*)(REFIID, void**)>("CreateDXGIFactory1");
    return fn ? fn(riid, factory) : E_FAIL;
}

extern "C" HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void** factory)
{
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

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    // (2026-12-23, PHONE WATCH V2 ENDS; user: "Pressed phone watch v2 and then investigated, still no phone showing" -- the watch
    // had not written anything when the game was quit) The process exiting (reserved != null: every other thread already gone):
    // an armed phone watch v2 writes its summary in place. (The module is pinned: no FreeLibrary detach.)
    if (reason == DLL_PROCESS_DETACH && reserved)
    {
        bpvr::phonewatch::OnProcessExit();
        return TRUE;
    }
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(module);
        // Pinned: a FreeLibrary("dxgi.dll") by the game must not unload the mod with its hooks in place (MOHW, live).
        HMODULE pinned = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCSTR>(&DllMain), &pinned);
        // Before the game reads GRB.ini: our supersampling override (file I/O only, nothing that loads a module).
        bpvr::settings::PatchGameIni();
    }
    return TRUE;
}
