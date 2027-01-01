// port/p5/frame_rate.cpp: the high frame rate (contract in frame_rate.h; design: the design notes).
//
// Option frame_rate (FFCC_FRAME_RATE): off | 60 | 120 | auto | display. auto: as many frames per game frame as
// the display's refresh holds, 2 to 4 (59.94 to 119.88 Hz; 120 Hz and above get 119.88: "the rate rule" below);
// display: the refresh uncapped (experimental). Headless, auto and display are off
// unless FFCC_FR_DISPLAY_HZ names a display. Test hooks, never options:
//   FFCC_FR_DISPLAY_HZ=HZ    the display's refresh `auto` and `display` resolve from (frame_rate_tests' 144 Hz
//                            display; a fraction such as 143.98 is read as one)
// `ffcc.exe --fr-rate-selftest`: the rule's table (rate_selftest below), a JSON line, 0 when every row holds
//   FFCC_FR_PLANT=no_interp  every in-between drawn at t = 1 (the audit's control: nothing moves)
//   FFCC_FR_PLANT=calcmatrix each in-between re-runs CModel::CalcMatrix on the drawn characters (the
//                            forbidden design, §3: the trace must diverge)
//   FFCC_FR_PLANT=held_particles  the loads keyed by the hooks (particle objects, bump-mapped map
//                            objects) held at the logic rate, as before them (present_tests' control:
//                            the steps judge must fail)
//   FFCC_FR_PLANT=no_wrap    a texture scroll's whole-repeat wrap blended straight (present_tests'
//                            control: the flicker judge must fail, dungeon row 3,253)
//   FFCC_FR_PLANT=ordinal_pairs  loads paired by ordinal even when the count under their key changed
//   FFCC_FR_PLANT=elementwise_rot  every matrix blended element by element, a 14.5-degree basis move a jump, as
//                            before the rotations section (a quick turn held at the logic rate: the control)
//   FFCC_FR_PLANT=old_pairs  as before 2026-12-23: lights held, a looping effect held at each loop, repeated
//                            matrices paired only when their count is unchanged, the shadow map's camera blended
//                            (the Tipa control)
//   FFCC_FR_LOG=PATH         one CSV line per present (below), written once the present is done: at_us is when
//                            Aurora's render worker returned from it (patch 0069), issued_us the game thread's call
//   FFCC_FR_AHEAD=0          the control: each slot drawn, waited for and presented from the
//                            game thread at its time, as before; default 1: queued one slot ahead (frame_rate.h)
//   FFCC_FR_QUEUE=N: the frames the game thread may hold in flight with the slots queued
//                            ahead (Aurora patch 0071; default 3: the held one, the live frame and the one recorded);
//                            2 is upstream's, the control (a slot's begin then waits for the held frame's present)
//   FFCC_FR_PRESENT_EARLY=0: the control: a queued slot's whole present at its time, ProcessEvents in its
//                            wait as before (default 1: its present pass prepared when its GPU work is submitted, only
//                            Present at its time, no ProcessEvents within 10 ms of it; patch 0071)
//   FFCC_FR_DEBUG=PATH      diagnostics: far substitutions, a census of held loads and the particle
//                            blends at t = 0.5 (FFCC_FR_DEBUG_FROM=ROW: from that row;
//                            FFCC_FR_DEBUG_ARRAYS=1: arrays rewritten after they were set, slow);
//                            FFCC_FR_HOLD_PROG=RVA,...: the named particle programs' loads held
// Status "frame_rate": rate_hz, slots_per_span, spans, presents, whole, between, late (presented
// more than a slot period after due), held_spans (no previous frame / a camera cut), cuts,
// tag_mismatch (a tag whose load did not match its record: never substituted), replay_refused,
// split_streams, and per in-between the keys blended / snapped / camera-corrected / held, and the
// skinned arrays blended.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "frame_rate.h"

#include <aurora/frame_queue.h>
#include <aurora/frame_replay.h>
#include <aurora/present_due.h>
#include <dolphin/gx.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../options.h"
#include "../pacer.h"
#include "../runtime/runtime.h"
#include "../status.h"
#include "photo.h"

namespace {

enum Kind : uint8_t { K_POS, K_NRM, K_TEX, K_PROJ, K_SKINPOS, K_SKINNRM, K_LIGHT };

struct Rec {
    uint64_t key;
    uint64_t base;   // the key without the ordinal (Frame::ordinals counts its loads)
    uint8_t kind;
    uint8_t cam;     // drawn with the main camera: perspective projection, full 640x448 viewport
    uint8_t n;       // XF words
    uint8_t w9;      // keyed by a game-side hook (a particle object, a bump-mapped object's matrix)
    uint8_t slot;    // the matrix or light slot loaded
    int32_t cast;    // a receiver's shadow matrix: its index in Frame::casts, else -1
    bool shadow;     // loaded while the full-screen shadow map is drawn
    uint32_t w[12];  // the words as loaded (host bit patterns; PROJ: 6 floats + the type)
    const void* addr;   // skin: the game's array
    uint32_t off, len;  // skin: the copy in Frame::bytes
    const void* owner;  // the key's parts (FFCC_FR_DEBUG)
    const void* obj;
    const void* site;
    int sub;
    uint32_t ord;
    int item;           // port_fr_item's item (-1: none)
    const void* prog;   // port_fr_prog: the particle program drawing (FFCC_FR_DEBUG)
    long long age;      // port_fr_item: the item's age in logic frames (kNoAge: none)
};
constexpr long long kNoAge = -(1ll << 62);
FILE* g_debug = nullptr;   // FFCC_FR_DEBUG=PATH: substitutions that move a matrix far (a diagnostic)
long long g_debugFrom = 0;   // FFCC_FR_DEBUG_FROM=ROW: only from that row on
bool g_debugArrays = false;  // FFCC_FR_DEBUG_ARRAYS=1: also hash every array set (slow)

// The loads under one key without its ordinal, and whether they were all the same matrix. The same matrix loaded
// once per mesh drawn pairs whatever the count: which meshes are drawn changes at every step of a walk
struct Same {
    uint32_t first;
    bool all;
};

// A receiver's shadow matrix in its two parts: the shadow map's (from the world) and the receiver's own (to the world)
struct Cast {
    float map[12], world[12];
};

struct Frame {
    std::vector<Cast> casts;
    float shadowView[12];   // the shadow map's camera
    bool haveShadow = false;
    std::unordered_map<uint64_t, Same> same;      // by Rec::base
    std::unordered_map<uint64_t, Same> sameSite;  // texture matrices, by call site and slot alone
    std::vector<uint32_t> lights;                 // the frame's distinct lights (K_LIGHT records)
    std::vector<Rec> recs;
    std::unordered_map<uint64_t, uint32_t> byKey;
    std::unordered_map<uint64_t, uint32_t> ordinals;
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> stream;
    float view[12];
    bool haveView = false;
    bool split = false;
    long long row = -1;
    uint32_t field0 = 0;
    void clear() {
        casts.clear();
        haveShadow = false;
        same.clear();
        sameSite.clear();
        lights.clear();
        recs.clear();
        byKey.clear();
        ordinals.clear();
        bytes.clear();
        stream.clear();
        haveView = false;
        split = false;
        row = -1;
        field0 = 0;
    }
};

Frame g_frames[3];
Frame* g_rec = &g_frames[0];    // being recorded (the live frame)
Frame* g_cur = &g_frames[1];    // the latest whole frame k
Frame* g_prev = &g_frames[2];   // k - 1
std::mutex g_streamLock;

bool g_on = false;
bool g_recording = false;
int g_rateHz = 0;
int g_n = 0;          // presents per 2-field span
int g_plant = 0;      // 1 no_interp, 2 calcmatrix, 3 held_particles, 4 no_wrap, 5 ordinal_pairs, 6 elementwise_rot
int g_nextJ = 1;      // the next slot of the current span
bool g_haveCur = false;
uint32_t g_lastField0 = 0;
FILE* g_log = nullptr;
int g_ahead = 1;   // the slots queued ahead (FFCC_FR_AHEAD; frame_rate.h ahead())
int g_queue = 3;   // the frames in flight with the slots queued ahead (FFCC_FR_QUEUE; Aurora patch 0071)
bool g_presentEarly = true;   // the present pass prepared ahead (FFCC_FR_PRESENT_EARLY; patch 0071)

void (*g_camera)(float out[12]) = nullptr;
void (*g_plantCalc)() = nullptr;

// the draw state the wrappers see
const void* g_owner = nullptr;
int g_sub = 0;
int g_skinned = 0;
const void* g_obj = nullptr;
int g_item = -1;                  // port_fr_item
long long g_age = kNoAge;
const void* g_prog = nullptr;     // port_fr_prog
bool g_w9 = false;               // the loads that follow are keyed by a game-side hook
uint32_t g_gen = 0;              // the owner's birth (port_fr_particle), part of the key
const void* g_texSrc = nullptr;  // port_fr_tex_src: what the next texture matrix is for, part of its key
const void* g_texRecv = nullptr;   // ... and what it falls on
const float* g_castMap = nullptr;   // port_fr_shadow_tex: the next texture matrix's parts
const float* g_castWorld = nullptr;
float g_castParts[3][12];          // port_fr_shadow_parts: map 0, map 1, the receiver's own
bool g_inShadow = false;         // port_fr_shadow_view: the shadow map is being drawn
uint32_t g_births = 0;
std::unordered_map<const void*, uint32_t> g_born;   // a particle object's birth, by address
bool g_persp = true;
bool g_fullVp = true;

// a replay's state
double g_t = 1.0;
bool g_hold = true;       // the span is held (no previous frame, a cut, the plant)
float g_camCorr[12];      // V_t V_k^-1
bool g_haveCorr = false;
int g_pendMtx = -1;
int g_pendDbg = -1;
int g_pendArr[2] = {-1, -1};   // POS, NRM
uint8_t g_xfOut[16 * 4];
std::vector<uint8_t> g_blend;   // blended skin arrays of this replay
std::vector<uint32_t> g_blendOff;   // per cur rec: offset in g_blend + 1 (0: none)

struct Counters {
    long long spans, presents, whole, between, late, held_spans, cuts, tag_mismatch, replay_refused, split_streams,
        blended, snapped, corrected, held, skin_blended, skin_held, loads, refs, dropped, rotated, restores,
        replayed_frames, lights, loops_held, skipped_late, rests, rest_spans;
} g_c;
bool g_spanNew = true;   // no slot of the current span drawn yet (its first may have been skipped)
struct SpanAudit {
    long long blended = 0, moved = 0, snapped = 0, corrected = 0, held = 0, skin_blended = 0, skin_moved = 0;
} g_span;
// What should move in this span, from the two frames alone (never from what a replay did, so a
// replay that moves nothing is caught): main-camera position matrices matched and changed, skinned
// arrays matched and changed, the camera changed
struct Movers {
    long long cam_pos = 0, skin = 0;
    int camera = 0;
} g_movers;

Movers span_movers() {
    Movers m;
    for (const Rec& r : g_cur->recs) {
        const auto it = g_prev->byKey.find(r.key);
        if (it == g_prev->byKey.end()) continue;
        const Rec& p = g_prev->recs[it->second];
        if (p.kind != r.kind) continue;
        if (r.kind == K_POS && r.cam && std::memcmp(p.w, r.w, 48) != 0) ++m.cam_pos;
        if ((r.kind == K_SKINPOS) && p.len == r.len &&
            std::memcmp(g_prev->bytes.data() + p.off, g_cur->bytes.data() + r.off, r.len) != 0)
            ++m.skin;
    }
    m.camera = (g_prev->haveView && g_cur->haveView && std::memcmp(g_prev->view, g_cur->view, sizeof g_cur->view) != 0) ? 1 : 0;
    return m;
}

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void put_be32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
float f_of(uint32_t w) {
    float f;
    std::memcpy(&f, &w, 4);
    return f;
}
uint32_t w_of(float f) {
    uint32_t w;
    std::memcpy(&w, &f, 4);
    return w;
}

uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

bool on_stack(const void* p) {
    char probe;
    const auto a = reinterpret_cast<uintptr_t>(p), s = reinterpret_cast<uintptr_t>(&probe);
    return (a > s ? a - s : s - a) < (1u << 20);
}

void tap(const uint8_t* data, uint32_t size, void*) {
    if (!g_recording) return;
    std::lock_guard<std::mutex> lock(g_streamLock);
    g_rec->stream.insert(g_rec->stream.end(), data, data + size);
}

// one tagged load: its record in the frame being recorded, then the tag into the FIFO
Rec* add(Kind kind, uint32_t slot, const void* site) {
    uint64_t base = mix(mix(mix(mix(mix(reinterpret_cast<uintptr_t>(g_owner), uint64_t(g_sub)),
                                    reinterpret_cast<uintptr_t>(g_obj)),
                                uint64_t(kind) << 32 | slot),
                            reinterpret_cast<uintptr_t>(site)),
                        uint64_t(g_gen) << 32 | uint32_t(g_item));
    if (kind == K_TEX && g_texSrc) base = mix(mix(base, reinterpret_cast<uintptr_t>(g_texSrc)), reinterpret_cast<uintptr_t>(g_texRecv));
    const uint32_t ord = g_rec->ordinals[base]++;
    Rec r{};
    r.key = mix(base, ord);
    r.base = base;
    r.kind = kind;
    r.cam = (g_persp && g_fullVp) ? 1 : 0;
    r.owner = g_owner;
    r.obj = g_obj;
    r.site = site;
    r.sub = g_sub;
    r.ord = ord;
    r.age = g_age;
    r.item = g_item;
    r.prog = g_prog;
    r.w9 = g_w9 ? 1 : 0;
    r.slot = static_cast<uint8_t>(slot);
    r.cast = -1;
    r.shadow = g_inShadow;
    const uint32_t id = static_cast<uint32_t>(g_rec->recs.size());
    g_rec->recs.push_back(r);
    g_rec->byKey.emplace(r.key, id);
    GXAuroraPortTag(id);
    ++g_c.loads;
    return &g_rec->recs.back();
}

// a matrix load's words are in: is it the same matrix as the others under its key (Same)
void note_same(const Rec& r) {
    const uint32_t id = static_cast<uint32_t>(&r - g_rec->recs.data());
    const auto note = [&](std::unordered_map<uint64_t, Same>& m, uint64_t k) {
        const auto [it, fresh] = m.try_emplace(k, Same{id, true});
        if (fresh || !it->second.all) return;
        const Rec& f = g_rec->recs[it->second.first];
        it->second.all = f.n == r.n && !std::memcmp(f.w, r.w, r.n * 4u);
    };
    note(g_rec->same, r.base);
    if (r.kind == K_TEX) note(g_rec->sameSite, mix(reinterpret_cast<uintptr_t>(r.site), r.slot));
}

// --- blending ------------------------------------------------------------------------------------
// a 3x4 affine (row-major) a x b
void mul34(const float* a, const float* b, float* o) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            float v = a[r * 4 + 0] * b[0 * 4 + c] + a[r * 4 + 1] * b[1 * 4 + c] + a[r * 4 + 2] * b[2 * 4 + c];
            if (c == 3) v += a[r * 4 + 3];
            o[r * 4 + c] = v;
        }
    }
}
// the inverse of a rigid 3x4 (rotation + translation)
void inv_rigid(const float* m, float* o) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) o[r * 4 + c] = m[c * 4 + r];
    for (int r = 0; r < 3; ++r) o[r * 4 + 3] = -(o[r * 4 + 0] * m[3] + o[r * 4 + 1] * m[7] + o[r * 4 + 2] * m[11]);
}
float lerp(float a, float b, double t) { return static_cast<float>(a + (b - a) * t); }

