// port/p5/drawonly.cpp: P-W1: what the picture options draw differently is
// kept outside the game's memory, so two peers with different picture settings hold the same simulated
// state (the digest). 
//
//  - GXLoadTexObj: the SDK (and Aurora's copy of it) writes the texture map's register ids into the
//    texture object's top bytes (mode0, mode1, image0, image3), and texture objects live in the game's
//    memory (CTexture in MEM1, CCameraPcs's shadow texture in its statics). Which slot a texture was last
//    bound to is the drawing's business: the wrapper puts the object's own 16 bytes back after the load.
//    Aurora reads them only during the call (the emitted metadata is by value).
//  - Texture and palette ids: GXInitTexObj and GXInitTlutObj take the object's id from a counter of
//    Aurora's and store it in the object, in the game's memory. One more or one fewer object set up while
//    drawing (a particle set in the widened picture's sides, a message window another player reads) and every
//    later id differs between two peers. The wrappers keep the ids here, by the object's address, and leave 0 in
//    the game's; the load puts the id into a copy. An object that wasn't set up at its address (a copied struct,
//    memory a rollback restored) takes the id of the last one set up with the same image.
//  - The map's frustum cull (widescreen, the split camera): CMapMng::SetViewMtx keeps the game's own
//    matrices in g_MapMng and the widened ones here; COctTree::SetDrawFlag and CMapObj::SetDrawFlag
//    compute the picture's flags first and keep them here, then the game's own (into the game's
//    memory); the draw sites read the picture's (port_oct_drawn, port_mapobj_drawn).
//
//  - Lent values (port_drawonly_lend): a value the picture needs in the game's memory only while it
//    draws (the split camera's particle sort depths) is written for the draw and the game's put back.
//
// FFCC_P5_DRAWONLY_PLANT=texobj | texid | mapcull | lend (tools/port/render_digest.py's planted controls): the
// texture object's bytes are left as the load wrote them, the ids are left in the game's objects, the map's widened cull is written into the
// game's memory, or a lent value is never given back, each as before P-W1: the render-only digest check
// must then fail.
#include "drawonly.h"

#include <dolphin/gx.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "../p6/rb_section.h"
#include "../p6/state.h"
#include "../status.h"

namespace {

int plant() {
    static const int p = [] {
        const char* v = std::getenv("FFCC_P5_DRAWONLY_PLANT");
        int r = 0;
        if (v && !std::strcmp(v, "texobj")) r = 1;
        else if (v && !std::strcmp(v, "mapcull")) r = 2;
        else if (v && !std::strcmp(v, "lend")) r = 3;
        else if (v && !std::strcmp(v, "sim")) r = 4;
        else if (v && !std::strcmp(v, "texid")) r = 5;
        if (r) ffcc::status::set("p5_drawonly_plant", v);
        return r;
    }();
    return p;
}

// --- the texture and palette ids ------------------------------------------------------------------
// Aurora's GXTexObj_ and GXTlutObj_ (lib/gfx/texture.hpp): the image's fields and the id's word. checked_layout()
// proves the id's place at the first use: two objects set up alike differ in that word alone, by one.
template <class Obj, size_t kId>
struct Ids {
    using Image = std::tuple<const void*, unsigned, unsigned, unsigned>;   // the data and its size and format
    struct Known {
        Image image;
        unsigned id;
    };
    std::unordered_map<const void*, Known> at;   // by the object's address
    std::map<Image, unsigned> last;              // the last id set up with this image
    long long byImage = 0, fresh = 0;

    static unsigned word(const void* o, size_t off) {
        unsigned v;
        std::memcpy(&v, static_cast<const char*>(o) + off, 4);
        return v;
    }
    static void set_id(Obj* o, unsigned id) { std::memcpy(reinterpret_cast<char*>(o) + kId, &id, 4); }

