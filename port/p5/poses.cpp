// port/p5/poses.cpp: the render-only pose pass (
// §4). Compiled with the game's flags and headers
// (tools/port/build.py GAME_FLAG_PORT), linked only into ffcc.exe.
//
// What the game draws is not only a picture: an object outside its 4:3 test or faded out beyond 750
// view units has m_unk20 = 0, so CGObject::update skips CModel::CalcMatrix (bone dynamics draw from
// the shared RNG) and CalcSkin, and CGObject::copy clears its handles' draw bit. A wider picture
// (widescreen) or a farther one (draw distance) must show such objects without the game seeing it:
//
//  1. While the game runs its frame, the hooks in gobject.cpp record per object, outside the game's
//     memory (the table below): whether the 4:3 test passed, whether the widened test passes
//     (port_p5_bound), the render alpha (the game's fade with the far plane's distance:
//     port_p5_fade) and whether CalcMatrix ran this frame (port_p5_calc_ran).
//  2. At the first drawing order of the pass (system.cpp's port_p5_order), for each object only the
//     wider/farther picture shows, the pass saves every byte the pose touches (the models' CModel,
//     their CNode and CMesh arrays, the meshes' CSkin scratch, the handles' flags, the MSL RNG, the
//     Gekko GQRs, CChara's draw buffer), computes the pose (CalcMatrix with the spring bones at rest,
//     so no RNG draw; CalcSkin into a skin buffer of its own, not the game's), keeps the resulting
//     bytes as the render state, and restores the saved bytes. An invariant checks every pass: a
//     hash of the RNG, the GQRs, the draw buffers, each object's whole CGObject and every saved range
//     before the pass equals the hash after it (passes, mismatches in the status "p5_poses").
//  3. Only around the orders that draw characters (kDrawOrders: shadows, models, particles and the
//     sorted translucent list) the render state is swapped in and the game's bytes swapped back
//     after, so no game logic (scripts run in CGamePcs's draw orders, menus, sound, GBA) ever sees
//     it.
// Draw distance also lends drawn objects the render alpha (their model's m_lightAlpha, swapped the
// same way) where the game is fading them by distance.
#include "ffcc/cflat_runtime2.h"
#include "ffcc/chara.h"
#include "ffcc/game.h"
#include "ffcc/gobject.h"
#include "ffcc/math.h"
#include "ffcc/p_chara.h"
#include "ffcc/p_dbgmenu.h"
#include "ffcc/partMng.h"
#include "ffcc/pppColor.h"
#include "ffcc/materialman.h"
#include "ffcc/textureman.h"
#include "ffcc/ptrarray.h"   // CPtrArray<CTexture*>::GetSize (its definitions)

#include "../gekko/ps.h"
#include "../status.h"
#include "camera.h"
#include "drawonly.h"
#include "picture.h"

extern "C" u32 port_msl_rand_state(void);
extern "C" void port_msl_rand_restore(u32 state);
extern "C" void port_photo_order(int priority, int phase);   // port/p5/photo.cpp