// The previous frame's word i of a load, as blended toward the current one. A texture matrix's
// translation that moved by a whole number of texture repeats is a scroll that wrapped (
// CMaterialMan::SetShadow's scrolling map shadows step from 1.9 to 0.9 every so often in the dungeon,
// row 3,253); blended straight, the in-between frames slid the texture back across most of a repeat
// (a flicker); the repeat is taken off instead, so the scroll goes on smoothly
float prev_word(const Rec& p, const Rec& r, int i) {
    const float a = f_of(p.w[i]);
    if (r.kind != K_TEX || i % 4 != 3 || g_plant == 4) return a;
    const float d = f_of(r.w[i]) - a;
    const float k = std::nearbyint(d);
    return (k != 0.0f && std::fabs(d - k) < 0.02f) ? a + k : a;
}

// a jump between the two frames' values: no blend (Ship of Harkinian snaps the same way). Relative
// to the matrix's own scale (the game's model matrices carry scale): the basis moving by more than
// a quarter of its size (about a 15-degree turn), the translation by more than 200 units plus a
// quarter of its length
bool jump(const Rec& a, const Rec& b) {
    switch (a.kind) {
    case K_POS:
    case K_NRM:
    case K_TEX: {
        const int cols = a.kind == K_NRM ? 3 : 4;
        const int rows = a.n / cols;
        float scale = 0.0f, tlen = 0.0f;
        for (int r = 0; r < rows; ++r)
            for (int c = 0; c < 3; ++c)
                scale = std::fmax(scale, std::fmax(std::fabs(f_of(a.w[r * cols + c])), std::fabs(f_of(b.w[r * cols + c]))));
        if (cols == 4)
            for (int r = 0; r < rows; ++r)
                tlen = std::fmax(tlen, std::fmax(std::fabs(f_of(a.w[r * 4 + 3])), std::fabs(f_of(b.w[r * 4 + 3]))));
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                const float d = std::fabs(prev_word(a, b, r * cols + c) - f_of(b.w[r * cols + c]));
                if (c == 3 ? d > (a.kind == K_TEX ? 0.25f * tlen + 0.5f : 200.0f + 0.25f * tlen) : d > 0.25f * scale + 1e-6f)
                    return true;
            }
        }
        return false;
    }
    case K_PROJ:
        if (a.w[6] != b.w[6]) return true;
        for (int i = 0; i < 6; ++i) {
            const float x = f_of(a.w[i]), y = f_of(b.w[i]);
            if (std::fabs(x - y) > 0.2f * std::fmax(std::fabs(x), std::fabs(y)) + 1e-6f) return true;
        }
        return false;
    default:
        return true;
    }
}

// --- rotations ------------------------------------------------------------------------------------
// The circle under a character looked choppy when
// it spun quickly, and fine in slower turns. Blended element by element, a basis
// moving more than a quarter of its size between two logic frames (sin 14.5 deg) was a jump: a quick turn
// (the character faces the stick at once) held the ring's matrix at the logic rate, 30 Hz, while the body's
// skinned vertices were blended. Under that, element-wise blending also shrinks a turning basis (a 14-degree
// turn's midpoint is 0.99 long). So a matrix whose basis is a rotation times a scale per axis, in both frames,
// is blended as one: the rotation slerped (shortest way), each axis's scale and the translation lerped; a
// jump only for a turn over kMaxTurn in one logic frame (a cut, a teleport, a 180-degree flip), a scale that
// moved by a quarter, or the translation's rule. Anything else (shear: some texture matrices, billboards)
// keeps the element-wise rule. FFCC_FR_PLANT=elementwise_rot: the old rule for every matrix (the control).
constexpr double kMaxTurn = 2.0943951;   // 120 degrees in one logic frame
enum { kNotRigid = 0, kRigidBlended = 1, kRigidJump = 2 };

struct Basis {
    double u[3][3];   // u[j]: axis j's unit vector (a column of the 3x3)
    double s[3];      // its length (negative on axis 0 when the basis is a reflection)
};

bool basis_of(const Rec& m, int cols, Basis& b) {
    for (int j = 0; j < 3; ++j) {
        double len = 0.0;
        for (int i = 0; i < 3; ++i) len += double(f_of(m.w[i * cols + j])) * f_of(m.w[i * cols + j]);
        len = std::sqrt(len);
        if (!(len > 1e-6)) return false;
        b.s[j] = len;
        for (int i = 0; i < 3; ++i) b.u[j][i] = f_of(m.w[i * cols + j]) / len;
    }
    for (int a = 0; a < 3; ++a)
        for (int c = a + 1; c < 3; ++c)
            if (std::fabs(b.u[a][0] * b.u[c][0] + b.u[a][1] * b.u[c][1] + b.u[a][2] * b.u[c][2]) > 0.01) return false;
    const double det = b.u[0][0] * (b.u[1][1] * b.u[2][2] - b.u[1][2] * b.u[2][1]) -
                       b.u[0][1] * (b.u[1][0] * b.u[2][2] - b.u[1][2] * b.u[2][0]) +
                       b.u[0][2] * (b.u[1][0] * b.u[2][1] - b.u[1][1] * b.u[2][0]);
    if (det < 0.0) {   // a reflection: axis 0 flipped into the scale, so u is a rotation
        b.s[0] = -b.s[0];
        for (int i = 0; i < 3; ++i) b.u[0][i] = -b.u[0][i];
    }
    return true;
}

// the rotation R (R[i][j] = u[j][i]) as a unit quaternion (w, x, y, z)
void quat_of(const Basis& b, double q[4]) {
    const double m00 = b.u[0][0], m11 = b.u[1][1], m22 = b.u[2][2];
    const double m01 = b.u[1][0], m02 = b.u[2][0], m10 = b.u[0][1], m12 = b.u[2][1], m20 = b.u[0][2], m21 = b.u[1][2];
    const double tr = m00 + m11 + m22;
    if (tr > 0.0) {
        const double s = std::sqrt(tr + 1.0) * 2.0;
        q[0] = 0.25 * s, q[1] = (m21 - m12) / s, q[2] = (m02 - m20) / s, q[3] = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        const double s = std::sqrt(1.0 + m00 - m11 - m22) * 2.0;
        q[0] = (m21 - m12) / s, q[1] = 0.25 * s, q[2] = (m01 + m10) / s, q[3] = (m02 + m20) / s;
    } else if (m11 > m22) {
        const double s = std::sqrt(1.0 + m11 - m00 - m22) * 2.0;
        q[0] = (m02 - m20) / s, q[1] = (m01 + m10) / s, q[2] = 0.25 * s, q[3] = (m12 + m21) / s;
    } else {
        const double s = std::sqrt(1.0 + m22 - m00 - m11) * 2.0;
        q[0] = (m10 - m01) / s, q[1] = (m02 + m20) / s, q[2] = (m12 + m21) / s, q[3] = 0.25 * s;
    }
    const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int i = 0; i < 4; ++i) q[i] /= n;
}

