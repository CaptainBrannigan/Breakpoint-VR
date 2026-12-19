#pragma once
// GRB AI Tuner in-game menu, the input side (flat screen). Three sources, each turned into menu events:
//  - the game window's WndProc, subclassed (SetWindowLongPtr): keys, typed text, the mouse in window coordinates, and
//    raw mouse input (WM_INPUT). The hotkey's key-down is always the menu's; while the menu is open (and "block" is on)
//    keyboard and mouse messages don't reach the game (key releases still do, so no key stays held in the game).
//  - DirectInput 8 (the game reads the mouse through it): the GetDeviceState / GetDeviceData entries of dinput8.dll's
//    device function tables (both the ANSI and the wide one) point at ours, which call the originals first. While the
//    menu is open the mouse's movement, wheel and buttons drive the menu's pointer and the game gets none of them (only
//    releases); the keyboard's presses are kept from the game too. The hotkey is also seen there. Windows' own DLL, never
//    GRB.exe; the original entries go back on Uninstall when still ours.
//  - XInput controller navigation is polled by the UI thread itself (ui.cpp).
// Events are queued for the UI thread, which is woken through the event given to Init.

#include <windows.h>

#include <string>
#include <vector>

namespace bpai::input {

enum class Source
{
    Window,      // window messages (WM_MOUSEMOVE, WM_LBUTTONDOWN, WM_KEYDOWN ...)
    DirectInput, // the game's DirectInput devices
    Raw,         // WM_INPUT
};

struct Event
{
    enum class Type
    {
        MouseAbs, // x, y: client pixels
        MouseRel, // x, y: mouse counts
        Button,   // button 0 left, 1 right, 2 middle; down
        Wheel,    // wheel: notches, + = away from you (up)
        Key,      // vk, mods (1 Ctrl, 2 Shift, 4 Alt); key-down incl. repeats
        Char,     // ch (typed text)
        Hotkey,   // the menu hotkey was pressed
    } type = Type::Key;
    Source source = Source::Window;
    float x = 0.0f, y = 0.0f, wheel = 0.0f;
    int button = 0;
    bool down = false;
    unsigned vk = 0, mods = 0;
    wchar_t ch = 0;
};

void Init(HANDLE wake);
bool Subclass(HWND hwnd, std::string* note);
HWND Subclassed();
bool InstallDirectInput(std::string* note);
void Uninstall();

// Menu open and shown: events are collected; block: they are kept from the game.
void SetCapture(bool capture, bool block);
// The hotkey (mods: 1 Ctrl, 2 Shift, 4 Alt); enabled false: not watched (SteamVR active, the hotkey being set).
void SetHotkey(unsigned vk, unsigned mods, bool enabled);
void Drain(std::vector<Event>* out);
std::string Note();

} // namespace bpai::input
