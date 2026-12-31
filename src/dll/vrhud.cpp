// VR HUD (vrhud.h): the panel thread -- overlays, placement, drawing. No game memory: everything comes from the Snapshot the
// game thread publishes (hudsrc.cpp), the controller / head poses (vr_runtime.cpp LatestHands / LatestHead) and the settings.
//
// THREADING / LOCKS
//  - Publish (game thread): one struct copy under g_snapMutex, a leaf lock.
//  - This thread, every ~33 ms: copies the snapshot (g_snapMutex, nothing under it), resolves the controller roles every 1 s,
//    works out each panel's visibility, content and placement, draws + uploads the panels whose content changed OUTSIDE every
//    lock, then takes dashboard::OverlayMutex() once for all of the loop's IPC calls (create / destroy, texture, transform,
//    show / hide, alpha) -- and only when there is one to make. IVROverlay is never called from the game thread.
//  - Drawing: GDI into a 2x canvas (ANTIALIASED_QUALITY fonts, no ClearType), box-downsampled 2x2, premultiplied (a =
//    max(r, g, b); backing plates a >= 0.6; the prompt glyph discs and the compass arrow a = 1), uploaded into one of the
//    panel's two alternating RGBA8 MISC_SHARED textures on this thread's own D3D11 device (skelview.cpp's pattern), handed
//    over with SetOverlayTexture. A panel is drawn again only when its content changes.

#include "vrhud.h"

#include "dashboard.h"
#include "hudcap.h" // (GAME HUD SCREENS, 2026-12-23)
#include "hudsrc.h"
#include "log.h"
#include "perf.h"
#include "settings.h"
#include "vehicle.h"
#include "vr_input.h"
#include "vr_runtime.h"

#include "../../third_party/openvr/headers/openvr.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h> // (GAME HUD SCREENS: IDXGIKeyedMutex)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bpvr::vrhud {
namespace {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = kPi / 180.0f;
constexpr int kSS = 2;                    // the canvas draws at 2x, box-downsampled
constexpr unsigned long long kStaleMs = 500; // a snapshot older than this hides every game panel
constexpr float kFadeInMs = 120.0f, kFadeOutMs = 250.0f;
constexpr float kAmmoFadeOutMs = 60.0f; // (review L4: the count leaves with the magazine, not 250 ms after it)
constexpr float kLookShowDeg = 40.0f, kLookHideDeg = 55.0f; // the watch's look to show
constexpr ::vr::TrackedDeviceIndex_t kNoDevice = ::vr::k_unTrackedDeviceIndexInvalid;

std::atomic<bool> g_stop{false};
std::thread g_thread;
::vr::IVROverlay* g_overlay = nullptr;
::vr::IVRSystem* g_system = nullptr;
::vr::IVRCompositor* g_compositor = nullptr;

// THE SNAPSHOT (Publish): a leaf lock -- nothing is taken under it, nothing waits under it but the copy.
std::mutex g_snapMutex;
Snapshot g_snap{};
unsigned long long g_snapAt = 0; // GetTickCount64 of the last Publish (0 = none)

// The pool (vrhud.h Panel): name and canvas size (px); spares have none.
struct Spec
{
    const char* name;
    int w, h;
};
// (2026-12-16 third pass: the prompt panels 512 x 192 for 3 rows -- the rows centred, so 1 or 2 sit where they did)
// (2026-12-16 wrist screen: panel 5, 512 x 384 -- a title bar and 6 rows of 26-30 px text)
const Spec kSpecs[kPanels] = {
    {"prompt left", 512, 192}, {"prompt right", 512, 192}, {"watch", 256, 256}, {"ammo", 128, 64}, {"test", 512, 256},
    {"wrist", 512, 384},       {"game hud", hudcap::kPanelW, hudcap::kPanelH}, {"centre dot", 64, 64}, // (2026-12-23: panel 6 = GAME HUD SCREENS, 16:9;
                                                                                       // panel 7 = CENTRE DOT)
};
// CENTRE DOT (2026-12-23): its distance straight ahead of the headset and its width there -- the dot (24 px of the 64 px canvas) is
// ~0.4 deg across.
constexpr float kCentreDotDistM = 10.0f, kCentreDotWidthM = 0.19f;

// WRIST SCREEN (2026-12-16) <-> game.cpp BodySlotsFrame (atomics; vrhud.h): the page steps the gun hand's grip asks for, when this
// thread last had the screen up, and the grab's state for the border (0 none, 1 hover, 2 held, 3 held past the hold) with its tick.
std::atomic<int> g_wristStep{0};
std::atomic<unsigned long long> g_wristShownAt{0};
std::atomic<int> g_wristGrab{0};
std::atomic<unsigned long long> g_wristGrabAt{0};
// COMPASS SWIPE (2026-12-17) <-> game.cpp BodySlotsFrame (atomics; vrhud.h): when this thread last had the watch up with a
// picture in SteamVR, and the swipe box's state for the ring (0 none, 1 hover, 2 held, 3 held past the hold) with its tick.
std::atomic<unsigned long long> g_watchShownAt{0};
std::atomic<int> g_watchGrab{0};
std::atomic<unsigned long long> g_watchGrabAt{0};
// PHONE RIDES THE FOREARM (2026-12-23) <- game.cpp ForearmTwistPoint6 (vrhud.h SetForearmTwist): per side, the holder's offset in that
// controller's own frame (OpenVR axes) and when it came (0 none). A leaf lock: one copy in, one copy out.
struct ForearmHolder
{
    float p[3];
    float q[4];
    unsigned long long at;
};
std::mutex g_forearmMutex;
ForearmHolder g_forearm[2] = {};
// CHEST ATAK (2026-12-30) <- game.cpp BodySlotsFrame (vrhud.h SetChestScreen): the chest screen's pose in tracking space (OpenVR axes),
// how far it is open (0 stowed .. 1 open), whether it is drawn and when it came (0 none). A leaf lock: one copy in, one copy out.
// (2026-12-30, HINGE BY HAND: `drawn` is game.cpp's -- the toggle's "open past 0.1 of the flip" that was tested here, kChestShowOpen,
// moved there with it, or the hand's hinge past 15 deg from the stowed angle.)
struct ChestHolder
{
    float p[3];
    float q[4];
    float open;
    bool drawn;
    unsigned long long at;
};
std::mutex g_chestMutex;
ChestHolder g_chest = {};
// (2026-12-30, HINGE BY HAND) How the folded chest screen opens, for the panels' notes: the toggle's words as before; with the hinge,
// a hand swings it (and the look, if on).
const char* ChestFoldedWhy()
{
    return !settings::kVrHudChestHinge ? "chest: stowed (look down / grip it)"
           : settings::kVrHudChestLook ? "chest: folded (swing it down by hand, or look down)"
                                       : "chest: folded (grip it and swing it down)";
}

// ---- THE TRANSFORM MATH (one place, 2026-12-16) ----
// OpenVR's own axes throughout: a controller's frame is +X right, +Y up, +Z back (toward the wrist; -Z is where it points);
// tracking space is +Y up. (Checked against bp_math.h PoseFromOpenVR, 2026-12-16: it reads a controller's +X / -Z / +Y as
// the rig's right / forward / up, i.e. rig (r, f, u) = OpenVR (r, u, -f), slotview.cpp's (x, z, -y). The Snapshot's poses
// are already converted -- vrhud.h RigToOpenVr -- so nothing here converts axes.)
// An overlay's own frame: the texture's right = +X, its up = +Y, seen from +Z (the normal toward the viewer).
// Xf: r's columns = the local axes in the parent, t = the local origin in the parent -- exactly HmdMatrix34_t's m[row][col]
// (column 3 = the origin). Compose(a, b) = b's frame given in a's, expressed in a's parent.
struct Xf
{
    float r[3][3];
    float t[3];
};

Xf Identity()
{
    Xf x{};
    x.r[0][0] = x.r[1][1] = x.r[2][2] = 1.0f;
    return x;
}

Xf Compose(const Xf& a, const Xf& b)
{
    Xf o{};
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
            o.r[i][j] = a.r[i][0] * b.r[0][j] + a.r[i][1] * b.r[1][j] + a.r[i][2] * b.r[2][j];
        o.t[i] = a.t[i] + a.r[i][0] * b.t[0] + a.r[i][1] * b.t[1] + a.r[i][2] * b.t[2];
    }
    return o;
}

void Column(const Xf& x, int c, float out[3])
{
    for (int i = 0; i < 3; ++i)
        out[i] = x.r[i][c];
}

float Dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

Xf FromHmd(const float m[3][4]) // a device pose (LatestHands / LatestHead: mDeviceToAbsoluteTracking as is)
{
    Xf x{};
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
            x.r[i][j] = m[i][j];
        x.t[i] = m[i][3];
    }
    return x;
}

::vr::HmdMatrix34_t ToHmd(const Xf& x)
{
    ::vr::HmdMatrix34_t m{};
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
            m.m[i][j] = x.r[i][j];
        m.m[i][3] = x.t[i];
    }
    return m;
}

// A pose from a position and a unit quaternion (x, y, z, w).
Xf FromPose(const float p[3], const float q[4])
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    const float len = std::sqrt(x * x + y * y + z * z + w * w);
    if (len > 1e-6f)
        x /= len, y /= len, z /= len, w /= len;
    else
        x = y = z = 0.0f, w = 1.0f;
    Xf o{};
    o.r[0][0] = 1.0f - 2.0f * (y * y + z * z);
    o.r[0][1] = 2.0f * (x * y - z * w);
    o.r[0][2] = 2.0f * (x * z + y * w);
    o.r[1][0] = 2.0f * (x * y + z * w);
    o.r[1][1] = 1.0f - 2.0f * (x * x + z * z);
    o.r[1][2] = 2.0f * (y * z - x * w);
    o.r[2][0] = 2.0f * (x * z - y * w);
    o.r[2][1] = 2.0f * (y * z + x * w);
    o.r[2][2] = 1.0f - 2.0f * (x * x + y * y);
    for (int i = 0; i < 3; ++i)
        o.t[i] = p[i];
    return o;
}

// PHONE RIDES THE FOREARM (2026-12-23; vrhud.h ForearmTwist): the wrist screen's offset in the off controller's frame, put on the
// holder game.cpp handed over (the IK'd forearm at the wrist + only the controller's twist about it) -- the controller's own frame
// when there is none fresh or the setting is off. The panel then sits on the phone exactly as before, relative to the phone.
Xf WristHolder(int side, const Xf& offset)
{
    float hp[3], hq[4];
    if (!ForearmTwist(side, hp, hq))
        return offset;
    return Compose(FromPose(hp, hq), offset);
}

// Right-handed rotations about the local axes (radians): RotY(+90 deg) turns +Z (an overlay's normal) onto +X.
Xf RotX(float a)
{
    Xf o = Identity();
    const float c = std::cos(a), s = std::sin(a);
    o.r[1][1] = c, o.r[1][2] = -s, o.r[2][1] = s, o.r[2][2] = c;
    return o;
}
Xf RotY(float a)
{
    Xf o = Identity();
    const float c = std::cos(a), s = std::sin(a);
    o.r[0][0] = c, o.r[0][2] = s, o.r[2][0] = -s, o.r[2][2] = c;
    return o;
}
Xf RotZ(float a)
{
    Xf o = Identity();
    const float c = std::cos(a), s = std::sin(a);
    o.r[0][0] = c, o.r[0][1] = -s, o.r[1][0] = s, o.r[1][1] = c;
    return o;
}

// A panel's offset in its controller's frame, authored for the RIGHT hand: right / up / back (m), then turn (yaw about the
// controller's +Y: + turns the face from +Z toward +X), tilt (about the panel's own +X after the turn: + tips its top toward
// you, the face up -- skelview's -40 deg "toward the eyes" = tilt 40), roll (about the panel's normal: + turns the picture
// counter-clockwise as seen). R = RotY(yaw) * RotX(-tilt) * RotZ(roll).
// MIRROR (the left hand, "Mirror offsets on the left hand"): the same offset seen through the controller's YZ plane, S R S with
// S = diag(-1, 1, 1): right, yaw and roll negate, tilt stays (a proper rotation, so the picture is not mirrored; bp_math.h
// MirrorX is the same).
Xf PanelOffset(float right, float up, float back, float yawDeg, float tiltDeg, float rollDeg, bool mirror)
{
    if (mirror)
    {
        right = -right;
        yawDeg = -yawDeg;
        rollDeg = -rollDeg;
    }
    Xf o = Compose(Compose(RotY(yawDeg * kDeg), RotX(-tiltDeg * kDeg)), RotZ(rollDeg * kDeg));
    o.t[0] = right;
    o.t[1] = up;
    o.t[2] = back;
    return o;
}

// The count's quad on a magazine frame (vrhud.h Snapshot::mag: +X gun right, +Y gun up out of the top, +Z toward the stock):
// upM above the top, facing +Y, its text's up toward the muzzle (-Z) -- RotX(-90 deg): quad +Y -> -Z, quad normal -> +Y.
Xf MagazineQuad(float upM)
{
    Xf q = RotX(-90.0f * kDeg);
    q.t[1] = upM;
    return q;
}