// out (the load's n words) blended between p and r at t, as above; kNotRigid leaves out alone
int rigid_blend(const Rec& p, const Rec& r, double t, float* out) {
    if (g_plant == 6 || (r.kind != K_POS && r.kind != K_NRM) || p.n != r.n) return kNotRigid;
    const int cols = r.kind == K_NRM ? 3 : 4;
    if (r.n != 3 * cols) return kNotRigid;
    Basis a{}, b{};
    if (!basis_of(p, cols, a) || !basis_of(r, cols, b)) return kNotRigid;
    if ((a.s[0] < 0.0) != (b.s[0] < 0.0)) return kRigidJump;   // a reflection came or went
    for (int j = 0; j < 3; ++j)
        if (std::fabs(b.s[j] - a.s[j]) > 0.25 * std::fmax(std::fabs(a.s[j]), std::fabs(b.s[j]))) return kRigidJump;
    if (cols == 4) {   // the translation's rule (jump's)
        double tlen = 0.0;
        for (int i = 0; i < 3; ++i) tlen = std::fmax(tlen, std::fmax(std::fabs(f_of(p.w[i * 4 + 3])), std::fabs(f_of(r.w[i * 4 + 3]))));
        for (int i = 0; i < 3; ++i)
            if (std::fabs(f_of(p.w[i * 4 + 3]) - f_of(r.w[i * 4 + 3])) > 200.0 + 0.25 * tlen) return kRigidJump;
    }
    double qa[4], qb[4];
    quat_of(a, qa);
    quat_of(b, qb);
    double d = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
    if (d < 0.0) {   // the shortest way round
        d = -d;
        for (int i = 0; i < 4; ++i) qb[i] = -qb[i];
    }
    const double ang = 2.0 * std::acos(std::fmin(1.0, d));
    if (ang > kMaxTurn) return kRigidJump;
    double q[4];
    if (d > 0.9995) {   // nearly the same: lerp, normalised
        double n = 0.0;
        for (int i = 0; i < 4; ++i) q[i] = qa[i] + (qb[i] - qa[i]) * t, n += q[i] * q[i];
        n = std::sqrt(n);
        for (int i = 0; i < 4; ++i) q[i] /= n;
    } else {
        const double th = std::acos(d), sn = std::sin(th);
        const double wa = std::sin((1.0 - t) * th) / sn, wb = std::sin(t * th) / sn;
        for (int i = 0; i < 4; ++i) q[i] = wa * qa[i] + wb * qb[i];
    }
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    const double R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                            {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                            {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}};
    for (int j = 0; j < 3; ++j) {
        const double s = a.s[j] + (b.s[j] - a.s[j]) * t;
        for (int i = 0; i < 3; ++i) out[i * cols + j] = static_cast<float>(R[i][j] * s);
    }
    if (cols == 4)
        for (int i = 0; i < 3; ++i) out[i * 4 + 3] = lerp(f_of(p.w[i * 4 + 3]), f_of(r.w[i * 4 + 3]), t);
    return kRigidBlended;
}

// The same item in both frames: no age, or an age that did not go back. A particle object the game
// recycles starts young again (its graphId from 0, a MegaBirth particle's life from the top), so it is
// never paired with what the slot held before; a loop's reset holds the span once. (An exact
// "born in the same logic frame" test was tried first: looping effects hold their graphId at the
// loop's end, so the persistent ones, the chalice's ring among them, never matched.)
bool same_item(const Rec& p, const Rec& r) {
    if (p.age == kNoAge || r.age == kNoAge) return p.age == r.age;
    return r.age >= p.age;
}

// Loads told apart only by their ordinal (several loads under one key in a frame) pair up by order,
// which is right only while the same set is drawn: when the count under the key changed, one was added
// or dropped and every later one would pair with its neighbour (inferred, not traced: an
// owner-less scrolled texture or a particle's sub-draw paired with another object's as the set drawn
// changes while moving, the chalice ring's flicker) -- none of them is blended that span
bool same_count(const Rec& p, const Rec& r) {
    const auto a = g_prev->ordinals.find(p.base), b = g_cur->ordinals.find(r.base);
    return a != g_prev->ordinals.end() && b != g_cur->ordinals.end() && a->second == b->second;
}

// The one matrix every load under the key had, in both frames (Same); the count under it doesn't matter then
const Rec* same_of(const std::unordered_map<uint64_t, Same>& a, const std::unordered_map<uint64_t, Same>& b, uint64_t k) {
    const auto p = a.find(k), r = b.find(k);
    return p != a.end() && r != b.end() && p->second.all && r->second.all ? &g_prev->recs[p->second.first] : nullptr;
}

// A looping effect's age goes back at each loop while its object lives on (same birth, the key). Tipa's crystals
// loop every 3 logic frames: held at each loop, they shook ten times a second whenever the camera moved
// (2026-12-23). A loop is blended when its object stands still in the world, and held when it jumps back
// to its start. The object's position matrix decides, for the loads that follow it too
constexpr float kLoopStill = 8.0f;   // units in one logic frame
const void* g_loopOwner = nullptr;
bool g_loopStill = true;

bool loop_still(const Rec& p, const Rec& r) {
    if (r.owner != g_loopOwner) g_loopOwner = r.owner, g_loopStill = true;
    if (r.kind == K_POS && g_prev->haveView && g_cur->haveView) {
        float ia[12], ib[12], d2 = 0.0f;
        inv_rigid(g_prev->view, ia);
        inv_rigid(g_cur->view, ib);
        for (int i = 0; i < 3; ++i) {
            float a = ia[i * 4 + 3], b = ib[i * 4 + 3];
            for (int c = 0; c < 3; ++c) a += ia[i * 4 + c] * f_of(p.w[c * 4 + 3]), b += ib[i * 4 + c] * f_of(r.w[c * 4 + 3]);
            d2 += (a - b) * (a - b);
        }
        g_loopStill = d2 <= kLoopStill * kLoopStill;
    }
    if (!g_loopStill) ++g_c.loops_held;
    return g_loopStill;
}

const Rec* prev_of(const Rec& r) {
    const auto it = g_prev->byKey.find(r.key);
    const Rec* p = it == g_prev->byKey.end() ? nullptr : &g_prev->recs[it->second];
    if (g_plant == 5) return (p && p->kind == r.kind && p->n == r.n && same_item(*p, r)) ? p : nullptr;   // the control
    if (p && !same_count(*p, r)) p = nullptr;
    if (!p && g_plant != 7 && r.kind != K_PROJ) p = same_of(g_prev->same, g_cur->same, r.base);
    if (!p && g_plant != 7 && r.kind == K_TEX)
        p = same_of(g_prev->sameSite, g_cur->sameSite, mix(reinterpret_cast<uintptr_t>(r.site), r.slot));
    if (!p || p->kind != r.kind || p->n != r.n) return nullptr;
    if (same_item(*p, r)) return p;
    // a particle inside an effect (port_fr_item) that is young again is another one; the effect itself loops
    return g_plant != 7 && r.item < 0 && loop_still(*p, r) ? p : nullptr;
}

// the camera: a cut when it turns or moves too far in one logic frame (the whole span is held)
bool camera_cut() {
    if (!g_prev->haveView || !g_cur->haveView) return true;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            if (std::fabs(g_prev->view[r * 4 + c] - g_cur->view[r * 4 + c]) > 0.3f) return true;
    float ia[12], ib[12];
    inv_rigid(g_prev->view, ia);
    inv_rigid(g_cur->view, ib);
    const float dx = ia[3] - ib[3], dy = ia[7] - ib[7], dz = ia[11] - ib[11];
    return dx * dx + dy * dy + dz * dz > 150.0f * 150.0f;
}

// --- the lights ----------------------------------------------------------------------------------
// The game gives GX its lights in view space, so a light left as loaded stays with the logic frame's camera while
// everything it lights moves with the in-between's: the shading of a character flickered as the camera moved
// (2026-12-23). A light is put where a still object at its place in the world is drawn in this
// in-between (the position matrices' blend); one that moves in the world, from where it was.
constexpr float kLightMove = 12.0f;      // the farthest a light moves in the world in one logic frame, in units
constexpr float kLightFar = 50000.0f;    // past it a light is a direction (the game's 100,000, GX's specular ones)

void light_world(const Frame& f, const Rec& r, float w[3]) {
    float inv[12];
    inv_rigid(f.view, inv);
    for (int i = 0; i < 3; ++i)
        w[i] = inv[i * 4 + 0] * f_of(r.w[0]) + inv[i * 4 + 1] * f_of(r.w[1]) + inv[i * 4 + 2] * f_of(r.w[2]) + inv[i * 4 + 3];
}

const uint8_t* blend_light(const Rec& r, const uint8_t* data) {
    if (g_plant == 7 || !g_prev->haveView || !g_cur->haveView) return nullptr;
    const float* a = g_prev->view;
    const float* b = g_cur->view;
    const float t = static_cast<float>(g_t);
    const float len = std::sqrt(f_of(r.w[0]) * f_of(r.w[0]) + f_of(r.w[1]) * f_of(r.w[1]) + f_of(r.w[2]) * f_of(r.w[2]));
    const bool distant = len > kLightFar;
    float pos[3], dir[3];
    // a direction of view k, in this in-between's view
    const auto turn = [&](const float* v, float* o) {
        float n = 0.0f;
        for (int i = 0; i < 3; ++i) {
            const float w[3] = {b[0] * v[0] + b[4] * v[1] + b[8] * v[2], b[1] * v[0] + b[5] * v[1] + b[9] * v[2],
                                b[2] * v[0] + b[6] * v[1] + b[10] * v[2]};
            o[i] = (a[i * 4 + 0] * w[0] + a[i * 4 + 1] * w[1] + a[i * 4 + 2] * w[2]) * (1.0f - t) + v[i] * t;
            n += o[i] * o[i];
        }
        const float s = std::sqrt((v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) / std::fmax(n, 1e-20f));
        for (int i = 0; i < 3; ++i) o[i] *= s;
    };
    const float p1[3] = {f_of(r.w[0]), f_of(r.w[1]), f_of(r.w[2])}, d1[3] = {f_of(r.w[3]), f_of(r.w[4]), f_of(r.w[5])};
    if (distant) {
        turn(p1, pos);
    } else {
        float now[3], from[3];
        light_world(*g_cur, r, now);
        std::memcpy(from, now, sizeof from);
        float best = kLightMove * kLightMove;
        for (uint32_t id : g_prev->lights) {
            float was[3];
            light_world(*g_prev, g_prev->recs[id], was);
            const float d2 = (was[0] - now[0]) * (was[0] - now[0]) + (was[1] - now[1]) * (was[1] - now[1]) +
                             (was[2] - now[2]) * (was[2] - now[2]);
            if (d2 < best) best = d2, std::memcpy(from, was, sizeof from);
        }
        for (int i = 0; i < 3; ++i) {
            const float v0 = a[i * 4 + 0] * from[0] + a[i * 4 + 1] * from[1] + a[i * 4 + 2] * from[2] + a[i * 4 + 3];
            pos[i] = v0 + (p1[i] - v0) * t;
        }
    }
    // a specular light (GXInitSpecularDir: toward the light x GX_LARGE_NUMBER) holds the half-angle toward the eye,
    // which doesn't turn with the camera: made again from the turned direction
    const auto half = [&](const float* p, float* h) {
        const float large = len > 1e12f ? 1e18f : 1048576.0f;
        const float v[3] = {p[0] / large, p[1] / large, p[2] / large + 1.0f};
        const float n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (int i = 0; i < 3; ++i) h[i] = n > 1e-6f ? v[i] / n : d1[i];
    };
    turn(d1, dir);
    if (distant) {
        float h[3];
        half(p1, h);
        if (std::fabs(h[0] - d1[0]) + std::fabs(h[1] - d1[1]) + std::fabs(h[2] - d1[2]) < 0.01f) half(pos, dir);
    }
    std::memcpy(g_xfOut, data, 10 * 4);   // the padding, the colour and the attenuation as loaded
    for (int i = 0; i < 3; ++i) put_be32(g_xfOut + 4 * (10 + i), w_of(pos[i])), put_be32(g_xfOut + 4 * (13 + i), w_of(dir[i]));
    ++g_c.lights;
    return g_xfOut;
}

