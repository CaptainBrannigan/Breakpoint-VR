#pragma once
// bpai_settings.ini (next to the game exe): the AI Tuner's own settings file. The mod rewrites it on every change made
// from its menu (in-game overlay / SteamVR tab); every value in it is reachable from that menu.
//   [General]   Enabled (master switch, 0 by default: nothing is written to the game while 0), Hotkey, LogLevel, VrTab,
//               MenuScale (size of the in-game menu), MenuGamepad (controller navigation of the in-game menu),
//               BlockGameInput (the game gets no mouse / keyboard while the in-game menu is open)
//   [Scales]    one line per group scale (1 = the game's own values); at load the engine matches the keys in any case
//               and keeps the values inside the sliders' ranges (NormalizeScales)
//   [Overrides] <record id>:<field path>=<value>   e.g. 0x000001BC67BF6D98:0CCD405F=20

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace bpai::settings {

constexpr double kMenuScaleMin = 0.5, kMenuScaleMax = 2.0;

struct Override
{
    uint64_t id = 0;
    std::string path;
    double value = 0.0;
};

struct Data
{
    bool enabled = false;
    std::string hotkey = "Ctrl+F10"; // opens the in-game menu (flat screen)
    int logLevel = 1;
    bool vrTab = true;               // add the "AI Tuner" tab to the SteamVR dashboard while SteamVR runs
    double menuScale = 1.0;          // in-game menu size (kMenuScaleMin..kMenuScaleMax; 1 = 1200x760 at 1080p)
    bool menuGamepad = false;        // in-game menu: navigate with a controller too (the game still sees the controller)
    bool blockGameInput = true;      // in-game menu: the game gets no mouse / keyboard input while the menu is open
    std::map<std::string, double> scales;
    std::vector<Override> overrides;
};

std::string Path();
// Reads the file over the defaults (a missing file = the defaults). note: a line for the log.
Data Load(std::string* note);

// The [Scales] lines as the engine knows them: each key matched to a known scale whatever its case (and stored under
// that scale's own spelling), its value kept inside the scale's range (the menu's limits), unknown keys and values of
// 1 dropped. notes: one line per change (for the log).
struct ScaleLimit
{
    const char* key;
    double minValue, maxValue;
};
void NormalizeScales(Data* data, const std::vector<ScaleLimit>& limits, std::vector<std::string>* notes);
// Rewrites the file (atomically: a temp file then a rename). label(id, path) gives the comment for an override line.
bool Save(const Data& data, const std::function<std::string(uint64_t, const std::string&)>& label);

// Hotkeys: "F10", "Ctrl+F10", "Ctrl+Shift+Insert", "0x7A"... mods: 1 Ctrl, 2 Shift, 4 Alt.
bool ParseHotkey(const std::string& text, unsigned* vk, unsigned* mods);
std::string FormatHotkey(unsigned vk, unsigned mods);

} // namespace bpai::settings
