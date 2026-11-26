#include "crashlog.h"

#include "log.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace bpvr::crashlog {
namespace {

HANDLE g_file = INVALID_HANDLE_VALUE;
std::atomic<int> g_entries{0};
std::atomic<long> g_busy{0};
char g_note[128] = "";
constexpr int kMaxEntries = 40;

// Recent fault locations, so a fault that repeats (or is handled and comes back) is written once.
constexpr int kSeen = 64;
std::atomic<uintptr_t> g_seen[kSeen];

void Write(const char* text)
{
    if (g_file == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(g_file, text, static_cast<DWORD>(strlen(text)), &written, nullptr);
    FlushFileBuffers(g_file);
}

bool ModuleOf(uintptr_t address, char* name, size_t size, uintptr_t* base)
{
    HMODULE module = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module) || !module)
        return false;
    char path[MAX_PATH] = {};
    GetModuleFileNameA(module, path, MAX_PATH);
    const char* slash = strrchr(path, '\\');
    strncpy_s(name, size, slash ? slash + 1 : path, _TRUNCATE);
    *base = reinterpret_cast<uintptr_t>(module);
    return true;
}

bool IsFatalLooking(DWORD code)
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        return true;
    default:
        return false;
    }
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* info)
{
    if (!info || !info->ExceptionRecord || !info->ContextRecord)
        return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD* r = info->ExceptionRecord;
    if (!IsFatalLooking(r->ExceptionCode) || g_entries.load() >= kMaxEntries)
        return EXCEPTION_CONTINUE_SEARCH;
    const CONTEXT* c = info->ContextRecord;
    const uintptr_t rip = static_cast<uintptr_t>(c->Rip);

    // This DLL's own guarded reads fault on purpose.
    static uintptr_t selfBase = 0, selfEnd = 0;
    if (!selfBase)
    {
        HMODULE self = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&Handler), &self);
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<uintptr_t>(self) +
                                                             reinterpret_cast<const IMAGE_DOS_HEADER*>(self)->e_lfanew);
        selfBase = reinterpret_cast<uintptr_t>(self);
        selfEnd = selfBase + nt->OptionalHeader.SizeOfImage;
    }
    if (rip >= selfBase && rip < selfEnd)
        return EXCEPTION_CONTINUE_SEARCH;
    for (int i = 0; i < kSeen; ++i)
        if (g_seen[i].load() == rip)
            return EXCEPTION_CONTINUE_SEARCH;
    if (g_busy.exchange(1) != 0) // one entry at a time; a fault while writing one is skipped
        return EXCEPTION_CONTINUE_SEARCH;
    const int index = g_entries.fetch_add(1);
    g_seen[index % kSeen].store(rip);

    char line[1024];
    char module[64] = "?";
    uintptr_t base = 0;
    ModuleOf(rip, module, sizeof(module), &base);
    SYSTEMTIME t;
    GetLocalTime(&t);
    const uintptr_t accessed = r->NumberParameters >= 2 ? static_cast<uintptr_t>(r->ExceptionInformation[1]) : 0;
    const char* how = r->NumberParameters >= 1 ? (r->ExceptionInformation[0] == 0 ? "read" : r->ExceptionInformation[0] == 1 ? "write" : "execute") : "";
    snprintf(line, sizeof(line),
             "\n%02d:%02d:%02d.%03d thread %lu: exception 0x%08lX at %s+0x%IX (%p), %s %p  [%s]\n"
             "  rax %016llX rbx %016llX rcx %016llX rdx %016llX\n"
             "  rsi %016llX rdi %016llX rbp %016llX rsp %016llX\n"
             "  r8  %016llX r9  %016llX r10 %016llX r11 %016llX\n"
             "  r12 %016llX r13 %016llX r14 %016llX r15 %016llX\n",
             t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId(), r->ExceptionCode, module, rip - base,
             reinterpret_cast<void*>(rip), how, reinterpret_cast<void*>(accessed), g_note, c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi,
             c->Rdi, c->Rbp, c->Rsp, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15);
    Write(line);
    // Return addresses: stack slots pointing into a loaded module's code.
    std::string stack = "  stack:";
    int found = 0;
    const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(c->Rsp);
    for (int i = 0; i < 512 && found < 24; ++i)
    {
        uintptr_t v = 0;
        if (IsBadReadPtr(sp + i, sizeof(uintptr_t)))
            break;
        v = sp[i];
        char m[64];
        uintptr_t b = 0;
        if (v > 0x10000 && ModuleOf(v, m, sizeof(m), &b) && (_stricmp(m, "GRB.exe") == 0 || _stricmp(m, "dxgi.dll") == 0))
        {
            char item[96];
            snprintf(item, sizeof(item), " %s+0x%IX", m, v - b);
            stack += item;
            ++found;
        }
    }
    stack += "\n";
    Write(stack.c_str());
    g_busy.store(0);
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void Install()
{
    std::string path = ModuleFolder() + "bpvr_crash.log";
    g_file = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    AddVectoredExceptionHandler(1, Handler);
    BPVR_LOG("fault logger on: %s", path.c_str());
}

void SetNote(const char* note)
{
    strncpy_s(g_note, sizeof(g_note), note, _TRUNCATE);
}

} // namespace bpvr::crashlog
