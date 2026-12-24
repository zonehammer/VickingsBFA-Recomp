// The launcher's window, in the same style as the F1 menu in the game (xenia_bridge.cpp,
// DrawSettings), after Viking: Battle for Asgard's own Options screen: a band of brushed
// silver with the open section's name on a blue plate between two gems, the sections down the
// left, the options in a dark see-through panel with a knot at each corner, over the project's
// picture.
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
    // The colours of the game's menus, as the F1 menu's: dark glass, silver and the title plate's blue.
    constexpr COLORREF kBlack = RGB(8, 7, 6), kCoal = RGB(22, 19, 15), kSilver = RGB(196, 204, 210), kSilverDim = RGB(112, 118, 124),
                       kBone = RGB(236, 236, 230), kOff = RGB(112, 114, 114), kWhite = RGB(255, 255, 255), kIce = RGB(168, 214, 232),
                       kGlow = RGB(150, 172, 170), kKnot = RGB(150, 154, 152);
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
        // Behind the chosen item: a pale band that dies away at both ends, a fine line on each edge.
        void Lit(float x, float y, float w_, float h_, float a = 1)
        {
            const float in = w_ * 0.2f, t = std::max(1.0f, 2 * s_k);
            auto band = [&](float y0, float tall, COLORREF c, float strong) {
                Fade(x, y0, in, tall, c, 0, c, strong);
                Rect(x + in, y0, w_ - in * 2, tall, c, strong);
                Fade(x + w_ - in, y0, in, tall, c, strong, c, 0);
            };
            band(y, h_, kGlow, 0.27f * a);
            band(y, t, kIce, 0.62f * a);
            band(y + h_ - t, t, kIce, 0.62f * a);
        }
        // A knot of three loops, one line going over and under itself.
        void Knot(float x, float y, float r, float turn, COLORREF col = kKnot)
        {
            constexpr int n = 60;
            Gdiplus::PointF p[n];
            const float k = r / 2.9f, ct = std::cos(turn), st = std::sin(turn);
            for (int i = 0; i < n; i++)
            {
                const float t = i * 2 * kPi / n, px = (std::sin(t) + 2 * std::sin(2 * t)) * k, py = (std::cos(t) - 2 * std::cos(2 * t)) * k;
                p[i] = Gdiplus::PointF(x + px * ct - py * st, y + px * st + py * ct);
            }
            const float w_ = std::max(1.0f, r * 0.17f);
            Gdiplus::Pen dark(C(kBlack), w_ * 2.4f), light(C(col), w_);
            g->DrawPolygon(&dark, p, n);
            g->DrawPolygon(&light, p, n);
            for (int cross = 0; cross < 3; cross++)   // the strands that pass over
            {
                g->DrawLines(&dark, p + 1 + cross * 20, 9);
                g->DrawLines(&light, p + cross * 20, 11);
            }
        }
        // A curved blade: thick in its middle, a point at each end.
        void Blade(Gdiplus::PointF a, Gdiplus::PointF b, Gdiplus::PointF c, Gdiplus::PointF d, float width, COLORREF dark, COLORREF light, float alpha = 1)
        {
            constexpr int n = 24;
            for (int pass = 0; pass < 2; pass++)
            {
                Gdiplus::PointF p[(n + 1) * 2];
                for (int i = 0; i <= n; i++)
                {
                    const float t = float(i) / n, q = 1 - t;
                    const float px = q * q * q * a.X + 3 * q * q * t * b.X + 3 * q * t * t * c.X + t * t * t * d.X,
                                py = q * q * q * a.Y + 3 * q * q * t * b.Y + 3 * q * t * t * c.Y + t * t * t * d.Y;
                    const float dx = q * q * (b.X - a.X) + 2 * q * t * (c.X - b.X) + t * t * (d.X - c.X),
                                dy = q * q * (b.Y - a.Y) + 2 * q * t * (c.Y - b.Y) + t * t * (d.Y - c.Y);
                    const float len = std::max(0.001f, std::sqrt(dx * dx + dy * dy)),
                                half = width * (pass ? 0.55f : 1.0f) * 0.5f * std::max(0.0f, std::sin(kPi * std::pow(t, 0.7f)));
                    p[i] = Gdiplus::PointF(px - dy / len * half, py + dx / len * half);
                    p[(n + 1) * 2 - 1 - i] = Gdiplus::PointF(px + dy / len * half, py - dx / len * half);
                }
                Gdiplus::SolidBrush brush(C(pass ? light : dark, alpha));
                g->FillPolygon(&brush, p, (n + 1) * 2, Gdiplus::FillModeWinding);
            }
        }
        // The horned knot beside a gem, reaching out in direction dir.
        void Horns(float x, float y, float r, float dir)
        {
            auto at = [&](float ax, float ay) { return Gdiplus::PointF(x + dir * ax * r, y + ay * r); };
            const COLORREF dark = RGB(22, 25, 30), light = RGB(120, 128, 136), light2 = RGB(168, 176, 184);
            Blade(at(0.8f, -0.35f), at(2.0f, -1.25f), at(3.2f, 0.9f), at(5.4f, 0.50f), r * 0.62f, dark, light);
            Blade(at(0.8f, 0.45f), at(2.0f, 1.25f), at(3.0f, -1.0f), at(4.5f, -0.25f), r * 0.58f, dark, light2);
            Blade(at(1.6f, -0.75f), at(2.8f, -0.95f), at(3.7f, -0.1f), at(3.9f, 0.85f), r * 0.50f, dark, light);
            Blade(at(1.5f, 0.80f), at(2.4f, 0.85f), at(3.1f, 0.0f), at(3.6f, -0.95f), r * 0.46f, dark, light2);
        }
        // A blue stone in a silver ring.
        void Gem(float x, float y, float r)
        {
            Disc(x, y + r * 0.1f, r * 1.10f, kBlack, 0.6f);
            Disc(x, y, r * 1.04f, RGB(26, 28, 32));
            for (int i = 0; i < 40; i++)   // the ring, lit from above
            {
                const int v = int(74 + 166 * (0.5f - 0.5f * std::sin((i + 0.5f) * kPi / 20)));
                Arc(x, y, r * 0.86f, r * 0.24f, RGB(v, v + 3, v + 6), 1, i / 20.0f, (i + 1.2f) / 20.0f);
            }
            for (int i = 0; i < 12; i++)   // the stone, lighter towards its lower right
            {
                const float t = i / 11.0f;
                Disc(x + r * 0.16f * t, y + r * 0.18f * t, r * 0.74f * (1 - 0.72f * t), RGB(int(8 + 26 * t), int(28 + 66 * t), int(40 + 72 * t)));
            }
            Blade({ x - r * 0.52f, y - r * 0.02f }, { x - r * 0.45f, y - r * 0.55f }, { x + r * 0.05f, y - r * 0.62f }, { x + r * 0.34f, y - r * 0.42f },
                  r * 0.20f, RGB(170, 214, 226), RGB(220, 244, 250), 0.4f);
        }
        // Repeatable noise, 0 to 1.
        static float Noise(int n)
        {
            uint32_t v = uint32_t(n) * 0x9E3779B1u;
            v = (v ^ (v >> 15)) * 0x85EBCA6Bu;
            return float((v ^ (v >> 13)) & 0xFFFF) / 65535.0f;
        }
        // The band across the top: light on silver, a frieze of knots, brushed silver, a blue
        // edge. Returns where the middle of a title goes.
        float Band(float h_)
        {
            const float W = float(w), u = std::max(1.0f, std::floor(2 * s_k)), a = std::floor(h_ * 0.30f), b = std::floor(h_ * 0.48f), e = std::floor(h_ - u * 3);
            Shade(0, 0, W, a, RGB(246, 250, 252), 1, RGB(150, 166, 180), 1);
            Fade(0, 0, W * 0.09f, a, RGB(74, 92, 110), 0.75f, RGB(74, 92, 110), 0);
            Fade(W * 0.78f, 0, W * 0.22f, a, RGB(74, 92, 110), 0, RGB(74, 92, 110), 0.75f);
            Rect(0, a, W, b - a, RGB(30, 35, 42));
            const float mid = (a + b) * 0.5f, half = (b - a) * 0.30f, cell = half * 2.6f, line = std::max(1.0f, half * 0.42f);
            {
                Gdiplus::Pen over(C(RGB(150, 160, 170)), line), under(C(RGB(104, 114, 124)), line);
                for (float x = 0; x < W + cell; x += cell)
                {
                    g->DrawBezier(&over, x, mid - half, x + cell * 0.6f, mid - half, x + cell * 0.4f, mid + half, x + cell, mid + half);
                    g->DrawBezier(&under, x, mid + half, x + cell * 0.5f, mid + half, x + cell * 0.2f, mid, x + cell * 0.36f, mid - half * 0.1f);
                }
            }
            for (float y : { a, b })
                Rect(0, y - u, W, u * 2, RGB(62, 96, 122));
            Shade(0, b + u, W, e - b - u, RGB(196, 202, 206), 1, RGB(138, 144, 150), 1);
            for (int i = 0; i < 60; i++)
            {
                const float len = W * (0.10f + 0.35f * Noise(i * 4 + 2));
                Rect((Noise(i * 4) * 1.3f - 0.3f) * W, std::floor(b + u + Noise(i * 4 + 1) * (e - b - u * 2)), len, 1, i & 1 ? kWhite : RGB(30, 36, 44), 0.12f);
            }
            Rect(0, e, W, u, RGB(40, 86, 116));
            Rect(0, e + u, W, u, RGB(226, 240, 246));
            Rect(0, e + u * 2, W, h_ - e - u * 2, RGB(18, 32, 44));
            Shade(0, h_, W, 26 * s_k, kBlack, 0.6f, kBlack, 0);
            return (b + e) * 0.5f;
        }
        // The blue plate on the band, between its gems.
        void TitlePlate(float x, float y, float halfW, float half)
        {
            const float u = std::max(1.0f, 2 * s_k);
            for (float side : { -1.0f, 1.0f })
                Horns(x + side * halfW, y, half * 1.18f, side);
            Shade(x - halfW, y - half, halfW * 2, half, RGB(10, 52, 82), 1, RGB(20, 84, 122), 1);
            Shade(x - halfW, y, halfW * 2, half, RGB(20, 84, 122), 1, RGB(12, 62, 94), 1);
            for (int i = 0; i < 500; i++)   // cloth-like grain
                Rect(x - halfW + Noise(i * 3 + 9000) * halfW * 1.98f, y - half + Noise(i * 3 + 9001) * (half * 2 - 2), 1 + 3 * Noise(i * 3 + 9002), 1.5f,
                     i & 1 ? RGB(96, 176, 214) : RGB(0, 14, 28), i & 1 ? 0.16f : 0.25f);
            Rect(x - halfW, y - half, halfW * 2, u, RGB(8, 24, 38));
            Rect(x - halfW, y + half - u, halfW * 2, u, RGB(150, 204, 226));
            for (float side : { -1.0f, 1.0f })
                Gem(x + side * halfW, y, half * 1.18f);
        }
        // A button: a blue plate in a silver edge, lighter when chosen.
        void Plate(float x, float y, float w_, float h_, bool hot, bool enabled = true)
        {
            const float a = enabled ? 1.0f : 0.45f;
            hot = hot && enabled;
            const COLORREF edge = hot ? RGB(30, 116, 160) : RGB(12, 44, 66), core = hot ? RGB(56, 152, 194) : RGB(20, 68, 98);
            Shade(x, y, w_, h_ / 2, edge, a, core, a);
            Shade(x, y + h_ / 2, w_, h_ / 2, core, a, edge, a);
            Gdiplus::Pen pen(C(hot ? kWhite : RGB(150, 162, 170), a), std::max(1.0f, 1.6f * s_k));
            g->DrawRectangle(&pen, x, y, w_, h_);
        }
        // Dark glass in two thin lines, a knot at each corner (or, for a bar, at each end).
        void Frame(float x, float y, float w_, float h_, float dark, bool bar = false)
        {
            const float u = std::max(1.0f, 2 * s_k), in = 9 * s_k, r = 17 * s_k;
            Shade(x, y, w_, h_ / 2, kBlack, dark, RGB(20, 17, 13), dark);
            Shade(x, y + h_ / 2, w_, h_ / 2, RGB(20, 17, 13), dark, kBlack, dark);
            Gdiplus::Pen outer(C(RGB(0, 0, 0), 0.9f), u * 2), inner(C(RGB(150, 156, 154), 0.35f), u);
            g->DrawRectangle(&outer, x, y, w_, h_);
            g->DrawRectangle(&inner, x + in, y + in, w_ - in * 2, h_ - in * 2);
            if (bar)
            {
                Knot(x + in / 2, y + h_ / 2, r, -kPi / 2);
                Knot(x + w_ - in / 2, y + h_ / 2, r, kPi / 2);
                return;
            }
            for (int i = 0; i < 4; i++)
                Knot(i & 1 ? x + w_ - in / 2 : x + in / 2, i & 2 ? y + h_ - in / 2 : y + in / 2, r, (i & 1 ? kPi / 4 : -kPi / 4) * (i & 2 ? 3 : 1));
        }
    };

    // ---- Lettering: soft humanist letters, as the game's menus have. Candara's own figures
    // hang below the line, so figures are Calibri's ----
    inline Gdiplus::Font& Font(float px, bool figures)
    {
        static std::map<std::pair<int, bool>, std::unique_ptr<Gdiplus::Font>> cache;
        auto& f = cache[{ int(px * 4), figures }];
        for (const wchar_t* name : { figures ? L"Calibri" : L"Candara", L"Segoe UI", L"Arial" })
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
    // The text in runs of figures and of anything else.
    inline std::vector<std::pair<std::wstring, bool>> Runs(const std::wstring& text)
    {
        std::vector<std::pair<std::wstring, bool>> runs;
        for (wchar_t ch : text)
        {
            const bool figure = ch >= L'0' && ch <= L'9';
            if (runs.empty() || runs.back().second != figure)
                runs.push_back({ L"", figure });
            runs.back().first += ch;
        }
        return runs;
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
    struct Style { float size; };   // units
    inline float Width(const std::wstring& text, const Style& s)
    {
        static Canvas c(1, 1);
        float w = 0;
        for (auto& [run, figures] : Runs(text))
        {
            Gdiplus::RectF box;
            c.g->MeasureString(run.c_str(), INT(run.size()), &Font(s.size * s_k, figures), Gdiplus::PointF(0, 0), &Format(), &box);
            w += box.Width;
        }
        return w;
    }
    // y is the middle of the capitals; smaller if it is wider than `room` (0: no limit). Returns the width.
    inline float Text(Canvas& c, Style s, float x, float y, float room, const Gdiplus::Brush& brush, const std::wstring& text, UINT align = TA_LEFT)
    {
        float w = Width(text, s);
        while (room > 0 && w > room && s.size > 15)
            s.size -= 1, w = Width(text, s);
        x = align == TA_CENTER ? x - w / 2 : align == TA_RIGHT ? x - w : x;
        const float px = s.size * s_k, foot = std::round(y + px * 0.32f);   // on a whole pixel: crisp feet
        for (auto& [run, figures] : Runs(text))
        {
            Gdiplus::Font& font = Font(px, figures);
            Gdiplus::FontFamily family;
            font.GetFamily(&family);
            const float ascent = px * family.GetCellAscent(0) / std::max<float>(1, family.GetEmHeight(0));
            Gdiplus::RectF box;
            c.g->DrawString(run.c_str(), INT(run.size()), &font, Gdiplus::PointF(x, foot - ascent), &Format(), &brush);
            c.g->MeasureString(run.c_str(), INT(run.size()), &font, Gdiplus::PointF(0, 0), &Format(), &box);
            x += box.Width;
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

    // Titles, in capitals over a dark edge.
    inline float Carved(Canvas& c, float size, float x, float y, COLORREF fill, const std::wstring& text, UINT align = TA_LEFT, float room = 0)
    {
        const std::wstring caps = Upper(text);
        const float drop = std::max(1.0f, size * s_k * 0.045f);
        if (fill != kBlack)   // (dark letters on the silver have no shadow)
            for (int i = 0; i < 4; i++)
                Text(c, { size }, x + (i & 1 ? drop : -drop * 0.5f), y + (i & 2 ? drop : -drop * 0.5f), room, kBlack, caps, align, 0.5f);
        return Text(c, { size }, x, y, room, fill, caps, align);
    }

    // ---- The page behind it all ----
    constexpr float kBandH = 178, kArtW = 1920, kArtH = 1080 - kBandH;   // the picture fills the page under the band
    constexpr float kPanelX = 738, kPanelY = 404, kRowW = 1110, kRowH = 53;
    // Where a row's value starts and how wide it is; how long a slider is.
    constexpr float kValueX = 480, kValueW = 622, kSliderX = kValueX + 40, kSliderW = 440;

    inline std::unique_ptr<Canvas> s_page, s_wall;   // without / with the open section
    // The sections: a list down the left, the chosen one lit.
    constexpr float kListW = 640, kListY = 398, kListPitch = 80;
    // The help line: over the top of the panel (as the F1 menu).
    constexpr float kHelpX = 708, kHelpY = 326, kHelpW = 1182, kHelpH = 52;
    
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
            const int top = K(kBandH);
            for (int y = 0; y < std::min<int>(d.dsBm.bmHeight, c.h - top); y++)
                for (int x = 0; x < std::min<int>(d.dsBm.bmWidth, c.w); x++)
                {
                    const uint8_t* p = from + size_t(y) * d.dsBm.bmWidthBytes + size_t(x) * 4;
                    c.Blend(x, y + top, RGB(p[2], p[1], p[0]), 1);
                }
        }
        // Darker towards the foot and the left, where the menu is.
        c.Shade(0, 0, W, 400 * k, kBlack, 0, kBlack, 0.50f);
        c.Rect(0, 400 * k, W, H - 400 * k, kBlack, 0.50f);
        c.Fade(0, 0, 900 * k, H, kBlack, 0.62f, kBlack, 0);
        c.Frame((kPanelX - 30) * k, (kPanelY - 14) * k, (1890 - kPanelX + 30) * k, (948 - kPanelY + 14) * k, 0.60f);
        c.Frame(30 * k, 962 * k, 1860 * k, 104 * k, 0.66f, true);
        const float y = c.Band(kBandH * k);
        Carved(c, 27, 34 * k, y - 15 * k, kBlack, L"Viking: Battle for Asgard");
        Text(c, { 24 }, 34 * k, y + 17 * k, 0, kBlack, L"Recompiled for PC");
        Text(c, { 26 }, 1886 * k, y, 0, kBlack, version, TA_RIGHT);
        c.Finish();
    }

    // The page with its section open: the section's name on the plate.
    inline void PaintSection(const std::wstring& name, int index, int count)
    {
        (void)index;
        (void)count;
        if (!s_page || !s_wall)
            return;
        Canvas& c = *s_wall;
        c.Copy(*s_page, 0, 0);
        const float k = s_k, e = kBandH - 6, y = (kBandH * 0.48f + e) * 0.5f * k;
        c.TitlePlate(960 * k, y, 290 * k, 36 * k);
        Carved(c, 58, 960 * k, y, kWhite, name, TA_CENTER, 480 * k);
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
            // Centred over the panel; one line, or two smaller ones.
            c.Fade(0, 0, w / 2, h, kBlack, 0, kBlack, 0.62f);
            c.Fade(w / 2, 0, w / 2, h, kBlack, 0.62f, kBlack, 0);
            const float room = w - 60 * k;
            if (Style s{ 28 }; Width(text, s) <= room)
                Text(c, s, w / 2, mid, 0, kWhite, text, TA_CENTER);
            else
            {
                s.size = 23;
                size_t cut = text.rfind(L' ', text.size() / 2 + 8);
                cut = cut == std::wstring::npos ? text.size() : cut;
                Text(c, s, w / 2, mid - 12 * k, room, kWhite, text.substr(0, cut), TA_CENTER);
                Text(c, s, w / 2, mid + 12 * k, room, kWhite, text.substr(std::min(cut + 1, text.size())), TA_CENTER);
            }
            return;
        }
        if (d.kind == Kind::Note)
        {
            Text(c, { 25 }, 0, mid, w, kBone, text);
            return;
        }
        if (d.kind == Kind::Tab)
        {
            if (d.on || lit)
                c.Lit(30 * k, h * 0.12f, w - 30 * k, h * 0.76f, d.on ? 1 : 0.45f);
            Carved(c, 41, (w + 30 * k) / 2, mid, d.on || lit ? kWhite : kBone, text, TA_CENTER, w - 80 * k);
            return;
        }
        if (d.kind == Kind::Foot || d.kind == Kind::Play)
        {
            const bool play = d.kind == Kind::Play;
            c.Plate(u, u, w - 2 * u, h - 2 * u, lit, enabled);
            if (play)
                Carved(c, 50, w / 2, mid, enabled ? kWhite : kOff, text, TA_CENTER);
            else
                Text(c, { 28 }, w / 2, mid, w - 30 * k, !enabled ? kOff : lit ? kWhite : kBone, text, TA_CENTER);
            return;
        }

        // An option: its name up to the middle, the value after it; the chosen one is lit.
        const float vx = kValueX * k, vw = kValueW * k;
        if (lit)
            c.Lit(4 * k, h * 0.07f, w - 8 * k, h * 0.86f);
        const float y = mid - k;
        const Style name{ 32 }, plain{ 30 };
        Text(c, name, vx - 26 * k, y, (kValueX - 60) * k, !enabled ? kOff : lit ? kWhite : kBone, text, TA_RIGHT);
        const COLORREF ink = lit ? kWhite : kBone;
        if (d.kind == Kind::Slider)
        {
            // The game's volume bar: white silver in a thin case, a knot at either end.
            const float sx = kSliderX * k, full = kSliderW * k, x = sx + full * float(d.value - d.lo) / float(std::max(1, d.hi - d.lo)), t = std::round(8 * k), n = std::max(1.0f, 1.6f * k);
            c.Rect(sx - n * 3, y - t - n * 3, full + n * 6, t * 2 + n * 6, RGB(6, 10, 14));
            {
                Gdiplus::Pen pen(C(lit ? kIce : RGB(128, 156, 170)), n);
                c.g->DrawRectangle(&pen, sx - n * 1.5f, y - t - n * 1.5f, full + n * 3, t * 2 + n * 3);
            }
            c.Shade(sx, y - t, full, t * 2, RGB(20, 24, 28), 1, RGB(44, 50, 56), 1);
            if (x > sx + 1)
                c.Shade(sx, y - t, x - sx, t * 2, RGB(246, 246, 244), 1, RGB(190, 194, 198), 1);
            for (int side : { -1, 1 })
                c.Knot((side < 0 ? sx : sx + full) + side * 15 * k, y, 13 * k, side * kPi / 2, lit ? kWhite : kSilver);
            Text(c, plain, vx + vw - 14 * k, y, 0, ink, std::to_wstring(d.value) + d.suffix, TA_RIGHT);
            return;
        }
        if (d.kind == Kind::Button)
        {
            const float bw = std::max(150.0f * k, Width(d.button, plain) + 60 * k), bh = 42 * k;
            c.Plate(vx + 40 * k, y - bh / 2, bw, bh, lit, enabled);
            Text(c, { 28 }, vx + 40 * k + bw / 2, y, 0, !enabled ? kOff : lit ? kWhite : kBone, d.button, TA_CENTER);
            return;
        }
        const bool check = d.kind == Kind::Check;
        const std::wstring value = check ? (d.value ? L"On" : L"Off") : d.value >= 0 && size_t(d.value) < d.items.size() ? d.items[size_t(d.value)] : L"";
        const float vt = vx + 40 * k, wide = Text(c, plain, vt, y, vw - 100 * k, ink, value);
        if (lit)   // the arrows; On and Off have one, on the side the value can move to
        {
            if (!check || d.value)
                c.Chevron(vx + 16 * k, y, 12 * k, -1, kIce);
            if (!check || !d.value)
                c.Chevron(check ? vt + wide + 24 * k : vx + vw - 34 * k, y, 12 * k, 1, kIce);
        }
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
        return { r.left + K(kValueX + 40), r.bottom - K(4) };
    }
    // For the window's WM_MEASUREITEM / WM_DRAWITEM.
    inline bool MenuMessage(UINT msg, LPARAM lp)
    {
        if (msg == WM_MEASUREITEM)
        {
            auto& m = *reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (m.CtlType != ODT_MENU || m.itemData >= s_menuItems.size())
                return false;
            m.itemWidth = UINT(std::max(int(Width(s_menuItems[m.itemData].text, { 29 })) + K(30), K(300)));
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
                c.Line(float(K(16)), h * 0.5f, float(w - K(16)), h * 0.5f, 1, kSilverDim, 0.5f);
            else
            {
                if (hot)
                {
                    c.Lit(0, 0, float(w), float(h));
                }
                Text(c, { 29 }, float(K(22)), h * 0.5f, float(w - K(30)), hot ? kWhite : item.current ? kIce : kBone, item.text);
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
            if (int pick = PickFrom(GetParent(h), items, BelowValue(h), TPM_LEFTALIGN))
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
            const float w = float(K(kSliderW)), t = std::clamp((x - K(kSliderX)) / w, 0.0f, 1.0f);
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
                if (x >= K(kSliderX - 16) && x <= K(kSliderX + kSliderW + 16))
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
