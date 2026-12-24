// The launcher's window, in the same style as the F1 menu in the game (xenia_bridge.cpp,
// DrawSettings): Viking: Battle for Asgard's black tower, worn steel and ember red. The project's
// picture fills the page; over it the ring and star of the game's banners with the open
// section's name, the sections down the left and the options in a black thorned panel.
// Positions are in units of a 1920 x 1080 page; K() scales them to the window.
//
// Every option is one child control of the class below, so Tab, the arrow keys and
// the mouse work as in any window. A row answers the messages of the control it
// stands for: CB_* (a list), BM_*CHECK (on / off) and TBM_* (a slider).
#pragma once

#include "theme.h"

#include <objidl.h>

#include <map>
#include <memory>
#include <tuple>
#include <windowsx.h>

#ifdef NOMINMAX
namespace Gdiplus
{
    using std::max;
    using std::min;
}
#endif
#include <gdiplus.h>

namespace vbfa::ui
{
    enum class Kind { Tab, List, Check, Slider, Button, Foot, Play, Help, Note };

    constexpr wchar_t kClass[] = L"VBFARow";
    // The colours of the game's world, as the F1 menu's: near-black, steel, bone white and ember red.
    constexpr COLORREF kBlack = RGB(9, 9, 11), kCoal = RGB(24, 25, 29), kSteel = RGB(158, 162, 170), kSteelDim = RGB(88, 92, 100),
                       kBone = RGB(228, 226, 220), kAsh = RGB(142, 143, 148), kOff = RGB(98, 100, 106), kWhite = RGB(255, 255, 255),
                       kEmber = RGB(206, 34, 26), kEmberHi = RGB(255, 122, 82), kEmberDeep = RGB(92, 12, 10);
    constexpr float kPi = 3.14159265f;

    inline float s_k = 0.5625f;   // pixels per unit of the 1920 x 1080 layout
    inline int K(float v) { return int(std::lround(v * s_k)); }

    inline Gdiplus::Color C(COLORREF c, float a = 1)
    {
        return Gdiplus::Color(BYTE(std::clamp(a, 0.0f, 1.0f) * 255), GetRValue(c), GetGValue(c), GetBValue(c));
    }

