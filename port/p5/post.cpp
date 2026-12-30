// port/p5/post.cpp: see post.h. The options become one AuroraPostProcess (Aurora patch 0045).
#include "post.h"

#include <aurora/post_process.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "../options.h"
#include "../status.h"

namespace {

// The colour spaces (CIE 1931 xy of the primaries and the white). The source's linear RGB goes to
// XYZ with its own primaries and white, then to linear sRGB (Rec. 709 primaries, D65), with no
// chromatic adaptation: NTSC-J's D93 white stays bluish on a D65 display, as the game's Japanese
// television showed it, scaled so that no channel of the source's white exceeds 1.
struct Space {
    const char* name;
    double r[2], g[2], b[2], w[2];
};
constexpr Space kSrgb{"srgb", {0.640, 0.330}, {0.300, 0.600}, {0.150, 0.060}, {0.3127, 0.3290}};
constexpr Space kSpaces[] = {
    {"ntsc-m", {0.630, 0.340}, {0.310, 0.595}, {0.155, 0.070}, {0.3127, 0.3290}},   // SMPTE 170M (SMPTE-C), D65
    {"ntsc-j", {0.630, 0.340}, {0.310, 0.595}, {0.155, 0.070}, {0.2838, 0.2981}},   // SMPTE-C phosphors, D93
    {"pal", {0.640, 0.330}, {0.290, 0.600}, {0.150, 0.060}, {0.3127, 0.3290}},      // EBU Tech 3213, D65
};
// The CRT gamma the game's picture was graded for (the source's transfer; Dolphin's and
// sms-pc-port's "game gamma" default)
constexpr float kGameGamma = 2.35f;
// The CRT effect: one scanline per line of a 480i field (224 of the 448 the game draws)
constexpr float kCrtLines = 224.0f;
constexpr float kCrtStrength = 0.35f;

using M3 = double[3][3];

void inverse(const M3 a, M3 out) {
    const double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) -
                       a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
                       a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    out[0][0] = (a[1][1] * a[2][2] - a[1][2] * a[2][1]) / det;
    out[0][1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det;
    out[0][2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det;
    out[1][0] = (a[1][2] * a[2][0] - a[1][0] * a[2][2]) / det;
    out[1][1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det;
    out[1][2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det;
    out[2][0] = (a[1][0] * a[2][1] - a[1][1] * a[2][0]) / det;
    out[2][1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det;
    out[2][2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det;
}

// RGB -> XYZ of a space: the primaries' XYZ columns scaled so that RGB (1, 1, 1) is the white (Y 1)
void rgb_to_xyz(const Space& s, M3 out) {
    const double* p[3] = {s.r, s.g, s.b};
    M3 prim;
    for (int c = 0; c < 3; ++c) {
        prim[0][c] = p[c][0] / p[c][1];
        prim[1][c] = 1.0;
        prim[2][c] = (1.0 - p[c][0] - p[c][1]) / p[c][1];
    }
    const double w[3] = {s.w[0] / s.w[1], 1.0, (1.0 - s.w[0] - s.w[1]) / s.w[1]};
    M3 inv;
    inverse(prim, inv);
    double scale[3];
    for (int r = 0; r < 3; ++r) scale[r] = inv[r][0] * w[0] + inv[r][1] * w[1] + inv[r][2] * w[2];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) out[r][c] = prim[r][c] * scale[c];
}

// linear source RGB -> linear sRGB, row-major, white's largest channel 1
void color_matrix(const Space& src, float out[9]) {
    M3 to_xyz, srgb_to_xyz, from_xyz;
    rgb_to_xyz(src, to_xyz);
    rgb_to_xyz(kSrgb, srgb_to_xyz);
    inverse(srgb_to_xyz, from_xyz);
    M3 m;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            m[r][c] = from_xyz[r][0] * to_xyz[0][c] + from_xyz[r][1] * to_xyz[1][c] + from_xyz[r][2] * to_xyz[2][c];
    double wmax = 0.0;
    for (int r = 0; r < 3; ++r) {
        const double v = m[r][0] + m[r][1] + m[r][2];
        if (v > wmax) wmax = v;
    }
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) out[r * 3 + c] = static_cast<float>(m[r][c] / wmax);
}

unsigned plant_bits(const char* s) {
    unsigned bits = 0;
    std::string list = s ? s : "";
    size_t start = 0;
    while (start <= list.size()) {
        const size_t end = list.find(',', start);
        const std::string name = list.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (name == "shift") bits |= AURORA_POST_PLANT_SHIFT;
        if (name == "matrix_t") bits |= AURORA_POST_PLANT_MATRIX_T;
        if (name == "crt_phase") bits |= AURORA_POST_PLANT_CRT_PHASE;
        if (name == "cas_sign") bits |= AURORA_POST_PLANT_CAS_SIGN;
        if (name == "fxaa_flat") bits |= AURORA_POST_PLANT_FXAA_FLAT;
        if (name == "gamma") bits |= AURORA_POST_PLANT_GAMMA;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return bits;
}

// The five effects' values as the presents get them: the options' at start; photo mode (
// port/p5/photo.h) changes them live and puts the options' back when it ends
constexpr const char* kEffects[] = {"fxaa", "sharpen", "color_space", "gamma", "crt"};
std::map<std::string, std::string>& live() {
    static auto* m = new std::map<std::string, std::string>;   // never destroyed (exit paths)
    return *m;
}
bool is_off(const std::string& v) { return v.empty() || v == "off"; }

// The chain for the live values; `text` the settings as applied ("" = all off), `matrix` color_space's
AuroraPostProcess build(std::string& text, std::string& matrix) {
    AuroraPostProcess p{};
    auto add = [&text](const char* name, const std::string& v) {
        text += (text.empty() ? "" : ",") + std::string(name) + "=" + v;
    };
    std::map<std::string, std::string>& v = live();
    if (!is_off(v["fxaa"])) {
        p.fxaa = 1;
        add("fxaa", "on");
    }
    if (!is_off(v["sharpen"])) {
        p.sharpen = static_cast<float>(std::atof(v["sharpen"].c_str()));
        add("sharpen", v["sharpen"]);
    }
    if (!is_off(v["color_space"])) {
        for (const auto& s : kSpaces) {
            if (v["color_space"] == s.name) {
                p.color = AURORA_POST_COLOR_MATRIX;
                color_matrix(s, p.color_matrix);
                add("color_space", v["color_space"]);
                char m[256];
                std::snprintf(m, sizeof m, "%.6f %.6f %.6f; %.6f %.6f %.6f; %.6f %.6f %.6f", p.color_matrix[0],
                              p.color_matrix[1], p.color_matrix[2], p.color_matrix[3], p.color_matrix[4],
                              p.color_matrix[5], p.color_matrix[6], p.color_matrix[7], p.color_matrix[8]);
                matrix = m;
            }
        }
    }
    p.game_gamma = kGameGamma;
    p.gamma = 1.0f;
    if (!is_off(v["gamma"])) {
        p.gamma = static_cast<float>(std::atof(v["gamma"].c_str()));
        add("gamma", v["gamma"]);
    }
    if (!is_off(v["crt"])) {
        p.crt = v["crt"] == "mask" ? AURORA_POST_CRT_MASK : AURORA_POST_CRT_SCANLINES;
        p.crt_lines = kCrtLines;
        p.crt_strength = kCrtStrength;
        add("crt", v["crt"]);
    }
    const char* mode = std::getenv("FFCC_POST_MODE");
    p.mode = AURORA_POST_NORMAL;
    if (mode && !std::strcmp(mode, "force")) p.mode = AURORA_POST_FORCE;
    if (mode && !std::strcmp(mode, "held")) p.mode = AURORA_POST_HELD_ONLY;
    p.plant = plant_bits(std::getenv("FFCC_POST_PLANT"));
    return p;
}

void from_options() {
    for (const char* e : kEffects) live()[e] = ffcc::options::get(e);
}

}  // namespace

namespace ffcc::p5 {

void post_configure() {
    from_options();
    std::string text, matrix;
    const AuroraPostProcess p = build(text, matrix);
    if (!matrix.empty()) ffcc::status::set("post_matrix", matrix.c_str());
    ffcc::status::set("post", text.empty() ? "off" : text.c_str());
    ffcc::status::set("post_mode", p.mode == AURORA_POST_FORCE ? "force" : p.mode == AURORA_POST_HELD_ONLY ? "held" : "normal");
    ffcc::status::set("post_plant", static_cast<long long>(p.plant));
    aurora_set_post_process(&p);
}

const std::string& post_live(const char* name) { return live()[name]; }

std::string post_live_set(const char* name, const std::string& value) {
    live()[name] = value;
    std::string text, matrix;
    const AuroraPostProcess p = build(text, matrix);
    aurora_set_post_process(&p);
    return text.empty() ? "off" : text;
}

void post_restore() {
    from_options();
    std::string text, matrix;
    const AuroraPostProcess p = build(text, matrix);
    aurora_set_post_process(&p);
}

void post_after_present() {
    static unsigned long long s_last = ~0ull;
    const unsigned long long n = aurora_post_process_passes();
    if (n != s_last) {
        s_last = n;
        ffcc::status::set("post_passes", static_cast<long long>(n));
    }
}

}  // namespace ffcc::p5
