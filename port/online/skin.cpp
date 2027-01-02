// port/online/skin.cpp: see skin.h.
#include "skin.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "../hud/menuart.h"
#include "../hud/texture.h"
#include "discfile.h"
#include "gbapreview.h"

namespace ffcc::skin {
namespace {

struct Pic {
    ImTextureID tex = 0;   // SDL's in the launcher, Aurora's in the game
    int w = 0, h = 0;
    ImTextureID id() const { return tex; }
};

SDL_Renderer* g_ren = nullptr;
float g_s = 1;
bool g_art = false, g_phone = false;
float g_left = 0, g_right = 0;
Pic g_map, g_frame, g_plate, g_plate_on, g_leaf[2], g_pill[2], g_news[2], g_logo, g_sheet;

float px(float v) { return v * g_s; }
ImU32 tint(float a = 1) { return ImGui::GetColorU32(ImVec4(1, 1, 1, a)); }   // with the style's alpha: greyed out with its text
ImU32 flat(unsigned c, float a = 1) { return ImGui::GetColorU32(rgb(c, a)); }

Pic upload(const std::vector<uint32_t>& px4, int w, int h) {
    Pic p;
    if (g_ren) {
        SDL_Texture* t = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
        if (!t) return p;
        SDL_UpdateTexture(t, nullptr, px4.data(), w * 4);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        p.tex = static_cast<ImTextureID>(reinterpret_cast<intptr_t>(t));
    } else {
        p.tex = hud::update_texture(0, uint32_t(w), uint32_t(h), px4.data());
    }
    p.w = w, p.h = h;
    return p;
}

void drop(Pic& p) {
    if (p.tex && g_ren) SDL_DestroyTexture(reinterpret_cast<SDL_Texture*>(static_cast<intptr_t>(p.tex)));
    p = {};
}

using Image = hud::menuart::Image;

std::vector<uint32_t> crop(const Image& i, int x0, int y0, int x1, int y1) {
    std::vector<uint32_t> out;
    if (x1 > i.w || y1 > i.h) return out;
    out.reserve(size_t(x1 - x0) * size_t(y1 - y0));
    for (int y = y0; y < y1; ++y) out.insert(out.end(), i.rgba.begin() + (ptrdiff_t(y) * i.w + x0), i.rgba.begin() + (ptrdiff_t(y) * i.w + x1));
    return out;
}

void brighten(std::vector<uint32_t>& p, float k, float colour) {
    for (uint32_t& c : p) {
        const float r = float(c & 255), g = float(c >> 8 & 255), b = float(c >> 16 & 255), grey = 0.3f * r + 0.59f * g + 0.11f * b;
        const auto one = [&](float v) { return uint32_t(std::clamp((grey + (v - grey) * colour) * k, 0.f, 255.f)); };
        c = (c & 0xFF000000u) | one(b) << 16 | one(g) << 8 | one(r);
    }
}

bool cut(Pic& to, const Image& i, int x0, int y0, int x1, int y1) {
    const auto p = crop(i, x0, y0, x1, y1);
    if (p.empty()) return false;
    to = upload(p, x1 - x0, y1 - y0);
    return to.tex != 0;
}

const Image* named(const std::vector<Image>& set, const char* name, int w, int h) {
    for (const Image& i : set)
        if (i.name == name && i.w >= w && i.h >= h) return &i;
    return nullptr;
}

std::vector<Image> set_of(const char* disc, const char* path) {
    std::vector<uint8_t> b;
    return discfile::read(disc, path, &b) ? hud::menuart::read_set(b) : std::vector<Image>{};
}

bool load(const char* disc) {
    if (!disc || !*disc) return false;
    const auto world2 = set_of(disc, "dvd/menu/world2.tex"), world = set_of(disc, "dvd/menu/world.tex"), map = set_of(disc, "dvd/menu/streem.tex"),
               solo = set_of(disc, "dvd/menu/solo1.tex"), title = set_of(disc, "dvd/menu/cc_logo.tex");
    const Image *frame = named(world2, "world27", 416, 424), *leaves = named(world, "world1", 288, 200), *back = named(map, "streem", 640, 448),
                *cream = named(solo, "solo16", 200, 38), *green = named(solo, "solo2", 200, 38), *logo = named(title, "cc_logo01", 576, 224);
    if (!frame || !leaves || !back || !cream || !green || !logo) return false;
    auto on = crop(*frame, 0, 264, 244, 302);
    brighten(on, 1.5f, 1.3f);
    g_plate_on = upload(on, 244, 38);
    for (int half = 0; half < 2; ++half) {   // the two corners' leaves share one picture
        auto p = crop(*leaves, 0, 0, 288, 200);
        for (int y = 0; y < 200; ++y)
            for (int x = 0; x < 288; ++x)
                if ((x * 200 + y * 288 < 200 * 288) == (half == 1)) p[size_t(y) * 288 + size_t(x)] = 0;
        g_leaf[half] = upload(p, 288, 200);
    }
    return cut(g_map, *back, 0, 0, 640, 448) & cut(g_frame, *frame, 0, 0, 416, 262) & cut(g_plate, *frame, 0, 264, 244, 302) &
           cut(g_pill[0], *cream, 12, 8, 191, 36) & cut(g_pill[1], *green, 13, 8, 192, 37) & cut(g_logo, *logo, 0, 0, 576, 224);
}

float noise(float fx, float fy, int o) {   // smooth, 0-1
    const auto lattice = [](int x, int y, int o) {
        uint32_t n = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + uint32_t(o) * 2246822519u;
        n = (n ^ n >> 13) * 1274126177u;
        return float((n ^ n >> 16) & 0xFFFF) / 65535.f;
    };
    const int ix = int(fx), iy = int(fy);
    float tx = fx - float(ix), ty = fy - float(iy);
    tx = tx * tx * (3 - 2 * tx), ty = ty * ty * (3 - 2 * ty);
    return std::lerp(std::lerp(lattice(ix, iy, o), lattice(ix + 1, iy, o), tx), std::lerp(lattice(ix, iy + 1, o), lattice(ix + 1, iy + 1, o), tx), ty);
}

// a cut crystal in the title's marbled blue and aqua, edged white and navy as its letters are; its shadow is inside w x h
Pic make_crystal(int w, int h) {
    const float navy = std::max(1.f, px(1.5f)), white = std::max(1.5f, px(2.5f)), below = px(4), soft = px(2.5f);
    const float W = float(w) - px(2), H = float(h) - below, slant = H * 0.36f, len = std::hypot(slant, H / 2);
    const auto inside = [&](float x, float y, float* lit) {   // how deep in the outline, and how its nearest edge faces the light (top left)
        const float mid = std::abs(y - H / 2), ends[2] = {x, W - x};
        float d = y, l = 1;
        if (H - y < d) d = H - y, l = -1;
        for (int i = 0; i < 2; ++i) {
            const float e = (ends[i] * H / 2 - mid * slant) / len;
            if (e < d) d = e, l = (y < H / 2 ? 0.75f : -0.75f) + (i ? -0.25f : 0.25f);
        }
        if (lit) *lit = l;
        return d;
    };
    constexpr float kDeep[3][3] = {{16, 34, 176}, {0, 92, 200}, {0, 152, 122}}, kVein[3] = {96, 208, 248};
    std::vector<uint32_t> p(size_t(w) * size_t(h));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float fx = float(x) + 0.5f, fy = float(y) + 0.5f;
            float lit = 0;
            const float d = inside(fx, fy, &lit), in = d - navy - white;
            const float shade = 0.42f * std::clamp((inside(fx - px(1.5f), fy - px(3), nullptr) + px(1)) / px(3), 0.f, 1.f), body = std::clamp(d + 0.5f, 0.f, 1.f);
            const float t = std::clamp(fx / W, 0.f, 1.f) * 2, s = (fx + fy * 0.7f) / g_s;
            const int i = std::min(int(t), 1);
            const float v = 0.5f * noise(s / 46, fy / g_s / 19, 11) + 0.3f * noise(s / 21, fy / g_s / 9, 12) + 0.2f * noise(s / 9, fy / g_s / 5, 13);
            const float vein = std::clamp((v - 0.5f) * 5, 0.f, 1.f) * 0.5f, edge = std::exp(-std::max(in, 0.f) / soft) * 0.75f;
            uint32_t c = 0;
            for (int k = 0; k < 3; ++k) {
                float q = std::lerp(std::lerp(kDeep[i][k], kDeep[i + 1][k], t - float(i)), kVein[k], vein);
                q = std::lerp(q, lit > 0 ? (k == 0 ? 190.f : k == 1 ? 240.f : 255.f) : (k == 2 ? 60.f : 6.f), edge * std::abs(lit));
                q = std::lerp(255.f, q, std::clamp(in + 0.5f, 0.f, 1.f));
                q = std::lerp(k == 0 ? 8.f : k == 1 ? 14.f : 70.f, q, std::clamp(d - navy + 0.5f, 0.f, 1.f));
                const float a = body + shade * (1 - body), under = k == 0 ? 40.f : k == 1 ? 24.f : 8.f;
                c |= uint32_t(std::clamp(a > 0 ? (q * body + under * shade * (1 - body)) / a : 0.f, 0.f, 255.f)) << (8 * k);
            }
            p[size_t(y) * size_t(w) + size_t(x)] = c | uint32_t(255 * (body + shade * (1 - body))) << 24;
        }
    return upload(p, w, h);
}

// a sheet's uneven colour: smooth noise at three sizes
void make_sheet() {
    constexpr int w = 320, h = 240;
    std::vector<uint32_t> p(size_t(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float v = 0;
            const struct { float cell, much; } kSizes[] = {{70, 0.5f}, {22, 0.3f}, {3, 0.2f}};
            for (int o = 0; o < 3; ++o) v += noise(float(x) / kSizes[o].cell, float(y) / kSizes[o].cell, o) * kSizes[o].much;
            const float k = 0.88f + 0.2f * v;
            p[size_t(y) * w + size_t(x)] = 0xFF000000u | uint32_t(138 * k) << 16 | uint32_t(183 * k) << 8 | uint32_t(std::min(255.f, 212 * k));
        }
    g_sheet = upload(p, w, h);
}

void part(ImDrawList* dl, const Pic& p, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, ImU32 c) {
    dl->AddImage(p.id(), ImVec2(x0, y0), ImVec2(x1, y1), ImVec2(u0 / float(p.w), v0 / float(p.h)), ImVec2(u1 / float(p.w), v1 / float(p.h)), c);
}

// the picture's edges at one size, its middle stretched: ex, ey the edges in it, sx, sy on the screen (0: the whole height)
void sliced(ImDrawList* dl, const Pic& p, ImVec2 a, ImVec2 b, float ex, float ey, float sx, float sy, ImU32 c) {
    const float w = float(p.w), h = float(p.h);
    const float xs[4] = {a.x, a.x + sx, b.x - sx, b.x}, us[4] = {0, ex, w - ex, w};
    const float ys[4] = {a.y, a.y + sy, b.y - sy, b.y}, vs[4] = {0, ey, h - ey, h};
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i)
            if (ys[j + 1] > ys[j]) part(dl, p, xs[i], ys[j], xs[i + 1], ys[j + 1], us[i], vs[j], us[i + 1], vs[j + 1], c);
}

// a button's or tab's art under the ImGui item that gives it its text, focus and clicks
template <class F>
bool over(const char* label, ImVec2 size, const ImVec4& ink, float pad, float up, F paint) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImDrawListSplitter layers;
    layers.Split(dl, 2);
    layers.SetCurrentChannel(dl, 1);
    for (ImGuiCol c : {ImGuiCol_Button, ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_Border}) ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, ink);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad, ImGui::GetStyle().FramePadding.y));
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, up));
    const bool hit = ImGui::Button(label, size);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(5);
    layers.SetCurrentChannel(dl, 0);
    paint(dl, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), ImGui::IsItemHovered(), ImGui::IsItemActive());
    layers.Merge(dl);
    return hit;
}

}  // namespace

