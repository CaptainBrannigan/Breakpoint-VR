#include "dashboard.h"

#include "log.h"
#include "perf.h"
#include "settings.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>
#include <d3d11.h>
#ifdef small
#undef small // (rpcndr.h, via d3d11.h, defines small as char; DrawMenu has a font of that name)
#endif

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace bpvr::dashboard {
namespace {

constexpr int kWidth = 2400, kHeight = 1200, kThumbSize = 256;
constexpr int kTitleHeight = 80, kColumnCount = 3;
constexpr int kColumnX[kColumnCount] = {30, 815, 1600};
constexpr int kColumnWidth = 755;
constexpr int kHeaderHeight = 42, kRowHeight = 36, kButtonWidth = 52, kButtonGap = 6, kToggleWidth = 120;
constexpr int kLockWidth = 96, kResetWidth = 72; // (2026-12-14) the inline LOCK / RESET buttons (settings::Entry::lock / reset)
// SUB-SECTIONS (settings::GroupIsSub, 2026-12-23, DASHBOARD REORGANISED): a smaller heading, the heading and rows indented; back in
// the parent group after one, no second heading.
constexpr int kSubHeaderHeight = 34, kSubIndent = 28;
const char* const kColumnTitles[kColumnCount] = {"Technical", "Body", "Weapons and in-game"};
// Each column scrolls on its own when its settings don't fit: the thumbstick / wheel over it, or its scroll bar (drag
// the thumb, click the track to page).
constexpr int kContentTop = kTitleHeight + kHeaderHeight + 6, kContentBottom = kHeight - 10;
constexpr int kVisibleHeight = kContentBottom - kContentTop;
constexpr int kScrollBarWidth = 26, kScrollGap = 10, kScrollStep = 3 * kRowHeight, kMinThumb = 60;

std::mutex g_mutex;
std::atomic<bool> g_stop{false};
std::thread g_thread;
::vr::IVROverlay* g_overlay = nullptr;
::vr::VROverlayHandle_t g_main = ::vr::k_ulOverlayHandleInvalid, g_thumb = ::vr::k_ulOverlayHandleInvalid;

struct HitBox
{
    RECT rect;
    int index; // settings entry
    int steps;
};
std::vector<HitBox> g_hits;
int g_hover = -1;
RECT g_clip{0, 0, kWidth, kHeight}; // the area buttons are drawn in (their hit boxes are cut to it)
float g_mouseX = -1.0f, g_mouseY = -1.0f;

struct ScrollState
{
    int offset = 0;  // px the column is scrolled down
    int content = 0; // its height at the last draw
    bool shown = false;
    RECT track{}, thumb{};
    float pxPerThumbPx = 0.0f; // scroll offset per pixel of thumb movement
};
ScrollState g_scroll[kColumnCount];
int g_dragColumn = -1;
// (2026-12-30) the dashboard's 10 s status while open (ThreadProc only)
struct Diag
{
    unsigned long long since = 0;
    int draws = 0, sent = 0, same = 0, failed = 0, lastError = 0, moves = 0, presses = 0, scrolls = 0;
    double drawMaxMs = 0.0;
};
Diag g_diag;
float g_dragStartY = 0.0f;
int g_dragStartOffset = 0;

int Clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
int MaxScroll(int col)
{
    const int over = g_scroll[col].content - kVisibleHeight;
    return over > 0 ? over : 0;
}
bool Inside(const RECT& r, float x, float y)
{
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// UPLOAD OUTSIDE THE OVERLAY LOCK (2026-12-15, review DASH-1). The tab's 2400x1200 image went up with SetOverlayRaw --
// 11.5 MB through SteamVR -- while holding the overlay mutex, which the VR submit loop takes every frame: while the tab was
// open, every redraw (each 500 ms, each hover change, click and scroll) held the headset's submits back. Now:
//  - an image the same as the last one uploaded isn't uploaded again (the 500 ms redraws mostly are);
//  - the image goes into a texture of the tab's own D3D11 device (two shared textures in turn, as skelview.cpp does) and
//    only the hand-over, SetOverlayTexture, is under the lock; SetOverlayRaw stays the fallback when no device can be made.
struct OverlayGpu
{
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D* tex[2] = {};
    ID3D11Query* done = nullptr; // (2026-12-30: the copy's GPU completion, waited for before the hand-over)
    int next = 0;
    bool tried = false, ok = false;
    unsigned waits = 0, timeouts = 0;
    double waitMaxMs = 0.0;
    bool Init(int w, int h)
    {
        if (tried)
            return ok;
        tried = true;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &device, nullptr, &context)))
        {
            BPVR_LOG("dashboard tab: no D3D11 device of its own -- uploads stay SetOverlayRaw");
            return false;
        }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = static_cast<UINT>(w);
        d.Height = static_cast<UINT>(h);
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        for (ID3D11Texture2D*& t : tex)
            if (FAILED(device->CreateTexture2D(&d, nullptr, &t)))
            {
                BPVR_LOG("dashboard tab: overlay textures NOT made -- uploads stay SetOverlayRaw");
                Release();
                return false;
            }
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        if (FAILED(device->CreateQuery(&qd, &done)))
            done = nullptr; // (no wait: as before)
        ok = true;
        return true;
    }
    // (2026-12-30, user, Vulkan build: the tab's picture flipped between two states -- "I saw the button popping off and on", a scroll
    // bar "stuck between two thresholds", clicks landing on rows other than the ones drawn there. The copy into the shared texture was
    // only flushed, not finished, when SteamVR was handed it; under a busy GPU SteamVR took the texture's OLD contents -- the picture
    // from two uploads before. Now the copy is finished first, up to 100 ms, outside the overlay lock.)
    void WaitCopy()
    {
        if (!done)
            return;
        context->End(done);
        const long long t0 = perf::Now();
        double ms = 0.0;
        while (context->GetData(done, nullptr, 0, 0) == S_FALSE)
        {
            ms = perf::ToMs(perf::Now() - t0);
            if (ms > 100.0)
            {
                ++timeouts;
                break;
            }
            Sleep(0);
        }
        ++waits;
        waitMaxMs = ms > waitMaxMs ? ms : waitMaxMs;
    }
    void Release()
    {
        if (done)
        {
            done->Release();
            done = nullptr;
        }
        for (ID3D11Texture2D*& t : tex)
            if (t)
            {
                t->Release();
                t = nullptr;
            }
        if (context)
            context->Release();
        if (device)
            device->Release();
        context = nullptr;
        device = nullptr;
        ok = false;
    }
};

