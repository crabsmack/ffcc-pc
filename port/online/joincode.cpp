// port/online/joincode.cpp: join codes (see joincode.h). From X-Men 2's platform/native/joincode.cpp
// (the author's other port, MIT), with a label argument and a self-test.
#define _CRT_SECURE_NO_WARNINGS
#include "joincode.h"

#include <stdio.h>
#include <stdlib.h>

namespace {

const char k_alpha[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
const uint16_t k_default_port = 7000;

uint8_t crc8(const std::vector<uint8_t>& b, size_t n) {
    uint8_t c = 0;
    for (size_t i = 0; i < n; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) c = (uint8_t)(c & 0x80 ? (c << 1) ^ 0x07 : c << 1);
    }
    return c;
}

int digit(char ch) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    if (ch == 'O') ch = '0';
    if (ch == 'I' || ch == 'L') ch = '1';
    for (int i = 0; i < 32; i++)
        if (k_alpha[i] == ch) return i;
    return -1;
}

// an address's form in the code: 0 all four bytes, 1 192.168.a.b (2), 2 10.a.b.c (3), 3 100.64-127.b.c (3)
int form(uint32_t ip) {
    if ((ip >> 16) == 0xC0A8) return 1;
    if ((ip >> 24) == 10) return 2;
    if ((ip >> 22) == (100u << 2 | 1)) return 3;
    return 0;
}
const int k_form_bytes[4] = {4, 2, 3, 3};

// "a.b.c.d[:port]"
bool parse_address(const std::string& t, uint16_t default_port, JoinAddr* out) {
    unsigned a, b, c, d, port = default_port;
    int used = -1;
    if (t.find(':') == std::string::npos) {
        if (sscanf(t.c_str(), "%u.%u.%u.%u%n", &a, &b, &c, &d, &used) != 4) return false;
    } else if (sscanf(t.c_str(), "%u.%u.%u.%u:%u%n", &a, &b, &c, &d, &port, &used) != 5) {
        return false;
    }
    if (used != (int)t.size()) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255 || port < 1 || port > 65535) return false;
    out->ip = a << 24 | b << 16 | c << 8 | d;
    out->port = (uint16_t)port;
    return true;
}

bool upper_eq(char a, char b) {
    if (a >= 'a' && a <= 'z') a = (char)(a - 32);
    return a == b;
}

}  // namespace

std::string joincode_encode(const std::vector<JoinAddr>& addrs, const char* label) {
    size_t n = addrs.size() > 4 ? 4 : addrs.size();
    if (!n) return "";
    bool shared = true;
    for (size_t i = 1; i < n; i++) shared &= addrs[i].port == addrs[0].port;
    bool dflt = shared && addrs[0].port == k_default_port;
    std::vector<uint8_t> b;
    b.push_back((uint8_t)(0x20 | (dflt ? 0x10 : 0) | (shared ? 0 : 0x08) | (n - 1)));
    uint8_t forms = 0;
    for (size_t i = 0; i < n; i++) forms |= (uint8_t)(form(addrs[i].ip) << (6 - 2 * i));
    b.push_back(forms);
    if (shared && !dflt) {
        b.push_back((uint8_t)(addrs[0].port >> 8));
        b.push_back((uint8_t)addrs[0].port);
    }
    for (size_t i = 0; i < n; i++) {
        int f = form(addrs[i].ip), nb = k_form_bytes[f];
        uint32_t v = f == 3 ? addrs[i].ip & 0x3FFFFF : addrs[i].ip;
        for (int k = nb - 1; k >= 0; k--) b.push_back((uint8_t)(v >> (8 * k)));
        if (!shared) {
            b.push_back((uint8_t)(addrs[i].port >> 8));
            b.push_back((uint8_t)addrs[i].port);
        }
    }
    b.push_back(crc8(b, b.size()));
    std::string chars;
    uint32_t acc = 0;
    int bits = 0;
    for (uint8_t v : b) {
        acc = acc << 8 | v;
        bits += 8;
        while (bits >= 5) {
            chars += k_alpha[(acc >> (bits - 5)) & 31];
            bits -= 5;
        }
    }
    if (bits) chars += k_alpha[(acc << (5 - bits)) & 31];
    std::string out = label ? label : "";
    for (size_t i = 0; i < chars.size(); i++) {
        if (i % 4 == 0 && !out.empty()) out += '-';
        out += chars[i];
    }
    return out;
}