bool art() { return g_art; }
float button_pad() { return px(14); }
void phone() { g_phone = true; }
void safe(float left, float right) { g_left = left, g_right = right; }
float tabs_at() { return px(g_phone ? 5 : 14); }

void open(SDL_Renderer* ren, const char* disc, float scale) {
    g_ren = ren, g_s = scale;
    if (!ren) return;
    make_sheet();
    g_art = load(disc);
}

void close() {
    for (Pic* p : {&g_map, &g_frame, &g_plate, &g_plate_on, &g_leaf[0], &g_leaf[1], &g_pill[0], &g_pill[1], &g_news[0], &g_news[1], &g_logo, &g_sheet}) drop(*p);
    g_art = false, g_ren = nullptr;
}

void open_in_game(const char* disc, float scale) {
    g_s = scale;
    if (g_frame.tex || g_sheet.tex) return;
    const auto world2 = disc && *disc ? set_of(disc, "dvd/menu/world2.tex") : std::vector<Image>{};
    if (const Image* frame = named(world2, "world27", 416, 424); !frame || !cut(g_frame, *frame, 0, 0, 416, 262)) make_sheet();
}

void panel(ImDrawList* dl, ImVec2 a, ImVec2 b) {
    if (g_frame.tex) {
        const float edge = px(g_phone ? 26 : 34);
        sliced(dl, g_frame, a, b, 34, 34, edge, edge, IM_COL32_WHITE);
        return;
    }
    dl->AddRectFilled(ImVec2(a.x, a.y + px(4)), ImVec2(b.x, b.y + px(4)), IM_COL32(0, 0, 0, 70), px(10));
    dl->AddRectFilled(a, b, IM_COL32(104, 88, 40, 255), px(10));
    dl->AddRect(a, b, IM_COL32(56, 46, 18, 255), px(10), 0, px(2));
    const ImVec2 sa(a.x + px(14), a.y + px(14)), sb(b.x - px(14), b.y - px(14));
    if (g_sheet.tex) dl->AddImageRounded(g_sheet.id(), sa, sb, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, px(4));
    else dl->AddRectFilled(sa, sb, IM_COL32(205, 176, 131, 255), px(4));
    for (int i = 0; i < 8; ++i) {   // darker toward the frame
        const float d = px(float(i) * 1.5f);
        dl->AddRect(ImVec2(sa.x + d, sa.y + d), ImVec2(sb.x - d, sb.y - d), IM_COL32(70, 48, 18, 70 - i * 8), px(4), 0, px(1.5f));
    }
}

