#pragma once
// One log file next to the DLL (the game folder): bpvr.log, timestamped, any thread.

#include <string>

namespace bpvr {

void Log(const char* fmt, ...);
// Folder of this DLL, with a trailing backslash.
const std::string& ModuleFolder();

} // namespace bpvr

#define BPVR_LOG(...) ::bpvr::Log(__VA_ARGS__)
