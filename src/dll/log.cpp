#include "log.h"

#include "settings.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace bpvr {

const std::string& ModuleFolder()
{
    static const std::string folder = [] {
        HMODULE self = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&ModuleFolder), &self);
        char path[MAX_PATH] = {};
        GetModuleFileNameA(self, path, MAX_PATH);
        std::string p = path;
        size_t slash = p.find_last_of("\\/");
        return slash == std::string::npos ? std::string() : p.substr(0, slash + 1);
    }();
    return folder;
}

bool LogEnabled(LogLevel level)
{
    return static_cast<int>(level) <= settings::kLogLevel;
}

// LOG WRITER THREAD (2026-12-15, review SL-6; last session 49,991 lines in 64 min, 37,393 from the game thread, peaks of
// 4,054 a minute in the ADS traces). Every line did its fprintf + fflush (a WriteFile) under one global mutex shared by
// the game, render, animation and VR threads, so a line could block the game thread or a pose worker behind another
// thread's write -- worst in the moments being traced, or with a slow disk / antivirus filter. Now a line is formatted on
// the calling thread and copied into a 1 MB in-memory ring (a short lock, no I/O); a writer thread writes the ring out
// every 150 ms (sooner when it is a quarter full). The order of the lines is kept (one drain at a time, under the file
// lock). Bounded: a line that finds the ring full writes the ring out on its own thread first (it waits instead of being
// lost). On disk at once: ERROR lines (written out by the thread that logs them), and the crash logger's flush
// (LogFlushForCrash, crashlog.cpp, before each fault entry: never waits for its own thread, never allocates). At exit the
// static below writes out what is left.
// PREVIOUS SESSION'S LOG (the review's note with it): bpvr.log is opened anew at every launch, so the log of a session
// that crashed was lost at the next start -- it is kept as bpvr_prev.log now (bpvr_crash.log keeps its own history).
namespace {

constexpr unsigned long long kRingBytes = 1ull << 20;
char g_ring[kRingBytes];
unsigned long long g_head = 0, g_tail = 0; // bytes ever put in / taken out (under g_queueLock)
SRWLOCK g_queueLock = SRWLOCK_INIT;        // the ring: held only to copy a line in or a chunk out
SRWLOCK g_fileLock = SRWLOCK_INIT;         // the file: held for a whole drain, so lines reach it in order
std::atomic<DWORD> g_queueOwner{0}, g_fileOwner{0}; // (the crash flush never waits for a lock its own thread holds)
HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_wake = nullptr;
std::atomic<bool> g_ready{false};
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
char g_chunk[64 * 1024]; // (under g_fileLock)

// wait = false (the crash / exit path): at most ~100 ms for another thread to let go, never for this thread.
bool LockFor(SRWLOCK* lock, std::atomic<DWORD>& owner, bool wait)
{
    const DWORD self = GetCurrentThreadId();
    if (wait)
        AcquireSRWLockExclusive(lock);
    else
    {
        if (owner.load(std::memory_order_relaxed) == self)
            return false;
        for (int tries = 0; !TryAcquireSRWLockExclusive(lock); ++tries)
        {
            if (tries >= 100)
                return false;
            Sleep(1);
        }
    }
    owner.store(self, std::memory_order_relaxed);
    return true;
}

void UnlockFor(SRWLOCK* lock, std::atomic<DWORD>& owner)
{
    owner.store(0, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(lock);
}

// Everything queued to the file, in order. False if the locks couldn't be had (wait = false only).
bool Drain(bool wait)
{
    if (!LockFor(&g_fileLock, g_fileOwner, wait))
        return false;
    bool all = true;
    for (;;)
    {
        if (!LockFor(&g_queueLock, g_queueOwner, wait))
        {
            all = false;
            break;
        }
        const unsigned long long avail = g_head - g_tail;
        const size_t n = static_cast<size_t>(avail < sizeof(g_chunk) ? avail : sizeof(g_chunk));
        const size_t at = static_cast<size_t>(g_tail % kRingBytes);
        const size_t first = n < kRingBytes - at ? n : static_cast<size_t>(kRingBytes - at);
        memcpy(g_chunk, g_ring + at, first);
        memcpy(g_chunk + first, g_ring, n - first);
        g_tail += n;
        UnlockFor(&g_queueLock, g_queueOwner);
        if (!n)
            break;
        if (g_file != INVALID_HANDLE_VALUE)
        {
            DWORD written = 0;
            WriteFile(g_file, g_chunk, static_cast<DWORD>(n), &written, nullptr);
        }
    }
    UnlockFor(&g_fileLock, g_fileOwner);
    return all;
}

DWORD WINAPI WriterThread(void*)
{
    for (;;)
    {
        WaitForSingleObject(g_wake, 150);
        Drain(true);
    }
}

BOOL CALLBACK OpenLog(PINIT_ONCE, PVOID, PVOID*)
{
    const std::string path = ModuleFolder() + "bpvr.log";
    // (PREVIOUS SESSION'S LOG: only in the game itself -- another process that loads this DLL, a launcher, must not push
    // the crashed session's log out.)
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* name = strrchr(exe, '\\');
    // (2026-12-15 review: only a log that looks like a real session -- 256 KB or more, or one whose session left a crash
    // entry in bpvr_crash.log (read here, before crashlog::Install empties it) -- becomes bpvr_prev.log; a quick relaunch's
    // start-up stub would otherwise push the crashed session's log out. Any other small one is simply overwritten.)
    WIN32_FILE_ATTRIBUTE_DATA fa = {}, ca = {};
    const bool crashed = GetFileAttributesExA((ModuleFolder() + "bpvr_crash.log").c_str(), GetFileExInfoStandard, &ca) &&
                         (ca.nFileSizeHigh != 0 || ca.nFileSizeLow != 0);
    const bool realSession = GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa) &&
                             (fa.nFileSizeHigh != 0 || fa.nFileSizeLow >= 256u * 1024u || crashed);
    // (VULKAN HOST, feature/vulkan 2026-12-30: GRB_vulkan.exe is the game itself too -- the mod entered as dinput8.dll there. One
    // bpvr.log for both: whichever exe runs next keeps the last session as bpvr_prev.log. A copy that isn't the active one -- the
    // dxgi.dll copy the Vulkan build's GPU survey loads, the dinput8.dll copy GRB.exe imports, a launcher's -- never logs at all
    // (dllmain.cpp's role switch), so it never gets here.)
    const char* exeName = name ? name + 1 : exe;
    if (realSession && (_stricmp(exeName, "GRB.exe") == 0 || _stricmp(exeName, "GRB_vulkan.exe") == 0))
        MoveFileExA(path.c_str(), (ModuleFolder() + "bpvr_prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    g_file = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    // (Without the writer -- no event, no thread -- the lines still reach the file: a full ring writes itself out.)
    if (g_file != INVALID_HANDLE_VALUE && g_wake)
        if (HANDLE thread = CreateThread(nullptr, 0, WriterThread, nullptr, 0, nullptr))
            CloseHandle(thread);
    g_ready.store(true);
    return TRUE;
}

void Append(const char* text, size_t len)
{
    for (;;)
    {
        LockFor(&g_queueLock, g_queueOwner, true);
        const unsigned long long used = g_head - g_tail;
        if (used + len <= kRingBytes)
        {
            const size_t at = static_cast<size_t>(g_head % kRingBytes);
            const size_t first = len < kRingBytes - at ? len : static_cast<size_t>(kRingBytes - at);
            memcpy(g_ring + at, text, first);
            memcpy(g_ring, text + first, len - first);
            g_head += len;
            UnlockFor(&g_queueLock, g_queueOwner);
            if (used + len > kRingBytes / 4 && g_wake)
                SetEvent(g_wake); // (a quarter full: the writer goes now)
            return;
        }
        UnlockFor(&g_queueLock, g_queueOwner);
        Drain(true); // (full: written out on this thread, then the line goes in -- never lost)
    }
}

struct FlushAtExit
{
    ~FlushAtExit()
    {
        if (g_ready.load())
            Drain(false);
    }
} g_flushAtExit;

} // namespace

void Log(LogLevel level, const char* fmt, ...)
{
    InitOnceExecuteOnce(&g_once, OpenLog, nullptr, nullptr);
    char text[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);

    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[2048 + 64];
    int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [%5lu] %s%s\r\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                     GetCurrentThreadId(), level == LogLevel::Error ? "ERROR: " : "", text);
    if (n <= 0)
        return;
    if (n >= static_cast<int>(sizeof(line)))
    {
        n = static_cast<int>(sizeof(line)) - 1;
        line[n - 2] = '\r';
        line[n - 1] = '\n';
    }
    Append(line, static_cast<size_t>(n));
    if (level == LogLevel::Error)
        Drain(true); // (an ERROR line is on disk before Log returns)
}

// The crash logger's flush (crashlog.cpp, inside its exception handler): what is queued, now. No allocation; gives up
// rather than wait on a lock this thread holds or another thread keeps for more than ~100 ms.
void LogFlushForCrash()
{
    if (g_ready.load())
        Drain(false);
}

} // namespace bpvr