class Canvas
{
public:
    Canvas(int w, int h) : m_w(w), m_h(h)
    {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        m_dc = CreateCompatibleDC(nullptr);
        m_bitmap = CreateDIBSection(m_dc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&m_bits), nullptr, 0);
        if (m_dc && m_bitmap)
            m_old = SelectObject(m_dc, m_bitmap);
        SetBkMode(m_dc, TRANSPARENT);
        m_rgba.resize(static_cast<size_t>(w) * h * 4);
    }
    ~Canvas()
    {
        if (m_old)
            SelectObject(m_dc, m_old);
        if (m_bitmap)
            DeleteObject(m_bitmap);
        if (m_dc)
            DeleteDC(m_dc);
    }
    bool Ok() const { return m_dc && m_bitmap && m_bits; }
    void Fill(const RECT& r, COLORREF c)
    {
        HBRUSH b = CreateSolidBrush(c);
        FillRect(m_dc, &r, b);
        DeleteObject(b);
    }
    void Text(const char* t, RECT r, HFONT f, COLORREF c, UINT format)
    {
        HGDIOBJ old = SelectObject(m_dc, f);
        SetTextColor(m_dc, c);
        DrawTextA(m_dc, t, -1, &r, format | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(m_dc, old);
    }
    int TextWidth(const char* t, HFONT f)
    {
        HGDIOBJ old = SelectObject(m_dc, f);
        SIZE size{};
        GetTextExtentPoint32A(m_dc, t, static_cast<int>(strlen(t)), &size);
        SelectObject(m_dc, old);
        return size.cx;
    }
    // Drawing is cut to r from here on; nullptr = the whole canvas again.
    void Clip(const RECT* r)
    {
        if (!r)
        {
            SelectClipRgn(m_dc, nullptr);
            return;
        }
        HRGN region = CreateRectRgnIndirect(r);
        SelectClipRgn(m_dc, region);
        DeleteObject(region);
    }
    // gpu: the tab's own textures (UPLOAD OUTSIDE THE OVERLAY LOCK); null or not made = SetOverlayRaw under the lock.
    // (2026-12-30, the dashboard-stops-responding diagnosis) -1: the same image as last time (nothing sent), else SteamVR's answer
    // (2026-12-30) The next Upload sends its picture even when it equals the last one -- the tab was hidden and shown again, and
    // SteamVR may no longer show what it had.
    void ForceNext() { m_last.clear(); }
    int Upload(::vr::VROverlayHandle_t handle, OverlayGpu* gpu = nullptr)
    {
        GdiFlush();
        const uint8_t* s = m_bits;
        uint8_t* d = m_rgba.data();
        for (size_t i = 0, n = static_cast<size_t>(m_w) * m_h; i < n; ++i, s += 4, d += 4)
        {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = 255;
        }
        // (the same image as the last upload: nothing to send)
        if (m_last.size() == m_rgba.size() && memcmp(m_last.data(), m_rgba.data(), m_rgba.size()) == 0)
            return -1;
        m_last = m_rgba;
        if (gpu && gpu->Init(m_w, m_h))
        {
            ID3D11Texture2D* t = gpu->tex[gpu->next];
            gpu->next ^= 1;
            gpu->context->UpdateSubresource(t, 0, nullptr, m_rgba.data(), static_cast<UINT>(m_w) * 4, 0);
            gpu->WaitCopy(); // (finished before SteamVR is handed it: above)
            ::vr::Texture_t vt{t, ::vr::TextureType_DirectX, ::vr::ColorSpace_Auto};
            std::lock_guard<std::mutex> lock(g_mutex);
            const ::vr::EVROverlayError e = g_overlay->SetOverlayTexture(handle, &vt);
            if (e != ::vr::VROverlayError_None)
                m_last.clear(); // (not shown: sent again next time)
            return static_cast<int>(e);
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        const ::vr::EVROverlayError e = g_overlay->SetOverlayRaw(handle, m_rgba.data(), m_w, m_h, 4);
        if (e != ::vr::VROverlayError_None)
            m_last.clear();
        return static_cast<int>(e);
    }

private:
    int m_w, m_h;
    HDC m_dc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HGDIOBJ m_old = nullptr;
    uint8_t* m_bits = nullptr;
    std::vector<uint8_t> m_rgba;
    std::vector<uint8_t> m_last; // (the last image uploaded)
};

HFONT MakeFont(int height, int weight)
{
    return CreateFontA(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH, "Segoe UI");
}

const COLORREF kBackground = RGB(22, 24, 28), kRowA = RGB(30, 33, 38), kRowB = RGB(36, 39, 45), kText = RGB(230, 232, 236),
               kDim = RGB(150, 156, 166), kButton = RGB(58, 63, 72), kHover = RGB(80, 118, 170), kOn = RGB(46, 125, 72),
               kAccent = RGB(214, 170, 72), kThumb = RGB(96, 104, 118);

void DrawButton(Canvas& c, const RECT& r, const char* text, HFONT f, COLORREF color, int index, int steps)
{
    RECT hit;
    if (!IntersectRect(&hit, &r, &g_clip))
        return; // scrolled out of sight
    const int mine = static_cast<int>(g_hits.size());
    g_hits.push_back(HitBox{hit, index, steps});
    c.Fill(r, mine == g_hover ? kHover : color);
    c.Text(text, r, f, kText, DT_CENTER);
}

// SUB-SECTIONS: the heading a group change gets -- 0 none (untitled, or back in the parent after a sub-section), 1 a group's,
// 2 a sub-section's. parent = the last group that isn't a sub-section, in this column.
int HeadingKind(const char* last, const char* parent, const char* group)
{
    if (!group[0])
        return 0; // (untitled: no header)
    if (settings::GroupIsSub(group))
        return 2;
    if (last && settings::GroupIsSub(last) && parent && strcmp(parent, group) == 0)
        return 0;
    return 1;
}

// Each column's height: a header per group, a row per setting (the same walk DrawMenu does).
void MeasureColumns()
{
    const char* lastGroup[kColumnCount] = {};
    const char* parentGroup[kColumnCount] = {};
    int gridPos[kColumnCount] = {};
    for (ScrollState& s : g_scroll)
        s.content = 0;
    for (int i = 0, n = settings::EntryCount(); i < n; ++i)
    {
        if (!settings::EntryVisible(i)) // (VIEW PROFILES: hidden in this profile)
            continue;
        const settings::Entry& e = settings::EntryAt(i);
        const int col = static_cast<int>(e.column);
        if (!lastGroup[col] || strcmp(lastGroup[col], e.group) != 0)
        {
            const int heading = HeadingKind(lastGroup[col], parentGroup[col], e.group);
            g_scroll[col].content += heading == 1 ? kHeaderHeight : heading == 2 ? kSubHeaderHeight : 0;
            if (!settings::GroupIsSub(e.group))
                parentGroup[col] = e.group;
            lastGroup[col] = e.group;
            gridPos[col] = 0;
        }
        if (e.grid > 0 && e.kind == settings::Kind::Toggle)
        {
            // A grid cell: a new row every e.grid cells.
            if (gridPos[col]++ % e.grid == 0)
                g_scroll[col].content += kRowHeight;
            continue;
        }
        gridPos[col] = 0;
        g_scroll[col].content += kRowHeight;
    }
    for (int col = 0; col < kColumnCount; ++col)
    {
        g_scroll[col].offset = Clamp(g_scroll[col].offset, 0, MaxScroll(col));
        g_scroll[col].shown = MaxScroll(col) > 0;
    }
}

void DrawScrollBar(Canvas& c, int col)
{
    ScrollState& s = g_scroll[col];
    if (!s.shown)
        return;
    const int right = kColumnX[col] + kColumnWidth;
    s.track = RECT{right - kScrollBarWidth, kContentTop, right, kContentBottom};
    c.Fill(s.track, kRowA);
    int thumbHeight = kVisibleHeight * kVisibleHeight / s.content;
    if (thumbHeight < kMinThumb)
        thumbHeight = kMinThumb;
    const int travel = kVisibleHeight - thumbHeight;
    const int top = kContentTop + (travel > 0 ? travel * s.offset / MaxScroll(col) : 0);
    s.thumb = RECT{s.track.left + 3, top, s.track.right - 3, top + thumbHeight};
    s.pxPerThumbPx = travel > 0 ? static_cast<float>(MaxScroll(col)) / travel : 0.0f;
    const bool active = g_dragColumn == col || Inside(s.thumb, g_mouseX, g_mouseY);
    c.Fill(s.thumb, active ? kHover : kThumb);
}

void DrawMenu(Canvas& c)
{
    static HFONT title = MakeFont(34, FW_BOLD), column = MakeFont(28, FW_BOLD), header = MakeFont(24, FW_BOLD),
                 row = MakeFont(22, FW_NORMAL), small = MakeFont(18, FW_NORMAL), subHeader = MakeFont(21, FW_BOLD);
    g_hits.clear();
    MeasureColumns();
    RECT all{0, 0, kWidth, kHeight};
    c.Clip(nullptr);
    g_clip = all;
    c.Fill(all, kBackground);
    RECT t{kColumnX[0], 0, kWidth - 30, kTitleHeight};
    c.Text("Breakpoint VR settings", t, title, kAccent, DT_LEFT);
    // RESTART BANNER (2026-12-23, settings.h RestartReasons): yellow across the top while anything needs a game restart.
    char restart[256];
    settings::RestartReasons(restart, sizeof(restart));
    if (restart[0])
    {
        RECT band{kColumnX[0] + 400, 6, kWidth - 20, kTitleHeight - 6};
        c.Fill(band, RGB(255, 205, 0));
        char text[320];
        snprintf(text, sizeof(text), "  RESTART THE GAME TO APPLY: %s", restart);
        c.Text(text, band, header, RGB(0, 0, 0), DT_LEFT);
    }
    else
    {
        RECT hint{kColumnX[0] + 420, 0, kWidth - 30, kTitleHeight};
        c.Text("Changes apply and save immediately. A long column scrolls: thumbstick over it, or its bar", hint, small, kDim,
               DT_LEFT);
    }

    int y[kColumnCount];
    int width[kColumnCount];
    RECT area[kColumnCount];
    const char* lastGroup[kColumnCount] = {};
    const char* parentGroup[kColumnCount] = {}; // (SUB-SECTIONS)
    int parity[kColumnCount] = {};
    int gridPos[kColumnCount] = {}, gridTop[kColumnCount] = {};
    for (int col = 0; col < kColumnCount; ++col)
    {
        RECT r{kColumnX[col], kTitleHeight, kColumnX[col] + kColumnWidth, kTitleHeight + kHeaderHeight};
        c.Text(kColumnTitles[col], r, column, kText, DT_LEFT);
        y[col] = kContentTop - g_scroll[col].offset;
        width[col] = kColumnWidth - (g_scroll[col].shown ? kScrollBarWidth + kScrollGap : 0);
        area[col] = RECT{kColumnX[col], kContentTop, kColumnX[col] + width[col], kContentBottom};
    }
    for (int i = 0, n = settings::EntryCount(); i < n; ++i)
    {
        if (!settings::EntryVisible(i)) // (VIEW PROFILES: hidden in this profile)
            continue;
        const settings::Entry& e = settings::EntryAt(i);
        const int col = static_cast<int>(e.column);
        // (SUB-SECTIONS: a sub-section's heading and rows indented)
        const int indent = settings::GroupIsSub(e.group) ? kSubIndent : 0;
        const int x = kColumnX[col] + indent;
        const int w = width[col] - indent;
        c.Clip(&area[col]);
        g_clip = area[col];
        if (!lastGroup[col] || strcmp(lastGroup[col], e.group) != 0)
        {
            // (an untitled group -- the view profile's -- has no header; nor the parent group again after a sub-section)
            const int heading = HeadingKind(lastGroup[col], parentGroup[col], e.group);
            const int hh = heading == 1 ? kHeaderHeight : heading == 2 ? kSubHeaderHeight : 0;
            RECT h{x, y[col] + 6, x + w, y[col] + hh};
            if (heading != 0 && h.bottom > kContentTop && h.top < kContentBottom)
                c.Text(e.group, h, heading == 2 ? subHeader : header, kAccent, DT_LEFT);
            y[col] += hh;
            if (!settings::GroupIsSub(e.group))
                parentGroup[col] = e.group;
            lastGroup[col] = e.group;
            parity[col] = 0;
            gridPos[col] = 0;
        }
        if (e.grid > 0 && e.kind == settings::Kind::Toggle)
        {
            // GRID CELL (settings::Entry::grid): the label is the button, lit when on.
            const int k = gridPos[col]++ % e.grid;
            if (k == 0)
            {
                gridTop[col] = y[col];
                y[col] += kRowHeight;
                RECT row{x, gridTop[col], x + w, gridTop[col] + kRowHeight};
                if (row.bottom > kContentTop && row.top < kContentBottom)
                    c.Fill(row, (parity[col]++ & 1) ? kRowB : kRowA);
            }
            const int top = gridTop[col] + 3, bottom = gridTop[col] + kRowHeight - 3;
            if (bottom <= kContentTop || top >= kContentBottom)
                continue;
            const int inner = w - 20, cell = (inner - (e.grid - 1) * kButtonGap) / e.grid;
            const int left = x + 12 + k * (cell + kButtonGap);
            RECT b{left, top, left + cell, bottom};
            const bool on = settings::ValueOf(e) != 0.0f;
            DrawButton(c, b, e.label, row, on ? kOn : kButton, i, 1);
            continue;
        }
        gridPos[col] = 0;
        RECT r{x, y[col], x + w, y[col] + kRowHeight};
        y[col] += kRowHeight;
        const COLORREF shade = (parity[col]++ & 1) ? kRowB : kRowA;
        if (r.bottom <= kContentTop || r.top >= kContentBottom)
            continue;
        c.Fill(r, shade);
        const int right = x + w - 8, top = r.top + 3, bottom = r.bottom - 3;
        if (e.kind == settings::Kind::Button)
        {
            RECT b{x + 12, top, right, bottom};
            DrawButton(c, b, e.label, row, kButton, i, 0);
            continue;
        }
        if (e.kind == settings::Kind::Choice)
        {
            // [<] name [>] (MOHW's weapon profile row): steps through the choices, wrapping.
            RECT label{x + 12, r.top, x + 200, r.bottom};
            c.Text(e.label, label, row, kText, DT_LEFT | DT_END_ELLIPSIS);
            RECT next{right - kButtonWidth, top, right, bottom};
            RECT prev{x + 200, top, x + 200 + kButtonWidth, bottom};
            RECT name{prev.right + 8, r.top, next.left - 8, r.bottom};
            const int v = static_cast<int>(settings::ValueOf(e)) - static_cast<int>(e.min);
            DrawButton(c, prev, "<", row, kButton, i, -1);
            const char* choice = e.choices ? e.choices[v] : "?";
            // CHOICE ROW NOTES (2026-12-18 review). Why: Choice rows drew no note, so a row's state note ("TAA jitter (two
            // views)": "needs 'TAA history per eye' on", "waiting for the TAA object"; the AER jitter, cutscene and hand-off rows'
            // too) was written but never seen, and a setting that wasn't acting looked like it did nothing. What: with a note,
            // the choice name sits left after "<" and the note (dimmed, small, cut with an ellipsis) fills the space up to ">";
            // without one the row is drawn as before (the name centred). The label column is too narrow for it (long labels end
            // at x + 200). How verified: built; the dashboard (untested in game).
            const int noteLeft = name.left + c.TextWidth(choice, row) + 16;
            if (e.note && e.note[0] && noteLeft + 40 < name.right)
            {
                c.Text(choice, name, row, kAccent, DT_LEFT | DT_END_ELLIPSIS);
                RECT note{noteLeft, r.top, name.right, r.bottom};
                c.Text(e.note, note, small, kDim, DT_RIGHT | DT_END_ELLIPSIS);
            }
            else
                c.Text(choice, name, row, kAccent, DT_CENTER | DT_END_ELLIPSIS);
            DrawButton(c, next, ">", row, kButton, i, 1);
            continue;
        }
        // Label from the left, the control on the right; the note (dimmed) in whatever space is left between them.
        const float v = settings::ValueOf(e);
        const bool toggle = e.kind == settings::Kind::Toggle;
        const int buttonsLeft = toggle ? right - kToggleWidth : right - 4 * kButtonWidth - 3 * kButtonGap;
        char value[64] = "";
        if (!toggle)
            snprintf(value, sizeof(value), "%.*f %s", e.kind == settings::Kind::Float ? e.decimals : 0, v, e.unit);
        // INLINE CONTROLS (settings::Entry::lock / reset): left of the step buttons; the value moves left of them.
        // (2026-12-23, settings::Entry::lockIsToggle: the lock is the row's own ON / OFF, drawn left of the value instead.)
        const bool hasOnOff = !toggle && e.lock && e.lockIsToggle;
        const bool hasLock = !toggle && e.lock && !e.lockIsToggle, hasReset = !toggle && e.reset;
        const int controlsLeft = buttonsLeft - (hasLock ? kLockWidth + kButtonGap : 0) - (hasReset ? kResetWidth + kButtonGap : 0);
        const int valueLeft = toggle ? buttonsLeft : controlsLeft - 12 - c.TextWidth(value, row);
        const int labelRight = hasOnOff ? valueLeft - 12 - kToggleWidth : valueLeft; // (left of the ON / OFF when there is one)
        RECT label{x + 12, r.top, labelRight - 12, r.bottom};
        c.Text(e.label, label, row, kText, DT_LEFT | DT_END_ELLIPSIS);
        const int labelEnd = x + 12 + c.TextWidth(e.label, row);
        if (e.note && labelEnd + 20 < labelRight - 16)
        {
            RECT note{labelEnd + 20, r.top, labelRight - 16, r.bottom};
            c.Text(e.note, note, small, kDim, DT_RIGHT | DT_END_ELLIPSIS);
        }
        if (hasOnOff)
        {
            RECT ob{labelRight, top, labelRight + kToggleWidth, bottom};
            DrawButton(c, ob, *e.lock ? "ON" : "OFF", row, *e.lock ? kOn : kButton, i, settings::kStepLock);
        }
        if (toggle)
        {
            RECT b{buttonsLeft, top, right, bottom};
            DrawButton(c, b, v != 0.0f ? "ON" : "OFF", row, v != 0.0f ? kOn : kButton, i, 1);
            continue;
        }
        RECT valueRect{valueLeft, r.top, controlsLeft - 12, r.bottom};
        {
            int cx = controlsLeft;
            if (hasLock)
            {
                RECT lr{cx, top, cx + kLockWidth, bottom};
                DrawButton(c, lr, *e.lock ? "LOCKED" : "LOCK", row, *e.lock ? kOn : kButton, i, settings::kStepLock);
                cx += kLockWidth + kButtonGap;
            }
            if (hasReset)
            {
                RECT rr{cx, top, cx + kResetWidth, bottom};
                DrawButton(c, rr, "RESET", row, kButton, i, settings::kStepReset);
            }
        }
        c.Text(value, valueRect, row, hasOnOff && !*e.lock ? kDim : kText, DT_RIGHT); // (dimmed while its inline toggle is off)
        const char* labels[4] = {"--", "-", "+", "++"};
        const int steps[4] = {-e.bigStep, -1, 1, e.bigStep}; // settings::Entry::bigStep (10 unless set)
        for (int b = 0; b < 4; ++b)
        {
            const int left = buttonsLeft + b * (kButtonWidth + kButtonGap);
            RECT br{left, top, left + kButtonWidth, bottom};
            DrawButton(c, br, labels[b], row, kButton, i, steps[b]);
        }
    }
    c.Clip(nullptr);
    g_clip = all;
    for (int col = 0; col < kColumnCount; ++col)
        DrawScrollBar(c, col);
}

// The mouse moved / clicked at (px, py) with y from the top. True when the scroll bars took it.
bool ScrollMouse(int eventType, float px, float py)
{
    if (eventType == ::vr::VREvent_MouseButtonUp)
    {
        const bool was = g_dragColumn >= 0;
        g_dragColumn = -1;
        return was;
    }
    // (2026-12-30, user: "The steam overlay seems to be getting locked on all input going to a scroll bar, and once that happens it never
    // goes back" -- a thumb drag ends only at a button-up, and SteamVR doesn't always send one (the overlay hidden mid-drag, the laser
    // off it): a NEW press while dragging means the button was let go unseen -- the drag ends there and the press is handled as a press)
    if (g_dragColumn >= 0 && eventType == ::vr::VREvent_MouseButtonDown)
        g_dragColumn = -1;
    if (g_dragColumn >= 0)
    {
        if (eventType == ::vr::VREvent_MouseMove)
        {
            const ScrollState& s = g_scroll[g_dragColumn];
            const int offset = g_dragStartOffset + static_cast<int>((py - g_dragStartY) * s.pxPerThumbPx);
            g_scroll[g_dragColumn].offset = Clamp(offset, 0, MaxScroll(g_dragColumn));
        }
        return true;
    }
    if (eventType != ::vr::VREvent_MouseButtonDown)
        return false;
    for (int col = 0; col < kColumnCount; ++col)
    {
        ScrollState& s = g_scroll[col];
        if (!s.shown || !Inside(s.track, px, py))
            continue;
        if (Inside(s.thumb, px, py))
        {
            g_dragColumn = col;
            g_dragStartY = py;
            g_dragStartOffset = s.offset;
        }
        else // the track above / below the thumb: a page
            s.offset = Clamp(s.offset + (py < s.thumb.top ? -1 : 1) * (kVisibleHeight - kRowHeight), 0, MaxScroll(col));
        return true;
    }
    return false;
}

// A wheel / thumbstick notch: scrolls the column under the laser.
void ScrollWheel(float ydelta)
{
    for (int col = 0; col < kColumnCount; ++col)
        if (g_mouseX >= kColumnX[col] && g_mouseX < kColumnX[col] + kColumnWidth && g_scroll[col].shown)
            g_scroll[col].offset =
                Clamp(g_scroll[col].offset - static_cast<int>(ydelta * kScrollStep), 0, MaxScroll(col));
}

int HitTest(float px, float py)
{
    for (int i = 0; i < static_cast<int>(g_hits.size()); ++i)
    {
        const RECT& r = g_hits[i].rect;
        if (px >= r.left && px < r.right && py >= r.top && py < r.bottom)
            return i;
    }
    return -1;
}

void ThreadProc()
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ::vr::EVROverlayError e = g_overlay->CreateDashboardOverlay("bpvr.settings", "Breakpoint VR", &g_main, &g_thumb);
        BPVR_LOG("dashboard tab: %d", e);
        if (e != ::vr::VROverlayError_None)
            return;
        g_overlay->SetOverlayWidthInMeters(g_main, 3.0f);
        g_overlay->SetOverlayInputMethod(g_main, ::vr::VROverlayInputMethod_Mouse);
        ::vr::HmdVector2_t scale{static_cast<float>(kWidth), static_cast<float>(kHeight)};
        g_overlay->SetOverlayMouseScale(g_main, &scale);
        g_overlay->SetOverlayFlag(g_main, ::vr::VROverlayFlags_SendVRDiscreteScrollEvents, true);
    }
    Canvas menu(kWidth, kHeight), thumb(kThumbSize, kThumbSize);
    if (!menu.Ok() || !thumb.Ok())
        return;
    {
        HFONT big = MakeFont(56, FW_BOLD);
        RECT all{0, 0, kThumbSize, kThumbSize}, top{0, 40, kThumbSize, 128}, bottom{0, 124, kThumbSize, 216};
        thumb.Fill(all, kBackground);
        thumb.Text("BREAKPOINT", top, MakeFont(34, FW_BOLD), kAccent, DT_CENTER);
        thumb.Text("VR", bottom, big, kText, DT_CENTER);
        thumb.Upload(g_thumb);
    }
    OverlayGpu gpu; // (UPLOAD OUTSIDE THE OVERLAY LOCK: made at the first upload, on this thread)
    bool dirty = true;
    unsigned long long lastDraw = 0;
    while (!g_stop.load())
    {
        ::vr::VREvent_t ev;
        for (;;)
        {
            bool got;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                got = g_overlay->PollNextOverlayEvent(g_main, &ev, sizeof(ev));
            }
            if (!got)
                break;
            if (ev.eventType == ::vr::VREvent_ScrollDiscrete)
            {
                ScrollWheel(ev.data.scroll.ydelta);
                ++g_diag.scrolls;
                dirty = true;
                continue;
            }
            if (ev.eventType == ::vr::VREvent_MouseMove)
                ++g_diag.moves;
            else if (ev.eventType == ::vr::VREvent_MouseButtonDown)
                ++g_diag.presses;
            if (ev.eventType == ::vr::VREvent_MouseMove || ev.eventType == ::vr::VREvent_MouseButtonDown ||
                ev.eventType == ::vr::VREvent_MouseButtonUp)
            {
                const float px = ev.data.mouse.x, py = static_cast<float>(kHeight) - ev.data.mouse.y;
                g_mouseX = px;
                g_mouseY = py;
                if (ScrollMouse(ev.eventType, px, py))
                {
                    g_hover = -1;
                    dirty = true;
                    continue;
                }
                if (ev.eventType == ::vr::VREvent_MouseButtonUp)
                    continue;
                const int hit = HitTest(px, py);
                if (hit != g_hover)
                {
                    g_hover = hit;
                    dirty = true;
                    // (2026-12-30, user: "this time it was stuck on the frame census button. Everything the controllers did was routed to
                    // that button" -- the log had their clicks landing all over the tab: what the laser is over, 4 a second, 300 a session)
                    static unsigned long long lastHoverLog = 0;
                    static int hoverLines = 0;
                    const unsigned long long t = GetTickCount64();
                    if (t - lastHoverLog >= 250 && hoverLines < 300)
                    {
                        lastHoverLog = t;
                        ++hoverLines;
                        BPVR_LOG("dashboard hover: at %.0f, %.0f -> %s", px, py, hit >= 0 ? settings::EntryAt(g_hits[hit].index).label : "no row");
                    }
                }
                if (ev.eventType == ::vr::VREvent_MouseButtonDown)
                {
                    // (2026-12-30, user: "The mod settings stopped allowing me to interact with it" -- one click in that run's log, on
                    // a row the user likely didn't mean: every press logged with where it landed, 200 a session)
                    static int clickLines = 0;
                    if (clickLines++ < 200)
                        BPVR_LOG("dashboard click: at %.0f, %.0f -> %s%s", px, py,
                                 hit >= 0 ? settings::EntryAt(g_hits[hit].index).label : "no row", hit >= 0 ? "" : " (nothing changed)");
                }
                if (ev.eventType == ::vr::VREvent_MouseButtonDown && hit >= 0)
                {
                    settings::Adjust(g_hits[hit].index, g_hits[hit].steps);
                    dirty = true;
                }
            }
        }
        bool visible;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            visible = g_overlay->IsOverlayVisible(g_main);
        }
        const unsigned long long now = GetTickCount64();
        // (2026-12-30, user, Vulkan build: "after I turned on scope view and hid the steam overlay, bringing it back up I could neither
        // scroll nor toggle buttons" -- yet the log had their clicks arriving and changing rows they couldn't see move: the picture
        // stayed frozen after the tab was shown again. Shown again: the picture is redrawn and sent whatever the last one was.)
        static bool wasVisible = false;
        if (!visible)
            g_dragColumn = -1; // (2026-12-30: no drag outlives the tab being hidden -- its button-up may never come)
        static int logUploads = 0; // (uploads after a showing still to log)
        if (visible && !wasVisible)
        {
            menu.ForceNext();
            dirty = true;
            // (2026-12-31, user, Vulkan: "the steam overlay freezes very often visually, though input still seems to go through".
            // The 2026-12-30 change made fresh shared textures at every showing; new textures of the same size land at the freed
            // addresses, and SteamVR's client side appears to remember a texture by its address -- so it kept showing the OLD
            // texture, which the compositor still held: a frozen picture while clicks still changed rows (the log: the same row
            // clicked three times in a row after showings). The same reuse broke the game-HUD screen (vrhud.cpp ForgetContent).
            // The textures are now made once and kept; a showing only sends the picture again.)
            logUploads = 6;
            static int lines = 0;
            if (lines++ < 40)
                BPVR_LOG("dashboard: shown -- the picture sent again");
        }
        wasVisible = visible;
        // DEVICE LOST (2026-12-31; vrhud.cpp DEVICE LOST): the tab's own D3D11 device died mid-session -> logged with its reason, let
        // go and made again at the next upload (fresh textures on a new device), the picture sent again. At most 8 times a session.
        static int deviceRebuilds = 0;
        if (visible && gpu.ok && gpu.device && deviceRebuilds < 8)
        {
            const HRESULT removed = gpu.device->GetDeviceRemovedReason();
            if (removed != S_OK)
            {
                ++deviceRebuilds;
                BPVR_ERROR("dashboard: the tab's D3D11 device was lost (reason 0x%08X) -- made again (%d of 8)", static_cast<unsigned>(removed),
                           deviceRebuilds);
                gpu.Release();
                gpu.tried = false;
                menu.ForceNext();
                dirty = true;
            }
        }
        if (visible && (dirty || now - lastDraw >= 500))
        {
            const long long d0 = perf::Now();
            DrawMenu(menu);
            const int up = menu.Upload(g_main, &gpu);
            const double ms = perf::ToMs(perf::Now() - d0);
            if (logUploads > 0)
            {
                --logUploads;
                BPVR_LOG("dashboard: after showing, picture %s (%s, %.1f ms)", up < 0 ? "unchanged (not sent)" : up == 0 ? "sent" : "REFUSED",
                         gpu.ok ? "shared texture" : "raw", ms);
            }
            ++g_diag.draws;
            g_diag.drawMaxMs = ms > g_diag.drawMaxMs ? ms : g_diag.drawMaxMs;
            // (2026-12-30) the shared-texture hand-over refused 10 times in a row: SetOverlayRaw from here (the old, slower path)
            static int refusedInRow = 0;
            if (up < 0)
                ++g_diag.same;
            else if (up == 0)
            {
                ++g_diag.sent;
                refusedInRow = 0;
            }
            else
            {
                ++g_diag.failed;
                g_diag.lastError = up;
                if (++refusedInRow >= 10 && gpu.ok)
                {
                    BPVR_ERROR("dashboard: SteamVR refused the tab's picture 10 times in a row (error %d) -- sent with SetOverlayRaw from now", up);
                    gpu.Release();
                    gpu.tried = true; // (not made again)
                    menu.ForceNext();
                    dirty = true;
                    refusedInRow = 0;
                }
            }
            dirty = false;
            lastDraw = now;
            // After a scroll the rows moved under the laser: hover what is there now (drawn on the next pass).
            const int hit = g_dragColumn < 0 && g_mouseY >= 0.0f ? HitTest(g_mouseX, g_mouseY) : -1;
            if (hit != g_hover)
            {
                g_hover = hit;
                dirty = true;
            }
        }
        // (2026-12-30, the dashboard-stops-responding diagnosis: whether what the user sees is redrawn and handed over, and what input
        // arrives -- every 10 s while the tab is open, 120 a session)
        if (visible)
        {
            if (!g_diag.since)
                g_diag.since = now;
            if (now - g_diag.since >= 10000)
            {
                static int lines = 0;
                if (lines++ < 120)
                    BPVR_LOG("dashboard (10 s open): %d redraws (%d sent to SteamVR, %d unchanged, %d refused -- last error %d), slowest %.1f ms; "
                             "input: %d moves, %d presses, %d scrolls; scroll offsets %d / %d / %d; copy waits %u (longest %.1f ms, %u over 100 ms)",
                             g_diag.draws, g_diag.sent, g_diag.same, g_diag.failed, g_diag.lastError, g_diag.drawMaxMs, g_diag.moves, g_diag.presses,
                             g_diag.scrolls, g_scroll[0].offset, g_scroll[1].offset, g_scroll[2].offset, gpu.waits, gpu.waitMaxMs, gpu.timeouts);
                gpu.waits = gpu.timeouts = 0;
                gpu.waitMaxMs = 0.0;
                g_diag = Diag{};
                g_diag.since = now;
            }
        }
        else
            g_diag = Diag{};
        Sleep(visible ? 15 : 100);
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_overlay->DestroyOverlay(g_main);
        g_overlay->DestroyOverlay(g_thumb);
        g_main = g_thumb = ::vr::k_ulOverlayHandleInvalid;
    }
    gpu.Release(); // (after the overlay that showed its textures is gone)
}

} // namespace

std::mutex& OverlayMutex() { return g_mutex; }

void Start(::vr::IVROverlay* overlay)
{
    if (!overlay || g_thread.joinable())
        return;
    g_overlay = overlay;
    g_stop.store(false);
    g_thread = std::thread(ThreadProc);
}

void Stop()
{
    if (!g_thread.joinable())
        return;
    g_stop.store(true);
    g_thread.join();
    g_overlay = nullptr;
}

} // namespace bpvr::dashboard