void groove(ImDrawList* dl, ImVec2 a, ImVec2 b, float at, bool hot) {
    const float h = b.y - a.y, r = std::round(h * 0.34f), th = std::round(h * 0.13f);
    const float y = (a.y + b.y) * 0.5f, x0 = a.x + r + 2, x1 = b.x - r - 2, x = x0 + (x1 - x0) * at;
    dl->AddRectFilled(ImVec2(x0 - r, y - th), ImVec2(x1 + r, y + th), ImGui::GetColorU32(ImVec4(1, 0.97f, 0.86f, 0.60f)), th);
    dl->AddRectFilled(ImVec2(x0 - r, y - th), ImVec2(x, y + th), flat(0x9CC43C), th);
    dl->AddRect(ImVec2(x0 - r, y - th), ImVec2(x1 + r, y + th), flat(0x4A3312, 0.8f), th, 0, std::max(1.f, px(1)));
    dl->AddCircleFilled(ImVec2(x, y), r, flat(hot ? 0xF8DC9C : 0xECCB80), 32);
    dl->AddCircle(ImVec2(x, y), r, flat(0x4A3312, 0.9f), 32, std::max(1.f, px(1.4f)));
}

void backdrop(ImDrawList* dl, ImVec2 at, ImVec2 size, ImVec2* inner_min, ImVec2* inner_max) {
    const ImVec2 end(at.x + size.x, at.y + size.y), a(at.x + g_left + px(10), at.y + px(g_phone ? 45 : 58)), b(end.x - g_right - px(10), end.y - px(g_phone ? 4 : 10));
    *inner_min = ImVec2(a.x + px(g_phone ? 34 : 38), a.y + px(g_phone ? 30 : 42)), *inner_max = ImVec2(b.x - px(g_phone ? 30 : 36), b.y - px(g_phone ? 22 : 35));
    if (g_art) {
        const float k = std::max(size.x / float(g_map.w), size.y / float(g_map.h)) * 1.2f, w = size.x / k, h = size.y / k;
        const float u = (float(g_map.w) - w) * 0.5f, v = (float(g_map.h) - h) * 0.4f;
        part(dl, g_map, at.x, at.y, end.x, end.y, u, v, u + w, v + h, IM_COL32(205, 205, 205, 255));
        panel(dl, a, b);
        const float lw = px(g_phone ? 105 : 150), lh = lw * 200 / 288, rw = px(g_phone ? 130 : 215), rh = rw * 200 / 288;
        const ImVec2 l(at.x + g_left - px(8), a.y - px(12)), r(end.x - g_right + px(4), end.y + px(4));
        part(dl, g_leaf[0], l.x, l.y, l.x + lw, l.y + lh, 0, 0, 288, 200, IM_COL32_WHITE);
        part(dl, g_leaf[1], r.x - rw, r.y - rh, r.x, r.y, 0, 0, 288, 200, IM_COL32_WHITE);
        return;
    }
    dl->AddRectFilled(at, end, IM_COL32(74, 98, 86, 255));
    panel(dl, a, b);
}