    void note(Obj* o, const Image& image) {
        const unsigned id = word(o, kId);
        at[o] = {image, id};
        last[image] = id;
        if (plant() != 5) set_id(o, 0);
    }
    // the id to load o with; fresh_id sets up a new object with the same image
    template <class Fresh>
    unsigned find(const Obj* o, const Image& image, Fresh fresh_id) {
        if (const unsigned own = word(o, kId)) return own;   // set up past the wrappers (a host object)
        if (const auto it = at.find(o); it != at.end() && it->second.image == image) return it->second.id;
        if (const auto it = last.find(image); it != last.end()) {
            ++byImage;
            return it->second;
        }
        ++fresh;
        return last[image] = fresh_id();
    }
};
constexpr size_t kTexData = 24, kTexWidth = 32, kTexHeight = 36, kTexFormat = 40, kTexId = 48;
constexpr size_t kTlutEntries = 8, kTlutData = 16, kTlutFormat = 24, kTlutId = 28;
Ids<GXTexObj, kTexId> g_tex;
Ids<GXTlutObj, kTlutId> g_tlut;

template <class Obj>
void checked_layout(const Obj& a, const Obj& b, size_t id, const char* what) {
    unsigned char x[sizeof(Obj)], y[sizeof(Obj)];
    std::memcpy(x, &a, sizeof x);
    std::memcpy(y, &b, sizeof y);
    unsigned ia, ib;
    std::memcpy(&ia, x + id, 4);
    std::memcpy(&ib, y + id, 4);
    std::memset(x + id, 0, 4);
    std::memset(y + id, 0, 4);
    if (ib == ia + 1 && !std::memcmp(x, y, sizeof x)) return;
    std::fprintf(stderr, "[drawonly] %s: the id is not at +%zu (Aurora's layout changed)\n", what, id);
    std::abort();
}
void check_layouts() {
    static const bool once = [] {
        static unsigned char bytes[32];
        GXTexObj a, b;
        std::memset(&a, 0, sizeof a);
        std::memset(&b, 0, sizeof b);
        (GXInitTexObj)(&a, bytes, 4, 4, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE);
        (GXInitTexObj)(&b, bytes, 4, 4, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE);
        checked_layout(a, b, kTexId, "GXTexObj");
        GXTlutObj c, d;
        std::memset(&c, 0, sizeof c);
        std::memset(&d, 0, sizeof d);
        (GXInitTlutObj)(&c, bytes, GX_TL_IA8, 16);
        (GXInitTlutObj)(&d, bytes, GX_TL_IA8, 16);
        checked_layout(c, d, kTlutId, "GXTlutObj");
        return true;
    }();
    (void)once;
}
Ids<GXTexObj, kTexId>::Image tex_image(const GXTexObj* o) {
    const void* data;
    std::memcpy(&data, reinterpret_cast<const char*>(o) + kTexData, sizeof data);
    return {data, g_tex.word(o, kTexWidth), g_tex.word(o, kTexHeight), g_tex.word(o, kTexFormat)};
}
Ids<GXTlutObj, kTlutId>::Image tlut_image(const GXTlutObj* o) {
    const void* data;
    std::memcpy(&data, reinterpret_cast<const char*>(o) + kTlutData, sizeof data);
    return {data, g_tlut.word(o, kTlutEntries) & 0xFFFFu, 0u, g_tlut.word(o, kTlutFormat)};
}

// --- the map's cull ------------------------------------------------------------------------------
bool g_cullDual = false;
float g_cullMtx[2][3][4];

constexpr int kTrees = 16;   // CMapMng::m_octTreeArray
struct TreeBits {
    const void* pool = nullptr;
    int count = 0;
    bool valid = false;
    std::vector<unsigned char> bits;
};
TreeBits g_trees[kTrees];

constexpr int kMapObjs = 512;   // CMapMng::m_mapObjArray
unsigned char g_objBit[kMapObjs];
unsigned char g_objValid[kMapObjs];

struct Lent {
    unsigned char* p;
    unsigned n;
    unsigned char bytes[16];
};
std::vector<Lent> g_lent;
struct Kept {
    unsigned char* p;
    size_t off;
    unsigned n;
};
std::vector<Kept> g_kept;
std::vector<unsigned char> g_keptBytes;
std::vector<const void*> g_split;

struct Counters {
    long long texLoads, cullPasses, nodesDiffer, objsDiffer, lent, keptSets;
} g_c;

void publish() {
    static Counters last{};
    if (g_c.keptSets != last.keptSets) ffcc::status::count("p5_drawonly", "kept_sets", g_c.keptSets - last.keptSets);
    if (g_c.lent != last.lent) ffcc::status::count("p5_drawonly", "lent", g_c.lent - last.lent);
    if (g_c.cullPasses != last.cullPasses) ffcc::status::count("p5_drawonly", "cull_passes", g_c.cullPasses - last.cullPasses);
    if (g_c.nodesDiffer != last.nodesDiffer) ffcc::status::count("p5_drawonly", "nodes_differ", g_c.nodesDiffer - last.nodesDiffer);
    if (g_c.objsDiffer != last.objsDiffer) ffcc::status::count("p5_drawonly", "mapobjs_differ", g_c.objsDiffer - last.objsDiffer);
    last = g_c;
}

}  // namespace