    // ---- A picture to draw on (top-down 32-bit DIB with its own DC); positions in pixels ----
    struct Canvas
    {
        int w, h;
        HDC dc;
        HBITMAP bmp;
        HGDIOBJ old;
        uint8_t* bits = nullptr;
        std::unique_ptr<Gdiplus::Graphics> g;
        Canvas(int w_, int h_) : w(std::max(1, w_)), h(std::max(1, h_))
        {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            dc = CreateCompatibleDC(nullptr);
            void* p = nullptr;
            bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
            bits = static_cast<uint8_t*>(p);
            old = SelectObject(dc, bmp);
            g = std::make_unique<Gdiplus::Graphics>(dc);
            g->SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            g->SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            g->SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        }
        Canvas(const Canvas&) = delete;
        Canvas& operator=(const Canvas&) = delete;
        ~Canvas()
        {
            g.reset();
            SelectObject(dc, old);
            DeleteObject(bmp);
            DeleteDC(dc);
        }
        void Finish()   // before the pixels are read or written directly
        {
            g->Flush(Gdiplus::FlushIntentionSync);
            GdiFlush();
        }
        void Copy(const Canvas& from, int x, int y)
        {
            Finish();
            BitBlt(dc, 0, 0, w, h, from.dc, x, y, SRCCOPY);
            GdiFlush();
        }
        void Blend(int x, int y, COLORREF c, float a)
        {
            if (x < 0 || y < 0 || x >= w || y >= h || a <= 0 || !bits)
                return;
            a = std::min(a, 1.0f);
            uint8_t* p = bits + (size_t(y) * w + x) * 4;
            p[0] = uint8_t(p[0] + (GetBValue(c) - p[0]) * a);
            p[1] = uint8_t(p[1] + (GetGValue(c) - p[1]) * a);
            p[2] = uint8_t(p[2] + (GetRValue(c) - p[2]) * a);
        }
        void Line(float x0, float y0, float x1, float y1, float width, COLORREF c, float a = 1)
        {
            Gdiplus::Pen pen(C(c, a), width);
            g->DrawLine(&pen, x0, y0, x1, y1);
        }
        void Rect(float x, float y, float w_, float h_, COLORREF c, float a = 1)
        {
            Gdiplus::SolidBrush brush(C(c, a));
            g->FillRectangle(&brush, x, y, w_, h_);
        }
        void Shade(float x, float y, float w_, float h_, COLORREF c0, float a0, COLORREF c1, float a1)   // top to bottom
        {
            Gdiplus::LinearGradientBrush brush(Gdiplus::PointF(0, y - 0.5f), Gdiplus::PointF(0, y + h_ + 0.5f), C(c0, a0), C(c1, a1));
            g->FillRectangle(&brush, x, y, w_, h_);
        }
        void Disc(float x, float y, float r, COLORREF c, float a = 1)
        {
            Gdiplus::SolidBrush brush(C(c, a));
            g->FillEllipse(&brush, x - r, y - r, r * 2, r * 2);
        }
        // from, to: in half turns, clockwise from the right.
        void Arc(float x, float y, float r, float width, COLORREF c, float a = 1, float from = 0, float to = 2)
        {
            Gdiplus::Pen pen(C(c, a), width);
            if (to - from >= 2)
                g->DrawEllipse(&pen, x - r, y - r, r * 2, r * 2);
            else
                g->DrawArc(&pen, x - r, y - r, r * 2, r * 2, from * 180, (to - from) * 180);
        }
        // The arrow at either side of a value.
        void Chevron(float x, float y, float s, int dir, COLORREF c, float a = 1)
        {
            Gdiplus::Pen pen(C(c, a), std::max(1.2f, s * 0.2f));
            const Gdiplus::PointF p[3] = { { x - dir * s * 0.35f, y - s * 0.8f }, { x + dir * s * 0.35f, y }, { x - dir * s * 0.35f, y + s * 0.8f } };
            g->DrawLines(&pen, p, 3);
        }
        void Fill(const Gdiplus::PointF* p, int n, COLORREF top, COLORREF bottom, float y0, float y1, float a = 1)
        {
            Gdiplus::LinearGradientBrush brush(Gdiplus::PointF(0, y0 - 0.5f), Gdiplus::PointF(0, y1 + 0.5f), C(top, a), C(bottom, a));
            g->FillPolygon(&brush, p, n);
        }
        void Fill(const Gdiplus::PointF* p, int n, COLORREF c, float a = 1)
        {
            Gdiplus::SolidBrush brush(C(c, a));
            g->FillPolygon(&brush, p, n);
        }
        void Outline(const Gdiplus::PointF* p, int n, COLORREF c, float width, float a = 1)
        {
            Gdiplus::Pen pen(C(c, a), width);
            g->DrawPolygon(&pen, p, n);
        }
        // Left to right.
        void Fade(float x, float y, float w_, float h_, COLORREF c0, float a0, COLORREF c1, float a1)
        {
            Gdiplus::LinearGradientBrush brush(Gdiplus::PointF(x - 0.5f, 0), Gdiplus::PointF(x + w_ + 0.5f, 0), C(c0, a0), C(c1, a1));
            g->FillRectangle(&brush, x, y, w_, h_);
        }
        // A thorn: wide where it grows (x, y), a point at its end.
        void Thorn(float x, float y, float dx, float dy, float width, COLORREF c, float a = 1)
        {
            const float len = std::max(0.01f, std::sqrt(dx * dx + dy * dy)), nx = -dy / len * width / 2, ny = dx / len * width / 2;
            const Gdiplus::PointF p[3] = { { x + nx, y + ny }, { x + dx, y + dy }, { x - nx, y - ny } };
            Fill(p, 3, c, a);
        }
        void Diamond(float x, float y, float rx, float ry, COLORREF c, float a = 1, float line = 0)
        {
            const Gdiplus::PointF p[4] = { { x, y - ry }, { x + rx, y }, { x, y + ry }, { x - rx, y } };
            line > 0 ? Outline(p, 4, c, line, a) : Fill(p, 4, c, a);
        }
        // The game's emblem, as on its banners: a ring with a four-pointed star through it.
        void Emblem(float x, float y, float r, COLORREF ring, COLORREF star, float a = 1)
        {
            Arc(x, y, r, r * 0.13f, ring, a);
            Arc(x, y, r * 0.80f, std::max(1.0f, r * 0.03f), ring, a * 0.6f);
            Gdiplus::PointF p[8];
            for (int i = 0; i < 8; i++)
            {
                const float reach = i & 1 ? r * 0.17f : i % 4 == 0 ? r * 1.02f : r * 1.5f, at = i * kPi / 4;
                p[i] = Gdiplus::PointF(x + std::cos(at) * reach, y + std::sin(at) * reach);
            }
            Fill(p, 8, star, a);
        }
        // Behind the chosen item: embers glowing from the left, dying away to the right.
        void Ember(float x, float y, float w_, float h_, float a = 1)
        {
            Fade(x, y, w_, h_, kEmber, 0.88f * a, kEmberDeep, 0);
            const float t = std::max(1.0f, 2 * s_k);
            for (float at : { y, y + h_ - t })
                Fade(x, at, w_, t, kEmberHi, 0.95f * a, kEmber, 0);
            Rect(x, y, 6 * s_k, h_, kEmberHi, a);
        }
        // A thin line that dies away to the right.
        void Rule(float x, float y, float w_, COLORREF c, float a = 1) { Fade(x, y, w_, std::max(1.0f, 1.5f * s_k), c, a, c, 0); }
        // A button of dark metal with two corners cut off; it glows when chosen.
        void Plate(float x, float y, float w_, float h_, bool hot, bool enabled = true)
        {
            const float cut = h_ * 0.3f;
            const Gdiplus::PointF p[6] = { { x + cut, y }, { x + w_, y }, { x + w_, y + h_ - cut }, { x + w_ - cut, y + h_ }, { x, y + h_ }, { x, y + cut } };
            if (hot && enabled)
                Fill(p, 6, kEmber, kEmberDeep, y, y + h_, 0.96f);
            else
                Fill(p, 6, RGB(48, 50, 56), RGB(20, 21, 25), y, y + h_, enabled ? 0.94f : 0.5f);
            Outline(p, 6, hot && enabled ? kEmberHi : kSteelDim, std::max(1.0f, 1.6f * s_k), enabled ? 1 : 0.5f);
        }
        // A black panel, a hairline of steel round it, thorns growing along its edges from the corners.
        void Frame(float x, float y, float w_, float h_, float dark)
        {
            Rect(x, y, w_, h_, kBlack, dark);
            Gdiplus::Pen pen(C(kSteel, 0.35f), std::max(1.0f, 1.5f * s_k));
            g->DrawRectangle(&pen, x, y, w_, h_);
            const float len = 150 * s_k, t = 11 * s_k;
            for (int i = 0; i < 4; i++)
            {
                const float cx = i & 1 ? x + w_ : x, cy = i & 2 ? y + h_ : y, dx = i & 1 ? -1.0f : 1.0f, dy = i & 2 ? -1.0f : 1.0f;
                Thorn(cx, cy, dx * len, 0, t, kSteel, 0.9f);
                Thorn(cx, cy, 0, dy * len * 0.6f, t, kSteel, 0.9f);
                Thorn(cx + dx * 4 * s_k, cy + dy * 4 * s_k, -dx * 22 * s_k, -dy * 22 * s_k, t, kSteel, 0.9f);
            }
        }
    };