int tabs(const char* const* names, int count, int on, ImVec2 at, float wide) {
    const float high = px(38), gap = px(5), letters = px(10);
    std::vector<float> w;
    float all = gap * float(count - 1);
    const auto lettered = [](const char* t) { return gbapreview::font_has(t); };
    for (int i = 0; i < count; ++i) {
        w.push_back((lettered(names[i]) ? gbapreview::font_width(names[i], letters) : ImGui::CalcTextSize(names[i]).x) + px(40));
        all += w.back();
    }
    const float more = std::max(0.f, (wide - all) / float(count));
    int chosen = on;
    float x = at.x;
    for (int i = 0; i < count; ++i) {
        const float tw = std::floor(w[size_t(i)] + more);
        ImGui::SetCursorScreenPos(ImVec2(x, at.y));
        const bool sel = i == on, letter = lettered(names[i]);
        const ImVec4 ink = letter ? ImVec4(0, 0, 0, 0) : sel ? rgb(0x2C2008) : rgb(0xF4ECD0);
        ImGui::PushID(names[i]);
        const bool hit = over(names[i], ImVec2(tw, high), ink, px(4), 0.5f, [&](ImDrawList* dl, ImVec2 a, ImVec2 b, bool hot, bool) {
            if (g_art) {
                sliced(dl, g_plate, a, b, 60, 0, std::min(px(48), tw / 2), 0, IM_COL32_WHITE);
                if (sel || hot) sliced(dl, g_plate_on, a, b, 60, 0, std::min(px(48), tw / 2), 0, IM_COL32(255, 255, 255, sel ? 255 : 90));
            } else {
                dl->AddRectFilled(a, b, sel ? IM_COL32(214, 172, 62, 255) : hot ? IM_COL32(112, 100, 50, 255) : IM_COL32(84, 74, 34, 255), px(12));
                dl->AddRect(a, b, IM_COL32(44, 36, 12, 255), px(12), 0, px(2));
            }
        });
        ImGui::PopID();
        if (letter) {
            const float lw = gbapreview::font_width(names[i], letters);
            gbapreview::font_text(ImGui::GetWindowDrawList(), names[i], ImVec2(std::round(x + (tw - lw) / 2), std::round(at.y + (high - letters) / 2)), letters,
                                  sel ? 0xFFF3B0FF : 0xF3EBD2FF, false, 1, true);
        }
        if (hit) chosen = i;
        x += tw + gap;
    }
    return chosen;
}

