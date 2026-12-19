#include "log.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace bpai {

int g_logLevel = 1;

const std::string& GameFolder()
{
    static const std::string folder = [] {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        std::string p = path;
        const size_t slash = p.find_last_of("\\/");
        return slash == std::string::npos ? std::string() : p.substr(0, slash + 1);
    }();
    return folder;
}

namespace {

SRWLOCK g_lock = SRWLOCK_INIT;
HANDLE g_file = INVALID_HANDLE_VALUE;
bool g_opened = false;
unsigned long long g_written = 0;
bool g_capped = false;

void OpenOnce()
{
    if (g_opened)
        return;
    g_opened = true;
    const std::string path = GameFolder() + "bpai.log";
    // The previous session's log is kept (a crashed session's log would otherwise be lost at the next start).
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow))
        MoveFileExA(path.c_str(), (GameFolder() + "bpai_prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    g_file = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void WriteRaw(const char* text, size_t n)
{
    if (g_file == INVALID_HANDLE_VALUE)
        return;
    DWORD done = 0;
    WriteFile(g_file, text, static_cast<DWORD>(n), &done, nullptr);
    g_written += done;
}

} // namespace

void Log(LogLevel level, const char* fmt, ...)
{
    char line[2048];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u %s", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                     level == LogLevel::Error ? "ERROR: " : "");
    if (n < 0)
        n = 0;
    va_list args;
    va_start(args, fmt);
    int m = vsnprintf(line + n, sizeof(line) - n - 2, fmt, args);
    va_end(args);
    if (m < 0)
        m = 0;
    size_t len = strnlen(line, sizeof(line) - 2);
    line[len++] = '\r';
    line[len++] = '\n';

    AcquireSRWLockExclusive(&g_lock);
    OpenOnce();
    if (!g_capped)
    {
        if (g_written + len > kLogCapBytes)
        {
            static const char kNote[] = "(bpai.log reached its size cap: no more lines this session)\r\n";
            WriteRaw(kNote, sizeof(kNote) - 1);
            g_capped = true;
        }
        else
            WriteRaw(line, len);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

} // namespace bpai
