#pragma once
// GRB AI Tuner menu canvas: a 32-bit top-down DIB section drawn with GDI (the same approach as the VR mod's SteamVR
// dashboard tab). Everything is given in DESIGN units (the menu's 1200 x 760 layout) and multiplied by the canvas scale,
// so the in-game menu is drawn at the exact pixel size it is shown at and the SteamVR tab at its own resolution.
// Text is UTF-8 (drawn with the wide GDI calls). The bitmap's bytes are B, G, R, x (GDI leaves the 4th byte alone).

#include <windows.h>

#include <cstdint>
#include <string>

namespace bpai::ui {

struct RectF
{
    float l = 0, t = 0, r = 0, b = 0;
    float W() const { return r - l; }
    float H() const { return b - t; }
    bool Contains(float x, float y) const { return x >= l && x < r && y >= t && y < b; }
};

inline RectF Intersect(const RectF& a, const RectF& b)
{
    RectF r{a.l > b.l ? a.l : b.l, a.t > b.t ? a.t : b.t, a.r < b.r ? a.r : b.r, a.b < b.b ? a.b : b.b};
    if (r.r < r.l)
        r.r = r.l;
    if (r.b < r.t)
        r.b = r.t;
    return r;
}

enum class Font
{
    Title,
    Tab,
    Header,
    Row,
    Small,
    Big, // thumbnail
    Count,
};

class Canvas
{
public:
    Canvas() = default;
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;
    ~Canvas() { Release(); }

    // (Re)creates the bitmap for w x h pixels and the fonts for the scale; nothing happens if both are unchanged.
    bool Resize(int w, int h, float scale)
    {
        if (m_dc && w == m_w && h == m_h && scale == m_scale)
            return true;
        Release();
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
            return false;
        m_w = w;
        m_h = h;
        m_scale = scale;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        m_dc = CreateCompatibleDC(nullptr);
        if (!m_dc)
            return false;
        m_bitmap = CreateDIBSection(m_dc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&m_bits), nullptr, 0);
        if (!m_bitmap || !m_bits)
        {
            Release();
            return false;
        }
        m_old = SelectObject(m_dc, m_bitmap);
        SetBkMode(m_dc, TRANSPARENT);
        static const int kSizes[static_cast<int>(Font::Count)] = {24, 16, 17, 15, 13, 56};
        static const int kWeights[static_cast<int>(Font::Count)] = {FW_BOLD, FW_BOLD, FW_BOLD, FW_NORMAL, FW_NORMAL, FW_BOLD};
        for (int i = 0; i < static_cast<int>(Font::Count); ++i)
        {
            const int px = static_cast<int>(kSizes[i] * scale + 0.5f);
            m_fonts[i] = CreateFontW(-(px < 6 ? 6 : px), 0, 0, 0, kWeights[i], FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        }
        return true;
    }

    bool Ok() const { return m_dc && m_bits; }
    int Width() const { return m_w; }
    int Height() const { return m_h; }
    float Scale() const { return m_scale; }
    const uint8_t* Bits() const { return m_bits; }
    void Flush() { GdiFlush(); }

    void Fill(const RectF& r, COLORREF c)
    {
        RECT p = Px(r);
        if (p.right <= p.left || p.bottom <= p.top)
            return;
        HBRUSH b = CreateSolidBrush(c);
        FillRect(m_dc, &p, b);
        DeleteObject(b);
    }

    // A frame of the given width (design units) inside r.
    void Frame(const RectF& r, COLORREF c, float width)
    {
        Fill(RectF{r.l, r.t, r.r, r.t + width}, c);
        Fill(RectF{r.l, r.b - width, r.r, r.b}, c);
        Fill(RectF{r.l, r.t, r.l + width, r.b}, c);
        Fill(RectF{r.r - width, r.t, r.r, r.b}, c);
    }

