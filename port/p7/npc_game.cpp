// port/p7/npc_game.cpp: concurrent NPC talk, the
// talk observer's game-state reads (port/p7/npc_probe.cpp: the switch, the spec, the file). Reads only.
// Compiled with the game's flags and headers (tools/port/build.py GAME_FLAG_PORT) and linked only into
// ffcc.exe (SKELETON_SKIP); no host C library here (MSL comes first): the host side formats.
#include "ffcc/cflat_runtime2.h"
#include "ffcc/game.h"
#include "ffcc/gobject.h"

#include <string.h>

extern "C" {
// port/p7/npc_probe.cpp
int port_npc_probe_on(void);
int port_npc_probe_classes(void);
const char* port_npc_probe_class(int i, int* n, const int** idx);
int port_npc_probe_globals(void);
const char* port_npc_probe_global(int i, int* n);
int port_npc_probe_evts(const int** flags);
void port_npc_probe_rec(char kind, const char* a, const char* b, const int* v, int nv, const float* f, int nf);
}

namespace {

constexpr int kMaxWords = 24;
struct GlobalSeen {
    int base;   // the slot in m_permanentVarValues, -1 when the script has no such global
    int have;
    unsigned last[16];
};
struct ObjSeen {
    unsigned id;
    unsigned w[kMaxWords];
    float rot, x, z;
};

GlobalSeen g_glb[16];
int g_evt[256];
bool g_evtHave;
ObjSeen g_seen[96];
int g_nseen;
char g_script[0x80];

const char* vstr(int k) {
    if (!CFlat.m_vstrBlob || !CFlat.m_vstrOffsets || k < 0 || k >= CFlat.m_vstrCount) return "";
    return CFlat.m_vstrBlob + CFlat.m_vstrOffsets[k];
}

void resolve_globals() {
    const int ng = port_npc_probe_globals();
    for (int i = 0; i < ng && i < 16; ++i) {
        int n = 0;
        const char* name = port_npc_probe_global(i, &n);
        g_glb[i].base = -1;
        g_glb[i].have = 0;
        for (int k = 0; k < CFlat.m_permanentVarCount; ++k) {
            if (!strcmp(vstr(CFlat.m_permanentVarDefs[k].m_value), name)) {
                g_glb[i].base = k;
                break;
            }
        }
    }
}

const char* class_name(const CFlatRuntime::CObject* o) {
    if (!o || o->m_classIndex < 0 || o->m_classIndex >= CFlat.m_classCount) return "?";
    return CFlat.m_classes[o->m_classIndex].m_name;
}

}  // namespace

// the last message each window was asked to show (port_npc_last_mes: the test bot checks a talk's NPC by it)
static int g_last_mes[16];
extern "C" int port_npc_last_mes(int window) { return window >= 0 && window < 16 ? g_last_mes[window] : -1; }

// cflat_r2system.cpp (TARGET_PC), system function -0x45 (dispCubeMes): window a0, mode a3, message a7
extern "C" void port_npc_probe_mes(void* object, int window, int mode, int message) {
    if (window >= 0 && window < 16) g_last_mes[window] = message;   // a port-side record only, read by the test bot
    if (!port_npc_probe_on()) return;
    const CFlatRuntime::CObject* o = static_cast<const CFlatRuntime::CObject*>(object);
    const int v[4] = {window, mode, message, o ? static_cast<int>(o->m_id) : 0};
    port_npc_probe_rec('M', class_name(o), 0, v, 4, 0, 0);
}