// --- the replay hooks ----------------------------------------------------------------------------
void hook_tag(uint32_t id, void*) {
    if (ffcc::photo::is_tag(id)) return;   // the order tags (port/p5/photo.h), in the frame photo mode froze
    if (id >= g_cur->recs.size()) {
        ++g_c.tag_mismatch;
        return;
    }
    const Rec& r = g_cur->recs[id];
    if (r.kind == K_SKINPOS || r.kind == K_SKINNRM) g_pendArr[r.kind == K_SKINNRM] = static_cast<int>(id);
    else g_pendMtx = static_cast<int>(id);
}

// The full-screen shadow map is drawn by its own camera, which the game fits around the characters on screen: its
// place and width jump as one walks in or out of view. An in-between drawn from a blend of two such cameras, with the
// receivers' matrices blended (or held) by their own rule, put the shadows off their owners' feet (Tipa,
// 2026-12-23). So an in-between keeps the current frame's shadow camera: a caster's previous matrix is carried into
// that camera, and a receiver's shadow matrix is the current map's after the receiver's own blended matrix.
Rec g_carried;

const Rec* carried_caster(const Rec& p) {
    float inv[12], m[12], pw[12], o[12];
    inv_rigid(g_prev->shadowView, inv);
    mul34(g_cur->shadowView, inv, m);
    for (int i = 0; i < 12; ++i) pw[i] = f_of(p.w[i]);
    mul34(m, pw, o);
    g_carried = p;
    for (int i = 0; i < 12; ++i) g_carried.w[i] = w_of(o[i]);
    return &g_carried;
}

const uint8_t* receiver(const Rec& r) {
    const Cast& c = g_cur->casts[r.cast];
    const Rec* p = prev_of(r);
    if (!p || p->cast < 0) return nullptr;
    const float* a = g_prev->casts[p->cast].world;
    if (!std::memcmp(a, c.world, sizeof c.world)) return nullptr;   // it stands still: as loaded
    float w[12], o[12];
    for (int i = 0; i < 12; ++i) {
        if (std::fabs(a[i] - c.world[i]) > (i % 4 == 3 ? 200.0f : 0.5f)) return nullptr;   // another place
        w[i] = lerp(a[i], c.world[i], g_t);
    }
    mul34(c.map, w, o);
    for (int i = 0; i < 12; ++i) put_be32(g_xfOut + 4 * i, w_of(o[i]));
    ++g_c.blended;
    ++g_span.blended;
    ++g_span.moved;
    return g_xfOut;
}

const uint8_t* hook_xf(uint32_t addr, uint32_t count, const uint8_t* data, void*) {
    if (g_pendMtx < 0) return nullptr;
    const Rec& r = g_cur->recs[g_pendMtx];
    g_pendDbg = g_pendMtx;
    g_pendMtx = -1;
    if (r.kind == K_LIGHT) {
        bool ok = count == 16 && addr == 0x600u + r.slot * 0x10u;
        for (int i = 0; ok && i < 6; ++i) ok = be32(data + 4 * (10 + i)) == r.w[i];
        if (!ok) ++g_c.tag_mismatch;
        return ok && !g_hold ? blend_light(r, data) : nullptr;
    }
    bool same = count == r.n;
    for (uint32_t i = 0; same && i < count; ++i) same = be32(data + 4 * i) == r.w[i];
    if (!same) {   // the load is not the one the tag names: never substituted
        ++g_c.tag_mismatch;
        return nullptr;
    }
    (void)addr;
    if (g_hold) return nullptr;
    if (g_plant != 7) {
        if (r.cast >= 0) return receiver(r);
        if (r.shadow && r.kind == K_PROJ) return nullptr;
    }
    float out[12];
    // only a load with an owner (a character mesh, an object's own matrix) or a projection is
    // matched across frames: a key made of a call site and an ordinal alone pairs different objects
    // when the set drawn changes (particles: measured, 1.2 M far moves in 300 frames); those are
    // moved with the camera instead
    // Texture matrices are matched by call site and ordinal too: many map from view-space positions
    // (the full-screen shadow, light and environment maps carry V^-1), so a held one under a
    // camera-corrected position matrix samples the wrong place (measured: the dungeon floor white
    // in every in-between frame); a mismatched pair is caught by the snap
    const Rec* p = (r.owner || r.obj || r.kind == K_PROJ || r.kind == K_TEX) ? prev_of(r) : nullptr;
    if (g_plant == 3 && r.w9 && (r.kind == K_POS || r.kind == K_NRM)) p = nullptr;   // the control
    if (p && r.shadow && r.kind == K_POS && g_plant != 7)
        p = p->shadow && g_prev->haveShadow && g_cur->haveShadow ? carried_caster(*p) : nullptr;
    {   // FFCC_FR_HOLD_PROG=RVA[,RVA...] (a diagnostic): the loads of these particle programs held
        static const std::vector<uintptr_t> holdProgs = [] {
            std::vector<uintptr_t> v;
            if (const char* e = env("FFCC_FR_HOLD_PROG"))
                for (const char* s = e; *s;) {
                    char* end = nullptr;
                    v.push_back(std::strtoull(s, &end, 16));
                    s = (*end == ',') ? end + 1 : end;
                    if (end == s && *s) break;
                }
            return v;
        }();
        if (p && r.prog && !holdProgs.empty()) {
            static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            for (uintptr_t h : holdProgs)
                if (reinterpret_cast<uintptr_t>(r.prog) - base == h) p = nullptr;
        }
    }
    // a rotation times a scale per axis in both frames: blended as one (the rotations section); else element-wise
    const int rigid = p ? rigid_blend(*p, r, g_t, out) : kNotRigid;
    if (p && rigid != kRigidJump && (rigid == kRigidBlended || !jump(*p, r))) {
        bool moved = false;
        for (int i = 0; i < r.n; ++i) {
            moved = moved || p->w[i] != r.w[i];
            if (rigid == kRigidBlended) continue;   // out holds the rigid blend
            if (r.kind == K_PROJ && i == 6) {
                out[i] = f_of(r.w[i]);
                continue;
            }
            out[i] = lerp(prev_word(*p, r, i), f_of(r.w[i]), g_t);
        }
        if (rigid == kRigidBlended) ++g_c.rotated;
        ++g_span.blended;
        if (moved) ++g_span.moved;
        ++g_c.blended;
        if (g_debug && r.w9 && r.kind == K_POS && g_t == 0.5 && g_cur->row >= g_debugFrom) {   // a particle's blend
            static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            float db = 0.0f, sc = 0.0f;
            for (int i = 0; i < 12; ++i) {
                if (i % 4 == 3) continue;
                db = std::fmax(db, std::fabs(f_of(p->w[i]) - f_of(r.w[i])));
                sc = std::fmax(sc, std::fabs(f_of(r.w[i])));
            }
            const float dt = std::sqrt((f_of(p->w[3]) - f_of(r.w[3])) * (f_of(p->w[3]) - f_of(r.w[3])) +
                                       (f_of(p->w[7]) - f_of(r.w[7])) * (f_of(p->w[7]) - f_of(r.w[7])) +
                                       (f_of(p->w[11]) - f_of(r.w[11])) * (f_of(p->w[11]) - f_of(r.w[11])));
            std::fprintf(g_debug, "pblend row %lld prog +%llx owner %p sub %d item %d ord %u age %lld/%lld dbasis %.2f scale %.2f dt %.1f z %.1f\n",
                         g_cur->row, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(r.prog) - base), r.owner,
                         r.sub, r.item, r.ord, p->age, r.age, db, sc, dt, f_of(r.w[11]));
        }
    } else if (r.cam && g_haveCorr && (r.kind == K_POS || r.kind == K_NRM)) {
        if (p) ++g_span.snapped, ++g_c.snapped;
        float m[12];
        if (r.kind == K_POS) {
            for (int i = 0; i < 12; ++i) m[i] = f_of(r.w[i]);
            mul34(g_camCorr, m, out);
        } else {   // 3x3: the correction's rotation
            for (int row = 0; row < 3; ++row)
                for (int c = 0; c < 3; ++c)
                    out[row * 3 + c] = g_camCorr[row * 4 + 0] * f_of(r.w[0 * 3 + c]) +
                                       g_camCorr[row * 4 + 1] * f_of(r.w[1 * 3 + c]) +
                                       g_camCorr[row * 4 + 2] * f_of(r.w[2 * 3 + c]);
        }
        ++g_span.corrected;
        ++g_c.corrected;
    } else {
        if (p) ++g_span.snapped, ++g_c.snapped;
        ++g_span.held;
        ++g_c.held;
        if (g_debug && g_t == 0.5 && g_cur->row >= g_debugFrom) {   // what stays at the logic rate (sites as module offsets)
            static const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            std::fprintf(g_debug, "held row %lld kind %d cam %d site +%llx owner %p sub %d obj %p ord %u prev %d t (%.1f %.1f %.1f) prev_t (%.1f %.1f %.1f)\n",
                         g_cur->row, r.kind, r.cam, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(r.site) - base),
                         r.owner, r.sub, r.obj, r.ord, p ? 1 : 0, r.n >= 12 ? f_of(r.w[3]) : 0.0f,
                         r.n >= 12 ? f_of(r.w[7]) : 0.0f, r.n >= 12 ? f_of(r.w[11]) : 0.0f,
                         p && p->n >= 12 ? f_of(p->w[3]) : 0.0f, p && p->n >= 12 ? f_of(p->w[7]) : 0.0f,
                         p && p->n >= 12 ? f_of(p->w[11]) : 0.0f);
        }
        return nullptr;
    }
    for (int i = 0; i < r.n; ++i) put_be32(g_xfOut + 4 * i, (r.kind == K_PROJ && i == 6) ? r.w[6] : w_of(out[i]));
    if (g_debug && r.kind == K_POS && g_cur->row >= g_debugFrom) {
        const float dx = out[3] - f_of(r.w[3]), dy = out[7] - f_of(r.w[7]), dz = out[11] - f_of(r.w[11]);
        if (dx * dx + dy * dy + dz * dz > 20.0f * 20.0f)
            std::fprintf(g_debug, "row %lld t %.2f id %d %s cam %d owner %p sub %d obj %p site %p ord %u t_k (%.1f %.1f %.1f) out (%.1f %.1f %.1f) prev %s\n",
                         g_cur->row, g_t, g_pendDbg, p && !jump(*p, r) ? "blend" : "corr", r.cam, r.owner, r.sub, r.obj,
                         r.site, r.ord, f_of(r.w[3]), f_of(r.w[7]), f_of(r.w[11]), out[3], out[7], out[11], p ? "yes" : "no");
    }
    return g_xfOut;
}

