#pragma once
// One log file next to the DLL (the game folder): bpvr.log, timestamped, any thread.
// LOG LEVEL (settings::kLogLevel, dashboard "Log level"): a line is written only when its level is at or below the
// setting, and the macros test the level before formatting anything, so a quiet level costs one compare.
//   BPVR_ERROR  - 0: something failed (a hook, SteamVR, an engine call); written with "ERROR: "
//   BPVR_LOG    - 1: events (stereo on / off, menus, settings changed, what was found) -- the default
//   BPVR_DETAIL - 2: periodic stats (every few seconds) and search internals, for investigating

#include <string>

namespace bpvr {

enum class LogLevel : int
{
    Error = 0,
    Event = 1,
    Detail = 2,
};

bool LogEnabled(LogLevel level);
void Log(LogLevel level, const char* fmt, ...);
// The crash logger's flush (crashlog.cpp, inside its exception handler): bpvr.log's queued lines written out now. No
// allocation; never waits on its own thread, at most ~100 ms on another.
void LogFlushForCrash();
// Folder of this DLL, with a trailing backslash.
const std::string& ModuleFolder();

} // namespace bpvr

#define BPVR_LOG_AT(level, ...)                                                                                        \
    do                                                                                                                 \
    {                                                                                                                  \
        if (::bpvr::LogEnabled(level))                                                                                 \
            ::bpvr::Log(level, __VA_ARGS__);                                                                           \
    } while (0)
#define BPVR_ERROR(...) BPVR_LOG_AT(::bpvr::LogLevel::Error, __VA_ARGS__)
#define BPVR_LOG(...) BPVR_LOG_AT(::bpvr::LogLevel::Event, __VA_ARGS__)
#define BPVR_DETAIL(...) BPVR_LOG_AT(::bpvr::LogLevel::Detail, __VA_ARGS__)
