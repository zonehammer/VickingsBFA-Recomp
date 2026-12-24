// Viking: Battle for Asgard's button icons, redrawn for a PlayStation controller or the keyboard
// and mouse. Plain functions with no runtime dependencies (prompts.cpp calls them, and they can
// be tried on the disc's textures without the game).
//
// The icons are in five kinds of texture, the same in every language and level:
//   the font pages      512x512 4444, in 30 (or, for 4:3 screens, 38) pixel cells: all text
//   two HUD sheets      512x512 DXT5: small A B X Y orbs; LB and RB on silver arrows
//   the orb sheet       256x256 DXT3: large A B X Y orbs, for the button games
//   in the world        64x64 DXT3: an orb or a speech bubble with a letter
//   the bubble sheet    128x128 DXT3: a small bubble with an A
// They are recognised by a hash of their blocks (untiled, byte-swapped). The whole texture is
// enlarged as the GPU would show it, then each icon is taken out and the new one drawn there,
// so everything else stays the game's own. With Xbox prompts nothing is redrawn.
#pragma once
#include "prompt_art.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

namespace vbfa::icons
{
    using prompt_art::Label;
    using prompt_art::Rgba;
    using prompt_art::Seg;

    enum class Style { Xbox, PlayStation, Keyboard };
    enum class Sym { A, B, X, Y, LB, RB, LT, RT, LStick, RStick, Start, Back, DDown, DUp, DLeft, DRight, DPad };
    enum class Look { Glass, Font, World, Crossed, Bubble, SmallBubble, Arrow };

    struct Icon
    {
        Sym sym;
        Look look;
        float x0, y0, x1, y1;   // the Xbox icon's box, in the texture's pixels
    };
    struct Sheet
    {
        const char* name;
        uint64_t hash;
        uint32_t format, w, h, scale;
        std::vector<Icon> icons;
        float stretch = 1;   // how much wider than it looks everything is drawn
    };

    // What a pad button is on the keyboard / mouse ("A", "LB", "DPAD_UP", "MOVE", "LOOK");
    // false when nothing is bound to it.
    using Keys = std::function<bool(const char*, Label&)>;