// Rotation angle between two transforms' rotations (radians) and their origins' distance (m).
float AngleBetween(const ::vr::HmdMatrix34_t& a, const ::vr::HmdMatrix34_t& b)
{
    float trace = 0.0f;
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k)
            trace += a.m[k][i] * b.m[k][i];
    const float c = std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f);
    return std::acos(c);
}
float OriginDistance(const ::vr::HmdMatrix34_t& a, const ::vr::HmdMatrix34_t& b)
{
    const float dx = a.m[0][3] - b.m[0][3], dy = a.m[1][3] - b.m[1][3], dz = a.m[2][3] - b.m[2][3];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// ---- DRAWING ----
const COLORREF kPlate = RGB(12, 14, 18), kWhite = RGB(255, 255, 255), kSoft = RGB(205, 210, 218), kDimGrey = RGB(70, 74, 80),
               kFrameGrey = RGB(130, 135, 145), kAmber = RGB(255, 186, 40), kNorth = RGB(255, 92, 64), kPredicted = RGB(120, 200, 255);

// Fonts by size (at 2x) and weight, made on first use; this thread only. ReleaseFonts at the thread's end.
struct FontEntry
{
    int height;
    bool bold;
    HFONT font;
};
std::vector<FontEntry> g_fonts;

HFONT FontOf(int panelPx, bool bold)
{
    const int h = panelPx * kSS;
    for (const FontEntry& f : g_fonts)
        if (f.height == h && f.bold == bold)
            return f.font;
    HFONT f = CreateFontA(-h, 0, 0, 0, bold ? FW_BOLD : FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY, DEFAULT_PITCH, "Segoe UI");
    g_fonts.push_back({h, bold, f});
    return f;
}

void ReleaseFonts()
{
    for (const FontEntry& f : g_fonts)
        if (f.font)
            DeleteObject(f.font);
    g_fonts.clear();
}

// A panel's drawing surface: a 32-bit DIB at kSS x the panel's size, plus a mask of where the backing plates are and one of
// what must be opaque (the shapes drawn with opaque = true: glyph discs, the compass arrow; review L3 2026-12-16 -- a dark or
// grey solid fill was see-through under a = max(r, g, b)). Every method takes the PANEL's pixels (it scales). Finish() gives
// the panel-size premultiplied RGBA.
class Canvas
{
public:
    Canvas(int w, int h) : m_w(w), m_h(h), m_W(w * kSS), m_H(h * kSS)
    {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = m_W;
        bi.bmiHeader.biHeight = -m_H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        m_dc = CreateCompatibleDC(nullptr);
        if (m_dc)
            m_bitmap = CreateDIBSection(m_dc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&m_bits), nullptr, 0);
        if (m_dc && m_bitmap)
        {
            m_old = SelectObject(m_dc, m_bitmap);
            SetBkMode(m_dc, TRANSPARENT);
        }
        m_plate.assign(static_cast<size_t>(m_W) * m_H, 0);
        m_opaque.assign(static_cast<size_t>(m_W) * m_H, 0);
        m_rgba.assign(static_cast<size_t>(m_w) * m_h * 4, 0);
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
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;
    bool Ok() const { return m_dc && m_bitmap && m_bits; }
    int W() const { return m_w; }
    int H() const { return m_h; }

    void Clear()
    {
        GdiFlush();
        memset(m_bits, 0, static_cast<size_t>(m_W) * m_H * 4);
        std::fill(m_plate.begin(), m_plate.end(), static_cast<uint8_t>(0));
        std::fill(m_opaque.begin(), m_opaque.end(), static_cast<uint8_t>(0));
    }
    // Backing plates: the plate colour and the plate mask (software, so the mask and the pixels agree).
    void PlateRound(float l, float t, float r, float b, float radius)
    {
        GdiFlush();
        const float L = l * kSS, T = t * kSS, R = r * kSS, B = b * kSS, rad = radius * kSS;
        const int x0 = std::max(0, static_cast<int>(L)), x1 = std::min(m_W, static_cast<int>(std::ceil(R)));
        const int y0 = std::max(0, static_cast<int>(T)), y1 = std::min(m_H, static_cast<int>(std::ceil(B)));
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
            {
                const float px = x + 0.5f, py = y + 0.5f;
                const float dx = std::max(0.0f, std::max(L + rad - px, px - (R - rad)));
                const float dy = std::max(0.0f, std::max(T + rad - py, py - (B - rad)));
                if (px < L || px > R || py < T || py > B || dx * dx + dy * dy > rad * rad)
                    continue;
                PlatePixel(x, y);
            }
    }
    void PlateCircle(float cx, float cy, float radius) { PlateRound(cx - radius, cy - radius, cx + radius, cy + radius, radius); }

    // opaque: also marks the shape in the opaque mask (Finish: a = 1 there, so a dark or grey fill and any text drawn over it
    // stay solid).
    void FillCircle(float cx, float cy, float radius, COLORREF c, bool opaque = false)
    {
        HBRUSH brush = CreateSolidBrush(c);
        HPEN pen = CreatePen(PS_SOLID, 1, c);
        HGDIOBJ oldBrush = SelectObject(m_dc, brush), oldPen = SelectObject(m_dc, pen);
        Ellipse(m_dc, S(cx - radius), S(cy - radius), S(cx + radius), S(cy + radius));
        SelectObject(m_dc, oldBrush);
        SelectObject(m_dc, oldPen);
        DeleteObject(brush);
        DeleteObject(pen);
        if (opaque)
            MaskCircle(cx, cy, radius);
    }
    // An arc of a ring (the hold progress): from startDeg clockwise as seen (0 = up) through sweepDeg, as a wide-pen polyline.
    void Arc(float cx, float cy, float radius, float width, float startDeg, float sweepDeg, COLORREF c)
    {
        const int n = std::clamp(static_cast<int>(std::fabs(sweepDeg) / 6.0f) + 1, 2, 61);
        POINT pts[62];
        for (int i = 0; i <= n; ++i)
        {
            const float a = (startDeg + sweepDeg * static_cast<float>(i) / static_cast<float>(n)) * kDeg;
            pts[i] = POINT{S(cx + std::sin(a) * radius), S(cy - std::cos(a) * radius)};
        }
        HPEN pen = CreatePen(PS_SOLID, std::max(1, S(width)), c);
        HGDIOBJ old = SelectObject(m_dc, pen);
        Polyline(m_dc, pts, n + 1);
        SelectObject(m_dc, old);
        DeleteObject(pen);
    }
    void Ring(float cx, float cy, float radius, float width, COLORREF c)
    {
        HPEN pen = CreatePen(PS_SOLID, std::max(1, S(width)), c);
        HGDIOBJ oldPen = SelectObject(m_dc, pen), oldBrush = SelectObject(m_dc, GetStockObject(NULL_BRUSH));
        Ellipse(m_dc, S(cx - radius), S(cy - radius), S(cx + radius), S(cy + radius));
        SelectObject(m_dc, oldBrush);
        SelectObject(m_dc, oldPen);
        DeleteObject(pen);
    }
    void Line(float x0, float y0, float x1, float y1, float width, COLORREF c, bool opaque = false)
    {
        HPEN pen = CreatePen(PS_SOLID, std::max(1, S(width)), c);
        HGDIOBJ old = SelectObject(m_dc, pen);
        MoveToEx(m_dc, S(x0), S(y0), nullptr);
        LineTo(m_dc, S(x1), S(y1));
        SelectObject(m_dc, old);
        DeleteObject(pen);
        if (opaque)
            MaskLine(x0, y0, x1, y1, width);
    }
    void FillPoly(const float* xy, int n, COLORREF c, bool opaque = false)
    {
        POINT pts[8];
        n = std::min(n, 8);
        for (int i = 0; i < n; ++i)
            pts[i] = POINT{S(xy[2 * i]), S(xy[2 * i + 1])};
        HBRUSH brush = CreateSolidBrush(c);
        HPEN pen = CreatePen(PS_SOLID, 1, c);
        HGDIOBJ oldBrush = SelectObject(m_dc, brush), oldPen = SelectObject(m_dc, pen);
        Polygon(m_dc, pts, n);
        SelectObject(m_dc, oldBrush);
        SelectObject(m_dc, oldPen);
        DeleteObject(brush);
        DeleteObject(pen);
        if (opaque)
            MaskPoly(pts, n);
    }
    // A border round the whole panel (test content: where the panel is).
    void Frame(COLORREF c, float width)
    {
        const float w = static_cast<float>(m_w), h = static_cast<float>(m_h), e = width * 0.5f;
        Line(e, e, w - e, e, width, c);
        Line(w - e, e, w - e, h - e, width, c);
        Line(w - e, h - e, e, h - e, width, c);
        Line(e, h - e, e, e, width, c);
    }
    void Text(const char* s, float l, float t, float r, float b, int sizePx, bool bold, COLORREF c, UINT align)
    {
        HGDIOBJ old = SelectObject(m_dc, FontOf(sizePx, bold));
        SetTextColor(m_dc, c);
        RECT rc{S(l), S(t), S(r), S(b)};
        DrawTextA(m_dc, s, -1, &rc, align | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(m_dc, old);
    }
    float TextWidth(const char* s, int sizePx, bool bold)
    {
        HGDIOBJ old = SelectObject(m_dc, FontOf(sizePx, bold));
        SIZE size{};
        GetTextExtentPoint32A(m_dc, s, static_cast<int>(strlen(s)), &size);
        SelectObject(m_dc, old);
        return static_cast<float>(size.cx) / kSS;
    }

    // 2x2 box downsample, then premultiplied: a = max(r, g, b), a >= 0.6 x the plate's coverage and a >= the opaque mask's
    // coverage. (GDI leaves the DIB's alpha byte alone; drawn on black, a pixel's brightness is its coverage, so the colour is
    // already premultiplied.)
    const uint8_t* Finish()
    {
        GdiFlush();
        for (int y = 0; y < m_h; ++y)
            for (int x = 0; x < m_w; ++x)
            {
                int sb = 0, sg = 0, sr = 0, sp = 0, so = 0;
                for (int dy = 0; dy < kSS; ++dy)
                    for (int dx = 0; dx < kSS; ++dx)
                    {
                        const size_t i = static_cast<size_t>(y * kSS + dy) * m_W + (x * kSS + dx);
                        const uint8_t* p = m_bits + i * 4;
                        sb += p[0];
                        sg += p[1];
                        sr += p[2];
                        sp += m_plate[i];
                        so += m_opaque[i];
                    }
                const int n = kSS * kSS;
                const int r = sr / n, g = sg / n, b = sb / n, plate = sp / n, opaque = so / n;
                const int a = std::max(std::max(std::max(r, g), std::max(b, (plate * 153 + 127) / 255)), opaque);
                uint8_t* d = &m_rgba[(static_cast<size_t>(y) * m_w + x) * 4];
                d[0] = static_cast<uint8_t>(r);
                d[1] = static_cast<uint8_t>(g);
                d[2] = static_cast<uint8_t>(b);
                d[3] = static_cast<uint8_t>(a);
            }
        return m_rgba.data();
    }

private:
    int S(float v) const { return static_cast<int>(std::lround(v * kSS)); }
    void PlatePixel(int x, int y)
    {
        const size_t i = static_cast<size_t>(y) * m_W + x;
        m_plate[i] = 255;
        uint8_t* p = m_bits + i * 4;
        p[0] = GetBValue(kPlate);
        p[1] = GetGValue(kPlate);
        p[2] = GetRValue(kPlate);
    }
    // THE OPAQUE MASK (review L3): software, in canvas pixels -- a pixel whose centre is inside the shape GDI fills. Only the
    // mask is written (GDI draws the shape's colour), so no GdiFlush is needed.
    void MaskPixel(int x, int y) { m_opaque[static_cast<size_t>(y) * m_W + x] = 255; }
    void MaskCircle(float cx, float cy, float radius)
    {
        const float X = cx * kSS, Y = cy * kSS, R = radius * kSS;
        const int x0 = std::max(0, static_cast<int>(X - R)), x1 = std::min(m_W, static_cast<int>(std::ceil(X + R)));
        const int y0 = std::max(0, static_cast<int>(Y - R)), y1 = std::min(m_H, static_cast<int>(std::ceil(Y + R)));
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
            {
                const float dx = x + 0.5f - X, dy = y + 0.5f - Y;
                if (dx * dx + dy * dy <= R * R)
                    MaskPixel(x, y);
            }
    }
    // A pen line (round caps, as GDI's wide pens): within half the pen's width of the segment.
    void MaskLine(float x0f, float y0f, float x1f, float y1f, float width)
    {
        const float AX = x0f * kSS, AY = y0f * kSS, BX = x1f * kSS, BY = y1f * kSS;
        const float h = static_cast<float>(std::max(1, S(width))) * 0.5f;
        const float ex = BX - AX, ey = BY - AY, len2 = ex * ex + ey * ey;
        const int x0 = std::max(0, static_cast<int>(std::min(AX, BX) - h)), x1 = std::min(m_W, static_cast<int>(std::ceil(std::max(AX, BX) + h)));
        const int y0 = std::max(0, static_cast<int>(std::min(AY, BY) - h)), y1 = std::min(m_H, static_cast<int>(std::ceil(std::max(AY, BY) + h)));
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
            {
                const float px = x + 0.5f - AX, py = y + 0.5f - AY;
                const float t = len2 > 1e-6f ? std::clamp((px * ex + py * ey) / len2, 0.0f, 1.0f) : 0.0f;
                const float dx = px - t * ex, dy = py - t * ey;
                if (dx * dx + dy * dy <= h * h)
                    MaskPixel(x, y);
            }
    }
    // A polygon (the same canvas points GDI was given; even-odd).
    void MaskPoly(const POINT* pts, int n)
    {
        if (n < 3)
            return;
        LONG l = pts[0].x, r = pts[0].x, t = pts[0].y, b = pts[0].y;
        for (int i = 1; i < n; ++i)
        {
            l = std::min(l, pts[i].x);
            r = std::max(r, pts[i].x);
            t = std::min(t, pts[i].y);
            b = std::max(b, pts[i].y);
        }
        const int x0 = std::max(0, static_cast<int>(l)), x1 = std::min(m_W, static_cast<int>(r) + 1);
        const int y0 = std::max(0, static_cast<int>(t)), y1 = std::min(m_H, static_cast<int>(b) + 1);
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
            {
                const float px = x + 0.5f, py = y + 0.5f;
                bool inside = false;
                for (int i = 0, j = n - 1; i < n; j = i++)
                {
                    const float xi = static_cast<float>(pts[i].x), yi = static_cast<float>(pts[i].y);
                    const float xj = static_cast<float>(pts[j].x), yj = static_cast<float>(pts[j].y);
                    if ((yi > py) != (yj > py) && px < (xj - xi) * (py - yi) / (yj - yi) + xi)
                        inside = !inside;
                }
                if (inside)
                    MaskPixel(x, y);
            }
    }

    int m_w, m_h, m_W, m_H;
    HDC m_dc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HGDIOBJ m_old = nullptr;
    uint8_t* m_bits = nullptr;
    std::vector<uint8_t> m_plate;
    std::vector<uint8_t> m_opaque; // (review L3) shapes drawn with opaque = true
    std::vector<uint8_t> m_rgba;
};

// The glyph's colour: the button's (Xbox) colour for A / B / X / Y (and their double presses "2xA"), grey for the rest.
COLORREF ButtonColour(const char* label, COLORREF* text)
{
    const size_t n = strlen(label);
    char key = 0;
    if (n == 1)
        key = label[0];
    else if (n == 3 && label[0] == '2' && label[1] == 'x')
        key = label[2];
    *text = kWhite;
    switch (key)
    {
    case 'A': return RGB(48, 190, 70);
    case 'B': return RGB(228, 60, 56);
    case 'X': return RGB(52, 122, 245);
    case 'Y':
        *text = RGB(20, 20, 20);
        return RGB(246, 200, 40);
    default: return RGB(110, 116, 128);
    }
}

struct PromptRow
{
    char label[8];
    char verb[48];   // (with "Hold: " in front for a hold prompt)
    bool hold, dim;
    float progress; // 0..1, < 0 = not known (the ring alone)
};

// A colour halfway to the plate (a dimmed prompt: the game shows it in a non-normal style).
COLORREF Dimmed(COLORREF c)
{
    return RGB((GetRValue(c) + GetRValue(kPlate)) / 2, (GetGValue(c) + GetGValue(kPlate)) / 2, (GetBValue(c) + GetBValue(kPlate)) / 2);
}

// PROMPT (512 x 192): one to three rows, centred -- a coloured button glyph with its label, then the verb, on a pill-shaped
// plate. A hold prompt (2026-12-16 third pass): a ring round the glyph, its progress arc in amber when the game gives it, and the
// verb with "Hold: " in front. A dimmed one (the game's non-normal style): the glyph and the verb halfway to the plate.
void DrawPrompt(Canvas& c, const PromptRow* rows, int n, bool test)
{
    c.Clear();
    const float rowH = 64.0f, top0 = (static_cast<float>(c.H()) - rowH * static_cast<float>(n)) * 0.5f;
    for (int i = 0; i < n; ++i)
    {
        const PromptRow& r = rows[i];
        const float top = top0 + rowH * static_cast<float>(i);
        const float textW = c.TextWidth(r.verb, 34, true);
        const float right = std::min(static_cast<float>(c.W()) - 4.0f, 76.0f + textW + 18.0f);
        c.PlateRound(4.0f, top + 4.0f, right, top + rowH - 4.0f, 28.0f);
        COLORREF textColour = kWhite;
        COLORREF glyph = ButtonColour(r.label, &textColour);
        if (r.dim)
            glyph = Dimmed(glyph);
        // (a hold prompt's glyph a little smaller, its ring round it inside the plate)
        const float glyphR = r.hold ? 21.0f : 24.0f;
        c.FillCircle(36.0f, top + 32.0f, glyphR, glyph, true); // (opaque: the grey disc and a dark "Y" on yellow stay solid)
        if (r.hold)
        {
            c.Ring(36.0f, top + 32.0f, 25.5f, 3.0f, kDimGrey);
            if (r.progress > 0.0f)
                c.Arc(36.0f, top + 32.0f, 25.5f, 3.5f, 0.0f, 360.0f * std::min(r.progress, 1.0f), kAmber);
        }
        const size_t len = strlen(r.label);
        const int labelPx = len >= 4 ? 14 : len == 3 ? 17 : len == 2 ? 21 : 30;
        c.Text(r.label, 10.0f, top + 8.0f, 62.0f, top + 56.0f, labelPx, true, textColour, DT_CENTER);
        c.Text(r.verb, 72.0f, top + 4.0f, static_cast<float>(c.W()) - 8.0f, top + rowH - 4.0f, 34, true, r.dim ? Dimmed(kWhite) : kWhite, DT_LEFT);
    }
    if (test)
        c.Frame(kFrameGrey, 2.0f);
}

struct WatchView
{
    bool hasTarget = false; // a target (Snapshot compass.valid / test): the distance and its line; else "no target"
    bool hasArrow = false, hasNorth = false, dim = false, test = false, looked = false;
    float arrowDeg = 0.0f, northDeg = 0.0f, lookDeg = 0.0f;
    char dist[16] = "";
    char label[40] = "";
    // (2026-12-17, COMPASS SWIPE) the mode line ("Picked" amber when picked, else the mode's Auto; empty = none) and the ring
    // round the face: 0 none, 1 the gun hand in the swipe box (amber), 2 holding (green), 3 held past the hold (blue), 4 the
    // box live with "Show grip slots" on (thin grey).
    char mode[24] = "";
    bool picked = false;
    int ring = 0;
};

// WATCH (256 x 256): a round plate, the rose (ring, N / E / S / W at the world's north as the face sees it -- dimmed when
// the face is near vertical, where the horizontal directions all project onto one line), the target arrow, the distance in
// the middle and the target's line under it -- with no target (review M1 2026-12-16) only the rose and "no target", so north
// can be checked. Angles: clockwise from the face's up, as seen.
void DrawWatch(Canvas& c, const WatchView& v)
{
    c.Clear();
    const float cx = 128.0f, cy = 128.0f;
    c.PlateCircle(cx, cy, 124.0f);
    const COLORREF rose = v.dim ? kDimGrey : kSoft;
    c.Ring(cx, cy, 112.0f, 3.0f, rose);
    if (v.hasNorth)
    {
        static const char* const kCardinal[4] = {"N", "E", "S", "W"};
        for (int k = 0; k < 12; ++k)
        {
            const float a = (v.northDeg + 30.0f * static_cast<float>(k)) * kDeg;
            const float sx = std::sin(a), sy = -std::cos(a);
            const bool cardinal = k % 3 == 0;
            const float inner = cardinal ? 98.0f : 104.0f;
            c.Line(cx + sx * inner, cy + sy * inner, cx + sx * 111.0f, cy + sy * 111.0f, cardinal ? 4.0f : 2.0f, k == 0 && !v.dim ? kNorth : rose);
            if (cardinal)
            {
                const float r = 84.0f;
                const float lx = cx + sx * r, ly = cy + sy * r;
                c.Text(kCardinal[k / 3], lx - 14.0f, ly - 14.0f, lx + 14.0f, ly + 14.0f, k == 0 ? 24 : 17, k == 0, k == 0 && !v.dim ? kNorth : rose,
                       DT_CENTER);
            }
        }
    }
    if (v.hasTarget)
    {
        c.Text(v.dist, cx - 60.0f, cy - 22.0f, cx + 60.0f, cy + 22.0f, 32, true, kWhite, DT_CENTER);
        c.Text(v.label, 44.0f, 162.0f, 212.0f, 186.0f, 15, false, kSoft, DT_CENTER);
    }
    else
        c.Text("no target", cx - 60.0f, cy - 16.0f, cx + 60.0f, cy + 16.0f, 20, false, kSoft, DT_CENTER);
    if (v.hasArrow)
    {
        const float a = v.arrowDeg * kDeg;
        const float dx = std::sin(a), dy = -std::cos(a), px = std::cos(a), py = std::sin(a);
        const float tip = 96.0f, base = 58.0f, half = 17.0f;
        const float tri[6] = {cx + dx * tip, cy + dy * tip, cx + dx * base + px * half, cy + dy * base + py * half,
                              cx + dx * base - px * half, cy + dy * base - py * half};
        c.FillPoly(tri, 3, kAmber, true); // (opaque, review L3)
        c.Line(cx + dx * 40.0f, cy + dy * 40.0f, cx + dx * base, cy + dy * base, 7.0f, kAmber, true);
    }
    // (2026-12-17, COMPASS SWIPE) the mode line: "Picked" bold amber while a swiped marker is the target, else the mode's Auto
    // ("Priority"). (Review: it sat at cy-58..cy-36, right across the arrow's stem when the target is ahead -- the common case.)
    // Now just above the distance, inside the stem's inner end (radius 40: y 88 when ahead), and drawn AFTER the arrow on its own
    // small plate, so a diagonal arrow can't cover it either (at most a corner of the arrow goes under the plate).
    if (v.mode[0])
    {
        const float half = std::min(68.0f, 0.5f * c.TextWidth(v.mode, 14, v.picked) + 6.0f);
        c.PlateRound(cx - half, cy - 39.0f, cx + half, cy - 18.0f, 10.0f);
        c.Text(v.mode, cx - 68.0f, cy - 38.0f, cx + 68.0f, cy - 20.0f, 14, v.picked, v.picked ? kAmber : kSoft, DT_CENTER);
    }
    if (v.test)
    {
        char line[48];
        snprintf(line, sizeof(line), "TEST  look %.0f deg (%s)", v.lookDeg, v.looked ? "shown" : "hidden");
        c.Text(line, 30.0f, 64.0f, 226.0f, 84.0f, 14, false, kSoft, DT_CENTER);
        c.Frame(kFrameGrey, 2.0f);
    }
    // (2026-12-17, COMPASS SWIPE) the ring round the face, drawn last: the gun hand's grab on the swipe box (game.cpp
    // BodySlotsFrame) -- amber in the box, green holding (the wrist screen's held colour), blue past the hold; thin grey = live.
    if (v.ring >= 1 && v.ring <= 4)
        c.Ring(cx, cy, 120.0f, v.ring == 4 ? 2.5f : 6.0f, v.ring == 1 ? kAmber : v.ring == 2 ? RGB(70, 230, 90) : v.ring == 3 ? kPredicted : kFrameGrey);
}

// AMMO (128 x 64): the count big (a predicted count light blue), "+1" for a chambered round, the reserve small beside it.
void DrawAmmo(Canvas& c, int count, int reserve, bool predicted, bool plusOne, bool showReserve, bool test)
{
    c.Clear();
    c.PlateRound(2.0f, 2.0f, 126.0f, 62.0f, 14.0f);
    char main[16];
    snprintf(main, sizeof(main), "%d%s", count, plusOne ? "+1" : "");
    const COLORREF colour = predicted ? kPredicted : kWhite;
    if (showReserve)
    {
        char res[16];
        snprintf(res, sizeof(res), "/%d", reserve);
        c.Text(main, 4.0f, 2.0f, 82.0f, 62.0f, 42, true, colour, DT_RIGHT);
        c.Text(res, 84.0f, 12.0f, 126.0f, 56.0f, 18, true, kSoft, DT_LEFT);
    }
    else
        c.Text(main, 2.0f, 2.0f, 126.0f, 62.0f, 44, true, colour, DT_CENTER);
    if (test)
        c.Frame(kFrameGrey, 2.0f);
}

// CENTRE DOT (2026-12-23): a bright dot in a dark ring (both solid), centred on the 64 x 64 canvas.
void DrawCentreDot(Canvas& c)
{
    c.Clear();
    c.FillCircle(32.0f, 32.0f, 12.0f, RGB(12, 12, 12), true);
    c.FillCircle(32.0f, 32.0f, 7.0f, RGB(120, 255, 120), true);
}

// TEST (512 x 256): the panel's frame, an axis cross (+X right red, +Y up green: the overlay's own axes as SteamVR shows
// them) and live numbers.
void DrawTest(Canvas& c, const std::vector<std::string>& lines)
{
    c.Clear();
    c.PlateRound(2.0f, 2.0f, 510.0f, 254.0f, 18.0f);
    c.Frame(kFrameGrey, 2.0f);
    const COLORREF red = RGB(255, 70, 70), green = RGB(70, 230, 90);
    const float ox = 70.0f, oy = 180.0f;
    c.Line(ox, oy, ox + 74.0f, oy, 5.0f, red);
    const float hx[6] = {ox + 86.0f, oy, ox + 70.0f, oy - 10.0f, ox + 70.0f, oy + 10.0f};
    c.FillPoly(hx, 3, red);
    c.Text("+X", ox + 88.0f, oy - 16.0f, ox + 140.0f, oy + 16.0f, 22, true, red, DT_LEFT);
    c.Line(ox, oy, ox, oy - 74.0f, 5.0f, green);
    const float hy[6] = {ox, oy - 86.0f, ox - 10.0f, oy - 70.0f, ox + 10.0f, oy - 70.0f};
    c.FillPoly(hy, 3, green);
    c.Text("+Y", ox - 30.0f, oy - 118.0f, ox + 30.0f, oy - 88.0f, 22, true, green, DT_CENTER);
    float y = 12.0f;
    for (size_t k = 0; k < lines.size() && y <= 230.0f; ++k, y += 30.0f)
        c.Text(lines[k].c_str(), 168.0f, y, 504.0f, y + 30.0f, 19, k == 0, kWhite, DT_LEFT);
}

// ---- THE WRIST SCREEN (2026-12-16; settings.h kVrHudWrist; research scratchpad trace2/wrist.md with verify.md) ----
// A row: the label left, the value right. style: normal, dim (greyed: a last-seen value), target (amber with a bar at the left
// edge: the compass's target). arrow: a small arrow before the label, turned arrowDeg clockwise from the screen's up (Markers: the
// marker's direction from where the headset faces -- up = ahead).
enum : uint8_t
{
    kRowNormal,
    kRowDim,
    kRowTarget,
};
struct WristRow
{
    char label[48] = ""; // (2026-12-23, review vrhud-panels[1]: was 32 -- the RB menu page's 34-35 character lines were cut)
    char value[40] = "";
    uint8_t style = kRowNormal;
    bool arrow = false;
    int arrowDeg = 0;
};
constexpr int kWristRowsMax = 12; // 6 a page; the compact Slots page two columns of 6
struct WristView
{
    char title[40] = "";
    int pageAt = 0, pageCount = 0; // the dots: this page among the pages turned on
    WristRow rows[kWristRowsMax];
    int n = 0;
    bool compact = false; // two columns of small label over value (the Slots page)
    int border = 0;       // the gun hand's grab: 0 none, 1 in the box (amber), 2 holding (green), 3 held past the hold (blue),
                          // 4 the box live with "Show grip slots" on (thin grey; 2026-12-17)
    bool flash = false;   // the title amber for 150 ms after a page change
    bool test = false;
    int lookDeg = -1;
    void Add(const char* label, const char* value, uint8_t style = kRowNormal)
    {
        if (n >= kWristRowsMax)
            return;
        WristRow& r = rows[n++];
        snprintf(r.label, sizeof(r.label), "%s", label ? label : "");
        snprintf(r.value, sizeof(r.value), "%s", value ? value : "");
        r.style = style;
        r.arrow = false;
        r.arrowDeg = 0;
    }
};
const COLORREF kWristDim = RGB(118, 124, 134), kWristHeld = RGB(70, 230, 90);

// WRIST (512 x 384): a rounded plate; the title (the page's name) left and a dot per page turned on right (this one filled), a
// rule under them; then up to 6 rows -- the label 25 px left, the value 28 px bold right -- or, compact, two columns of 6 cells
// (a 17 px label over a 22 px bold value). The border shows the gun hand's grab (game.cpp BodySlotsFrame).
void DrawWrist(Canvas& c, const WristView& v)
{
    c.Clear();
    const float W = static_cast<float>(c.W()), H = static_cast<float>(c.H());
    c.PlateRound(2.0f, 2.0f, W - 2.0f, H - 2.0f, 22.0f);
    c.Text(v.title, 22.0f, 8.0f, W - 40.0f - 22.0f * static_cast<float>(v.pageCount), 60.0f, 30, true, v.flash ? kAmber : kWhite, DT_LEFT);
    for (int d = 0; d < v.pageCount; ++d)
    {
        const float cx = W - 30.0f - 22.0f * static_cast<float>(v.pageCount - 1 - d), cy = 34.0f;
        if (d == v.pageAt)
            c.FillCircle(cx, cy, 7.0f, v.flash ? kAmber : kWhite, true);
        else
            c.Ring(cx, cy, 6.0f, 2.0f, kWristDim);
    }
    c.Line(16.0f, 64.0f, W - 16.0f, 64.0f, 2.0f, kDimGrey);
    const float top = 70.0f, rowH = (H - 8.0f - top) / 6.0f;
    auto arrow = [&](float cx, float cy, float r, int deg, COLORREF col) {
        const float a = static_cast<float>(deg) * kDeg;
        const float dx = std::sin(a), dy = -std::cos(a), px = std::cos(a), py = std::sin(a);
        const float tri[6] = {cx + dx * r, cy + dy * r, cx - dx * r * 0.7f + px * r * 0.75f, cy - dy * r * 0.7f + py * r * 0.75f,
                              cx - dx * r * 0.7f - px * r * 0.75f, cy - dy * r * 0.7f - py * r * 0.75f};
        c.FillPoly(tri, 3, col, true);
    };
    for (int i = 0; i < v.n && i < (v.compact ? kWristRowsMax : 6); ++i)
    {
        const WristRow& r = v.rows[i];
        const COLORREF lc = r.style == kRowDim ? kWristDim : kSoft;
        const COLORREF vc = r.style == kRowDim ? kWristDim : r.style == kRowTarget ? kAmber : kWhite;
        if (v.compact)
        {
            const int col = i / 6, row = i % 6;
            const float x0 = col ? W * 0.5f + 6.0f : 18.0f, x1 = col ? W - 18.0f : W * 0.5f - 6.0f, y = top + rowH * static_cast<float>(row);
            c.Text(r.label, x0, y + 2.0f, x1, y + 22.0f, 17, false, lc, DT_LEFT);
            c.Text(r.value, x0, y + 20.0f, x1, y + rowH - 2.0f, 22, true, vc, DT_LEFT);
            continue;
        }
        const float y = top + rowH * static_cast<float>(i);
        if (r.style == kRowTarget)
            c.Line(10.0f, y + 9.0f, 10.0f, y + rowH - 9.0f, 5.0f, kAmber, true);
        float lx = 22.0f;
        if (r.arrow)
        {
            arrow(38.0f, y + rowH * 0.5f, 13.0f, r.arrowDeg, vc);
            lx = 60.0f;
        }
        // (2026-12-23, review vrhud-panels[1]) a row without a value -- a note: the RB menu page's how-to lines, "None in the
        // categories on" -- has the row's whole width for its label (up to 468 px; those lines are 300-420 px at 25 px), not the
        // label column's 278 px, which ended them with an ellipsis
        c.Text(r.label, lx, y, r.value[0] ? 300.0f : W - 22.0f, y + rowH, 25, false, lc, DT_LEFT);
        c.Text(r.value, 170.0f, y, W - 22.0f, y + rowH, 28, true, vc, DT_RIGHT);
    }
    if (v.border == 4)
        c.Frame(kFrameGrey, 3.0f); // (2026-12-17: the box live, "Show grip slots" on)
    else if (v.border)
        c.Frame(v.border == 1 ? kAmber : v.border == 2 ? kWristHeld : kPredicted, 6.0f);
    if (v.test)
    {
        char line[48];
        snprintf(line, sizeof(line), "TEST  look %d deg", v.lookDeg);
        c.Text(line, 200.0f, H - 30.0f, W - 22.0f, H - 6.0f, 15, false, kSoft, DT_RIGHT);
        if (!v.border)
            c.Frame(kFrameGrey, 2.0f);
    }
}

// Degrees into 0..360, and its 8-point compass name.
float Wrap360(float d)
{
    d = std::fmod(d, 360.0f);
    return d < 0.0f ? d + 360.0f : d;
}
const char* CardinalOf(float deg)
{
    static const char* const kNames[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    return kNames[static_cast<int>(Wrap360(deg + 22.5f) / 45.0f) & 7];
}
void FormatDist(char* out, size_t n, float m)
{
    if (m >= 1000.0f)
        snprintf(out, n, "%.1f km", m / 1000.0f);
    else
        snprintf(out, n, "%.0f m", m);
}

// The pages (values appended, never reordered: settings.h kVrHudWristPageNames). Built from the snapshot here (no game memory).
enum WristPage
{
    kPageWeapon,
    kPageStatus,
    kPageMarkers,
    kPageSlots,
    // (2026-12-23, RB MENU PAGE; user: "The selection wheel did not appear as a selectable panel in the settings") NOT a settings
    // page: the game HUD's RB menu page chosen while the game doesn't draw the menu -- a note on this panel instead of a black plate.
    kPageRbClosed,
};
const char* WristPageName(int page)
{
    if (page >= 0 && page < settings::kVrHudWristPages)
        return settings::kVrHudWristPageNames[page];
    return page == kPageRbClosed ? "RB menu (closed)" : "no page";
}
const char* const kVisionText[3] = {"Off", "Thermal", "Night vision"};
// The weapon component's slot records (hudsrc kSlotRecord 0 / 1 / 2): LIKELY primary / sidearm / secondary (the select ids 0x3E /
// 0x3F / 0x40 pick slot 0 / 1 / 2) -- unverified (wrist.md: Ammo watch on, hold each weapon, read "rec slot k").
const char* const kWeaponSlotText[3] = {"Primary", "Sidearm", "Secondary"};

void WeaponPage(const Snapshot& s, WristView& v)
{
    const auto& w = s.weapon;
    char value[40];
    if (!w.valid)
    {
        snprintf(v.title, sizeof(v.title), "Weapon");
        v.Add("No weapon in the hands", "", kRowDim);
    }
    else
    {
        snprintf(v.title, sizeof(v.title), "Weapon: %s", w.slot >= 0 && w.slot < 3 ? kWeaponSlotText[w.slot] : "in the hands");
        // ROUNDS: magazine (+1 chambered) / capacity, the reserve after it; a reserve-fed gun (magazine stays 0): the record's
        // rounds in the gun.
        char cap[12], res[20];
        snprintf(cap, sizeof(cap), w.capacity > 0 ? "%d" : "?", w.capacity);
        if (w.reserve >= 0)
            snprintf(res, sizeof(res), ", %d left", w.reserve);
        else
            res[0] = 0;
        if (w.reserveFed && w.loaded >= 0)
            snprintf(value, sizeof(value), "%d in the gun%s", w.loaded, res);
        else if (w.countsOk)
            snprintf(value, sizeof(value), "%d%s / %s%s", w.mag, w.chamber > 0 ? "+1" : "", cap, res);
        else
            snprintf(value, sizeof(value), "-%s", res);
        v.Add("Rounds", value);
        // SIGHT: the scope slot's mode (OPTIC ALTERNATE: 0 the base set, else the alternate; 3 = no attachment in the slot) and
        // the item's sight +0x9C, raw.
        const int scope = w.attachOk ? w.attach[4] : -1;
        if (scope < 0)
            snprintf(value, sizeof(value), "sight %d", w.sight);
        else if (scope == 3)
            snprintf(value, sizeof(value), "no scope (sight %d)", w.sight);
        else
            snprintf(value, sizeof(value), "%s %d (sight %d)", scope == 0 ? "main" : "alternate", scope, w.sight);
        v.Add("Sight", value);
        // FIRE MODE / MUZZLE: attachment slots 6 / 2 as the game's raw numbers (3 = none) until a test maps them.
        if (w.attachOk)
            snprintf(value, sizeof(value), "%d / %d (raw)", w.attach[6], w.attach[2]);
        else
            snprintf(value, sizeof(value), "- / -");
        v.Add("Fire mode / muzzle", value);
    }
    v.Add("Vision", kVisionText[s.status.vision >= 0 && s.status.vision <= 2 ? s.status.vision : 0]);
    // THE OTHER SLOTS, greyed: their rounds in the gun / reserve as last read -- all three with no gun; the two others with the
    // gun's record matched; with a gun whose record isn't matched (one of the three may be the gun itself, e.g. right after an
    // equip) the first two seen, so the page stays within its 6 rows (review 2026-12-16 #2 / #5).
    int others = 0;
    for (int k = 0; k < 3; ++k)
    {
        if (w.valid && w.slot >= 0 && k == w.slot)
            continue;
        if (!w.others[k].seen)
            continue;
        if (w.valid && w.slot < 0 && others >= 2)
            break;
        snprintf(value, sizeof(value), "%d in, %d left", w.others[k].loaded, w.others[k].reserve);
        v.Add(kWeaponSlotText[k], value, kRowDim);
        ++others;
    }
}

// facingDeg: where the headset faces (world degrees clockwise from north), < -999 = not known.
void StatusPage(const Snapshot& s, WristView& v, float facingDeg)
{
    const auto& st = s.status;
    snprintf(v.title, sizeof(v.title), "Status");
    char value[40];
    const bool inVehicle = st.vehiclePhase != 0;
    if (inVehicle)
    {
        static const char* const kPhase[4] = {"", "boarding", "seated", "leaving"};
        const char* type = vehicle::TypeName(static_cast<vehicle::Type>(st.vehicleType)); // (a name table, no game memory)
        snprintf(value, sizeof(value), "%s, %s", type && *type ? type : "?", kPhase[std::clamp(st.vehiclePhase, 0, 3)]);
        value[0] = static_cast<char>(toupper(static_cast<unsigned char>(value[0])));
        v.Add("Vehicle", value);
    }
    else
    {
        static const char* const kStance[3] = {"Standing", "Crouched", "Prone"};
        static const char* const kSpeed[4] = {"Idle", "Walk", "Run", "Sprint"};
        v.Add("Stance", st.stance >= 0 && st.stance <= 2 ? kStance[st.stance] : "-");
        v.Add("Speed", st.speed >= 0 && st.speed <= 3 ? kSpeed[st.speed] : "-");
        v.Add("Aim", st.aim == 1 ? "ADS" : st.aim == 2 ? "Hip" : st.aim == 0 ? "Other" : "-");
    }
    if (facingDeg > -999.0f)
    {
        const float f = Wrap360(facingDeg);
        snprintf(value, sizeof(value), "%03d %s", static_cast<int>(f + 0.5f) % 360, CardinalOf(f));
        v.Add("Facing", value);
    }
    else if (st.hudHeadingValid)
    {
        const float f = Wrap360(st.hudHeadingDeg);
        snprintf(value, sizeof(value), "%03d %s", static_cast<int>(f + 0.5f) % 360, CardinalOf(f));
        v.Add("Heading (game)", value);
    }
    else
        v.Add("Facing", "-");
    if (st.camValid)
        snprintf(value, sizeof(value), "%.0f, %.0f, %.0f", st.pos[0], st.pos[1], st.pos[2]);
    else
        snprintf(value, sizeof(value), "-");
    v.Add("Grid x, y, z (m)", value);
    if (inVehicle)
        v.Add("Vision", kVisionText[st.vision >= 0 && st.vision <= 2 ? st.vision : 0]);
}

void MarkersPage(const Snapshot& s, WristView& v, float facingDeg)
{
    const auto& mk = s.markers;
    snprintf(v.title, sizeof(v.title), "Markers (%d)", mk.total);
    if (!mk.scanOk)
    {
        v.Add("Scanning the markers ...", "", kRowDim);
        return;
    }
    if (mk.n <= 0)
    {
        v.Add("None in the categories on", "", kRowDim); // (2026-12-16 evening: VR HUD's "Markers" category grid)
        return;
    }
    for (int i = 0; i < mk.n && i < kWristMarkers; ++i)
    {
        const auto& m = mk.m[i];
        char label[32], value[40], dist[16];
        // (2026-12-16 evening; user: "We need a way to limit it to categories": the category's name -- the game's raw kind
        // number only for Other, still unnamed; " route" dropped: mgr+0x108 was the looked-at marker, not the route)
        const char* cn = m.cat < settings::kMarkerCats ? settings::kMarkerCatNames[m.cat] : "?";
        if (m.cat == settings::kMarkerCats - 1)
            snprintf(label, sizeof(label), "%s 0x%X%s", cn, m.kind, m.area ? " area" : "");
        else
            snprintf(label, sizeof(label), "%s%s", cn, m.area ? " area" : "");
        FormatDist(dist, sizeof(dist), m.dist);
        const float b = Wrap360(m.bearingDeg);
        snprintf(value, sizeof(value), "%s %03d, %s", CardinalOf(b), static_cast<int>(b + 0.5f) % 360, dist);
        v.Add(label, value, m.target ? kRowTarget : kRowNormal);
        if (facingDeg > -999.0f)
        {
            // (10 deg steps: a head turn redraws the page every 10 deg, not every frame)
            WristRow& r = v.rows[v.n - 1];
            r.arrow = true;
            r.arrowDeg = static_cast<int>(std::lround(Wrap360(m.bearingDeg - facingDeg) / 10.0f)) * 10 % 360;
        }
    }
}

// RB MENU CLOSED (2026-12-23, RB MENU PAGE): the game HUD's RB menu page while the game doesn't draw the menu.
void RbClosedPage(WristView& v)
{
    snprintf(v.title, sizeof(v.title), "RB menu");
    // (2026-12-23, LOOT POPUP RELABELLED: the element the census called the RB menu was the loot popup; the RB menu is learnt from
    // RB presses -- hudcap.cpp -- and until then this page says so)
    if (!hudcap::WheelKnown())
    {
        v.Add("RB menu: not identified yet", "");
        v.Add("Run the delayed census with RB held", "", kRowDim);
        v.Add("(or open the RB menu twice: learnt)", "", kRowDim);
        return;
    }
    // (2026-12-23 review: the wheel is open but its picture for this mode isn't learnt yet -- learnt ~0.7 s into the open)
    if (hudcap::WheelLearning())
    {
        v.Add("RB menu open", "");
        v.Add("Learning the RB wheel...", "", kRowDim);
        char label[40], line[48];
        hudcap::WheelLabel(label, sizeof(label));
        snprintf(line, sizeof(line), "Picture: %s", label);
        v.Add(line, "", kRowDim);
        return;
    }
    v.Add("RB menu closed", "");
    v.Add("Hold RB in game: items, team orders", "", kRowDim);
    v.Add("Shown here while the game draws it", "", kRowDim);
    // (2026-12-23, RB WHEEL DETECTION: the game's own wheel state now; each mode's picture learnt at its first open -- "?" until then)
    if (hudcap::WheelStateKnown())
    {
        char label[40], line[48];
        hudcap::WheelLabel(label, sizeof(label));
        snprintf(line, sizeof(line), "Picture: %s", label);
        v.Add(line, "", kRowDim);
    }
}

// SLOTS: the mod's own grip slots -- each action and where it is (a left / right pair as "L+R"), the pouch, the NVG grab, the
// attachment actions, this screen's page swap and (2026-12-17) the compass watch's swipe. Settings only.
void SlotsPage(WristView& v)
{
    snprintf(v.title, sizeof(v.title), "Grip slots");
    v.compact = true;
    // The slots' places, short: pairs (left, right) and their part's name.
    static const struct
    {
        int l, r;
        const char* part;
    } kPairs[] = {{0, 1, "Stomach"}, {2, 3, "Chest"}, {4, 5, "Hip"}, {6, 7, "Shoulder"}, {9, 10, "Hip rear"}};
    bool done[settings::kSlotCount] = {};
    for (int i = 0; i < settings::kSlotCount && v.n < kWristRowsMax; ++i)
    {
        if (done[i] || i == settings::kSlotPouch || settings::kSlotPriority[i] <= 0)
            continue;
        const int a = std::clamp(settings::kSlotAction[i], 0, settings::kSlotActionCount - 1);
        if (a == 0)
            continue;
        // Every slot with this same action (and custom id): one cell, its places listed.
        std::string where;
        for (const auto& p : kPairs)
        {
            auto same = [&](int j) {
                return !done[j] && settings::kSlotPriority[j] > 0 && std::clamp(settings::kSlotAction[j], 0, settings::kSlotActionCount - 1) == a &&
                       (a != settings::kSlotActionCustom || settings::kSlotGameId[j] == settings::kSlotGameId[i]);
            };
            const bool l = same(p.l), r = same(p.r);
            if (!l && !r)
                continue;
            if (!where.empty())
                where += ", ";
            where += std::string(p.part) + (l && r ? " L+R" : l ? " L" : " R");
            if (l)
                done[p.l] = true;
            if (r)
                done[p.r] = true;
        }
        char action[40];
        if (a == settings::kSlotActionCustom)
            snprintf(action, sizeof(action), "Game action 0x%03X", static_cast<unsigned>(settings::kSlotGameId[i]));
        else
            snprintf(action, sizeof(action), "%s", settings::kSlotActionNames[a]);
        v.Add(where.c_str(), action);
    }
    if (settings::kManualReload)
        v.Add("Magazine pouch", "New magazine");
    if (settings::kNvgGrab)
        v.Add("Goggles: quick grip", settings::kNvgGrabMode == 1 ? "Cycle vision" : "Goggles on / off");
    if (settings::kAttachMove)
        v.Add("Attachments (off hand)", "Drag to move");
    else
        for (int a = 0; a < settings::kAttachCount; ++a)
        {
            const int act = settings::kAttachAction[a];
            if (act <= 0 || act >= settings::kAttachChoiceCount)
                continue;
            const char* name = settings::kAttachActionNames.names[act];
            if (!name || !*name)
                continue;
            char label[32];
            snprintf(label, sizeof(label), "%s (off hand)", settings::kAttachNames[a]);
            v.Add(label, name);
        }
    // (2026-12-30, CHEST ATAK: on the chest either hand swaps the pages, and a grip on the mount holds it open / stows it -- the
    // review's hold toggle, game.cpp ChestAtakToggle. HINGE BY HAND: a grip on the screen or the mount swings it instead -- a tap on
    // the screen is still the page swap)
    const bool chest = settings::kVrHudWristPlace == 1;
    if (settings::kVrHudWristGrab && settings::kVrHudWristGrabPriority > 0)
        v.Add(chest ? "This screen (either hand)" : "This screen (gun hand)", settings::kVrHudWristGrabHold == 0 ? "Tap next, hold back" : "Tap: next page");
    if (chest && settings::kVrHudChestHinge && settings::kVrHudWristGrabPriority > 0)
        v.Add("Its hinge (either hand)", "Grip and swing it");
    else if (chest && settings::kVrHudChestGrip && settings::kVrHudWristGrabPriority > 0)
        v.Add("Chest mount (either hand)", "Grip: hold open / stow");
    // (2026-12-17) the compass watch's swipe. (The compact page holds 12 cells: with a full slot list this one is left out.)
    if (settings::kVrHudCompass && settings::kVrHudCompassGrab && settings::kVrHudCompassGrabPriority > 0)
        v.Add("Compass watch (gun hand)", "Tap next, hold back");
}

// ---- GAME HUD SCREENS (2026-12-23; hudcap.h) ----
// (2026-12-23, user: "it leaves bad aliasing and visible boxes. We need to find the actual hud object and use those panels") The
// CPU-composed panel -- a read-back crop of the duplicated HUD fitted onto a plate -- is gone: the panel is drawn on the game's
// device by replaying each HUD element (hudcap.cpp) with the plate, page dots and grab border, and copied from its keyed-mutex
// shared texture on this thread's own device (Gpu::CopyShared).

// ---- THE PANELS ----
// This thread's own D3D11 device (the VR worker's immediate context isn't shared across threads; skelview.cpp).
struct Gpu
{
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    bool Init()
    {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
        return SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &device, nullptr, &context));
    }
    bool MakeTextures(int w, int h, ID3D11Texture2D* out[2])
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = static_cast<UINT>(w);
        d.Height = static_cast<UINT>(h);
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        for (int i = 0; i < 2; ++i)
            if (FAILED(device->CreateTexture2D(&d, nullptr, &out[i])))
                return false;
        return true;
    }
    // GAME HUD SCREENS (2026-12-23; hudcap.h Frame): the game device's shared panel (keyed mutex: 1 = a new frame for us, 0 = given
    // back), opened here once per handle; CopyShared copies it into `dst` (one of the panel's own textures, same size and format)
    // when the game has released a frame, and gives it back. False: no new frame to take (or no texture).
    HANDLE sharedHandle = nullptr;
    ID3D11Texture2D* shared = nullptr;
    IDXGIKeyedMutex* sharedKm = nullptr;
    void ReleaseShared()
    {
        if (sharedKm)
            sharedKm->Release();
        if (shared)
            shared->Release();
        sharedKm = nullptr;
        shared = nullptr;
        sharedHandle = nullptr;
    }
    bool CopyShared(HANDLE h, ID3D11Texture2D* dst) { return dst && CopySharedOrDrop(h, dst); }
    bool CopySharedOrDrop(HANDLE h, ID3D11Texture2D* dst)
    {
        if (!h)
            return false;
        if (h != sharedHandle)
        {
            ReleaseShared();
            if (FAILED(device->OpenSharedResource(h, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&shared))) || !shared ||
                FAILED(shared->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&sharedKm))) || !sharedKm)
            {
                ReleaseShared();
                static int fails = 0;
                if (fails++ < 5)
                    BPVR_ERROR("vrhud: the game HUD panel's shared texture (handle %p) NOT opened", h);
                return false;
            }
            sharedHandle = h;
            BPVR_LOG("vrhud: game HUD panel: the shared texture (handle %p) opened", h);
        }
        if (sharedKm->AcquireSync(1, 0) != S_OK)
            return false;
        if (dst)
        {
            context->CopyResource(dst, shared);
            sharedKm->ReleaseSync(0);
            context->Flush();
        }
        else
            sharedKm->ReleaseSync(0); // (DropShared: given back unused)
        return true;
    }
    // A frame of another page (the page just changed): given back unread, so the game can make the new page's (the keyed mutex
    // stays at "ours" until we take what it released).
    bool DropShared(HANDLE h) { return CopySharedOrDrop(h, nullptr); }
    void Release()
    {
        ReleaseShared();
        if (context)
            context->Release();
        if (device)
            device->Release();
        context = nullptr;
        device = nullptr;
    }
};

