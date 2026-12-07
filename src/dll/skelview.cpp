#include "skelview.h"

#include "dashboard.h"
#include "game.h"
#include "log.h"
#include "settings.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace bpvr::skelview {
namespace {

constexpr int kW = 1200, kH = 800;
constexpr int kTop = 130; // panels start below the text

std::atomic<bool> g_stop{false};
std::thread g_thread;
::vr::IVROverlay* g_overlay = nullptr;
::vr::IVRSystem* g_system = nullptr;
::vr::VROverlayHandle_t g_handle = ::vr::k_ulOverlayHandleInvalid;

const COLORREF kBack = RGB(18, 20, 24), kPanel = RGB(28, 31, 36), kGrid = RGB(48, 52, 60), kText = RGB(230, 232, 236),
               kDim = RGB(150, 156, 166), kYellow = RGB(250, 210, 60), kEye = RGB(255, 60, 60), kHead = RGB(70, 220, 110),
               kCyan = RGB(80, 200, 230);
// Bone colours by kind (record word 4, high byte): centre, left, right, face, helper.
const COLORREF kKind[5] = {RGB(235, 235, 235), RGB(90, 150, 255), RGB(255, 110, 110), RGB(110, 110, 110), RGB(170, 160, 80)};

int KindIndex(uint16_t type)
{
    switch (type >> 8)
    {
    case 0x01: return 0;
    case 0x02: return 1;
    case 0x03: return 2;
    case 0x04: return 3;
    default: return 4;
    }
}

class Canvas
{
public:
    Canvas()
    {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = kW;
        bi.bmiHeader.biHeight = -kH;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        m_dc = CreateCompatibleDC(nullptr);
        m_bitmap = CreateDIBSection(m_dc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&m_bits), nullptr, 0);
        if (m_dc && m_bitmap)
            m_old = SelectObject(m_dc, m_bitmap);
        SetBkMode(m_dc, TRANSPARENT);
        m_rgba.resize(static_cast<size_t>(kW) * kH * 4);
        for (int i = 0; i < 5; ++i)
            m_kindPen[i] = CreatePen(PS_SOLID, 2, kKind[i]);
    }
    ~Canvas()
    {
        for (HPEN p : m_kindPen)
            DeleteObject(p);
        if (m_old)
            SelectObject(m_dc, m_old);
        if (m_bitmap)
            DeleteObject(m_bitmap);
        if (m_dc)
            DeleteDC(m_dc);
    }
    bool Ok() const { return m_dc && m_bitmap && m_bits; }
    HDC Dc() const { return m_dc; }
    HPEN KindPen(int k) const { return m_kindPen[k]; }
    void Fill(const RECT& r, COLORREF c)
    {
        HBRUSH b = CreateSolidBrush(c);
        FillRect(m_dc, &r, b);
        DeleteObject(b);
    }
    void Text(const char* t, RECT r, HFONT f, COLORREF c, UINT format = DT_LEFT)
    {
        HGDIOBJ old = SelectObject(m_dc, f);
        SetTextColor(m_dc, c);
        DrawTextA(m_dc, t, -1, &r, format | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(m_dc, old);
    }
    void Line(int x0, int y0, int x1, int y1, COLORREF c, int width)
    {
        HPEN pen = CreatePen(PS_SOLID, width, c);
        HGDIOBJ old = SelectObject(m_dc, pen);
        MoveToEx(m_dc, x0, y0, nullptr);
        LineTo(m_dc, x1, y1);
        SelectObject(m_dc, old);
        DeleteObject(pen);
    }
    void Circle(int x, int y, int r, COLORREF c, int width)
    {
        HPEN pen = CreatePen(PS_SOLID, width, c);
        HGDIOBJ oldPen = SelectObject(m_dc, pen);
        HGDIOBJ oldBrush = SelectObject(m_dc, GetStockObject(NULL_BRUSH));
        Ellipse(m_dc, x - r, y - r, x + r, y + r);
        SelectObject(m_dc, oldBrush);
        SelectObject(m_dc, oldPen);
        DeleteObject(pen);
    }
    void Cross(int x, int y, int r, COLORREF c)
    {
        Line(x - r, y - r, x + r, y + r, c, 3);
        Line(x - r, y + r, x + r, y - r, c, 3);
    }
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
    // The drawing as RGBA, opaque (GDI leaves alpha 0).
    const uint8_t* Rgba()
    {
        GdiFlush();
        const uint8_t* s = m_bits;
        uint8_t* d = m_rgba.data();
        for (size_t i = 0, n = static_cast<size_t>(kW) * kH; i < n; ++i, s += 4, d += 4)
        {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = 255;
        }
        return m_rgba.data();
    }

private:
    HDC m_dc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HGDIOBJ m_old = nullptr;
    uint8_t* m_bits = nullptr;
    std::vector<uint8_t> m_rgba;
    HPEN m_kindPen[5] = {};
};

HFONT MakeFont(int height, int weight)
{
    return CreateFontA(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH, "Segoe UI");
}

// A view of the skeleton: which model axis goes right (h: 0 = x, 1 = y), the centre (model units) and the scale.
struct Panel
{
    RECT rect;
    int h;          // model axis drawn horizontally (0 x, 1 y); vertical is always z
    float ch, cz;   // model value at the panel's centre
    float scale;    // px per metre
    const char* title;
    int X(const float* p) const { return (rect.left + rect.right) / 2 + static_cast<int>((p[h] - ch) * scale); }
    int Y(const float* p) const { return (rect.top + rect.bottom) / 2 - static_cast<int>((p[2] - cz) * scale); }
};

void DrawPanel(Canvas& c, const Panel& pn, const game::SkeletonView& v, HFONT smallFont, bool labels)
{
    c.Fill(pn.rect, kPanel);
    c.Clip(&pn.rect);
    // Grid: every 10 cm when zoomed in, else every 50 cm; the floor (z = 0) brighter.
    const float step = pn.scale > 600.0f ? 0.05f : 0.5f;
    const float halfW = (pn.rect.right - pn.rect.left) * 0.5f / pn.scale, halfH = (pn.rect.bottom - pn.rect.top) * 0.5f / pn.scale;
    for (float z = std::floor((pn.cz - halfH) / step) * step; z <= pn.cz + halfH; z += step)
    {
        const float p[3] = {pn.ch, pn.ch, z};
        const int y = pn.Y(p);
        c.Line(pn.rect.left, y, pn.rect.right, y, std::fabs(z) < 0.001f ? kDim : kGrid, 1);
    }
    for (float hv = std::floor((pn.ch - halfW) / step) * step; hv <= pn.ch + halfW; hv += step)
    {
        const float p[3] = {hv, hv, pn.cz};
        const int x = pn.X(p);
        c.Line(x, pn.rect.top, x, pn.rect.bottom, kGrid, 1);
    }
    // Bones: a line to the parent, coloured by kind; face bones first so the body draws over them.
    HDC dc = c.Dc();
    for (int pass = 0; pass < 2; ++pass)
        for (int b = 0; b < v.bones; ++b)
        {
            const int k = KindIndex(v.type[b]);
            if ((k == 3) != (pass == 0))
                continue;
            const uint16_t p = v.parents[b];
            if (p == 0xFFFF || p >= v.bones)
                continue;
            HGDIOBJ old = SelectObject(dc, c.KindPen(k));
            MoveToEx(dc, pn.X(&v.pos[3 * static_cast<size_t>(p)]), pn.Y(&v.pos[3 * static_cast<size_t>(p)]), nullptr);
            LineTo(dc, pn.X(&v.pos[3 * static_cast<size_t>(b)]), pn.Y(&v.pos[3 * static_cast<size_t>(b)]));
            SelectObject(dc, old);
        }
    if (labels)
        for (int b = 0; b < v.bones; ++b)
            if (KindIndex(v.type[b]) == 0 || b == v.bone)
            {
                const float* q = &v.pos[3 * static_cast<size_t>(b)];
                char t[8];
                snprintf(t, sizeof(t), "%d", b);
                RECT r{pn.X(q) + 6, pn.Y(q) - 10, pn.X(q) + 60, pn.Y(q) + 10};
                c.Text(t, r, smallFont, kDim);
            }
    if (v.bones > 160)
        c.Circle(pn.X(&v.pos[3 * 160]), pn.Y(&v.pos[3 * 160]), 7, kHead, 2);
    if (v.bone >= 0 && v.bone < v.bones)
        c.Circle(pn.X(&v.pos[3 * static_cast<size_t>(v.bone)]), pn.Y(&v.pos[3 * static_cast<size_t>(v.bone)]), 10, kYellow, 3);
    c.Cross(pn.X(v.eye), pn.Y(v.eye), 8, kEye);
    for (int side = 0; side < 2; ++side)
        if (v.handValid[side])
            c.Cross(pn.X(v.hand[side]), pn.Y(v.hand[side]), 9, RGB(240, 80, 240)); // the arm IK hand targets
    c.Clip(nullptr);
    RECT t{pn.rect.left + 8, pn.rect.top + 4, pn.rect.right - 8, pn.rect.top + 30};
    c.Text(pn.title, t, smallFont, kDim);
}

// The traced point's height (z, green) and forward offset (y, cyan) over the last 4 s, around their means: +-6 cm.
void DrawTrace(Canvas& c, const RECT& r, const game::SkeletonView& v, HFONT smallFont)
{
    c.Fill(r, kPanel);
    c.Clip(&r);
    const float range = 0.06f;
    const int midY = (r.top + r.bottom) / 2;
    const float pxPerM = (r.bottom - r.top) * 0.5f / range;
    for (int cm = -6; cm <= 6; cm += 2)
    {
        const int y = midY - static_cast<int>(cm * 0.01f * pxPerM);
        c.Line(r.left, y, r.right, y, cm == 0 ? kDim : kGrid, 1);
    }
    const unsigned long long window = 4000;
    double meanY = 0, meanZ = 0;
    int n = 0;
    for (int i = 0; i < v.historyCount; ++i)
    {
        const game::SkeletonView::Sample& s = v.history[i];
        if (s.tick + window >= v.tick)
        {
            meanY += s.y;
            meanZ += s.z;
            ++n;
        }
    }
    if (n > 1)
    {
        meanY /= n;
        meanZ /= n;
        // Oldest to newest.
        for (int pass = 0; pass < 2; ++pass)
        {
            bool have = false;
            int lastX = 0, lastY = 0;
            for (int k = 0; k < v.historyCount; ++k)
            {
                const int i = (v.historyNext - v.historyCount + k + 2 * game::SkeletonView::kHistory) % game::SkeletonView::kHistory;
                const game::SkeletonView::Sample& s = v.history[i];
                if (s.tick + window < v.tick)
                    continue;
                const int x = r.left + static_cast<int>((r.right - r.left) * (1.0 - static_cast<double>(v.tick - s.tick) / window));
                const double value = pass == 0 ? s.z - meanZ : s.y - meanY;
                const int y = midY - static_cast<int>(value * pxPerM);
                if (have)
                    c.Line(lastX, lastY, x, y, pass == 0 ? kHead : kCyan, 2);
                have = true;
                lastX = x;
                lastY = y;
            }
        }
    }
    c.Clip(nullptr);
    RECT t{r.left + 8, r.top + 4, r.right - 8, r.top + 28};
    c.Text("last 4 s, +-6 cm: height (green), forward (cyan)", t, smallFont, kDim);
}

void Draw(Canvas& c, const game::SkeletonView& v, bool fresh)
{
    static HFONT big = MakeFont(30, FW_BOLD), mid = MakeFont(24, FW_NORMAL), smallFont = MakeFont(19, FW_NORMAL);
    RECT all{0, 0, kW, kH};
    c.Clip(nullptr);
    c.Fill(all, kBack);
    char line[256];
    if (!fresh)
    {
        RECT r{20, 0, kW - 20, kH};
        c.Text("Waiting for the player's skeleton (in game, stereo running)", r, mid, kText);
        return;
    }
    snprintf(line, sizeof(line), "Pose source %s   (%d found)", v.sourceLabel, v.sources);
    RECT r1{20, 6, kW - 20, 46};
    c.Text(line, r1, big, kText);
    RECT r2{20, 46, kW - 20, 80};
    c.Text(v.boneLabel, r2, mid, kYellow);
    snprintf(line, sizeof(line), "eyes (red x) at x %.2f  y %.2f  z %.2f m   |   bone %d turned %.1f deg from its neutral%s   |   green = 160", v.eye[0],
             v.eye[1], v.eye[2], v.turnBone, v.turnDeg, settings::kHeadRotationStrength > 0.0f ? " (in the view)" : " (not in the view)");
    RECT r3{20, 80, kW - 20, 106};
    c.Text(line, r3, smallFont, kDim);
    RECT r4{20, 104, kW - 20, 128};
    c.Text("lines to the parent: white centre, blue left, red right, grey face, olive helper", r4, smallFont, kDim);

    // Side and front views of the whole body: 2.1 m tall.
    const float s = (kH - kTop - 10) / 2.1f;
    const Panel side{RECT{10, kTop, 390, kH - 10}, 1, 0.0f, 1.0f, s, "side (forward ->)"};
    const Panel front{RECT{400, kTop, 780, kH - 10}, 0, 0.0f, 1.0f, s, "front (model x)"};
    DrawPanel(c, side, v, smallFont, false);
    DrawPanel(c, front, v, smallFont, false);
    // The head, side view, 0.4 m across, centred on the traced point smoothed over ~1.5 s (so its own motion shows).
    static float zoomY = 0.0f, zoomZ = 1.6f;
    static unsigned long long lastTick = 0;
    const float dt = lastTick ? std::min(1.0f, (v.tick - lastTick) / 1000.0f) : 1.0f;
    lastTick = v.tick;
    const float a = 1.0f - std::exp(-dt / 1.5f);
    if (!std::isfinite(zoomY) || std::fabs(v.point[2] - zoomZ) > 0.5f)
    {
        zoomY = v.point[1];
        zoomZ = v.point[2];
    }
    zoomY += (v.point[1] - zoomY) * a;
    zoomZ += (v.point[2] - zoomZ) * a;
    const Panel zoom{RECT{790, kTop, kW - 10, kTop + 400}, 1, zoomY, zoomZ, 400.0f / 0.4f, "head, side, 0.4 m (grid 5 cm)"};
    DrawPanel(c, zoom, v, smallFont, true);
    DrawTrace(c, RECT{790, kTop + 410, kW - 10, kH - 10}, v, smallFont);
}

void Place(int device)
{
    ::vr::HmdMatrix34_t t{};
    if (device != static_cast<int>(::vr::k_unTrackedDeviceIndexInvalid))
    {
        // Above the left controller, tilted 40 degrees toward the eyes.
        const float a = -40.0f * 3.14159265f / 180.0f;
        t.m[0][0] = 1;
        t.m[1][1] = std::cos(a);
        t.m[1][2] = -std::sin(a);
        t.m[2][1] = std::sin(a);
        t.m[2][2] = std::cos(a);
        t.m[1][3] = 0.14f;
        g_overlay->SetOverlayTransformTrackedDeviceRelative(g_handle, static_cast<::vr::TrackedDeviceIndex_t>(device), &t);
    }
    else
    {
        // No left controller: lower left of the view.
        t.m[0][0] = t.m[1][1] = t.m[2][2] = 1;
        t.m[0][3] = -0.25f;
        t.m[1][3] = -0.18f;
        t.m[2][3] = -0.7f;
        g_overlay->SetOverlayTransformTrackedDeviceRelative(g_handle, ::vr::k_unTrackedDeviceIndex_Hmd, &t);
    }
}

// UPLOAD (2026-11-27). The first build used SetOverlayRaw for a 1200x800 image ~12 times a second; live, the viewer
// stopped and the dashboard tab (also SetOverlayRaw) took clicks but stopped redrawing. Now the viewer draws into
// its own D3D11 textures (its own device: the VR thread's immediate context isn't shared across threads), two
// shared textures in turn, handed over with SetOverlayTexture -- the screen overlay's path -- 3 times a second.
struct Gpu
{
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D* tex[2] = {};
    int next = 0;
    bool Init()
    {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &device, nullptr, &context)))
            return false;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = kW;
        d.Height = kH;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        for (ID3D11Texture2D*& t : tex)
            if (FAILED(device->CreateTexture2D(&d, nullptr, &t)))
                return false;
        return true;
    }
    void Release()
    {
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
    }
    void Show(const uint8_t* rgba)
    {
        ID3D11Texture2D* t = tex[next];
        next ^= 1;
        context->UpdateSubresource(t, 0, nullptr, rgba, kW * 4, 0);
        context->Flush();
        ::vr::Texture_t vt{t, ::vr::TextureType_DirectX, ::vr::ColorSpace_Auto};
        std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
        g_overlay->SetOverlayTexture(g_handle, &vt);
    }
};

