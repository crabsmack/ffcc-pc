// port/p7/npc_probe.cpp: concurrent NPC talk, the talk observer's switch, spec and file (the
// game-state reads are port/p7/npc_game.cpp). Off unless FFCC_NPC_PROBE names a file; reads only, so a
// run with it is trace-equal to one without.
//
// FFCC_NPC_PROBE=FILE, FFCC_NPC_PROBE_SPEC=SPEC (tools/p7/npc_talk.py writes both). SPEC's lines:
//   class NAME IDX..   the this-variables (word indices at the object's m_thisBase) to watch in every
//                      live script object of class NAME (the tool names them from the script)
//   global NAME [N]    the script global NAME (its first N words, at most 16), found by its VSTR name
//   evt K..            event flags (the scripts' sys(-2547)[K], CGame::GetEvtFlag(K))
// FILE's lines (row = the v1 trace's row):
//   S row script                       the running script changed
//   M row class window mode message obj   a dispCubeMes (system function -0x45): the message window
//                                      (a player's seat), its mode, the message id, the asking object
//   O row class obj v.. rot x z        a watched object whose words, facing or place (by a unit) changed
//   G row name v..                     a watched global that changed
//   E row evt K v                      a watched event flag that changed (all at the first row)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "../runtime/runtime.h"

namespace {

struct ClassSpec {
    std::string name;
    std::vector<int> idx;
};
struct GlobalSpec {
    std::string name;
    int n = 1;
};

int g_state;   // 0 not read, 1 on, -1 off
std::FILE* g_out;
std::vector<ClassSpec> g_classes;
std::vector<GlobalSpec> g_globals;
std::vector<int> g_evts;

void read_spec() {
    g_state = -1;
    const char* out = std::getenv("FFCC_NPC_PROBE");
    if (!out || !*out) return;
    g_out = std::fopen(out, "w");
    if (!g_out) return;
    g_state = 1;
    const char* spec = std::getenv("FFCC_NPC_PROBE_SPEC");
    std::FILE* f = spec && *spec ? std::fopen(spec, "r") : nullptr;
    if (!f) return;
    char line[1024];
    while (std::fgets(line, sizeof line, f)) {
        if (char* h = std::strchr(line, '#')) *h = 0;
        std::istringstream in(line);
        std::string kind, name;
        if (!(in >> kind >> name)) continue;
        if (kind == "class") {
            ClassSpec c{name, {}};
            for (int v; in >> v;) c.idx.push_back(v);
            g_classes.push_back(c);
        } else if (kind == "evt") {
            g_evts.push_back(std::atoi(name.c_str()));
            for (int v; in >> v;) g_evts.push_back(v);
        } else if (kind == "global") {
            GlobalSpec g{name, 1};
            if (!(in >> g.n) || g.n < 1) g.n = 1;
            if (g.n > 16) g.n = 16;
            g_globals.push_back(g);
        }
    }
    std::fclose(f);
}

}  // namespace

extern "C" {

int port_npc_probe_on(void) {
    if (g_state == 0) read_spec();
    return g_state > 0;
}
int port_npc_probe_classes(void) { return static_cast<int>(g_classes.size()); }
const char* port_npc_probe_class(int i, int* n, const int** idx) {
    *n = static_cast<int>(g_classes[i].idx.size());
    *idx = g_classes[i].idx.data();
    return g_classes[i].name.c_str();
}
int port_npc_probe_globals(void) { return static_cast<int>(g_globals.size()); }
int port_npc_probe_evts(const int** flags) {
    *flags = g_evts.data();
    return static_cast<int>(g_evts.size());
}
const char* port_npc_probe_global(int i, int* n) {
    *n = g_globals[i].n;
    return g_globals[i].name.c_str();
}
void port_npc_probe_rec(char kind, const char* a, const char* b, const int* v, int nv, const float* f, int nf) {
    if (g_state <= 0) return;
    const long long row = ffcc::runtime::current_row();
    std::fprintf(g_out, "%c %lld %s", kind, row, a ? a : "-");
    if (b) std::fprintf(g_out, " %s", b);
    for (int k = 0; k < nv; ++k) std::fprintf(g_out, " %d", v[k]);
    for (int k = 0; k < nf; ++k) std::fprintf(g_out, " %.4f", static_cast<double>(f[k]));
    std::fputc('\n', g_out);
    std::fflush(g_out);   // the exe may leave by _Exit; a few thousand lines a run
}

}  // extern "C"
