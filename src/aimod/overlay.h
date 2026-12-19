#pragma once
// GRB AI Tuner in-game menu, the drawing side (flat screen): the menu bitmap drawn over the game's back buffer at
// IDXGISwapChain::Present with the mod's own two tiny shaders, the pipeline state saved and put back around it.
//
// How Present is reached (no game code is touched): a throwaway D3D11 device + swap chain on a hidden window gives the
// swap chain class's function table (in dxgi.dll's read-only data, or a d3d11 / dxgi wrapper's); its Present entry is
// pointed at ours, which calls the previous entry. That coexists with Breakpoint VR (dxgi.dll proxy), which hooks the
// Present function's code itself (MinHook) -- whichever comes first, both run: the table entry leads to our function,
// ours calls the previous entry, i.e. the function the VR mod hooked; and if the VR mod reads the table after us it hooks
// our function, whose trampoline then runs us. With a dxgi.dll proxy in the game folder the UI thread waits for its
// Present hook to be in place before changing the table (the proxy's hook in a known state, never a race on the same
// bytes).

#include <windows.h>

#include <cstdint>
#include <string>

namespace bpai::overlay {

// UI thread. Creates the throwaway swap chain and remembers its table; false (with a note) if d3d11 isn't usable.
bool Prepare(std::string* note);
// UI thread: the Present function the table points at now is hooked by someone (a jump at its start).
bool PresentCodeHooked();
// UI thread: points the table's Present entry at ours (after Prepare). note: what was done, for the log.
bool Install(std::string* note);
bool Installed();
// Puts the table entry back if it is still ours and waits (briefly) for a Present in flight to leave our code.
void Uninstall();

// Frame hand-off. bgrx: top-down rows of B, G, R, x (GDI's DIB); placed at (x, y) in a client area of clientW x clientH
// pixels (the render thread maps that onto the back buffer, whatever its size).
void ShowMenu(const uint8_t* bgrx, int w, int h, int x, int y, int clientW, int clientH);
void HideMenu();
// The pointer (an arrow, hot spot at its tip) at client pixel (x, y), size in client pixels.
void SetPointer(bool show, float x, float y, float size);
// Nothing is drawn while on (SteamVR runs in the game: the SteamVR tab is the menu there).
void SetSuppressed(bool on);

// What Present saw.
HWND Window();              // the swap chain's output window (nullptr before the first Present through us)
ULONGLONG LastPresent();    // GetTickCount64 of the last Present through us (0 = none yet)
ULONGLONG LastDrawn();      // ... of the last frame the menu was drawn into
void BackBufferSize(int* w, int* h);
std::string Note();         // one line for the Options page

} // namespace bpai::overlay
