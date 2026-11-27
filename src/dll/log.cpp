#include "log.h"

#include "settings.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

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

void Log(LogLevel level, const char* fmt, ...)
{
    static std::mutex mutex;
    static FILE* file = nullptr;
    char line[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);

    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard<std::mutex> lock(mutex);
    if (!file)
    {
        std::string path = ModuleFolder() + "bpvr.log";
        file = _fsopen(path.c_str(), "w", _SH_DENYWR);
        if (!file)
            return;
    }
    fprintf(file, "%02d:%02d:%02d.%03d [%5lu] %s%s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            GetCurrentThreadId(), level == LogLevel::Error ? "ERROR: " : "", line);
    fflush(file);
}

} // namespace bpvr