struct PanelState
{
    ::vr::VROverlayHandle_t handle = ::vr::k_ulOverlayHandleInvalid;
    bool failed = false; // CreateOverlay failed: off until VR HUD is toggled
    std::unique_ptr<Canvas> canvas;
    ID3D11Texture2D* tex[2] = {};
    int next = 0;
    ID3D11Texture2D* pending = nullptr; // drawn and uploaded, handed to SteamVR in the IPC phase
    bool hasContent = false;            // SteamVR has a texture of ours
    std::string key;                    // what the texture shows
    float alpha = 0.0f, alphaSent = -1.0f;
    bool shown = false;
    float widthSent = -1.0f;
    bool placed = false, absolute = false;
    ::vr::TrackedDeviceIndex_t device = kNoDevice;
    ::vr::HmdMatrix34_t xf{};
    unsigned long long placedTick = 0;
    // the watch: look to show, and what was drawn (redrawn when the arrow / N move 2 deg or more)
    bool looked = false;
    float drawnArrow = 1e9f, drawnNorth = 1e9f;
    // (review L2: the first SetOverlayTransform* / ShowOverlay error is logged once per panel, for the thread's life)
    bool placeErrorLogged = false, showErrorLogged = false;
    // (fix review 2026-12-16, L2 retry spin) a failed SetOverlayTexture keeps its texture as `pending` and only the hand-over is
    // retried -- 3 quick tries, then once a second -- with no redraw and no fade-in meanwhile; a failed transform is re-sent once a
    // second. Both reset on success.
    int texFails = 0;
    unsigned long long texRetryAt = 0, placeFailedAt = 0;
    int texRemakes = 0; // (2026-12-31: new textures after 5 InvalidTexture refusals in a row, at most 2 per thread life)

