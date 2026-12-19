#pragma once
// GRB AI Tuner user interface: the in-game overlay's thread (flat screen: hotkey, the game window's input, the controller,
// the menu drawn into a bitmap and handed to the Present hook) and the SteamVR tab's thread (vr_tab.h). Started by the
// engine thread once the settings are loaded, only inside GRB.exe.

#include "ui_menu.h"

namespace bpai::ui {

void Start();
void Stop(); // closes the menu, gives the game its input back, removes the tab and the hooks (when still ours)
// The status lines the Options page shows (in-game menu, input, SteamVR tab), kept up to date by the overlay's thread.
HostStatus CurrentStatus();

} // namespace bpai::ui