bool news(const char* what, const char* then, ImVec2 size, bool click, float done) {
    ImFont* f = ImGui::GetFont();
    const bool tall = size.y > px(50);
    const float big = ImGui::GetFontSize() * (then ? 1.2f : tall ? 1.4f : 1.05f), small = ImGui::GetFontSize();
    const ImVec2 w1 = f->CalcTextSizeA(big, FLT_MAX, 0, what), w2 = then ? f->CalcTextSizeA(small, FLT_MAX, 0, then) : ImVec2(0, 0);
    if (size.x <= 0) size = ImVec2(w1.x + px(44), px(34));
    return over("##news", size, rgb(0xFFFFFF), button_pad(), 0.4f, [&](ImDrawList* dl, ImVec2 a, ImVec2 b, bool hot, bool held) {
        const int w = int(std::lround(b.x - a.x)), h = int(std::lround(b.y - a.y));
        Pic& p = g_news[tall];
        if (p.w != w || p.h != h) {
            drop(p);
            p = make_crystal(w, h);
        }
        a = ImVec2(std::floor(a.x), std::floor(a.y)), b = ImVec2(a.x + float(w), a.y + float(h));
        const float k = held ? 0.8f : click && hot ? 1.f : 0.93f;
        if (p.tex && done >= 0) {
            const float dark = k * 0.5f;
            dl->AddImage(p.id(), a, b, ImVec2(0, 0), ImVec2(1, 1), ImGui::GetColorU32(ImVec4(dark, dark, dark, 1)));
            dl->PushClipRect(a, ImVec2(std::floor(a.x + float(w) * std::min(done, 1.f)), b.y), true);
        }
        if (p.tex) dl->AddImage(p.id(), a, b, ImVec2(0, 0), ImVec2(1, 1), ImGui::GetColorU32(ImVec4(k, k, k, 1)));
        if (p.tex && done >= 0) dl->PopClipRect();
        const auto line = [&](const char* t, float s, float wide, float y) {
            const ImVec2 at(std::floor((a.x + b.x - wide) / 2), std::floor(y));
            for (const ImVec2 o : {ImVec2(-1, 0), ImVec2(1, 0), ImVec2(0, -1), ImVec2(0, 1), ImVec2(1, 1)})
                dl->AddText(f, s, ImVec2(at.x + px(o.x), at.y + px(o.y)), flat(0x080E46), t);
            dl->AddText(f, s, at, flat(0xFFFFFF), t);
        };
        const float y = a.y + (float(h) - px(5) - w1.y - w2.y) / 2;
        line(what, big, w1.x, y);
        if (then) line(then, small, w2.x, y + w1.y);
    }) && click;
}

