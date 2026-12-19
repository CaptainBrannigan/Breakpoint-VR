// Offline preview + checks of the GRB AI Tuner menu (no game needed): a fake ui::Source with the real catalogue's record
// names and made-up fields, every page drawn into a canvas and saved as build\tests\preview_*.bmp (build_tests.ps1 turns
// them into PNGs), and clicks / keys / controller navigation driven through the menu with their effects checked.
// Build + run: src\aimod\tests\build_tests.ps1

#include "../catalogue.h"
#include "../ui_menu.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace bpai;

namespace {

int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (cond)                                                                                                      \
            ++g_pass;                                                                                                  \
        else                                                                                                           \
        {                                                                                                              \
            ++g_fail;                                                                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                     \
        }                                                                                                              \
    } while (0)

struct FakeScale
{
    const char* key;
    const char* label;
    const char* section;
    double value, lo, hi;
};

class Fake final : public ui::Source
{
public:
    bool enabled = false;
    uint64_t change = 1;
    std::string hotkey = "Ctrl+F10";
    int logLevel = 1;
    bool vrTab = true, gamepad = false, block = true;
    double menuScale = 1.0;
    std::vector<api::OverrideInfo> overrides;
    std::vector<FakeScale> scales = {
        {"TeammateDetectionSpeed", "Teammate detection speed", "Teammates", 1.0, 0.25, 4.0},
        {"TeammateTargetingRange", "Teammate targeting range", "Teammates", 1.0, 0.25, 4.0},
        {"TeammateTeleportDistance", "Teammate catch-up distance (experimental)", "Teammates", 1.5, 0.25, 4.0},
        {"EnemyDetectionSpeed", "Enemy detection speed", "Enemies", 1.0, 0.25, 4.0},
        {"EnemyCloseDetectionRange", "Enemy close detection range (experimental)", "Enemies", 1.0, 0.25, 4.0},
        {"EnemyAimTime", "Enemy aim time (experimental)", "Enemies", 0.6, 0.1, 4.0},
    };
    int dumps = 0, resets = 0, getFields = 0;