void ThreadProc()
{
    Canvas canvas;
    if (!canvas.Ok())
        return;
    Gpu gpu;
    bool gpuReady = false, gpuFailed = false;
    static game::SkeletonView view; // big: kept off the stack
    bool shown = false;
    int placedOn = -2;
    while (!g_stop.load())
    {
        if (!settings::kSkeletonViewer)
        {
            if (shown)
            {
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                g_overlay->HideOverlay(g_handle);
                shown = false;
            }
            Sleep(200);
            continue;
        }
        if (g_handle == ::vr::k_ulOverlayHandleInvalid)
        {
            std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
            const ::vr::EVROverlayError e = g_overlay->CreateOverlay("bpvr.skeleton", "Breakpoint skeleton", &g_handle);
            BPVR_LOG("skeleton viewer overlay: %d", e);
            if (e != ::vr::VROverlayError_None)
            {
                g_handle = ::vr::k_ulOverlayHandleInvalid;
                Sleep(2000);
                continue;
            }
            g_overlay->SetOverlayWidthInMeters(g_handle, 0.36f);
        }
        const int device = g_system ? static_cast<int>(g_system->GetTrackedDeviceIndexForControllerRole(::vr::TrackedControllerRole_LeftHand))
                                    : static_cast<int>(::vr::k_unTrackedDeviceIndexInvalid);
        if (device != placedOn || !shown)
        {
            std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
            Place(device);
            placedOn = device;
            if (!shown)
            {
                g_overlay->ShowOverlay(g_handle);
                shown = true;
            }
        }
        if (!gpuReady && !gpuFailed)
        {
            gpuReady = gpu.Init();
            gpuFailed = !gpuReady;
            BPVR_LOG("skeleton viewer: own D3D11 device and textures %s", gpuReady ? "made" : "FAILED: the viewer stays blank");
            if (gpuFailed)
                gpu.Release();
        }
        if (gpuReady)
        {
            const bool have = game::GetSkeletonView(&view);
            const bool fresh = have && GetTickCount64() - view.tick < 1500;
            Draw(canvas, view, fresh);
            gpu.Show(canvas.Rgba());
        }
        Sleep(333); // 3 times a second (user); the trace records every game frame regardless
    }
    {
        std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
        if (g_handle != ::vr::k_ulOverlayHandleInvalid)
            g_overlay->DestroyOverlay(g_handle);
        g_handle = ::vr::k_ulOverlayHandleInvalid;
    }
    gpu.Release();
}

} // namespace

void Start(::vr::IVROverlay* overlay, ::vr::IVRSystem* system)
{
    if (!overlay || g_thread.joinable())
        return;
    g_overlay = overlay;
    g_system = system;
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
    g_system = nullptr;
}

} // namespace bpvr::skelview