bool button(const char* label, ImVec2 size, bool go) {
    return over(label, size, go ? rgb(0x20300A) : rgb(0x3B2205), button_pad(), 0.4f, [&](ImDrawList* dl, ImVec2 a, ImVec2 b, bool hot, bool held) {
        const float h = b.y - a.y;
        if (g_art) {
            const Pic& p = g_pill[go];
            const float edge = std::min(14 * h / float(p.h), (b.x - a.x) / 2);
            sliced(dl, p, a, b, 14, 0, edge, 0, held ? ImGui::GetColorU32(ImVec4(0.86f, 0.86f, 0.86f, 1)) : tint());
            if (hot && !held) dl->AddRectFilled(ImVec2(a.x + px(2), a.y + px(1)), ImVec2(b.x - px(3), b.y - px(4)), flat(0xFFFFFF, 0.22f), h * 0.3f);
            return;
        }
        const ImVec2 e(b.x, b.y - px(3));
        const float r = h * 0.28f;
        dl->AddRectFilled(ImVec2(a.x, a.y + px(3)), b, flat(go ? 0x4C6A18 : 0x8A6424), r);
        dl->AddRectFilled(a, e, go ? flat(hot ? 0xB4DA58 : 0x9CC43C) : flat(hot ? 0xF8DC9C : 0xECCB80), r);
        dl->AddRect(a, e, flat(go ? 0x4F6F18 : 0x7B5619, 0.8f), r, 0, std::max(1.f, px(1)));
    });
}

bool radio(const char* label, bool on) {   // ImGui's item, its mark drawn smaller
    for (ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_CheckMark, ImGuiCol_Border}) ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
    const bool hit = ImGui::RadioButton(label, on);
    ImGui::PopStyleColor(5);
    const float h = ImGui::GetFrameHeight(), r = std::round(h * 0.30f);
    const ImVec2 a = ImGui::GetItemRectMin(), c(a.x + h * 0.5f, a.y + h * 0.5f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(c, r, ImGui::GetColorU32(ImGui::IsItemHovered() ? ImGuiCol_FrameBgActive : ImGuiCol_FrameBg), 32);
    dl->AddCircle(c, r, flat(0x4A3312, 0.9f), 32, std::max(1.f, px(1.4f)));
    if (on) dl->AddCircleFilled(c, r * 0.55f, ImGui::GetColorU32(ImGuiCol_CheckMark), 24);
    return hit;
}

