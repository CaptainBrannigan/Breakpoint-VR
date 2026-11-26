#pragma once
// Fault logger: a vectored exception handler (a Windows API, not a hook) that writes access violations and other
// fatal-looking exceptions outside this DLL to bpvr_crash.log -- module + offset, the address accessed, the registers,
// and the GRB.exe return addresses found on the stack. The game's own crash reports are encrypted.
// Handled exceptions are logged too (they look the same at this point), so it only writes the first few per location.

namespace bpvr::crashlog {

void Install();
// Context for the next entries (e.g. "stereo on"), any thread.
void SetNote(const char* note);

} // namespace bpvr::crashlog
