// port/p6/netcli.cpp: the online flags of a real session (port/p6/netcli.h has the design).
#define _CRT_SECURE_NO_WARNINGS
#include "netcli.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../online/saveimport.h"
#include "../p7/mods.h"
#include "../plat.h"
#include "../status.h"
#include "savefile.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace ffcc::netcli {
namespace sf = ffcc::savefile;
namespace {

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}

void put(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}
void put_default(const char* name, const std::string& value) {
    if (!env(name)) put(name, value);
}

bool loopback(const std::string& hp) {
    if (hp.empty()) return true;
    const std::string host = hp.substr(0, hp.rfind(':'));
    return host.empty() || host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

// HOST:PORT with a port 0-65535 (HOST may be empty: every interface)
bool host_port(const std::string& hp) {
    const size_t c = hp.rfind(':');
    if (c == std::string::npos || c + 1 >= hp.size()) return false;
    long port = 0;
    for (size_t i = c + 1; i < hp.size(); ++i) {
        if (hp[i] < '0' || hp[i] > '9') return false;
        port = port * 10 + (hp[i] - '0');
        if (port > 65535) return false;
    }
    return true;
}

bool small_int(const char* s, int lo, int hi, int& out) {
    if (!s || !*s) return false;
    long v = 0;
    for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (*p - '0');
        if (v > hi) return false;
    }
    if (v < lo) return false;
    out = int(v);
    return true;
}

bool exists(const std::string& p) {
    if (FILE* f = std::fopen(p.c_str(), "rb")) {
        std::fclose(f);
        return true;
    }
    return false;
}

bool write_file(const std::string& p, const std::vector<uint8_t>& b) {
    const std::string tmp = p + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
    if (std::fclose(f) != 0 || !ok) {
        std::remove(tmp.c_str());
        return false;
    }
    std::remove(p.c_str());
    return std::rename(tmp.c_str(), p.c_str()) == 0;
}

void say(const std::string& s) {
    std::fprintf(stderr, "[netplay] %s\n", s.c_str());
    std::fflush(stderr);
}

}  // namespace

bool spectators_enabled() {
    const char* v = std::getenv("FFCC_SPECTATORS");
    return v && !std::strcmp(v, "1");
}