bool joincode_decode(const std::string& text, uint16_t default_port, std::vector<JoinAddr>* out, std::string* why) {
    out->clear();
    std::string t;
    for (char ch : text)
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') t += ch;
    if (t.empty()) {
        *why = "Paste the host's join code.";
        return false;
    }
    JoinAddr a;
    if (t.find('.') != std::string::npos) {
        if (parse_address(t, default_port, &a)) {
            out->push_back(a);
            return true;
        }
        *why = "That isn't a join code or an address (an address looks like 192.168.1.20:7000).";
        return false;
    }
    std::string c;
    for (char ch : t)
        if (ch != '-') c += ch;
    // the label: FFC (a host's code) or FFR (a guest's reply code); the payload never starts with F
    if (c.size() >= 3 && upper_eq(c[0], 'F') && upper_eq(c[1], 'F') && (upper_eq(c[2], 'C') || upper_eq(c[2], 'R')))
        c.erase(0, 3);
    std::vector<uint8_t> b;
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : c) {
        int v = digit(ch);
        if (v < 0) {
            *why = "That code has a character no join code has: copy it again.";
            return false;
        }
        acc = acc << 5 | (uint32_t)v;
        bits += 5;
        if (bits >= 8) {
            b.push_back((uint8_t)(acc >> (bits - 8)));
            bits -= 8;
        }
    }
    const char* incomplete = "That code isn't complete or has a typo: copy the whole code again.";
    // the spare bits after the last byte are zero, the header's format is 1
    if (b.size() < 2 || (b[0] & 0xE0) != 0x20 || (acc & ((1u << bits) - 1))) {
        *why = incomplete;
        return false;
    }
    size_t n = (b[0] & 3) + 1;
    bool dflt = b[0] & 0x10, shared = !(b[0] & 0x08);
    if (dflt && !shared) {
        *why = incomplete;
        return false;
    }
    size_t len = 2 + (shared && !dflt ? 2 : 0) + 1;
    for (size_t i = 0; i < n; i++) len += k_form_bytes[(b[1] >> (6 - 2 * i)) & 3] + (shared ? 0 : 2);
    if (b.size() != len || crc8(b, len - 1) != b[len - 1] || (b[1] & ((1u << (8 - 2 * n)) - 1) & 0xFF)) {
        *why = incomplete;
        return false;
    }
    size_t p = 2;
    uint16_t port = k_default_port;
    if (shared && !dflt) {
        port = (uint16_t)(b[2] << 8 | b[3]);
        p = 4;
    }
    for (size_t i = 0; i < n; i++) {
        int f = (b[1] >> (6 - 2 * i)) & 3;
        uint32_t v = 0;
        for (int k = 0; k < k_form_bytes[f]; k++) v = v << 8 | b[p++];
        a.ip = f == 1 ? 0xC0A80000u | v : f == 2 ? 0x0A000000u | v : f == 3 ? 0x64400000u | (v & 0x3FFFFF) : v;
        if (!shared) {
            port = (uint16_t)(b[p] << 8 | b[p + 1]);
            p += 2;
        }
        a.port = port;
        out->push_back(a);
    }
    return true;
}

JoinAddrKind joinaddr_kind(uint32_t a) {
    if ((a >> 24) == 10 || (a >> 20) == 0xAC1 || (a >> 16) == 0xC0A8 || (a >> 24) == 127) return JA_LAN;
    if ((a >> 22) == (100u << 2 | 1)) return JA_VPN;
    return JA_INTERNET;
}

std::string joinaddr_text(const JoinAddr& a) {
    char s[32];
    snprintf(s, sizeof s, "%u.%u.%u.%u:%u", a.ip >> 24, (a.ip >> 16) & 255, (a.ip >> 8) & 255, a.ip & 255, a.port);
    return s;
}

