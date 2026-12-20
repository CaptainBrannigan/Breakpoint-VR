// Smoke test of the built version.dll proxy: loads src\aimod\build\version.dll into this (non-game) process, where the
// engine stays passive, and checks that the forwarded exports return what the real System32 version.dll returns.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

int main(int argc, char** argv)
{
    if (argc < 2)
        return 2;
    // (another test of this folder may have left a log: the check below is about this process only)
    {
        char exe0[MAX_PATH];
        GetModuleFileNameA(nullptr, exe0, MAX_PATH);
        std::string dir = exe0;
        dir = dir.substr(0, dir.find_last_of('\\') + 1);
        DeleteFileA((dir + "bpai.log").c_str());
        DeleteFileA((dir + "bpai_prev.log").c_str());
    }
    HMODULE proxy = LoadLibraryA(argv[1]);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    HMODULE real = LoadLibraryW((std::wstring(sys) + L"\\version.dll").c_str());
    if (!proxy || !real || proxy == real)
    {
        printf("FAIL: load (proxy %p, real %p)\n", static_cast<void*>(proxy), static_cast<void*>(real));
        return 1;
    }
    using SizeA = DWORD(WINAPI*)(LPCSTR, LPDWORD);
    using InfoA = BOOL(WINAPI*)(LPCSTR, DWORD, DWORD, LPVOID);
    using QueryA = BOOL(WINAPI*)(LPCVOID, LPCSTR, LPVOID*, PUINT);
    using LangA = DWORD(WINAPI*)(DWORD, LPSTR, DWORD);
    using Ver = const char*(__stdcall*)();
    auto pSize = reinterpret_cast<SizeA>(GetProcAddress(proxy, "GetFileVersionInfoSizeA"));
    auto pInfo = reinterpret_cast<InfoA>(GetProcAddress(proxy, "GetFileVersionInfoA"));
    auto pQuery = reinterpret_cast<QueryA>(GetProcAddress(proxy, "VerQueryValueA"));
    auto pLang = reinterpret_cast<LangA>(GetProcAddress(proxy, "VerLanguageNameA"));
    auto rSize = reinterpret_cast<SizeA>(GetProcAddress(real, "GetFileVersionInfoSizeA"));
    auto pVer = reinterpret_cast<Ver>(GetProcAddress(proxy, "BpaiVersion"));
    int fail = 0;
    if (!pSize || !pInfo || !pQuery || !pLang || !rSize || !pVer)
    {
        printf("FAIL: missing exports\n");
        return 1;
    }
    char target[MAX_PATH];
    GetSystemDirectoryA(target, MAX_PATH);
    strcat_s(target, "\\kernel32.dll");
    DWORD h1 = 0, h2 = 0;
    const DWORD s1 = pSize(target, &h1), s2 = rSize(target, &h2);
    if (!s1 || s1 != s2)
    {
        printf("FAIL: GetFileVersionInfoSizeA %lu vs real %lu\n", s1, s2);
        ++fail;
    }
    std::vector<char> data(s1 ? s1 : 1);
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!pInfo(target, 0, s1, data.data()) || !pQuery(data.data(), "\\", reinterpret_cast<LPVOID*>(&ffi), &len) || !ffi ||
        ffi->dwSignature != 0xFEEF04BD)
    {
        printf("FAIL: GetFileVersionInfoA / VerQueryValueA\n");
        ++fail;
    }
    else
        printf("kernel32.dll %u.%u.%u.%u through the proxy\n", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
               HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
    char lang[64] = {};
    if (!pLang(0x0409, lang, sizeof(lang)) || !lang[0])
    {
        printf("FAIL: VerLanguageNameA (forwarded to KERNEL32)\n");
        ++fail;
    }
    if (strcmp(pVer(), "0.4.0") != 0)
    {
        printf("FAIL: BpaiVersion %s\n", pVer());
        ++fail;
    }
    // The engine must stay passive in a host that isn't GRB.exe: no bpai.log next to this exe.
    Sleep(500);
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string log = exe;
    log = log.substr(0, log.find_last_of('\\') + 1) + "bpai.log";
    if (GetFileAttributesA(log.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        printf("FAIL: the engine wrote %s in a non-game host\n", log.c_str());
        ++fail;
    }
    printf(fail ? "proxy smoke test FAILED\n" : "proxy smoke test passed\n");
    return fail ? 1 : 0;
}
