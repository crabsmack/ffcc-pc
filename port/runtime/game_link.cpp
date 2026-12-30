// port/runtime/game_link.cpp: the GBA link as the game sees it. Compiled with the
// game's flags (tools/port/build.py GAME_FLAG_PORT), linked only into ffcc.exe (SKELETON_SKIP);
// registers with port/sdk/gba.cpp at static initialization (function pointers only).
//
// (e) At every VI field boundary, after the cores ran: per GBA port, the game's JoyBus thread state
// (Joybus.m_threadParams[chan].m_state, joybus.h) and the client's sLinkWork.connected (GBA
// 0x03000070, the K8 probe's measured address). Status (port/status.h), N = the port (1-4):
//   gba_link_pN_row / _field   the first row (and field) at which the client is connected (0xFF)
//                              and the thread is in a state of the linked machine (5, 6,
//                              0x14-0x4E: past InitialCode; the error states 0x84-0x86 excluded)
//   gba_link_pN_max_state      the largest linked state seen (>= 0x14 once a CRC check or a
//                              download ran)
//   gba_link_pN_state, _connected   at the last change
//   list gba_link_pN_log       "field:row:state:connected" at each change (the first 400)
// (f) The GameCube's source of a bulk transfer for gba.cpp's LINK_DATA monitor: type 0
// m_fileBaseA (m_fileBaseA_dup bytes), 1 m_fileBaseB (m_fileBaseB_dup), 2, 3, 6-9
// m_letterBuffer[port] (m_letterSizeArr[port]), as JoyBus::SendDataFile picks them.
// gba_fast_boot's readiness: the game is ready for a GBA once GbaQue is in controller mode (the
// title's CWorldMenu sets it, wm_menu.cpp), read with GbaQueue::GetControllerMode as JoyBus's state 1 reads it.
#include "ffcc/gbaque.h"
#include "ffcc/joybus.h"

#include "../status.h"

extern "C" {
void port_gba_set_boot_ready(int (*fn)(void));
typedef void (*port_gba_observer)(unsigned int field);
void port_gba_set_observer(port_gba_observer fn);
typedef int (*port_gba_source_fn)(int chan, int type, const unsigned char** data, unsigned int* size);
void port_gba_set_source(port_gba_source_fn fn);
unsigned int port_gba_ports(void);
unsigned char port_gba_read8(int chan, unsigned int addr);
}

namespace ffcc::runtime {
long long current_row();
}

namespace {

constexpr unsigned int kLinkWork = 0x03000070;   // sLinkWork.connected

struct Port {
    int last_state = -1, last_conn = -1;
    int max_state = -1;
    long long row = -1;
    int logged = 0;
};
Port g_ports[4];

bool linked_state(int s) { return s == 5 || s == 6 || (s >= 0x14 && s <= 0x4E); }

char* put_dec(char* p, long long v) {
    if (v < 0) {
        *p++ = '-';
        v = -v;
    }
    char t[24];
    int n = 0;
    do t[n++] = char('0' + v % 10); while ((v /= 10) != 0);
    while (n) *p++ = t[--n];
    return p;
}

void key(char* out, int chan, const char* suffix) {
    const char* pre = "gba_link_p";
    char* p = out;
    while (*pre) *p++ = *pre++;
    *p++ = char('1' + chan);
    while (*suffix) *p++ = *suffix++;
    *p = 0;
}

void observe(unsigned int field) {
    const unsigned int mask = port_gba_ports();
    const long long row = ffcc::runtime::current_row();
    for (int c = 0; c < 4; ++c) {
        if (!(mask >> c & 1)) continue;
        Port& P = g_ports[c];
        const int state = Joybus.m_threadParams[c].m_state;
        const int conn = port_gba_read8(c, kLinkWork);
        char k[40];
        if (linked_state(state) && state > P.max_state) {
            P.max_state = state;
            key(k, c, "_max_state");
            ffcc::status::set(k, (long long)state);
        }
        if (P.row < 0 && conn == 0xFF && linked_state(state)) {
            P.row = row;
            key(k, c, "_row");
            ffcc::status::set(k, row);
            key(k, c, "_field");
            ffcc::status::set(k, (long long)field);
        }
        if (state != P.last_state || conn != P.last_conn) {
            P.last_state = state;
            P.last_conn = conn;
            key(k, c, "_state");
            ffcc::status::set(k, (long long)state);
            key(k, c, "_connected");
            ffcc::status::set(k, (long long)conn);
            if (P.logged < 400) {
                ++P.logged;
                char s[64];
                char* p = put_dec(s, field);
                *p++ = ':';
                p = put_dec(p, row);
                *p++ = ':';
                p = put_dec(p, state);
                *p++ = ':';
                p = put_dec(p, conn);
                *p = 0;
                key(k, c, "_log");
                ffcc::status::push(k, s);
            }
        }
    }
}

int source(int chan, int type, const unsigned char** data, unsigned int* size) {
    if (type == 0) {
        *data = reinterpret_cast<const unsigned char*>(Joybus.m_fileBaseA);
        *size = Joybus.m_fileBaseA_dup;
    } else if (type == 1) {
        *data = reinterpret_cast<const unsigned char*>(Joybus.m_fileBaseB);
        *size = Joybus.m_fileBaseB_dup;
    } else if (type == 2 || type == 3 || (type >= 6 && type <= 9)) {
        *data = reinterpret_cast<const unsigned char*>(Joybus.m_letterBuffer[chan]);
        *size = Joybus.m_letterSizeArr[chan];
    } else {
        return 0;
    }
    return *data != nullptr;
}

int boot_ready() { return GbaQue.GetControllerMode() != 0; }   // on the calling JoyBus thread, as its state 1 reads it

struct Register {
    Register() {
        port_gba_set_observer(&observe);
        port_gba_set_source(&source);
        port_gba_set_boot_ready(&boot_ready);
    }
} s_register;

}  // namespace