int joincode_selftest() {
    struct Case {
        const char* name;
        std::vector<JoinAddr> addrs;
    };
    const std::vector<Case> cases = {
        {"public+lan", {{0xCB007109u, 7000}, {0xC0A80114u, 7000}}},           // 203.0.113.9 (documentation), 192.168.1.20
        {"lan", {{0x0A000005u, 7000}}},                                         // 10.0.0.5
        {"vpn+lan", {{0x64640102u, 7000}, {0xC0A80103u, 7000}}},               // 100.100.1.2 (Tailscale)
        {"shared-7001", {{0x01020304u, 7001}, {0xC0A80002u, 7001}}},
        {"per-port", {{0x01020304u, 7000}, {0xC0A80002u, 40123}}},
        {"four", {{0xCB007109u, 7000}, {0xCB007109u, 52311}, {0xC0A80114u, 7000}, {0x64640102u, 7000}}},
        {"loopback", {{0x7F000001u, 41234}}},
    };
    bool ok = true;
    long long tried = 0, accepted = 0;
    printf("{\"cases\": [");
    for (size_t ci = 0; ci < cases.size(); ++ci) {
        const Case& cs = cases[ci];
        const std::string code = joincode_encode(cs.addrs);
        std::vector<JoinAddr> back;
        std::string why;
        bool rt = joincode_decode(code, 7000, &back, &why) && back.size() == cs.addrs.size();
        for (size_t i = 0; rt && i < back.size(); ++i) rt = back[i].ip == cs.addrs[i].ip && back[i].port == cs.addrs[i].port;
        // read leniently: lower case, O for 0, I or L for 1, spaces for dashes
        std::string loose;
        for (char ch : code) {
            char c2 = ch == '-' ? ' ' : ch == '0' ? 'o' : ch == '1' ? 'l' : (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
            loose += c2;
        }
        std::vector<JoinAddr> back2;
        bool lenient = joincode_decode(loose, 7000, &back2, &why) && back2.size() == back.size();
        for (size_t i = 0; lenient && i < back2.size(); ++i) lenient = back2[i].ip == back[i].ip && back2[i].port == back[i].port;
        // every one-character substitution (after the label) and every one-character deletion is refused
        long long t = 0, acc = 0;
        for (size_t pos = 4; pos < code.size(); ++pos) {
            if (code[pos] == '-') continue;
            for (int k = 0; k < 32; ++k) {
                if (k_alpha[k] == code[pos]) continue;
                std::string typo = code;
                typo[pos] = k_alpha[k];
                std::vector<JoinAddr> o;
                ++t;
                if (joincode_decode(typo, 7000, &o, &why)) ++acc;
            }
            std::string del = code;
            del.erase(pos, 1);
            std::vector<JoinAddr> o;
            ++t;
            if (joincode_decode(del, 7000, &o, &why)) ++acc;
        }
        tried += t, accepted += acc;
        const bool cok = rt && lenient && acc == 0;
        ok = ok && cok;
        printf("%s{\"name\": \"%s\", \"code\": \"%s\", \"round_trip\": %s, \"lenient\": %s, \"typos\": %lld, \"typos_accepted\": %lld}",
               ci ? ", " : "", cs.name, code.c_str(), rt ? "true" : "false", lenient ? "true" : "false", t, acc);
    }
    // an address typed in the code's place, and junk
    std::vector<JoinAddr> o;
    std::string why_addr, why_junk, why_empty;
    const bool addr = joincode_decode("192.168.1.20", 7000, &o, &why_addr) && o.size() == 1 && o[0].ip == 0xC0A80114u &&
                      o[0].port == 7000;
    const bool junk = !joincode_decode("FFC-HELLO-WORLD", 7000, &o, &why_junk);
    const bool empty = !joincode_decode("  ", 7000, &o, &why_empty);
    ok = ok && addr && junk && empty;
    printf("], \"typed_address\": %s, \"junk_refused\": %s, \"junk_why\": \"%s\", \"empty_refused\": %s, \"typos\": %lld, "
           "\"typos_accepted\": %lld, \"ok\": %s}\n",
           addr ? "true" : "false", junk ? "true" : "false", why_junk.c_str(), empty ? "true" : "false", tried, accepted,
           ok ? "true" : "false");
    fflush(stdout);
    return ok ? 0 : 1;
}