namespace {

// --- per object, outside the game's memory ---------------------------------------------------
struct Entry {
    const CGObject* obj;
    unsigned frame;        // the pass the record is from
    unsigned alphaFrame;   // the pass rAlpha was last advanced in
    unsigned calcFrame;    // the pass CalcMatrix ran in
    bool in43;             // the game's 4:3 test passed (before the fade's clear)
    bool inWide;           // the widened test passes
    float rAlpha;          // the render alpha (draw distance)
};
constexpr unsigned kSlots = 2048;   // power of two; CFlat holds a few hundred objects at most
Entry g_table[kSlots];
Entry g_compact[kSlots];
unsigned g_frame = 1;

unsigned slot_of(const CGObject* o) {
    return static_cast<unsigned>((reinterpret_cast<unsigned long long>(o) >> 4) * 2654435761u) & (kSlots - 1);
}

// Open addressing, no deletion: stale entries (not seen for 2 passes) are dropped by compact().
Entry* entry(const CGObject* o, bool create) {
    unsigned h = slot_of(o);
    for (unsigned n = 0; n < kSlots; ++n, h = (h + 1) & (kSlots - 1)) {
        Entry& e = g_table[h];
        if (e.obj == o) return &e;
        if (!e.obj) {
            if (!create) return nullptr;
            e = Entry{};
            e.obj = o;
            return &e;
        }
    }
    return nullptr;
}

void compact() {
    unsigned n = 0;
    for (unsigned i = 0; i < kSlots; ++i)
        if (g_table[i].obj && g_table[i].frame + 2 >= g_frame) g_compact[n++] = g_table[i];
    for (unsigned i = 0; i < kSlots; ++i) g_table[i] = Entry{};
    for (unsigned i = 0; i < n; ++i) {
        unsigned h = slot_of(g_compact[i].obj);
        while (g_table[h].obj) h = (h + 1) & (kSlots - 1);
        g_table[h] = g_compact[i];
    }
}

// --- the saved ranges ---------------------------------------------------------------------------
struct Range {
    unsigned char* ptr;
    unsigned size;
    unsigned game;     // offset of the game's bytes in g_arena
    unsigned render;   // offset of the render bytes in g_arena
    unsigned kind;     // RK_*: what it is (the dirty diagnostic)
};
enum { RK_FLAGS, RK_MODEL, RK_NODES, RK_MESHES, RK_SKINS, RK_ALPHA, RK_ANIM };
unsigned g_kind = RK_FLAGS;
constexpr unsigned kMaxRanges = 8192;
constexpr unsigned kArena = 8u << 20;
Range g_ranges[kMaxRanges];
unsigned g_nranges = 0;
alignas(16) unsigned char g_arena[kArena];   // host statics: never the game's heap (MSL's malloc)
unsigned g_arenaUsed = 0;

struct Extra {   // one object drawn from a render-only pose (or lent a render alpha) this pass
    CGObject* obj;
    CCharaPcs::CHandle* handles[3];
    CChara::CModel* models[3];
    unsigned firstRange, nranges;
    float alpha;   // the alpha it is drawn at
    bool posed;    // drawn only from the render-only pose (not a game-drawn object lent its render alpha)
};
constexpr unsigned kMaxExtras = 64;
Extra g_extras[kMaxExtras];
unsigned g_nextras = 0;
unsigned g_computedFrame = 0;
bool g_swapped = false;

// The render-only skin buffer (CMesh::Calc writes skinned positions/normals into CChara's draw
// buffer at its cursor; the pass points CChara at this one instead, so the game's stays as it is).
// CMesh::Calc checks room against the game's own size, 0x58000.
constexpr unsigned kSkinBuf = 0x58000;
alignas(32) unsigned char g_skinBuf[kSkinBuf];

struct Counters {
    long long passes, objects, extraMargin, extraFar, alphaOnly, mismatches, skipCallback, skipBuffer,
        skipFull, swaps, swapDirty, skipGone, skipBank, bankPaged, bankFailed;
} g_c;

unsigned long long fnv(unsigned long long h, const void* p, unsigned n) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (unsigned i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}

bool add_range(void* p, unsigned size) {
    if (!p || !size) return true;
    if (g_nranges >= kMaxRanges || g_arenaUsed + 2 * size > kArena) return false;
    Range& r = g_ranges[g_nranges++];
    r.ptr = static_cast<unsigned char*>(p);
    r.size = size;
    r.game = g_arenaUsed;
    r.render = g_arenaUsed + ((size + 15u) & ~15u);
    r.kind = g_kind;
    g_arenaUsed += 2 * ((size + 15u) & ~15u);
    __builtin_memcpy(g_arena + r.game, r.ptr, size);
    return true;
}

bool add_model(CCharaPcs::CHandle* h, CChara::CModel* m) {
    g_kind = RK_FLAGS;
    bool ok = add_range(&h->m_flags, sizeof h->m_flags);
    g_kind = RK_MODEL;
    ok = ok && add_range(m, sizeof(CChara::CModel));
    g_kind = RK_NODES;
    ok = ok && add_range(m->m_nodes, m->m_data->m_nodeCount * sizeof(CChara::CNode));
    g_kind = RK_MESHES;
    ok = ok && add_range(m->m_meshes, m->m_data->m_meshCount * sizeof(CChara::CMesh));
    g_kind = RK_SKINS;
    for (unsigned i = 0; ok && i < m->m_data->m_meshCount; ++i) {
        CChara::CMesh::CRefData* ref = m->m_meshes[i].m_data;
        ok = add_range(ref->m_skins, ref->m_skinCount * sizeof(CChara::CSkin));
    }
    return ok;
}

// P-W1: CalcMatrix interpolates the model's animation (CAnimNode::Interp): it zeroes the anim's
// history (m_lastFrame, CCharaPcs::TryReleaseAnimBank's LRU age) and, when the anim's bank was paged
// out, allocates it on the game heap and copies it from ARAM (measured: dungeon, draw_distance=far,
// tick 7,011 on: chara_anim.cpp blocks, the heap's counters and the sound driver's DMA serial). The
// pass saves the history and the bank pointer (add_anim: restored after the pose, never swapped in for
// the drawing orders), and a bank that is out is paged into a host buffer of the pass's own, straight
// from ARAM's host storage (Aurora's AR is a buffer; the copy Interp would make, without the DMA queue
// or the heap), for the pose only. FFCC_P5_DRAWONLY_PLANT=bankskip: such models are not posed (the
// first P-W1 fix: 590 object-frames left out on dungeon with draw_distance=far).
extern "C" void* ARGetStorageAddress(void);
extern "C" u32 ARGetSize(void);
constexpr unsigned kBankArena = 4u << 20;
alignas(32) unsigned char g_bankArena[kBankArena];
unsigned g_bankUsed = 0;
int g_bankSkipPlant = -1;

bool anim_ready(const CChara::CModel* m) {
    return m->m_anim == 0 || m->m_anim->IsBanked();
}

bool add_anim(CChara::CModel* m) {
    if (m->m_anim == 0) return true;
    g_kind = RK_ANIM;
    return add_range(&m->m_anim->m_lastFrame, sizeof m->m_anim->m_lastFrame) &&
           add_range(&m->m_anim->m_bank, sizeof m->m_anim->m_bank);
}

unsigned long long bank_at(const CChara::CAnim* a) {   // the bank's ARAM address (Interp's copy source)
    return reinterpret_cast<unsigned long long>(Chara.m_amemLoadStage->GetTop()) +
           static_cast<unsigned long long>(a->m_bankAddress);
}

// whether a bank that is out can be paged from ARAM's host storage
bool can_page(const CChara::CModel* m) {
    const CChara::CAnim* a = m->m_anim;
    if (a == 0 || a->m_bank != 0) return true;
    return ARGetStorageAddress() && Chara.m_amemLoadStage && a->m_bankSize > 0 &&
           bank_at(a) + static_cast<unsigned long long>(a->m_bankSize) <= ARGetSize();
}

// After add_anim: a bank that is out paged into the pass's buffer (the anim's m_bank pointed at it until
// the ranges are put back); compute() checked can_page and the room first
bool page_bank(CChara::CModel* m) {
    CChara::CAnim* a = m->m_anim;
    if (a == 0 || a->IsBanked()) return true;
    unsigned char* aram = static_cast<unsigned char*>(ARGetStorageAddress());
    const unsigned long long at = bank_at(a);
    const unsigned size = static_cast<unsigned>(a->m_bankSize);
    const unsigned need = (size + 31u) & ~31u;
    if (!can_page(m) || g_bankUsed + need > kBankArena) return false;
    __builtin_memcpy(g_bankArena + g_bankUsed, aram + at, size);
    a->m_bank = g_bankArena + g_bankUsed;
    g_bankUsed += need;
    return true;
}

bool has_callbacks(const CChara::CModel* m) {
    return m->m_beforeCalcMatrixCallback || m->m_beforeDrawModelCallback || m->m_beforeMeshLockEnvCallback ||
           m->m_beforeDrawShadowLockEnvCallback || m->m_drawMeshDLCallback || m->m_drawShadowMeshDLCallback ||
           m->m_afterDrawMeshCallback || m->m_afterDrawModelCallback;
}

unsigned skin_bytes(const CChara::CModel* m) {
    unsigned n = 0;
    for (unsigned i = 0; i < m->m_data->m_meshCount; ++i) {
        const CChara::CMesh::CRefData* ref = m->m_meshes[i].m_data;
        if (ref->m_skinCount == 0) continue;
        n += ((ref->m_vertexCount * 6u + 0x1Fu) & ~0x1Fu) + ((ref->m_normalCount * 6u + 0x1Fu) & ~0x1Fu) + 0x40u;
    }
    return n;
}

bool model_ok(CCharaPcs::CHandle* h) { return h && h->m_model && h->m_model->m_data; }

// The global state a pose touches besides the saved ranges, and the invariant's hash over all of it.
struct Globals {
    u32 rng;
    uint32_t gqr[8];
    int drawBufferIndex;
    CChara::CDrawBuffer drawBuffers[2];
};
Globals save_globals() {
    Globals g;
    g.rng = port_msl_rand_state();
    for (int i = 0; i < 8; ++i) g.gqr[i] = gekko::g_gqr[i];
    g.drawBufferIndex = Chara.m_drawBufferIndex;
    g.drawBuffers[0] = Chara.m_drawBuffers[0];
    g.drawBuffers[1] = Chara.m_drawBuffers[1];
    return g;
}
unsigned long long hash_state(const Extra* x, unsigned nx) {
    unsigned long long h = 1469598103934665603ull;
    const u32 rng = port_msl_rand_state();
    h = fnv(h, &rng, sizeof rng);
    h = fnv(h, gekko::g_gqr, sizeof gekko::g_gqr);
    h = fnv(h, &Chara.m_drawBufferIndex, sizeof Chara.m_drawBufferIndex);
    h = fnv(h, Chara.m_drawBuffers, sizeof Chara.m_drawBuffers);
    for (unsigned i = 0; i < nx; ++i) {
        h = fnv(h, x[i].obj, sizeof(CGObject));
        for (unsigned r = x[i].firstRange; r < x[i].firstRange + x[i].nranges; ++r)
            h = fnv(h, g_ranges[r].ptr, g_ranges[r].size);
    }
    return h;
}

// The pose the game would have computed had the object been on screen (CGObject::update, lines
// "if ((m_displayFlags & 1) != 0)" and the weapon/shield blocks after it), into the live bytes.
void pose(CGObject* o, Extra& x, bool calcRan, float alpha, bool leak) {
    CChara::CModel* m = x.models[0];
    CTexAnimSet* texAnim = m->m_texAnimSet;
    m->m_texAnimSet = 0;                    // no texture-animation step (CTexAnimSet::AddFrame)
    if (!leak) m->m_flags10CBits.m_flag10C_80 = 1;   // spring bones at rest: dynamics() draws no RNG
    if (!calcRan) m->CalcMatrix();
    m->m_texAnimSet = texAnim;
    m->CalcSkin();
    m->m_lightAlpha = alpha;
    m->m_flagsA0Bits.m_flagA0_20 = 1;
    x.handles[0]->m_flags |= 1;
    for (int k = 1; k < 3; ++k) {
        CChara::CModel* w = x.models[k];
        if (!w) continue;
        const short node = k == 1 ? o->m_weaponAttachNode : o->m_shieldAttachNodeIndex;
        Mtx mtx;
        Mtx placed;
        PSMTXCopy(m->m_nodes[node].m_mtx, mtx);
        PSMTXTransApply(mtx, placed, o->m_worldPosition.x, o->m_worldPosition.y, o->m_worldPosition.z);
        w->SetMatrix(placed);
        CTexAnimSet* wt = w->m_texAnimSet;
        w->m_texAnimSet = 0;
        if (!leak) w->m_flags10CBits.m_flag10C_80 = 1;
        w->CalcMatrix();
        w->m_texAnimSet = wt;
        w->CalcSkin();
        w->m_lightAlpha = alpha;
        w->m_flagsA0Bits.m_flagA0_20 = 1;
        x.handles[k]->m_flags |= 1;
    }
    if (leak) Math.RandF();   // the planted leak: a draw from the shared RNG, never given back
}

bool still_there(const Extra& x) {
    for (CGObject* o = CFlat.FindGObjFirst(); o; o = CFlat.FindGObjNext(o)) {
        if (o != x.obj) continue;
        const CCharaPcs::CHandle* hs[3] = {o->m_charaModelHandle, o->m_weaponModelHandle, o->m_shieldModelHandle};
        for (int k = 0; k < 3; ++k)
            if (x.handles[k] && (hs[k] != x.handles[k] || hs[k]->m_model != x.models[k])) return false;
        return true;
    }
    return false;
}

void publish() {
    static bool keys = false;
    if (!keys) {   // the map exists from the first pass on, so a run that posed nothing reports 0
        keys = true;
        ffcc::status::count("p5_poses", "passes", 0);
        ffcc::status::count("p5_poses", "mismatches", 0);
    }
    static Counters last{};
    const long long* now = &g_c.passes;
    long long* prev = &last.passes;
    static const char* const names[] = {"passes", "objects", "extra_margin", "extra_far", "alpha_only",
                                        "mismatches", "skip_callback", "skip_buffer", "skip_full", "swaps",
                                        "swap_dirty", "skip_gone", "skip_bank", "bank_paged", "bank_failed"};
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (now[i] != prev[i]) ffcc::status::count("p5_poses", names[i], now[i] - prev[i]);
        prev[i] = now[i];
    }
}

