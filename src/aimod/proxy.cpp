// GRB AI Tuner loader. Built as version.dll: GRB.exe imports version.dll (GetFileVersionInfoA / SizeA, VerQueryValueA),
// it is not a KnownDLL, and neither our VR mod (dxgi.dll) nor the community loaders (Fox7 Plugin Loader and Priler's GRB
// Tweaks: dinput8.dll) use that name -- so the game loads this file from its own folder. Every version.dll export is
// passed straight to the real %SystemRoot%\System32\version.dll (jump stubs in proxy_stubs.asm, resolved on first use;
// VerLanguageNameA/W are forwarded to KERNEL32 in version.def, as the real DLL does).
//
// The same DLL also works under any other loader (e.g. renamed bpai.dll / bpai.asi): loading it starts the engine, and
// the plain exports BpaiStart / BpaiStop / BpaiVersion are there for loaders that call an entry point.
//
// DllMain only pins the module and creates the engine thread; the thread starts after the loader lock is released and
// does everything else (settings, log, build check, the game's data).

#include "bpai_api.h"

#include <windows.h>

#include <atomic>
#include <string>

extern "C" void* bpai_real_exports[];

namespace {

const char* const kExportNames[] = {
#include "proxy_exports.inc"
};
constexpr unsigned kExportCount = sizeof(kExportNames) / sizeof(kExportNames[0]);

HMODULE RealVersionDll()
{
    static std::atomic<HMODULE> real{nullptr};
    HMODULE h = real.load();
    if (h)
        return h;
    wchar_t dir[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (!n || n >= MAX_PATH - 16)
        return nullptr;
    std::wstring path = std::wstring(dir) + L"\\version.dll";
    h = LoadLibraryW(path.c_str());
    HMODULE expected = nullptr;
    if (h && !real.compare_exchange_strong(expected, h))
    {
        FreeLibrary(h); // another thread loaded it first (the same module: just drop our extra reference)
        h = expected;
    }
    return h;
}

} // namespace

// Called by a stub the first time its export is used: the real function's address (also stored for the next calls).
extern "C" void* bpai_resolve_export(unsigned index)
{
    if (index >= kExportCount)
        return nullptr;
    HMODULE real = RealVersionDll();
    if (!real)
        return nullptr;
    void* fn = reinterpret_cast<void*>(GetProcAddress(real, kExportNames[index]));
    if (fn)
        InterlockedExchangePointer(&bpai_real_exports[index], fn);
    return fn;
}

extern "C" int __stdcall BpaiStart()
{
    bpai::api::Start();
    return 1;
}

extern "C" void __stdcall BpaiStop() { bpai::api::Stop(); }

extern "C" const char* __stdcall BpaiVersion() { return bpai::api::Version(); }

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(module);
        // Pinned: an unload with the engine thread running (or values changed in the game) must not happen.
        HMODULE pinned = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCSTR>(&DllMain),
                           &pinned);
        bpai::api::Start(); // only creates the thread; it runs once the loader lock is released
    }
    // DLL_PROCESS_DETACH: nothing. At process exit the changed values go with the game's memory, and work there (under the
    // loader lock, after the other threads were killed mid-operation, with the game's data possibly freed) could only
    // do harm. A FreeLibrary detach can't happen: the module is pinned.
    (void)reserved;
    return TRUE;
}