    const char* Version() override { return "0.3.0"; }
    api::State GetState() override { return api::State::Ready; }
    std::string StatusText() override
    {
        return std::string(enabled ? "ON" : "OFF (nothing changed)") + " | 1675 of 2153 records found | " +
               std::to_string(overrides.size()) + " override(s), 2 scale(s) set | 4 value(s) changed";
    }
    uint64_t ChangeCounter() override { return change; }
    bool Enabled() override { return enabled; }
    void SetEnabled(bool on) override
    {
        enabled = on;
        if (on)
            safeNote.clear();
        ++change;
    }
    std::string safeNote;
    std::string SafeStartNote() override { return safeNote; }
    int SectionCount() override { return 5; }
    const char* SectionName(int i) override
    {
        static const char* const n[] = {"Teammates", "Enemies", "Drones and vehicles", "Animals", "Other"};
        return i >= 0 && i < 5 ? n[i] : "";
    }
    int RecordCount() override { return catalogue::Count(); }
    bool GetRecord(int index, api::RecordInfo* out) override
    {
        if (index < 0 || index >= catalogue::Count())
            return false;
        const catalogue::Row& row = catalogue::At(index);
        api::RecordInfo r;
        r.index = index;
        r.id = row.id;
        r.classHash = row.classHash;
        r.className = catalogue::HashLabel(row.classHash);
        r.name = row.name;
        r.section = row.section;
        r.group = row.group;
        r.found = index % 5 != 3;
        r.address = r.found ? 0x1000 + index * 0x100 : 0;
        r.teammateUsers = row.staticTeamUsers;
        r.otherUsers = row.staticOtherUsers;
        r.shared = r.teammateUsers > 0 && r.otherUsers > 0;
        for (const api::OverrideInfo& o : overrides)
            r.overrides += o.id == row.id ? 1 : 0;
        *out = r;
        return true;
    }
    int FindRecord(uint64_t id) override { return catalogue::Find(id); }
    bool GetFields(uint64_t id, std::vector<api::FieldInfo>* out, std::string* error) override
    {
        ++getFields;
        out->clear();
        const int rec = catalogue::Find(id);
        if (rec < 0 || rec % 5 == 3)
        {
            if (error)
                *error = "not found in the game's memory (not loaded yet?)";
            return false;
        }
        auto add = [&](const char* path, const char* label, uint8_t kind, bool value, bool editable, double v, int depth = 0) {
            api::FieldInfo f;
            f.path = path;
            f.label = label;
            f.kind = kind;
            f.kindName = kind == 0 ? "bool" : kind == 0x0A ? "float" : kind == 6 ? "i32" : kind == 0x17 ? "fixed array" : "struct";
            f.isValue = value;
            f.editable = editable;
            f.depth = depth;
            f.value = v;
            f.offset = 0x20 + static_cast<uint32_t>(out->size()) * 4;
            char b[32];
            snprintf(b, sizeof(b), kind == 0 ? (v != 0 ? "true" : "false") : "%g", v);
            f.text = value ? b : (kind == 0x17 ? "7 element(s)" : "struct");
            for (const api::OverrideInfo& o : overrides)
                if (o.id == id && o.path == path)
                {
                    f.hasOverride = true;
                    f.overrideValue = o.value;
                    if (enabled)
                    {
                        f.changed = true;
                        f.original = v;
                        f.value = o.value;
                        snprintf(b, sizeof(b), "%g", o.value);
                        f.text = b;
                    }
                }
            out->push_back(f);
        };
        add("0CCD405F", "TeleportDistance", 0x0A, true, true, 15.0);
        add("8B8E8A9C", "MaxTargetingRange", 0x0A, true, true, 80.0);
        add("9BA5A978", "CanRevive", 0, true, true, 1.0);
        add("89898599", "ReviveDistance", 0x0A, true, true, 2.5);
        add("E817ECA5", "SuspiciousThreshold", 0x17, false, false, 0.0);
        for (int i = 0; i < 7; ++i)
        {
            char p[32], l[48];
            snprintf(p, sizeof(p), "E817ECA5[%d]", i);
            snprintf(l, sizeof(l), "SuspiciousThreshold[%d]", i);
            add(p, l, 0x0A, true, true, 50.0, 1);
        }
        add("1234ABCD", "1234ABCD", 0x0A, true, true, 0.37);
        add("55AA55AA", "55AA55AA", 6, true, true, 3.0);
        add("0BADF00D", "0BADF00D", 0x1C, false, false, 0.0);
        out->back().text = "-> DBCoverSearch_Safe_Teammate";
        add("17676886", "m_fDistance", 0x0A, true, false, 4.0);
        out->back().note = "set through a setter (read-only)";
        return true;
    }
    bool SetOverride(uint64_t id, const std::string& path, double value, std::string* error) override
    {
        if (!std::isfinite(value))
        {
            if (error)
                *error = "not a number";
            return false;
        }
        for (api::OverrideInfo& o : overrides)
            if (o.id == id && o.path == path)
            {
                o.value = value;
                ++change;
                return true;
            }
        api::OverrideInfo o;
        o.id = id;
        o.path = path;
        o.label = catalogue::PathLabel(path);
        const int rec = catalogue::Find(id);
        o.recordName = rec >= 0 ? catalogue::At(rec).name : "?";
        o.value = value;
        o.applied = enabled;
        o.state = enabled ? "applied" : "master switch off";
        overrides.push_back(o);
        ++change;
        return true;
    }
    bool ClearOverride(uint64_t id, const std::string& path) override
    {
        for (size_t i = 0; i < overrides.size(); ++i)
            if (overrides[i].id == id && overrides[i].path == path)
            {
                overrides.erase(overrides.begin() + static_cast<long>(i));
                ++change;
                return true;
            }
        return false;
    }
    void ClearAllOverrides() override
    {
        overrides.clear();
        ++change;
    }
    std::vector<api::OverrideInfo> GetOverrides() override { return overrides; }
    int ScaleCount() override { return static_cast<int>(scales.size()); }
    bool GetScale(int index, api::ScaleInfo* out) override
    {
        if (index < 0 || index >= ScaleCount())
            return false;
        const FakeScale& s = scales[index];
        api::ScaleInfo i;
        i.key = s.key;
        i.label = s.label;
        i.section = s.section;
        i.help = "Divides the seconds the detection gauge takes to fill (the fill-time curves' y values): 2 = half the time.";
        i.value = s.value;
        i.minValue = s.lo;
        i.maxValue = s.hi;
        i.step = 0.05;
        i.targets = 3;
        i.note = strstr(s.key, "DetectionSpeed") ? "4 curve(s) of 3 config(s), 1 shared skipped" : "3 record(s), 1 shared with the other side skipped";
        *out = i;
        return true;
    }
    bool SetScale(const char* key, double value) override
    {
        for (FakeScale& s : scales)
            if (strcmp(s.key, key) == 0)
            {
                s.value = std::max(s.lo, std::min(s.hi, value));
                ++change;
                return true;
            }
        return false;
    }
    void ResetAll() override
    {
        ++resets;
        overrides.clear();
        for (FakeScale& s : scales)
            s.value = 1.0;
        ++change;
    }
    void RequestDump() override { ++dumps; }
    std::string DumpNote() override { return dumps ? "written (2153 records, 3.1 MB)" : "not written yet"; }
    std::string Hotkey() override { return hotkey; }
    bool SetHotkey(const std::string& text) override
    {
        hotkey = text;
        ++change;
        return true;
    }
    int LogLevel() override { return logLevel; }
    void SetLogLevel(int level) override { logLevel = level; }
    bool VrTab() override { return vrTab; }
    void SetVrTab(bool on) override { vrTab = on; }
    double MenuScale() override { return menuScale; }
    void SetMenuScale(double s) override { menuScale = s; }
    bool MenuGamepad() override { return gamepad; }
    void SetMenuGamepad(bool on) override { gamepad = on; }
    bool BlockGameInput() override { return block; }
    void SetBlockGameInput(bool on) override { block = on; }
    std::string NameOfHash(uint32_t hash) override { return catalogue::HashLabel(hash); }
};