bool slider(const char* id, int* value, int min, int max, float wide) {   // ImGui's item (dragged, clicked, arrow keys), drawn by us
    for (ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGuiCol_Border})
        ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
    const float r = std::round(ImGui::GetFrameHeight() * 0.34f);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 2 * r);
    ImGui::SetNextItemWidth(wide);
    const bool moved = ImGui::SliderInt(id, value, min, max, "", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(6);
    groove(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), float(*value - min) / float(max - min),
           ImGui::IsItemHovered() || ImGui::IsItemActive());
    return moved;
}

bool logo(ImDrawList* dl, ImVec2 at, float wide) {
    if (!g_art) return false;
    part(dl, g_logo, at.x, at.y, at.x + wide, at.y + wide * float(g_logo.h) / float(g_logo.w), 0, 0, float(g_logo.w), float(g_logo.h), IM_COL32_WHITE);
    return true;
}

void theme() {
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsLight(&s);
    s.WindowRounding = 0;
    s.FrameRounding = 4;
    s.FrameBorderSize = 1;
    s.FramePadding = ImVec2(8, 5);
    s.ItemSpacing = ImVec2(8, 7);
    s.PopupRounding = 4;
    if (g_phone) s.FramePadding.y = 9, s.ItemSpacing.y = 9, s.ScrollbarSize = 10;
    ImVec4* c = s.Colors;
    const ImVec4 none(0, 0, 0, 0);
    c[ImGuiCol_Text] = kInk;
    c[ImGuiCol_TextDisabled] = kDim;
    c[ImGuiCol_TextLink] = rgb(0x1F5A74);
    c[ImGuiCol_WindowBg] = c[ImGuiCol_ChildBg] = none;
    c[ImGuiCol_PopupBg] = rgb(0xE6CFA0);
    c[ImGuiCol_Border] = rgb(0x7B5C2C, 0.65f);
    c[ImGuiCol_BorderShadow] = none;
    c[ImGuiCol_FrameBg] = ImVec4(1, 0.97f, 0.86f, 0.34f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(1, 0.97f, 0.86f, 0.60f);
    c[ImGuiCol_FrameBgActive] = ImVec4(1, 0.97f, 0.86f, 0.75f);
    c[ImGuiCol_Button] = ImVec4(1, 0.97f, 0.86f, 0.34f);
    c[ImGuiCol_ButtonHovered] = ImVec4(1, 0.97f, 0.86f, 0.70f);
    c[ImGuiCol_ButtonActive] = ImVec4(1, 0.90f, 0.62f, 0.90f);
    c[ImGuiCol_CheckMark] = rgb(0xB2561D);
    c[ImGuiCol_Header] = rgb(0x6B4A1C, 0.20f);
    c[ImGuiCol_HeaderHovered] = rgb(0x6B4A1C, 0.32f);
    c[ImGuiCol_HeaderActive] = rgb(0x6B4A1C, 0.42f);
    c[ImGuiCol_Separator] = rgb(0x7B5C2C, 0.55f);
    c[ImGuiCol_ScrollbarBg] = none;
    c[ImGuiCol_ScrollbarGrab] = rgb(0x6B4A1C, 0.45f);
    c[ImGuiCol_ScrollbarGrabHovered] = rgb(0x6B4A1C, 0.65f);
    c[ImGuiCol_ScrollbarGrabActive] = rgb(0x6B4A1C, 0.80f);
    c[ImGuiCol_Tab] = rgb(0x6B4A1C, 0.14f);
    c[ImGuiCol_TabHovered] = rgb(0xFFF6DC, 0.60f);
    c[ImGuiCol_TabSelected] = rgb(0xFFF6DC, 0.50f);
    c[ImGuiCol_TabSelectedOverline] = kTitle;
    c[ImGuiCol_TableHeaderBg] = rgb(0x6B4A1C, 0.18f);
    c[ImGuiCol_TableRowBg] = none;
    c[ImGuiCol_TableRowBgAlt] = rgb(0x6B4A1C, 0.08f);
    c[ImGuiCol_TextSelectedBg] = rgb(0xD9A441, 0.55f);
    c[ImGuiCol_NavCursor] = kTitle;
    s.ScaleAllSizes(g_s);
}

}  // namespace ffcc::skin