void compute() {
    g_computedFrame = g_frame;
    g_nextras = 0;
    g_nranges = 0;
    g_arenaUsed = 0;
    g_bankUsed = 0;
    const float wsLimit = port_p5_ws_limit();
    const float ddFar = port_p5_dd_far();
    if (wsLimit <= 0.0f && ddFar <= 0.0f && port_cam_mode() != 1) return;
    if ((DbgMenuPcs.GetDbgFlag() & 0x8000) == 0) return;   // CHandle::Draw draws nothing then
    const bool leak = port_p5_pose_leak() != 0;
    if (g_bankSkipPlant < 0) g_bankSkipPlant = port_drawonly_plant_is("bankskip");

    const Globals before = save_globals();
    unsigned skinCursor = 0;
    unsigned posed = 0;
    for (CGObject* o = CFlat.FindGObjFirst(); o; o = CFlat.FindGObjNext(o)) {
        Entry* e = entry(o, false);
        if (!e || e->frame != g_frame || e->alphaFrame != g_frame) continue;   // not updated this pass
        if (!model_ok(o->m_charaModelHandle) || (o->m_displayFlags & 1) == 0) continue;
        const bool gameDrawn = o->m_weaponNodeFlagBits.m_unk20 != 0;
        const bool inView = e->in43 || e->inWide;   // inWide: the widened test or the local seat's view
        const float alpha = ddFar > 0.0f ? e->rAlpha : o->m_currentAlpha;
        const bool extra = !gameDrawn && inView && alpha > 0.0f;
        const bool alphaOnly = gameDrawn && ddFar > 0.0f && alpha != o->m_currentAlpha;
        if (!extra && !alphaOnly) continue;
        if (g_nextras >= kMaxExtras) {
            ++g_c.skipFull;
            continue;
        }
        Extra& x = g_extras[g_nextras];
        x = Extra{};
        x.obj = o;
        x.alpha = alpha;
        x.posed = extra;
        x.handles[0] = o->m_charaModelHandle;
        x.models[0] = o->m_charaModelHandle->m_model;
        if (extra) {
            if (model_ok(o->m_weaponModelHandle) && o->m_weaponAttachNode >= 0) {
                x.handles[1] = o->m_weaponModelHandle;
                x.models[1] = o->m_weaponModelHandle->m_model;
            }
            if (model_ok(o->m_shieldModelHandle) && o->m_shieldAttachNodeIndex >= 0) {
                x.handles[2] = o->m_shieldModelHandle;
                x.models[2] = o->m_shieldModelHandle->m_model;
            }
        } else {
            if (model_ok(o->m_weaponModelHandle)) {
                x.handles[1] = o->m_weaponModelHandle;
                x.models[1] = o->m_weaponModelHandle->m_model;
            }
            if (model_ok(o->m_shieldModelHandle)) {
                x.handles[2] = o->m_shieldModelHandle;
                x.models[2] = o->m_shieldModelHandle->m_model;
            }
        }
        bool cb = false;
        unsigned need = 0;
        for (int k = 0; k < 3; ++k) {
            if (!x.models[k]) continue;
            cb = cb || has_callbacks(x.models[k]);
            need += skin_bytes(x.models[k]);
        }
        if (cb) {
            ++g_c.skipCallback;
            continue;
        }
        if (extra && skinCursor + need > kSkinBuf) {
            ++g_c.skipBuffer;
            continue;
        }
        // the models whose CalcMatrix the pose runs (pose(): the body unless the game's ran this pass,
        // the weapon and shield always) need their animation's bank: one that is out is paged into the
        // pass's buffer (page_bank, after the ranges are saved); without room (or under the bankskip
        // control) the object is not posed
        unsigned bankNeed = 0;
        bool bankOut = false;
        for (int k = 0; extra && k < 3; ++k)
            if (x.models[k] && (k > 0 || e->calcFrame != g_frame) && !anim_ready(x.models[k])) {
                bankOut = true;
                bankNeed += (static_cast<unsigned>(x.models[k]->m_anim->m_bankSize) + 31u) & ~31u;
                if (!can_page(x.models[k])) bankNeed = kBankArena + 1;
            }
        if (bankOut && (g_bankSkipPlant || g_bankUsed + bankNeed > kBankArena)) {
            ++g_c.skipBank;
            continue;
        }

        const unsigned firstRange = g_nranges;
        const unsigned arenaMark = g_arenaUsed;
        bool ok = true;
        for (int k = 0; ok && k < 3; ++k) {
            if (!x.models[k]) continue;
            g_kind = RK_ALPHA;
            ok = extra ? add_model(x.handles[k], x.models[k]) && add_anim(x.models[k])
                       : add_range(&x.models[k]->m_lightAlpha, sizeof x.models[k]->m_lightAlpha);
        }
        if (!ok) {
            g_nranges = firstRange;
            g_arenaUsed = arenaMark;
            ++g_c.skipFull;
            continue;
        }
        x.firstRange = firstRange;
        x.nranges = g_nranges - firstRange;
        const unsigned long long h0 = hash_state(&x, 1);
        if (bankOut) {   // the banks paged in for the pose (m_bank put back with the ranges below)
            bool paged = true;
            for (int k = 0; k < 3; ++k)
                if (x.models[k] && (k > 0 || e->calcFrame != g_frame)) paged = page_bank(x.models[k]) && paged;
            ++g_c.bankPaged;
            if (!paged) ++g_c.bankFailed;
        }

        if (extra) {
            // CChara's draw buffer pointed at the render-only skin buffer for this pose
            CChara::CDrawBuffer& db = Chara.m_drawBuffers[Chara.m_drawBufferIndex];
            const CChara::CDrawBuffer saved = db;
            db.m_base = g_skinBuf;
            db.m_cursor = skinCursor;
            pose(o, x, e->calcFrame == g_frame, alpha, leak);
            skinCursor = db.m_cursor;
            db = saved;
            ++(e->in43 ? g_c.extraFar : g_c.extraMargin);
        } else {
            for (int k = 0; k < 3; ++k)
                if (x.models[k]) x.models[k]->m_lightAlpha = alpha;
            ++g_c.alphaOnly;
        }
        // keep the render bytes, put the game's back
        for (unsigned r = firstRange; r < g_nranges; ++r) {
            Range& rg = g_ranges[r];
            __builtin_memcpy(g_arena + rg.render, rg.ptr, rg.size);
            __builtin_memcpy(rg.ptr, g_arena + rg.game, rg.size);
        }
        if (!leak) port_msl_rand_restore(before.rng);
        for (int i = 0; i < 8; ++i) gekko::g_gqr[i] = before.gqr[i];
        Chara.m_drawBufferIndex = before.drawBufferIndex;
        Chara.m_drawBuffers[0] = before.drawBuffers[0];
        Chara.m_drawBuffers[1] = before.drawBuffers[1];
        if (hash_state(&x, 1) != h0) {
            if (!g_c.mismatches) ffcc::status::set("p5_poses_first_mismatch_pass", static_cast<long long>(g_frame));
            ++g_c.mismatches;
        }
        ++g_nextras;
        ++posed;
    }
    if (posed) {
        ++g_c.passes;
        g_c.objects += posed;
    }
}