    inline const std::vector<Sheet>& Sheets()
    {
        static const std::vector<Sheet> sheets = [] {
            std::vector<Sheet> s;
            // The font's cells, in order.
            const Sym order[] = { Sym::A, Sym::X, Sym::Y, Sym::B, Sym::LB, Sym::LT, Sym::RB, Sym::RT, Sym::LStick, Sym::RStick,
                                  Sym::Start, Sym::Back, Sym::A, Sym::B, Sym::DDown, Sym::DUp, Sym::DLeft, Sym::DRight, Sym::DPad };
            Sheet wide{ "font", 0x3A55481C16C91C52ull, 15, 512, 512, 4, {} }, narrow{ "font (4:3)", 0x7322D354914713A3ull, 15, 512, 512, 4, {}, 1.32f };
            for (int i = 0; i < 19; i++)
            {
                const int a = 16 + i, b = 16 + i;   // the 17th cell of each page is the first icon
                const float x = float(a % 17) * 30, y = float(a / 17) * 30;
                wide.icons.push_back({ order[i], Look::Font, x + 0.5f, y + 0.5f, x + 28.5f, y + 28.5f });
                const float nx = float(b % 13) * 38, ny = float(b / 13) * 38;
                narrow.icons.push_back({ order[i], Look::Font, nx + 1, ny + 0.5f, nx + 37, ny + 28.5f });
            }
            s.push_back(wide);
            s.push_back(narrow);
            s.push_back({ "HUD orbs", 0xA52F4F7666D42C0Eull, 20, 512, 512, 4,
                          { { Sym::A, Look::Glass, 138, 76, 172, 110 }, { Sym::B, Look::Glass, 175, 75, 209, 109 },
                            { Sym::X, Look::Glass, 212, 75, 246, 109 }, { Sym::Y, Look::Glass, 249, 75, 283, 109 } } });
            s.push_back({ "HUD arrows", 0xE555FAFF6A782E4Aull, 20, 512, 512, 4,
                          { { Sym::LB, Look::Arrow, 386.3f, 344.7f, 409.5f, 357.6f }, { Sym::RB, Look::Arrow, 464.5f, 344.7f, 488.8f, 357.6f } } });
            s.push_back({ "large orbs", 0x52E670384DFB90D4ull, 19, 256, 256, 4,
                          { { Sym::A, Look::Glass, 2, 2, 101, 101 }, { Sym::B, Look::Glass, 103, 2, 202, 101 },
                            { Sym::Y, Look::Glass, 2, 104, 101, 203 }, { Sym::X, Look::Glass, 103, 102, 202, 201 } } });
            auto world = [&](const char* name, uint64_t hash, Sym sym, Look look) { s.push_back({ name, hash, 19, 64, 64, 4, { { sym, look, 0, 0, 64, 64 } } }); };
            world("orb A", 0xD17CCA76B58D20F9ull, Sym::A, Look::World);
            world("orb B", 0x693A11AB2D93093Bull, Sym::B, Look::World);
            world("orb X", 0x45800536A14EEAA3ull, Sym::X, Look::World);
            world("orb Y", 0x4704DE1913F80595ull, Sym::Y, Look::World);
            world("orb Y crossed out", 0x144D237F1253F03Eull, Sym::Y, Look::Crossed);
            world("bubble A", 0xC0C9B985CBFFD0BAull, Sym::A, Look::Bubble);
            world("bubble B", 0x6FB9712B321D2DFDull, Sym::B, Look::Bubble);
            world("bubble X", 0x457F0BEA151FB182ull, Sym::X, Look::Bubble);
            world("bubble Y", 0x6176F3BAA465D6CEull, Sym::Y, Look::Bubble);
            s.push_back({ "small bubble", 0xB72EEF7ACEF71795ull, 19, 128, 128, 4, { { Sym::A, Look::SmallBubble, 41, 8, 76, 43 } } });
            return s;
        }();
        return sheets;
    }
    inline const Sheet* Find(uint32_t format, uint32_t w, uint32_t h, uint64_t hash)
    {
        for (auto& s : Sheets())
            if (s.hash == hash && s.format == format && s.w == w && s.h == h)
                return &s;
        return nullptr;
    }
    inline bool SizeOfASheet(uint32_t format, uint32_t w, uint32_t h)
    {
        for (auto& s : Sheets())
            if (s.format == format && s.w == w && s.h == h)
                return true;
        return false;
    }