    // ---- Lettering: Windows' own for labels and values; carved small capitals for names ----
    inline Gdiplus::Font& Font(float px, bool title)
    {
        static std::map<std::pair<int, bool>, std::unique_ptr<Gdiplus::Font>> cache;
        auto& f = cache[{ int(px * 4), title }];
        for (const wchar_t* name : { title ? L"Palatino Linotype" : L"Segoe UI", title ? L"Georgia" : L"Segoe UI", L"Arial" })
            if (!f)
            {
                Gdiplus::FontFamily family(name);
                if (family.IsAvailable())
                    f = std::make_unique<Gdiplus::Font>(&family, px, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            }
        if (!f)
            f = std::make_unique<Gdiplus::Font>(Gdiplus::FontFamily::GenericSansSerif(), px, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        return *f;
    }
    inline Gdiplus::StringFormat& Format()
    {
        static std::unique_ptr<Gdiplus::StringFormat> f;
        if (!f)
        {
            f.reset(Gdiplus::StringFormat::GenericTypographic()->Clone());
            f->SetFormatFlags(f->GetFormatFlags() | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
        }
        return *f;
    }
    struct Style { float size; bool title; float gap; };   // units; gap: between letters
    inline float Width(const std::wstring& text, const Style& s)
    {
        static Canvas c(1, 1);
        Gdiplus::RectF box;
        float w = 0;
        if (s.gap <= 0)
        {
            c.g->MeasureString(text.c_str(), INT(text.size()), &Font(s.size * s_k, s.title), Gdiplus::PointF(0, 0), &Format(), &box);
            return box.Width;
        }
        for (wchar_t ch : text)
        {
            c.g->MeasureString(&ch, 1, &Font(s.size * s_k, s.title), Gdiplus::PointF(0, 0), &Format(), &box);
            w += box.Width + s.gap * s_k;
        }
        return w;
    }
    // y is the middle of the capitals; smaller if it is wider than `room` (0: no limit). Returns the width.
    inline float Text(Canvas& c, Style s, float x, float y, float room, const Gdiplus::Brush& brush, const std::wstring& text, UINT align = TA_LEFT)
    {
        float w = Width(text, s);
        while (room > 0 && w > room && s.size > 15)
            s.size -= 1, s.gap *= 0.95f, w = Width(text, s);
        Gdiplus::Font& font = Font(s.size * s_k, s.title);
        Gdiplus::FontFamily family;
        font.GetFamily(&family);
        const float px = s.size * s_k, ascent = px * family.GetCellAscent(0) / std::max<float>(1, family.GetEmHeight(0));
        const float top = std::round(y + px * 0.355f) - ascent;   // on a whole pixel: crisp feet
        x = align == TA_CENTER ? x - w / 2 : align == TA_RIGHT ? x - w : x;
        if (s.gap <= 0)
            c.g->DrawString(text.c_str(), INT(text.size()), &font, Gdiplus::PointF(x, top), &Format(), &brush);
        else
            for (wchar_t ch : text)
            {
                Gdiplus::RectF box;
                c.g->DrawString(&ch, 1, &font, Gdiplus::PointF(x, top), &Format(), &brush);
                c.g->MeasureString(&ch, 1, &font, Gdiplus::PointF(0, 0), &Format(), &box);
                x += box.Width + s.gap * s_k;
            }
        return w;
    }
    inline float Text(Canvas& c, Style s, float x, float y, float room, COLORREF col, const std::wstring& text, UINT align = TA_LEFT, float a = 1)
    {
        Gdiplus::SolidBrush brush(C(col, a));
        return Text(c, s, x, y, room, brush, text, align);
    }
    inline std::wstring Upper(std::wstring s)
    {
        for (auto& c : s)
            c = wchar_t(towupper(c));
        return s;
    }

    inline const Gdiplus::FontFamily& NameFamily()
    {
        static const Gdiplus::FontFamily palatino(L"Palatino Linotype"), georgia(L"Georgia");
        return palatino.IsAvailable() ? palatino : georgia.IsAvailable() ? georgia : *Gdiplus::FontFamily::GenericSerif();
    }

    // Names in small capitals, as the game's own title is cut: a large capital, then smaller
    // ones. y is the middle of the capitals; units as Text (px = size * s_k).
    inline float Carved(Canvas& c, float size, float x, float y, COLORREF fill, const std::wstring& text, UINT align = TA_LEFT,
                        COLORREF glow = CLR_INVALID, float gap = 0.06f)
    {
        const float px = size * s_k;
        const std::wstring caps = Upper(text);
        const Gdiplus::FontFamily& family = NameFamily();
        // The letters as shapes, their feet on y = 0: the same on every machine's fonts.
        auto letter = [&](wchar_t ch, float em, Gdiplus::GraphicsPath& path) {
            Gdiplus::RectF box;
            Gdiplus::GraphicsPath foot;
            foot.AddString(L"H", 1, &family, Gdiplus::FontStyleRegular, em, Gdiplus::PointF(0, 0), &Format());
            foot.GetBounds(&box);
            path.AddString(&ch, 1, &family, Gdiplus::FontStyleRegular, em, Gdiplus::PointF(0, -(box.Y + box.Height)), &Format());
            c.g->MeasureString(&ch, 1, &Font(em, true), Gdiplus::PointF(0, 0), &Format(), &box);
            return box.Width;
        };
        Gdiplus::GraphicsPath all;
        float w = 0;
        for (size_t i = 0; i < caps.size(); i++)
        {
            Gdiplus::GraphicsPath one;
            const float wide = letter(caps[i], i == 0 || caps[i - 1] == L' ' ? px : px * 0.8f, one);
            Gdiplus::Matrix move(1, 0, 0, 1, w, 0);
            one.Transform(&move);
            all.AddPath(&one, FALSE);
            w += wide + px * (caps[i] == L' ' ? gap + 0.1f : gap);
        }
        w -= px * gap;
        Gdiplus::Matrix move(1, 0, 0, 1, align == TA_CENTER ? x - w / 2 : align == TA_RIGHT ? x - w : x, std::round(y + px * 0.32f));
        all.Transform(&move);
        if (glow != CLR_INVALID)
            for (float wide : { 0.30f, 0.20f, 0.12f })
            {
                Gdiplus::Pen pen(C(glow, 0.14f), px * wide);
                pen.SetLineJoin(Gdiplus::LineJoinRound);
                c.g->DrawPath(&pen, &all);
            }
        Gdiplus::Matrix down(1, 0, 0, 1, 0, std::max(1.0f, px * 0.03f)), up(1, 0, 0, 1, 0, -std::max(1.0f, px * 0.03f));
        all.Transform(&down);
        Gdiplus::SolidBrush shadow(C(RGB(0, 0, 0), 0.7f));
        c.g->FillPath(&shadow, &all);
        all.Transform(&up);
        Gdiplus::SolidBrush brush(C(fill));
        c.g->FillPath(&brush, &all);
        return w;
    }

    // ---- The page behind it all ----
    constexpr float kArtW = 1920, kArtH = 1080;   // the picture fills the page
    constexpr float kPanelX = 738, kPanelY = 404, kRowW = 1110, kRowH = 54;
    // Where a row's value starts and how wide it is; how long a slider is.
    constexpr float kValueX = 480, kValueW = 622, kSliderW = 480;

    inline std::unique_ptr<Canvas> s_page, s_wall;   // without / with the open section
    // The sections: the game's list down the left, the chosen one glowing.
    constexpr float kListW = 640, kListY = 398, kListPitch = 80;
    // The help line: over the top of the panel (as the F1 menu).
    constexpr float kHelpX = 900, kHelpY = 318, kHelpW = 980, kHelpH = 56;
    inline float ItemY(int i, int count) { (void)count; return kListY + (float(i) + 0.5f) * kListPitch; }

    // art: the project's picture (kArtW x kArtH units), or null.
    inline void PaintPage(HBITMAP art, const std::wstring& version)
    {
        s_page = std::make_unique<Canvas>(K(1920), K(1080));
        s_wall = std::make_unique<Canvas>(K(1920), K(1080));
        Canvas& c = *s_page;
        const float k = s_k, W = float(c.w), H = float(c.h);
        c.Shade(0, 0, W, H, RGB(34, 36, 42), 1, kBlack, 1);
        DIBSECTION d{};
        if (art && c.bits && GetObjectW(art, sizeof(d), &d) && d.dsBm.bmBits && d.dsBm.bmBitsPixel == 32)
        {
            c.Finish();
            const uint8_t* from = static_cast<const uint8_t*>(d.dsBm.bmBits);
            for (int y = 0; y < std::min<int>(d.dsBm.bmHeight, c.h); y++)
                for (int x = 0; x < std::min<int>(d.dsBm.bmWidth, c.w); x++)
                {
                    const uint8_t* p = from + size_t(y) * d.dsBm.bmWidthBytes + size_t(x) * 4;
                    c.Blend(x, y, RGB(p[2], p[1], p[0]), 1);
                }
        }
        // Darker towards the foot and the left, where the menu is.
        c.Shade(0, 0, W, 400 * k, kBlack, 0.12f, kBlack, 0.72f);
        c.Rect(0, 400 * k, W, H - 400 * k, kBlack, 0.72f);
        c.Fade(0, 0, 1000 * k, H, kBlack, 0.82f, kBlack, 0);
        // The line the sections hang on, and the options' panel.
        c.Shade(30 * k, 232 * k, std::max(1.0f, 2 * k), 660 * k, kSteel, 0.7f, kSteel, 0);
        c.Frame((kPanelX - 30) * k, (kPanelY - 8) * k, (1890 - kPanelX + 30) * k, (948 - kPanelY + 8) * k, 0.66f);
        Text(c, { 21, false, 0 }, 1892 * k, 24 * k, 0, kSteel, version, TA_RIGHT);
        c.Finish();
    }

    // The page with its section open: the emblem and the section's name.
    inline void PaintSection(const std::wstring& name, int index, int count)
    {
        (void)index;
        (void)count;
        if (!s_page || !s_wall)
            return;
        Canvas& c = *s_wall;
        c.Copy(*s_page, 0, 0);
        const float k = s_k;
        c.Emblem(112 * k, 122 * k, 54 * k, kSteel, kEmber);
        Carved(c, 84, 206 * k, 108 * k, kBone, name, TA_LEFT, kEmber);
        Carved(c, 24, 210 * k, 176 * k, kEmberHi, L"Recompiled for PC", TA_LEFT, CLR_INVALID, 0.3f);
        c.Thorn(30 * k, 232 * k, 860 * k, 0, 6 * k, kSteel, 0.85f);
        c.Diamond(31 * k, 232 * k, 9 * k, 15 * k, kEmber);
        c.Finish();
    }

    // ---- Rows ----
    struct RowData
    {
        Kind kind = Kind::Button;
        std::wstring button, help, suffix;
        std::vector<std::wstring> items;
        int value = 0, lo = 0, hi = 100;
        bool on = false;   // a tab: its section is the open one
        bool dragging = false;
    };
    inline RowData* Data(HWND h) { return reinterpret_cast<RowData*>(GetWindowLongPtrW(h, GWLP_USERDATA)); }

    inline HWND s_lit = nullptr, s_help = nullptr;   // the chosen row; where its help goes
    inline std::wstring s_sectionHelp;

    inline void Light(HWND row)
    {
        if (row == s_lit)
            return;
        HWND before = s_lit;
        s_lit = row;
        for (HWND h : { before, row })
            if (h && IsWindow(h))
                InvalidateRect(h, nullptr, FALSE);
        RowData* d = row ? Data(row) : nullptr;
        if (s_help)
            SetWindowTextW(s_help, d && !d->help.empty() ? d->help.c_str() : s_sectionHelp.c_str());
    }

    inline std::wstring TextOf(HWND h)
    {
        std::wstring s(size_t(GetWindowTextLengthW(h)) + 1, L'\0');
        s.resize(size_t(GetWindowTextW(h, s.data(), int(s.size()))));
        return s;
    }

    inline void PaintRow(HWND hwnd, Canvas& c)
    {
        RowData& d = *Data(hwnd);
        RECT r;
        GetWindowRect(hwnd, &r);
        MapWindowPoints(nullptr, GetParent(hwnd), reinterpret_cast<POINT*>(&r), 2);
        if (s_wall)
            c.Copy(*s_wall, r.left, r.top);
        const bool enabled = IsWindowEnabled(hwnd), lit = hwnd == s_lit && enabled;
        const float k = s_k, u = std::max(1.0f, 2 * k), w = float(c.w), h = float(c.h), mid = h / 2;
        const std::wstring text = TextOf(hwnd);

        if (d.kind == Kind::Help)
        {
            // White on black that fades in from the left; one line, or two smaller ones.
            c.Fade(0, 0, w, h, kBlack, 0, kBlack, 0.8f);
            c.Rect(w - 6 * k, h * 0.2f, 6 * k, h * 0.6f, kEmber);
            const float room = w - 90 * k;
            if (Style s{ 26, false, 0 }; Width(text, s) <= room)
                Text(c, s, w - 30 * k, mid, 0, kBone, text, TA_RIGHT);
            else
            {
                s.size = 20;
                size_t cut = text.rfind(L' ', text.size() / 2 + 8);
                cut = cut == std::wstring::npos ? text.size() : cut;
                Text(c, s, w - 30 * k, mid - 11 * k, room, kBone, text.substr(0, cut), TA_RIGHT);
                Text(c, s, w - 30 * k, mid + 11 * k, room, kBone, text.substr(std::min(cut + 1, text.size())), TA_RIGHT);
            }
            return;
        }
        if (d.kind == Kind::Note)
        {
            Text(c, { 23, false, 0 }, 0, mid, w, kBone, text);
            return;
        }
        if (d.kind == Kind::Tab)
        {
            if (d.on || lit)
                c.Ember(31 * k, h * 0.1f, w - 31 * k, h * 0.8f, d.on ? 1 : 0.4f);
            // A knot on the line the sections hang on.
            c.Diamond(31 * k, mid, 8 * k, 14 * k, d.on ? kEmberHi : kCoal);
            c.Diamond(31 * k, mid, 8 * k, 14 * k, d.on ? kWhite : kSteel, 1, std::max(1.0f, 2 * k));
            Carved(c, 42, 72 * k, mid, d.on || lit ? kWhite : kSteel, text);
            return;
        }
        if (d.kind == Kind::Foot || d.kind == Kind::Play)
        {
            const bool play = d.kind == Kind::Play;
            c.Plate(u, u, w - 2 * u, h - 2 * u, (play && enabled) || lit, enabled);
            Carved(c, play ? 50.0f : 27.0f, w / 2, mid, !enabled ? kOff : play || lit ? kWhite : kBone, text, TA_CENTER, play && lit ? kEmberHi : CLR_INVALID);
            return;
        }

        // An option: the label, a hairline, the value; the chosen one glows.
        const float vx = kValueX * k, vw = kValueW * k;
        if (lit)
            c.Ember(4 * k, h * 0.08f, w - 8 * k, h * 0.84f);
        else
            c.Rule(26 * k, h - 2, w - 40 * k, kSteel, 0.32f);
        const float y = mid - k;
        Text(c, { 28, false, 0 }, 28 * k, y, (kValueX - 40) * k, !enabled ? kOff : lit ? kWhite : kBone, text);
        const COLORREF ink = lit ? kWhite : kBone;
        const Style plain{ 27, false, 0 };
        if (d.kind == Kind::Slider)
        {
            const float full = kSliderW * k, x = vx + full * float(d.value - d.lo) / float(std::max(1, d.hi - d.lo)), t = 6 * k;
            c.Rect(vx, y - t / 2, full, t, kSteelDim, 0.7f);
            if (x > vx + 1)
                c.Fade(vx, y - t / 2, x - vx, t, kEmberDeep, 1, lit ? kEmberHi : kEmber, 1);
            c.Diamond(x, y, 10 * k, 19 * k, lit ? kWhite : kBone);
            c.Diamond(x, y, 4 * k, 9 * k, kEmber);
            Text(c, plain, vx + vw - 34 * k, y, 0, ink, std::to_wstring(d.value) + d.suffix, TA_RIGHT);
            return;
        }
        if (d.kind == Kind::Button)
        {
            const float bw = std::max(150.0f * k, Width(d.button, { 25, true, 4 }) + 70 * k), bh = 42 * k;
            c.Plate(vx, y - bh / 2, bw, bh, lit, enabled);
            Carved(c, 25, vx + bw / 2, y, !enabled ? kOff : lit ? kWhite : kBone, d.button, TA_CENTER);
            return;
        }
        const bool check = d.kind == Kind::Check, off = check && !d.value;
        const std::wstring value = check ? (d.value ? L"On" : L"Off") : d.value >= 0 && size_t(d.value) < d.items.size() ? d.items[size_t(d.value)] : L"";
        Text(c, plain, vx + vw / 2, y, vw - 100 * k, off ? (lit ? RGB(236, 190, 182) : kAsh) : ink, value, TA_CENTER);
        if (check)   // a coal before On / Off: glowing or cold
        {
            const float cx = vx + vw / 2 - 54 * k;
            if (!off)
                for (int i = 3; i > 0; i--)
                    c.Diamond(cx, y, (8 + i * 4) * k, (13 + i * 4) * k, kEmberHi, 0.14f);
            c.Diamond(cx, y, 8 * k, 13 * k, off ? kCoal : kEmberHi);
            c.Diamond(cx, y, 8 * k, 13 * k, off ? kAsh : kWhite, 1, std::max(1.0f, 1.5f * k));
        }
        for (int side : { -1, 1 })
            c.Chevron(vx + (side < 0 ? 22 * k : vw - 44 * k), y, 12 * k, side, lit ? kWhite : kEmber);
    }

    // ---- The list that opens from a row (an owner-drawn menu) ----
    struct MenuItem { int id; std::wstring text; bool current; };   // id 0: a line
    inline std::vector<MenuItem> s_menuItems;
    inline int PickFrom(HWND owner, const std::vector<MenuItem>& items, POINT at, UINT align)
    {
        s_menuItems = items;
        HMENU menu = CreatePopupMenu();
        MENUINFO mi{ sizeof(mi) };
        mi.fMask = MIM_BACKGROUND;
        mi.hbrBack = theme::Brush(kCoal);
        SetMenuInfo(menu, &mi);
        for (size_t i = 0; i < s_menuItems.size(); i++)
            AppendMenuW(menu, MF_OWNERDRAW | (s_menuItems[i].id ? 0 : MF_DISABLED), UINT_PTR(s_menuItems[i].id), LPCWSTR(i));
        const int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_TOPALIGN | align, at.x, at.y, 0, owner, nullptr);
        DestroyMenu(menu);
        return pick;
    }
    inline POINT BelowValue(HWND row)
    {
        RECT r;
        GetWindowRect(row, &r);
        return { r.left + K(kValueX) + (Data(row)->kind == Kind::Button ? 0 : K(kValueW) / 2), r.bottom - K(4) };
    }
    // For the window's WM_MEASUREITEM / WM_DRAWITEM.
    inline bool MenuMessage(UINT msg, LPARAM lp)
    {
        if (msg == WM_MEASUREITEM)
        {
            auto& m = *reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (m.CtlType != ODT_MENU || m.itemData >= s_menuItems.size())
                return false;
            m.itemWidth = UINT(std::max(int(Width(s_menuItems[m.itemData].text, { 27, false, 0 })) + K(30), K(300)));
            m.itemHeight = UINT(s_menuItems[m.itemData].id ? K(48) : K(14));
            return true;
        }
        if (msg == WM_DRAWITEM)
        {
            auto& d = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (d.CtlType != ODT_MENU || d.itemData >= s_menuItems.size())
                return false;
            const MenuItem& item = s_menuItems[d.itemData];
            const int w = d.rcItem.right - d.rcItem.left, h = d.rcItem.bottom - d.rcItem.top;
            Canvas c(w, h);
            RECT all{ 0, 0, w, h };
            FillRect(c.dc, &all, theme::Brush(kCoal));
            const bool hot = item.id && (d.itemState & ODS_SELECTED);
            if (!item.id)
                c.Line(float(K(16)), h * 0.5f, float(w - K(16)), h * 0.5f, 1, kSteel, 0.5f);
            else
            {
                if (hot)
                {
                    c.Ember(0, 0, float(w), float(h));
                }
                Text(c, { 27, false, 0 }, float(K(22)), h * 0.5f, float(w - K(30)), hot ? kWhite : item.current ? kEmberHi : kBone, item.text);
            }
            c.Finish();
            BitBlt(d.hDC, d.rcItem.left, d.rcItem.top, w, h, c.dc, 0, 0, SRCCOPY);
            return true;
        }
        return false;
    }

    inline void Clicked(HWND h) { SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(h), BN_CLICKED), LPARAM(h)); }

