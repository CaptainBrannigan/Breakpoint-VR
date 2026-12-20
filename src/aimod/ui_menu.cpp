#include "ui_menu.h"

#include "settings.h" // hotkey text <-> key

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

namespace bpai::ui {

namespace {

// The VR mod's dashboard palette.
const COLORREF kBackground = RGB(22, 24, 28), kRowA = RGB(30, 33, 38), kRowB = RGB(36, 39, 45), kText = RGB(230, 232, 236),
               kDim = RGB(150, 156, 166), kButton = RGB(58, 63, 72), kHover = RGB(80, 118, 170), kOn = RGB(46, 125, 72),
               kAccent = RGB(214, 170, 72), kThumb = RGB(96, 104, 118), kDanger = RGB(150, 64, 54), kGood = RGB(120, 200, 140),
               kBad = RGB(235, 120, 100), kSelected = RGB(52, 74, 104), kDisabled = RGB(40, 43, 49), kTitleBar = RGB(28, 31, 36);

enum Page
{
    kMain,
    kBehaviour, // (2026-12-20) the plain-language rows and profiles
    kTeam,
    kEnemy,
    kAll,
    kChanges,
    kOptions,
    kPageCount,
};
const char* const kPageNames[kPageCount] = {"Main", "Behaviour", "Teammates", "Enemies", "All fields", "Changes", "Options"};

enum PaneId
{
    kPaneMain,
    kPaneBehaviour,
    kPaneTeam,
    kPaneEnemy,
    kPaneAllRecords,
    kPaneAllFields,
    kPaneAllEditor,
    kPaneChanges,
    kPaneOptions,
    kPaneCount,
};

constexpr float kW = Menu::kWidth, kH = Menu::kHeight;
constexpr float kMargin = 16.0f;
constexpr float kTitleBottom = 44.0f, kStatusBottom = 68.0f, kTabsTop = 72.0f, kTabsBottom = 106.0f;
constexpr float kContentTop = 112.0f, kContentBottom = 722.0f, kFooterTop = 728.0f, kFooterBottom = 756.0f;
constexpr float kRowH = 30.0f, kHeaderH = 36.0f, kSliderH = 54.0f, kListRowH = 26.0f;
constexpr float kBarW = 12.0f, kBarGap = 8.0f, kScrollStep = 90.0f;
constexpr ULONGLONG kRefreshMs = 500;

// (not offered: Alt+F10 = GeForce Experience's instant replay save, Home = ReShade's menu, F9 = Fox7's plugin loader, Shift+Tab =
// Steam's overlay, Shift+F2 = Ubisoft Connect's; any other key can still be set by key press or in bpai_settings.ini)
const char* const kHotkeyPresets[] = {"Ctrl+F10", "Ctrl+F11", "Ctrl+F9", "Ctrl+F8", "Ctrl+F7", "Ctrl+F6", "Ctrl+Shift+F10", "F10",
                                      "F8", "Insert", "End", "Ctrl+Insert", "Ctrl+End", "Ctrl+Backquote"};
constexpr int kHotkeyPresetCount = static_cast<int>(sizeof(kHotkeyPresets) / sizeof(kHotkeyPresets[0]));
const char* const kLogLevels[] = {"Errors only", "Normal (events)", "Everything (detail)"};
// Teammate groups open when the page is first shown.
const char* const kOpenTeamGroups[] = {"Follow", "Orders", "Detection", "Detection curves", "Target", "Revive", "Sync shot"};

std::string Fmt(const char* fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof(b), fmt, a);
    va_end(a);
    return b;
}

// A number as the menu shows it: integers without decimals, else up to 6 significant digits.
std::string Num(double v)
{
    if (!std::isfinite(v))
        return "?";
    if (v == std::floor(v) && std::fabs(v) < 1e15)
        return Fmt("%.0f", v);
    return Fmt("%.6g", v);
}

double Clean(double v) { return strtod(Fmt("%.6g", v).c_str(), nullptr); }

std::string Hex16(uint64_t v) { return Fmt("%016llX", static_cast<unsigned long long>(v)); }

// 1, 2 or 5 times a power of ten, at most x.
double NiceStep(double x)
{
    if (!(x > 0.0) || !std::isfinite(x))
        return 0.0;
    const double e = std::floor(std::log10(x));
    const double p = std::pow(10.0, e);
    const double f = x / p;
    return (f < 2.0 ? 1.0 : f < 5.0 ? 2.0 : 5.0) * p;
}

bool IsIntKind(uint8_t kind) { return (kind >= 1 && kind <= 9) || kind == 0x19; }

// Step sizes for a value whose game value is base.
void Steps(uint8_t kind, double base, double* small, double* big)
{
    const double b = std::fabs(base);
    if (IsIntKind(kind))
    {
        *small = 1.0;
        *big = b > 0.0 ? std::max(2.0, NiceStep(b * 0.25)) : 10.0;
        return;
    }
    *small = b > 0.0 ? std::max(0.001, NiceStep(b * 0.05)) : 0.1;
    *big = b > 0.0 ? std::max(*small * 2.0, NiceStep(b * 0.25)) : 1.0;
}

struct Item
{
    std::string id;
    RectF rect;   // where it is drawn
    RectF hit;    // cut to its pane (empty: scrolled out of view)
    int pane = -1;
    float contentTop = 0.0f, contentBottom = 0.0f; // in the pane's content (to scroll it into view)
    bool focusable = true;
    bool textBox = false;
    std::string help;
    std::function<void()> activate;
    std::function<void(int)> adjust; // -1 / +1, big steps -2 / +2
    std::function<void(float)> drag; // slider: 0..1 along bar
    RectF bar;
    std::function<void()> reset;
    bool Live() const { return hit.W() > 0.0f && hit.H() > 0.0f; }
};

struct Pane
{
    RectF area;
    float offset = 0.0f, content = 0.0f;
    bool bar = false;
    RectF track, thumb;
    bool scrolls = true;
};

struct Flow
{
    int pane;
    float x, w, y; // y: in the pane's content
};

struct FieldCache
{
    std::vector<api::FieldInfo> rows;
    std::string error;
    bool ok = false;
    ULONGLONG tick = 0, used = 0;
    uint64_t change = 0;
};

struct GroupList
{
    std::string name;
    std::vector<int> recs; // indices into the record cache
};

} // namespace

struct Menu::Impl
{
    Source& src;
    Host host;
    int page = kMain;
    Pane panes[kPaneCount];
    std::vector<int> livePanes;
    std::vector<Item> items;
    std::string hover, focus;
    bool showFocus = false;
    float mouseX = -1.0f, mouseY = -1.0f;
    bool mouseIn = false;
    int dragPane = -1;
    float dragStartY = 0.0f, dragStartOffset = 0.0f;
    std::string dragSlider;
    bool dirty = true;
    ULONGLONG lastDraw = 0;
    uint64_t lastChange = 0;
    bool closeRequest = false;
    HostStatus status;
    std::string message;
    COLORREF messageColor = kText;
    ULONGLONG messageUntil = 0;
    std::string confirmId;
    ULONGLONG confirmUntil = 0;
    bool capture = false; // hotkey capture
    bool captureProfile = false; // (2026-12-20) the capture is for the Behaviour tab's next-profile key
    // (2026-12-20) the typed text is a profile's new name (flat menu), not a number
    bool textName = false;
    std::string renaming;
    // records (all of them, refreshed now and then)
    std::vector<api::RecordInfo> records;
    ULONGLONG recordsTick = 0;
    uint64_t recordsChange = 0;
    std::map<uint64_t, FieldCache> fields;
    std::map<std::string, bool> expanded;
    std::unordered_map<std::string, bool> namedCache;
    bool showMissing[kPageCount] = {};
    // All fields
    int allSection = 0;
    uint64_t allRecord = 0;
    std::string allPath;
    double pending = 0.0;
    std::string pendingFor;
    bool textActive = false;
    bool textError = false; // the typed text was not a number (Set does nothing until a new value is typed or picked)
    std::string text;
    // this draw
    Canvas* c = nullptr;
    bool focusDrawn = false;
    // An action ran since the last draw: the items (and the values their actions captured) are out of date. The next
    // input event lays the page out again first (on the canvas of the last draw), so two quick clicks never act on the
    // same old value.
    bool stale = false;
    Canvas* lastCanvas = nullptr;
    Menu* owner = nullptr;

    Impl(Source& s, Host h) : src(s), host(h)
    {
        panes[kPaneAllEditor].scrolls = false;
    }

    // ---- small helpers ----
    void Message(const std::string& text, COLORREF color)
    {
        message = text;
        messageColor = color;
        messageUntil = GetTickCount64() + 5000;
        dirty = true;
    }

    bool Confirm(const std::string& id)
    {
        const ULONGLONG now = GetTickCount64();
        if (confirmId == id && now < confirmUntil)
        {
            confirmId.clear();
            return true;
        }
        confirmId = id;
        confirmUntil = now + 4000;
        dirty = true;
        return false;
    }
    bool Confirming(const std::string& id) const { return confirmId == id && GetTickCount64() < confirmUntil; }

    bool IsOpen(const std::string& key, bool def) const
    {
        auto it = expanded.find(key);
        return it == expanded.end() ? def : it->second;
    }
    void Toggle(const std::string& key, bool def)
    {
        expanded[key] = !IsOpen(key, def);
        dirty = true;
    }

    // All of a path's hashes have names.
    bool Named(const std::string& path)
    {
        auto it = namedCache.find(path);
        if (it != namedCache.end())
            return it->second;
        bool named = true;
        for (size_t i = 0; i + 8 <= path.size() && named; ++i)
        {
            if (i != 0 && path[i - 1] != '.')
                continue;
            const uint32_t h = static_cast<uint32_t>(strtoul(path.substr(i, 8).c_str(), nullptr, 16));
            const std::string label = src.NameOfHash(h);
            named = _stricmp(label.c_str(), path.substr(i, 8).c_str()) != 0;
        }
        namedCache[path] = named;
        return named;
    }