void hook_array(uint32_t attr, uint64_t* addr, uint32_t size, void*) {
    const int which = attr == GX_VA_POS ? 0 : attr == GX_VA_NRM ? 1 : -1;
    if (which < 0 || g_pendArr[which] < 0) return;
    const int id = g_pendArr[which];
    g_pendArr[which] = -1;
    const Rec& r = g_cur->recs[id];
    if (reinterpret_cast<const void*>(*addr) != r.addr || size != r.len) {
        ++g_c.tag_mismatch;
        return;
    }
    if (g_hold || !g_blendOff[id]) {
        if (!g_hold) ++g_c.skin_held;
        return;
    }
    *addr = reinterpret_cast<uint64_t>(g_blend.data() + (g_blendOff[id] - 1));
}

// the skinned arrays of this replay: big-endian s16 lerped where both frames have the mesh
void prepare_skins() {
    g_blendOff.assign(g_cur->recs.size(), 0);
    g_blend.clear();
    size_t need = 0;
    for (const Rec& r : g_cur->recs)
        if (r.kind == K_SKINPOS || r.kind == K_SKINNRM) need += r.len + 32;
    g_blend.reserve(need);   // addresses stay put while the replay reads them
    for (uint32_t id = 0; id < g_cur->recs.size(); ++id) {
        const Rec& r = g_cur->recs[id];
        if (r.kind != K_SKINPOS && r.kind != K_SKINNRM) continue;
        const auto it = g_prev->byKey.find(r.key);
        if (it == g_prev->byKey.end()) continue;
        const Rec& p = g_prev->recs[it->second];
        if (p.kind != r.kind || p.len != r.len || (r.len & 1)) continue;
        const uint8_t* a = g_prev->bytes.data() + p.off;
        const uint8_t* b = g_cur->bytes.data() + r.off;
        const size_t at = (g_blend.size() + 31) & ~size_t(31);
        g_blend.resize(at + r.len);
        uint8_t* o = g_blend.data() + at;
        bool snap = false, moved = false;
        for (uint32_t i = 0; i + 1 < r.len; i += 2) {
            const int va = int16_t(uint16_t(a[i] << 8 | a[i + 1])), vb = int16_t(uint16_t(b[i] << 8 | b[i + 1]));
            if (std::abs(va - vb) > 4096) {
                snap = true;
                break;
            }
            moved = moved || va != vb;
            const int v = static_cast<int>(std::lround(va + (vb - va) * g_t));
            o[i] = uint8_t(uint16_t(int16_t(v)) >> 8);
            o[i + 1] = uint8_t(v);
        }
        if (snap) {
            g_blend.resize(at);
            continue;
        }
        g_blendOff[id] = static_cast<uint32_t>(at + 1);
        ++g_span.skin_blended;
        ++g_c.skin_blended;
        if (moved) ++g_span.skin_moved;
    }
}

// --- the rate rule ----------------------------------------------------
// The presenter draws n slots per logic frame (a 2-field span), the last the whole frame, so its rates are
// 29.97 x n Hz: 59.94 (n 2), 89.91 (3), 119.88 (4), 149.85 (5). `auto`:
// as many slots as the display's refresh holds, at least 2 (the minimum, 60) and at most 4 (the cap,
// 120): 60-75 Hz -> 2 (59.94), 90-100 Hz -> 3 (89.91), 120 Hz and above (144, 165, 240, 360) -> 4 (119.88). On a
// fixed 144 or 165 Hz screen 119.88 isn't an even divisor: chosen for the
// doubled motion (an even share would give 144 -> 72 Hz -> 2 slots). `display` is the uncapped value (experimental): the
// refresh's nearest whole slot count (144 -> 5, 149.85 Hz). `60` and `120` are 2 and 4 slots on any display (on a
// VRR screen, choose 120).
constexpr double kSpanS = 2.0 * 1001.0 / 60000.0;   // a logic frame, in seconds
constexpr double kCapHz = 120.0;
constexpr int kMinSlots = 2, kMaxSlots = 4;

struct Resolved {
    double target = 0.0;   // the rule's rate (Hz); 0: off
    int n = 0;             // slots per span (the pacer's rate: n / kSpanS)
};

// auto's rate: the display's refresh, capped at 120
double capped_target(double hz) {
    if (hz <= 1.0) return 60.0;   // the display's rate unknown
    return hz < kCapHz ? hz : kCapHz;
}

// as many slots as fit in hz, never more, between kMinSlots and kMaxSlots
int slots_at_most(double hz) {
    const int n = static_cast<int>(std::floor(hz * kSpanS + 0.01));   // 120 Hz: 4.004 -> 4; 75 Hz: 2.50 -> 2
    return n < kMinSlots ? kMinSlots : n > kMaxSlots ? kMaxSlots : n;
}

// v: the option's value; display_hz: SDL's refresh (0 unknown); a test hook's display rate (dhz_env, <0: none)
Resolved resolve(const std::string& v, double display_hz, bool headless, double dhz_env) {
    Resolved r;
    if (v == "60") r.target = 60.0, r.n = 2;
    if (v == "120") r.target = 120.0, r.n = 4;
    if (v == "auto" || v == "display") {
        double hz = display_hz;
#if defined(__ANDROID__)
        if (v == "auto") hz = 60.0;   // a phone's 120 Hz screen says nothing about what it can draw (uneven 85 a second, 2026-12-31)
#endif
        if (dhz_env >= 0.0) hz = dhz_env;
        else if (headless) return r;   // headless resolves auto to the original
        if (v == "auto") {
            r.target = capped_target(hz);
            r.n = slots_at_most(r.target);
        } else {
            r.target = hz > 1.0 ? hz : 60.0;
            r.n = static_cast<int>(std::lround(r.target * kSpanS));
            if (r.n < 2) r.n = 2;
        }
    }
    return r;
}

double display_env() {
    const char* d = env("FFCC_FR_DISPLAY_HZ");
    return d ? std::atof(d) : -1.0;
}

}  // namespace