extern "C" {

void port_gx_init_tex_obj(GXTexObj* obj, const void* data, u16 width, u16 height, u32 format, GXTexWrapMode wrap_s,
                          GXTexWrapMode wrap_t, GXBool mipmap) {
    check_layouts();
    (GXInitTexObj)(obj, data, width, height, static_cast<GXTexFmt>(format), wrap_s, wrap_t, mipmap);
    g_tex.note(obj, tex_image(obj));
}

void port_gx_init_tex_obj_ci(GXTexObj* obj, const void* data, u16 width, u16 height, GXCITexFmt format,
                             GXTexWrapMode wrap_s, GXTexWrapMode wrap_t, GXBool mipmap, u32 tlut) {
    check_layouts();
    (GXInitTexObjCI)(obj, data, width, height, format, wrap_s, wrap_t, mipmap, tlut);
    g_tex.note(obj, tex_image(obj));
}

void port_gx_init_tlut_obj(GXTlutObj* obj, const void* data, GXTlutFmt format, u16 entries) {
    check_layouts();
    (GXInitTlutObj)(obj, data, format, entries);
    g_tlut.note(obj, tlut_image(obj));
}

void port_gx_load_tex_obj(GXTexObj* obj, GXTexMapID id) {
    const auto image = tex_image(obj);
    GXTexObj c;
    std::memcpy(&c, obj, sizeof c);
    g_tex.set_id(&c, g_tex.find(obj, image, [&] {
        GXTexObj n;
        (GXInitTexObj)(&n, std::get<0>(image), 4, 4, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE);
        return g_tex.word(&n, kTexId);
    }));
    (GXLoadTexObj)(&c, id);
    if (plant() == 1) std::memcpy(obj, &c, 16);
}

void port_gx_load_tlut(GXTlutObj* obj, u32 idx) {
    const auto image = tlut_image(obj);
    GXTlutObj c;
    std::memcpy(&c, obj, sizeof c);
    g_tlut.set_id(&c, g_tlut.find(obj, image, [&] {
        GXTlutObj n;
        (GXInitTlutObj)(&n, std::get<0>(image), GX_TL_IA8, 16);
        return g_tlut.word(&n, kTlutId);
    }));
    (GXLoadTlut)(&c, idx);
}

void port_map_cull_set(const float (*primary)[4], const float (*secondary)[4]) {
    g_cullDual = primary != nullptr;
    if (!g_cullDual) return;
    std::memcpy(g_cullMtx[0], primary, sizeof g_cullMtx[0]);
    std::memcpy(g_cullMtx[1], secondary, sizeof g_cullMtx[1]);
}

// the picture's cull is saved and restored with each P6 slot (port/p6/state.cpp), never digested
// (it is the local picture's, different per peer by nature). The game's calc sets it (CMapMng::SetViewMtx,
// the octrees' and map objects' SetDrawFlag) and the draw orders of the same pass read it; a town pass
// spans two fields, so a slot can sit between them: restored without it, the rest of the pass drew with
// the abandoned timeline's cull (the probe: CLightPcs's bump matrices of the object drawn last differed
// at field 5,530 of mp2_apart). FFCC_RB_SKIP_SECTION=drawonly leaves it out (the control).
}  // extern "C"
namespace {
template <class T>
void put(std::vector<unsigned char>& o, const T& v) {
    const unsigned char* b = reinterpret_cast<const unsigned char*>(&v);
    o.insert(o.end(), b, b + sizeof v);
}
std::vector<unsigned char> cull_blob() {
    std::vector<unsigned char> o;
    put(o, g_cullDual);
    put(o, g_cullMtx);
    for (const TreeBits& t : g_trees) {
        put(o, t.pool);
        put(o, t.count);
        put(o, t.valid);
        const size_t c = t.count > 0 ? size_t(t.count) : 0, have = std::min(c, t.bits.size());
        o.insert(o.end(), t.bits.begin(), t.bits.begin() + have);
        o.insert(o.end(), c - have, 0);
    }
    put(o, g_objBit);
    put(o, g_objValid);
    return o;
}
std::vector<unsigned char> g_blob;   // the newest save's, between port_drawonly_rb_size and _save
}  // namespace
extern "C" {

size_t port_drawonly_rb_size(void) {
    g_blob = cull_blob();
    return g_blob.size();
}

void port_drawonly_rb_save(unsigned char* out, size_t n) {
    if (n == g_blob.size() && n) std::memcpy(out, g_blob.data(), n);
}

// Returns the bytes read, PORT_RB_SHORT for a blob that ended before the format (port/p6/rb_section.h)
size_t port_drawonly_rb_restore(const unsigned char* p, size_t n) {
    size_t at = 0;
    auto get = [&](void* v, size_t k) {
        if (at + k > n) return false;
        std::memcpy(v, p + at, k);
        at += k;
        return true;
    };
    if (!get(&g_cullDual, sizeof g_cullDual) || !get(g_cullMtx, sizeof g_cullMtx)) return PORT_RB_SHORT;
    for (TreeBits& t : g_trees) {
        if (!get(&t.pool, sizeof t.pool) || !get(&t.count, sizeof t.count) || !get(&t.valid, sizeof t.valid))
            return PORT_RB_SHORT;
        const size_t c = t.count > 0 ? size_t(t.count) : 0;
        if (t.bits.size() < c) t.bits.resize(c);
        if (at + c > n) return PORT_RB_SHORT;
        std::memcpy(t.bits.data(), p + at, c);
        at += c;
    }
    if (!get(g_objBit, sizeof g_objBit) || !get(g_objValid, sizeof g_objValid)) return PORT_RB_SHORT;
    return at;
}

int port_map_cull_dual(void) { return g_cullDual ? 1 : 0; }
int port_map_cull_plant(void) { return plant() == 2 ? 1 : 0; }

void port_map_cull_mtx(int which, float (*out)[4]) { std::memcpy(out, g_cullMtx[which ? 1 : 0], sizeof g_cullMtx[0]); }

unsigned char* port_oct_render_bits(int tree, const void* pool, int count) {
    if (tree < 0 || tree >= kTrees || count <= 0) return nullptr;
    TreeBits& t = g_trees[tree];
    t.pool = pool;
    t.count = count;
    t.valid = false;
    if (int(t.bits.size()) < count) t.bits.resize(size_t(count));
    return t.bits.data();
}

void port_oct_render_done(int tree, int valid, int differ) {
    if (tree < 0 || tree >= kTrees) return;
    g_trees[tree].valid = valid != 0;
    if (valid) {
        ++g_c.cullPasses;
        g_c.nodesDiffer += differ;
        if (tree == 0) publish();
    }
}

void port_oct_render_off(int tree) {
    if (tree >= 0 && tree < kTrees) g_trees[tree].valid = false;
}

int port_oct_drawn(int tree, const void* pool, int node, int gameBit) {
    if (tree < 0 || tree >= kTrees) return gameBit;
    const TreeBits& t = g_trees[tree];
    if (!t.valid || t.pool != pool || node < 0 || node >= t.count) return gameBit;
    return t.bits[size_t(node)];
}

void port_mapobj_render(int index, int valid, int bit, int gameBit) {
    if (index < 0 || index >= kMapObjs) return;
    g_objValid[index] = valid ? 1 : 0;
    g_objBit[index] = bit ? 1 : 0;
    if (valid && (bit != 0) != (gameBit != 0)) ++g_c.objsDiffer;
}

int port_mapobj_drawn(int index, int gameBit) {
    if (index < 0 || index >= kMapObjs || !g_objValid[index]) return gameBit;
    return g_objBit[index];
}

void port_drawonly_lend(void* p, const void* value, unsigned n) {
    if (!p || !n || n > sizeof(Lent::bytes)) return;
    if (plant() == 3) {   // the control: the value written, never given back
        std::memcpy(p, value, n);
        return;
    }
    Lent l;
    l.p = static_cast<unsigned char*>(p);
    l.n = n;
    std::memcpy(l.bytes, p, n);
    g_lent.push_back(l);
    std::memcpy(p, value, n);
    ++g_c.lent;
}

// --- the write check (FFCC_P5_DRAWONLY_CHECK=1) ---------------------------------------------------
// The draw-only statics the portable digest reads as 0 (state.h add_drawonly, state.cpp kDrawOnlySyms)
// are hashed at every scenegraph boundary (system.cpp: before and after each order, flags & 1 = a
// drawing order); a change is counted by where it happened: "draw" (a drawing order other than CGamePcs's
// 0x3A / 0x47, where scripts run), else "<where>:<range>@<priority>" with where = script (CGamePcs's
// drawing orders), calc (an order that does not draw) or between (outside the orders). The judgement
// (tools/port/render_digest.py): nothing but "draw". FFCC_P5_DRAWONLY_PLANT=sim: at pass 600, one byte
// of the first masked range flipped in the first order that does not draw (the check must see it).
namespace {
bool check_on() {
    static const bool on = [] {
        const char* v = std::getenv("FFCC_P5_DRAWONLY_CHECK");
        return v && *v && *v != '0';
    }();
    return on;
}
std::vector<unsigned long long> g_last;
long long g_checked = 0, g_pass = 0;
bool g_planted = false;
}  // namespace

void port_drawonly_order(int priority, unsigned flags, int phase) {
    if (priority < 0 || (flags & 1) != 0 || priority == 0x27) ffcc::state::draw_writes(priority, phase);   // FFCC_P5_DRAWONLY_LIST
    if (!check_on()) return;
    const size_t n = ffcc::state::drawonly_count();
    if (!n) return;
    if (priority < 0) ++g_pass;
    if (g_last.size() != n) {
        g_last.assign(n, 0);
        for (size_t i = 0; i < n; ++i) g_last[i] = ffcc::state::drawonly_hash(i);
        return;
    }
    if (plant() == 4 && !g_planted && g_pass >= 600 && priority >= 0 && phase == 0 && !(flags & 1)) {
        g_planted = true;   // after this boundary's hashes below, so the order's own write is seen at phase 1
    }
    ++g_checked;
    // a drawing order: the scenegraph's (flags & 1), and CGraphicPcs::drawFlip (0x27, flags 0xC: the
    // frame's copy and flip, every frame)
    const bool drawing = priority >= 0 && phase == 1 && ((flags & 1) != 0 || priority == 0x27);
    const bool script = drawing && (priority == 0x3A || priority == 0x47);
    for (size_t i = 0; i < n; ++i) {
        const unsigned long long h = ffcc::state::drawonly_hash(i);
        if (h == g_last[i]) continue;
        g_last[i] = h;
        if (drawing && !script) {
            ffcc::status::count("p5_drawonly_writes", "draw", 1);
            continue;
        }
        const char* nm = ffcc::state::drawonly_name(i);
        if (nm[0] == 'g' && nm[1] == ':') {   // proven by the code (state.cpp kDrawOnlySyms): reported only
            ffcc::status::count("p5_drawonly_writes", "code_proven", 1);
            continue;
        }
        char key[200];
        const char* where = script ? "script" : (priority >= 0 && phase == 1) ? "calc" : "between";
        std::snprintf(key, sizeof key, "%s:%.120s@%x", where, ffcc::state::drawonly_name(i), priority < 0 ? 0xFFFF : priority);
        ffcc::status::count("p5_drawonly_writes", key, 1);
    }
    if (g_planted && plant() == 4 && phase == 0) {
        static bool once = false;
        if (!once) {
            once = true;
            for (size_t i = 0; i < n; ++i) {   // the first range the check judges ("d:"): the order "writes" it
                const char* nm = ffcc::state::drawonly_name(i);
                if (nm[0] == 'd' && nm[1] == ':') {
                    static_cast<unsigned char*>(ffcc::state::drawonly_ptr(i))[0] ^= 1;
                    ffcc::status::set("p5_drawonly_plant_range", nm);
                    break;
                }
            }
        }
    }
    if ((g_checked & 63) == 1) ffcc::status::set("p5_drawonly_checked", g_checked);
}

int port_drawonly_plant_is(const char* name) {
    const char* v = std::getenv("FFCC_P5_DRAWONLY_PLANT");
    const int on = v && name && !std::strcmp(v, name);
    if (on) ffcc::status::set("p5_drawonly_plant", v);
    return on;
}

void port_drawonly_split_mark(const void* mng) {
    for (const void* m : g_split)
        if (m == mng) return;
    g_split.push_back(mng);
}

int port_drawonly_split_is(const void* mng) {
    for (const void* m : g_split)
        if (m == mng) return 1;
    return 0;
}

void port_drawonly_split_clear(void) {
    g_split.clear();
    publish();
}

void port_drawonly_keep(void* p, unsigned n) {
    if (!p || !n || plant() == 3) return;   // the lend control: nothing kept
    Kept k;
    k.p = static_cast<unsigned char*>(p);
    k.off = g_keptBytes.size();
    k.n = n;
    g_keptBytes.insert(g_keptBytes.end(), k.p, k.p + n);
    g_kept.push_back(k);
}

void port_drawonly_keep_return(void) {
    for (size_t i = g_kept.size(); i-- > 0;) std::memcpy(g_kept[i].p, g_keptBytes.data() + g_kept[i].off, g_kept[i].n);
    if (!g_kept.empty()) ++g_c.keptSets;
    g_kept.clear();
    g_keptBytes.clear();
}

void port_drawonly_return(void) {
    for (size_t i = g_lent.size(); i-- > 0;) std::memcpy(g_lent[i].p, g_lent[i].bytes, g_lent[i].n);
    g_lent.clear();
}

}  // extern "C"