    void RefreshRecords(bool force)
    {
        const ULONGLONG now = GetTickCount64();
        const uint64_t change = src.ChangeCounter();
        if (!force && !records.empty() && now - recordsTick < 3000 && (change == recordsChange || now - recordsTick < 700))
            return;
        const int n = src.RecordCount();
        records.resize(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
            if (!src.GetRecord(i, &records[i]))
                records[i] = api::RecordInfo{};
        recordsTick = now;
        recordsChange = change;
    }

    const api::RecordInfo* Record(uint64_t id) const
    {
        const int i = src.FindRecord(id);
        return i >= 0 && i < static_cast<int>(records.size()) ? &records[i] : nullptr;
    }

    FieldCache& Fields(uint64_t id)
    {
        const ULONGLONG now = GetTickCount64();
        const uint64_t change = src.ChangeCounter();
        FieldCache& f = fields[id];
        f.used = now;
        if (f.tick == 0 || now - f.tick > 1500 || (f.change != change && now - f.tick > 300))
        {
            f.error.clear();
            f.ok = src.GetFields(id, &f.rows, &f.error);
            if (!f.ok)
                f.rows.clear();
            f.tick = now;
            f.change = change;
        }
        return f;
    }

    void ForgetFields(uint64_t id)
    {
        auto it = fields.find(id);
        if (it != fields.end())
            it->second.tick = 0;
        dirty = true;
    }

    void PruneFields()
    {
        const ULONGLONG now = GetTickCount64();
        for (auto it = fields.begin(); it != fields.end();)
            it = now - it->second.used > 30000 ? fields.erase(it) : std::next(it);
    }

    std::vector<GroupList> Groups(const char* section, bool includeMissing) const
    {
        std::vector<GroupList> out;
        std::map<std::string, size_t> at;
        for (int i = 0; i < static_cast<int>(records.size()); ++i)
        {
            const api::RecordInfo& r = records[i];
            if (!r.section || strcmp(r.section, section) != 0 || (!includeMissing && !r.found))
                continue;
            auto it = at.find(r.group);
            if (it == at.end())
            {
                it = at.emplace(r.group, out.size()).first;
                out.push_back(GroupList{r.group, {}});
            }
            out[it->second].recs.push_back(i);
        }
        return out;
    }

    // ---- layout ----
    RectF RowRect(const Flow& f, float h) const
    {
        const Pane& p = panes[f.pane];
        const float top = p.area.t + f.y - p.offset;
        return RectF{f.x, top, f.x + f.w, top + h};
    }
    bool InView(int pane, const RectF& r) const
    {
        if (pane < 0)
            return true;
        const RectF& a = panes[pane].area;
        return r.b > a.t && r.t < a.b;
    }

    Item& Add(const std::string& id, const RectF& r, int pane)
    {
        items.emplace_back();
        Item& it = items.back();
        it.id = id;
        it.rect = r;
        it.pane = pane;
        it.hit = pane >= 0 ? Intersect(r, panes[pane].area) : r;
        if (pane >= 0)
        {
            it.contentTop = r.t - panes[pane].area.t + panes[pane].offset;
            it.contentBottom = it.contentTop + r.H();
        }
        return it;
    }

    bool Hovered(const std::string& id) const { return !id.empty() && id == hover; }
    bool Focused(const std::string& id) const { return showFocus && !id.empty() && id == focus; }

    void FocusFrame(const RectF& r, const std::string& id)
    {
        if (Focused(id))
        {
            c->Frame(r, kAccent, 2.0f);
            focusDrawn = true;
        }
    }

    // A button: drawn when in view, always registered (keyboard / controller focus).
    // (help by value: callers pass another item's help, and registering this one may move the item list)
    Item& Button(const RectF& r, const std::string& id, const std::string& text, COLORREF base, std::function<void()> fn, int pane,
                 std::string help, bool focusable = true, bool enabled = true, Font font = Font::Row)
    {
        if (InView(pane, r))
        {
            c->Fill(r, !enabled ? kDisabled : Hovered(id) ? kHover : base);
            c->Text(text, r, font, enabled ? kText : kDim, DT_CENTER | DT_END_ELLIPSIS);
            FocusFrame(r, id);
        }
        Item& it = Add(id, r, pane);
        it.help = std::move(help);
        it.focusable = focusable && enabled;
        if (enabled)
            it.activate = std::move(fn);
        return it;
    }

    void Header(Flow& f, const std::string& text, const std::string& right = std::string())
    {
        const RectF r = RowRect(f, kHeaderH);
        f.y += kHeaderH;
        if (!InView(f.pane, r))
            return;
        const RectF t{r.l + 4, r.t + 8, r.r, r.b};
        c->Text(text, t, Font::Header, kAccent, DT_LEFT | DT_END_ELLIPSIS);
        if (!right.empty())
            c->Text(right, RectF{r.l + c->TextWidth(text, Font::Header) + 24, r.t + 8, r.r - 4, r.b}, Font::Small, kDim,
                    DT_RIGHT | DT_END_ELLIPSIS);
    }

    void Note(Flow& f, const std::string& text, COLORREF color = kDim, Font font = Font::Small, float indent = 12.0f)
    {
        if (text.empty())
            return;
        const float w = f.w - indent - 8;
        const float h = c->MeasureWrapped(text, w, font) + 6;
        const RectF r = RowRect(f, h);
        f.y += h;
        if (InView(f.pane, r))
            c->TextWrapped(text, RectF{r.l + indent, r.t + 2, r.l + indent + w, r.b + 2}, font, color);
    }

    void ToggleRow(Flow& f, int& parity, const std::string& id, const std::string& label, const std::string& note, bool value,
                   std::function<void(bool)> set, const std::string& help, bool enabled = true)
    {
        const RectF r = RowRect(f, kRowH);
        f.y += kRowH;
        const bool view = InView(f.pane, r);
        if (view)
        {
            c->Fill(r, (parity & 1) ? kRowB : kRowA);
            const float labelW = std::min(r.W() * 0.55f, c->TextWidth(label, Font::Row) + 4);
            c->Text(label, RectF{r.l + 12, r.t, r.l + 12 + labelW, r.b}, Font::Row, kText, DT_LEFT | DT_END_ELLIPSIS);
            if (!note.empty())
                c->Text(note, RectF{r.l + 28 + labelW, r.t, r.r - 108, r.b}, Font::Small, kDim, DT_RIGHT | DT_END_ELLIPSIS);
        }
        ++parity;
        const RectF b{r.r - 98, r.t + 3, r.r - 8, r.b - 3};
        Item& it = Button(b, id, value ? "ON" : "OFF", value ? kOn : kButton, [set, value] { set(!value); }, f.pane, help, true, enabled);
        if (enabled)
            it.adjust = [set](int dir) { set(dir > 0); };
    }

    // A slider on a log scale between lo and hi (1 sits in the middle of 0.25..4), with - / + and a reset button.
    void SliderRow(Flow& f, int& parity, const std::string& id, const std::string& label, double value, double lo, double hi,
                   double step, double resetTo, std::function<void(double)> set, const std::string& valueText,
                   const std::string& helpLine, const std::string& note, const std::string& help, float labelW = 300.0f)
    {
        const RectF r = RowRect(f, kSliderH);
        f.y += kSliderH;
        const bool view = InView(f.pane, r);
        const float right = r.r - 8;
        const RectF resetR{right - 64, r.t + 4, right, r.t + 28};
        const RectF plusR{resetR.l - 6 - 34, r.t + 4, resetR.l - 6, r.t + 28};
        const RectF minusR{plusR.l - 4 - 34, r.t + 4, plusR.l - 4, r.t + 28};
        const RectF valueR{minusR.l - 10 - 70, r.t, minusR.l - 10, r.t + 32};
        const RectF bar{r.l + 12 + labelW + 12, r.t + 6, valueR.l - 14, r.t + 26};
        const double logSpan = std::log(hi / lo);
        auto toT = [lo, logSpan](double v) { return static_cast<float>(std::log(std::max(v, lo) / lo) / logSpan); };
        auto fromT = [lo, hi, step, logSpan](float t) {
            double v = lo * std::exp(logSpan * std::min(1.0f, std::max(0.0f, t)));
            v = std::round(v / step) * step;
            return Clean(std::max(lo, std::min(hi, v)));
        };
        if (view)
        {
            c->Fill(r, (parity & 1) ? kRowB : kRowA);
            c->Text(label, RectF{r.l + 12, r.t, r.l + 12 + labelW, r.t + 32}, Font::Row, kText, DT_LEFT | DT_END_ELLIPSIS);
            const float cy = (bar.t + bar.b) * 0.5f;
            const float t = std::min(1.0f, std::max(0.0f, toT(value)));
            const float knobX = bar.l + t * bar.W();
            c->Fill(RectF{bar.l, cy - 3, bar.r, cy + 3}, kButton);
            c->Fill(RectF{bar.l, cy - 3, knobX, cy + 3}, std::fabs(value - resetTo) > 1e-9 ? kAccent : kThumb);
            if (resetTo >= lo && resetTo <= hi)
            {
                const float x1 = bar.l + toT(resetTo) * bar.W();
                c->Fill(RectF{x1 - 1, cy - 8, x1 + 1, cy + 8}, kDim);
            }
            const bool hot = Hovered(id) || dragSlider == id;
            c->Fill(RectF{knobX - 6, cy - 10, knobX + 6, cy + 10}, hot ? kHover : kText);
            c->Text(valueText, valueR, Font::Row, std::fabs(value - resetTo) > 1e-9 ? kAccent : kText, DT_RIGHT);
            if (!helpLine.empty())
                c->Text(helpLine, RectF{r.l + 12, r.t + 30, r.r - 330, r.b - 2}, Font::Small, kDim, DT_LEFT | DT_END_ELLIPSIS);
            if (!note.empty())
                c->Text(note, RectF{r.r - 320, r.t + 30, right, r.b - 2}, Font::Small, kDim, DT_RIGHT | DT_END_ELLIPSIS);
            FocusFrame(RectF{bar.l - 4, r.t + 2, bar.r + 4, r.t + 30}, id);
        }
        ++parity;
        Item& it = Add(id, RectF{bar.l - 8, r.t, bar.r + 8, r.t + 32}, f.pane);
        it.help = help;
        it.bar = bar;
        it.drag = [set, fromT](float t) { set(fromT(t)); };
        it.adjust = [set, value, lo, hi, step](int dir) {
            const double d = (std::abs(dir) >= 2 ? step * 5.0 : step) * (dir > 0 ? 1.0 : -1.0);
            set(Clean(std::max(lo, std::min(hi, value + d))));
        };
        it.reset = [set, resetTo] { set(resetTo); };
        Button(minusR, id + ":-", "-", kButton, [set, value, lo, hi, step] { set(Clean(std::max(lo, std::min(hi, value - step)))); }, f.pane,
               help, false);
        Button(plusR, id + ":+", "+", kButton, [set, value, lo, hi, step] { set(Clean(std::max(lo, std::min(hi, value + step)))); }, f.pane,
               help, false);
        Button(resetR, id + ":reset", Num(resetTo) == "1" ? "1.00" : Num(resetTo), kButton, [set, resetTo] { set(resetTo); }, f.pane,
               "Back to " + Num(resetTo), false);
    }

    void ChoiceRow(Flow& f, int& parity, const std::string& id, const std::string& label, const std::string& value,
                   std::function<void(int)> step, const std::string& help, const char* extraText = nullptr,
                   std::function<void()> extra = nullptr, bool extraOn = false)
    {
        const RectF r = RowRect(f, kRowH);
        f.y += kRowH;
        const float right = r.r - 8;
        const RectF next{right - 36, r.t + 3, right, r.b - 3};
        const RectF prev{right - 300, r.t + 3, right - 264, r.b - 3};
        const RectF name{prev.r + 4, r.t, next.l - 4, r.b};
        const RectF extraR{prev.l - 12 - 190, r.t + 3, prev.l - 12, r.b - 3};
        if (InView(f.pane, r))
        {
            c->Fill(r, (parity & 1) ? kRowB : kRowA);
            c->Text(label, RectF{r.l + 12, r.t, (extraText ? extraR.l : prev.l) - 12, r.b}, Font::Row, kText, DT_LEFT | DT_END_ELLIPSIS);
            c->Text(value, name, Font::Row, kAccent, DT_CENTER | DT_END_ELLIPSIS);
            FocusFrame(RectF{prev.l - 2, r.t + 1, next.r + 2, r.b - 1}, id);
        }
        ++parity;
        Item& it = Add(id, RectF{prev.l, r.t, next.r, r.b}, f.pane);
        it.help = help;
        it.adjust = [step](int dir) { step(dir > 0 ? 1 : -1); };
        it.activate = [step] { step(1); };
        Button(prev, id + ":<", "<", kButton, [step] { step(-1); }, f.pane, help, false);
        Button(next, id + ":>", ">", kButton, [step] { step(1); }, f.pane, help, false);
        if (extraText && extra)
            Button(extraR, id + ":extra", extraText, extraOn ? kHover : kButton, extra, f.pane, help);
    }

    void ButtonRow(Flow& f, int& parity, const std::string& id, const std::string& label, const std::string& note,
                   std::function<void()> fn, const std::string& help, COLORREF base = kButton)
    {
        const RectF r = RowRect(f, kRowH + 4);
        f.y += kRowH + 4;
        const float bw = std::max(260.0f, c->TextWidth(label, Font::Row) + 40);
        const RectF b{r.l + 12, r.t + 4, r.l + 12 + bw, r.b - 2};
        if (InView(f.pane, r))
        {
            c->Fill(r, (parity & 1) ? kRowB : kRowA);
            if (!note.empty())
                c->Text(note, RectF{b.r + 16, r.t, r.r - 8, r.b}, Font::Small, kDim, DT_LEFT | DT_END_ELLIPSIS);
        }
        ++parity;
        Button(b, id, label, base, std::move(fn), f.pane, help);
    }

    void BeginPane(int id, const RectF& area)
    {
        panes[id].area = area;
        livePanes.push_back(id);
        c->Clip(&panes[id].area);
    }

    Flow PaneFlow(int id) const
    {
        const Pane& p = panes[id];
        return Flow{id, p.area.l, p.area.W() - (p.scrolls ? kBarW + kBarGap : 0.0f), 0.0f};
    }

    void FinishPane(int id, float content)
    {
        Pane& p = panes[id];
        c->Clip(nullptr);
        p.content = content + 8;
        const float max = std::max(0.0f, p.content - p.area.H());
        if (!p.scrolls)
        {
            p.bar = false;
            p.offset = 0.0f;
            return;
        }
        if (p.offset > max || p.offset < 0.0f)
        {
            p.offset = std::min(std::max(p.offset, 0.0f), max);
            dirty = true; // drawn at the clamped position next time
        }
        p.bar = max > 0.0f;
        if (!p.bar)
            return;
        p.track = RectF{p.area.r - kBarW, p.area.t, p.area.r, p.area.b};
        const float thumbH = std::max(40.0f, p.area.H() * p.area.H() / p.content);
        const float travel = p.area.H() - thumbH;
        const float top = p.area.t + (max > 0.0f ? travel * p.offset / max : 0.0f);
        p.thumb = RectF{p.track.l + 2, top, p.track.r - 2, top + thumbH};
        c->Fill(p.track, kRowA);
        const bool hot = dragPane == id || p.thumb.Contains(mouseX, mouseY);
        c->Fill(p.thumb, hot ? kHover : kThumb);
    }

    void ScrollPane(int id, float delta)
    {
        Pane& p = panes[id];
        const float max = std::max(0.0f, p.content - p.area.H());
        const float o = std::min(max, std::max(0.0f, p.offset + delta));
        if (o != p.offset)
        {
            p.offset = o;
            dirty = true;
        }
    }

    int PaneAt(float x, float y) const
    {
        for (int id : livePanes)
            if (panes[id].scrolls && panes[id].area.Contains(x, y))
                return id;
        return -1;
    }

    int MainPane() const
    {
        switch (page)
        {
        case kMain: return kPaneMain;
        case kBehaviour: return kPaneBehaviour;
        case kTeam: return kPaneTeam;
        case kEnemy: return kPaneEnemy;
        case kAll: return kPaneAllFields;
        case kChanges: return kPaneChanges;
        default: return kPaneOptions;
        }
    }

    // ---- actions ----
    void SetPage(int p)
    {
        p = (p % kPageCount + kPageCount) % kPageCount;
        if (p == page)
            return;
        page = p;
        textActive = false;
        dragSlider.clear();
        dragPane = -1;
        if (showFocus)
            focus.clear(); // the first item of the new page takes it at the next Down
        dirty = true;
    }

    void SetField(uint64_t id, const std::string& path, double v)
    {
        std::string err;
        if (!src.SetOverride(id, path, v, &err))
            Message("Not set: " + err, kBad);
        else
        {
            const api::RecordInfo* r = Record(id);
            Message(std::string(r ? r->name : "record") + "." + LabelOf(id, path) + " = " + Num(v) +
                        (src.Enabled() ? "" : "  (applied when the master switch is on)"),
                    kGood);
        }
        ForgetFields(id);
        recordsTick = 0;
    }

    void ClearField(uint64_t id, const std::string& path)
    {
        if (src.ClearOverride(id, path))
            Message(LabelOf(id, path) + ": back to the game's value", kGood);
        ForgetFields(id);
        recordsTick = 0;
    }

    std::string LabelOf(uint64_t id, const std::string& path)
    {
        auto it = fields.find(id);
        if (it != fields.end())
            for (const api::FieldInfo& fi : it->second.rows)
                if (fi.path == path)
                    return fi.label;
        return path;
    }

    static double Effective(const api::FieldInfo& fi) { return fi.hasOverride ? fi.overrideValue : fi.value; }

    void AdjustField(uint64_t id, const api::FieldInfo& fi, int dir)
    {
        if (fi.kind == 0)
        {
            SetField(id, fi.path, dir > 0 ? 1.0 : 0.0);
            return;
        }
        double small, big;
        Steps(fi.kind, fi.changed ? fi.original : fi.value, &small, &big);
        const double step = std::abs(dir) >= 2 ? big : small;
        double v = Effective(fi) + (dir > 0 ? step : -step);
        v = IsIntKind(fi.kind) ? std::round(v) : Clean(v);
        SetField(id, fi.path, v);
    }

    void JumpToAll(uint64_t id, const std::string& path)
    {
        const api::RecordInfo* r = Record(id);
        if (r)
            for (int s = 0; s < src.SectionCount(); ++s)
                if (strcmp(src.SectionName(s), r->section) == 0)
                {
                    allSection = s;
                    expanded["all:g:" + std::string(r->section) + ":" + r->group] = true;
                }
        allRecord = id;
        allPath = path;
        pendingFor.clear();
        textActive = false;
        SetPage(kAll);
        dirty = true;
    }

    void SelectField(const api::FieldInfo& fi)
    {
        allPath = fi.path;
        pendingFor.clear();
        textActive = false;
        textError = false;
        dirty = true;
    }

    // The new value from a button (a step, a factor, a preset): replaces any typed text, and any typing error with it.
    void SetPending(double v)
    {
        pending = v;
        textActive = false;
        textError = false;
        dirty = true;
    }

    // Ends the typing: the text becomes the new value (and is set when apply). False when the text is not a number (the
    // error is shown and stays until a new value is typed or picked: Set does nothing meanwhile).
    bool CommitText(bool apply)
    {
        if (textName)
        {
            // (2026-12-20) a profile's new name: Enter renames, a click elsewhere cancels
            textName = false;
            textActive = false;
            dirty = true;
            if (apply && !renaming.empty())
            {
                std::string err;
                if (src.RenameProfile(renaming, text, &err))
                    Message("Profile renamed: \"" + src.ActiveProfile() + "\"", kGood);
                else
                    Message("Not renamed: " + err, kBad);
            }
            renaming.clear();
            text.clear();
            return true;
        }
        if (!textActive)
            return !textError;
        textActive = false;
        dirty = true;
        if (text.empty())
        {
            textError = false;
            return true;
        }
        char* end = nullptr;
        const double v = strtod(text.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(v))
        {
            textError = true;
            Message("\"" + text + "\" is not a number: nothing set", kBad);
            return false;
        }
        textError = false;
        pending = v;
        if (apply && allRecord && !allPath.empty())
            SetField(allRecord, allPath, pending);
        return true;
    }

    void StartText()
    {
        textActive = true;
        textError = false;
        text.clear();
        dirty = true;
    }

    // ---- input ----
    const Item* ItemAt(float x, float y) const
    {
        for (size_t i = items.size(); i-- > 0;)
        {
            const Item& it = items[i];
            if (it.Live() && it.hit.Contains(x, y) && (it.activate || it.drag || it.textBox))
                return &it;
        }
        return nullptr;
    }
    const Item* Find(const std::string& id) const
    {
        for (const Item& it : items)
            if (it.id == id)
                return &it;
        return nullptr;
    }

    std::string HoverHelpText() const
    {
        const Item* it = mouseIn && !hover.empty() ? Find(hover) : nullptr;
        if (!it && showFocus && !focus.empty())
            it = Find(focus);
        return it ? it->help : std::string();
    }

    void UpdateHover()
    {
        const Item* it = mouseIn ? ItemAt(mouseX, mouseY) : nullptr;
        const std::string h = it ? it->id : std::string();
        if (h != hover)
        {
            hover = h;
            dirty = true;
        }
    }

    void EnsureVisible(const Item& it)
    {
        if (it.pane < 0 || !panes[it.pane].scrolls)
            return;
        Pane& p = panes[it.pane];
        if (it.contentTop < p.offset)
            p.offset = std::max(0.0f, it.contentTop - 8);
        else if (it.contentBottom > p.offset + p.area.H())
            p.offset = it.contentBottom - p.area.H() + 8;
        dirty = true;
    }

    void MoveFocus(int dir)
    {
        showFocus = true;
        std::vector<int> order;
        for (int i = 0; i < static_cast<int>(items.size()); ++i)
            if (items[i].focusable && (items[i].activate || items[i].adjust || items[i].textBox))
                order.push_back(i);
        if (order.empty())
            return;
        int at = -1;
        for (int k = 0; k < static_cast<int>(order.size()); ++k)
            if (items[order[k]].id == focus)
                at = k;
        int next;
        if (at < 0)
        {
            // Nothing focused: the first item below the tabs (Down) or the last one (Up).
            next = dir > 0 ? 0 : static_cast<int>(order.size()) - 1;
            if (dir > 0)
                for (int k = 0; k < static_cast<int>(order.size()); ++k)
                    if (items[order[k]].id.compare(0, 4, "tab:") != 0 && items[order[k]].id != "master" && items[order[k]].id != "close")
                    {
                        next = k;
                        break;
                    }
        }
        else
            next = std::min(static_cast<int>(order.size()) - 1, std::max(0, at + dir));
        focus = items[order[next]].id;
        EnsureVisible(items[order[next]]);
        dirty = true;
    }

    void Activate(const Item& it)
    {
        if (it.textBox && host == Host::Flat)
        {
            StartText();
            return;
        }
        if (it.activate)
        {
            const std::function<void()> fn = it.activate; // (a copy: the item list may be rebuilt before it returns)
            stale = true;
            fn();
            dirty = true;
        }
    }

    void Refresh()
    {
        if (stale && lastCanvas && owner)
        {
            owner->Draw(*lastCanvas);
            dirty = true; // (the host still has to show it)
        }
    }
};

Menu::Menu(Source& source, Host host) : m(std::make_unique<Impl>(source, host)) { m->owner = this; }
Menu::~Menu() = default;

// ======================================================================================================================
// Drawing
// ======================================================================================================================

namespace {

std::string ScaleText(double v) { return Fmt("x%.2f", v); }

// "used by 7 teammate / 0 other config roots (live)", with "not used by teammates" when only others use it.
std::string UsersText(const api::RecordInfo& r)
{
    std::string t = Fmt("used by %d teammate / %d other config root(s) (%s)", r.teammateUsers, r.otherUsers,
                        r.usersLive ? "live" : "the game's data");
    if (r.teammateUsers == 0 && r.otherUsers > 0)
        t += ", not used by teammates";
    return t;
}

} // namespace

void Menu::Draw(Canvas& canvas)
{
    Impl& s = *m;
    s.c = &canvas;
    s.lastCanvas = &canvas;
    s.stale = false;
    s.items.clear();
    s.livePanes.clear();
    s.focusDrawn = false;
    const ULONGLONG now = GetTickCount64();
    s.RefreshRecords(false);
    s.PruneFields();
    const uint64_t change = s.src.ChangeCounter();
    const api::State state = s.src.GetState();
    const bool enabled = s.src.Enabled();

    canvas.Clip(nullptr);
    canvas.Fill(RectF{0, 0, kW, kH}, kBackground);

    // ---- title bar ----
    canvas.Fill(RectF{0, 0, kW, kTitleBottom}, kTitleBar);
    canvas.Text("GRB AI Tuner", RectF{kMargin, 0, 400, kTitleBottom}, Font::Title, kAccent, DT_LEFT);
    canvas.Text(std::string("v") + s.src.Version() + (s.host == Host::Vr ? "  -  SteamVR tab" : "  -  in-game menu"),
                RectF{kMargin + canvas.TextWidth("GRB AI Tuner", Font::Title) + 14, 4, 560, kTitleBottom}, Font::Small, kDim, DT_LEFT);
    float right = kW - kMargin;
    if (s.host == Host::Flat)
    {
        const RectF close{right - 40, 6, right, kTitleBottom - 6};
        s.Button(close, "close", "X", kButton, [&s] { s.closeRequest = true; }, -1, "Close the menu (the hotkey or Esc too)");
        right = close.l - 10;
    }
    {
        const RectF master{right - 230, 6, right, kTitleBottom - 6};
        Item& it = s.Button(master, "master", enabled ? "AI changes: ON" : "AI changes: OFF", enabled ? kOn : kButton,
                            [&s, enabled] { s.src.SetEnabled(!enabled); s.recordsTick = 0; }, -1,
                            "Master switch. Off: nothing in the game is changed and every original value is back. On: your sliders and "
                            "single values are applied.",
                            true, true, Font::Header);
        it.adjust = [&s](int dir) { s.src.SetEnabled(dir > 0); };
    }

    // ---- status line ----
    {
        const std::string st = s.src.StatusText();
        const COLORREF col = state == api::State::WrongBuild || state == api::State::Duplicate ? kBad
                             : state == api::State::Ready                                       ? (enabled ? kGood : kDim)
                                                                                                : kAccent;
        canvas.Text(st, RectF{kMargin, kTitleBottom, kW - kMargin, kStatusBottom}, Font::Small, col, DT_LEFT | DT_END_ELLIPSIS);
    }

    // ---- tabs ----
    const int overrideCount = static_cast<int>(s.src.GetOverrides().size());
    {
        float x = kMargin;
        for (int p = 0; p < kPageCount; ++p)
        {
            const float w = canvas.TextWidth(kPageNames[p], Font::Tab) + (p == kChanges && overrideCount ? 64 : 34);
            const RectF r{x, kTabsTop, x + w, kTabsBottom};
            const std::string id = "tab:" + std::to_string(p);
            const bool sel = p == s.page;
            canvas.Fill(r, sel ? kRowB : s.Hovered(id) ? kButton : kBackground);
            if (sel)
                canvas.Fill(RectF{r.l, r.b - 3, r.r, r.b}, kAccent);
            std::string label = kPageNames[p];
            if (p == kChanges && overrideCount)
                label += Fmt(" (%d)", overrideCount);
            canvas.Text(label, r, Font::Tab, sel ? kAccent : kText, DT_CENTER);
            s.FocusFrame(r, id);
            Item& it = s.Add(id, r, -1);
            it.help = std::string("Page: ") + kPageNames[p] + " (Ctrl+Tab / LB RB switch pages)";
            it.activate = [&s, p] { s.SetPage(p); };
            it.adjust = [&s](int dir) { s.SetPage(s.page + (dir > 0 ? 1 : -1)); };
            x = r.r + 4;
        }
        canvas.Fill(RectF{kMargin, kTabsBottom, kW - kMargin, kTabsBottom + 1}, kButton);
    }

    const RectF content{kMargin, kContentTop, kW - kMargin, kContentBottom};
    std::vector<api::ScaleInfo> scales;
    for (int i = 0, n = s.src.ScaleCount(); i < n; ++i)
    {
        api::ScaleInfo si;
        if (s.src.GetScale(i, &si))
            scales.push_back(si);
    }
    auto scaleRow = [&s](Flow& f, int& parity, const api::ScaleInfo& si) {
        const std::string key = si.key;
        s.SliderRow(f, parity, std::string("scale:") + key, si.label, si.value, si.minValue, si.maxValue, si.step, 1.0,
                    [&s, key](double v) { s.src.SetScale(key.c_str(), v); s.dirty = true; }, ScaleText(si.value), si.help, si.note,
                    std::string(si.label) + ": " + si.help);
    };

    switch (s.page)
    {
    case kMain:
    {
        s.BeginPane(kPaneMain, content);
        Flow f = s.PaneFlow(kPaneMain);
        int parity = 0;
        s.Header(f, "Master switch");
        const std::string safeNote = s.src.SafeStartNote();
        if (!safeNote.empty())
            s.Note(f, safeNote, kAccent, Font::Row);
        s.ToggleRow(f, parity, "main:enabled", "Apply my AI changes", enabled ? "on: sliders and single values are applied" : "off: the game's own AI, nothing written",
                    enabled, [&s](bool on) { s.src.SetEnabled(on); s.recordsTick = 0; },
                    "Master switch. Off (the default): the mod only reads. Turning it off puts every original value back at once.");
        s.Note(f, "Memory only: no game file is changed. Turning the master switch off or Reset all puts the game's values back at once; "
                  "closing the game ends every change (they only live in its memory). The switch and your values are saved and come "
                  "back at the next start -- but if the game ends while your values are in it without its window closing normally (a "
                  "crash), the next start has the switch off. Odd values (counts, unnamed fields, modes) can crash the game. Play solo (or as the host) in "
                  "PvE; never in Ghost War (PvP).");
        s.Note(f, "Behaviour profile in effect: \"" + s.src.ActiveProfile() + "\" -- the Behaviour tab has the plain-language rows (enemy senses, aim, "
                  "aggression; teammate spacing, firepower, cleared hot, squad clusters) and the profiles. The sliders below are the "
                  "older group sliders: a Behaviour row on the same values wins.", kAccent);
        s.Header(f, "Teammates", "1 = the game's values");
        parity = 0;
        for (const api::ScaleInfo& si : scales)
            if (strcmp(si.section, "Teammates") == 0)
                scaleRow(f, parity, si);
        s.Header(f, "Enemies", "1 = the game's values");
        parity = 0;
        for (const api::ScaleInfo& si : scales)
            if (strcmp(si.section, "Enemies") == 0)
                scaleRow(f, parity, si);
        s.Note(f, "Records and curves used by both teammates and enemies (shared) are skipped by the sliders, so a teammate slider "
                  "never changes enemies. None of the sliders has been tried in the game yet; those marked (experimental) act on "
                  "values whose effect is our guess, the others on values the game's own data names (e.g. MinTimeToFill). Single "
                  "values for any record: the Teammates, Enemies and All fields pages.");
        s.Header(f, "Tools");
        parity = 0;
        s.ButtonRow(f, parity, "main:dump", "Write AI configs", "bpai_configs.txt: " + s.src.DumpNote(),
                    [&s] { s.src.RequestDump(); s.Message("Writing bpai_configs.txt in the game folder...", kText); },
                    "Writes every AI record the mod knows, with every value and its field code, to bpai_configs.txt in the game folder.");
        const bool confirming = s.Confirming("main:reset");
        s.ButtonRow(f, parity, "main:reset", confirming ? "Click again to reset everything" : "Reset all",
                    "every slider back to 1, every single value cleared (the master switch stays as it is)",
                    [&s] {
                        if (s.Confirm("main:reset"))
                        {
                            s.src.ResetAll();
                            s.fields.clear();
                            s.recordsTick = 0;
                            s.Message("Reset: every slider at 1, every single value cleared; the game's values are back", kGood);
                        }
                    },
                    "Clears every group slider and every single value; the game's own values go back at once.", confirming ? kDanger : kButton);
        s.FinishPane(kPaneMain, f.y);
        break;
    }
    case kBehaviour:
    {
        // (2026-12-20) The user: "Build it as a separate tab, and ensure that the settings are very human readable ... make
        // these as profiles that can be swapped between ... squad clusters". Plain-language rows (behaviour.cpp) in the
        // profile in effect; the records and fields each row writes are in its hover / focus help only.
        s.BeginPane(kPaneBehaviour, content);
        Flow f = s.PaneFlow(kPaneBehaviour);
        int parity = 0;
        const std::string active = s.src.ActiveProfile();
        const bool preset = s.src.ProfileIsPreset(active), edited = s.src.ProfileEdited(active);
        s.Header(f, "Behaviour profile", enabled ? "in effect now (master switch ON)" : "applies when the master switch is ON");
        s.ChoiceRow(f, parity, "beh:profile", "Profile in effect", active + (edited ? "  (edited)" : ""),
                    [&s](int dir) {
                        const std::string n = s.src.CycleProfile(dir);
                        s.Message("Behaviour profile: " + n, kGood);
                        s.dirty = true;
                    },
                    "The set of Behaviour values in effect. Switching puts back every value the new profile doesn't change. Shipped: "
                    "Game default (nothing changed), Close support, Overwatch / snipers, Hardcore enemies.");
        {
            // Copy / Rename / Reset or Delete
            const RectF r = s.RowRect(f, kRowH + 4);
            f.y += kRowH + 4;
            if (s.InView(kPaneBehaviour, r))
                canvas.Fill(r, (parity & 1) ? kRowB : kRowA);
            ++parity;
            const float bw = 200.0f, gap = 10.0f;
            float x = r.l + 12;
            s.Button(RectF{x, r.t + 4, x + bw, r.b - 2}, "beh:copy", "Copy this profile", kButton,
                     [&s, active] {
                         std::string n;
                         if (s.src.CopyProfile(active, &n))
                             s.Message("Copied to \"" + n + "\" (now in effect: change it as you like)", kGood);
                     },
                     kPaneBehaviour, "Makes a copy of this profile under a new name and puts the copy in effect.");
            x += bw + gap;
            if (s.host == Host::Flat)
            {
                const bool renamingNow = s.textName;
                s.Button(RectF{x, r.t + 4, x + bw, r.b - 2}, "beh:rename", renamingNow ? "Type, then Enter" : "Rename",
                                    renamingNow ? kSelected : kButton,
                                    [&s, active] {
                                        s.textActive = true;
                                        s.textName = true;
                                        s.textError = false;
                                        s.renaming = active;
                                        s.text = active;
                                        s.dirty = true;
                                    },
                                    kPaneBehaviour,
                                    preset ? "A shipped profile keeps its name: copy it, then rename the copy."
                                           : "Type a new name for this profile; Enter renames, Esc cancels.",
                                    true, !preset);
                x += bw + gap;
            }
            const std::string resetId = "beh:reset";
            const bool confirming = s.Confirming(resetId);
            const std::string resetLabel = preset ? (confirming ? "Click again: shipped values" : "Reset to preset")
                                                  : (confirming ? "Click again to delete" : "Delete this profile");
            s.Button(RectF{x, r.t + 4, x + bw + 40, r.b - 2}, resetId, resetLabel, confirming ? kDanger : kButton,
                     [&s, active, resetId] {
                         if (!s.Confirm(resetId))
                             return;
                         std::string note;
                         s.src.ResetProfile(active, &note);
                         s.Message(note, kGood);
                     },
                     kPaneBehaviour,
                     preset ? "Puts this shipped profile back to its shipped values (click twice)." : "Deletes this profile (click twice).",
                     true, !preset || edited);
        }
        if (s.textName)
        {
            const RectF r = s.RowRect(f, 34);
            f.y += 38;
            if (s.InView(kPaneBehaviour, r))
            {
                const RectF box{r.l + 12, r.t + 2, r.r - 12, r.b - 2};
                canvas.Fill(box, kSelected);
                canvas.Frame(box, kAccent, 1.5f);
                canvas.Text("New name: " + s.text + "|", RectF{box.l + 10, box.t, box.r - 10, box.b}, Font::Row, kText, DT_LEFT | DT_END_ELLIPSIS);
            }
        }
        {
            static const char* const kProfileKeys[] = {"None", "Ctrl+F12", "Ctrl+F11", "Ctrl+F9", "Ctrl+F8", "Ctrl+Shift+F10", "Ctrl+Shift+P", "Ctrl+End"};
            const int count = static_cast<int>(sizeof(kProfileKeys) / sizeof(kProfileKeys[0]));
            const std::string pk = s.src.ProfileHotkey();
            int at = -1;
            for (int i = 0; i < count; ++i)
                if (_stricmp(kProfileKeys[i], pk.c_str()) == 0)
                    at = i;
            const bool capturing = s.capture && s.captureProfile;
            s.ChoiceRow(f, parity, "beh:hotkey", "Key: switch to the next profile", capturing ? std::string("press a key...") : pk,
                        [&s, at, count](int dir) {
                            s.capture = false;
                            s.captureProfile = false;
                            for (int k = 1; k <= count; ++k)
                            {
                                const int next = at < 0 ? 0 : ((at + dir * k) % count + count) % count;
                                if (_stricmp(kProfileKeys[next], s.src.Hotkey().c_str()) != 0)
                                {
                                    s.src.SetProfileHotkey(kProfileKeys[next]);
                                    break;
                                }
                            }
                            s.dirty = true;
                        },
                        "In the game (menu closed): this key switches to the next Behaviour profile and shows its name for a "
                        "moment. None = no key. < > pick a common one.",
                        s.host == Host::Flat ? (capturing ? "Esc cancels" : "Set by key press") : nullptr,
                        [&s] {
                            const bool on = !(s.capture && s.captureProfile);
                            s.capture = on;
                            s.captureProfile = on;
                            s.dirty = true;
                        },
                        capturing);
        }
        s.Note(f, "Each row says what it changes in the game. Sliders: 1 = the game's value (x2 = twice, x0.5 = half). An umbrella "
                  "row (e.g. Enemy perception) multiplies every row under it: game value x umbrella x row. Distances are in metres; "
                  "at the game's value nothing is written. Point at a row for what it changes and the game data behind it. Rows "
                  "marked (experimental) act on values whose effect is our reading. A single value (All fields) on the same field "
                  "wins over a row; a row wins over the Main page's group sliders.");
        if (state != api::State::Ready)
            s.Note(f, "Waiting for the game's data: the counts appear once the game has loaded.", kAccent, Font::Row);
        std::vector<api::BehaviourRow> rows;
        for (int i = 0, n = s.src.BehaviourRowCount(); i < n; ++i)
        {
            api::BehaviourRow b;
            if (s.src.GetBehaviourRow(i, &b))
                rows.push_back(std::move(b));
        }
        std::string heading;
        for (const api::BehaviourRow& b : rows)
        {
            if (b.heading != heading)
            {
                heading = b.heading;
                s.Header(f, heading);
                parity = 0;
                if (heading.find("Squad clusters") != std::string::npos)
                    s.Note(f, "Group the three teammates into clusters and place each cluster around you: e.g. the 1st and 2nd "
                              "as a pair of assaulters ahead, the 3rd behind on overwatch. Set Formation shape (above) to "
                              "\"Squad clusters\". The game gives each teammate the formation slot of the order it joined your "
                              "squad in (it can't be picked by name), and copies the slots at the next order or state change. "
                              "Each cluster can't have its own behaviour profile: the game runs one order and one set of order "
                              "settings for all teammates (README: \"Squad clusters\"). Cleared hot uses no slots.",
                           kDim);
                if (heading.find("Cleared hot") != std::string::npos)
                    s.Note(f, "Cleared hot (the Assault order) is built as \"go hunt\": teammates may roam 500 m, never hurry back "
                              "and pick positions around the targets. These rows pull it in. Re-issue the order after a change.",
                           kDim);
            }
            const std::string id = "beh:" + b.key;
            std::string label = b.label + (b.experimental ? " (experimental)" : "");
            std::string counts;
            if (b.type != 0 && b.known && (b.values || b.skippedShared))
                counts = Fmt("%d value(s) in %d record(s)", b.values, b.records) +
                         (b.skippedShared ? Fmt(", %d shared skipped", b.skippedShared) : std::string());
            else if (b.type != 0 && b.type != 4 && b.known && state == api::State::Ready && !b.details.empty() && b.records == 0)
                counts = "not in memory right now";
            const std::string help = b.label + ": " + b.description + (b.details.empty() ? "" : "   Details: " + b.details) +
                                     (counts.empty() ? "" : "   (" + counts + ")");
            Flow row = f;
            if (!b.parent.empty())
            {
                row.x += 28.0f;
                row.w -= 28.0f;
            }
            const std::string key = b.key;
            switch (b.type)
            {
            case 0: // umbrella
            case 1: // factor
            case 2: // distance
            {
                const std::string line = !b.effectText.empty() ? b.effectText : b.description;
                s.SliderRow(row, parity, id, label, b.value, b.minValue, b.maxValue, b.step, b.defaultValue,
                            [&s, key](double v) {
                                std::string note;
                                s.src.SetBehaviourValue(key, v, &note);
                                if (!note.empty())
                                    s.Message(note, kAccent);
                                s.dirty = true;
                            },
                            b.valueText, line, counts, help, 410.0f - (b.parent.empty() ? 0.0f : 28.0f));
                break;
            }
            case 3: // switch
                s.ToggleRow(row, parity, id, label, b.value != 0.0 ? b.description : "OFF = as the game", b.value != 0.0,
                            [&s, key](bool on) {
                                std::string note;
                                s.src.SetBehaviourValue(key, on ? 1.0 : 0.0, &note);
                                if (!note.empty())
                                    s.Message(note, kAccent);
                                s.dirty = true;
                            },
                            help);
                break;
            default: // choice
            {
                const int n = std::max(1, static_cast<int>(b.choices.size()));
                const int cur = static_cast<int>(b.value);
                s.ChoiceRow(row, parity, id, label, b.valueText,
                            [&s, key, cur, n](int dir) {
                                std::string note;
                                s.src.SetBehaviourValue(key, static_cast<double>(((cur + dir) % n + n) % n), &note);
                                if (!note.empty())
                                    s.Message(note, kAccent);
                                s.dirty = true;
                            },
                            help);
                if (!b.effectText.empty() && (key == "FormationShape" || key == "Cluster3"))
                    s.Note(row, b.effectText, kAccent, Font::Small, 24);
                break;
            }
            }
            f.y = row.y;
        }
        if (rows.empty())
            s.Note(f, "No Behaviour rows in this build.", kDim, Font::Row);
        s.FinishPane(kPaneBehaviour, f.y);
        break;
    }
    case kTeam:
    case kEnemy:
    {
        const bool team = s.page == kTeam;
        const int pane = team ? kPaneTeam : kPaneEnemy;
        const char* section = team ? "Teammates" : "Enemies";
        s.BeginPane(pane, content);
        Flow f = s.PaneFlow(pane);
        int parity = 0;
        s.Header(f, "Group sliders", "1 = the game's values; shared records are skipped");
        for (const api::ScaleInfo& si : scales)
            if (strcmp(si.section, section) == 0)
                scaleRow(f, parity, si);
        const std::vector<GroupList> groups = s.Groups(section, s.showMissing[s.page]);
        int total = 0, found = 0;
        for (const api::RecordInfo& r : s.records)
            if (r.section && strcmp(r.section, section) == 0)
            {
                ++total;
                found += r.found ? 1 : 0;
            }
        s.Header(f, std::string(section) + ": named values", Fmt("%d of %d records loaded", found, total));
        s.Note(f, team ? "Open a record to change its values directly. Each value you set is a single value (listed on Changes), applied "
                         "while the master switch is on. Only values with a known name are shown here; All fields shows every value."
                       : "Open a record to change its values directly. Each value you set is a single value (listed on Changes), applied "
                         "while the master switch is on. A record marked SHARED is used by teammates too: a value set there changes "
                         "both. Only values with a known name are shown here; All fields shows every value.");
        parity = 0;
        s.ToggleRow(f, parity, std::string("missing:") + section, "Show records not loaded right now", "", s.showMissing[s.page],
                    [&s](bool on) { s.showMissing[s.page] = on; s.dirty = true; },
                    "Records of other missions or modes are not in memory until the game loads them.");
        if (state != api::State::Ready)
            s.Note(f, "Waiting for the game's data: the records appear once the game has loaded (in the game world).", kAccent, Font::Row);
        else if (groups.empty())
            s.Note(f, "No record of this section is loaded right now.", kAccent, Font::Row);
        for (const GroupList& g : groups)
        {
            const std::string gkey = std::string(team ? "t" : "e") + ":g:" + g.name;
            bool def = false;
            if (team)
                for (const char* o : kOpenTeamGroups)
                    def = def || g.name == o;
            const bool open = s.IsOpen(gkey, def);
            const RectF r = s.RowRect(f, kRowH);
            f.y += kRowH;
            if (s.InView(pane, r))
            {
                canvas.Fill(r, s.Hovered(gkey) ? kButton : kRowB);
                canvas.Arrow(RectF{r.l + 6, r.t, r.l + 26, r.b}, open, kAccent);
                canvas.Text(g.name, RectF{r.l + 30, r.t, r.r - 160, r.b}, Font::Header, kText, DT_LEFT | DT_END_ELLIPSIS);
                canvas.Text(Fmt("%d record(s)", static_cast<int>(g.recs.size())), RectF{r.r - 160, r.t, r.r - 10, r.b}, Font::Small, kDim,
                            DT_RIGHT);
                s.FocusFrame(r, gkey);
            }
            Item& gi = s.Add(gkey, r, pane);
            gi.help = open ? "Click to close this group" : "Click to open this group";
            gi.activate = [&s, gkey, def] { s.Toggle(gkey, def); };
            gi.adjust = [&s, gkey, def, open](int dir) {
                if ((dir > 0) != open)
                    s.Toggle(gkey, def);
            };
            if (!open)
                continue;
            for (int ri : g.recs)
            {
                const api::RecordInfo& rec = s.records[ri];
                const std::string rkey = std::string(team ? "t" : "e") + ":r:" + Hex16(rec.id);
                const bool ropen = rec.found && s.IsOpen(rkey, false);
                const RectF rr = s.RowRect(f, kRowH);
                f.y += kRowH;
                if (s.InView(pane, rr))
                {
                    canvas.Fill(rr, s.Hovered(rkey) ? kButton : kRowA);
                    if (rec.found)
                        canvas.Arrow(RectF{rr.l + 22, rr.t, rr.l + 40, rr.b}, ropen, kDim);
                    std::string tags;
                    if (!rec.found)
                        tags += "not loaded   ";
                    if (rec.shared)
                        tags += "SHARED   ";
                    else if (team && rec.teammateUsers == 0 && rec.otherUsers > 0)
                        tags += "not used by teammates   ";
                    if (rec.overrides)
                        tags += Fmt("%d set   ", rec.overrides);
                    if (rec.changed)
                        tags += Fmt("%d changed now", rec.changed);
                    const float tw = canvas.TextWidth(tags, Font::Small);
                    canvas.Text(rec.name, RectF{rr.l + 44, rr.t, rr.r - tw - 20, rr.b}, Font::Row, rec.found ? kText : kDim,
                                DT_LEFT | DT_END_ELLIPSIS);
                    canvas.Text(tags, RectF{rr.r - tw - 14, rr.t, rr.r - 8, rr.b}, Font::Small,
                                rec.shared ? kAccent : rec.overrides ? kGood : kDim, DT_RIGHT);
                    s.FocusFrame(rr, rkey);
                }
                Item& ri2 = s.Add(rkey, rr, pane);
                ri2.help = std::string(rec.name) + "  (" + rec.className + ", id " + Hex16(rec.id) + ")  " + UsersText(rec) +
                           (rec.shared ? "  SHARED: a change affects both" : "");
                const uint64_t id = rec.id;
                const bool recFound = rec.found;
                ri2.activate = [&s, rkey, recFound] {
                    if (recFound)
                        s.Toggle(rkey, false);
                    else
                        s.Message("Not loaded in the game right now", kAccent);
                };
                ri2.adjust = [&s, rkey, ropen, recFound](int dir) {
                    if (recFound && (dir > 0) != ropen)
                        s.Toggle(rkey, false);
                };
                if (!ropen)
                    continue;
                FieldCache& fc = s.Fields(id);
                if (!fc.ok)
                {
                    s.Note(f, "Can't read it: " + fc.error, kBad, Font::Small, 48);
                    continue;
                }
                s.Note(f, UsersText(rec) + (rec.shared ? ": SHARED, a change here affects both." : "."), rec.shared ? kAccent : kDim,
                       Font::Small, 48);
                if (rec.className == "XCurve")
                    s.Note(f, "A curve: its points (pos = x, y) and their tangent handles are on All fields (the button below). "
                              "The detection speed sliders scale the y values (seconds) of the fill-time curves.",
                           kDim, Font::Small, 48);
                int shown = 0, fparity = 0;
                for (const api::FieldInfo& fi : fc.rows)
                {
                    if (!fi.isValue || !fi.editable || !s.Named(fi.path))
                        continue;
                    ++shown;
                    const RectF fr = s.RowRect(f, kRowH);
                    f.y += kRowH;
                    const std::string fid = "f:" + Hex16(id) + ":" + fi.path;
                    const bool isBool = fi.kind == 0;
                    double small, big;
                    Steps(fi.kind, fi.changed ? fi.original : fi.value, &small, &big);
                    const float right2 = fr.r - 8;
                    const RectF resetR{right2 - 62, fr.t + 3, right2, fr.b - 3};
                    const float ctlLeft = resetR.l - 8;
                    if (s.InView(pane, fr))
                    {
                        canvas.Fill(fr, (fparity & 1) ? kRowB : kRowA);
                        std::string val = fi.text;
                        COLORREF vc = kText;
                        if (fi.changed)
                        {
                            val = fi.text + "   (game " + Num(fi.original) + ")";
                            vc = kGood;
                        }
                        else if (fi.hasOverride)
                        {
                            val = fi.text + "  ->  " + Num(fi.overrideValue) + (enabled ? "" : "  (master off)");
                            vc = kAccent;
                        }
                        const float ctlW = isBool ? 90.0f : 4 * 40.0f + 3 * 4.0f;
                        const RectF valR{fr.l + 470, fr.t, ctlLeft - ctlW - 12, fr.b};
                        canvas.Text(fi.label, RectF{fr.l + 52, fr.t, valR.l - 10, fr.b}, Font::Row, kText, DT_LEFT | DT_END_ELLIPSIS);
                        canvas.Text(val, valR, Font::Row, vc, DT_RIGHT | DT_END_ELLIPSIS);
                        s.FocusFrame(fr, fid);
                    }
                    ++fparity;
                    Item& row = s.Add(fid, fr, pane);
                    row.help = std::string(rec.name) + "." + fi.label + "   " + fi.kindName +
                               (fi.offset != 0xFFFFFFFFu ? Fmt("  +0x%X", fi.offset) : std::string()) + "   [" + fi.path + "]" +
                               (isBool ? "" : "   Left / Right: " + Num(small) + ", Ctrl: " + Num(big));
                    const api::FieldInfo copy = fi;
                    row.adjust = [&s, id, copy](int dir) { s.AdjustField(id, copy, dir); };
                    if (fi.hasOverride)
                        row.reset = [&s, id, copy] { s.ClearField(id, copy.path); };
                    if (isBool)
                    {
                        const bool on = Impl::Effective(fi) != 0.0;
                        row.activate = [&s, id, copy, on] { s.SetField(id, copy.path, on ? 0.0 : 1.0); };
                        s.Button(RectF{ctlLeft - 90, fr.t + 3, ctlLeft, fr.b - 3}, fid + ":t", on ? "ON" : "OFF", on ? kOn : kButton,
                                 [&s, id, copy, on] { s.SetField(id, copy.path, on ? 0.0 : 1.0); }, pane, row.help, false);
                    }
                    else
                    {
                        const char* labels[4] = {"--", "-", "+", "++"};
                        const int dirs[4] = {-2, -1, 1, 2};
                        for (int b = 0; b < 4; ++b)
                        {
                            const float l = ctlLeft - (4 - b) * 40.0f - (3 - b) * 4.0f;
                            const int dir = dirs[b];
                            s.Button(RectF{l, fr.t + 3, l + 40, fr.b - 3}, fid + ":" + labels[b], labels[b], kButton,
                                     [&s, id, copy, dir] { s.AdjustField(id, copy, dir); }, pane,
                                     (dir < 0 ? "-" : "+") + Num(std::abs(dir) >= 2 ? big : small), false);
                        }
                    }
                    s.Button(resetR, fid + ":reset", "Reset", kButton, [&s, id, copy] { s.ClearField(id, copy.path); }, pane,
                             "Back to the game's value (clears your single value)", false, fi.hasOverride);
                }
                if (!shown)
                    s.Note(f, "No value with a known name in this record.", kDim, Font::Small, 52);
                const RectF br = s.RowRect(f, kRowH);
                f.y += kRowH + 4;
                s.Button(RectF{br.l + 52, br.t + 3, br.l + 52 + 250, br.b - 1}, rkey + ":all", "All fields of this record", kButton,
                         [&s, id] { s.JumpToAll(id, std::string()); }, pane, "Every value of this record, named or not (All fields page)");
            }
        }
        s.FinishPane(pane, f.y);
        break;
    }
    case kAll:
    {
        // Left: section + records. Middle: the record's fields. Right: the editor.
        const RectF leftTop{kMargin, kContentTop, 356, kContentTop + 32};
        const RectF left{kMargin, kContentTop + 38, 356, kContentBottom};
        const RectF midTop{366, kContentTop, 786, kContentTop + 32};
        const RectF mid{366, kContentTop + 38, 786, kContentBottom};
        const RectF ed{796, kContentTop, kW - kMargin, kContentBottom};
        const int sections = std::max(1, s.src.SectionCount());
        s.allSection = std::min(std::max(s.allSection, 0), sections - 1);
        const char* section = s.src.SectionName(s.allSection);
        {
            canvas.Fill(leftTop, kRowB);
            const RectF prev{leftTop.l + 3, leftTop.t + 3, leftTop.l + 37, leftTop.b - 3};
            const RectF next{leftTop.r - 37, leftTop.t + 3, leftTop.r - 3, leftTop.b - 3};
            canvas.Text(section, RectF{prev.r + 4, leftTop.t, next.l - 4, leftTop.b}, Font::Header, kAccent, DT_CENTER | DT_END_ELLIPSIS);
            s.FocusFrame(leftTop, "all:sec");
            Item& it = s.Add("all:sec", leftTop, -1);
            it.help = "The section whose records are listed (Left / Right)";
            it.adjust = [&s, sections](int dir) {
                s.allSection = (s.allSection + (dir > 0 ? 1 : -1) + sections) % sections;
                s.panes[kPaneAllRecords].offset = 0;
                s.dirty = true;
            };
            s.Button(prev, "all:sec:<", "<", kButton, [&s, sections] { s.allSection = (s.allSection + sections - 1) % sections; s.panes[kPaneAllRecords].offset = 0; }, -1,
                     it.help, false);
            s.Button(next, "all:sec:>", ">", kButton, [&s, sections] { s.allSection = (s.allSection + 1) % sections; s.panes[kPaneAllRecords].offset = 0; }, -1,
                     it.help, false);
        }
        // records
        s.BeginPane(kPaneAllRecords, left);
        {
            Flow f = s.PaneFlow(kPaneAllRecords);
            const api::RecordInfo* sel = s.Record(s.allRecord);
            const std::vector<GroupList> groups = s.Groups(section, true);
            if (groups.empty())
                s.Note(f, "No records.", kDim, Font::Row);
            for (const GroupList& g : groups)
            {
                const std::string gkey = "all:g:" + std::string(section) + ":" + g.name;
                const bool def = sel && sel->section && strcmp(sel->section, section) == 0 && g.name == sel->group;
                const bool open = s.IsOpen(gkey, def);
                int found = 0;
                for (int ri : g.recs)
                    found += s.records[ri].found ? 1 : 0;
                const RectF r = s.RowRect(f, kListRowH + 2);
                f.y += kListRowH + 2;
                if (s.InView(kPaneAllRecords, r))
                {
                    canvas.Fill(r, s.Hovered(gkey) ? kButton : kRowB);
                    canvas.Arrow(RectF{r.l + 4, r.t, r.l + 22, r.b}, open, kAccent);
                    canvas.Text(g.name, RectF{r.l + 26, r.t, r.r - 70, r.b}, Font::Row, kText, DT_LEFT | DT_END_ELLIPSIS);
                    canvas.Text(Fmt("%d/%d", found, static_cast<int>(g.recs.size())), RectF{r.r - 70, r.t, r.r - 6, r.b}, Font::Small, kDim,
                                DT_RIGHT);
                    s.FocusFrame(r, gkey);
                }
                Item& gi = s.Add(gkey, r, kPaneAllRecords);
                gi.help = Fmt("%s: %d of %d records loaded", g.name.c_str(), found, static_cast<int>(g.recs.size()));
                gi.activate = [&s, gkey, def] { s.Toggle(gkey, def); };
                gi.adjust = [&s, gkey, def, open](int dir) {
                    if ((dir > 0) != open)
                        s.Toggle(gkey, def);
                };
                if (!open)
                    continue;
                for (int ri : g.recs)
                {
                    const api::RecordInfo& rec = s.records[ri];
                    const std::string rkey = "all:r:" + Hex16(rec.id);
                    const RectF rr = s.RowRect(f, kListRowH);
                    f.y += kListRowH;
                    const bool selected = rec.id == s.allRecord;
                    if (s.InView(kPaneAllRecords, rr))
                    {
                        canvas.Fill(rr, selected ? kSelected : s.Hovered(rkey) ? kButton : kRowA);
                        COLORREF col = rec.found ? kText : kDim;
                        if (rec.overrides)
                            col = kGood;
                        canvas.Text(std::string(rec.name) + (rec.shared ? "  (shared)" : ""), RectF{rr.l + 24, rr.t, rr.r - 4, rr.b},
                                    Font::Small, col, DT_LEFT | DT_END_ELLIPSIS);
                        s.FocusFrame(rr, rkey);
                    }
                    Item& it = s.Add(rkey, rr, kPaneAllRecords);
                    it.help = std::string(rec.name) + "  (" + rec.className + ", id " + Hex16(rec.id) + (rec.found ? "" : ", not loaded") + ")  " +
                              UsersText(rec);
                    const uint64_t id = rec.id;
                    it.activate = [&s, id] {
                        s.allRecord = id;
                        s.allPath.clear();
                        s.pendingFor.clear();
                        s.textActive = false;
                        s.panes[kPaneAllFields].offset = 0;
                        s.dirty = true;
                    };
                }
            }
            s.FinishPane(kPaneAllRecords, f.y);
        }
        // fields
        const api::RecordInfo* rec = s.Record(s.allRecord);
        FieldCache* fc = rec ? &s.Fields(rec->id) : nullptr;
        {
            canvas.Fill(midTop, kRowB);
            std::string title = rec ? std::string(rec->name) : std::string("No record selected");
            std::string tags;
            if (rec)
                tags = std::string(rec->found ? "" : "not loaded  ") + (rec->shared ? "SHARED  " : "") +
                       (rec->overrides ? Fmt("%d set", rec->overrides) : std::string());
            const float tw = canvas.TextWidth(tags, Font::Small);
            canvas.Text(title, RectF{midTop.l + 8, midTop.t, midTop.r - tw - 16, midTop.b}, Font::Header, rec ? kText : kDim,
                        DT_LEFT | DT_END_ELLIPSIS);
            canvas.Text(tags, RectF{midTop.r - tw - 10, midTop.t, midTop.r - 6, midTop.b}, Font::Small, kAccent, DT_RIGHT);
        }
        s.BeginPane(kPaneAllFields, mid);
        const api::FieldInfo* selField = nullptr;
        {
            Flow f = s.PaneFlow(kPaneAllFields);
            if (!rec)
                s.Note(f, "Pick a record on the left (open a group first).", kDim, Font::Row);
            else if (!fc->ok)
                s.Note(f, "Can't read it: " + fc->error, kBad, Font::Row);
            else
            {
                int parity = 0;
                for (const api::FieldInfo& fi : fc->rows)
                {
                    if (fi.path == s.allPath)
                        selField = &fi;
                    const RectF r = s.RowRect(f, kListRowH - 2);
                    f.y += kListRowH - 2;
                    const std::string fid = "all:f:" + fi.path;
                    const bool selected = fi.path == s.allPath;
                    const float indent = 8.0f + fi.depth * 14.0f;
                    if (s.InView(kPaneAllFields, r))
                    {
                        canvas.Fill(r, selected ? kSelected : (fi.isValue && s.Hovered(fid)) ? kButton : ((parity & 1) ? kRowB : kRowA));
                        COLORREF lc = fi.isValue ? (fi.editable ? kText : kDim) : kAccent;
                        COLORREF vc = fi.changed ? kGood : fi.hasOverride ? kAccent : (fi.isValue ? kText : kDim);
                        std::string val = fi.isValue ? fi.text : (fi.note.empty() ? fi.text : fi.note + "  " + fi.text);
                        if (fi.isValue && fi.hasOverride && !fi.changed)
                            val += " -> " + Num(fi.overrideValue);
                        const float vw = std::min(200.0f, std::max(70.0f, canvas.TextWidth(val, Font::Small) + 6));
                        canvas.Text(fi.label, RectF{r.l + indent, r.t, r.r - vw - 10, r.b}, Font::Small, lc, DT_LEFT | DT_END_ELLIPSIS);
                        canvas.Text(val, RectF{r.r - vw - 6, r.t, r.r - 6, r.b}, Font::Small, vc, DT_RIGHT | DT_END_ELLIPSIS);
                        s.FocusFrame(r, fid);
                    }
                    ++parity;
                    if (fi.isValue)
                    {
                        Item& it = s.Add(fid, r, kPaneAllFields);
                        it.help = fi.label + "   " + fi.kindName + (fi.offset != 0xFFFFFFFFu ? Fmt("  +0x%X", fi.offset) : std::string()) +
                                  "   [" + fi.path + "]" + (fi.editable ? "" : "   read-only" + (fi.note.empty() ? "" : ": " + fi.note));
                        const api::FieldInfo copy = fi;
                        it.activate = [&s, copy] { s.SelectField(copy); };
                    }
                }
                if (fc->rows.empty())
                    s.Note(f, "This record has no fields.", kDim, Font::Row);
            }
            s.FinishPane(kPaneAllFields, f.y);
        }
        // editor
        s.BeginPane(kPaneAllEditor, ed);
        {
            canvas.Fill(ed, kRowA);
            Flow f = s.PaneFlow(kPaneAllEditor);
            f.x += 6;
            f.w -= 12;
            if (!rec || !selField)
            {
                s.Header(f, "Value editor");
                s.Note(f, rec ? "Pick a value in the middle list." : "Pick a record on the left, then a value in the middle.", kDim, Font::Row);
                s.Note(f, "A value you set here is a single value: it is saved in bpai_settings.ini, listed on the Changes page and "
                          "applied about once a second while the master switch is on. Clear puts the game's value back.");
            }
            else
            {
                const api::FieldInfo& fi = *selField;
                const uint64_t id = rec->id;
                const std::string key = Hex16(id) + ":" + fi.path;
                if (s.pendingFor != key)
                {
                    s.pendingFor = key;
                    s.SetPending(Impl::Effective(fi));
                }
                s.Note(f, fi.label, kAccent, Font::Header, 2);
                s.Note(f, std::string(rec->name) + "\n" + fi.kindName + (fi.offset != 0xFFFFFFFFu ? Fmt("  at +0x%X", fi.offset) : std::string()) +
                              "   code [" + fi.path + "]",
                       kDim, Font::Small, 2);
                std::string state;
                for (const api::OverrideInfo& o : s.src.GetOverrides())
                    if (o.id == id && o.path == fi.path)
                        state = o.state;
                std::string lines = "In the game now: " + fi.text;
                if (fi.changed)
                    lines += "\nThe game's own value: " + Num(fi.original);
                if (fi.hasOverride)
                    lines += "\nYour value: " + Num(fi.overrideValue) + (state.empty() ? "" : "  (" + state + ")");
                s.Note(f, lines, kText, Font::Row, 2);
                if (!fi.editable)
                    s.Note(f, "This value can't be changed here" + (fi.note.empty() ? std::string(".") : ": " + fi.note), kBad, Font::Row, 2);
                else
                {
                    f.y += 4;
                    // the new value
                    {
                        const RectF r = s.RowRect(f, 36);
                        f.y += 42;
                        const RectF box{r.l + 110, r.t, r.r - 2, r.b};
                        canvas.Text("New value", RectF{r.l + 2, r.t, box.l - 6, r.b}, Font::Row, kText, DT_LEFT);
                        const bool typing = s.textActive;
                        canvas.Fill(box, typing ? kSelected : s.Hovered("all:text") ? kButton : kBackground);
                        canvas.Frame(box, typing ? kAccent : kButton, 1.5f);
                        const std::string shown = typing ? s.text + "|" : s.textError ? "\"" + s.text + "\": not a number" : Num(s.pending);
                        canvas.Text(shown, RectF{box.l + 10, box.t, box.r - 10, box.b}, Font::Header, s.textError && !typing ? kBad : kText,
                                    DT_LEFT | DT_END_ELLIPSIS);
                        if (!typing && !s.textError && s.host == Host::Flat)
                            canvas.Text("click to type", RectF{box.l + 10, box.t, box.r - 10, box.b}, Font::Small, kDim, DT_RIGHT);
                        s.FocusFrame(box, "all:text");
                        Item& it = s.Add("all:text", box, kPaneAllEditor);
                        it.textBox = s.host == Host::Flat;
                        it.help = s.host == Host::Flat ? "Click (or Enter) and type a number; Enter sets it, Esc cancels" : "Use the buttons below";
                        double small, big;
                        Steps(fi.kind, fi.changed ? fi.original : fi.value, &small, &big);
                        const bool isInt = IsIntKind(fi.kind);
                        it.adjust = [&s, small, big, isInt](int dir) {
                            const double v = s.pending + (dir > 0 ? 1 : -1) * (std::abs(dir) >= 2 ? big : small);
                            s.SetPending(isInt ? std::round(v) : Clean(v));
                        };
                    }
                    auto buttonRow = [&](const char* const* labels, const std::function<void(int)>& fn, int count) {
                        const RectF r = s.RowRect(f, 32);
                        f.y += 38;
                        const float w = (f.w - (count - 1) * 6) / count;
                        for (int b = 0; b < count; ++b)
                        {
                            const RectF br{r.l + b * (w + 6), r.t, r.l + b * (w + 6) + w, r.b};
                            s.Button(br, std::string("all:b:") + labels[b], labels[b], kButton, [fn, b] { fn(b); }, kPaneAllEditor,
                                     std::string("Sets the new value: ") + labels[b]);
                        }
                    };
                    if (fi.kind == 0)
                    {
                        const char* labels[2] = {"false (0)", "true (1)"};
                        buttonRow(labels, [&s](int b) { s.SetPending(b); }, 2);
                    }
                    else
                    {
                        double small, big;
                        Steps(fi.kind, fi.changed ? fi.original : fi.value, &small, &big);
                        const bool isInt = IsIntKind(fi.kind);
                        const std::string l0 = "-" + Num(big), l1 = "-" + Num(small), l2 = "+" + Num(small), l3 = "+" + Num(big);
                        const char* steps[4] = {l0.c_str(), l1.c_str(), l2.c_str(), l3.c_str()};
                        const double deltas[4] = {-big, -small, small, big};
                        buttonRow(steps, [&s, deltas, isInt](int b) {
                            const double v = s.pending + deltas[b];
                            s.SetPending(isInt ? std::round(v) : Clean(v));
                        }, 4);
                        const char* factors[4] = {"x0.5", "x0.9", "x1.1", "x2"};
                        const double mul[4] = {0.5, 0.9, 1.1, 2.0};
                        buttonRow(factors, [&s, mul, isInt](int b) {
                            const double v = s.pending * mul[b];
                            s.SetPending(isInt ? std::round(v) : Clean(v));
                        }, 4);
                        const double game = fi.changed ? fi.original : fi.value;
                        const std::string g = "game " + Num(game);
                        const char* presets[3] = {g.c_str(), "0", "1"};
                        const double pv[3] = {game, 0.0, 1.0};
                        buttonRow(presets, [&s, pv](int b) { s.SetPending(pv[b]); }, 3);
                    }
                    f.y += 4;
                    {
                        const RectF r = s.RowRect(f, 38);
                        f.y += 44;
                        const float half = (f.w - 8) / 2;
                        const std::string setLabel = s.textActive && !s.text.empty() ? "Set " + s.text
                                                     : s.textError                     ? std::string("Set (not a number)")
                                                                                       : "Set " + Num(s.pending);
                        s.Button(RectF{r.l, r.t, r.l + half, r.b}, "all:apply", setLabel, kOn,
                                 [&s, id, fi] {
                                     // (a click outside the box already ended the typing: a text that wasn't a number
                                     // leaves textError set, and nothing is set)
                                     if (!s.CommitText(false))
                                     {
                                         s.Message("\"" + s.text + "\" is not a number: nothing set", kBad);
                                         return;
                                     }
                                     s.SetField(id, fi.path, s.pending);
                                 },
                                 kPaneAllEditor, "Sets this value as a single value (applied while the master switch is on)", true, true,
                                 Font::Header);
                        s.Button(RectF{r.l + half + 8, r.t, r.r, r.b}, "all:clear", "Clear my value", kButton,
                                 [&s, id, fi] { s.ClearField(id, fi.path); }, kPaneAllEditor,
                                 "Removes your single value: the game's value goes back", true, fi.hasOverride);
                    }
                    if (!enabled)
                        s.Note(f, "The master switch is OFF: values are kept and applied when you turn it on.", kAccent, Font::Small, 2);
                    if (rec->shared)
                        s.Note(f, "SHARED record: teammates and other NPCs both use it.", kAccent, Font::Small, 2);
                }
            }
            s.FinishPane(kPaneAllEditor, f.y);
        }
        break;
    }
    case kChanges:
    {
        s.BeginPane(kPaneChanges, content);
        Flow f = s.PaneFlow(kPaneChanges);
        int parity = 0;
        const std::vector<api::OverrideInfo> overrides = s.src.GetOverrides();
        s.Header(f, "Single values", Fmt("%d set", static_cast<int>(overrides.size())));
        s.Note(f, "A single value is one field of one record set to your number. They are saved in bpai_settings.ini and applied about "
                  "once a second while the master switch is on; if the game writes the field again, the mod writes it back -- after 3 "
                  "times in 30 s it stops and shows \"the game keeps resetting it\": the game's value stays until you set another value.");
        const bool confirming = s.Confirming("chg:clearall");
        if (!overrides.empty())
            s.ButtonRow(f, parity, "chg:clearall", confirming ? "Click again to clear them all" : "Clear all single values",
                        "the game's values go back at once",
                        [&s] {
                            if (s.Confirm("chg:clearall"))
                            {
                                s.src.ClearAllOverrides();
                                s.fields.clear();
                                s.recordsTick = 0;
                                s.Message("Every single value cleared", kGood);
                            }
                        },
                        "Removes every single value; the game's values go back at once.", confirming ? kDanger : kButton);
        else
            s.Note(f, "None set. Use the Teammates, Enemies or All fields page.", kDim, Font::Row);
        parity = 0;
        for (const api::OverrideInfo& o : overrides)
        {
            const RectF r = s.RowRect(f, kRowH);
            f.y += kRowH;
            const std::string oid = "chg:" + Hex16(o.id) + ":" + o.path;
            const RectF clearR{r.r - 8 - 70, r.t + 3, r.r - 8, r.b - 3};
            const RectF editR{clearR.l - 6 - 70, r.t + 3, clearR.l - 6, r.b - 3};
            if (s.InView(kPaneChanges, r))
            {
                canvas.Fill(r, (parity & 1) ? kRowB : kRowA);
                const COLORREF sc = o.applied ? kGood : (o.state == "master switch off" || o.state == "pending") ? kDim : kBad;
                canvas.Text(o.recordName + "." + o.label, RectF{r.l + 12, r.t, r.l + 560, r.b}, Font::Row, kText, DT_LEFT | DT_END_ELLIPSIS);
                canvas.Text("= " + Num(o.value), RectF{r.l + 570, r.t, r.l + 700, r.b}, Font::Row, kAccent, DT_LEFT | DT_END_ELLIPSIS);
                canvas.Text(o.state, RectF{r.l + 704, r.t, editR.l - 10, r.b}, Font::Small, sc, DT_LEFT | DT_END_ELLIPSIS);
                s.FocusFrame(r, oid);
            }
            ++parity;
            const uint64_t id = o.id;
            const std::string path = o.path;
            Item& it = s.Add(oid, r, kPaneChanges);
            it.help = o.recordName + "." + o.label + " = " + Num(o.value) + "  [" + Hex16(o.id) + ":" + o.path + "]  Enter: edit, Delete: clear";
            it.activate = [&s, id, path] { s.JumpToAll(id, path); };
            it.reset = [&s, id, path] { s.ClearField(id, path); };
            s.Button(editR, oid + ":edit", "Edit", kButton, [&s, id, path] { s.JumpToAll(id, path); }, kPaneChanges, it.help, false);
            s.Button(clearR, oid + ":clear", "Clear", kButton, [&s, id, path] { s.ClearField(id, path); }, kPaneChanges, it.help, false);
        }
        s.Header(f, "Group sliders");
        parity = 0;
        int set = 0;
        for (const api::ScaleInfo& si : scales)
            if (std::fabs(si.value - 1.0) > 1e-9)
            {
                ++set;
                scaleRow(f, parity, si);
            }
        if (!set)
            s.Note(f, "All at 1 (the game's values).", kDim, Font::Row);
        s.FinishPane(kPaneChanges, f.y);
        break;
    }
    default:
    {
        s.BeginPane(kPaneOptions, content);
        Flow f = s.PaneFlow(kPaneOptions);
        int parity = 0;
        s.Header(f, "In-game menu (flat screen)");
        {
            const std::string hk = s.src.Hotkey();
            int at = -1;
            for (int i = 0; i < kHotkeyPresetCount; ++i)
                if (_stricmp(kHotkeyPresets[i], hk.c_str()) == 0)
                    at = i;
            const std::string shown = s.capture && !s.captureProfile ? std::string("press a key...") : hk;
            s.ChoiceRow(f, parity, "opt:hotkey", "Open / close the menu", shown,
                        [&s, at](int dir) {
                            const int next = at < 0 ? 0 : (at + dir + kHotkeyPresetCount) % kHotkeyPresetCount;
                            s.capture = false;
                            s.src.SetHotkey(kHotkeyPresets[next]);
                            s.dirty = true;
                        },
                        "The key that opens and closes the in-game menu (default Ctrl+F10). < > pick a common one; \"Set by key press\" "
                        "takes the next key you press.",
                        s.host == Host::Flat ? (s.capture ? "Esc cancels" : "Set by key press") : nullptr,
                        [&s] {
                            s.capture = !s.capture || s.captureProfile;
                            s.captureProfile = false;
                            s.dirty = true;
                        },
                        s.capture && !s.captureProfile);
        }
        s.SliderRow(f, parity, "opt:menuscale", "Menu size", s.src.MenuScale(), settings::kMenuScaleMin, settings::kMenuScaleMax, 0.05, 1.0,
                    [&s](double v) { s.src.SetMenuScale(v); s.dirty = true; }, Fmt("%.0f%%", s.src.MenuScale() * 100.0),
                    "1 = 1200 x 760 at 1080p; it never grows past the game window", "", "Size of the in-game menu.");
        s.ToggleRow(f, parity, "opt:gamepad", "Controller navigation", "D-pad moves, A selects, B closes, LB / RB pages",
                    s.src.MenuGamepad(), [&s](bool on) { s.src.SetMenuGamepad(on); s.dirty = true; },
                    "Navigate the in-game menu with a controller too. The game still sees the controller while the menu is open.");
        s.ToggleRow(f, parity, "opt:block", "Keep mouse and keyboard away from the game", "while the menu is open",
                    s.src.BlockGameInput(), [&s](bool on) { s.src.SetBlockGameInput(on); s.dirty = true; },
                    "While the in-game menu is open the game gets no mouse movement, clicks or keys (so the camera doesn't turn and "
                    "your weapon doesn't fire). Turn off only if another mod has trouble with it.");
        s.Note(f, s.status.overlay);
        s.Note(f, s.status.input);
        s.Header(f, "SteamVR");
        parity = 0;
        // (Not from the tab itself: turning it off there would take away the menu it is shown in.)
        const bool vrHost = s.host == Host::Vr;
        s.ToggleRow(f, parity, "opt:vrtab", "AI Tuner tab in the SteamVR dashboard",
                    vrHost ? "change it from the in-game menu" : "while SteamVR runs in the game (Breakpoint VR)", s.src.VrTab(),
                    [&s](bool on) { s.src.SetVrTab(on); s.dirty = true; },
                    "Adds this menu as its own tab in the SteamVR dashboard, only while the VR mod has SteamVR running in the game. "
                    "Off: the in-game menu (hotkey) is the menu in VR too, drawn into the game image.",
                    !vrHost);
        s.Note(f, s.status.vr);
        s.Header(f, "Log");
        parity = 0;
        {
            const int level = std::min(2, std::max(0, s.src.LogLevel()));
            s.ChoiceRow(f, parity, "opt:log", "bpai.log detail", kLogLevels[level],
                        [&s, level](int dir) { s.src.SetLogLevel((level + dir + 3) % 3); s.dirty = true; },
                        "How much the mod writes to bpai.log (game folder). Normal is enough to report a problem.");
        }
        s.Note(f, "Files in the game folder: bpai_settings.ini (these settings, rewritten on every change), bpai.log and bpai_prev.log "
                  "(this and the last session), bpai_configs.txt (Write AI configs on the Main page), bpai_session.lock (while AI "
                  "Tuner values are in the game: the safe start).");
        s.Header(f, "About");
        s.Note(f, std::string("GRB AI Tuner ") + s.src.Version() +
                      ". Changes Ghost Recon Breakpoint's AI data in memory only: no game file is changed. Off by default; turning the "
                      "master switch off or Reset all puts every original value back, and quitting the game ends every change. If the "
                      "game ends while AI Tuner values are in it without its window closing normally (a crash), the next start has the "
                      "master switch off (safe start). To "
                      "start with everything off yourself: Enabled=0 in bpai_settings.ini. Play solo (or as the host) in PvE; never in "
                      "Ghost War (PvP).",
               kText, Font::Small);
        s.FinishPane(kPaneOptions, f.y);
        break;
    }
    }

    // ---- footer: a message, else the help of the item under the pointer / with the focus, else the hints ----
    {
        canvas.Clip(nullptr);
        const RectF r{kMargin, kFooterTop, kW - kMargin, kFooterBottom};
        canvas.Fill(RectF{0, kFooterTop - 3, kW, kH}, kTitleBar);
        std::string text;
        COLORREF col = kDim;
        if (now < s.messageUntil)
        {
            text = s.message;
            col = s.messageColor;
        }
        else
        {
            text = s.HoverHelpText();
            if (text.empty())
                text = s.host == Host::Flat
                           ? s.src.Hotkey() + " or Esc closes  |  wheel scrolls  |  arrows / Tab move, Enter selects, Left / Right change, "
                                              "Ctrl+Tab pages  |  controller: D-pad, A, B, LB / RB"
                           : "Point and click. The thumbstick scrolls the list under the pointer. Changes apply and save at once.";
        }
        canvas.Text(text, r, Font::Small, col, DT_LEFT | DT_END_ELLIPSIS);
    }

    canvas.Flush();
    s.c = nullptr;
    s.lastDraw = now;
    s.lastChange = change;
    s.dirty = false;
    // The rows may have moved under the pointer.
    s.UpdateHover();
    if (s.showFocus && !s.focus.empty() && !s.Find(s.focus))
        s.focus.clear();
}

// ======================================================================================================================
// Input
// ======================================================================================================================

void Menu::MouseMove(float x, float y)
{
    Impl& s = *m;
    s.mouseX = x;
    s.mouseY = y;
    s.mouseIn = x >= 0 && y >= 0 && x < kW && y < kH;
    if (s.dragPane >= 0)
    {
        Pane& p = s.panes[s.dragPane];
        const float max = std::max(0.0f, p.content - p.area.H());
        const float travel = p.track.H() - p.thumb.H();
        if (travel > 0.0f)
        {
            p.offset = std::min(max, std::max(0.0f, s.dragStartOffset + (y - s.dragStartY) * max / travel));
            s.dirty = true;
        }
        return;
    }
    if (!s.dragSlider.empty())
    {
        if (const Item* it = s.Find(s.dragSlider))
            if (it->drag && it->bar.W() > 0.0f)
            {
                const auto fn = it->drag;
                fn((x - it->bar.l) / it->bar.W());
                s.dirty = true;
            }
        return;
    }
    s.UpdateHover();
}

void Menu::MouseDown(float x, float y)
{
    Impl& s = *m;
    s.Refresh();
    MouseMove(x, y);
    s.showFocus = false;
    // A click outside the text box ends the typing (the value is kept as the new value, not applied).
    const Item* it = s.ItemAt(x, y);
    if (s.textActive && !(it && it->textBox))
        s.CommitText(false);
    for (int id : s.livePanes)
    {
        Pane& p = s.panes[id];
        if (!p.bar || !p.track.Contains(x, y))
            continue;
        if (p.thumb.Contains(x, y))
        {
            s.dragPane = id;
            s.dragStartY = y;
            s.dragStartOffset = p.offset;
        }
        else
            s.ScrollPane(id, (y < p.thumb.t ? -1.0f : 1.0f) * (p.area.H() - kRowH));
        s.dirty = true;
        return;
    }
    if (!it)
        return;
    s.focus = it->id;
    if (it->drag && it->bar.W() > 0.0f)
    {
        s.dragSlider = it->id;
        const auto fn = it->drag;
        s.stale = true;
        fn((x - it->bar.l) / it->bar.W());
        s.dirty = true;
        return;
    }
    s.Activate(*it);
}

void Menu::MouseUp(float x, float y)
{
    Impl& s = *m;
    (void)x;
    (void)y;
    if (s.dragPane >= 0 || !s.dragSlider.empty())
        s.dirty = true;
    s.dragPane = -1;
    s.dragSlider.clear();
}

void Menu::MouseLeave()
{
    Impl& s = *m;
    s.mouseIn = false;
    s.dragPane = -1;
    s.dragSlider.clear();
    s.UpdateHover();
}

void Menu::Wheel(float notches, float x, float y)
{
    Impl& s = *m;
    s.Refresh();
    int pane = s.PaneAt(x, y);
    if (pane < 0)
        pane = s.MainPane();
    s.ScrollPane(pane, -notches * kScrollStep);
    s.UpdateHover();
}

void Menu::Scroll(float amount)
{
    Impl& s = *m;
    int pane = -1;
    if (const Item* it = s.Find(s.focus))
        pane = it->pane;
    if (pane < 0 || !s.panes[pane].scrolls)
        pane = s.MainPane();
    s.ScrollPane(pane, -amount);
}

void Menu::Key(unsigned vk, unsigned mods)
{
    Impl& s = *m;
    s.Refresh();
    if (s.capture)
    {
        if (vk == VK_ESCAPE)
        {
            s.capture = false;
            s.captureProfile = false;
            s.dirty = true;
            return;
        }
        if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LSHIFT ||
            vk == VK_RSHIFT || vk == VK_LMENU || vk == VK_RMENU || vk == VK_LWIN || vk == VK_RWIN)
            return;
        const std::string text = settings::FormatHotkey(vk, mods);
        s.capture = false;
        if (s.captureProfile)
        {
            // (2026-12-20) the Behaviour tab's next-profile key
            s.captureProfile = false;
            if (_stricmp(text.c_str(), s.src.Hotkey().c_str()) == 0)
                s.Message("That key opens the menu: pick another one", kBad);
            else if (s.src.SetProfileHotkey(text))
                s.Message("Next-profile key: " + s.src.ProfileHotkey(), kGood);
            else
                s.Message("That key can't be used", kBad);
            s.dirty = true;
            return;
        }
        if (s.src.SetHotkey(text))
            s.Message("Menu hotkey: " + s.src.Hotkey(), kGood);
        else
            s.Message("That key can't be the hotkey", kBad);
        s.dirty = true;
        return;
    }
    if (s.textActive)
    {
        if (vk == VK_RETURN)
            s.CommitText(true);
        else if (vk == VK_ESCAPE)
        {
            s.textActive = false;
            s.textName = false;
            s.renaming.clear();
            s.dirty = true;
        }
        else if (vk == VK_BACK)
        {
            if (!s.text.empty())
                s.text.pop_back();
            s.dirty = true;
        }
        else if (vk == VK_DELETE)
        {
            s.text.clear();
            s.dirty = true;
        }
        return;
    }
    const bool ctrl = (mods & 1) != 0, shift = (mods & 2) != 0;
    switch (vk)
    {
    case VK_UP: Navigate(Nav::Up); break;
    case VK_DOWN: Navigate(Nav::Down); break;
    case VK_LEFT: Navigate(ctrl ? Nav::BigLeft : Nav::Left); break;
    case VK_RIGHT: Navigate(ctrl ? Nav::BigRight : Nav::Right); break;
    case VK_RETURN:
    case VK_SPACE: Navigate(Nav::Activate); break;
    case VK_ESCAPE: Navigate(Nav::Back); break;
    case VK_TAB: Navigate(ctrl ? (shift ? Nav::PrevPage : Nav::NextPage) : (shift ? Nav::Up : Nav::Down)); break;
    case VK_PRIOR: Navigate(ctrl ? Nav::PrevPage : Nav::PageUp); break;
    case VK_NEXT: Navigate(ctrl ? Nav::NextPage : Nav::PageDown); break;
    case VK_DELETE:
    case VK_BACK: Navigate(Nav::Reset); break;
    default:
        if (vk >= '1' && vk < '1' + kPageCount && !ctrl)
            s.SetPage(static_cast<int>(vk - '1'));
        break;
    }
}