    // DXT3: DXT5's colours, with the alpha written out (4 bits a pixel).
    inline void DecodeDxt3(const uint8_t* src, int w, int h, Rgba* out)
    {
        prompt_art::DecodeDxt5(src, w, h, out);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                const uint8_t* block = src + (size_t(y / 4) * (w / 4) + x / 4) * 16;
                out[size_t(y) * w + x].a = uint8_t((block[(y & 3) * 2 + (x & 3) / 2] >> ((x & 1) * 4) & 15) * 17);
            }
    }

    struct Canvas
    {
        int w = 0, h = 0;
        float s = 1;   // canvas pixels per texture pixel
        std::vector<uint8_t> px;
    };

    // The guest texture as the GPU's own filter would enlarge it. sharp: texel by texel. The
    // game draws its text that way, and its letters touch: smoothed, each would show a line
    // of the next one.
    inline Canvas Enlarge(const std::vector<Rgba>& src, int w, int h, int scale, bool sharp)
    {
        Canvas c{ w * scale, h * scale, float(scale), {} };
        c.px.resize(size_t(c.w) * c.h * 4);
        if (sharp)
        {
            for (int y = 0; y < c.h; y++)
                for (int x = 0; x < c.w; x++)
                {
                    const Rgba& p = src[size_t(y / scale) * w + x / scale];
                    uint8_t* o = &c.px[(size_t(y) * c.w + x) * 4];
                    o[0] = p.r, o[1] = p.g, o[2] = p.b, o[3] = p.a;
                }
            return c;
        }
        for (int y = 0; y < c.h; y++)
        {
            const float fy = (y + 0.5f) / scale - 0.5f;
            const int y0 = int(std::floor(fy));
            const float ty = fy - y0;
            const Rgba *up = &src[size_t(std::clamp(y0, 0, h - 1)) * w], *down = &src[size_t(std::clamp(y0 + 1, 0, h - 1)) * w];
            for (int x = 0; x < c.w; x++)
            {
                const float fx = (x + 0.5f) / scale - 0.5f;
                const int x0 = int(std::floor(fx)), l = std::clamp(x0, 0, w - 1), r = std::clamp(x0 + 1, 0, w - 1);
                const float tx = fx - x0;
                auto mix = [&](uint8_t a, uint8_t b, uint8_t d, uint8_t e) {
                    return uint8_t((a * (1 - tx) + b * tx) * (1 - ty) + (d * (1 - tx) + e * tx) * ty + 0.5f);
                };
                uint8_t* o = &c.px[(size_t(y) * c.w + x) * 4];
                o[0] = mix(up[l].r, up[r].r, down[l].r, down[r].r);
                o[1] = mix(up[l].g, up[r].g, down[l].g, down[r].g);
                o[2] = mix(up[l].b, up[r].b, down[l].b, down[r].b);
                o[3] = mix(up[l].a, up[r].a, down[l].a, down[r].a);
            }
        }
        return c;
    }

    // ---- Drawing: a function gives the colour at a point; its unit is 1/32 of the icon's
    // half height, (0, 0) its middle ----
    struct Ink
    {
        float r = 0, g = 0, b = 0, a = 0;
        void Over(float r_, float g_, float b_, float a_)
        {
            const float oa = a_ + a * (1 - a_);
            if (oa <= 0)
                return;
            r = (r_ * a_ + r * a * (1 - a_)) / oa;
            g = (g_ * a_ + g * a * (1 - a_)) / oa;
            b = (b_ * a_ + b * a * (1 - a_)) / oa;
            a = oa;
        }
        void Cut() { a = 0; }
    };
    template <typename F>
    void Paint(Canvas& c, const Icon& icon, float stretch, F&& shade)
    {
        const float cx = (icon.x0 + icon.x1) / 2 * c.s, cy = (icon.y0 + icon.y1) / 2 * c.s, unit = (icon.y1 - icon.y0) / 2 * c.s / 32, ux = unit * stretch;
        for (int y = std::max(0, int(icon.y0 * c.s)); y < std::min(c.h, int(std::ceil(icon.y1 * c.s))); y++)
            for (int x = std::max(0, int(icon.x0 * c.s)); x < std::min(c.w, int(std::ceil(icon.x1 * c.s))); x++)
            {
                float sum[4] = {};
                for (int j = 0; j < 3; j++)
                    for (int i = 0; i < 3; i++)
                    {
                        const Ink p = shade((x + (i + 0.5f) / 3 - cx) / ux, (y + (j + 0.5f) / 3 - cy) / unit);
                        const float a = std::clamp(p.a, 0.0f, 1.0f);
                        sum[0] += p.r * a, sum[1] += p.g * a, sum[2] += p.b * a, sum[3] += a;
                    }
                if (sum[3] <= 0)
                    continue;
                uint8_t* d = &c.px[(size_t(y) * c.w + x) * 4];
                const float a = sum[3] / 9, da = d[3] / 255.0f, oa = a + da * (1 - a);
                for (int k = 0; k < 3; k++)
                    d[k] = uint8_t(std::clamp((sum[k] / 9 + d[k] * da * (1 - a)) / oa + 0.5f, 0.0f, 255.0f));
                d[3] = uint8_t(std::min(255.0f, oa * 255 + 0.5f));
            }
    }
    // edge: how far outside its box the old icon's soft edge reaches, in texture pixels.
    inline void Clear(Canvas& c, const Icon& box, float edge = 0)
    {
        const Icon icon{ box.sym, box.look, box.x0 - edge, box.y0 - edge, box.x1 + edge, box.y1 + edge };
        for (int y = std::max(0, int(icon.y0 * c.s)); y < std::min(c.h, int(std::ceil(icon.y1 * c.s))); y++)
            for (int x = std::max(0, int(icon.x0 * c.s)); x < std::min(c.w, int(std::ceil(icon.x1 * c.s))); x++)
                std::fill_n(&c.px[(size_t(y) * c.w + x) * 4], 4, uint8_t(0));
    }

    // Distance to a box with rounded corners (negative inside); left and right top corners
    // have their own radius.
    inline float BoxDist(float x, float y, float x0, float y0, float x1, float y1, float r, float tl = -1, float tr = -1)
    {
        const float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        if (y < cy && x < cx && tl >= 0) r = tl;
        if (y < cy && x >= cx && tr >= 0) r = tr;
        const float qx = std::fabs(x - cx) - (x1 - x0) / 2 + r, qy = std::fabs(y - cy) - (y1 - y0) / 2 + r;
        const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
    }

    // A shape made of strokes, filled boxes and a ring.
    struct Mark
    {
        std::vector<Seg> segs;
        std::vector<prompt_art::Box> fills;
        float width = 6, ring = 0;
        float Dist(float x, float y) const
        {
            float d = 1e9f;
            for (auto& s : segs)
                d = std::min(d, prompt_art::SegDist(x, y, s) - width / 2);
            for (auto& f : fills)
                d = std::min(d, BoxDist(x, y, f.x0, f.y0, f.x1, f.y1, 0));
            if (ring > 0)
                d = std::min(d, std::fabs(std::sqrt(x * x + y * y) - ring) - width / 2);
            return d;
        }
    };
    inline int Face(Sym s) { return s == Sym::A ? 0 : s == Sym::B ? 1 : s == Sym::X ? 2 : 3; }
    inline Mark Shape(Sym sym, float size)   // cross, circle, square, triangle
    {
        Mark m;
        m.width = size * 0.30f;
        const float k = size * 0.72f;
        switch (Face(sym))
        {
        case 0: m.segs = { { -k, -k, k, k }, { -k, k, k, -k } }; break;
        case 1: m.ring = size * 0.84f; break;
        case 2: m.segs = { { -k, -k, k, -k }, { k, -k, k, k }, { k, k, -k, k }, { -k, k, -k, -k } }; break;
        default:
            m.segs = { { 0, -size * 0.92f, size * 0.90f, size * 0.62f }, { size * 0.90f, size * 0.62f, -size * 0.90f, size * 0.62f }, { -size * 0.90f, size * 0.62f, 0, -size * 0.92f } };
        }
        return m;
    }
    inline Mark Words(const Label& label, float w, float h, float cx = 0, float cy = 0)
    {
        Mark m;
        prompt_art::LabelStrokes(label, cx, cy, w, h, m.segs, m.fills, m.width);
        return m;
    }
    inline Mark Words(const char* text, float w, float h, float cx = 0, float cy = 0)
    {
        Label l;
        l.text = text;
        return Words(l, w, h, cx, cy);
    }

    // PlayStation's colours, on Viking's glass: blue, red, pink, green.
    inline const float* Tint(Sym sym)
    {
        static const float k[4][3] = { { 44, 92, 206 }, { 200, 30, 34 }, { 204, 74, 156 }, { 24, 150, 112 } };
        return k[Face(sym)];
    }

    // ---- A PlayStation controller's own buttons: dark, a little domed, with a thin sign in its
    // colour. A pale rim keeps them visible on the game's dark plates. ----
    inline const float* SignColour(Sym sym)   // cross, circle, square, triangle
    {
        static const float k[4][3] = { { 124, 178, 240 }, { 246, 92, 98 }, { 236, 142, 200 }, { 64, 218, 164 } };
        return k[Face(sym)];
    }
    inline Mark Sign(Sym sym, float size)
    {
        Mark m = Shape(sym, size);
        m.width = size * 0.235f;
        return m;
    }
    // d: the distance to the button's edge (negative inside). flat: no dome (the wide ones).
    inline Ink DarkButton(float x, float y, float d, float size, const Mark& mark, const float* colour, float rim)
    {
        Ink p;
        if (d > 0)
            return p;
        p.Over(8, 9, 11, 1);
        if (d > -1.0f)
            return p;
        p.Over(176, 181, 190, 1);
        if (d > -1.0f - rim)
            return p;
        const float up = std::clamp(0.5f - y / size * 0.5f, 0.0f, 1.0f), v = 26 + 40 * up * up;
        p.Over(v, v + 1, v + 5, 1);
        if (mark.Dist(x, y - 1.6f) < 0.4f)
            p.Over(0, 0, 0, 0.55f);
        if (mark.Dist(x, y) < 0)
            p.Over(colour[0], colour[1], colour[2], 1);
        return p;
    }
    inline Ink FaceButton(float x, float y, const Mark& mark, Sym sym, float rim = 1.8f)
    {
        return DarkButton(x, y, std::sqrt(x * x + y * y) - 31.4f, 31.4f, mark, SignColour(sym), rim);
    }

    // A glass orb with its sign raised in it, as the game's own.
    inline Ink Glass(float x, float y, const Mark& mark, const float* tint)
    {
        Ink p;
        const float d = std::sqrt(x * x + y * y), r = 30.0f;
        if (d > r + 1.6f)
            return p;
        p.Over(18, 18, 20, 1);
        if (d > r)
            return p;
        const float low = std::clamp((y + x * 0.35f) / r * 0.5f + 0.5f, 0.0f, 1.0f), t = d / r;
        const float v = 0.66f + 0.50f * low - 0.30f * t * t * t * (1 - low);
        p.Over(tint[0] * v, tint[1] * v, tint[2] * v, 1);
        // The sign: dark below it, pale and see-through itself.
        if (mark.Dist(x - 1.8f, y - 2.0f) < 0.8f)
            p.Over(tint[0] * 0.30f, tint[1] * 0.30f, tint[2] * 0.30f, 0.75f);
        if (mark.Dist(x, y) < 0)
            p.Over(255, 255, 255, 0.80f - 0.18f * (y / r));
        // The shine over it all.
        const float ex = x / (r * 0.76f), ey = (y + r * 0.50f) / (r * 0.40f), e = ex * ex + ey * ey;
        if (e < 1)
            p.Over(255, 255, 255, 0.34f * (1 - e) + 0.10f);
        return p;
    }

    // A white key (or mouse) with its name cut out of it, as the game's LB and RT. dark: the
    // name in black and an edge round it all, for the ones out in the world.
    inline Ink Cap(float x, float y, const Label& label, const Mark& mark, bool dark)
    {
        Ink p;
        if (label.kind == Label::Kind::Mouse)
        {
            const float body = BoxDist(x, y, -19, -29, 19, 29, 18), lines = std::min(BoxDist(x, y, -19, -4.0f, 19, -1.0f, 0), y < -4 ? std::fabs(x) - 1.5f : 1e9f);
            if (dark && body < 2.6f)
                p.Over(0, 0, 0, 1);
            if (body > 0)
                return p;
            const bool button = y < -4 && ((label.mouseButton == 0 && x < 0) || (label.mouseButton == 1 && x > 0));
            const bool wheel = BoxDist(x, y, -4, -22, 4, -9, 4) < 0;
            if (button || (wheel && label.mouseButton == 2))
                p.Over(40, 150, 214, 1);
            else
                p.Over(255, 255, 255, 1);
            if (lines < 0 && !(wheel && label.mouseButton == 2))
                dark ? p.Over(0, 0, 0, 1) : p.Cut();
            return p;
        }
        const float half = label.text.size() > 1 ? 30.5f : 26.0f, tall = label.text.size() > 2 ? 21.0f : 26.0f;
        const float body = BoxDist(x, y, -half, -tall, half, tall, 8);
        if (dark && body < 1.4f)
            p.Over(0, 0, 0, 1);
        if (body > 0)
            return p;
        const float v = dark ? 255 - 34 * std::clamp((y + tall) / (2 * tall), 0.0f, 1.0f) : 255.0f;
        p.Over(v, v, v, 1);
        if (mark.Dist(x, y) < 0)
            dark ? p.Over(0, 0, 0, 1) : p.Cut();
        return p;
    }
    inline Mark CapWords(const Label& label)
    {
        if (label.kind == Label::Kind::Mouse)
            return {};
        Mark m = Words(label, label.text.size() > 1 ? 58.0f : 50.0f, label.text.size() > 1 ? 46.0f : 50.0f);
        m.width *= label.text.size() > 2 ? 1.12f : 0.95f;
        return m;
    }

    // An orb out in the world: bold and plain, white on its colour in a black edge.
    inline Ink Orb(float x, float y, const Mark& mark, const float* tint)
    {
        Ink p;
        const float d = std::sqrt(x * x + y * y);
        if (d > 31.4f)
            return p;
        p.Over(0, 0, 0, 1);
        if (d > 28.6f)
            return p;
        const float gx = x + 8, gy = y + 14, t = std::clamp(std::sqrt(gx * gx + gy * gy) / 42, 0.0f, 1.0f), v = 1.30f - 0.62f * t;
        p.Over(std::min(255.0f, tint[0] * v), std::min(255.0f, tint[1] * v), std::min(255.0f, tint[2] * v), 1);
        if (mark.Dist(x, y) < 0)
            p.Over(255, 255, 255, 1);
        return p;
    }
    inline float CrossDist(float x, float y)   // the black cross over a button that is not to be pressed
    {
        return std::min(prompt_art::SegDist(x, y, { -20, -20, 20, 20 }), prompt_art::SegDist(x, y, { -20, 20, 20, -20 })) - 3.4f;
    }
    // A speech bubble in a colour.
    inline Ink Bubble(float x, float y, const Mark& mark, const float* tint, bool blackInk)
    {
        auto dist = [&](float grow) {
            const float ex = x / (28.4f + grow), ey = (y + 4.5f) / (17.6f + grow);
            if (ex * ex + ey * ey < 1)
                return true;
            // The tail, down to the left.
            auto side = [&](float ax, float ay, float bx, float by) { return ((bx - ax) * (y - ay) - (by - ay) * (x - ax)) / std::hypot(bx - ax, by - ay); };
            return side(-23, 2, -8, 9) > -grow && side(-8, 9, -27.5f, 22) > -grow && side(-27.5f, 22, -23, 2) > -grow;
        };
        Ink p;
        if (!dist(2.4f))
            return p;
        p.Over(0, 0, 0, 1);
        if (!dist(0))
            return p;
        p.Over(tint[0], tint[1], tint[2], 1);
        if (mark.Dist(x, y + 4.5f) < 0)
            blackInk ? p.Over(0, 0, 0, 1) : p.Over(255, 255, 255, 1);
        return p;
    }

    inline const char* PadName(Sym s)
    {
        static const char* k[] = { "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "MOVE", "LOOK", "START", "BACK", "DPAD_DOWN", "DPAD_UP", "DPAD_LEFT", "DPAD_RIGHT", "DPAD" };
        return k[int(s)];
    }

    // One icon in the wanted style. Left as it is when the style has nothing else for it.
    inline void Draw(Canvas& c, const Icon& icon, Style style, const Keys& keys, float stretch)
    {
        const Sym sym = icon.sym;
        const bool face = sym <= Sym::Y;
        Label label;
        const bool key = style == Style::Keyboard;
        if (key && sym != Sym::DPad && !keys(PadName(sym), label))
            return;
        if (icon.look == Look::Arrow)
        {
            // The letters off the silver: they and a pixel round them take the plate's own
            // colour, the middle one of the brighter half of the box.
            const int x0 = int(icon.x0 * c.s), x1 = int(icon.x1 * c.s), y0 = int(icon.y0 * c.s), y1 = int(icon.y1 * c.s), bw = x1 - x0, bh = y1 - y0;
            auto at = [&](int x, int y) { return &c.px[(size_t(y0 + y) * c.w + x0 + x) * 4]; };
            std::vector<int> light(size_t(bw) * bh);
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++)
                    light[size_t(y) * bw + x] = at(x, y)[0] + at(x, y)[1] + at(x, y)[2];
            std::vector<int> order = light;
            std::nth_element(order.begin(), order.begin() + order.size() * 3 / 4, order.end());
            const int bright = order[order.size() * 3 / 4];
            float plate[3] = {};
            int count = 0;
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++)
                    if (std::abs(light[size_t(y) * bw + x] - bright) < 15)
                        for (int k = 0; k < 3; k++)
                            plate[k] += at(x, y)[k], count += k == 0;
            const int r = int(c.s * 1.5f);
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++)
                {
                    float w = 0;
                    for (int j = std::max(0, y - r); j <= std::min(bh - 1, y + r); j++)
                        for (int i = std::max(0, x - r); i <= std::min(bw - 1, x + r); i++)
                            if (bright - light[size_t(j) * bw + i] > 75)
                                w = std::max(w, 1.6f - 1.6f * std::hypot(float(i - x), float(j - y)) / (r + 1));
                    w = std::min(w, 1.0f);
                    for (int k = 0; k < 3; k++)
                        at(x, y)[k] = uint8_t(at(x, y)[k] * (1 - w) + plate[k] / std::max(count, 1) * w + 0.5f);
                }
            const Mark m = key ? Words(label, 108, 76) : Words(sym == Sym::LB ? "L1" : "R1", 108, 76);
            Paint(c, icon, 1, [&](float x, float y) {
                Ink p;
                if (m.Dist(x - 1.6f, y - 1.8f) < 0)
                    p.Over(240, 244, 246, 0.8f);
                if (m.Dist(x, y) < 0)
                    p.Over(52, 54, 58, 1);
                return p;
            });
            return;
        }
        if (icon.look == Look::Bubble || icon.look == Look::SmallBubble)
        {
            static const float kPaper[3] = { 250, 248, 238 };
            const Mark m = key ? Words(label, label.text.size() > 2 ? 48.0f : 40.0f, 38) : Sign(sym, 12.0f);
            Clear(c, icon);
            Paint(c, icon, 1, [&](float x, float y) { if (key)
                    return Bubble(x, y, m, kPaper, true);
                // A dark bubble with the sign in its colour.
                static const float kDark[3] = { 40, 42, 48 };
                static const float kRim[3] = { 176, 181, 190 };
                Ink p = Bubble(x, y, Mark{ {}, {}, 0, 0 }, kRim, false);
                const Ink in = Bubble(x * 1.07f, (y + 3.0f) * 1.10f - 3.0f, Mark{ {}, {}, 0, 0 }, kDark, false);
                if (in.a > 0 && in.r > 0)
                    p.Over(kDark[0], kDark[1], kDark[2], 1);
                const float* sign = SignColour(sym);
                if (m.Dist(x, y + 4.5f) < 0)
                    p.Over(sign[0], sign[1], sign[2], 1);
                return p;
            });
            return;
        }
        if (key)
        {
            Clear(c, icon, icon.look == Look::Glass ? 1.0f : 0.0f);
            if (sym == Sym::DPad)   // four arrow keys
            {
                Paint(c, icon, stretch, [&](float x, float y) {
                    Ink p;
                    static const float at[4][2] = { { 0, -11 }, { 0, 11 }, { -21, 11 }, { 21, 11 } };
                    static const float to[4][2] = { { 0, -1 }, { 0, 1 }, { -1, 0 }, { 1, 0 } };
                    for (int i = 0; i < 4; i++)
                    {
                        const float dx = x - at[i][0], dy = y - at[i][1];
                        if (BoxDist(dx, dy, -9.5f, -9.5f, 9.5f, 9.5f, 3) > 0)
                            continue;
                        const float along = dx * to[i][0] + dy * to[i][1], side = std::fabs(dx * to[i][1] - dy * to[i][0]);
                        if (!(along > -3.5f && along < 4.5f && side < (4.5f - along) * 0.75f))
                            p.Over(255, 255, 255, 1);
                    }
                    return p;
                });
                return;
            }
            const Mark m = CapWords(label);
            const bool edge = icon.look != Look::Font;
            Paint(c, icon, stretch, [&](float x, float y) {
                Ink p = Cap(x, y, label, m, edge);
                if (icon.look == Look::Crossed && CrossDist(x, y) < 0)
                    p.Over(206, 30, 24, 1);
                return p;
            });
            return;
        }
        if (face)
        {
            Clear(c, icon, icon.look == Look::Glass ? 1.0f : 0.0f);
            const bool world = icon.look == Look::World || icon.look == Look::Crossed;
            const Mark m = Sign(sym, 18.0f);
            Paint(c, icon, world ? 1 : stretch, [&](float x, float y) {
                Ink p = FaceButton(x, y, m, sym, world ? 2.6f : 1.8f);
                if (icon.look == Look::Crossed && CrossDist(x, y) < 0)
                    p.Over(206, 30, 24, 1);
                return p;
            });
            return;
        }
        if (sym == Sym::LB || sym == Sym::RB || sym == Sym::LT || sym == Sym::RT)
        {
            const bool left = sym == Sym::LB || sym == Sym::LT, bumper = sym == Sym::LB || sym == Sym::RB;
            const char* text = sym == Sym::LB ? "L1" : sym == Sym::RB ? "R1" : sym == Sym::LT ? "L2" : "R2";
            const Mark m = bumper ? Words(text, 38, 27, 0, 0) : Words(text, 30, 32, 0, 2);
            Clear(c, icon);
            Paint(c, icon, stretch, [&](float x, float y) {
                Ink p;
                const float d = bumper ? BoxDist(x, y, -30, -19, 30, 19, 5, left ? 20.0f : 7.0f, left ? 7.0f : 20.0f)
                                       : BoxDist(x, y, -23, -28, 23, 28, 5, left ? 22.0f : 14.0f, left ? 14.0f : 22.0f);
                static const float kInk[3] = { 238, 240, 244 };
                p = DarkButton(x, y, d, 26, m, kInk, 1.8f);
                return p;
            });
            return;
        }
        static const float kInk[3] = { 238, 240, 244 };
        Clear(c, icon, 0.5f);
        if (sym == Sym::Start || sym == Sym::Back)   // Options: three lines. Create / Share: three rays
        {
            Mark m;
            m.width = 3.6f;
            if (sym == Sym::Start)
                m.segs = { { -9, -7, 9, -7 }, { -9, 0, 9, 0 }, { -9, 7, 9, 7 } };
            else
                m.segs = { { -12, -3, -7, 8 }, { 0, -8, 0, 8 }, { 12, -3, 7, 8 } };
            Paint(c, icon, stretch, [&](float x, float y) { return DarkButton(x, y, BoxDist(x, y, -27, -17, 27, 17, 17), 20, m, kInk, 1.8f); });
            return;
        }
        if (sym == Sym::LStick || sym == Sym::RStick)   // the stick from above: its rim, the hollow top, L or R
        {
            const Mark m = Words(sym == Sym::LStick ? "L" : "R", 26, 26);
            Paint(c, icon, stretch, [&](float x, float y) {
                const float d = std::sqrt(x * x + y * y);
                Ink p = DarkButton(x, y, d - 31.4f, 31.4f, Mark{ {}, {}, 0, 0 }, kInk, 1.8f);
                if (d < 22.5f)
                    p.Over(112, 116, 126, 1);
                if (d < 21.0f)
                {
                    const float v = 28 + 26 * std::clamp(0.5f + y / 42, 0.0f, 1.0f);
                    p.Over(v, v + 1, v + 4, 1);
                }
                if (m.Dist(x, y) < 0)
                    p.Over(kInk[0], kInk[1], kInk[2], 1);
                return p;
            });
            return;
        }
        // The D-pad: four separate buttons pointing at the middle; the one meant is lit.
        const int lit = sym == Sym::DUp ? 0 : sym == Sym::DRight ? 1 : sym == Sym::DDown ? 2 : sym == Sym::DLeft ? 3 : -1;
        Paint(c, icon, stretch, [&](float x, float y) {
            Ink p;
            for (int i = 0; i < 4; i++)
            {
                // Turned so that this one points up: u across, v outwards from the middle.
                const float u = i == 0 ? x : i == 1 ? y : i == 2 ? -x : -y, v = i == 0 ? -y : i == 1 ? x : i == 2 ? y : -x;
                const float d = std::max(BoxDist(u, v, -10.5f, 3, 10.5f, 31, 3.5f), (std::fabs(u) - (v - 3)) * 0.7071f);
                const Ink one = DarkButton(u, -(v - 17), d, 15, Mark{ {}, {}, 0, 0 }, kInk, 1.8f);
                if (one.a > 0)
                    p = one;
                if (lit == i && d < -2.8f)
                    p.Over(kInk[0], kInk[1], kInk[2], 1);
            }
            return p;
        });
    }

    inline Canvas Redraw(const Sheet& sheet, const std::vector<Rgba>& src, int scale, Style style, const Keys& keys)
    {
        Canvas c = Enlarge(src, int(sheet.w), int(sheet.h), scale, sheet.format == 15);
        if (style != Style::Xbox)
            for (auto& icon : sheet.icons)
                Draw(c, icon, style, keys, sheet.stretch);
        return c;
    }
}
