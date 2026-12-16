#include "crashlog.h"

#include "log.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace bpvr::crashlog {
namespace {

HANDLE g_file = INVALID_HANDLE_VALUE;
std::atomic<int> g_entries{0};
std::atomic<long> g_busy{0};
char g_note[256] = "";
constexpr int kMaxEntries = 40;
// Module ranges, taken at Install: this DLL and GRB.exe (the handler and its stack scan never ask the loader for them).
uintptr_t g_selfBase = 0, g_selfEnd = 0, g_gameBase = 0, g_gameEnd = 0;
thread_local int tl_inHandler = 0; // (a fault inside the handler itself -- its own probing -- is never handled again)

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

// (2026-12-15, review SL-2: the wide calls into stack buffers -- GetModuleFileNameA converts through a heap buffer, and the
// handler must not touch the heap: a write into freed memory, the usual end of a use-after-free, can leave it corrupt or
// its lock held.)
bool ModuleOf(uintptr_t address, char* name, size_t size, uintptr_t* base)
{
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &module) || !module)
        return false;
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* file = path;
    for (DWORD i = 0; i < n && i < MAX_PATH; ++i)
        if (path[i] == L'\\' || path[i] == L'/')
            file = path + i + 1;
    size_t k = 0;
    for (; size && file[k] && k + 1 < size; ++k)
        name[k] = file[k] < 0x80 ? static_cast<char>(file[k]) : '?';
    if (size)
        name[k] = 0;
    *base = reinterpret_cast<uintptr_t>(module);
    return true;
}

void ImageRange(HMODULE module, uintptr_t* base, uintptr_t* end)
{
    if (!module)
        return;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<uintptr_t>(module) + dos->e_lfanew);
    *base = reinterpret_cast<uintptr_t>(module);
    *end = *base + nt->OptionalHeader.SizeOfImage;
}

void TakeRanges()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&TakeRanges), &self);
    ImageRange(self, &g_selfBase, &g_selfEnd);
    ImageRange(GetModuleHandleW(nullptr), &g_gameBase, &g_gameEnd);
}

// SELF-GUARDED FAULTS (2026-12-15, review SL-2). The handler skipped EVERY fault whose address was in this DLL, to pass
// over the ones its guarded reads take on purpose (ReadBytes / WriteBytes, the Guarded* engine calls, the shader byte
// compares: __try / __except (EXCEPTION_EXECUTE_HANDLER) in game.cpp, stereo.cpp, nvg.cpp, postfx.cpp, taa.cpp, hooks.cpp)
// -- so a real fault in mod code (FrameUpdate and all the game.cpp frame code, the D3D and XInput detours: none guarded)
// killed the game with bpvr_crash.log empty. A vectored handler runs before any __except, so it can't ask whether one
// will catch the fault; instead the fault is unwound here the way the dispatcher will (RtlLookupFunctionEntry +
// RtlVirtualUnwind, a copy of the context), frame by frame while the frames are this DLL's: a frame whose function has
// an exception handler with a C scope table (the __try ranges: begin, end, filter, the __except's target) covering its
// address -- the fault's, or the return address above it -- is one of our guarded regions: skipped, as before. Every
// other fault in this DLL is logged with its dxgi.dll offset. The table is checked strictly (a C++ handler's data starts
// with an RVA, never a count up to 64; every range inside the image), so a frame with a C++ handler is never taken for
// a guard; anything unclear is logged rather than skipped.
struct ScopeRecord
{
    ULONG begin, end, handler, target;
};

bool ScopeCovers(const void* data, DWORD64 imageBase, DWORD64 pc)
{
    const uintptr_t imageSize = g_selfEnd - g_selfBase;
    const ULONG count = *static_cast<const ULONG*>(data);
    if (count == 0 || count > 64)
        return false;
    const ScopeRecord* r = reinterpret_cast<const ScopeRecord*>(static_cast<const ULONG*>(data) + 1);
    const ULONG rva = static_cast<ULONG>(pc - imageBase);
    bool covered = false;
    for (ULONG i = 0; i < count; ++i)
    {
        if (r[i].begin >= r[i].end || r[i].end > imageSize || r[i].target >= imageSize || r[i].handler == 0 ||
            (r[i].handler != 1 && r[i].handler >= imageSize))
            return false; // (not a C scope table)
        if (rva >= r[i].begin && rva < r[i].end && r[i].target != 0) // (target 0: a __finally, which catches nothing)
            covered = true;
    }
    return covered;
}