void Menu::Char(wchar_t ch)
{
    Impl& s = *m;
    if (!s.textActive)
        return;
    if (s.textName)
    {
        // (2026-12-20) a profile name: printable characters
        if (ch >= 32 && ch < 127 && ch != ';' && ch != '[' && ch != ']' && ch != '=' && s.text.size() < 40)
            s.text.push_back(static_cast<char>(ch));
        s.dirty = true;
        return;
    }
    if (ch == ',')
        ch = '.';
    if ((ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '+' || ch == 'e' || ch == 'E')
    {
        if (s.text.size() < 24)
            s.text.push_back(static_cast<char>(ch));
        s.dirty = true;
    }
}

void Menu::Navigate(Nav nav)
{
    Impl& s = *m;
    s.Refresh();
    s.mouseIn = s.mouseIn && nav != Nav::Up && nav != Nav::Down; // (the keyboard took over: the footer shows the focus' help)
    const Item* it = s.Find(s.focus);
    switch (nav)
    {
    case Nav::Up: s.MoveFocus(-1); break;
    case Nav::Down: s.MoveFocus(1); break;
    case Nav::Left:
    case Nav::Right:
    case Nav::BigLeft:
    case Nav::BigRight:
    {
        s.showFocus = true;
        const int dir = nav == Nav::Left ? -1 : nav == Nav::Right ? 1 : nav == Nav::BigLeft ? -2 : 2;
        if (it && it->adjust)
        {
            const auto fn = it->adjust;
            s.stale = true;
            fn(dir);
        }
        else if (!it)
            s.SetPage(s.page + (dir > 0 ? 1 : -1));
        s.dirty = true;
        break;
    }
    case Nav::Activate:
        s.showFocus = true;
        if (it)
            s.Activate(*it);
        else
            s.MoveFocus(1);
        break;
    case Nav::Back:
        if (s.textActive)
        {
            s.textActive = false;
            s.textName = false;
            s.renaming.clear();
        }
        else if (s.capture)
        {
            s.capture = false;
            s.captureProfile = false;
        }
        else
            s.closeRequest = true;
        s.dirty = true;
        break;
    case Nav::PrevPage: s.SetPage(s.page - 1); break;
    case Nav::NextPage: s.SetPage(s.page + 1); break;
    case Nav::Reset:
        if (it && it->reset)
        {
            const auto fn = it->reset;
            s.stale = true;
            fn();
            s.dirty = true;
        }
        break;
    case Nav::PageUp:
    case Nav::PageDown:
    {
        int pane = it && it->pane >= 0 ? it->pane : s.MainPane();
        if (!s.panes[pane].scrolls)
            pane = s.MainPane();
        s.ScrollPane(pane, (nav == Nav::PageUp ? -1.0f : 1.0f) * (s.panes[pane].area.H() - kRowH));
        break;
    }
    }
}

bool Menu::NeedsRedraw()
{
    Impl& s = *m;
    const ULONGLONG now = GetTickCount64();
    if (s.dirty || now - s.lastDraw >= kRefreshMs)
        return true;
    if (s.src.ChangeCounter() != s.lastChange && now - s.lastDraw >= 100)
        return true;
    if (s.messageUntil && now >= s.messageUntil && now - s.messageUntil < 1000)
        return true;
    return false;
}

void Menu::Invalidate() { m->dirty = true; }

bool Menu::TakeCloseRequest()
{
    const bool r = m->closeRequest;
    m->closeRequest = false;
    return r;
}

bool Menu::TextActive() const { return m->textActive; }
bool Menu::Dragging() const { return m->dragPane >= 0 || !m->dragSlider.empty(); }
bool Menu::CapturingHotkey() const { return m->capture; }

void Menu::SetHostStatus(const HostStatus& status)
{
    Impl& s = *m;
    if (status.overlay != s.status.overlay || status.input != s.status.input || status.vr != s.status.vr)
    {
        s.status = status;
        if (s.page == kOptions)
            s.dirty = true;
    }
}

void Menu::OnOpened()
{
    Impl& s = *m;
    s.closeRequest = false;
    s.dirty = true;
    s.recordsTick = 0;
    s.fields.clear();
}

void Menu::OnClosed()
{
    Impl& s = *m;
    s.textActive = false;
    s.textName = false;
    s.renaming.clear();
    s.capture = false;
    s.captureProfile = false;
    s.dragPane = -1;
    s.dragSlider.clear();
    s.mouseIn = false;
    s.hover.clear();
}

std::string Menu::HoverHelp() const { return m->HoverHelpText(); }
int Menu::PageIndex() const { return m->page; }
void Menu::SetPage(int page) { m->SetPage(page); }
void Menu::Notify(const std::string& text) { m->Message(text, kGood); }

} // namespace bpai::ui
