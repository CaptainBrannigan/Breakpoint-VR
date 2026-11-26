#include "dashboard.h"

#include "log.h"
#include "settings.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>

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
const char* const kColumnTitles[kColumnCount] = {"Technical", "Body and IK", "Weapons and in-game"};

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
    void Upload(::vr::VROverlayHandle_t handle)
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
        std::lock_guard<std::mutex> lock(g_mutex);
        g_overlay->SetOverlayRaw(handle, m_rgba.data(), m_w, m_h, 4);
    }

private:
    int m_w, m_h;
    HDC m_dc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HGDIOBJ m_old = nullptr;
    uint8_t* m_bits = nullptr;
    std::vector<uint8_t> m_rgba;
};

HFONT MakeFont(int height, int weight)
{
    return CreateFontA(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH, "Segoe UI");
}

const COLORREF kBackground = RGB(22, 24, 28), kRowA = RGB(30, 33, 38), kRowB = RGB(36, 39, 45), kText = RGB(230, 232, 236),
               kDim = RGB(150, 156, 166), kButton = RGB(58, 63, 72), kHover = RGB(80, 118, 170), kOn = RGB(46, 125, 72),
               kAccent = RGB(214, 170, 72);

void DrawButton(Canvas& c, const RECT& r, const char* text, HFONT f, COLORREF color, int index, int steps)
{
    const int mine = static_cast<int>(g_hits.size());
    g_hits.push_back(HitBox{r, index, steps});
    c.Fill(r, mine == g_hover ? kHover : color);
    c.Text(text, r, f, kText, DT_CENTER);
}

void DrawMenu(Canvas& c)
{
    static HFONT title = MakeFont(34, FW_BOLD), column = MakeFont(28, FW_BOLD), header = MakeFont(24, FW_BOLD),
                 row = MakeFont(22, FW_NORMAL), small = MakeFont(18, FW_NORMAL);
    g_hits.clear();
    RECT all{0, 0, kWidth, kHeight};
    c.Fill(all, kBackground);
    RECT t{kColumnX[0], 0, kWidth - 30, kTitleHeight};
    c.Text("Breakpoint VR settings", t, title, kAccent, DT_LEFT);
    RECT hint{kColumnX[0] + 420, 0, kWidth - 30, kTitleHeight};
    c.Text("Changes apply and save immediately", hint, small, kDim, DT_LEFT);

    int y[kColumnCount];
    const char* lastGroup[kColumnCount] = {};
    int parity[kColumnCount] = {};
    for (int col = 0; col < kColumnCount; ++col)
    {
        RECT r{kColumnX[col], kTitleHeight, kColumnX[col] + kColumnWidth, kTitleHeight + kHeaderHeight};
        c.Text(kColumnTitles[col], r, column, kText, DT_LEFT);
        y[col] = kTitleHeight + kHeaderHeight + 6;
    }
    for (int i = 0, n = settings::EntryCount(); i < n; ++i)
    {
        const settings::Entry& e = settings::EntryAt(i);
        const int col = static_cast<int>(e.column);
        const int x = kColumnX[col];
        if (!lastGroup[col] || strcmp(lastGroup[col], e.group) != 0)
        {
            RECT h{x, y[col] + 6, x + kColumnWidth, y[col] + kHeaderHeight};
            c.Text(e.group, h, header, kAccent, DT_LEFT);
            y[col] += kHeaderHeight;
            lastGroup[col] = e.group;
            parity[col] = 0;
        }
        RECT r{x, y[col], x + kColumnWidth, y[col] + kRowHeight};
        y[col] += kRowHeight;
        if (r.bottom > kHeight)
            continue;
        c.Fill(r, (parity[col]++ & 1) ? kRowB : kRowA);
        const int right = x + kColumnWidth - 8, top = r.top + 3, bottom = r.bottom - 3;
        if (e.kind == settings::Kind::Button)
        {
            RECT b{x + 12, top, right, bottom};
            DrawButton(c, b, e.label, row, kButton, i, 0);
            continue;
        }
        RECT label{x + 12, r.top, e.kind == settings::Kind::Toggle ? right - kToggleWidth - 8 : x + 400, r.bottom};
        c.Text(e.label, label, row, kText, DT_LEFT | DT_END_ELLIPSIS);
        const float v = settings::ValueOf(e);
        if (e.kind == settings::Kind::Toggle)
        {
            if (e.note)
            {
                RECT note{x + 400, r.top, right - kToggleWidth - 12, r.bottom};
                c.Text(e.note, note, small, kDim, DT_RIGHT);
            }
            RECT b{right - kToggleWidth, top, right, bottom};
            DrawButton(c, b, v != 0.0f ? "ON" : "OFF", row, v != 0.0f ? kOn : kButton, i, 1);
            continue;
        }
        const char* labels[4] = {"--", "-", "+", "++"};
        const int steps[4] = {-10, -1, 1, 10};
        const int buttonsLeft = right - 4 * kButtonWidth - 3 * kButtonGap;
        char value[64];
        snprintf(value, sizeof(value), "%.*f %s", e.kind == settings::Kind::Float ? e.decimals : 0, v, e.unit);
        RECT valueRect{x + 400, r.top, buttonsLeft - 12, r.bottom};
        if (e.note)
        {
            RECT note{x + 400, r.top, buttonsLeft - 140, r.bottom};
            c.Text(e.note, note, small, kDim, DT_LEFT);
        }
        c.Text(value, valueRect, row, kText, DT_RIGHT);
        for (int b = 0; b < 4; ++b)
        {
            const int left = buttonsLeft + b * (kButtonWidth + kButtonGap);
            RECT br{left, top, left + kButtonWidth, bottom};
            DrawButton(c, br, labels[b], row, kButton, i, steps[b]);
        }
    }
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
            if (ev.eventType == ::vr::VREvent_MouseMove || ev.eventType == ::vr::VREvent_MouseButtonDown)
            {
                const float px = ev.data.mouse.x, py = static_cast<float>(kHeight) - ev.data.mouse.y;
                const int hit = HitTest(px, py);
                if (hit != g_hover)
                {
                    g_hover = hit;
                    dirty = true;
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
        if (visible && (dirty || now - lastDraw >= 500))
        {
            DrawMenu(menu);
            menu.Upload(g_main);
            dirty = false;
            lastDraw = now;
        }
        Sleep(visible ? 15 : 100);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_overlay->DestroyOverlay(g_main);
    g_overlay->DestroyOverlay(g_thumb);
    g_main = g_thumb = ::vr::k_ulOverlayHandleInvalid;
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