// The orders that draw characters, by priority (the scenegraph tables: CCameraPcs::drawShadowBegin
// 0x2E, CCharaPcs::drawShadow 0x30, CPartPcs::drawShadow 0x31, CCameraPcs::drawShadowEnd 0x32,
// CCharaPcs::drawBefore 0x36, CPartPcs::drawCharaBefore 0x38, CCameraPcs::drawShadowChrBegin 0x39,
// CCharaPcs::draw 0x3B, CCameraPcs::draw 0x3D, CPartPcs::draw 0x3E (ppvDrawMng's sorted translucent
// models), CPartPcs::drawAfter 0x40, CCameraPcs::drawShadowEndAll 0x43, CCharaPcs::drawOverlap 0x46).
// Not: CGamePcs::draw0/draw2 (0x3A, 0x47: scripts run there), sound, GBA, the menus.
bool draw_order(int p) {
    switch (p) {
    case 0x2E: case 0x30: case 0x31: case 0x32: case 0x36: case 0x38: case 0x39: case 0x3B: case 0x3D:
    case 0x3E: case 0x40: case 0x43: case 0x46:
        return true;
    default:
        return false;
    }
}

void swap_in() {
    unsigned w = 0;
    for (unsigned i = 0; i < g_nextras; ++i) {
        Extra& x = g_extras[i];
        if (!still_there(x)) {   // gone since the pose (a script between orders): drop it
            ++g_c.skipGone;
            continue;
        }
        g_extras[w++] = x;
    }
    g_nextras = w;
    for (unsigned i = 0; i < g_nextras; ++i) {
        const Extra& x = g_extras[i];
        for (unsigned r = x.firstRange; r < x.firstRange + x.nranges; ++r) {
            Range& rg = g_ranges[r];
            if (rg.kind == RK_ANIM) continue;   // the pose's own (the anim's history, a paged bank): never drawn
            __builtin_memcpy(g_arena + rg.game, rg.ptr, rg.size);   // the game's bytes as they are now
            __builtin_memcpy(rg.ptr, g_arena + rg.render, rg.size);
        }
    }
    g_swapped = g_nextras != 0;
    if (g_swapped) ++g_c.swaps;
}