bool CaughtBySelfGuard(const CONTEXT* fault)
{
    CONTEXT ctx;
    memcpy(&ctx, fault, sizeof(ctx));
    for (int depth = 0; depth < 16; ++depth)
    {
        const DWORD64 pc = ctx.Rip;
        if (pc < g_selfBase || pc >= g_selfEnd)
            return false; // (out of this DLL: whatever catches it there isn't one of our guards)
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &imageBase, nullptr);
        if (!fn)
        {
            ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp); // (a leaf function: the return address on top)
            ctx.Rsp += 8;
            continue;
        }
        void* data = nullptr;
        DWORD64 frame = 0;
        const PEXCEPTION_ROUTINE handler = RtlVirtualUnwind(UNW_FLAG_EHANDLER, imageBase, pc, fn, &ctx, &data, &frame, nullptr);
        if (handler && data && ScopeCovers(data, imageBase, pc))
            return true;
    }
    return false;
}

bool CaughtBySelfGuardSafe(const CONTEXT* fault) // (no C++ objects: __try)
{
    __try
    {
        return CaughtBySelfGuard(fault);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false; // (the walk itself faulted: logged rather than skipped)
    }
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
    if (!IsFatalLooking(r->ExceptionCode) || tl_inHandler)
        return EXCEPTION_CONTINUE_SEARCH;
    // (2026-12-15 review) bpvr.log's queued lines are written for every fatal-looking fault that isn't one of our own guarded
    // reads -- also one at an address already logged, or past the entry cap, which may be the one that kills the process.
    // At most once a second: a fault another module catches can repeat every frame, and each flush may wait up to ~100 ms
    // for the writer thread's file lock on the faulting thread.
    static std::atomic<unsigned long long> lastFlush{0};
    const auto flushForCrash = [] {
        const unsigned long long now = GetTickCount64();
        unsigned long long last = lastFlush.load();
        if (now - last >= 1000 && lastFlush.compare_exchange_strong(last, now))
            LogFlushForCrash();
    };
    struct InHandler
    {
        InHandler() { ++tl_inHandler; }
        ~InHandler() { --tl_inHandler; }
    } inHandler;
    const CONTEXT* c = info->ContextRecord;
    const uintptr_t rip = static_cast<uintptr_t>(c->Rip);

    // This DLL's own guarded reads fault on purpose (SELF-GUARDED FAULTS, above); its other faults are logged.
    if (!g_selfBase)
        TakeRanges();
    const bool selfCode = rip >= g_selfBase && rip < g_selfEnd;
    if (selfCode && (r->ExceptionCode == EXCEPTION_STACK_OVERFLOW || CaughtBySelfGuardSafe(c))) // (no stack left to walk with)
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_entries.load() >= kMaxEntries)
    {
        flushForCrash();
        return EXCEPTION_CONTINUE_SEARCH;
    }
    for (int i = 0; i < kSeen; ++i)
        if (g_seen[i].load() == rip)
        {
            flushForCrash();
            return EXCEPTION_CONTINUE_SEARCH;
        }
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
             "\n%02d:%02d:%02d.%03d thread %lu: exception 0x%08lX at %s+0x%IX (%p)%s, %s %p  [%s]\n"
             "  rax %016llX rbx %016llX rcx %016llX rdx %016llX\n"
             "  rsi %016llX rdi %016llX rbp %016llX rsp %016llX\n"
             "  r8  %016llX r9  %016llX r10 %016llX r11 %016llX\n"
             "  r12 %016llX r13 %016llX r14 %016llX r15 %016llX\n",
             t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId(), r->ExceptionCode, module, rip - base,
             reinterpret_cast<void*>(rip), selfCode ? " -- THE MOD'S OWN CODE (not one of its guarded reads)" : "", how, reinterpret_cast<void*>(accessed), g_note, c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi,
             c->Rdi, c->Rbp, c->Rsp, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15);
    Write(line);
    // OBJECTS (2026-12-14, a crash in the game's UI teardown with a float where a pointer should be): the first 0x40 bytes
    // at rbx and rcx (what game code is usually working on), a GRB.exe vtable named -- so a repeat shows what the object
    // was and whether its memory had been freed and reused.
    auto dumpAt = [&](const char* name, uintptr_t p) {
        if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || IsBadReadPtr(reinterpret_cast<const void*>(p), 0x40))
            return;
        const uint64_t* q = reinterpret_cast<const uint64_t*>(p);
        char vt[48] = "";
        char m[64];
        uintptr_t b = 0;
        if (q[0] > 0x10000 && ModuleOf(static_cast<uintptr_t>(q[0]), m, sizeof(m), &b))
            snprintf(vt, sizeof(vt), " (first = %s+0x%IX)", m, static_cast<uintptr_t>(q[0]) - b);
        char l[400];
        snprintf(l, sizeof(l), "  [%s] %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX%s\n", name, q[0], q[1], q[2], q[3],
                 q[4], q[5], q[6], q[7], vt);
        Write(l);
    };
    dumpAt("rbx", static_cast<uintptr_t>(c->Rbx));
    if (c->Rcx != c->Rbx)
        dumpAt("rcx", static_cast<uintptr_t>(c->Rcx));
    // Return addresses: stack slots pointing into GRB.exe or this DLL (dxgi.dll). (2026-12-15, review SL-2: built in a fixed
    // buffer, not a std::string on the heap; the two images' ranges from Install instead of a loader call per slot -- which
    // also leaves out the system's own dxgi.dll, whose offsets were printed under the same name as this DLL's.)
    char stack[24 * 28 + 16];
    size_t used = static_cast<size_t>(snprintf(stack, sizeof(stack), "  stack:"));
    int found = 0;
    const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(c->Rsp);
    for (int i = 0; i < 512 && found < 24; ++i)
    {
        if (IsBadReadPtr(sp + i, sizeof(uintptr_t)))
            break;
        const uintptr_t v = sp[i];
        const bool game = v >= g_gameBase && v < g_gameEnd, self = v >= g_selfBase && v < g_selfEnd;
        if ((game || self) && used + 1 < sizeof(stack))
        {
            const int n = snprintf(stack + used, sizeof(stack) - used, " %s+0x%IX", game ? "GRB.exe" : "dxgi.dll", v - (game ? g_gameBase : g_selfBase));
            if (n > 0)
                used = std::min(sizeof(stack) - 1, used + static_cast<size_t>(n));
            ++found;
        }
    }
    snprintf(stack + std::min(used, sizeof(stack) - 2), 2, "\n");
    Write(stack);
    g_busy.store(0);
    LogFlushForCrash(); // (LOG WRITER THREAD: bpvr.log's lines up to this fault on disk too)
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void Install()
{
    std::string path = ModuleFolder() + "bpvr_crash.log";
    // CRASH HISTORY (2026-12-14): the last session's entries are added to bpvr_crash_history.log (newest last) before the
    // file starts over, so a crash that repeats across sessions can be compared.
    {
        HANDLE in = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (in != INVALID_HANDLE_VALUE)
        {
            LARGE_INTEGER size{};
            FILETIME written{};
            if (GetFileSizeEx(in, &size) && size.QuadPart > 0 && size.QuadPart < (4 << 20) && GetFileTime(in, nullptr, nullptr, &written))
            {
                std::string text(static_cast<size_t>(size.QuadPart), '\0');
                DWORD got = 0;
                if (ReadFile(in, &text[0], static_cast<DWORD>(text.size()), &got, nullptr) && got)
                {
                    text.resize(got);
                    FILETIME local{};
                    SYSTEMTIME st{};
                    FileTimeToLocalFileTime(&written, &local);
                    FileTimeToSystemTime(&local, &st);
                    char head[96];
                    snprintf(head, sizeof(head), "\n===== session that ended %04d-%02d-%02d %02d:%02d:%02d =====", st.wYear, st.wMonth, st.wDay,
                             st.wHour, st.wMinute, st.wSecond);
                    const std::string hist = ModuleFolder() + "bpvr_crash_history.log";
                    HANDLE out = CreateFileA(hist.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (out != INVALID_HANDLE_VALUE)
                    {
                        DWORD w = 0;
                        WriteFile(out, head, static_cast<DWORD>(strlen(head)), &w, nullptr);
                        WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &w, nullptr);
                        CloseHandle(out);
                    }
                }
            }
            CloseHandle(in);
        }
    }
    g_file = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    TakeRanges(); // (SELF-GUARDED FAULTS: this DLL's and GRB.exe's ranges, before the handler can run)
    AddVectoredExceptionHandler(1, Handler);
    BPVR_LOG("fault logger on: %s", path.c_str());
}

void SetNote(const char* note)
{
    strncpy_s(g_note, sizeof(g_note), note, _TRUNCATE);
}

} // namespace bpvr::crashlog