// port/main.cpp port_frame_hook, every row
extern "C" void port_npc_observe(void) {
    if (!port_npc_probe_on()) return;
    if (strncmp(g_script, CFlat.m_name, sizeof g_script - 1) != 0) {
        strncpy(g_script, CFlat.m_name, sizeof g_script - 1);
        port_npc_probe_rec('S', g_script[0] ? g_script : "-", 0, 0, 0, 0, 0);
        g_nseen = 0;
        resolve_globals();
    }
    const int ng = port_npc_probe_globals();
    for (int i = 0; i < ng && i < 16; ++i) {
        GlobalSeen& g = g_glb[i];
        int n = 0;
        const char* name = port_npc_probe_global(i, &n);
        if (g.base < 0 || g.base + n > CFlat.m_permanentVarCount) continue;
        bool diff = !g.have;
        for (int k = 0; k < n; ++k) diff = diff || g.last[k] != CFlat.m_permanentVarValues[g.base + k];
        if (!diff) continue;
        g.have = 1;
        int v[16];
        for (int k = 0; k < n; ++k) {
            g.last[k] = CFlat.m_permanentVarValues[g.base + k];
            v[k] = static_cast<int>(g.last[k]);
        }
        port_npc_probe_rec('G', name, 0, v, n, 0, 0);
    }
    // event flags (the scripts' sys(-2547)[k] = CGame::GetEvtFlag(k): e.g. an NPC's 600 + my_name)
    const int* flags = 0;
    const int ne = port_npc_probe_evts(&flags);
    for (int i = 0; i < ne && i < 256; ++i) {
        const int v = Game.GetEvtFlag(flags[i]);
        if (g_evtHave && v == g_evt[i]) continue;
        g_evt[i] = v;
        const int rec[2] = {flags[i], v};
        port_npc_probe_rec('E', "evt", 0, rec, 2, 0, 0);
    }
    g_evtHave = true;
    const int nc = port_npc_probe_classes();
    if (!nc) return;
    for (CFlatRuntime::CObject* o = CFlat.m_objectSentinel.m_next; o && o != &CFlat.m_objectSentinel; o = o->m_next) {
        const char* cn = class_name(o);
        int n = 0;
        const int* idx = 0;
        bool watched = false;
        for (int i = 0; i < nc && !watched; ++i) {
            const char* name = port_npc_probe_class(i, &n, &idx);
            watched = !strcmp(name, cn);
        }
        if (!watched || !o->m_thisBase) continue;
        if (n > kMaxWords) n = kMaxWords;
        ObjSeen* s = 0;
        for (int i = 0; i < g_nseen && !s; ++i)
            if (g_seen[i].id == o->m_id) s = &g_seen[i];
        bool diff = false;
        if (!s) {
            if (g_nseen >= 96) continue;
            s = &g_seen[g_nseen++];
            s->id = o->m_id;
            diff = true;
        }
        const CGObject* e = reinterpret_cast<const CGObject*>(o->m_engineObject);
        // the facing the scripts read and turn to (class system value -4, csys(-4): m_rotTargetY)
        const float rot = e ? e->m_rotTargetY : 0.0f;
        const float x = e ? e->m_worldPosition.x : 0.0f, z = e ? e->m_worldPosition.z : 0.0f;
        int w[kMaxWords + 1];
        w[0] = static_cast<int>(o->m_id);
        for (int k = 0; k < n; ++k) {
            // the spec's indices come from the class's own member records (tools/p7/npc_talk.py spec)
            w[k + 1] = idx[k] >= 0 && idx[k] < 256 ? static_cast<int>(o->m_thisBase[idx[k]]) : -559038737;
            diff = diff || static_cast<unsigned>(w[k + 1]) != s->w[k];
        }
        diff = diff || rot != s->rot;
        const float dx = x - s->x, dz = z - s->z;
        diff = diff || dx * dx + dz * dz > 1.0f;   // a walking NPC: a line a unit, not every frame
        if (!diff) continue;
        for (int k = 0; k < n; ++k) s->w[k] = static_cast<unsigned>(w[k + 1]);
        s->rot = rot, s->x = x, s->z = z;
        const float f[3] = {rot, x, z};
        port_npc_probe_rec('O', cn, 0, w, n + 1, f, 3);
    }
}