// In reverse (last in, first out): objects of one kind share their meshes' CSkin scratch, so their
// ranges overlap, and each swap_in saved what the one before it had put there.
void swap_out() {
    if (!g_swapped) return;
    for (unsigned i = g_nextras; i-- > 0;) {
        const Extra& x = g_extras[i];
        bool dirty = false;
        for (unsigned r = x.firstRange + x.nranges; r-- > x.firstRange;) {
            Range& rg = g_ranges[r];
            if (rg.kind == RK_ANIM) continue;   // never swapped in (swap_in)
            if (__builtin_memcmp(rg.ptr, g_arena + rg.render, rg.size) != 0) {
                if (!dirty) {   // which range and where (a diagnostic: the order wrote to it)
                    unsigned off = 0;
                    while (off < rg.size && rg.ptr[off] == g_arena[rg.render + off]) ++off;
                    static const char* const kinds[] = {"flags", "model", "nodes", "meshes", "skins", "alpha", "anim"};
                    char name[48];
                    const char* k = kinds[rg.kind];
                    unsigned n = 0;
                    while (*k) name[n++] = *k++;
                    name[n++] = '+';
                    for (int s = 12; s >= 0; s -= 4) name[n++] = "0123456789abcdef"[(off >> s) & 15];
                    name[n] = 0;
                    ffcc::status::count("p5_poses_dirty", name);
                }
                dirty = true;
            }
            __builtin_memcpy(rg.ptr, g_arena + rg.game, rg.size);
        }
        if (dirty) ++g_c.swapDirty;   // the order wrote to a posed object's ranges (only its drawing can)
    }
    g_swapped = false;
}