bool SaveBmp(const ui::Canvas& c, const std::string& path)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0 || !f)
        return false;
    const int w = c.Width(), h = c.Height();
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = -h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + static_cast<DWORD>(w) * h * 4;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    fwrite(c.Bits(), static_cast<size_t>(w) * h * 4, 1, f);
    fclose(f);
    return true;
}

std::string g_out;

void Snap(ui::Menu& menu, ui::Canvas& canvas, const char* name)
{
    menu.Draw(canvas);
    SaveBmp(canvas, g_out + "preview_" + name + ".bmp");
}

// Finds the design-unit point of the first pixel row whose text matches nothing -- not available; the tests click known
// layout positions instead (they follow ui_menu.cpp's constants: tabs at y 72-106, content from y 112).

} // namespace

int main(int argc, char** argv)
{
    g_out = argc > 1 ? argv[1] : ".\\";
    if (!g_out.empty() && g_out.back() != '\\')
        g_out += '\\';
    Fake src;
    ui::Canvas canvas;
    CHECK(canvas.Resize(1200, 760, 1.0f));
    ui::Menu menu(src, ui::Host::Flat);
    ui::HostStatus hs;
    hs.overlay = "In-game menu: ready (DirectX 11 frames seen, 1920 x 1080).";
    hs.input = "Input: game window subclassed; DirectInput mouse and keyboard watched (blocked while the menu is open).";
    hs.vr = "SteamVR tab: SteamVR is not running in this game.";
    menu.SetHostStatus(hs);
    menu.OnOpened();

    // Main page
    Snap(menu, canvas, "main");
    CHECK(menu.PageIndex() == 0);
    // The master switch button (title bar, right of centre).
    menu.MouseDown(1000, 22);
    menu.MouseUp(1000, 22);
    CHECK(src.enabled);
    menu.MouseDown(1000, 22);
    CHECK(!src.enabled);
    // Keyboard: Down from the clicked master button goes through the tabs to the master switch row; Enter toggles it.
    menu.Draw(canvas);
    for (int i = 0; i < 12 && menu.HoverHelp().find("Master switch. Off (the default)") != 0; ++i)
    {
        menu.Key(VK_DOWN, 0);
        menu.Draw(canvas);
    }
    CHECK(menu.HoverHelp().find("Master switch. Off (the default)") == 0);
    menu.Key(VK_RETURN, 0);
    CHECK(src.enabled);
    src.SetEnabled(false);
    // Down to the first slider and Right: the teammate detection speed goes up a step.
    menu.Draw(canvas);
    menu.Key(VK_DOWN, 0);
    menu.Draw(canvas);
    const double before = src.scales[0].value;
    menu.Key(VK_RIGHT, 0);
    CHECK(std::fabs(src.scales[0].value - (before + 0.05)) < 1e-9);
    menu.Key(VK_DELETE, 0); // reset on the focused slider
    CHECK(std::fabs(src.scales[0].value - 1.0) < 1e-9);
    Snap(menu, canvas, "main_focus");
    // Hover help shows in the footer.
    menu.MouseMove(1000, 22);
    CHECK(menu.HoverHelp().find("Master switch") != std::string::npos);

    // Tabs: click "Teammates" (second tab).
    menu.MouseDown(120, 88);
    CHECK(menu.PageIndex() == 1);
    Snap(menu, canvas, "teammates");
    // Ctrl+Tab -> Enemies, the digit 6 -> Options, 4 -> All fields.
    menu.Key(VK_TAB, 1);
    CHECK(menu.PageIndex() == 2);
    Snap(menu, canvas, "enemies");
    menu.Key('6', 0);
    CHECK(menu.PageIndex() == 5);
    Snap(menu, canvas, "options");

    // Teammates: open a record (Follow group is open by default) and press "+" on its first field via the keyboard.
    menu.SetPage(1);
    menu.Draw(canvas);
    int got = src.getFields;
    // Walk the focus down until a record row of the Follow group is focused, open it with Right.
    bool opened = false;
    for (int i = 0; i < 40 && !opened; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
        if (menu.HoverHelp().find("DBAIFollowConfig_Teammate") == 0)
        {
            menu.Navigate(ui::Nav::Right);
            menu.Draw(canvas);
            opened = src.getFields > got;
        }
    }
    CHECK(opened);
    Snap(menu, canvas, "teammates_open");
    menu.Navigate(ui::Nav::Down); // first named field: TeleportDistance
    menu.Draw(canvas);
    CHECK(menu.HoverHelp().find("TeleportDistance") != std::string::npos);
    menu.Navigate(ui::Nav::Right);
    CHECK(src.overrides.size() == 1 && src.overrides[0].path == "0CCD405F" && std::fabs(src.overrides[0].value - 15.5) < 1e-9); // step 0.5 (5% of 15, rounded to 1-2-5)
    menu.Draw(canvas);
    menu.Navigate(ui::Nav::BigRight);
    CHECK(src.overrides.size() == 1 && std::fabs(src.overrides[0].value - 17.5) < 1e-9); // big step 2
    menu.Draw(canvas);
    Snap(menu, canvas, "teammates_set");
    menu.Navigate(ui::Nav::Reset);
    CHECK(src.overrides.empty());

    // All fields: pick the section, a group, a record and a field with the mouse; type a value; Enter applies it.
    menu.SetPage(3);
    Snap(menu, canvas, "all_empty");
    // Left list: the first group header is at the top of the left pane (y 150..178).
    menu.MouseDown(100, 163);
    menu.Draw(canvas);
    menu.MouseDown(100, 191); // its first record
    menu.Draw(canvas);
    menu.MouseDown(500, 162); // the first field row (TeleportDistance)
    menu.Draw(canvas);
    Snap(menu, canvas, "all_field");
    // The "New value" box: find it by keyboard focus instead of coordinates.
    bool typed = false;
    for (int i = 0; i < 80 && !typed; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
        if (menu.HoverHelp().find("type a number") != std::string::npos)
        {
            menu.Navigate(ui::Nav::Activate);
            typed = menu.TextActive();
        }
    }
    CHECK(typed);
    for (const char* p = "12,5"; *p; ++p)
        menu.Char(static_cast<wchar_t>(*p));
    menu.Draw(canvas);
    Snap(menu, canvas, "all_typing");
    menu.Key(VK_RETURN, 0);
    CHECK(!menu.TextActive());
    CHECK(src.overrides.size() == 1 && std::fabs(src.overrides[0].value - 12.5) < 1e-9);
    // A typed text that is not a number: a click elsewhere ends the typing (as a click on Set does first), and Set then
    // sets nothing (it used to set the previous value and hide the error).
    menu.Draw(canvas);
    menu.Navigate(ui::Nav::Activate); // (the focus is still on the box: type again)
    CHECK(menu.TextActive());
    for (const char* p = "1e-"; *p; ++p)
        menu.Char(static_cast<wchar_t>(*p));
    menu.Draw(canvas);
    menu.MouseDown(1100, 700); // (an empty spot in the editor)
    menu.MouseUp(1100, 700);
    CHECK(!menu.TextActive());
    menu.Draw(canvas);
    Snap(menu, canvas, "all_bad_text");
    bool setFocused = false;
    for (int i = 0; i < 20 && !setFocused; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
        setFocused = menu.HoverHelp().find("Sets this value as a single value") == 0;
    }
    CHECK(setFocused);
    menu.Navigate(ui::Nav::Activate);
    CHECK(src.overrides.size() == 1 && std::fabs(src.overrides[0].value - 12.5) < 1e-9);
    // A step button picks a new value: Set works again.
    for (int i = 0; i < 20 && menu.HoverHelp().find("Sets the new value: +") != 0; ++i)
    {
        menu.Navigate(ui::Nav::Up);
        menu.Draw(canvas);
    }
    CHECK(menu.HoverHelp().find("Sets the new value: +") == 0);
    menu.Navigate(ui::Nav::Activate);
    menu.Draw(canvas);
    for (int i = 0; i < 20 && menu.HoverHelp().find("Sets this value as a single value") != 0; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
    }
    menu.Navigate(ui::Nav::Activate);
    CHECK(src.overrides.size() == 1 && src.overrides[0].value > 12.5);
    src.SetEnabled(true);
    menu.Draw(canvas);
    Snap(menu, canvas, "all_applied");

    // Changes page lists it; Delete clears it.
    menu.SetPage(4);
    Snap(menu, canvas, "changes");
    menu.Draw(canvas);
    bool cleared = false;
    for (int i = 0; i < 10 && !cleared; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
        if (menu.HoverHelp().find("Delete: clear") != std::string::npos)
        {
            menu.Navigate(ui::Nav::Reset);
            cleared = src.overrides.empty();
        }
    }
    CHECK(cleared);

    // Main: Reset all needs two clicks.
    menu.SetPage(0);
    menu.Draw(canvas);
    bool resetFocused = false;
    for (int i = 0; i < 30 && !resetFocused; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
        resetFocused = menu.HoverHelp().find("Clears every group slider") == 0;
    }
    CHECK(resetFocused);
    menu.Navigate(ui::Nav::Activate);
    CHECK(src.resets == 0);
    menu.Draw(canvas);
    Snap(menu, canvas, "main_confirm");
    menu.Navigate(ui::Nav::Activate);
    CHECK(src.resets == 1);

    // Options: hotkey capture takes the next key with its modifiers.
    menu.SetPage(5);
    menu.Draw(canvas);
    bool capturing = false;
    for (int i = 0; i < 20 && !capturing; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
        if (menu.HoverHelp().find("The key that opens") == 0)
        {
            menu.Navigate(ui::Nav::Right); // next preset
            CHECK(src.hotkey == "Ctrl+F11");
            menu.Draw(canvas);
        }
        if (menu.HoverHelp().find("The key that opens") == 0 && !capturing)
        {
            // the "Set by key press" button follows the choice row
            menu.Navigate(ui::Nav::Down);
            menu.Draw(canvas);
            menu.Navigate(ui::Nav::Activate);
            capturing = menu.CapturingHotkey();
        }
    }
    CHECK(capturing);
    menu.Key(VK_CONTROL, 1); // a modifier alone is ignored
    CHECK(menu.CapturingHotkey());
    menu.Key(VK_F7, 1 | 2);
    CHECK(!menu.CapturingHotkey());
    CHECK(src.hotkey == "Ctrl+Shift+F7");

    // Esc asks the flat menu to close.
    menu.Key(VK_ESCAPE, 0);
    CHECK(menu.TakeCloseRequest());
    CHECK(!menu.TakeCloseRequest());

    // Scrolling: the Enemies page with every group open is longer than the pane; the wheel moves it.
    menu.SetPage(2);
    menu.Draw(canvas);
    for (int i = 0; i < 40; ++i)
    {
        menu.Navigate(ui::Nav::Down);
        menu.Draw(canvas);
        menu.Navigate(ui::Nav::Right); // opens groups as it goes
        menu.Draw(canvas);
    }
    Snap(menu, canvas, "enemies_scrolled");
    menu.Wheel(-3, 600, 400);
    menu.Draw(canvas);

    // The VR host at its own scale (1.5): no close button, its own canvas size.
    ui::Canvas vrCanvas;
    CHECK(vrCanvas.Resize(1800, 1140, 1.5f));
    ui::Menu vr(src, ui::Host::Vr);
    vr.SetHostStatus(hs);
    vr.Draw(vrCanvas);
    SaveBmp(vrCanvas, g_out + "preview_vr_main.bmp");
    vr.SetPage(3);
    vr.Draw(vrCanvas);
    vr.MouseDown(100, 163 * 1.0f);
    vr.Draw(vrCanvas);
    vr.MouseDown(100, 191);
    vr.Draw(vrCanvas);
    vr.MouseDown(500, 162);
    vr.Draw(vrCanvas);
    SaveBmp(vrCanvas, g_out + "preview_vr_all.bmp");
    vr.Key(VK_ESCAPE, 0);
    CHECK(vr.TakeCloseRequest()); // (the VR host ignores it)
    // The tab's own on / off switch can't be used from the tab (it would take away the menu it is shown in); the
    // in-game menu has it.
    auto reachesTabSwitch = [&](ui::Menu& m, ui::Canvas& c) {
        m.SetPage(5);
        m.Draw(c);
        bool seen = false;
        for (int i = 0; i < 30 && !seen; ++i)
        {
            m.Navigate(ui::Nav::Down);
            m.Draw(c);
            seen = m.HoverHelp().find("Adds this menu as its own tab") == 0;
        }
        return seen;
    };
    CHECK(!reachesTabSwitch(vr, vrCanvas));
    SaveBmp(vrCanvas, g_out + "preview_vr_options.bmp");
    CHECK(reachesTabSwitch(menu, canvas));
    // A safe start shows on the Main page; turning the switch on clears it.
    src.safeNote = "Safe start: the last session ended while AI Tuner values were in the game, without the game window closing normally "
                   "(a crash?), so the master switch is OFF for now. Your values are kept: turn it on when you are ready, or clear the "
                   "value you suspect first (Changes page).";
    src.SetEnabled(false);
    menu.SetPage(0);
    menu.Draw(canvas);
    menu.Wheel(40, 600, 400); // (to the top)
    Snap(menu, canvas, "main_safe_start");
    src.SetEnabled(true);
    CHECK(src.SafeStartNote().empty());

    printf("ui preview: %d passed, %d failed; images in %s\n", g_pass, g_fail, g_out.c_str());
    return g_fail ? 1 : 0;
}