    // (2026-12-31, user, Vulkan: "turning the vr game hud off then back on broke it and it never came back" -- the remade panel's
    // every SetOverlayTexture was refused with error 24, InvalidTexture. The panel's textures had been released with its overlay and
    // made again at once; new textures of the same size land at the freed addresses, and SteamVR's client side appears to remember
    // a texture by its address -- it handed the compositor the old, gone texture. The same reuse is the settings tab's frozen
    // picture (dashboard.cpp). So a panel's textures are made once and kept for the thread's life: ForgetContent when its overlay
    // goes, ReleaseTextures only when the thread ends or a texture can't be made.)
    void ForgetContent()
    {
        pending = nullptr;
        hasContent = false;
        key.clear();
        next = 0;
        drawnArrow = drawnNorth = 1e9f;
        texFails = 0;
        texRetryAt = 0;
    }
    void ReleaseTextures()
    {
        for (ID3D11Texture2D*& t : tex)
            if (t)
            {
                t->Release();
                t = nullptr;
            }
        ForgetContent();
    }
};

// What a panel should be this loop.
struct Plan
{
    bool exist = false;   // made (enabled)
    bool visible = false; // the fade's target
    bool place = false;   // a placement this loop (else the last one stays)
    bool absolute = false;
    bool coarse = false;  // device-relative, re-sent only past 2 mm / 1 deg (the magazine)
    ::vr::TrackedDeviceIndex_t device = kNoDevice;
    ::vr::HmdMatrix34_t xf{};
    unsigned long long tick = 0; // absolute: the snapshot it came from (re-sent once per game frame)
    float widthM = 0.1f;
};

struct Timing
{
    unsigned long long since = 0;
    int loops = 0, redraws = 0;
    double loopSumUs = 0.0, loopMaxUs = 0.0, redrawMaxMs = 0.0, uploadMaxMs = 0.0, lockMaxMs = 0.0;
    double lastAvgUs = 0.0, lastMaxUs = 0.0;
    int lastRedraws = 0;
    bool anyShown = false; // a panel was up in this window (the 5 s line is written only then)
};

float AngleDiffDeg(float a, float b)
{
    float d = std::fmod(a - b + 540.0f, 360.0f) - 180.0f;
    return std::fabs(d);
}

bool ValidDevice(::vr::TrackedDeviceIndex_t d) { return d < ::vr::k_unMaxTrackedDeviceCount; }

// The prompts for one hand (at most kMaxPromptsPerHand, in the snapshot's priority order). Test content: the game's X, RS, A
// and Y buttons, placed by PadButtonHand (live check of the mirror: gun in the left hand, X shows on the right hand labelled A),
// RS as a hold prompt with its progress arc at 60%, Y dimmed.
int PromptRows(const Snapshot& s, int side, bool test, PromptRow out[kMaxPromptsPerHand])
{
    int n = 0;
    auto add = [&](const char* label, const char* verb, bool hold, float progress, bool dim) {
        if (n >= kMaxPromptsPerHand)
            return;
        PromptRow& r = out[n];
        snprintf(r.label, sizeof(r.label), "%s", label ? label : "?");
        // ("Hold: " in front of a hold prompt's verb, unless the game's own text already says hold)
        const char* v = verb ? verb : "";
        const bool says = _strnicmp(v, "hold", 4) == 0;
        snprintf(r.verb, sizeof(r.verb), "%s%s", hold && !says ? "Hold: " : "", v);
        r.hold = hold;
        r.progress = progress;
        r.dim = dim;
        ++n;
    };
    if (test)
    {
        static const struct
        {
            unsigned short bit;
            const char* verb;
            bool hold;
            float progress;
            bool dim;
        } kTest[] = {{0x4000, "Test: Interact", false, -1.0f, false},
                     {0x0080, "Test: carry", true, 0.6f, false},
                     {0x1000, "Test: Jump", false, -1.0f, false},
                     {0x8000, "Test: dimmed", false, -1.0f, true}};
        for (const auto& t : kTest)
        {
            int hand = -1;
            const char* label = nullptr;
            if (vrinput::PadButtonHand(t.bit, &hand, &label) && hand == side)
                add(label, t.verb, t.hold, t.progress, t.dim);
        }
        return n;
    }
    for (const Prompt& p : s.prompt)
    {
        if (!p.valid)
            continue;
        int hand = p.hand;
        char ownLabel[sizeof(p.label) + 1] = {};
        memcpy(ownLabel, p.label, sizeof(p.label)); // (terminated even if the source isn't)
        const char* label = ownLabel[0] ? ownLabel : nullptr;
        if ((hand != 0 && hand != 1) || !label)
        {
            int h2 = -1;
            const char* l2 = nullptr;
            if (vrinput::PadButtonHand(p.padBit, &h2, &l2))
            {
                if (hand != 0 && hand != 1)
                    hand = h2;
                if (!label)
                    label = l2;
            }
        }
        if (hand != side)
            continue;
        char verb[sizeof(p.verb) + 1] = {};
        memcpy(verb, p.verb, sizeof(p.verb)); // (terminated even if the source isn't)
        add(label, verb, p.hold, std::isfinite(p.progress) ? p.progress : -1.0f, p.dim);
    }
    return n;
}

void SetNote(const char* text)
{
    if (strncmp(settings::gVrHudNote, text, sizeof(settings::gVrHudNote)) != 0)
        snprintf(settings::gVrHudNote, sizeof(settings::gVrHudNote), "%s", text);
}

const char* HandName(int side) { return side == 0 ? "left" : side == 1 ? "right" : "none"; }