// --- the game side ---------------------------------------------------------------------------------
extern "C" {

void port_fr_load_pos_mtx(const void* m, uint32_t id) {
    if (g_recording) {
        Rec* r = add(K_POS, id, __builtin_return_address(0));
        r->n = 12;
        std::memcpy(r->w, m, 48);
        note_same(*r);
    }
    (GXLoadPosMtxImm)(m, id);
}

void port_fr_load_nrm_mtx(const void* m, uint32_t id) {
    if (g_recording) {
        Rec* r = add(K_NRM, id, __builtin_return_address(0));
        r->n = 9;
        const uint32_t* s = static_cast<const uint32_t*>(m);
        const int at[9] = {0, 1, 2, 4, 5, 6, 8, 9, 10};
        for (int i = 0; i < 9; ++i) r->w[i] = s[at[i]];
        note_same(*r);
    }
    (GXLoadNrmMtxImm)(m, id);
}

void port_fr_load_tex_mtx(const void* m, uint32_t id, int type) {
    if (g_recording) {
        Rec* r = add(K_TEX, id, __builtin_return_address(0));
        r->n = type == GX_MTX2x4 ? 8 : 12;
        std::memcpy(r->w, m, r->n * 4u);
        if (g_castMap && r->n == 12) {
            r->cast = static_cast<int32_t>(g_rec->casts.size());
            Cast c;
            std::memcpy(c.map, g_castMap, sizeof c.map);
            std::memcpy(c.world, g_castWorld, sizeof c.world);
            g_rec->casts.push_back(c);
        }
        note_same(*r);
    }
    g_texSrc = nullptr;
    g_castMap = nullptr;
    (GXLoadTexMtxImm)(m, id, static_cast<GXTexMtxType>(type));
}

void GXGetLightDir(const GXLightObj* light, float* nx, float* ny, float* nz);   // Aurora's, in no header

void port_fr_load_light(const void* light, uint32_t id) {
    if (g_recording) {
        Rec* r = add(K_LIGHT, id ? static_cast<uint32_t>(__builtin_ctz(id)) : 0, __builtin_return_address(0));
        const auto* l = static_cast<const GXLightObj*>(light);
        float v[6];
        GXGetLightPos(l, &v[0], &v[1], &v[2]);
        GXGetLightDir(l, &v[3], &v[4], &v[5]);
        for (int i = 0; i < 3; ++i) v[3 + i] = -v[3 + i];   // GX keeps the direction negated; the words as loaded
        r->n = 6;
        std::memcpy(r->w, v, sizeof v);
        bool known = false;
        for (uint32_t k : g_rec->lights) known = known || !std::memcmp(g_rec->recs[k].w, r->w, 12);
        if (!known && g_rec->lights.size() < 64) g_rec->lights.push_back(static_cast<uint32_t>(r - g_rec->recs.data()));
    }
    (GXLoadLightObjImm)(static_cast<GXLightObj*>(const_cast<void*>(light)), static_cast<GXLightID>(id));
}

// The receiver: a map shadow's matrices were told apart by order alone, so when one thing left the screen in the frame
// another came on, the ones between them took their neighbours' shade for a frame, a flash of up to half the shadow's
// texture (Tipa's plants and villagers, 2026-12-24)
void port_fr_tex_src(const void* src, const void* receiver) {
    g_texSrc = src;
    g_texRecv = g_owner || g_plant == 7 ? nullptr : receiver;
}

void port_fr_shadow_view(const void* view) {
    g_inShadow = view != nullptr;
    if (view && g_recording) {
        std::memcpy(g_rec->shadowView, view, sizeof g_rec->shadowView);
        g_rec->haveShadow = true;
    }
}

void port_fr_shadow_parts(const void* map0, const void* map1, const void* world) {
    std::memcpy(g_castParts[0], map0, sizeof g_castParts[0]);
    std::memcpy(g_castParts[1], map1, sizeof g_castParts[1]);
    std::memcpy(g_castParts[2], world, sizeof g_castParts[2]);
}

void port_fr_shadow_tex(int map) {
    g_castMap = g_castParts[map];
    g_castWorld = g_castParts[2];
}

void port_fr_born(const void* obj) {
    if (g_on) g_born[obj] = ++g_births;
}

void port_fr_particle(const void* obj, int sub, int age) {
    port_fr_owner(obj, sub, 0);
    const auto it = g_born.find(obj);
    g_gen = it == g_born.end() ? 0 : it->second;
    port_fr_item(-1, 1, age);
}

struct ArrayNote {
    const void* data;
    uint32_t size;
    const void* site;
    uint64_t hash;
};
std::vector<ArrayNote> g_arrayNotes;   // FFCC_FR_DEBUG: every array set this frame, to find rewrites

uint64_t fnv_bytes(const void* p, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (uint32_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

void port_fr_set_array(int attr, const void* data, uint32_t size, uint8_t stride, bool le) {
    if (g_recording && g_debug && g_debugArrays && data && size)
        g_arrayNotes.push_back({data, size, __builtin_return_address(0), fnv_bytes(data, size)});
    if (g_recording && g_skinned && (attr == GX_VA_POS || attr == GX_VA_NRM) && data && size && size <= (1u << 20)) {
        Rec* r = add(attr == GX_VA_POS ? K_SKINPOS : K_SKINNRM, 0, __builtin_return_address(0));
        r->addr = data;
        r->len = size;
        r->off = static_cast<uint32_t>(g_rec->bytes.size());
        const uint8_t* b = static_cast<const uint8_t*>(data);
        g_rec->bytes.insert(g_rec->bytes.end(), b, b + size);
    }
    (GXSetArray)(static_cast<GXAttr>(attr), data, size, stride, le);
}

void port_fr_owner(const void* owner, int sub, int skinned) {
    g_owner = owner;
    g_sub = sub;
    g_skinned = skinned;
    g_obj = nullptr;
    g_item = -1;
    g_age = kNoAge;
    g_gen = 0;
    g_w9 = false;
}

void port_fr_item(int item, int has_age, int age) {
    g_item = item;
    g_age = has_age ? age : kNoAge;
    g_w9 = true;
}

void port_fr_obj_mtx(const void* mtx) {
    g_obj = on_stack(mtx) ? nullptr : mtx;
    g_w9 = false;
}

void port_fr_prog(const void* fn) { g_prog = fn; }

void port_fr_bump_mtx(const void* mtx) {
    port_fr_obj_mtx(mtx);
    g_w9 = g_obj != nullptr;
}

void port_fr_proj(const void* mtx, int type) {
    g_persp = type == GX_PERSPECTIVE;
    if (g_recording) {
        const float* m = static_cast<const float*>(mtx);   // 4x4 row-major; GXSetProjection's XF words
        const bool ortho = type == GX_ORTHOGRAPHIC;
        Rec* r = add(K_PROJ, 0, __builtin_return_address(0));
        r->n = 7;
        const float p[6] = {m[0], ortho ? m[3] : m[2], m[5], ortho ? m[7] : m[6], m[10], m[11]};
        for (int i = 0; i < 6; ++i) r->w[i] = w_of(p[i]);
        r->w[6] = static_cast<uint32_t>(type);
    }
}

void port_fr_viewport(float l, float t, float w, float h) {
    g_fullVp = std::fabs(l) < 1.0f && std::fabs(t) < 1.0f && std::fabs(w - 640.0f) < 1.0f && std::fabs(h - 448.0f) < 1.0f;
}

}  // extern "C"

// --- the presenter ---------------------------------------------------------------------------------
namespace ffcc::fr {

void register_game(void (*camera)(float out[12]), void (*plant)()) {
    g_camera = camera;
    g_plantCalc = plant;
}

bool on() { return g_on; }
Shown shown() { return {g_c.presents, g_c.late, g_c.skipped_late}; }

void init(bool headless, float display_hz) {
    const std::string& v = ffcc::options::get("frame_rate");
    const double dhz = display_env();
    const Resolved rr = resolve(v, display_hz, headless, dhz);
    g_rateHz = static_cast<int>(std::lround(rr.target));
    g_on = rr.n > 0;
    ffcc::status::put("frame_rate_cfg", "option", v.c_str());
    if (!g_on) return;
    // n slots per span, the span two fields (split each span evenly); the rule above
    g_n = rr.n;
    {
        char b[96];
        std::snprintf(b, sizeof b, "%.2f", dhz >= 0.0 ? dhz : static_cast<double>(display_hz));
        ffcc::status::put("frame_rate_cfg", "display_hz", b);
        std::snprintf(b, sizeof b, "%.2f", rr.target);
        ffcc::status::put("frame_rate_cfg", "target_hz", b);
        std::snprintf(b, sizeof b, "%.2f", g_n / kSpanS);
        ffcc::status::put("frame_rate_cfg", "present_hz", b);
    }
    if (const char* p = env("FFCC_FR_PLANT")) {
        if (!std::strcmp(p, "no_interp")) g_plant = 1;
        if (!std::strcmp(p, "calcmatrix")) g_plant = 2;
        if (!std::strcmp(p, "held_particles")) g_plant = 3;
        if (!std::strcmp(p, "old_pairs")) g_plant = 7;
        if (!std::strcmp(p, "no_wrap")) g_plant = 4;
        if (!std::strcmp(p, "ordinal_pairs")) g_plant = 5;
        if (!std::strcmp(p, "elementwise_rot")) g_plant = 6;
        ffcc::status::put("frame_rate_cfg", "plant", p);
    }
    if (const char* path = env("FFCC_FR_DEBUG")) g_debug = std::fopen(path, "w");
    if (const char* f = env("FFCC_FR_DEBUG_FROM")) g_debugFrom = std::atoll(f);
    g_debugArrays = env("FFCC_FR_DEBUG_ARRAYS") != nullptr;
    if (const char* a = env("FFCC_FR_AHEAD")) g_ahead = std::atoi(a) > 0 ? 1 : 0;   // 0 the control
    ffcc::status::count("frame_rate", "ahead", g_ahead);
    // a frame held for its present time keeps its Aurora frame slot until then; with the live frame queued
    // behind it, upstream's two slots left none for the next slot's begin, which waited for the held frame's present
    if (const char* q = env("FFCC_FR_QUEUE")) g_queue = std::atoi(q);
    if (g_ahead > 0) aurora_set_frame_queue(static_cast<uint32_t>(g_queue > 0 ? g_queue : 2));
    ffcc::status::count("frame_rate", "queue", static_cast<long long>(aurora_frame_queue()));
    // the present pass prepared when its frame's GPU work is submitted, only Present at its time, and no
    // ProcessEvents within 10 ms of it: at the due time the pass's device calls waited behind the game thread's (Dawn's
    // device lock), 2-2.7 ms, and one ProcessEvents took 5-7.8 ms, in the dungeon's heavy stretch at 144 Hz
    if (const char* e = env("FFCC_FR_PRESENT_EARLY")) g_presentEarly = std::atoi(e) != 0;
    if (g_ahead > 0) aurora_set_present_early(g_presentEarly ? 1 : 0);
    ffcc::status::count("frame_rate", "present_early", g_ahead > 0 && g_presentEarly ? 1 : 0);
    if (const char* path = env("FFCC_FR_LOG")) {
        g_log = std::fopen(path, "w");
        if (g_log) {
            std::setvbuf(g_log, nullptr, _IOFBF, 1 << 16);
            std::fprintf(g_log, "seq,row,j,n,t,due_us,at_us,blended,moved,snapped,corrected,held,skin_blended,skin_moved,"
                                "hold,movers_cam_pos,movers_skin,camera_moved,slot_us,begun_us,drawn_us,ended_us,"
                                "live0_us,live1_us,issued_us,ahead,present,queue,slotw_us,stagew_us,wjob_us,wsub_us,"
                                "lwjob_us,lwsub_us,lwdone_us,gwait,wwaited_us,wevents_us,wacq_us,wpcall_us\n");
            // the log's clock (pacer::now_us) against UTC, to place other samples (the GPU's clocks) by
            FILETIME ft;
            GetSystemTimePreciseAsFileTime(&ft);
            const unsigned long long t100 = (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
            const long long utc_us = static_cast<long long>(t100 / 10 - 11644473600ULL * 1000000ULL);
            char anchor[64];
            std::snprintf(anchor, sizeof anchor, "%lld", utc_us - ffcc::pacer::now_us());
            ffcc::status::put("frame_rate_cfg", "log_epoch_utc_us", anchor);
        }
    }
    ffcc::status::count("frame_rate", "rate_hz", g_rateHz);
    ffcc::status::count("frame_rate", "slots_per_span", g_n);
    aurora_set_fifo_tap(&tap, nullptr);
    g_recording = true;
}

void logic_frame(long long row, uint32_t field) {
    if (!g_on) return;
    g_rec->row = row;
    g_rec->field0 = field;
}

bool stream_ready() {
    if (!g_on || !aurora_last_frame_content()) return false;
    std::lock_guard<std::mutex> lock(g_streamLock);
    return !g_rec->stream.empty() && !g_rec->split;
}

void live_frame_end(long long row, bool split) {
    if (!g_on) return;
    if (g_debug) {   // arrays the game rewrote after setting them this frame (a replay would read the new bytes)
        for (const ArrayNote& n : g_arrayNotes)
            if (fnv_bytes(n.data, n.size) != n.hash)
                std::fprintf(g_debug, "array rewritten row %lld site %p data %p size %u\n", row, n.site, n.data, n.size);
        g_arrayNotes.clear();
    }
    const bool content = aurora_last_frame_content();
    bool keep;
    {
        std::lock_guard<std::mutex> lock(g_streamLock);
        keep = content && !g_rec->stream.empty() && !split && !g_rec->split;
        if (split) g_rec->split = true;
    }
    if (split) {   // a split frame is never replayed; the next live frame starts its own stream
        ++g_c.split_streams;
    }
    if (!keep) {
        if (!split) {
            std::lock_guard<std::mutex> lock(g_streamLock);
            const long long r = g_rec->row;
            const uint32_t f = g_rec->field0;
            g_rec->clear();
            g_rec->row = r;
            g_rec->field0 = f;
        }
        return;
    }
    if (g_rec->row < 0) g_rec->row = row;
    if (g_camera) {
        g_camera(g_rec->view);
        g_rec->haveView = true;
    }
    Frame* old = g_prev;
    {
        std::lock_guard<std::mutex> lock(g_streamLock);
        g_prev = g_cur;
        g_cur = g_rec;
        g_rec = old;
        g_rec->clear();
        g_rec->row = row;
    }
    if (g_haveCur && g_nextJ <= g_n) g_c.dropped += g_n - g_nextJ + 1;   // the game's memory has moved on
    g_haveCur = true;
    g_nextJ = 1;
    g_spanNew = true;
    ++g_c.spans;
    g_c.refs += static_cast<long long>(g_cur->stream.size());
}

bool next_slot(double field, Slot* out) {
    if (!g_on || !g_haveCur || g_nextJ > g_n) return false;
    // every slot of span k before frame k+1's calc starts (F + 2): a replay reads the game's memory
    // as frame k left it, which k+1's calc changes (measured: run one slot later, the whole frames
    // differed from the live ones by up to 32.8 tile points instead of 5.6)
    const double f = g_cur->field0 + 2.0 * g_nextJ / g_n;
    if (f > field + 1e-9) return false;
    out->row = g_cur->row;
    out->j = g_nextJ;
    out->n = g_n;
    out->field = f;
    ++g_nextJ;
    return true;
}

void draw(const Slot& s) {
    const bool whole = s.j >= s.n;
    const bool consecutive = g_prev->row >= 0 && g_prev->row + 1 == g_cur->row;
    g_t = whole ? 1.0 : double(s.j) / double(s.n);
    g_span = SpanAudit{};   // this replay's counts (the log's line)
    if (s.j == 1 || (g_spanNew && !whole)) {   // a new span: whether it can be interpolated at all, and what should move
        const bool cut = consecutive && camera_cut();
        if (cut) ++g_c.cuts;
        g_hold = !consecutive || cut;
        if (g_hold && !whole) ++g_c.held_spans;
        g_movers = consecutive ? span_movers() : Movers{};
    }
    g_spanNew = false;
    const bool hold = whole || g_hold || g_plant == 1;
    const bool saveHold = g_hold;
    g_hold = hold;
    g_haveCorr = false;
    // The camera correction is off unless FFCC_FR_CORR=1 (an experiment): measured on the dungeon,
    // CameraPcs.m_cameraMatrix is not the view every owner-less load was built with, and the floor
    // vanished (white) in every in-between frame; owner-less loads are held at the logic rate instead
    static const bool corrOn = env("FFCC_FR_CORR") && !std::strcmp(env("FFCC_FR_CORR"), "1");
    if (!hold && corrOn && g_prev->haveView && g_cur->haveView) {   // C = V_t V_k^-1
        float vt[12], inv[12];
        for (int i = 0; i < 12; ++i) vt[i] = lerp(g_prev->view[i], g_cur->view[i], g_t);
        inv_rigid(g_cur->view, inv);
        mul34(vt, inv, g_camCorr);
        g_haveCorr = true;
    }
    if (!hold) prepare_skins();
    else g_blendOff.assign(g_cur->recs.size(), 0);
    if (!whole && g_plant == 2 && g_plantCalc) g_plantCalc();   // the forbidden design (a control)
    g_pendMtx = -1;
    g_pendArr[0] = g_pendArr[1] = -1;
    AuroraReplayHooks h{};
    h.tag = &hook_tag;
    h.xf = &hook_xf;
    h.array_base = &hook_array;
    if (!aurora_replay(g_cur->stream.data(), static_cast<uint32_t>(g_cur->stream.size()), &h)) ++g_c.replay_refused;
    g_hold = saveHold;
}

// the latest live frame's silent end (live_end_times), the slots queued ahead (FFCC_FR_AHEAD), each
// present's tag for Aurora's present time (patch 0069) and the FR log's lines waiting for it
static long long g_live0 = -1, g_live1 = -1;

static uint64_t g_tag = 0;
// the latest live frame's tag (its render worker times, Aurora patch 0071) and the field boundaries the
// game passed inside its logic frame before that frame's VI wait (in_frame_retrace: the game waited, e.g. on a read)
static uint64_t g_liveTag = 0;
static int g_inFrame = 0, g_liveWaited = 0;
struct PendingLine {
    uint64_t tag, seq, liveTag;
    long long row, due, issued, slot, begun, drawn, ended, live0, live1, slotw, stagew;
    int j, n, hold, camera, gwait;
    long long blended, moved, snapped, corrected, held, skin_blended, skin_moved, cam_pos, skin;
};
static std::deque<PendingLine> g_pending;

void live_end_times(long long t0_us, long long t1_us) {
    g_live0 = t0_us;
    g_live1 = t1_us;
    g_liveWaited = g_inFrame;
    g_inFrame = 0;
}

void tag_live_end() {
    if (!g_on) return;
    g_liveTag = ++g_tag;
    aurora_set_present_due(0, g_liveTag);   // no present time: only its render worker times kept
}

void in_frame_retrace() {
    if (!g_on) return;
    ++g_inFrame;
    ffcc::status::count("frame_rate", "in_frame_retraces");
}

int ahead() { return g_on ? g_ahead : 0; }
long long present_due(long long due_us);

static long long g_slotCost = 0;   // µs a slot's drawing has lately taken (a running mean over 8), its begin's wait too
// When every slot is drawn however
// late, the game waits for them, so a slow stretch slowed the game itself. An in-between whose present time has passed, or that
// leaves no time for the whole frame, is left out; the whole frame is always drawn. FFCC_FR_SKIP_LATE=0, the control:
// every slot drawn, as before
bool skip_late(const Slot& s, long long field_us, long long now_us) {
    static const bool on = !env("FFCC_FR_SKIP_LATE") || std::strcmp(env("FFCC_FR_SKIP_LATE"), "0");
    if (!on || !g_on || s.j >= s.n || field_us < 0) return false;   // field_us < 0: nothing is paced now
    const long long due = g_ahead > 0 ? present_due(field_us) : field_us + present_due(0);
    // late already, or drawing it and then the whole frame would end past the span, where the game's next tick starts
    const double period = 2.0 * 1e6 * 1001.0 / 60000.0 / s.n;
    const long long end = field_us + std::llround((s.n - s.j) * period);
    const long long start = std::max(now_us, field_us + (g_ahead > 0 ? std::llround((g_ahead - 1.5) * period) : 0LL));
    if (now_us <= due && start + 2 * g_slotCost <= end) return false;
    ++g_c.skipped_late;
    return true;
}

static bool g_resting = false;
bool resting() { return g_on && g_resting; }
void rest_decide(long long waited_ms) {
    if (!g_on) return;
    static const char* const force = env("FFCC_FR_REST");
    if (force) {
        const bool was = g_resting;
        long long from = 0, to = 0;
        if (std::sscanf(force, "%lld-%lld", &from, &to) == 2) {
            const long long row = ffcc::runtime::current_row();
            g_resting = row >= from && row < to;
        } else {
            g_resting = !std::strcmp(force, "1");
        }
        g_c.rests += g_resting && !was, g_c.rest_spans += g_resting;
        return;
    }
    constexpr int kWindow = 60, kLate = 15;              // game frames: 2 s, a quarter of them late
    constexpr int kRestMin = 150, kRestMax = 1800;       // 5 s, 60 s
    static uint64_t bits = 0;                            // the last kWindow frames: late or not
    static long long missed = -1, waited = 0, since = 0;   // since: frames since the last change
    static int length = kRestMin;
    const long long m = ffcc::pacer::missed();
    const bool late = missed >= 0 && m > missed && waited_ms - waited < 3;
    missed = m, waited = waited_ms;
    bits = (bits << 1 | (late ? 1 : 0)) & ((1ull << kWindow) - 1);
    ++since;
    const int n = std::popcount(bits);
    if (g_resting) {
        ++g_c.rest_spans;
        if (since < length || n >= kLate / 3) return;    // time to try again, unless it is late even so
        g_resting = false;
        since = 0, bits = 0;
    } else if (n >= kLate) {
        length = since < 20 * 30 ? std::min(length * 2, kRestMax) : kRestMin;   // late again within 20 s: longer
        g_resting = true;
        since = 0, bits = 0;
        ++g_c.rests;
        std::fprintf(stderr, "[port] frame_rate: this PC is behind, 30 pictures a second for %d s\n", length / 30);
    }
}

double draw_field(const Slot& s) { return s.field + (g_ahead - 1.5) * 2.0 / s.n; }

long long present_due(long long due_us) {
    if (due_us < 0) return -1;
    return due_us + std::llround(g_ahead * 2.0 * 1e6 * 1001.0 / 60000.0 / g_n);
}

void before_end_frame(long long present_due_us) {
    // the due time on Aurora's clock: the pacer's µs moved by the two clocks' offset now
    const long long due_ns =
        present_due_us < 0 || g_ahead <= 0 ? 0 : aurora_steady_ns() + (present_due_us - ffcc::pacer::now_us()) * 1000;
    g_tag = g_tag + 1;
    aurora_set_present_due(due_ns > 0 ? due_ns : 0, g_tag);
}

// The FR log's lines in order, each once its present is done (at_us: when Aurora's render worker returned from it;
// present 1) or, past `force`, with the game thread's end_frame time instead (present 0)
static void flush_pending(bool force) {
    while (!g_pending.empty()) {
        const PendingLine& l = g_pending.front();
        const int64_t done = aurora_present_done_ns(l.tag);
        if (!done && !force && g_pending.size() < 512) return;
        const long long offset_us = aurora_steady_ns() / 1000 - ffcc::pacer::now_us();   // Aurora's clock - the pacer's
        const long long at = done ? done / 1000 - offset_us : l.issued;
        const double period_us = 2.0 * 1e6 * 1001.0 / 60000.0 / l.n;
        if (l.due > 0 && at - l.due > period_us) ++g_c.late;
        if (g_log) {
            // the render worker's times for this frame and for the live frame before it (Aurora patch 0071)
            int64_t wj = 0, ws = 0, lj = 0, ls = 0, ld = 0;
            const bool w = done && aurora_frame_times(l.tag, &wj, &ws, nullptr);
            const bool lw = aurora_frame_times(l.liveTag, &lj, &ls, &ld) != 0;
            // when its wait for the present time ended, the wait's longest process_events, its presents' time in
            // GetCurrentTexture and in Present
            int64_t pw = 0, pev = 0, pacq = 0, pcall = 0;
            const bool pa = done && aurora_frame_present_parts(l.tag, &pw, &pev, &pacq, &pcall) != 0;
            const auto us = [&](bool ok, int64_t ns) { return ok ? static_cast<long long>(ns / 1000 - offset_us) : -1LL; };
            const auto dur = [&](int64_t ns) { return pa ? static_cast<long long>(ns / 1000) : -1LL; };
            // hold: the span is legitimately held (no previous frame, a camera cut); never the plant's
            std::fprintf(g_log,
                         "%llu,%lld,%d,%d,%.6f,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%d,%lld,%lld,%d,"
                         "%lld,%lld,%lld,%lld,%lld,%lld,%lld,%d,%d,%d,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%d,%lld,%lld,"
                         "%lld,%lld\n",
                         static_cast<unsigned long long>(l.seq), l.row, l.j, l.n, l.j >= l.n ? 1.0 : double(l.j) / l.n,
                         l.due, at, l.blended, l.moved, l.snapped, l.corrected, l.held, l.skin_blended, l.skin_moved,
                         l.hold, l.cam_pos, l.skin, l.camera, l.slot, l.begun, l.drawn, l.ended, l.live0, l.live1,
                         l.issued, g_ahead, done ? 1 : 0, static_cast<int>(aurora_frame_queue()), l.slotw, l.stagew,
                         us(w, wj), us(w, ws), us(lw, lj), us(lw, ls), us(lw, ld), l.gwait, us(pa, pw), dur(pev),
                         dur(pacq), dur(pcall));
        }
        g_pending.pop_front();
    }
}

void presented(const Slot& s, long long due_us, long long at_us, uint64_t seq, const SlotTimes& tm) {
    const bool whole = s.j >= s.n;
    ++g_c.presents;
    ++(whole ? g_c.whole : g_c.between);
    if (tm.begun >= 0 && tm.drawn >= tm.begun)
        g_slotCost += (tm.drawn - tm.begun + std::max(tm.slotw, 0LL) + std::max(tm.stagew, 0LL) - g_slotCost) / 8;
    PendingLine l{};
    l.tag = g_tag;
    l.seq = seq;
    l.row = s.row;
    l.j = s.j;
    l.n = s.n;
    l.due = due_us;
    l.issued = at_us;
    l.slot = tm.slot;
    l.begun = tm.begun;
    l.drawn = tm.drawn;
    l.ended = tm.ended;
    l.live0 = g_live0;
    l.live1 = g_live1;
    l.liveTag = g_liveTag;
    l.gwait = g_liveWaited;
    l.slotw = tm.slotw;
    l.stagew = tm.stagew;
    l.hold = g_hold ? 1 : 0;
    l.blended = g_span.blended;
    l.moved = g_span.moved;
    l.snapped = g_span.snapped;
    l.corrected = g_span.corrected;
    l.held = g_span.held;
    l.skin_blended = g_span.skin_blended;
    l.skin_moved = g_span.skin_moved;
    l.cam_pos = g_movers.cam_pos;
    l.skin = g_movers.skin;
    l.camera = g_movers.camera;
    g_pending.push_back(l);
    flush_pending(false);
}

void reset() {
    std::lock_guard<std::mutex> lock(g_streamLock);
    for (Frame& f : g_frames) f.clear();
    g_haveCur = false;
    g_nextJ = 1;
}

void restored() {
    if (!g_on) return;
    reset();
    std::lock_guard<std::mutex> lock(g_streamLock);
    g_rec->split = true;   // live_frame_end keeps no split frame; replayed_frame_end clears it with the stream
    ++g_c.restores;
}

void replayed_frame_end() {
    if (!g_on) return;
    std::lock_guard<std::mutex> lock(g_streamLock);
    g_rec->clear();   // row and field0: the next CPad::Frame's (logic_frame)
    g_arrayNotes.clear();
    ++g_c.replayed_frames;
}

long long spans() { return g_c.spans; }

bool latest_stream(const uint8_t** data, uint32_t* size, long long* row) {
    std::lock_guard<std::mutex> lock(g_streamLock);
    if (!g_on || !g_haveCur || g_cur->stream.empty()) return false;
    *data = g_cur->stream.data();
    *size = static_cast<uint32_t>(g_cur->stream.size());
    if (row) *row = g_cur->row;
    return true;
}

int rot_selftest() {
    // a 3x4 (or 3x3) of R_y(deg) x diag(sx, sy, sz) + t, as the game loads one (row-major)
    auto make = [](int kind, double deg, double sx, double sy, double sz, double tx) {
        Rec m{};
        m.kind = static_cast<uint8_t>(kind);
        const int cols = kind == K_NRM ? 3 : 4;
        m.n = static_cast<uint8_t>(3 * cols);
        const double a = deg * 3.14159265358979 / 180.0, c = std::cos(a), s = std::sin(a);
        const double R[3][3] = {{c, 0, s}, {0, 1, 0}, {-s, 0, c}};
        const double S[3] = {sx, sy, sz};
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) m.w[i * cols + j] = w_of(static_cast<float>(R[i][j] * S[j]));
            if (cols == 4) m.w[i * 4 + 3] = w_of(static_cast<float>(i == 0 ? tx : 0.0));
        }
        return m;
    };
    auto near_to = [](const float* got, const Rec& want, float tol) {
        for (int i = 0; i < want.n; ++i)
            if (std::fabs(got[i] - f_of(want.w[i])) > tol) return false;
        return true;
    };
    float out[12];
    bool c1, c2, c3, c4, c5, c6, c7, c8;
    {   // a quick turn: 30 degrees in one logic frame, scale 2: the midpoint is 15 degrees at scale 2
        const Rec a = make(K_POS, 0, 2, 2, 2, 10), b = make(K_POS, 30, 2, 2, 2, 20), mid = make(K_POS, 15, 2, 2, 2, 15);
        c1 = rigid_blend(a, b, 0.5, out) == kRigidBlended && near_to(out, mid, 1e-4f);
        c2 = jump(a, b);   // the old rule: a jump (held at the logic rate)
        g_plant = 6;
        c3 = rigid_blend(a, b, 0.5, out) == kNotRigid;   // the control
        g_plant = 0;
    }
    {   // a flip (170 degrees in one frame): still a jump
        const Rec a = make(K_POS, 0, 1, 1, 1, 0), b = make(K_POS, 170, 1, 1, 1, 0);
        c4 = rigid_blend(a, b, 0.5, out) == kRigidJump;
    }
    {   // shear: the element-wise rule
        Rec a = make(K_POS, 0, 1, 1, 1, 0), b = make(K_POS, 10, 1, 1, 1, 0);
        a.w[1] = w_of(0.5f);
        c5 = rigid_blend(a, b, 0.5, out) == kNotRigid;
    }
    {   // a reflection (x scaled by -1) turning 40 degrees: blended, still reflected at the midpoint
        const Rec a = make(K_POS, 0, -1, 1, 1, 0), b = make(K_POS, 40, -1, 1, 1, 0), mid = make(K_POS, 20, -1, 1, 1, 0);
        c6 = rigid_blend(a, b, 0.5, out) == kRigidBlended && near_to(out, mid, 1e-4f);
    }
    {   // a normal matrix (3x3), a scale per axis, a quarter of the way through a 60-degree turn
        const Rec a = make(K_NRM, 0, 1, 2, 3, 0), b = make(K_NRM, 60, 1, 2, 3, 0), q = make(K_NRM, 15, 1, 2, 3, 0);
        c7 = rigid_blend(a, b, 0.25, out) == kRigidBlended && near_to(out, q, 1e-4f);
    }
    {   // a size jump (x2 in one frame): a jump, as before
        const Rec a = make(K_POS, 0, 1, 1, 1, 0), b = make(K_POS, 5, 2, 2, 2, 0);
        c8 = rigid_blend(a, b, 0.5, out) == kRigidJump;
    }
    const bool ok = c1 && c2 && c3 && c4 && c5 && c6 && c7 && c8;
    std::printf("{\"ok\": %s, \"cases\": {\"quick_turn_blended\": %s, \"old_rule_held_it\": %s, \"control_elementwise\": %s, "
                "\"flip_jumps\": %s, \"shear_elementwise\": %s, \"reflection_blended\": %s, \"normal_matrix\": %s, "
                "\"size_jump\": %s}}\n",
                ok ? "true" : "false", c1 ? "true" : "false", c2 ? "true" : "false", c3 ? "true" : "false",
                c4 ? "true" : "false", c5 ? "true" : "false", c6 ? "true" : "false", c7 ? "true" : "false",
                c8 ? "true" : "false");
    return ok ? 0 : 1;
}

void finish() {
    if (!g_on) return;
    const char* names[] = {"spans", "presents", "whole", "between", "late", "held_spans", "cuts", "tag_mismatch",
                           "replay_refused", "split_streams", "blended", "snapped", "corrected", "held",
                           "skin_blended", "skin_held", "loads", "stream_bytes", "dropped", "rotated", "restores",
                           "replayed_frames", "lights", "loops_held", "skipped_late", "rests", "rest_spans"};
    {   // the last presents' times (Aurora's render worker), up to 250 ms for them
        const long long t0 = ffcc::pacer::now_us();
        while (!g_pending.empty() && !aurora_present_done_ns(g_pending.back().tag) && ffcc::pacer::now_us() - t0 < 250000)
            Sleep(1);
        flush_pending(true);
    }
    const long long* v = &g_c.spans;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) ffcc::status::count("frame_rate", names[i], v[i]);
    if (g_log) std::fflush(g_log);
    if (g_debug) std::fflush(g_debug);
}

int rate_selftest() {
    // the rule's table: value, display Hz -> the rule's rate and the slots per logic frame
    struct Row {
        const char* v;
        double hz;
        double target;
        int n;
    };
    const Row rows[] = {
        {"auto", 60.0, 60.0, 2},   {"auto", 59.94, 59.94, 2}, {"auto", 75.0, 75.0, 2},    {"auto", 90.0, 90.0, 3},
        {"auto", 100.0, 100.0, 3}, {"auto", 110.0, 110.0, 3}, {"auto", 120.0, 120.0, 4}, {"auto", 119.88, 119.88, 4},
        {"auto", 144.0, 120.0, 4}, {"auto", 143.98, 120.0, 4}, {"auto", 165.0, 120.0, 4}, {"auto", 240.0, 120.0, 4},
        {"auto", 360.0, 120.0, 4}, {"auto", 0.0, 60.0, 2},    {"auto", 50.0, 50.0, 2},   {"display", 144.0, 144.0, 5},
        {"display", 60.0, 60.0, 2}, {"display", 240.0, 240.0, 8}, {"60", 144.0, 60.0, 2}, {"120", 60.0, 120.0, 4},
        {"120", 144.0, 120.0, 4},  {"120", 240.0, 120.0, 4},  {"off", 144.0, 0.0, 0},
    };
    std::string out = "{\"rows\": [";
    int bad = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; ++i) {
        const Row& w = rows[i];
        const Resolved r = resolve(w.v, 0.0, true, w.hz);
        const bool ok = r.n == w.n && std::fabs(r.target - w.target) < 0.01;
        bad += ok ? 0 : 1;
        char b[200];
        std::snprintf(b, sizeof b, "%s{\"value\": \"%s\", \"display_hz\": %.2f, \"target_hz\": %.2f, \"slots\": %d, "
                      "\"present_hz\": %.2f, \"ok\": %s}", i ? ", " : "", w.v, w.hz, r.target, r.n,
                      r.n ? r.n / kSpanS : 0.0, ok ? "true" : "false");
        out += b;
    }
    // the controls, each against auto's row at 144 Hz (120 Hz, 4 slots), each must fail it: the uncapped rule's
    // answer (5 slots), and the even share before (144 / 2 = 72 Hz, 2 slots)
    const auto auto144 = [](const Resolved& p) { return p.n == 4 && std::fabs(p.target - 120.0) < 0.01; };
    const Resolved planted = resolve("display", 0.0, true, 144.0);
    Resolved share;
    share.target = 144.0 / 2;
    share.n = static_cast<int>(std::floor(share.target * kSpanS + 0.01));
    const bool caught = !auto144(planted) && !auto144(share) && auto144(resolve("auto", 0.0, true, 144.0));
    // headless with no display named: auto and display stay off (the checks' runs)
    const bool headless_off = resolve("auto", 120.0, true, -1.0).n == 0 && resolve("display", 120.0, true, -1.0).n == 0;
    const bool slot_clock = ffcc::pacer::selftest_slot_clock(), long_run = ffcc::pacer::selftest_long_run();
    const bool ok = !bad && caught && headless_off && slot_clock && long_run;
    const auto tf = [](bool b) { return b ? "true" : "false"; };
    char tail[200];
    std::snprintf(tail, sizeof tail, "], \"bad\": %d, \"control_caught\": %s, \"headless_off\": %s, \"slot_clock\": %s, "
                  "\"long_run\": %s, \"ok\": %s}\n", bad, tf(caught), tf(headless_off), tf(slot_clock), tf(long_run), tf(ok));
    out += tail;
    std::fwrite(out.data(), 1, out.size(), stdout);
    return ok ? 0 : 1;
}

}  // namespace ffcc::fr