// split_camera (port/p5/camera.h, variant A): the local seat's view shows objects S does not
bool enabled() { return port_p5_ws_limit() > 0.0f || port_p5_dd_far() > 0.0f || port_cam_mode() == 1; }

// --- particle colours that follow their owner's alpha (draw distance) --------------------
// pppColor (a particle program, run in the particle calc) multiplies a bound set's colour alpha by
// its owner's model alpha (m_ownerScale, pppSetBindChrSync): the game's distance fade, so a glow on
// a monster beyond 750 faded with it even when draw distance showed the monster (seen at
// Mount Vellenge). The calc notes each such colour; when the set draws, inside the orders
// where the owner's render alpha is swapped in, its colours take that alpha from their unscaled
// accumulator (VColor::m_alpha), and the game's bytes go back right after the set's draw.
struct PartColor {
    _pppMngSt* mng;
    VColor* color;
};
constexpr unsigned kMaxPartColors = 8192;
PartColor g_partColors[kMaxPartColors];
unsigned g_nPartColors = 0;
struct Lent {
    unsigned char* p;
    unsigned char game;
};
Lent g_lent[kMaxPartColors];
unsigned g_nLent = 0;
long long g_partSets = 0, g_partLent = 0;

float model_alpha(const CGObject* o) {
    if (o->m_charaModelHandle && o->m_charaModelHandle->m_model) return o->m_charaModelHandle->m_model->m_lightAlpha;
    return o->m_currentAlpha;
}

}  // namespace