// "Write VR HUD report" (the HUD thread's half; vrinput logs the button origins on the worker, hudsrc the game side on the
// game thread's next frame).
void Report(const PanelState* panels, const Plan* plans, int made, int failed, bool createBlocked, const ::vr::TrackedDeviceIndex_t devices[2],
            const Snapshot& s, unsigned long long snapAge, bool haveSnap)
{
    vrinput::RequestOriginsReport();
    hudsrc::RequestReport();
    BPVR_LOG("vrhud report: overlays: %d HUD made, %d failed%s; VR HUD %s, test content %s", made, failed, createBlocked ? " (creation blocked until VR HUD is toggled)" : "",
             settings::kVrHud ? "on" : "off", settings::kVrHudTest ? "on" : "off");
    for (int i = 0; i < kPanels; ++i)
    {
        if (!kSpecs[i].w)
            continue;
        const PanelState& p = panels[i];
        if (p.handle == ::vr::k_ulOverlayHandleInvalid)
        {
            // (review nit: no "width -100.0 cm" for a panel never made)
            BPVR_LOG("vrhud report: panel %d (%s): not made%s, %s", i, kSpecs[i].name, p.failed ? " (FAILED)" : "", plans[i].visible ? "wanted" : "hidden");
            continue;
        }
        char width[24];
        if (p.widthSent < 0.0f)
            snprintf(width, sizeof(width), "not sent");
        else
            snprintf(width, sizeof(width), "%.1f cm", p.widthSent * 100.0f);
        BPVR_LOG("vrhud report: panel %d (%s): made, %s, alpha %.2f, width %s, %s %d%s", i, kSpecs[i].name, plans[i].visible ? "wanted" : "hidden", p.alpha,
                 width, p.absolute ? "absolute, tick" : "device", p.absolute ? static_cast<int>(p.placedTick % 100000) : static_cast<int>(p.device),
                 p.hasContent ? "" : ", no texture in SteamVR");
    }
    BPVR_LOG("vrhud report: roles: left -> device %d, right -> device %d (gun hand %s, mirror controls %s, mirror offsets %s)",
             ValidDevice(devices[0]) ? static_cast<int>(devices[0]) : -1, ValidDevice(devices[1]) ? static_cast<int>(devices[1]) : -1,
             settings::gWeaponHand == 0 ? "left" : "right", settings::kMirrorControls ? "on" : "off", settings::kVrHudMirrorLeft ? "on" : "off");
    static const struct
    {
        unsigned short bit;
        const char* name;
    } kBits[] = {{0x1000, "A"},         {0x2000, "B"},         {0x4000, "X"},          {0x8000, "Y"},           {0x0040, "LS"},
                 {0x0080, "RS"},        {0x0100, "LB"},        {0x0200, "RB"},         {0x0001, "D-pad up"},    {0x0002, "D-pad down"},
                 {0x0004, "D-pad left"}, {0x0008, "D-pad right"}, {0x0010, "Start"},   {0x0020, "Back"}};
    for (const auto& b : kBits)
    {
        int hand = -1;
        const char* label = nullptr;
        if (vrinput::PadButtonHand(b.bit, &hand, &label))
            BPVR_LOG("vrhud report: game %s (0x%04X) -> %s hand, label %s", b.name, b.bit, HandName(hand), label);
        else
            BPVR_LOG("vrhud report: game %s (0x%04X) -> no hand", b.name, b.bit);
    }
    if (!haveSnap)
    {
        BPVR_LOG("vrhud report: no snapshot from the game yet");
        return;
    }
    int prompts = 0;
    for (const Prompt& p : s.prompt)
        prompts += p.valid ? 1 : 0;
    BPVR_LOG("vrhud report: snapshot %llu ms old: stereo %d, in game %d, first person %d, %d prompts, ammo %s (%d / %d%s%s), magazine %s mode %d "
             "(world %s), compass target %s (%.0f m; mode \"%s\"%s), north %s; watch %s, swipe box state %d",
             snapAge, s.stereo ? 1 : 0, s.inGame ? 1 : 0, settings::FirstPersonFeatures() ? 1 : 0, prompts, s.ammo.valid ? "valid" : "none", s.ammo.count,
             s.ammo.reserve, s.ammo.predicted ? ", predicted" : "", s.ammo.plusOne ? ", +1" : "", s.mag.valid ? "valid" : "none", s.mag.mode,
             s.mag.worldValid ? "valid" : "none", s.compass.valid ? "valid" : "none", s.compass.distM, s.compass.mode, s.compass.picked ? ", picked" : "",
             s.compass.northValid ? "valid" : "none", WatchShown() ? "shown" : "hidden", g_watchGrab.load(std::memory_order_relaxed));
    // (WRIST SCREEN, 2026-12-16) its pages' data as published, and the page / grab state.
    const unsigned long long shownAt = g_wristShownAt.load(std::memory_order_relaxed);
    const auto& w = s.weapon;
    BPVR_LOG("vrhud report: wrist screen %s, page %d (pages on %d%d%d%d), %s, grab state %d; weapon %s slot %d, mag %d ch %d (%s), capacity %d, reserve %d, "
             "loaded %d%s, sight %d, attach %s [%d %d %d %d %d %d %d %d], others %d/%d %d/%d %d/%d; status stance %d speed %d aim %d vision %d, vehicle "
             "phase %d type %d, camera %s; markers %s, %d rows of %d",
             settings::kVrHudWrist ? "on" : "off", settings::kVrHudWristPage, settings::kVrHudWristPageOn[0] ? 1 : 0, settings::kVrHudWristPageOn[1] ? 1 : 0,
             settings::kVrHudWristPageOn[2] ? 1 : 0, settings::kVrHudWristPageOn[3] ? 1 : 0,
             shownAt && GetTickCount64() - shownAt <= 150 ? "shown" : "hidden", g_wristGrab.load(std::memory_order_relaxed), w.valid ? "valid" : "none", w.slot,
             w.mag, w.chamber, w.countsOk ? "read" : "unread", w.capacity, w.reserve, w.loaded, w.reserveFed ? " RESERVE-FED" : "", w.sight,
             w.attachOk ? "read" : "unread", w.attach[0], w.attach[1], w.attach[2], w.attach[3], w.attach[4], w.attach[5], w.attach[6], w.attach[7],
             w.others[0].seen ? w.others[0].loaded : -1, w.others[0].seen ? w.others[0].reserve : -1, w.others[1].seen ? w.others[1].loaded : -1,
             w.others[1].seen ? w.others[1].reserve : -1, w.others[2].seen ? w.others[2].loaded : -1, w.others[2].seen ? w.others[2].reserve : -1,
             s.status.stance, s.status.speed, s.status.aim, s.status.vision, s.status.vehiclePhase, s.status.vehicleType, s.status.camValid ? "valid" : "none",
             s.markers.scanOk ? "scanned" : "not scanned", s.markers.n, s.markers.total);
    // (2026-12-30, CHEST ATAK) where the screen is worn, and on the chest the pose game.cpp hands over (tracking space) and the flip
    // (2026-12-30, HINGE BY HAND: the hinge mode and whether game.cpp has it drawn)
    float cp[3] = {}, cq[4] = {0.0f, 0.0f, 0.0f, 1.0f}, open = 0.0f;
    unsigned long long at = 0;
    bool drawn = false;
    const bool chestPose = ChestScreen(cp, cq, &open, &at, &drawn);
    BPVR_LOG("vrhud report: screen worn on the %s; chest pose %s (%.2f / %.2f / %.2f m, open %.2f, %s, %llu ms old; %s); %s",
             settings::kVrHudWristPlace == 1 ? "chest (flip-down ATAK)" : "wrist", chestPose ? "fresh" : "none", cp[0], cp[1], cp[2], open,
             drawn ? "drawn" : "not drawn", chestPose ? GetTickCount64() - std::min(at, GetTickCount64()) : 0ull,
             settings::kVrHudChestHinge ? "hinge by hand" : "the toggle", settings::gVrHudChestNote);
}

