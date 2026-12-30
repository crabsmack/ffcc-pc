// port/hud/buttonart.cpp: see buttonart.h. Every pixel's colour comes from its distance to the shapes, in a square of side 1.
#include "buttonart.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace ffcc::hud::buttonart {
namespace {

constexpr float kPi = 3.14159265f;

struct V {
    float x, y;
};
struct Rgb {
    float r, g, b;
};
Rgb mix(Rgb a, Rgb b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
float step(float a, float b, float v) {   // 0 at a, 1 at b
    v = std::clamp((v - a) / (b - a), 0.f, 1.f);
    return v * v * (3 - 2 * v);
}

// ---- lettering: strokes in a cell 10 high; M and L as in a path, A cx cy rx ry from to (degrees, 0 right, 90 down) ---------------
struct Letter {
    char c;
    float width;
    const char* path;
};
const Letter kLetters[] = {
    {'A', 8, "M0 10L4 0L8 10M1.4 6.8L6.6 6.8"},
    {'B', 6.6f, "M0 4.7L3.2 4.7A3.4 7.35 3.1 2.65 -90 90L0 10L0 0L3 0A3 2.35 2.7 2.35 -90 90"},
    {'C', 7, "A4 5 4 5 -48 -312"},
    {'D', 7.2f, "M0 0L0 10L2.6 10A2.6 5 4.6 5 90 -90L0 0"},
    {'E', 5.6f, "M5.6 0L0 0L0 10L5.6 10M0 4.8L4.8 4.8"},
    {'F', 5.4f, "M5.4 0L0 0L0 10M0 4.9L4.6 4.9"},
    {'G', 8, "A4 5 4 5 -48 -360L4.6 5"},
    {'H', 7, "M0 0L0 10M7 0L7 10M0 4.8L7 4.8"},
    {'I', 0, "M0 0L0 10"},
    {'J', 4.2f, "M4.2 0L4.2 7.4A2.1 7.4 2.1 2.6 0 155"},
    {'K', 6.4f, "M0 0L0 10M6 0L0 6M2.3 3.9L6.4 10"},
    {'L', 5.2f, "M0 0L0 10L5.2 10"},
    {'M', 8.4f, "M0 10L0 0L4.2 6.5L8.4 0L8.4 10"},
    {'N', 7, "M0 10L0 0L7 10L7 0"},
    {'O', 8.4f, "A4.2 5 4.2 5 0 360"},
    {'P', 6.2f, "M0 10L0 0L3.2 0A3.2 2.9 3 2.9 -90 90L0 5.8"},
    {'Q', 8.6f, "A4.2 5 4.2 5 0 360M5.4 7L8.6 10.4"},
    {'R', 6.6f, "M0 10L0 0L3.2 0A3.2 2.8 3 2.8 -90 90L0 5.6M3.2 5.6L6.6 10"},
    {'S', 6, "A3 2.5 2.6 2.5 -35 -270A3 7.5 2.9 2.5 -90 145"},
    {'T', 7, "M0 0L7 0M3.5 0L3.5 10"},
    {'U', 7, "M0 0L0 6.4A3.5 6.4 3.5 3.6 180 0L7 0"},
    {'V', 7.6f, "M0 0L3.8 10L7.6 0"},
    {'W', 11, "M0 0L2.7 10L5.5 1.5L8.3 10L11 0"},
    {'X', 7, "M0 0L7 10M7 0L0 10"},
    {'Y', 7, "M0 0L3.5 5.2L7 0M3.5 5.2L3.5 10"},
    {'Z', 6.6f, "M0 0L6.6 0L0 10L6.6 10"},
    {'0', 6.4f, "A3.2 5 3.2 5 0 360"},
    {'1', 3, "M0 2.3L3 0L3 10"},
    {'2', 6.2f, "A3 2.9 2.9 2.9 -165 35L0 10L6.2 10"},
    {'3', 6, "M0.3 0L5.6 0L2.7 3.8A2.8 6.9 3.1 3.1 -90 150"},
    {'4', 6.8f, "M4.9 10L4.9 0L0 7L6.8 7"},
    {'5', 6, "M5.6 0L1 0L0.6 4.7A2.9 6.7 3.1 3.3 -135 150"},
    {'6', 6.2f, "A3.1 6.7 3.1 3.3 0 360M4.9 0L0.5 5.3"},
    {'7', 6.2f, "M0 0L6.2 0L2.2 10"},
    {'8', 6, "A3 2.4 2.6 2.4 0 360M0 7.4A3 7.4 3 2.6 180 540"},
    {'9', 6.2f, "A3.1 3.3 3.1 3.3 0 360M5.7 4.7L1.3 10"},
    {'-', 5, "M0 5L5 5"},
    {'+', 6, "M0 5L6 5M3 2L3 8"},
    {'=', 5.6f, "M0 3.4L5.6 3.4M0 6.6L5.6 6.6"},
    {'.', 0, "M0 9.8L0 10"},
    {',', 1, "M1 9.4L0 11.4"},
    {';', 1, "M1 4L1 4.2M1 9.4L0 11.4"},
    {'\'', 0, "M0 0L0 2.4"},
    {'`', 1.6f, "M0 0L1.6 2"},
    {'/', 5, "M5 0L0 10"},
    {'\\', 5, "M0 0L5 10"},
    {'[', 2.4f, "M2.4 0L0 0L0 10L2.4 10"},
    {']', 2.4f, "M0 0L2.4 0L2.4 10L0 10"},
    {'x', 9, "M0 0.5L9 9.5M9 0.5L0 9.5"},
    {'o', 10, "A5 5 5 5 0 360"},
    {'#', 9, "M0 0.5L9 0.5L9 9.5L0 9.5L0 0.5"},
    {'t', 10.6f, "M5.3 -0.6L10.6 8.8L0 8.8L5.3 -0.6"},
};
const Letter* letter(char c) {
    for (const Letter& l : kLetters)
        if (l.c == c) return &l;
    return nullptr;
}

struct Line {
    V a, b;
};
void strokes(const Letter& l, float x, float y, float k, std::vector<Line>& out) {
    V at{0, 0};
    const auto put = [&](V p) { return V{x + p.x * k, y + p.y * k}; };
    bool open = false;
    for (const char* p = l.path; *p;) {
        const char op = *p++;
        float v[6] = {};
        for (int i = 0; i < (op == 'A' ? 6 : 2); ++i) {
            char* end;
            v[i] = std::strtof(p, &end);
            p = end;
        }
        if (op != 'A') {
            const V to{v[0], v[1]};
            if (op == 'L') out.push_back({put(at), put(to)});
            at = to, open = true;
            continue;
        }
        constexpr int n = 40;
        for (int i = 0; i <= n; ++i) {
            const float a = (v[4] + (v[5] - v[4]) * float(i) / n) * kPi / 180;
            const V to{v[0] + v[2] * std::cos(a), v[1] + v[3] * std::sin(a)};
            if (i || open) out.push_back({put(at), put(to)});
            at = to;
        }
        open = true;
    }
}

float to_line(V p, const Line& l) {
    const V d{l.b.x - l.a.x, l.b.y - l.a.y}, q{p.x - l.a.x, p.y - l.a.y};
    const float n = d.x * d.x + d.y * d.y, t = n > 0 ? std::clamp((q.x * d.x + q.y * d.y) / n, 0.f, 1.f) : 0.f;
    return std::hypot(q.x - d.x * t, q.y - d.y * t);
}
// a box round (cx, cy), its upper corners' and lower corners' radius; negative inside
float to_box(V p, float cx, float cy, float hw, float hh, float top, float bottom) {
    const float r = p.y < cy ? top : bottom, x = std::fabs(p.x - cx) - hw + r, y = std::fabs(p.y - cy) - hh + r;
    return std::hypot(std::max(x, 0.f), std::max(y, 0.f)) + std::min(std::max(x, y), 0.f) - r;
}
float to_triangle(V p, const V (&t)[3]) {
    float out = 1e9f;
    bool in = true;
    for (int i = 0; i < 3; ++i) {
        const V a = t[i], b = t[(i + 1) % 3];
        out = std::min(out, to_line(p, {a, b}));
        in = in && (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x) >= 0;
    }
    return in ? -out : out;
}

// what is written on a body: strokes of one width, and arrows
struct Ink {
    std::vector<Line> lines;
    float half = 0;
    std::vector<std::array<V, 3>> arrows;
    float at(V p) const {
        float d = 1e9f;
        for (const Line& l : lines) d = std::min(d, to_line(p, l) - half);
        for (const auto& a : arrows) d = std::min(d, to_triangle(p, {a[0], a[1], a[2]}));
        return d;
    }
};
void arrow(Ink& ink, float cx, float cy, float r, char way) {
    const V d = way == 'u' ? V{0, -1} : way == 'd' ? V{0, 1} : way == 'l' ? V{-1, 0} : V{1, 0}, n{-d.y, d.x};
    ink.arrows.push_back({V{cx + d.x * r, cy + d.y * r}, V{cx - d.x * r * 0.6f + n.x * r, cy - d.y * r * 0.6f + n.y * r},
                          V{cx - d.x * r * 0.6f - n.x * r, cy - d.y * r * 0.6f - n.y * r}});
}
// `text` round (cx, cy), as large as fits wide x high
void write(Ink& ink, const std::string& text, float cx, float cy, float wide, float high) {
    static const char kArrows[] = "^v<>";
    if (text.size() == 1 && std::strchr(kArrows, text[0])) {
        arrow(ink, cx, cy, high * 0.42f, "udlr"[std::strchr(kArrows, text[0]) - kArrows]);
        return;
    }
    const bool shape = text.size() == 1 && std::strchr("xo#t", text[0]);
    const float thick = shape ? 2.1f : text.size() > 3 ? 2.0f : 2.3f, gap = thick + 1.4f;
    float w = 0;
    for (const char c : text)
        if (const Letter* l = letter(c)) w += l->width + (w > 0 ? gap : 0);
    const float k = std::min(high / (10 + thick), wide / (w + thick));
    float x = cx - w * k / 2;
    for (const char c : text)
        if (const Letter* l = letter(c)) {
            strokes(*l, x, cy - 5 * k, k, ink.lines);
            x += (l->width + gap) * k;
        }
    ink.half = std::max(ink.half, thick * k / 2);
}

struct Body {   // its middle, half its size, its corners; round when they are half its size
    float cx, cy, hw, hh, top, bottom;
    float at(V p) const { return to_box(p, cx, cy, hw, hh, top, bottom); }
};

}  // namespace

std::string Art::key() const {
    return std::to_string(int(shape)) + '/' + std::to_string(int(colour)) + '/' + label + '/' + (way ? way : '-') + '/' + more[0] + '/' + more[1] + '/' + more[2];
}

bool can_write(const std::string& label) {
    return !label.empty() && std::all_of(label.begin(), label.end(), [](char c) { return letter(c) || c == '^' || c == 'v' || c == '<' || c == '>'; });
}

std::vector<uint8_t> draw(const Art& art, int size) {
    static const Rgb kTop[] = {{238, 238, 240}, {60, 214, 130}, {250, 110, 90}, {90, 160, 250}, {255, 214, 90}, {246, 150, 200}};
    static const Rgb kBottom[] = {{168, 168, 176}, {16, 132, 72}, {188, 34, 26}, {24, 82, 196}, {214, 146, 10}, {188, 66, 132}};
    const Rgb top = kTop[int(art.colour)], bottom = kBottom[int(art.colour)];
    const Rgb inked = art.colour == Colour::Grey ? Rgb{24, 20, 30} : Rgb{bottom.r * 0.3f, bottom.g * 0.3f, bottom.b * 0.3f};
    std::vector<Body> bodies;
    Ink ink;
    switch (art.shape) {
    case Shape::Round:
        bodies = {{0.5f, 0.5f, 0.43f, 0.43f, 0.43f, 0.43f}};
        write(ink, art.label, 0.5f, 0.5f, art.label.size() > 1 ? 0.56f : 0.46f, 0.44f);
        break;
    case Shape::Bumper:
        bodies = {{0.5f, 0.5f, 0.47f, 0.28f, 0.2f, 0.14f}};
        write(ink, art.label, 0.5f, 0.5f, 0.66f, 0.34f);
        break;
    case Shape::Trigger:
        bodies = {{0.5f, 0.5f, 0.42f, 0.4f, 0.26f, 0.1f}};
        write(ink, art.label, 0.5f, 0.54f, 0.58f, 0.38f);
        break;
    case Shape::Key:
        bodies = {{0.5f, 0.5f, 0.44f, 0.43f, 0.13f, 0.13f}};
        write(ink, art.label, 0.5f, 0.48f, 0.76f, 0.44f);
        break;
    case Shape::Stick:
        bodies = {{0.5f, 0.5f, 0.32f, 0.32f, 0.32f, 0.32f}};
        write(ink, art.label, 0.5f, 0.5f, 0.36f, 0.34f);
        break;
    case Shape::Keys4: {
        const float at[4][2] = {{0.5f, 0.27f}, {0.17f, 0.64f}, {0.5f, 0.64f}, {0.83f, 0.64f}};
        for (int i = 0; i < 4; ++i) {
            bodies.push_back({at[i][0], at[i][1], 0.155f, 0.165f, 0.05f, 0.05f});
            write(ink, i ? art.more[i - 1] : art.label, at[i][0], at[i][1], 0.2f, 0.19f);
        }
        break;
    }
    }
    Ink pointer;   // a stick's direction, outside its body
    if (art.shape == Shape::Stick && art.way) {
        const V d = art.way == 'u' ? V{0, -1} : art.way == 'd' ? V{0, 1} : art.way == 'l' ? V{-1, 0} : V{1, 0};
        arrow(pointer, 0.5f + d.x * 0.41f, 0.5f + d.y * 0.41f, 0.085f, art.way);
    }
    const float px = 1.f / float(size), rim = art.shape == Shape::Keys4 ? 0.02f : 0.036f;
    std::vector<uint8_t> out(size_t(size) * size_t(size) * 4);
    for (int j = 0; j < size; ++j)
        for (int i = 0; i < size; ++i) {
            const V p{(float(i) + 0.5f) * px, (float(j) + 0.5f) * px};
            const auto body = [&](V q, const Body** which) {
                float d = pointer.at(q);
                for (const Body& b : bodies)
                    if (const float e = b.at(q); e < d) d = e, which ? *which = &b : nullptr;
                return d;
            };
            const Body* b = nullptr;
            const float d = body(p, &b), over = step(px * 0.75f, -px * 0.75f, d);
            const float shade = 0.72f * step(0.02f, -0.022f, body({p.x - 0.024f, p.y - 0.027f}, nullptr));
            const float down = b ? std::clamp((p.y - b->cy + b->hh) / (2 * b->hh), 0.f, 1.f) : 0.5f;
            Rgb c = mix(top, bottom, down);
            c = mix(c, down < 0.5f ? Rgb{255, 255, 255} : Rgb{50, 40, 60}, 0.42f * step(-rim, -rim * 0.6f, d) * std::min(1.f, std::fabs(down - 0.5f) * 3));
            c = mix(c, inked, b ? step(px * 0.75f, -px * 0.75f, ink.at(p)) : 0.f);
            const float a = over + shade * (1 - over);
            c = a > 0 ? mix(Rgb{20, 14, 30}, c, over / a) : Rgb{20, 14, 30};
            uint8_t* o = &out[(size_t(j) * size_t(size) + size_t(i)) * 4];
            o[0] = uint8_t(c.r + 0.5f), o[1] = uint8_t(c.g + 0.5f), o[2] = uint8_t(c.b + 0.5f), o[3] = uint8_t(a * 255 + 0.5f);
        }
    return out;
}

}  // namespace ffcc::hud::buttonart
