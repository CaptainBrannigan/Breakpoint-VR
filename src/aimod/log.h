#pragma once
// GRB AI Tuner log: bpai.log next to the game exe (the previous session's is kept as bpai_prev.log). Any thread; one
// short lock per line. Capped at kLogCapBytes: past it only a final note is written, so a long session can't fill the
// disk. Levels: 0 errors, 1 events (the default: found / missing records, applied old -> new, restores), 2 detail.

#include <string>

namespace bpai {

enum class LogLevel : int
{
    Error = 0,
    Event = 1,
    Detail = 2,
};

constexpr unsigned long long kLogCapBytes = 8ull << 20;

// The level in effect (settings "LogLevel"); a line above it is skipped before it is formatted.
extern int g_logLevel;

void Log(LogLevel level, const char* fmt, ...);
// The folder of the game exe (where bpai.log / bpai_settings.ini / bpai_configs.txt live), with a trailing backslash.
const std::string& GameFolder();

} // namespace bpai

#define BPAI_LOG_AT(level, ...)                                                                                        \
    do                                                                                                                 \
    {                                                                                                                  \
        if (static_cast<int>(level) <= ::bpai::g_logLevel)                                                             \
            ::bpai::Log(level, __VA_ARGS__);                                                                           \
    } while (0)
#define BPAI_ERROR(...) BPAI_LOG_AT(::bpai::LogLevel::Error, __VA_ARGS__)
#define BPAI_LOG(...) BPAI_LOG_AT(::bpai::LogLevel::Event, __VA_ARGS__)
#define BPAI_DETAIL(...) BPAI_LOG_AT(::bpai::LogLevel::Detail, __VA_ARGS__)