void ThreadProc()
{
    Gpu gpu;
    bool gpuReady = false, gpuFailed = false;
    PanelState panels[kPanels];
    bool wasOn = false, createBlocked = false;
    int failedCount = 0, lastError = 0, failedPanel = -1;
    ::vr::TrackedDeviceIndex_t devices[2] = {kNoDevice, kNoDevice};
    unsigned long long rolesAt = 0, originAt = 0, lastLoop = GetTickCount64();
    int loggedRoles[3] = {-2, -2, -2};
    ::vr::ETrackingUniverseOrigin origin = ::vr::TrackingUniverseStanding;
    Timing timing;
    timing.since = GetTickCount64();
    static int madeLogs = 0, failLogs = 0, timingLogs = 0, toggleLogs = 0; // (log caps, per process)

    // Destroys every panel's overlay (under the lock); the textures are kept (PanelState::ForgetContent). Returns how many went.
    auto destroyAll = [&]() {
        int destroyed = 0;
        {
            std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
            for (PanelState& p : panels)
                if (p.handle != ::vr::k_ulOverlayHandleInvalid)
                {
                    g_overlay->DestroyOverlay(p.handle);
                    p.handle = ::vr::k_ulOverlayHandleInvalid;
                    ++destroyed;
                }
        }
        for (PanelState& p : panels)
        {
            p.ForgetContent();
            p.canvas.reset();
            p.alpha = 0.0f;
            p.alphaSent = -1.0f;
            p.shown = p.placed = p.looked = false;
            p.widthSent = -1.0f;
            p.placeFailedAt = 0;
        }
        return destroyed;
    };

    while (!g_stop.load())
    {
        const long long loopStart = perf::Now();
        const unsigned long long now = GetTickCount64();
        const float dtMs = static_cast<float>(std::min<unsigned long long>(200, now - lastLoop));
        lastLoop = now;

        Snapshot snap{};
        unsigned long long snapAt = 0;
        {
            std::lock_guard<std::mutex> lock(g_snapMutex);
            snap = g_snap;
            snapAt = g_snapAt;
        }
        // (review L1: `now` is read before the copy, so a Publish in between can be newer than it -- clamped, not ~2^64)
        const unsigned long long snapAge = !snapAt ? ~0ull : (snapAt >= now ? 0 : now - snapAt);

        // The controller roles, every 1 s (GetTrackedDeviceIndexForControllerRole; IVRSystem, not IVROverlay).
        const int gunSide = settings::gWeaponHand == 0 ? 0 : 1;
        if (g_system && now - rolesAt >= 1000)
        {
            rolesAt = now;
            devices[0] = g_system->GetTrackedDeviceIndexForControllerRole(::vr::TrackedControllerRole_LeftHand);
            devices[1] = g_system->GetTrackedDeviceIndexForControllerRole(::vr::TrackedControllerRole_RightHand);
            const int l = ValidDevice(devices[0]) ? static_cast<int>(devices[0]) : -1, r = ValidDevice(devices[1]) ? static_cast<int>(devices[1]) : -1;
            static int roleLogs = 0;
            if ((l != loggedRoles[0] || r != loggedRoles[1] || gunSide != loggedRoles[2]) && roleLogs < 60)
            {
                ++roleLogs;
                BPVR_LOG("vrhud: roles: left -> device %d, right -> device %d (gun hand %s)", l, r, HandName(gunSide));
            }
            loggedRoles[0] = l;
            loggedRoles[1] = r;
            loggedRoles[2] = gunSide;
        }
        if (g_compositor && now - originAt >= 1000)
        {
            origin = g_compositor->GetTrackingSpace();
            originAt = now;
        }

        const bool on = settings::kVrHud;
        Plan plans[kPanels];
        int made = 0;
        for (const PanelState& p : panels)
            made += p.handle != ::vr::k_ulOverlayHandleInvalid ? 1 : 0;
        const bool wantReport = settings::ConsumeVrHudReportButton();

        // ---- VR HUD off: nothing of ours left in SteamVR ----
        if (!on)
        {
            if (wantReport)
                Report(panels, plans, made, failedCount, createBlocked, devices, snap, snapAge, snapAt != 0);
            if (wasOn || made)
            {
                const int destroyed = destroyAll();
                if (toggleLogs++ < 60)
                    BPVR_LOG("vrhud: VR HUD off -- %d panels destroyed", destroyed);
            }
            wasOn = false;
            createBlocked = false; // (toggling VR HUD tries again)
            failedCount = 0;
            failedPanel = -1;
            for (PanelState& p : panels)
                p.failed = false;
            SetNote("off");
            Sleep(200);
            continue;
        }
        if (!wasOn)
        {
            wasOn = true;
            if (toggleLogs++ < 60)
                BPVR_LOG("vrhud: VR HUD on");
        }
        // DEVICE LOST (2026-12-31, user, Vulkan: "all steam vr overlays break and don't come back now"): the log had this thread's own
        // D3D11 device die mid-session (a GPU stall just before) -- its textures refused by SteamVR as invalid (error 24), new ones
        // not made -- and nothing ever made it again, so every panel stayed dead. Checked each loop (one call): a removed device is
        // logged with its reason, every panel's textures and the device let go, and the device made again below; the panels are
        // drawn into new textures and handed over again. At most 8 times a session.
        static int deviceRebuilds = 0;
        if (gpuReady && gpu.device && deviceRebuilds < 8)
        {
            const HRESULT removed = gpu.device->GetDeviceRemovedReason();
            if (removed != S_OK)
            {
                ++deviceRebuilds;
                BPVR_ERROR("vrhud: the panels' D3D11 device was lost (reason 0x%08X) -- made again (%d of 8): every panel redrawn on new textures",
                           static_cast<unsigned>(removed), deviceRebuilds);
                for (PanelState& p : panels)
                {
                    p.ReleaseTextures();
                    p.texRemakes = 0;
                }
                gpu.Release();
                gpuReady = false;
            }
        }
        if (!gpuReady && !gpuFailed)
        {
            gpuReady = gpu.Init();
            gpuFailed = !gpuReady;
            if (gpuReady)
                BPVR_LOG("vrhud: started (device ok, up to %d panels)", kPanels);
            else
            {
                BPVR_ERROR("vrhud: own D3D11 device FAILED -- no VR HUD panels this session");
                gpu.Release();
            }
        }
        if (gpuFailed)
        {
            // (review nit: the press was consumed above -- written here too, not lost; no panel was ever made)
            if (wantReport)
            {
                static int gpuReportLogs = 0;
                if (gpuReportLogs++ < 20)
                    BPVR_LOG("vrhud report: own D3D11 device FAILED -- no panels this session");
                Report(panels, plans, made, failedCount, createBlocked, devices, snap, snapAge, snapAt != 0);
            }
            SetNote("own D3D11 device failed: no panels");
            Sleep(500);
            continue;
        }

        // ---- What shows where ----
        const bool test = settings::kVrHudTest;
        const bool fresh = snapAt != 0 && snapAge <= kStaleMs;
        const bool gameOk = fresh && snap.stereo && snap.inGame && settings::FirstPersonFeatures();
        const int offSide = gunSide ^ 1;
        const bool mirrorLeft = settings::kVrHudMirrorLeft;
        ::bpvr::vr::HeadSample hands[2], head;
        ::bpvr::vr::LatestHands(hands);
        const bool haveHead = ::bpvr::vr::LatestHead(&head);

        auto upload = [&](int i, const uint8_t* rgba) {
            PanelState& p = panels[i];
            if (!p.tex[0] && !gpu.MakeTextures(kSpecs[i].w, kSpecs[i].h, p.tex))
            {
                static int texFails = 0;
                if (texFails++ < 5)
                    BPVR_ERROR("vrhud: panel %d (%s): textures not made", i, kSpecs[i].name);
                p.ReleaseTextures();
                return;
            }
            const long long t0 = perf::Now();
            ID3D11Texture2D* t = p.tex[p.next];
            p.next ^= 1;
            gpu.context->UpdateSubresource(t, 0, nullptr, rgba, static_cast<UINT>(kSpecs[i].w * 4), 0);
            gpu.context->Flush();
            timing.uploadMaxMs = std::max(timing.uploadMaxMs, perf::ToMs(perf::Now() - t0));
            p.pending = t;
        };
        // Draws panel i with `draw` when `key` differs from what it shows (outside every lock).
        auto redraw = [&](int i, const std::string& key, auto&& draw) {
            PanelState& p = panels[i];
            if (p.key == key && (p.hasContent || p.pending))
                return;
            if (!p.canvas)
                p.canvas = std::make_unique<Canvas>(kSpecs[i].w, kSpecs[i].h);
            if (!p.canvas->Ok())
                return;
            const long long t0 = perf::Now();
            draw(*p.canvas);
            const uint8_t* rgba = p.canvas->Finish();
            timing.redrawMaxMs = std::max(timing.redrawMaxMs, perf::ToMs(perf::Now() - t0));
            ++timing.redraws;
            upload(i, rgba);
            p.key = key;
        };

        // PROMPTS: one panel per hand, above that controller.
        for (int side = 0; side < 2; ++side)
        {
            const int i = side == 0 ? kPromptLeft : kPromptRight;
            Plan& pl = plans[i];
            pl.exist = settings::kVrHudPrompts || test;
            if (!pl.exist)
                continue;
            PromptRow rows[kMaxPromptsPerHand];
            const int n = (test || gameOk) ? PromptRows(snap, side, test, rows) : 0;
            pl.device = devices[side];
            pl.visible = n > 0 && ValidDevice(pl.device);
            pl.widthM = std::max(0.01f, settings::kVrHudPromptWidthCm * 0.01f);
            pl.place = ValidDevice(pl.device);
            pl.xf = ToHmd(PanelOffset(0.0f, settings::kVrHudPromptUpCm * 0.01f, settings::kVrHudPromptBackCm * 0.01f, 0.0f,
                                      settings::kVrHudPromptTiltDeg, 0.0f, side == 0 && mirrorLeft));
            if (pl.visible)
            {
                std::string key = test ? "T" : "P";
                for (int r = 0; r < n; ++r)
                {
                    // (the hold progress in 5% steps: at most 20 redraws through a hold)
                    char extra[24];
                    snprintf(extra, sizeof(extra), "|%d%d%d", rows[r].hold ? 1 : 0, rows[r].dim ? 1 : 0,
                             rows[r].progress < 0.0f ? -1 : static_cast<int>(rows[r].progress * 20.0f));
                    key += std::string("|") + rows[r].label + ":" + rows[r].verb + extra;
                }
                redraw(i, key, [&](Canvas& c) { DrawPrompt(c, rows, n, test); });
            }
        }

        // THE WATCH: the off hand's wrist; the arrow from where the face is now.
        float watchLookDeg = -1.0f;
        {
            const int i = kWatch;
            Plan& pl = plans[i];
            PanelState& p = panels[i];
            pl.exist = settings::kVrHudCompass || test;
            if (pl.exist)
            {
                // (2026-12-17) WatchPanelOffset: the one formula game.cpp's swipe box is built from too (PanelOffset's R =
                // RotY * RotX(-tilt) * RotZ = PanelOffsetPose's quaternion, as the wrist screen already does).
                float op[3], oq[4], wM = 0.06f, hM = 0.06f;
                WatchPanelOffset(offSide, op, oq, &wM, &hM);
                const Xf offset = FromPose(op, oq);
                pl.device = devices[offSide];
                pl.place = ValidDevice(pl.device);
                pl.xf = ToHmd(offset);
                pl.widthM = wM;
                WatchView v;
                v.test = test;
                bool haveFace = hands[offSide].valid;
                float faceX[3] = {}, faceY[3] = {}, faceN[3] = {}, faceP[3] = {};
                if (haveFace)
                {
                    const Xf face = Compose(FromHmd(hands[offSide].m), offset);
                    Column(face, 0, faceX);
                    Column(face, 1, faceY);
                    Column(face, 2, faceN);
                    for (int k = 0; k < 3; ++k)
                        faceP[k] = face.t[k];
                    v.dim = std::fabs(faceN[1]) < 0.35f;
                    if (haveHead)
                    {
                        float toEye[3] = {head.m[0][3] - faceP[0], head.m[1][3] - faceP[1], head.m[2][3] - faceP[2]};
                        const float len = std::sqrt(Dot3(toEye, toEye));
                        if (len > 1e-4f)
                        {
                            const float c = std::clamp(Dot3(toEye, faceN) / len, -1.0f, 1.0f);
                            watchLookDeg = std::acos(c) / kDeg;
                        }
                    }
                }
                // LOOK TO SHOW: shown within 40 deg of facing the eyes, hidden past 55 (no pose: hidden).
                if (watchLookDeg < 0.0f)
                    p.looked = false;
                else if (watchLookDeg <= kLookShowDeg)
                    p.looked = true;
                else if (watchLookDeg > kLookHideDeg)
                    p.looked = false;
                v.looked = p.looked;
                v.lookDeg = std::max(0.0f, watchLookDeg);
                // The target and north: the game's (tracking space), or for test content a point 10 m ahead of the tracking
                // origin, north along tracking -Z. (Review M1, 2026-12-16: north alone -- compass.northValid, no target -- still
                // shows the watch, the rose and N with "no target" in the middle, so north can be checked; the arrow, the
                // distance and its line only with a target.)
                bool haveTarget = false, haveNorth = false;
                float target[3] = {}, north[3] = {};
                float distM = 0.0f;
                if (test)
                {
                    target[2] = -10.0f;
                    north[2] = -1.0f;
                    distM = haveFace ? std::sqrt(faceP[0] * faceP[0] + (faceP[2] + 10.0f) * (faceP[2] + 10.0f)) : 10.0f;
                    snprintf(v.label, sizeof(v.label), "TEST: 10 m ahead of origin");
                    haveTarget = haveNorth = true;
                }
                else if (gameOk)
                {
                    if (snap.compass.valid)
                    {
                        memcpy(target, snap.compass.target, sizeof(target));
                        distM = snap.compass.distM;
                        memcpy(v.label, snap.compass.label, sizeof(snap.compass.label));
                        v.label[sizeof(v.label) - 1] = 0;
                        haveTarget = true;
                    }
                    if (snap.compass.northValid || snap.compass.valid)
                    {
                        memcpy(north, snap.compass.north, sizeof(north));
                        haveNorth = true;
                    }
                    // (2026-12-17, COMPASS SWIPE) the mode line: "Picked" or the mode's Auto (test content: none)
                    memcpy(v.mode, snap.compass.mode, sizeof(v.mode));
                    v.mode[sizeof(v.mode) - 1] = 0;
                    v.picked = snap.compass.picked;
                }
                // THE RING (2026-12-17, COMPASS SWIPE): the gun hand's grab on the swipe box (BodySlotsFrame, while 150 ms fresh --
                // it stamps only while the box is live); a live box with no hand in it: a thin grey ring with "Show grip slots" on
                // (the slot view can't draw this box: the overlay budget).
                {
                    const unsigned long long gAt = g_watchGrabAt.load(std::memory_order_relaxed);
                    if (gAt && gAt + 150 >= now)
                    {
                        v.ring = g_watchGrab.load(std::memory_order_relaxed);
                        if (v.ring == 0 && settings::kShowBodySlots)
                            v.ring = 4;
                    }
                }
                if (haveFace)
                {
                    // Horizontal directions (tracking +Y up) projected on the face: angle clockwise from the face's up.
                    float d[3] = {target[0] - faceP[0], 0.0f, target[2] - faceP[2]};
                    if (haveTarget && Dot3(d, d) > 1e-4f)
                    {
                        v.hasArrow = true;
                        v.arrowDeg = std::atan2(Dot3(d, faceX), Dot3(d, faceY)) / kDeg;
                    }
                    float n[3] = {north[0], 0.0f, north[2]};
                    if (haveNorth && Dot3(n, n) > 1e-6f)
                    {
                        v.hasNorth = true;
                        v.northDeg = std::atan2(Dot3(n, faceX), Dot3(n, faceY)) / kDeg;
                    }
                }
                v.hasTarget = haveTarget;
                if (!haveTarget)
                    v.dist[0] = 0; // (DrawWatch writes "no target"; the label stays empty)
                else if (distM >= 1000.0f)
                    snprintf(v.dist, sizeof(v.dist), "%.1f km", distM / 1000.0f);
                else
                    snprintf(v.dist, sizeof(v.dist), "%.0f m", distM);
                pl.visible = ValidDevice(pl.device) && haveFace && (haveTarget || v.hasNorth) && (test || !settings::kVrHudWatchLook || p.looked);
                if (pl.visible)
                {
                    // Redrawn when the arrow or N turns 2 deg or more, the target comes or goes, the distance's text changes
                    // (1 m), the dim / look state or the label changes -- at most once a loop (~30 Hz).
                    // (Review L8: test content redraws this up to ~30 Hz in menus too, against the worker's OverlayMutex: diagnostics only.)
                    char keyBuf[160];
                    snprintf(keyBuf, sizeof(keyBuf), "W|%d%d%d%d%d%d|%s|%s|%d|%s|%d%d", v.test ? 1 : 0, v.dim ? 1 : 0, v.hasTarget ? 1 : 0, v.hasArrow ? 1 : 0,
                             v.hasNorth ? 1 : 0, v.looked ? 1 : 0, v.dist, v.label, test ? static_cast<int>(v.lookDeg / 5.0f) : 0, v.mode, v.picked ? 1 : 0,
                             v.ring);
                    const bool turned = (v.hasArrow && AngleDiffDeg(v.arrowDeg, p.drawnArrow) >= 2.0f) || (v.hasNorth && AngleDiffDeg(v.northDeg, p.drawnNorth) >= 2.0f);
                    if (turned)
                        p.key.clear(); // (forces the redraw)
                    if (p.key != keyBuf || !(p.hasContent || p.pending))
                    {
                        redraw(i, keyBuf, [&](Canvas& c) { DrawWatch(c, v); });
                        // (what was drawn is the reference for the next 2 deg)
                        p.drawnArrow = v.hasArrow ? v.arrowDeg : 1e9f;
                        p.drawnNorth = v.hasNorth ? v.northDeg : 1e9f;
                    }
                    // (2026-12-17, COMPASS SWIPE; the wrist screen's review #1 rule) the swipe box only while SteamVR really has the
                    // watch: an overlay that couldn't be made or has no picture yet must not arm an invisible box for the gun hand.
                    if (p.handle != ::vr::k_ulOverlayHandleInvalid && !p.failed && p.hasContent)
                        g_watchShownAt.store(now, std::memory_order_relaxed);
                }
            }
        }

        // CHEST ATAK (2026-12-30; settings.h kVrHudWristPlace, vrhud.h ChestScreen): with the screen worn on the chest, the wrist screen
        // and the game HUD screen are placed ABSOLUTE at the pose game.cpp hands over each game frame (the chest's hinge x the flip --
        // no tracked device carries the chest), shown while game.cpp says it is drawn (2026-12-30, HINGE BY HAND: the toggle open past
        // 0.1 of its flip, as this tested before, or the hand's hinge past 15 deg); the look-to-show and the off hand's grip rules are
        // the wrist's only (the look that opens it is game.cpp's). Re-sent each new pose, so the loop runs fast while it shows.
        const bool chest = settings::kVrHudWristPlace == 1;
        float chestP[3] = {}, chestQ[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        unsigned long long chestTick = 0;
        bool chestDrawn = false;
        const bool chestFresh = chest && ChestScreen(chestP, chestQ, nullptr, &chestTick, &chestDrawn);
        bool chestFast = false;
        // THE WRIST SCREEN (2026-12-16; settings.h kVrHudWrist): the off hand's inner wrist, its pages, the watch's look to show.
        // The gun hand's quick grip in its box (game.cpp BodySlotsFrame, only while this stamps it shown) and the dashboard's
        // Next / Previous step the pages.
        int wristPage = -1;
        bool wristLooked = false;
        float wristLookDeg = -1.0f;
        // GAME HUD SCREENS (2026-12-23): the game's own HUD on the wrist screen (panel kGameHud below); its page and place in the cycle.
        // (VULKAN HOST, feature/vulkan 2026-12-30; settings.h VrHudGameHudOn: masked in GRB_vulkan.exe -- its pictures come from the
        // game's Direct3D 11 device (hudcap.cpp), so there the wrist screen is the mod's own pages, as with the setting off)
        const bool gameMode = settings::VrHudGameHudOn();
        int gamePage = -1, gamePageAt = 0, gamePageCount = 0;
        {
            const int i = kWrist;
            Plan& pl = plans[i];
            PanelState& p = panels[i];
            constexpr int N = settings::kVrHudWristPages;
            static unsigned long long flashAt = 0;
            static int pageLogs = 0;
            pl.exist = settings::kVrHudWrist || test;
            // THE PAGE: the saved one, else the next one turned on after it (-1: none on). The steps (the grip's, the dashboard's) go
            // through the pages turned on; the result is saved (SaveNow: the settings' own writer thread) and the title flashes.
            const int steps = g_wristStep.exchange(0) + settings::ConsumeWristPageStep();
            auto nextOn = [&](int from, int dir) {
                for (int k = 1; k <= N; ++k)
                {
                    const int q = ((from + dir * k) % N + N) % N;
                    if (settings::kVrHudWristPageOn[q])
                        return q;
                }
                return -1;
            };
            int page = std::clamp(settings::kVrHudWristPage, 0, N - 1);
            if (!settings::kVrHudWristPageOn[page])
                page = nextOn(page, 1);
            if (!gameMode && steps != 0 && page >= 0)
            {
                const int from = page;
                for (int k = 0; k < std::abs(steps) && k < N; ++k)
                    page = nextOn(page, steps > 0 ? 1 : -1);
                if (page >= 0 && page != settings::kVrHudWristPage)
                {
                    settings::kVrHudWristPage = page;
                    settings::SaveNow();
                }
                flashAt = now;
                if (pageLogs++ < 200)
                    BPVR_LOG("vrhud: wrist screen page %s -> %s (%+d)", settings::kVrHudWristPageNames[from], page >= 0 ? settings::kVrHudWristPageNames[page] : "none",
                             steps);
            }
            // GAME HUD SCREENS (2026-12-23; hudcap.h): the game HUD's own page cycle (kGameHudPageNames: 0..6 the game's zones on panel
            // kGameHud, 7 the mod's Markers page on this one) takes the steps; this panel shows only the Markers page then (and
            // nothing while the RB wheel is up: the game HUD panel has it).
            if (gameMode)
            {
                constexpr int GN = settings::kGameHudPages;
                // (2026-12-23, EMPTY PAGES; user: "Compass was always black") a page counts as content while one of its game
                // elements is live (hudcap::PageLive, 1.5 s hold); Markers and the RB menu page always do. Pages without content are
                // skipped -- in the steps and in what shows (the saved page is kept: it shows again once the game draws it). With no
                // page of content at all, the pages turned on as before.
                // (the game HUD not captured now -- a menu, third person: nothing judged, every page counts)
                const bool judge = hudcap::Active();
                auto content = [&](int q) { return !judge || q == hudcap::kPageMarkers || q == hudcap::kPageWheel || hudcap::PageLive(q); };
                bool anyContent = false;
                for (int q = 0; q < GN; ++q)
                    anyContent = anyContent || (settings::kVrHudGameHudPageOn[q] && content(q));
                auto usable = [&](int q) { return settings::kVrHudGameHudPageOn[q] && (!anyContent || content(q)); };
                auto nextOnG = [&](int from, int dir) {
                    for (int k = 1; k <= GN; ++k)
                    {
                        const int q = ((from + dir * k) % GN + GN) % GN;
                        if (usable(q))
                            return q;
                    }
                    return -1;
                };
                int g = std::clamp(settings::kVrHudGameHudPage, 0, GN - 1);
                if (!usable(g))
                {
                    const int chosen = g;
                    g = nextOnG(g, 1);
                    static bool skipLogged[GN] = {};
                    if (settings::kVrHudGameHudPageOn[chosen] && !skipLogged[chosen])
                    {
                        skipLogged[chosen] = true;
                        BPVR_LOG("vrhud: game HUD page %s has no live element (the game draws nothing there) -- skipped, %s shows instead (logged once)",
                                 settings::kGameHudPageNames[chosen], g >= 0 ? settings::kGameHudPageNames[g] : "no page");
                    }
                }
                if (steps != 0 && g >= 0)
                {
                    const int from = g;
                    for (int k = 0; k < std::abs(steps) && k < GN; ++k)
                    {
                        const int q = nextOnG(g, steps > 0 ? 1 : -1);
                        if (q >= 0)
                            g = q;
                    }
                    if (g >= 0 && g != settings::kVrHudGameHudPage)
                    {
                        settings::kVrHudGameHudPage = g;
                        settings::SaveNow();
                    }
                    flashAt = now;
                    if (pageLogs++ < 200)
                        BPVR_LOG("vrhud: game HUD page %s -> %s (%+d)", settings::kGameHudPageNames[from], g >= 0 ? settings::kGameHudPageNames[g] : "none", steps);
                }
                gamePage = g;
                gamePageAt = gamePageCount = 0;
                for (int q = 0; q < GN; ++q)
                    if (usable(q))
                    {
                        if (q == g)
                            gamePageAt = gamePageCount;
                        ++gamePageCount;
                    }
                // this panel: the mod's Markers page, or (RB MENU PAGE) the "RB menu closed" note; nothing while the RB menu is up (the
                // game HUD panel has it) -- (2026-12-23, LOOT POPUP RELABELLED) nor while the loot popup pops up
                // (2026-12-23 review: while the open mode's picture isn't learnt yet, the RB menu note page with a "learning" row
                // instead of the game HUD panel's blank plate)
                const bool wheelLearning = hudcap::WheelLearning();
                const bool wheelPop = hudcap::WheelOpen() || (g == hudcap::kPageWheel && hudcap::WheelDrawn());
                const bool wheelUp = (wheelPop && !wheelLearning) || hudcap::LootOpen();
                page = wheelUp ? -1
                     : (wheelPop && wheelLearning) || g == hudcap::kPageWheel ? static_cast<int>(kPageRbClosed)
                     : g == hudcap::kPageMarkers ? static_cast<int>(kPageMarkers)
                                                 : -1;
            }
            wristPage = page;
            if (pl.exist)
            {
                float op[3], oq[4], wM = 0.08f, hM = 0.06f;
                WristPanelOffset(offSide, op, oq, &wM, &hM);
                // (2026-12-23, PHONE RIDES THE FOREARM: on the forearm-twist holder, as the phone -- the look rule below too)
                const Xf offset = WristHolder(offSide, FromPose(op, oq));
                pl.device = devices[offSide];
                pl.place = ValidDevice(pl.device);
                pl.xf = ToHmd(offset);
                pl.widthM = std::max(0.01f, wM);
                // (2026-12-30, CHEST ATAK: absolute, at the chest pose game.cpp handed over -- re-sent per new one)
                if (chest)
                {
                    pl.absolute = true;
                    pl.place = chestFresh;
                    pl.tick = chestTick;
                    pl.xf = ToHmd(FromPose(chestP, chestQ));
                }
                // LOOK TO SHOW (the watch's rule): shown within 40 deg of facing the eyes, hidden past 55 (no pose: hidden).
                // (2026-12-30, CHEST ATAK: the wrist's rule only -- on the chest game.cpp's look opens it)
                const bool haveFace = hands[offSide].valid;
                if (!chest && haveFace && haveHead)
                {
                    const Xf face = Compose(FromHmd(hands[offSide].m), offset);
                    float faceN[3];
                    Column(face, 2, faceN);
                    float toEye[3] = {head.m[0][3] - face.t[0], head.m[1][3] - face.t[1], head.m[2][3] - face.t[2]};
                    const float len = std::sqrt(Dot3(toEye, toEye));
                    if (len > 1e-4f)
                        wristLookDeg = std::acos(std::clamp(Dot3(toEye, faceN) / len, -1.0f, 1.0f)) / kDeg;
                }
                if (wristLookDeg < 0.0f)
                    p.looked = false;
                else if (wristLookDeg <= kLookShowDeg)
                    p.looked = true;
                else if (wristLookDeg > kLookHideDeg)
                    p.looked = false;
                wristLooked = p.looked;
                // FACING (Status, Markers): the headset's forward (tracking -Z of the head) against the game world's north
                // (compass.north, tracking space; hudsrc sets it for these pages too): clockwise from north, as a compass reads.
                float facingDeg = -1000.0f;
                if (haveHead && fresh && snap.compass.northValid)
                {
                    const float n[3] = {snap.compass.north[0], 0.0f, snap.compass.north[2]};
                    const float f[3] = {-head.m[0][2], 0.0f, -head.m[2][2]};
                    const float e[3] = {-n[2], 0.0f, n[0]}; // (east = north x up)
                    if (Dot3(n, n) > 1e-8f && Dot3(f, f) > 1e-8f)
                        facingDeg = std::atan2(Dot3(f, e), Dot3(f, n)) / kDeg;
                }
                // (not while the off hand's grip is held: a palm-up hold on the handguard can turn the inner wrist to the eyes while
                // aiming, and a held magazine has its own count)
                // (2026-12-23, PHONE + SCREEN ALWAYS ON: while phonewatch keeps the phone shown (settings::gPhoneScreenUp, set each
                // game frame), the screen stays up with it -- neither the look rule nor the off-hand grip rule hides it)
                const bool phoneUp = settings::gPhoneScreenUp;
                // (2026-12-30, CHEST ATAK: on the chest shown while open -- no tracked device, no look-to-show, no off-hand grip rule:
                // "Phone + screen always on" keeps only the phone up there, the screen folds away when stowed)
                pl.visible = chest ? page >= 0 && (test || gameOk) && chestFresh && chestDrawn
                                   : page >= 0 && ValidDevice(pl.device) && haveFace && (test || gameOk) &&
                                         (test || phoneUp || !settings::kVrHudWristLook || p.looked) && (test || phoneUp || !vrinput::GripDown(offSide));
                if (pl.visible && chest)
                    chestFast = true;
                if (pl.visible)
                {
                    WristView v;
                    v.test = test;
                    v.lookDeg = wristLookDeg < 0.0f ? -1 : static_cast<int>(wristLookDeg / 5.0f) * 5;
                    for (int q = 0; q < N; ++q)
                        if (settings::kVrHudWristPageOn[q])
                        {
                            if (q == page)
                                v.pageAt = v.pageCount;
                            ++v.pageCount;
                        }
                    if (gameMode) // (GAME HUD SCREENS: its place in the game HUD's cycle)
                    {
                        v.pageAt = gamePageAt;
                        v.pageCount = gamePageCount;
                    }
                    switch (page)
                    {
                    case kPageWeapon: WeaponPage(snap, v); break;
                    case kPageStatus:
                        // (the facing in 5 deg steps: a head turn redraws the page every 5 deg, not every frame)
                        StatusPage(snap, v, facingDeg > -999.0f ? std::round(facingDeg / 5.0f) * 5.0f : facingDeg);
                        break;
                    case kPageMarkers: MarkersPage(snap, v, facingDeg); break;
                    case kPageRbClosed: RbClosedPage(v); break; // (2026-12-23, RB MENU PAGE)
                    default: SlotsPage(v); break;
                    }
                    // THE BORDER: the gun hand's grab (BodySlotsFrame, while 150 ms fresh -- it stamps only while the box is live); the
                    // title's flash after a page change. (2026-12-17, as the compass watch's ring) a live box with no hand in it: a thin
                    // grey border with "Show grip slots" on.
                    const unsigned long long grabAt = g_wristGrabAt.load(std::memory_order_relaxed);
                    if (grabAt && grabAt + 150 >= now)
                    {
                        v.border = g_wristGrab.load(std::memory_order_relaxed);
                        if (v.border == 0 && settings::kShowBodySlots)
                            v.border = 4;
                    }
                    v.flash = flashAt && flashAt + 150 > now;
                    std::string key = "R|";
                    char head8[64];
                    snprintf(head8, sizeof(head8), "%s|%d/%d|%d%d%d%d|%d|", v.title, v.pageAt, v.pageCount, v.compact ? 1 : 0, v.border, v.flash ? 1 : 0,
                             v.test ? 1 : 0, v.test ? v.lookDeg : 0);
                    key += head8;
                    for (int r = 0; r < v.n; ++r)
                    {
                        char extra[24];
                        snprintf(extra, sizeof(extra), "|%d%d%d|", v.rows[r].style, v.rows[r].arrow ? 1 : 0, v.rows[r].arrowDeg);
                        key += std::string(v.rows[r].label) + "=" + v.rows[r].value + extra;
                    }
                    redraw(i, key, [&](Canvas& c) { DrawWrist(c, v); });
                    // (review 2026-12-16 #1) the page-swap box only while SteamVR really has the screen: an overlay that couldn't be
                    // made (the overlay limit) or has no picture yet must not arm an invisible box that takes the gun hand's grips
                    if (p.handle != ::vr::k_ulOverlayHandleInvalid && !p.failed && p.hasContent)
                        g_wristShownAt.store(now, std::memory_order_relaxed);
                }
            }
            // The row's note: the page and whether it shows (why not).
            char note[96];
            if (!settings::kVrHudWrist && !test)
                snprintf(note, sizeof(note), "off");
            else if (page < 0)
                snprintf(note, sizeof(note), "no page turned on");
            else
            {
                const char* why = plans[i].visible       ? "shown"
                                  : !fresh               ? "hidden: no game data"
                                  : !gameOk              ? "hidden: not in game / first person"
                                  : chest                ? (!chestFresh ? "hidden: no chest pose (body pose edits off?)" : ChestFoldedWhy())
                                  : !hands[offSide].valid ? "hidden: off-hand controller not tracked"
                                  : vrinput::GripDown(offSide) ? "hidden: the off hand grips"
                                                         : "hidden: not looked at";
                int at = 0, count = 0;
                for (int q = 0; q < N; ++q)
                    if (settings::kVrHudWristPageOn[q])
                    {
                        if (q == page)
                            at = count;
                        ++count;
                    }
                snprintf(note, sizeof(note), "page %d/%d %s; %s", at + 1, count, WristPageName(page), why);
            }
            // (GAME HUD SCREENS: the note is the game HUD panel's, below)
            if (!gameMode && strncmp(settings::gVrHudWristNote, note, sizeof(settings::gVrHudWristNote)) != 0)
                snprintf(settings::gVrHudWristNote, sizeof(settings::gVrHudWristNote), "%s", note);
        }

        // GAME HUD SCREENS (2026-12-23; hudcap.h, settings.h kVrHudGameHud; user: "replace the current screens (except markers) with the
        // ingame hud screens, including the rb wheel screens for useables and teammate orders"): at the wrist screen's place (the same
        // offset, so the phone holds it too -- phonewatch.cpp), 16:9, the game HUD elements the page names; the RB menu's while the
        // game draws it, shown whether it is looked at or not. The same look-to-show and grip rules as the wrist screen, the same
        // page swap (stamped as the wrist screen: game.cpp's box and the phone follow WristShown).
        // (2026-12-23, PER-ELEMENT REPLAY; user: "We need to find the actual hud object and use those panels to populate our wrist
        // screen"): the page names which of the game's HUD elements the panel shows (hudcap.h Page); the RB menu (items / team
        // orders) whenever the game draws it. The picture is made on the game's device (hudcap.cpp) and copied here from its shared
        // texture -- this thread only says which page, the dots and the border (Want), and only while the panel shows.
        bool gameHudFast = false;
        {
            const int i = kGameHud;
            Plan& pl = plans[i];
            PanelState& p = panels[i];
            // (2026-12-23, RB MENU PAGE: the RB menu chosen as the page shows it while the game draws it -- "RB menu on the screen" on
            // or off; closed: the wrist panel's note, above)
            // (2026-12-23 review: not while the open mode's picture is being learnt -- the wrist panel shows the RB menu note page
            // then (above), so this panel shows nothing, not a blank plate nor the current page under it)
            const bool wheelPop = hudcap::WheelOpen() || (gamePage == hudcap::kPageWheel && hudcap::WheelDrawn());
            const bool wheelLearning = wheelPop && hudcap::WheelLearning();
            const bool wheel = wheelPop && !wheelLearning;
            // (2026-12-23, LOOT POPUP RELABELLED; user: "I do like [the loot popup] appearing as the current page until it's done so we
            // should keep that"): the loot popup shows over the current page while the game draws it (the RB menu first)
            const bool loot = !wheel && hudcap::LootOpen();
            const bool popup = wheel || loot;
            const int page = wheel ? static_cast<int>(hudcap::kPageWheel)
                           : loot  ? static_cast<int>(hudcap::kPageLoot)
                           : wheelLearning ? -1
                           : gamePage >= 0 && gamePage < hudcap::kPageMarkers ? gamePage
                                                                               : -1;
            pl.exist = settings::kVrHudWrist && gameMode;
            const char* why = "off";
            int wantPage = -1, border = 0;
            if (pl.exist)
            {
                float op[3], oq[4], wM = 0.08f, hM = 0.06f;
                WristPanelOffset(offSide, op, oq, &wM, &hM);
                pl.device = devices[offSide];
                pl.place = ValidDevice(pl.device);
                pl.xf = ToHmd(WristHolder(offSide, FromPose(op, oq))); // (2026-12-23, PHONE RIDES THE FOREARM: as the wrist screen)
                pl.widthM = std::clamp(settings::kVrHudGameHudWidthCm * 0.01f, 0.04f, 0.30f);
                // (2026-12-30, CHEST ATAK: as the wrist screen above -- absolute at the chest pose)
                if (chest)
                {
                    pl.absolute = true;
                    pl.place = chestFresh;
                    pl.tick = chestTick;
                    pl.xf = ToHmd(FromPose(chestP, chestQ));
                }
                // (2026-12-23, PHONE + SCREEN ALWAYS ON: as the wrist screen above -- up while phonewatch keeps the phone shown
                // (settings::gPhoneScreenUp), past the look and grip rules; the pop-ups unchanged)
                const bool phoneUp = settings::gPhoneScreenUp;
                // (2026-12-30, CHEST ATAK: shown while open -- the pop-ups open it, game.cpp)
                pl.visible = chest ? page >= 0 && gameOk && chestFresh && chestDrawn
                                   : page >= 0 && ValidDevice(pl.device) && hands[offSide].valid && gameOk &&
                                         (popup || phoneUp || !settings::kVrHudWristLook || wristLooked) && (popup || phoneUp || !vrinput::GripDown(offSide));
                if (pl.visible && chest)
                    chestFast = true;
                why = page < 0 ? (wheelLearning ? "RB menu open: learning its picture (a note)"
                                  : gamePage == hudcap::kPageMarkers ? "the mod's Markers page" : gamePage == hudcap::kPageWheel ? "RB menu closed (a note)" : "no page turned on")
                      : pl.visible ? (wheel ? "shown: the RB menu" : loot ? "shown: the loot popup" : chest ? "shown: on the chest" : phoneUp ? "shown: phone + screen always on" : "shown")
                      : !fresh ? "hidden: no game data"
                      : !gameOk ? "hidden: not in game / first person"
                      : chest ? (!chestFresh ? "hidden: no chest pose (body pose edits off?)" : ChestFoldedWhy())
                      : !hands[offSide].valid ? "hidden: off-hand controller not tracked"
                      : vrinput::GripDown(offSide) ? "hidden: the off hand grips"
                                                   : "hidden: not looked at";
                if (pl.visible)
                {
                    wantPage = page;
                    gameHudFast = true; // (the game's HUD is live: copied as often as the game makes it, not every 33 ms)
                    const unsigned long long grabAt = g_wristGrabAt.load(std::memory_order_relaxed);
                    if (grabAt && grabAt + 150 >= now)
                    {
                        border = g_wristGrab.load(std::memory_order_relaxed);
                        if (border == 0 && settings::kShowBodySlots)
                            border = 4;
                    }
                    hudcap::Frame fr;
                    const bool haveFrame = hudcap::LatestFrame(&fr);
                    if (haveFrame && fr.page != page)
                        gpu.DropShared(fr.handle); // (the last page's frame: given back unread)
                    else if (haveFrame)
                    {
                        if (fr.empty)
                            why = "shown: nothing of this page is drawn now";
                        char key[48];
                        snprintf(key, sizeof(key), "G|%llu", fr.seq);
                        if (p.key != key || !(p.hasContent || p.pending))
                        {
                            if (!p.tex[0] && !gpu.MakeTextures(kSpecs[i].w, kSpecs[i].h, p.tex))
                            {
                                static int texFails = 0;
                                if (texFails++ < 5)
                                    BPVR_ERROR("vrhud: panel %d (%s): textures not made", i, kSpecs[i].name);
                                p.ReleaseTextures();
                            }
                            else
                            {
                                const long long t0 = perf::Now();
                                ID3D11Texture2D* t = p.tex[p.next];
                                if (gpu.CopyShared(fr.handle, t))
                                {
                                    p.next ^= 1;
                                    p.pending = t;
                                    p.key = key;
                                    ++timing.redraws;
                                }
                                timing.uploadMaxMs = std::max(timing.uploadMaxMs, perf::ToMs(perf::Now() - t0));
                            }
                        }
                    }
                    // (as the wrist screen: the page-swap box and the phone only while SteamVR really has the picture)
                    if (p.handle != ::vr::k_ulOverlayHandleInvalid && !p.failed && p.hasContent)
                        g_wristShownAt.store(now, std::memory_order_relaxed);
                }
            }
            hudcap::Want(wantPage, gamePageAt, gamePageCount, border);
            if (gameMode)
            {
                char note[96];
                if (!settings::kVrHudWrist && !test)
                    snprintf(note, sizeof(note), "off");
                else if (gamePage < 0 && !popup)
                    snprintf(note, sizeof(note), "game HUD: no page turned on");
                else if (page < 0)
                    snprintf(note, sizeof(note), "game HUD page %d/%d: %s; %s", gamePageAt + 1, gamePageCount,
                             gamePage == hudcap::kPageWheel ? "RB menu (closed: a note)" : "Markers (the mod's)", plans[kWrist].visible ? "shown" : "hidden");
                else
                    snprintf(note, sizeof(note), "game HUD page %d/%d %s; %s%s", gamePageAt + 1, gamePageCount,
                             wheel ? "RB menu" : loot ? "Loot popup" : settings::kGameHudPageNames[page], why,
                             gamePage != settings::kVrHudGameHudPage ? " (the chosen page: off or empty)" : "");
                if (strncmp(settings::gVrHudWristNote, note, sizeof(settings::gVrHudWristNote)) != 0)
                    snprintf(settings::gVrHudWristNote, sizeof(settings::gVrHudWristNote), "%s", note);
            }
        }

        // AMMO: on the magazine pulled out (or a new one) in the off hand.
        bool fastLoop = false;
        {
            const int i = kAmmo;
            Plan& pl = plans[i];
            pl.exist = (settings::kVrHudAmmo == 1 && settings::kManualReload) || test;
            if (pl.exist)
            {
                pl.widthM = std::max(0.01f, settings::kVrHudAmmoWidthCm * 0.01f);
                const Xf quad = MagazineQuad(settings::kVrHudAmmoUpCm * 0.01f);
                int count = 0, reserve = 0;
                bool predicted = false, plusOne = false, have = false;
                if (test)
                {
                    // A stand-in magazine 5 cm ahead of and 3 cm above the off-hand controller, its top up, the muzzle ahead.
                    const float p[3] = {0.0f, 0.03f, -0.05f}, q[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                    pl.device = devices[offSide];
                    pl.place = ValidDevice(pl.device);
                    pl.xf = ToHmd(Compose(FromPose(p, q), quad));
                    count = 30;
                    reserve = 120;
                    have = pl.place;
                }
                else if (gameOk && settings::kVrHudAmmo == 1 && settings::kManualReload && snap.ammo.valid && snap.mag.valid && snap.mag.mode != 0)
                {
                    count = snap.ammo.count;
                    reserve = snap.ammo.reserve;
                    predicted = snap.ammo.predicted;
                    plusOne = snap.ammo.plusOne;
                    if (settings::kVrHudAmmoAttach == 1)
                    {
                        // WORLD: the magazine's own frame this game frame, absolute (re-sent once per new snapshot).
                        if (snap.mag.worldValid)
                        {
                            pl.absolute = true;
                            pl.place = true;
                            pl.tick = snap.tick;
                            pl.xf = ToHmd(Compose(FromPose(snap.mag.trk, snap.mag.trkRot), quad));
                            have = true;
                            fastLoop = true;
                        }
                    }
                    else
                    {
                        // CONTROLLER: relative to the off-hand controller (rigid while held: re-sent past 2 mm / 1 deg).
                        pl.device = devices[offSide];
                        pl.place = ValidDevice(pl.device);
                        pl.coarse = true;
                        pl.xf = ToHmd(Compose(FromPose(snap.mag.rel, snap.mag.relRot), quad));
                        have = pl.place;
                    }
                }
                pl.visible = have;
                if (pl.visible)
                {
                    const bool showReserve = settings::kVrHudAmmoReserve || test;
                    char keyBuf[64];
                    snprintf(keyBuf, sizeof(keyBuf), "A|%d|%d|%d%d%d%d", count, showReserve ? reserve : 0, predicted ? 1 : 0, plusOne ? 1 : 0,
                             showReserve ? 1 : 0, test ? 1 : 0);
                    redraw(i, keyBuf, [&](Canvas& c) { DrawAmmo(c, count, reserve, predicted, plusOne, showReserve, test); });
                }
            }
        }

        // TEST: above the gun hand -- the axis cross and live numbers.
        {
            const int i = kTest;
            Plan& pl = plans[i];
            pl.exist = test;
            if (pl.exist)
            {
                pl.device = devices[gunSide];
                pl.place = ValidDevice(pl.device);
                pl.visible = pl.place;
                pl.widthM = 0.10f;
                pl.xf = ToHmd(PanelOffset(0.0f, 0.15f, 0.02f, 0.0f, 35.0f, 0.0f, gunSide == 0 && mirrorLeft));
                if (pl.visible)
                {
                    std::vector<std::string> lines;
                    char line[128];
                    lines.emplace_back("VR HUD test content");
                    snprintf(line, sizeof(line), "roles: left %d, right %d; gun %s", ValidDevice(devices[0]) ? static_cast<int>(devices[0]) : -1,
                             ValidDevice(devices[1]) ? static_cast<int>(devices[1]) : -1, HandName(gunSide));
                    lines.emplace_back(line);
                    if (snapAt)
                        snprintf(line, sizeof(line), "game: %s, stereo %d, in game %d, 1st person %d", fresh ? "fresh" : "stale", snap.stereo ? 1 : 0,
                                 snap.inGame ? 1 : 0, settings::FirstPersonFeatures() ? 1 : 0);
                    else
                        snprintf(line, sizeof(line), "game: no snapshot yet");
                    lines.emplace_back(line);
                    snprintf(line, sizeof(line), "watch: look %d deg (%s)", watchLookDeg < 0.0f ? -1 : static_cast<int>(watchLookDeg / 5.0f) * 5,
                             panels[kWatch].looked ? "shown" : "hidden");
                    lines.emplace_back(line);
                    snprintf(line, sizeof(line), "wrist: %s, look %d deg (%s)", WristPageName(wristPage),
                             wristLookDeg < 0.0f ? -1 : static_cast<int>(wristLookDeg / 5.0f) * 5, wristLooked ? "shown" : "hidden");
                    lines.emplace_back(line);
                    snprintf(line, sizeof(line), "loop %.0f us avg, %.0f max; %d redraws / 5 s", timing.lastAvgUs, timing.lastMaxUs, timing.lastRedraws);
                    lines.emplace_back(line);
                    snprintf(line, sizeof(line), "panels %d made, %d failed%s", made, failedCount, createBlocked ? " (blocked)" : "");
                    lines.emplace_back(line);
                    std::string key = "T";
                    for (const std::string& l : lines)
                        key += "|" + l;
                    redraw(i, key, [&](Canvas& c) { DrawTest(c, lines); });
                }
            }
        }

        // CENTRE DOT (2026-12-23; user: the drone aim "offset down and to the right so I can't tell where the aim actually is"): 10 m
        // straight ahead of the headset, in its own frame -- the view centre, where Third Person's shots and the drone's aim go
        // (game.cpp VIEW CENTRE AIM, stereo.cpp DRONE AIM AT THE VIEW CENTRE). The panel exists in those modes only (one overlay of
        // SteamVR's budget), and shows in stereo in game.
        {
            const int i = kCentreDot;
            Plan& pl = plans[i];
            pl.exist = fresh && snap.centreDotMode;
            if (pl.exist)
            {
                pl.place = true;
                pl.visible = snap.centreDot;
                pl.widthM = kCentreDotWidthM;
                if (snap.aimMarkValid && !snap.aimMarkHead)
                {
                    // TRUE AIM (2026-12-24; user: "head look moves view and ui in the drone view, but not the aim ... I couldn't see where
                    // the reticle was actually resting"): in the drone / remote camera the drone camera's forward -- the game's aim --
                    // absolute in tracking space, 10 m out (hudsrc.cpp / stereo::DroneAimMarker), re-sent each new snapshot.
                    pl.absolute = true;
                    pl.tick = snap.tick;
                    pl.xf = ToHmd(FromPose(snap.aimMarkPos, snap.aimMarkRot));
                    fastLoop = true;
                }
                else
                {
                    pl.device = ::vr::k_unTrackedDeviceIndex_Hmd;
                    Xf x = Identity();
                    x.t[2] = -kCentreDotDistM; // (an overlay faces +Z: toward the eyes)
                    pl.xf = ToHmd(x);
                }
                if (pl.visible)
                    redraw(i, "D", [&](Canvas& c) { DrawCentreDot(c); });
            }
        }

        if (wantReport)
            Report(panels, plans, made, failedCount, createBlocked, devices, snap, snapAge, snapAt != 0);

        // ---- Fades (SetOverlayAlpha; no redraw) and what the IPC phase has to send ----
        bool ipc = false;
        for (int i = 0; i < kPanels; ++i)
        {
            PanelState& p = panels[i];
            Plan& pl = plans[i];
            const bool exists = p.handle != ::vr::k_ulOverlayHandleInvalid;
            if (pl.exist != exists && !(pl.exist && (p.failed || createBlocked)))
                ipc = true;
            if (!pl.exist)
                continue;
            // (a texture whose hand-over failed doesn't count: no fade-in to an overlay SteamVR has no picture for)
            const bool canShow = pl.visible && (p.hasContent || (p.pending && p.texFails == 0)) && (p.placed || pl.place);
            const float target = canShow ? 1.0f : 0.0f;
            if (p.alpha < target)
                p.alpha = std::min(target, p.alpha + dtMs / kFadeInMs);
            else if (p.alpha > target)
                p.alpha = std::max(target, p.alpha - dtMs / (i == kAmmo ? kAmmoFadeOutMs : kFadeOutMs));
            if (!exists)
                continue;
            timing.anyShown = timing.anyShown || p.shown || p.alpha > 0.0f;
            if ((p.pending && now >= p.texRetryAt) || std::fabs(pl.widthM - p.widthSent) > 1e-4f)
                ipc = true;
            // (review nit: the final 1.0 of a fade-in is sent too, as the IPC phase's own test)
            if ((p.alpha > 0.0f) != p.shown ||
                (p.alpha > 0.0f && (std::fabs(p.alpha - p.alphaSent) > 0.01f || (p.alpha >= 1.0f && p.alphaSent < 1.0f))))
                ipc = true;
            if (pl.place)
            {
                bool changed = !p.placed || p.absolute != pl.absolute || (!pl.absolute && p.device != pl.device) ||
                               (p.placeFailedAt && now - p.placeFailedAt >= 1000); // (a failed transform: re-sent once a second)
                if (!changed && pl.absolute)
                    // (integration 2026-12-16: the transform too -- GetTickCount64 steps ~16 ms, so two game frames can share a tick)
                    changed = pl.tick != p.placedTick || memcmp(&p.xf, &pl.xf, sizeof(p.xf)) != 0;
                else if (!changed && pl.coarse)
                    changed = OriginDistance(p.xf, pl.xf) > 0.002f || AngleBetween(p.xf, pl.xf) > 1.0f * kDeg;
                else if (!changed)
                    changed = memcmp(&p.xf, &pl.xf, sizeof(p.xf)) != 0;
                // (a hidden panel's placement waits until it shows; the first one is sent at once)
                if (changed && (canShow || p.alpha > 0.0f || !p.placed))
                    ipc = true;
                else
                    pl.place = false; // (nothing to send)
            }
        }

        // ---- The IPC phase: one OverlayMutex hold for every call of this loop ----
        if (ipc)
        {
            int toRelease[kPanels];
            int releaseCount = 0;
            const long long t0 = perf::Now();
            {
                std::lock_guard<std::mutex> lock(dashboard::OverlayMutex());
                for (int i = 0; i < kPanels; ++i)
                {
                    PanelState& p = panels[i];
                    const Plan& pl = plans[i];
                    if (!pl.exist)
                    {
                        if (p.handle != ::vr::k_ulOverlayHandleInvalid)
                        {
                            g_overlay->DestroyOverlay(p.handle);
                            p.handle = ::vr::k_ulOverlayHandleInvalid;
                            toRelease[releaseCount++] = i;
                        }
                        continue;
                    }
                    if (p.handle == ::vr::k_ulOverlayHandleInvalid)
                    {
                        if (p.failed || createBlocked)
                            continue;
                        char key[32], name[64];
                        snprintf(key, sizeof(key), "bpvr.hud.%d", i);
                        snprintf(name, sizeof(name), "Breakpoint HUD %s", kSpecs[i].name);
                        const ::vr::EVROverlayError e = g_overlay->CreateOverlay(key, name, &p.handle);
                        if (e != ::vr::VROverlayError_None)
                        {
                            // THE OVERLAY BUDGET: SteamVR's 128 are for the whole system (the grip-slot view alone up to 114).
                            p.handle = ::vr::k_ulOverlayHandleInvalid;
                            p.failed = true;
                            createBlocked = true;
                            ++failedCount;
                            lastError = static_cast<int>(e);
                            failedPanel = i;
                            if (failLogs++ < 20)
                                BPVR_LOG("vrhud: panel %d (%s) NOT made: overlay error %d -- no more made until VR HUD is turned off and on", i,
                                         kSpecs[i].name, static_cast<int>(e));
                            continue;
                        }
                        g_overlay->SetOverlayFlag(p.handle, ::vr::VROverlayFlags_IsPremultiplied, true);
                        g_overlay->SetOverlaySortOrder(p.handle, 3);
                        g_overlay->SetOverlayAlpha(p.handle, 0.0f);
                        p.alphaSent = 0.0f;
                        p.shown = false;
                        p.placed = false;
                        p.widthSent = -1.0f;
                        p.placeFailedAt = 0;
                        if (madeLogs++ < 64)
                            BPVR_LOG("vrhud: panel %d (%s) made", i, kSpecs[i].name);
                    }
                    if (std::fabs(pl.widthM - p.widthSent) > 1e-4f)
                    {
                        g_overlay->SetOverlayWidthInMeters(p.handle, pl.widthM);
                        p.widthSent = pl.widthM;
                    }
                    static int texSetLogs = 0;
                    if (p.pending && now >= p.texRetryAt)
                    {
                        ::vr::Texture_t vt{p.pending, ::vr::TextureType_DirectX, ::vr::ColorSpace_Auto};
                        const ::vr::EVROverlayError te = g_overlay->SetOverlayTexture(p.handle, &vt);
                        if (te == ::vr::VROverlayError_None)
                        {
                            if (p.texFails > 0 && texSetLogs++ < 40)
                                BPVR_LOG("vrhud: panel %d (%s): SetOverlayTexture took after %d failure(s)", i, kSpecs[i].name, p.texFails);
                            p.hasContent = true;
                            p.texFails = 0;
                            p.texRetryAt = 0;
                            p.pending = nullptr;
                        }
                        else
                        {
                            // (review L2 + fix review: not handed over -- hasContent is left as it was (false unless an earlier
                            // texture took). The uploaded texture stays `pending` with its key, so only the hand-over is retried
                            // (no redraw, no upload): 3 quick tries, then once a second. A redraw for a new key in the meantime
                            // goes into this same texture, never the one SteamVR may still show.)
                            p.next = p.pending == p.tex[0] ? 0 : 1;
                            ++p.texFails;
                            p.texRetryAt = now + (p.texFails <= 3 ? 0ull : 1000ull);
                            if (texSetLogs++ < 40)
                                BPVR_LOG("vrhud: panel %d (%s): SetOverlayTexture error %d (failure %d) -- the hand-over is retried %s", i,
                                         kSpecs[i].name, static_cast<int>(te), p.texFails, p.texFails <= 3 ? "next loop" : "in 1 s");
                            // (2026-12-31) Refused as an invalid texture 5 times in a row: SteamVR won't take these textures. A new
                            // pair is made WHILE the old pair is still held -- so it can't land at the old addresses -- and the
                            // old pair released after; the picture is drawn again into the new one. At most twice per thread life.
                            if (te == ::vr::VROverlayError_InvalidTexture && p.texFails >= 5 && p.texRemakes < 2)
                            {
                                ID3D11Texture2D* fresh[2] = {};
                                const bool made = gpu.MakeTextures(kSpecs[i].w, kSpecs[i].h, fresh);
                                if (made)
                                {
                                    for (ID3D11Texture2D*& t : p.tex)
                                        if (t)
                                            t->Release();
                                    p.tex[0] = fresh[0];
                                    p.tex[1] = fresh[1];
                                    p.ForgetContent();
                                }
                                else
                                    for (ID3D11Texture2D* t : fresh)
                                        if (t)
                                            t->Release();
                                ++p.texRemakes;
                                BPVR_LOG("vrhud: panel %d (%s): 5 invalid-texture refusals in a row -- %s (remake %d of 2)", i,
                                         kSpecs[i].name, made ? "new textures made beside the old, the old released" : "new textures NOT made",
                                         p.texRemakes);
                            }
                        }
                    }
                    if (pl.place)
                    {
                        const ::vr::EVROverlayError pe = pl.absolute ? g_overlay->SetOverlayTransformAbsolute(p.handle, origin, &pl.xf)
                                                                     : g_overlay->SetOverlayTransformTrackedDeviceRelative(p.handle, pl.device, &pl.xf);
                        if (pe != ::vr::VROverlayError_None && !p.placeErrorLogged)
                        {
                            p.placeErrorLogged = true; // (review L2: the first one per panel)
                            static int placeErrLogs = 0;
                            if (placeErrLogs++ < kPanels)
                                BPVR_LOG("vrhud: panel %d (%s): SetOverlayTransform%s error %d (device %d) -- first one, not logged again",
                                         i, kSpecs[i].name, pl.absolute ? "Absolute" : "TrackedDeviceRelative", static_cast<int>(pe),
                                         ValidDevice(pl.device) ? static_cast<int>(pl.device) : -1);
                        }
                        // (fix review: a failed transform is re-sent once a second by the planning step; nothing is spun meanwhile)
                        p.placeFailedAt = pe != ::vr::VROverlayError_None ? std::max(1ull, now) : 0ull;
                        p.placed = true;
                        p.absolute = pl.absolute;
                        p.device = pl.device;
                        p.xf = pl.xf;
                        p.placedTick = pl.tick;
                    }
                    if (p.alpha > 0.0f && p.hasContent && p.placed)
                    {
                        if (std::fabs(p.alpha - p.alphaSent) > 0.01f || (p.alpha >= 1.0f && p.alphaSent < 1.0f))
                        {
                            g_overlay->SetOverlayAlpha(p.handle, p.alpha);
                            p.alphaSent = p.alpha;
                        }
                        if (!p.shown)
                        {
                            const ::vr::EVROverlayError se = g_overlay->ShowOverlay(p.handle);
                            if (se != ::vr::VROverlayError_None && !p.showErrorLogged)
                            {
                                p.showErrorLogged = true; // (review L2: the first one per panel)
                                static int showErrLogs = 0;
                                if (showErrLogs++ < kPanels)
                                    BPVR_LOG("vrhud: panel %d (%s): ShowOverlay error %d -- first one, not logged again", i, kSpecs[i].name,
                                             static_cast<int>(se));
                            }
                            p.shown = true;
                        }
                    }
                    else if (p.shown)
                    {
                        g_overlay->HideOverlay(p.handle);
                        p.shown = false;
                        g_overlay->SetOverlayAlpha(p.handle, 0.0f);
                        p.alphaSent = 0.0f;
                        p.alpha = 0.0f;
                    }
                }
            }
            timing.lockMaxMs = std::max(timing.lockMaxMs, perf::ToMs(perf::Now() - t0));
            for (int k = 0; k < releaseCount; ++k)
            {
                PanelState& p = panels[toRelease[k]];
                p.ForgetContent(); // (the textures stay: made again they could land at the freed addresses -- ForgetContent)
                p.canvas.reset();
                p.alpha = 0.0f;
                p.alphaSent = -1.0f;
                p.shown = p.placed = p.looked = false;
                p.widthSent = -1.0f;
                p.placeFailedAt = 0;
            }
        }

        // ---- The note ----
        {
            made = 0;
            for (const PanelState& p : panels)
                made += p.handle != ::vr::k_ulOverlayHandleInvalid ? 1 : 0;
            char note[128];
            if (createBlocked)
                snprintf(note, sizeof(note), "%s: overlay %s %d -- turn off Show grip slots (its overlays), then VR HUD off / on",
                         failedPanel >= 0 ? kSpecs[failedPanel].name : "panel", lastError == ::vr::VROverlayError_OverlayLimitExceeded ? "limit, error" : "error",
                         lastError);
            else
            {
                const char* state = !fresh                               ? "no game data"
                                    : !settings::FirstPersonFeatures()   ? "hidden in Third Person"
                                    : !snap.stereo                       ? "hidden: not in stereo"
                                    : !snap.inGame                       ? "hidden: menu / HUD off"
                                                                         : "live";
                snprintf(note, sizeof(note), "%d panels; %s%s", made, state, test ? " (test content)" : "");
            }
            SetNote(note);
        }

        // ---- Timing: every 5 s (with "Log frame timing", while panels exist) ----
        const double loopUs = perf::ToMs(perf::Now() - loopStart) * 1000.0;
        ++timing.loops;
        timing.loopSumUs += loopUs;
        timing.loopMaxUs = std::max(timing.loopMaxUs, loopUs);
        if (now - timing.since >= 5000)
        {
            timing.lastAvgUs = timing.loops ? timing.loopSumUs / timing.loops : 0.0;
            timing.lastMaxUs = timing.loopMaxUs;
            timing.lastRedraws = timing.redraws;
            if (settings::kLogFrameTiming && made && (timing.anyShown || timing.redraws) && timingLogs < 1000)
            {
                ++timingLogs;
                BPVR_LOG("vrhud: 5 s: loop avg %.0f us max %.0f us, redraws %d (max %.2f ms), upload max %.2f ms, overlay lock max %.2f ms",
                         timing.lastAvgUs, timing.lastMaxUs, timing.redraws, timing.redrawMaxMs, timing.uploadMaxMs, timing.lockMaxMs);
            }
            timing.since = now;
            timing.loops = timing.redraws = 0;
            timing.loopSumUs = timing.loopMaxUs = timing.redrawMaxMs = timing.uploadMaxMs = timing.lockMaxMs = 0.0;
            timing.anyShown = false;
        }
        // ~30 loops a second; faster while the count rides the magazine in world space (an absolute transform per game frame) --
        // (2026-12-30, CHEST ATAK) or the screen shows on the chest, placed the same way.
        Sleep(fastLoop || gameHudFast || chestFast ? 8 : 33);
    }

    destroyAll();
    for (PanelState& p : panels)
        p.ReleaseTextures(); // (the thread's end: the overlays that showed them are gone)
    ReleaseFonts();
    gpu.Release();
}

} // namespace

void Publish(const Snapshot& snapshot)
{
    std::lock_guard<std::mutex> lock(g_snapMutex);
    g_snap = snapshot;
    g_snapAt = GetTickCount64();
}

void Start(::vr::IVROverlay* overlay, ::vr::IVRSystem* system, ::vr::IVRCompositor* compositor)
{
    if (!overlay || g_thread.joinable())
        return;
    g_overlay = overlay;
    g_system = system;
    g_compositor = compositor;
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
    g_compositor = nullptr;
    SetNote("-");
}

// ---- WRIST SCREEN (2026-12-16): game.cpp BodySlotsFrame's side (atomics only) ----
void StepWristPage(int delta)
{
    if (delta)
        g_wristStep.fetch_add(delta > 0 ? 1 : -1, std::memory_order_relaxed);
}

bool WristShown()
{
    const unsigned long long at = g_wristShownAt.load(std::memory_order_relaxed);
    return at && at + 150 >= GetTickCount64();
}

void NoteWristGrab(bool hover, bool held, bool holdReady)
{
    g_wristGrab.store(held ? (holdReady ? 3 : 2) : hover ? 1 : 0, std::memory_order_relaxed);
    g_wristGrabAt.store(GetTickCount64(), std::memory_order_relaxed);
}

void WristPanelOffset(int side, float pos[3], float rot[4], float* widthM, float* heightM)
{
    PanelOffsetPose(settings::kVrHudWristCm[0] * 0.01f, settings::kVrHudWristCm[1] * 0.01f, settings::kVrHudWristCm[2] * 0.01f, settings::kVrHudWristYawDeg,
                    settings::kVrHudWristTiltDeg, settings::kVrHudWristRollDeg, side == 0 && settings::kVrHudMirrorLeft, pos, rot);
    // (2026-12-23, GAME HUD SCREENS: with the game's own HUD on, the screen is the game HUD panel -- its width and 16:9 aspect, so
    // game.cpp's page-swap box covers what is seen; the mod's Markers page in that cycle takes the same width)
    // (VULKAN HOST, 2026-12-30: the mode in force -- VrHudGameHudOn, masked in GRB_vulkan.exe as the panel choice above)
    const int spec = settings::VrHudGameHudOn() ? kGameHud : kWrist;
    const float w = settings::VrHudGameHudOn() ? std::clamp(settings::kVrHudGameHudWidthCm * 0.01f, 0.04f, 0.30f) : std::max(0.01f, settings::kVrHudWristWidthCm * 0.01f);
    if (widthM)
        *widthM = w;
    if (heightM)
        *heightM = w * static_cast<float>(kSpecs[spec].h) / static_cast<float>(kSpecs[spec].w); // (the canvas's aspect: SteamVR keeps it)
}

// ---- COMPASS SWIPE (2026-12-17): game.cpp BodySlotsFrame's side (atomics only) ----
bool WatchShown()
{
    const unsigned long long at = g_watchShownAt.load(std::memory_order_relaxed);
    return at && at + 150 >= GetTickCount64();
}

void NoteWatchGrab(bool hover, bool held, bool holdReady)
{
    g_watchGrab.store(held ? (holdReady ? 3 : 2) : hover ? 1 : 0, std::memory_order_relaxed);
    g_watchGrabAt.store(GetTickCount64(), std::memory_order_relaxed);
}

void WatchPanelOffset(int side, float pos[3], float rot[4], float* widthM, float* heightM)
{
    PanelOffsetPose(settings::kVrHudWatchCm[0] * 0.01f, settings::kVrHudWatchCm[1] * 0.01f, settings::kVrHudWatchCm[2] * 0.01f, settings::kVrHudWatchYawDeg,
                    settings::kVrHudWatchTiltDeg, settings::kVrHudWatchRollDeg, side == 0 && settings::kVrHudMirrorLeft, pos, rot);
    const float w = std::max(0.01f, settings::kVrHudWatchWidthCm * 0.01f);
    if (widthM)
        *widthM = w;
    if (heightM)
        *heightM = w * static_cast<float>(kSpecs[kWatch].h) / static_cast<float>(kSpecs[kWatch].w); // (256 x 256: the height is the width)
}

// ---- PHONE RIDES THE FOREARM (2026-12-23): game.cpp ForearmTwistPoint6's side (a leaf lock) ----
void SetForearmTwist(int side, const float rigPos[3], const float rigRot[4])
{
    if (side < 0 || side > 1)
        return;
    float p[3], q[4];
    RigToOpenVr(rigPos, rigRot, p, q); // (both ends controller-like frames: the basis change on each side, as PanelGrabBox's inverse)
    const unsigned long long now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_forearmMutex);
    memcpy(g_forearm[side].p, p, sizeof(p));
    memcpy(g_forearm[side].q, q, sizeof(q));
    g_forearm[side].at = now;
}