    // Single line, vertically centred. format: DT_LEFT / DT_CENTER / DT_RIGHT, plus DT_END_ELLIPSIS if wanted.
    void Text(const std::string& text, const RectF& r, Font f, COLORREF c, UINT format)
    {
        RECT p = Px(r);
        if (p.right <= p.left || text.empty())
            return;
        const std::wstring w = Wide(text);
        HGDIOBJ old = SelectObject(m_dc, m_fonts[static_cast<int>(f)]);
        SetTextColor(m_dc, c);
        DrawTextW(m_dc, w.c_str(), static_cast<int>(w.size()), &p, format | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(m_dc, old);
    }

    // Wrapped text from the top of r; returns the height used (design units).
    float TextWrapped(const std::string& text, const RectF& r, Font f, COLORREF c)
    {
        RECT p = Px(r);
        if (p.right <= p.left || text.empty())
            return 0.0f;
        const std::wstring w = Wide(text);
        HGDIOBJ old = SelectObject(m_dc, m_fonts[static_cast<int>(f)]);
        SetTextColor(m_dc, c);
        RECT calc = p;
        DrawTextW(m_dc, w.c_str(), static_cast<int>(w.size()), &calc, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        DrawTextW(m_dc, w.c_str(), static_cast<int>(w.size()), &p, DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(m_dc, old);
        return (calc.bottom - calc.top) / m_scale;
    }

    // Height (design units) the wrapped text needs at width w; nothing is drawn.
    float MeasureWrapped(const std::string& text, float w, Font f)
    {
        if (text.empty() || w <= 0.0f)
            return 0.0f;
        const std::wstring s = Wide(text);
        HGDIOBJ old = SelectObject(m_dc, m_fonts[static_cast<int>(f)]);
        RECT calc{0, 0, static_cast<LONG>(w * m_scale + 0.5f), 0};
        DrawTextW(m_dc, s.c_str(), static_cast<int>(s.size()), &calc, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        SelectObject(m_dc, old);
        return (calc.bottom - calc.top) / m_scale;
    }

    // A small filled triangle in r: pointing right (collapsed) or down (expanded).
    void Arrow(const RectF& r, bool down, COLORREF c)
    {
        const float cx = (r.l + r.r) * 0.5f, cy = (r.t + r.b) * 0.5f, h = (r.W() < r.H() ? r.W() : r.H()) * 0.32f;
        POINT p[3];
        auto px = [this](float x, float y) { return POINT{static_cast<LONG>(x * m_scale + 0.5f), static_cast<LONG>(y * m_scale + 0.5f)}; };
        if (down)
        {
            p[0] = px(cx - h, cy - h * 0.6f);
            p[1] = px(cx + h, cy - h * 0.6f);
            p[2] = px(cx, cy + h * 0.7f);
        }
        else
        {
            p[0] = px(cx - h * 0.6f, cy - h);
            p[1] = px(cx - h * 0.6f, cy + h);
            p[2] = px(cx + h * 0.7f, cy);
        }
        HBRUSH b = CreateSolidBrush(c);
        HPEN pen = CreatePen(PS_SOLID, 1, c);
        HGDIOBJ ob = SelectObject(m_dc, b), op = SelectObject(m_dc, pen);
        Polygon(m_dc, p, 3);
        SelectObject(m_dc, ob);
        SelectObject(m_dc, op);
        DeleteObject(pen);
        DeleteObject(b);
    }

    float TextWidth(const std::string& text, Font f)
    {
        if (text.empty())
            return 0.0f;
        const std::wstring w = Wide(text);
        HGDIOBJ old = SelectObject(m_dc, m_fonts[static_cast<int>(f)]);
        SIZE size{};
        GetTextExtentPoint32W(m_dc, w.c_str(), static_cast<int>(w.size()), &size);
        SelectObject(m_dc, old);
        return size.cx / m_scale;
    }

    // Drawing is cut to r from here on; nullptr = the whole canvas again.
    void Clip(const RectF* r)
    {
        if (!r)
        {
            SelectClipRgn(m_dc, nullptr);
            return;
        }
        RECT p = Px(*r);
        HRGN region = CreateRectRgnIndirect(&p);
        SelectClipRgn(m_dc, region);
        DeleteObject(region);
    }

private:
    RECT Px(const RectF& r) const
    {
        return RECT{static_cast<LONG>(r.l * m_scale + 0.5f), static_cast<LONG>(r.t * m_scale + 0.5f), static_cast<LONG>(r.r * m_scale + 0.5f),
                    static_cast<LONG>(r.b * m_scale + 0.5f)};
    }

    static std::wstring Wide(const std::string& s)
    {
        if (s.empty())
            return std::wstring();
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(n > 0 ? n : 0, L'\0');
        if (n > 0)
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
        return w;
    }

    void Release()
    {
        for (HFONT& f : m_fonts)
            if (f)
            {
                DeleteObject(f);
                f = nullptr;
            }
        if (m_old && m_dc)
            SelectObject(m_dc, m_old);
        if (m_bitmap)
            DeleteObject(m_bitmap);
        if (m_dc)
            DeleteDC(m_dc);
        m_old = nullptr;
        m_bitmap = nullptr;
        m_dc = nullptr;
        m_bits = nullptr;
        m_w = m_h = 0;
    }

    int m_w = 0, m_h = 0;
    float m_scale = 1.0f;
    HDC m_dc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HGDIOBJ m_old = nullptr;
    uint8_t* m_bits = nullptr;
    HFONT m_fonts[static_cast<int>(Font::Count)] = {};
};

} // namespace bpai::ui