extern "C" {

void port_p5_bound(CGObject* o, float (*screenMtx)[4], int inView) {
    if (!enabled()) return;
    Entry* e = entry(o, true);
    if (!e) return;
    e->frame = g_frame;
    e->in43 = inView != 0;
    e->inWide = false;
    const float lim = port_p5_ws_limit();
    if (!inView && port_cam_bound_local(screenMtx, o->m_worldPosition.x, o->m_worldPosition.y, o->m_worldPosition.z,
                                        o->m_nearColRadius)) {
        e->inWide = true;   // split_camera: inside the local seat's view (S's translated)
        return;
    }
    if (lim <= 0.0f || inView) {
        e->inWide = inView != 0;
        return;
    }
    // CGObject::boundCheck's test (8 corners of the near-collision cube in clip space) with the
    // x limit widened; y as the game's
    int mask = 0x1F;
    for (int k = 0; k < 8 && mask != 0; ++k) {
        Vec c;
        Vec4d p;
        c.x = o->m_worldPosition.x + ((k & 1) ? -o->m_nearColRadius : o->m_nearColRadius);
        c.y = o->m_worldPosition.y + ((k & 4) ? -o->m_nearColRadius : o->m_nearColRadius);
        c.z = o->m_worldPosition.z + ((k & 2) ? -o->m_nearColRadius : o->m_nearColRadius);
        Math.MTX44MultVec4(screenMtx, &c, &p);
        if (p.w > 0.0f) mask &= ~0x10;
        if (mask == 0) break;
        const float iw = 1.0f / p.w;
        const float x = p.x * iw;
        const float y = p.y * iw;
        if (x > -lim) mask &= ~1;
        if (y > -1.0f) mask &= ~2;
        if (x < lim) mask &= ~4;
        if (y < 1.0f) mask &= ~8;
    }
    e->inWide = mask == 0;
}

void port_p5_fade(CGObject* o, float alphaTarget) {
    if (!enabled()) return;
    Entry* e = entry(o, false);   // port_p5_bound made it (boundCheck runs just before)
    if (!e || e->frame != g_frame) return;
    const float far = port_p5_dd_far();
    if (e->alphaFrame + 1 != g_frame) {
        e->rAlpha = o->m_currentAlpha;   // first seen (or after a gap): start from the game's alpha
    } else if (far > 0.0f) {
        // CGObject::update's fade with the far plane's distance (the world map keeps its own 10,000)
        const float vis = o->m_screenDepth > far ? 0.0f : 1.0f;
        const float d = alphaTarget * vis - e->rAlpha;
        e->rAlpha += (d < -o->m_alphaStep) ? -o->m_alphaStep : ((o->m_alphaStep < d) ? o->m_alphaStep : d);
        e->rAlpha = (e->rAlpha < 0.0f) ? 0.0f : ((1.0f < e->rAlpha) ? 1.0f : e->rAlpha);
        if ((o->m_displayFlags & 0x1000) != 0) e->rAlpha = alphaTarget;
    }
    e->alphaFrame = g_frame;
}

// CCameraPcs::GetShadowRect (drawShadowBegin): an object drawn this pass from a render-only pose
// or at its render alpha casts the full-screen shadow as the game's own would at alpha 1
int port_p5_shadow_caster(CGObject* o) {
    if (!enabled() || g_computedFrame != g_frame) return 0;
    for (unsigned i = 0; i < g_nextras; ++i)
        if (g_extras[i].obj == o) return (g_extras[i].alpha == 1.0f || (o->m_displayFlags & 0x80)) ? 1 : 0;
    return 0;
}

void port_p5_calc_ran(CGObject* o) {
    if (!enabled()) return;
    if (Entry* e = entry(o, false)) e->calcFrame = g_frame;
}

void port_p5_order(int priority, int phase) {
    port_p5_ws_order(priority, phase);
    port_cam_order(priority, phase);   // the split camera's views (port/p5/camera.h)
    port_photo_order(priority, phase);   // photo mode (port/p5/photo.h): its tags; the freeze after drawEnd
    if (!enabled()) return;
    if (priority < 0) {   // a new pass
        g_nPartColors = 0;
        if (g_swapped) swap_out();
        ++g_frame;
        g_nextras = 0;
        if ((g_frame & 255) == 0) compact();
        publish();
        return;
    }
    if (!draw_order(priority)) return;
    if (phase == 0) {
        if (g_computedFrame != g_frame) compute();
        swap_in();
    } else {
        swap_out();
    }
}

void port_p5_part_color(_pppMngSt* mng, VColor* color) {
    if (port_p5_dd_far() <= 0.0f || !mng->m_owner || mng->m_nodeScaleInitialized != 0) return;
    if (g_nPartColors >= kMaxPartColors) {
        ffcc::status::count("p5_part_alpha", "table_full", 1);
        return;
    }
    g_partColors[g_nPartColors++] = PartColor{mng, color};
}

// CPartMng::pppDraw left the set out for its .pdt distance (m_cullRadiusSq): counted when its owner
// is drawn this pass only because of draw distance or widescreen (a measurement; the cull is kept)
void port_p5_part_culled(_pppMngSt* mng) {
    if (!enabled() || !mng->m_owner || g_computedFrame != g_frame) return;
    for (unsigned i = 0; i < g_nextras; ++i)
        if (g_extras[i].obj == mng->m_owner && g_extras[i].alpha > 0.0f) {
            ffcc::status::count("p5_part_alpha", "dist_culled_shown", 1);
            return;
        }
}

void port_p5_part_draw(_pppMngSt* mng, int phase) {
    if (port_p5_dd_far() <= 0.0f) return;
    if (phase != 0) {   // the game's bytes back, last in first out
        for (unsigned i = g_nLent; i-- > 0;) *g_lent[i].p = g_lent[i].game;
        g_nLent = 0;
        return;
    }
    g_nLent = 0;
    if (!mng->m_owner || mng->m_nodeScaleInitialized != 0 || !mng->m_useOwnerScaleSign) return;
    const float a = model_alpha(mng->m_owner);   // inside a drawing order: the render alpha
    if (a == mng->m_ownerScale) return;
    // FFCC_P5_PART_ALPHA=0 (the control, pose_tests): nothing lent; the sets drawn at the game's
    // fade while their owner shows at a higher render alpha are counted instead
    if (!port_p5_part_alpha_on()) {
        if (a > mng->m_ownerScale) ffcc::status::count("p5_part_alpha", "faded", 1);
        return;
    }
    for (unsigned i = 0; i < g_nPartColors; ++i) {
        if (g_partColors[i].mng != mng) continue;
        VColor* c = g_partColors[i].color;
        unsigned char* p = &c->m_color.rgba[3];
        g_lent[g_nLent++] = Lent{p, *p};
        // pppColor's own rule: unscaled at alpha 1, else the accumulator times the alpha
        *p = a == 1.0f ? (u8)(c->m_alpha >> 7) : (u8)((float)(c->m_alpha >> 7) * a);
    }
    if (g_nLent) {
        ++g_partSets;
        g_partLent += g_nLent;
        ffcc::status::count("p5_part_alpha", "sets", 1);
        ffcc::status::count("p5_part_alpha", "colours", g_nLent);
    }
}

// P-W1, CModel::Draw and DrawShadow bind the model data's shared material set to the instance's
// texture set (CMaterialSet::SetTextureSet: each material's texture pointers, TEV bits and texture shifts, and
// the textures' reference counts), so the set would keep whichever instance drew last. Which instance that is
// depends on the picture: an object only a wider or farther picture shows, one whose fade a farther picture has
// already finished (its shadow drawn, or it drawn in the opaque order), so two online players with different
// picture options held different game memory (measured: draw_distance=far against near, a material's texture and
// two CTexture reference counts). So every draw borrows the set: phase 0 keeps the materials and every reference
// count the bind can touch and returns 1 (the caller then calls phase 1, which puts them back); what a set holds
// between draws is what the game's own loads and texture changes left, on every peer. The counts are held one
// higher during the draw, so the bind never frees a texture. Draws nest (a model's callback that draws another).
namespace {
constexpr unsigned kMaxLendMats = 1024;
constexpr unsigned kMaxLendRefs = 2048;
constexpr unsigned kMaxLendDepth = 8;
struct MatKeep {
    CMaterial* m;
    unsigned char bytes[sizeof(CMaterial)];
};
struct RefKeep {
    CTexture* t;
    int ref;
};
struct LendMark {
    unsigned mats, refs;
};
MatKeep g_lendMats[kMaxLendMats];
RefKeep g_lendRefs[kMaxLendRefs];
LendMark g_lendMarks[kMaxLendDepth];   // where each open lend starts
unsigned g_nLendMats = 0, g_nLendRefs = 0, g_nLendMarks = 0;
int g_lendPlant = -1;

bool keep_ref(CTexture* t, unsigned from) {
    if (!t) return true;
    for (unsigned i = from; i < g_nLendRefs; ++i)
        if (g_lendRefs[i].t == t) return true;
    if (g_nLendRefs >= kMaxLendRefs) return false;
    g_lendRefs[g_nLendRefs++] = RefKeep{t, t->refCount};
    ++t->refCount;
    return true;
}

void lend_back(const LendMark& k, bool materials) {
    if (materials)
        for (unsigned i = k.mats; i < g_nLendMats; ++i)
            __builtin_memcpy(g_lendMats[i].m, g_lendMats[i].bytes, sizeof(CMaterial));
    for (unsigned i = k.refs; i < g_nLendRefs; ++i) g_lendRefs[i].t->refCount = g_lendRefs[i].ref;
    g_nLendMats = k.mats;
    g_nLendRefs = k.refs;
}

bool is_posed_model(const CChara::CModel* m) {
    if (!g_swapped) return false;
    for (unsigned i = 0; i < g_nextras; ++i)
        if (g_extras[i].posed)
            for (int k = 0; k < 3; ++k)
                if (g_extras[i].models[k] == m) return true;
    return false;
}
}  // namespace

int port_p5_model_lend(CChara::CModel* m, int phase) {
    if (phase) {
        if (g_nLendMarks) lend_back(g_lendMarks[--g_nLendMarks], true);
        return 0;
    }
    if (g_lendPlant < 0) g_lendPlant = port_drawonly_plant_is("matlend");   // the control: nothing lent
    if (g_lendPlant || !m || !m->m_data) return 0;
    CMaterialSet* set = m->m_data->m_materialSet;
    if (!set) return 0;
    const LendMark mark{g_nLendMats, g_nLendRefs};
    bool ok = g_nLendMarks < kMaxLendDepth;
    const unsigned long n = set->m_materials.GetSize();
    for (unsigned long i = 0; ok && i < n; ++i) {
        CMaterial* mat = set->m_materials[i];
        if (!mat) continue;
        if (g_nLendMats >= kMaxLendMats) {
            ok = false;
            break;
        }
        g_lendMats[g_nLendMats].m = mat;
        __builtin_memcpy(g_lendMats[g_nLendMats].bytes, mat, sizeof(CMaterial));
        ++g_nLendMats;
        for (int t = 0; ok && t < 4; ++t) ok = keep_ref(mat->m_textureData.m_textures[t], mark.refs);
    }
    if (CTextureSet* ts = m->m_texSet) {
        const int nt = ts->GetNumTexture();
        for (int i = 0; ok && i < nt; ++i) ok = keep_ref(ts->GetTexture(i), mark.refs);
    }
    if (!ok) {
        lend_back(mark, false);
        ffcc::status::count("p5_poses", "lend_refused", 1);
        return 0;
    }
    g_lendMarks[g_nLendMarks++] = mark;
    if (is_posed_model(m)) ffcc::status::count("p5_poses", "materials_lent", 1);   // the extras' alone
    return 1;
}

}  // extern "C"