    // A list's choice changed (as a combo box tells its window).
    inline void Chosen(HWND h) { SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(h), CBN_SELCHANGE), LPARAM(h)); }

    inline void Change(HWND h, int by)
    {
        RowData& d = *Data(h);
        if (d.kind == Kind::Check)
            d.value = !d.value;
        else if (d.kind == Kind::List && !d.items.empty())
            d.value = (d.value + by + int(d.items.size())) % int(d.items.size());
        else if (d.kind == Kind::Slider)
            d.value = std::clamp(d.value + by * std::max(1, (d.hi - d.lo) / 100), d.lo, d.hi);
        InvalidateRect(h, nullptr, FALSE);
        if (d.kind == Kind::List)
            Chosen(h);
    }
    inline void Press(HWND h)
    {
        RowData& d = *Data(h);
        if (d.kind == Kind::Check)
            Change(h, 1);
        else if (d.kind == Kind::List)
        {
            std::vector<MenuItem> items;
            for (size_t i = 0; i < d.items.size(); i++)
                items.push_back({ int(i) + 1, d.items[i], int(i) == d.value });
            if (int pick = PickFrom(GetParent(h), items, BelowValue(h), TPM_CENTERALIGN))
            {
                d.value = pick - 1;
                Chosen(h);
            }
            InvalidateRect(h, nullptr, FALSE);
        }
        else if (d.kind != Kind::Slider)
            Clicked(h);
    }

    // Between the ring and the options.
    inline void FocusRing(HWND from)
    {
        for (HWND h = GetWindow(GetParent(from), GW_CHILD); h; h = GetWindow(h, GW_HWNDNEXT))
            if (RowData* d = Data(h); d && d->kind == Kind::Tab && d->on)
                SetFocus(h);
    }
    inline void FocusOptions(HWND from)
    {
        for (HWND h = GetWindow(GetParent(from), GW_CHILD); h; h = GetWindow(h, GW_HWNDNEXT))
            if (RowData* d = Data(h); d && d->kind != Kind::Tab && IsWindowVisible(h))
            {
                SetFocus(h);
                return;
            }
    }

    inline LRESULT CALLBACK RowProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        RowData* d = Data(h);
        if (!d)
            return DefWindowProcW(h, msg, wp, lp);
        const bool still = d->kind == Kind::Help || d->kind == Kind::Note;
        auto drag = [&](int x) {
            const float w = float(K(kSliderW)), t = std::clamp((x - K(kValueX)) / w, 0.0f, 1.0f);
            d->value = d->lo + int(std::lround(t * float(d->hi - d->lo)));
            InvalidateRect(h, nullptr, FALSE);
        };
        switch (msg)
        {
        case WM_NCDESTROY:
            if (s_lit == h) s_lit = nullptr;
            if (s_help == h) s_help = nullptr;
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            delete d;
            break;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT r;
            GetClientRect(h, &r);
            Canvas c(r.right, r.bottom);
            PaintRow(h, c);
            c.Finish();
            BitBlt(dc, 0, 0, r.right, r.bottom, c.dc, 0, 0, SRCCOPY);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_SETTEXT:
        case WM_ENABLE:
            InvalidateRect(h, nullptr, FALSE);
            break;
        case WM_NCHITTEST: return still ? HTTRANSPARENT : HTCLIENT;
        case WM_GETDLGCODE:
        {
            LRESULT code = DLGC_WANTARROWS;
            if (lp && reinterpret_cast<MSG*>(lp)->message == WM_KEYDOWN && wp == VK_RETURN)
                code |= DLGC_WANTMESSAGE;
            return code;
        }
        case WM_SETFOCUS:
            Light(h);
            return 0;
        case WM_MOUSEMOVE:
        {
            // Only when the mouse really moved: a list closing over a row must not choose it.
            static POINT last{ -1, -1 };
            POINT now;
            GetCursorPos(&now);
            if (now.x != last.x || now.y != last.y)
                Light(h);
            last = now;
            if (d->dragging)
                drag(GET_X_LPARAM(lp));
            return 0;
        }
        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONDOWN:
        {
            SetFocus(h);
            const int x = GET_X_LPARAM(lp), left = K(kValueX), w = K(kValueW);
            if (d->kind == Kind::Slider)
            {
                if (x >= left - K(16) && x <= left + K(kSliderW) + K(16))
                {
                    d->dragging = true;
                    SetCapture(h);
                    drag(x);
                }
            }
            else if (d->kind == Kind::List && x < left + K(45) && x > left - K(20))
                Change(h, -1);
            else if (d->kind == Kind::List && x > left + w - K(45))
                Change(h, 1);
            else
                Press(h);
            return 0;
        }
        case WM_LBUTTONUP:
            if (d->dragging)
                ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            d->dragging = false;
            return 0;
        case WM_KEYDOWN:
            switch (wp)
            {
            case VK_LEFT:
            case VK_RIGHT:
                if (d->kind == Kind::Tab)
                {
                    if (wp == VK_RIGHT)
                        FocusOptions(h);
                }
                else if (d->kind == Kind::Foot || d->kind == Kind::Play)
                    SetFocus(GetNextDlgTabItem(GetParent(h), h, wp == VK_LEFT));
                else if (d->kind != Kind::Button)
                    Change(h, wp == VK_LEFT ? -1 : 1);
                else if (wp == VK_LEFT)
                    FocusRing(h);
                return 0;
            case VK_UP:
            case VK_DOWN:
            {
                HWND next = GetNextDlgTabItem(GetParent(h), h, wp == VK_UP);
                RowData* n = next ? Data(next) : nullptr;
                if (d->kind == Kind::Tab)   // along the ring, showing each section
                {
                    if (n && n->kind == Kind::Tab)
                    {
                        SetFocus(next);
                        Clicked(next);
                    }
                }
                else if (n && n->kind == Kind::Tab)   // up from the first option
                    FocusRing(h);
                else if (n)
                    SetFocus(next);
                return 0;
            }
            case VK_RETURN:
            case VK_SPACE:
                if (d->kind == Kind::Tab)
                    FocusOptions(h);
                else
                    Press(h);
                return 0;
            }
            break;
        // What the rows stand for.
        case CB_ADDSTRING:
            d->items.push_back(reinterpret_cast<const wchar_t*>(lp));
            return LRESULT(d->items.size()) - 1;
        case CB_GETCURSEL:
        case BM_GETCHECK:
        case TBM_GETPOS: return d->value;
        case CB_SETCURSEL:
        case BM_SETCHECK:
            d->value = int(wp);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case TBM_SETRANGE:
            d->lo = short(LOWORD(lp)), d->hi = short(HIWORD(lp));
            return 0;
        case TBM_SETPOS:
            d->value = std::clamp(int(lp), d->lo, d->hi);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    inline void Register(HINSTANCE instance)
    {
        static ULONG_PTR token;
        Gdiplus::GdiplusStartupInput input;
        Gdiplus::GdiplusStartup(&token, &input, nullptr);
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = RowProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
    }

    // x, y, w, h: units of the 1920 x 1080 layout.
    inline HWND Make(HWND parent, Kind kind, int id, const wchar_t* text, float x, float y, float w, float h, const wchar_t* help = L"")
    {
        const bool still = kind == Kind::Help || kind == Kind::Note;
        HWND c = CreateWindowExW(0, kClass, text, WS_CHILD | WS_VISIBLE | (still ? 0 : WS_TABSTOP), K(x), K(y), K(x + w) - K(x), K(y + h) - K(y), parent,
                                 reinterpret_cast<HMENU>(intptr_t(id)), GetModuleHandleW(nullptr), nullptr);
        auto* d = new RowData;
        d->kind = kind;
        d->help = help;
        SetWindowLongPtrW(c, GWLP_USERDATA, LONG_PTR(d));
        if (kind == Kind::Help)
            s_help = c;
        return c;
    }
}