std::string apply(int argc, char** argv, const std::string& user_dir, const std::string& exe_dir) {
    const char* transport = nullptr;
    const char* seat_s = nullptr;
    const char* seats_s = nullptr;
    const char* delay_s = nullptr;
    const char* session_s = nullptr;
    const char* spectators_s = nullptr;
    std::string bind, peer, log;
    std::vector<std::pair<std::string, std::string>> saves_flags;   // R14/R15 (port/p6/saves.h)
    bool lockstep = false, spectate = false, any = false;
    bool separate_card = false;   // --online-card: the separate online card, as before 2026-12-16
    bool listed = false;   // the open list goes on showing this game (port/online/listing.h)
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const bool has = i + 1 < argc;
        auto need = [&](const char* name) -> std::string {
            return std::string(name) + " needs a value";
        };
        if (!std::strcmp(a, "--netplay")) {
            if (!has) return need(a);
            transport = argv[++i];
        } else if (!std::strcmp(a, "--seat")) {
            if (!has) return need(a);
            seat_s = argv[++i], any = true;
        } else if (!std::strcmp(a, "--seats")) {
            if (!has) return need(a);
            seats_s = argv[++i], any = true;
        } else if (!std::strcmp(a, "--bind")) {
            if (!has) return need(a);
            bind = argv[++i], any = true;
        } else if (!std::strcmp(a, "--peer")) {
            if (!has) return need(a);
            peer = argv[++i], any = true;
        } else if (!std::strcmp(a, "--input-delay")) {
            if (!has) return need(a);
            delay_s = argv[++i], any = true;
        } else if (!std::strcmp(a, "--netplay-log")) {
            if (!has) return need(a);
            log = argv[++i], any = true;
        } else if (!std::strcmp(a, "--session")) {
            if (!has) return need(a);
            session_s = argv[++i], any = true;
        } else if (!std::strcmp(a, "--lockstep")) {
            lockstep = true, any = true;
        } else if (!std::strcmp(a, "--spectate")) {
            spectate = true, any = true;
        } else if (!std::strcmp(a, "--spectators")) {   // the host waits for N spectators before tick 0
            if (!has) return need(a);
            spectators_s = argv[++i], any = true;
        } else if (!std::strcmp(a, "--saves") || !std::strcmp(a, "--village") || !std::strcmp(a, "--visit-save") ||
                   !std::strcmp(a, "--visit-file") || !std::strcmp(a, "--visit-member") || !std::strcmp(a, "--visit-into")) {
            if (!has) return need(a);
            saves_flags.emplace_back(a, argv[++i]), any = true;
        } else if (!std::strcmp(a, "--village-resolve") || !std::strcmp(a, "--visit-stay") || !std::strcmp(a, "--visit-none")) {
            saves_flags.emplace_back(a, "1"), any = true;
        } else if (!std::strcmp(a, "--listed")) {
            listed = true, any = true;
        } else if (!std::strcmp(a, "--online-card")) {
            separate_card = true, any = true;
        }
    }
    if (!transport) return any ? "online flags without --netplay lan|hub" : "";
    // release 1: spectators are held for a later release. The code and its tests stay;
    // the way in is closed unless a tester sets FFCC_SPECTATORS=1 (the test harnesses and play.py --spectate do)
    if ((spectate || spectators_s) && !spectators_enabled())
        return std::string(spectate ? "--spectate" : "--spectators") +
               ": spectators are held for a later release (testers: set FFCC_SPECTATORS=1)";
    const bool hub = !std::strcmp(transport, "hub");
    if (!hub && std::strcmp(transport, "lan")) return std::string("--netplay ") + transport + ": want lan (2 players) or hub (3-8)";
    int seats = 2, seat = 0, delay = lockstep ? 4 : 2;
    if (seats_s && !small_int(seats_s, 2, 8, seats)) return std::string("--seats ") + seats_s + ": want 2 to 8";
    if (spectate) {   // no seat; this PC follows the players' session from the host's relay (net.h)
        if (seat_s) return "--spectate takes no --seat (a spectator has none)";
        if (!hub) return "--spectate needs --netplay hub (the host relays to spectators; a 2-player host gives --netplay hub too)";
        if (seats > 7) return "--spectate: up to 7 players (the relay has 8 slots and the spectator takes one)";
        if (lockstep) return "--spectate takes no --lockstep (a spectator always runs the players' confirmed rows)";
        if (!saves_flags.empty()) return "--spectate takes no --saves flags (a spectator never saves)";
        seat = seats;   // recomp-net's observer: local_slot == slot_count
    } else {
        if (!seat_s) return "--netplay needs --seat N (0 = the host), or --spectate";
        if (!small_int(seat_s, 0, seats - 1, seat))
            return std::string("--seat ") + seat_s + ": want 0.." + std::to_string(seats - 1) + " (the host is 0; --seats " +
                   std::to_string(seats) + ")";
    }
    if (!hub && seats > 2) return "--netplay lan is for 2 players: 3-8 use --netplay hub (the host relays)";
    int spectators = 0;   // a spectator must reach the host before the match's first tick
    if (spectators_s) {
        if (seat != 0 || spectate) return "--spectators is the host's (--seat 0): how many spectators to wait for";
        if (!hub) return "--spectators needs --netplay hub (the host relays to spectators)";
        if (!small_int(spectators_s, 0, 8 - seats, spectators))
            return std::string("--spectators ") + spectators_s + ": want 0.." + std::to_string(8 - seats) + " (the relay's 8 slots)";
    }
    // 5-8 players need max_players=8 (players 5-8 on GBA ports 5-8, the second link)
    if (seats > 4) {
        const char* mp = env("FFCC_MAX_PLAYERS");
        if (mp && std::strcmp(mp, "8")) return std::string("--seats ") + std::to_string(seats) + " needs max_players=8 (FFCC_MAX_PLAYERS is " + mp + ")";
    }
    if (delay_s && !small_int(delay_s, 0, 15, delay)) return std::string("--input-delay ") + delay_s + ": want 0..15 frames";
    if (bind.empty()) bind = seat == 0 ? "0.0.0.0:7000" : "0.0.0.0:7001";
    if (!host_port(bind)) return "--bind " + bind + ": want HOST:PORT, e.g. 0.0.0.0:7000";
    if (!peer.empty() && !host_port(peer)) return "--peer " + peer + ": want HOST:PORT, e.g. 100.64.0.1:7000";
    if (seat != 0 && peer.empty()) return "--peer HOST_IP:7000 (the host's address) is needed by every player but the host";
    if (hub && seat == 0 && !peer.empty()) return "the host of a hub takes no --peer (the others connect to it)";
    unsigned long session = 0;
    if (session_s) {   // the launcher's room gives every seat the same random id
        char* end = nullptr;
        session = std::strtoul(session_s, &end, 10);
        if (!end || *end || session == 0 || session > 0xFFFFFFFFul) return std::string("--session ") + session_s + ": want 1..4294967295";
    }

    put("FFCC_NET", "1");
    put("FFCC_NET_SEAT", std::to_string(seat));
    put("FFCC_NET_SEATS", std::to_string(seats));
    if (spectate) put("FFCC_NET_SPECTATOR", "1");
    if (spectators) put("FFCC_NET_SPECTATORS", std::to_string(spectators));
    if (seats > 4) put("FFCC_MAX_PLAYERS", "8");   // checked above: unset or 8
    put("FFCC_NET_BIND", bind);
    put("FFCC_NET_PEER", peer);
    put("FFCC_NET_TRANSPORT", hub ? "hub" : "lan");
    put_default("FFCC_NET_MODE", lockstep ? "delay" : "rollback");
    put_default("FFCC_NET_DELAY", std::to_string(delay));
    put_default("FFCC_NET_KEYS", spectate ? "none" : "live");
    put_default("FFCC_NET_TIMELINE_EVERY", "60");
    put_default("FFCC_NET_RECORD_ROWS", spectate ? "0" : "1");   // sessions record their inputs
    put_default("FFCC_NET_KEEP_PLAYING", "1");   // the host's game goes on when no other player is left
    if (!log.empty()) put("FFCC_NET_LOG", log);
    if (session) put("FFCC_NET_SESSION_ID", std::to_string(session));
    const bool remote = !loopback(bind) || !loopback(peer);
    if (remote) put("FFCC_NET_ALLOW_REMOTE", "1");
    put_default("FFCC_GBA_NATIVE", "all");   // the clients and the minigame's program
    {
        std::string ports;
        for (int p = 1; p <= seats; ++p) ports += (p > 1 ? "," : "") + std::to_string(p);
        put_default("FFCC_GBA_PORTS", ports);
    }
    put_default("FFCC_GX_PROCESSING", "inline");
    const std::string ranges = exe_dir + FFCC_SEP "ffcc.ranges";
    if (!env("FFCC_RB_RANGES") && exists(ranges)) put("FFCC_RB_RANGES", ranges);
    // the card: the host's online card goes to everyone. R13: every seat plays from a session copy in
    // <user>/online/session (FFCC_CARD_DIR), so this PC's online card is never the run's; the host's
    // confirmed saves are written back to it (FFCC_NET_CARD_HOME), a guest's is never touched
    std::string card_note = "card: FFCC_CARD as given";
    const std::string online = user_dir + FFCC_SEP "online";
    put_default("FFCC_NET_ONLINE_DIR", online);
    put_default("FFCC_CARD_DIR", online + FFCC_SEP "session");
    std::string saves_mode = "off";
    for (const auto& [flag, value] : saves_flags) {
        if (flag == "--saves") {
            if (value != "off" && value != "village" && value != "visit") return "--saves " + value + ": want off, village or visit";
            saves_mode = value;
            put("FFCC_NET_SAVES", value);
        } else if (flag == "--village") put("FFCC_NET_VILLAGE", value);
        else if (flag == "--village-resolve") put("FFCC_NET_VILLAGE_RESOLVE", "1");
        else if (flag == "--visit-save") put("FFCC_NET_VISIT_SAVE", value);
        else if (flag == "--visit-file") put("FFCC_NET_VISIT_FILE", value);
        else if (flag == "--visit-member") put("FFCC_NET_VISIT_MEMBER", value);
        else if (flag == "--visit-into") put("FFCC_NET_VISIT_INTO", value);
        else if (flag == "--visit-stay") put("FFCC_NET_VISIT_STAY", "1");
        else if (flag == "--visit-none") put("FFCC_NET_VISIT_NONE", "1");
    }
    if (listed) put("FFCC_NET_LISTED", "1");
    // one card for single
    // player and online: by default the session's card is this PC's single-player save, <user>/USA/Card A/01-GCCE-FFCC.gci. FFCC_CARD
    // names the .gci and port/runtime's mount_card builds the session's raw card from it (savefile::card_from_gci; a
    // blank card when there is no save yet); the host's confirmed saves go back into that .gci (FFCC_NET_CARD_HOME:
    // port/p6/saves.cpp converts the confirmed card and keeps a dated backup of the .gci before the session writes
    // it). A guest's save is only read (in a visit, its member's return is its own PC's, as before).
    // --online-card (advanced, off by default): the separate online card <user>/MemoryCardA.USA.raw as before.
    // The migration: that card is never changed or removed by the default; a host with no single-player save
    // whose online card holds one adopts it as its save first (a copy: the card stays as it was), so nobody's caravan
    // goes missing; with a single-player save there, the launcher's Play page offers the card for import instead.
    if (!env("FFCC_CARD") && separate_card) {
        const std::string live = user_dir + FFCC_SEP "MemoryCardA.USA.raw";
        bool made = false;
        if (!exists(live)) {
            if (!write_file(live, sf::blank_card())) return "can't write a blank memory card at " + live;
            made = true;
        }
        put("FFCC_CARD", live);   // read once: the run's copy is FFCC_CARD_DIR's
        if (saves_mode != "village") put_default("FFCC_NET_CARD_HOME", live);
        ffcc::status::set("net_card_kind", "online_card");
        card_note = saves_mode == "village" ? "card: the shared village's (the session's saves go to every player's copy)"
                    : seat == 0 ? std::string("card: the separate online card ") + live +
                                      (made ? " (a new blank one): the saves of this session go here"
                                            : ": everyone plays from this card; the saves go here (your single-player save is not changed)")
                                : "card: the host's, played from a copy (this PC's cards and saves are not changed)";
    } else if (!env("FFCC_CARD")) {
        const std::string live = user_dir + FFCC_SEP "MemoryCardA.USA.raw";
        const std::string dir = saveimport::card_dir(user_dir);
        const std::string save = dir + "/" + saveimport::kFileName;
        bool adopted = false;
        if (seat == 0 && !spectate && !exists(save) && exists(live)) {   // the migration
            sf::Bytes card;
            saveimport::Save s;
            if (sf::read_file(live, card) && saveimport::read(card, "MemoryCardA.USA.raw", &s).empty()) {
                sf::make_dirs(dir);
                if (!write_file(save, s.gci)) return "can't copy your online card's save to " + save;
                adopted = true;
                ffcc::status::set("net_card_adopted", live.c_str());
            }
        }
        const bool have = exists(save);
        put("FFCC_CARD", save);   // a .gci: mount_card builds the session's card from it (or a blank one)
        if (saves_mode != "village" && seat == 0 && !spectate) put_default("FFCC_NET_CARD_HOME", save);
        ffcc::status::set("net_card_kind", "single_player_save");
        card_note = saves_mode == "village" ? "card: the shared village's (the session's saves go to every player's copy)"
                    : seat == 0 ? std::string("card: your save ") + save +
                                      (adopted ? " (copied from your online card " + live + ", which is kept as it was)" : "") +
                                      (have ? ": everyone plays from it; the saves of this session go back into it (a backup "
                                              "of it is kept beside it first)"
                                            : " (none yet: a new blank card): the saves of this session go there")
                                : "card: the host's save, played from a copy (this PC's save is not changed)";
    }
    if (card_note.compare(0, 13, "card: FFCC_CA") != 0 && saves_mode == "visit" && seat != 0 &&
        !env("FFCC_NET_VISIT_NONE"))   // the card chosen here
        card_note += env("FFCC_NET_VISIT_STAY") ? "; this player's character visits and stays in the host's village after the "
                                                  "session (a long visit: a later visit session without --visit-stay brings it home)"
                                                : "; this player's character visits and comes home after the session";
    const char* mode = env("FFCC_NET_MODE");
    say((spectate ? "spectating " + std::to_string(seats) + " players"
                  : "seat " + std::to_string(seat) + " of " + std::to_string(seats) + (seat == 0 ? " (the host, player 1)" : "") +
                        (spectators ? ", waiting for " + std::to_string(spectators) + " spectator(s) before the first tick" : "")) +
        ", " + (hub ? "hub" : "lan") + ", " + (mode ? mode : "rollback") + ", input delay " + env("FFCC_NET_DELAY") +
        ", bind " + bind + (peer.empty() ? "" : ", peer " + peer) + (remote ? "" : " (loopback: this PC only)"));
    say(card_note);
    if (seats > 4) {   // players 5-8 need the S2 scripts mod (tools/p7/players_s2.py; docs/PLAY.md "5-8 players")
        const char* mods = env("FFCC_MODS");
        bool s2 = ffcc::mods::builtin_serves("max_players=8");   // the package's built-in
        if (mods && !s2) {
            const std::string p = std::string(mods) + FFCC_SEP "players8" FFCC_SEP "mod.toml";
            s2 = exists(p);
        }
        say(std::to_string(seats) + " players: max_players=8, GBA ports 1.." + std::to_string(seats) +
            " (5-8 players are experimental in this release)" +   // release 1
            (s2 ? "" : "; warning: no players8 mod in the mods folder (the S2 scripts, tools/p7/players_s2.py build): "
                       "players 5-8 will have no character in the field, and every player needs the same mods"));
    }
    if (!env("FFCC_RB_RANGES") && std::strcmp(mode ? mode : "rollback", "delay"))
        say("warning: no ffcc.ranges beside the game: rollback can't restore the game's globals (the package is "
            "incomplete: unzip it again)");
#ifdef _WIN32
    // The game's objects in MEM1 hold pointers into the exe's image, so every peer must load it at the
    // linked base (tools/port/build.py: /BASE 0x84000000, /DYNAMICBASE:NO); the loader relocates it only
    // when something else took that range, and then the session's boot digest refuses the match
    {
        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        if (base != 0x84000000u) {
            char b[32];
            std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)base);
            say(std::string("warning: the game loaded at ") + b + ", not at its fixed address 0x84000000 (another "
                "program's DLL is there): the others will refuse this session; restart the PC and try again");
        }
    }
#endif
    return "";
}

}  // namespace ffcc::netcli
