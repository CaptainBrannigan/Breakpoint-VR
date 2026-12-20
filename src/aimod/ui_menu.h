#pragma once
// GRB AI Tuner menu: the model and the GDI renderer shared by the in-game overlay (flat screen) and the SteamVR dashboard
// tab. Immediate mode: every Draw lays the page out again from the engine's current state (through ui::Source) and
// records the clickable items; input is given in DESIGN units (the 1200 x 760 layout, whatever the canvas scale).
//
// Pages: Main (master switch, status, group sliders, Write AI configs, Reset all), Behaviour (2026-12-20: plain-language rows in
// named profiles, squad clusters), Teammates and Enemies (the section's
// sliders, then its records with their named values as direct controls), All fields (any record, any field: pick, set
// a value, Apply / Clear), Changes (every single value and its state) and Options (hotkey, menu size, controller,
// input blocking, SteamVR tab, log detail). Every setting in bpai_settings.ini is reachable from here.
//
// Not thread-safe: one Menu per thread (the overlay's UI thread and the SteamVR tab's thread each own one).

#include "ui_canvas.h"
#include "ui_source.h"

#include <memory>
#include <string>

namespace bpai::ui {

enum class Host
{
    Flat, // the in-game overlay: a close button, typed values, the hotkey capture
    Vr,   // the SteamVR dashboard tab: laser pointer only
};

// Lines the host shows on the Options page.
struct HostStatus
{
    std::string overlay; // the in-game menu
    std::string input;   // mouse / keyboard / controller
    std::string vr;      // the SteamVR tab
};

// Keyboard / controller navigation.
enum class Nav
{
    Up,
    Down,
    Left,
    Right,
    BigLeft,
    BigRight,
    Activate,
    Back,
    PrevPage,
    NextPage,
    Reset,
    PageUp,
    PageDown,
};

class Menu
{
public:
    static constexpr float kWidth = 1200.0f, kHeight = 760.0f;

    Menu(Source& source, Host host);
    ~Menu();
    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;

    // The whole menu into the canvas (sized kWidth x kHeight times its scale).
    void Draw(Canvas& canvas);

    // Pointer input, design units. A press acts at once (as the VR mod's dashboard does); sliders and scroll bars drag.
    void MouseMove(float x, float y);
    void MouseDown(float x, float y);
    void MouseUp(float x, float y);
    void MouseLeave();
    void Wheel(float notches, float x, float y); // + = up
    void Scroll(float amount);                   // controller stick: design units, + = up (the focused list)

    // Keyboard (WM_KEYDOWN incl. repeats; mods: 1 Ctrl, 2 Shift, 4 Alt) and typed text (WM_CHAR).
    void Key(unsigned vk, unsigned mods);
    void Char(wchar_t ch);
    void Navigate(Nav nav);

    bool NeedsRedraw();        // something changed (input, the engine's data) or the 500 ms refresh is due
    void Invalidate();
    bool TakeCloseRequest();   // the close button, Esc or the controller's B (flat menu)
    bool TextActive() const;   // a value is being typed: keys belong to the menu, not the hotkey
    bool Dragging() const;     // a slider or scroll bar is held (the host keeps the menu's size until it is let go)
    bool CapturingHotkey() const;
    void SetHostStatus(const HostStatus& status);
    void OnOpened();
    void OnClosed();
    // A short help line for the item under the pointer / with the focus (shown in the footer; also for tests).
    std::string HoverHelp() const;
    int PageIndex() const;     // 0 Main, 1 Behaviour, 2 Teammates, 3 Enemies, 4 All fields, 5 Changes, 6 Options
    // A line in the footer for a few seconds (e.g. the profile the next-profile key switched to).
    void Notify(const std::string& text);
    void SetPage(int page);

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace bpai::ui