bool ForearmTwist(int side, float pos[3], float rot[4])
{
    if (side < 0 || side > 1 || !settings::kPhoneForearmTwist)
        return false;
    std::lock_guard<std::mutex> lock(g_forearmMutex);
    const unsigned long long now = GetTickCount64();
    const ForearmHolder& f = g_forearm[side];
    if (!f.at || f.at > now || now - f.at > kForearmTwistFreshMs)
        return false;
    memcpy(pos, f.p, sizeof(f.p));
    memcpy(rot, f.q, sizeof(f.q));
    return true;
}

// ---- CHEST ATAK (2026-12-30; vrhud.h): the one formula, and game.cpp BodySlotsFrame's pose (a leaf lock) ----
void ChestScreenOffset(float flipDeg, float pos[3], float rot[4], float* widthM, float* heightM)
{
    // (the size only: the wrist screen's, or the game HUD screen's 16:9 with "Screens: the game's own HUD" -- WristPanelOffset's own
    // rule; its offset on the wrist isn't used on the chest)
    float wp[3], wq[4], w = 0.08f, h = 0.06f;
    WristPanelOffset(1, wp, wq, &w, &h);
    // R = RotX(-flip) about the hinge (the hinge frame's +X, the body's right): RotX(a) turns +Y to (0, cos a, sin a) -- a = -90 deg
    // lays the screen's up along -Z, forward. The centre half the height up the screen from the hinge (its bottom edge).
    const float a = -flipDeg * kDeg;
    rot[0] = std::sin(0.5f * a);
    rot[1] = 0.0f;
    rot[2] = 0.0f;
    rot[3] = std::cos(0.5f * a);
    pos[0] = 0.0f;
    pos[1] = 0.5f * h * std::cos(a);
    pos[2] = 0.5f * h * std::sin(a);
    if (widthM)
        *widthM = w;
    if (heightM)
        *heightM = h;
}

void SetChestScreen(const float pos[3], const float rot[4], float open, bool drawn)
{
    const unsigned long long now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_chestMutex);
    memcpy(g_chest.p, pos, sizeof(g_chest.p));
    memcpy(g_chest.q, rot, sizeof(g_chest.q));
    g_chest.open = open;
    g_chest.drawn = drawn;
    g_chest.at = now;
}

bool ChestScreen(float pos[3], float rot[4], float* open, unsigned long long* tick, bool* drawn)
{
    if (settings::kVrHudWristPlace != 1)
        return false;
    std::lock_guard<std::mutex> lock(g_chestMutex);
    const unsigned long long now = GetTickCount64();
    const ChestHolder& c = g_chest;
    if (!c.at || c.at > now || now - c.at > kChestFreshMs)
        return false;
    memcpy(pos, c.p, sizeof(c.p));
    memcpy(rot, c.q, sizeof(c.q));
    if (open)
        *open = c.open;
    if (tick)
        *tick = c.at;
    if (drawn)
        *drawn = c.drawn;
    return true;
}

} // namespace bpvr::vrhud
