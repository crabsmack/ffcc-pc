// port/online/listing.cpp: see listing.h
#include "listing.h"

#include <stdio.h>
#include <stdlib.h>

#include <chrono>
#include <map>

#include "../hud/view.h"
#include "../p6/net.h"
#include "../p6/savefile.h"
#include "../status.h"
#include "portrait.h"

namespace ffcc::listing {

namespace {

std::shared_ptr<gamelist::Host> g_post;
gamelist::Post g_p;
int g_seats = 0;             // in this session; g_p.seats: what the room had places for
std::vector<int> g_faces;   // by seat: the room's, then what each player really plays
double g_next = 0;

std::string note_file(const std::string& user) { return user + "/online/listing.txt"; }
double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

bool leave_note(const std::string& user, const gamelist::Post& p, const std::vector<std::string>& relays) {
    std::string t = "name=" + gamelist::clean_name(p.name) + "\nversion=" + p.version + "\nrelease=" + p.release + "\nsaves=" + p.saves + "\noptions=" +
                    p.options + "\nseats=" + std::to_string(p.faces.size()) + "\nplaces=" + std::to_string(p.seats) + "\nfaces=" + portrait::text(p.faces) + "\nrelays=";
    for (size_t i = 0; i < relays.size(); ++i) t += (i ? "," : "") + relays[i];
    t += "\n";
    savefile::make_dirs(user + "/online");
    return savefile::write_file_atomic(note_file(user), savefile::Bytes(t.begin(), t.end()));
}

void start(const std::string& user) {
    const char* on = getenv("FFCC_NET_LISTED");
    if (!on || !*on || !net::active() || net::spectator() || !net::seat_here(0)) return;
    savefile::Bytes b;
    if (!savefile::read_file(note_file(user), b) || b.size() > 8192) return;
    remove(note_file(user).c_str());
    std::map<std::string, std::string> v;
    const std::string t(b.begin(), b.end());
    for (size_t at = 0; at < t.size();) {
        const size_t end = std::min(t.find('\n', at), t.size()), eq = t.find('=', at);
        if (eq < end) v[t.substr(at, eq - at)] = t.substr(eq + 1, end - eq - 1);
        at = end + 1;
    }
    const int seats = atoi(v["seats"].c_str()), places = atoi(v["places"].c_str());
    if (v["version"].empty() || seats < 2 || seats > 8) return;
    const std::vector<std::string> relays = gamelist::relays(v["relays"]);
    if (relays.empty()) return;
    g_p = {};
    g_p.name = gamelist::clean_name(v["name"]);
    if (g_p.name.empty()) g_p.name = "Open game";
    g_p.version = v["version"], g_p.release = v["release"], g_p.saves = v["saves"], g_p.options = v["options"], g_p.seats = std::max(seats, std::min(places, 8)), g_seats = seats;
    g_p.open = g_p.playing = true;
    g_faces = portrait::parse(v["faces"]);
    g_faces.resize(seats, portrait::kUnknown);
    g_post = gamelist::host_open(relays);
    status::set("listed", 1LL);
}

void frame() {
    if (!g_post || now_s() < g_next) return;
    g_next = now_s() + 1;
    hud::GameView w;
    hud::read_view(&w);
    g_p.players = 0, g_p.faces.clear();
    for (int i = 0; i < g_seats; ++i) {
        if (w.char_id[i] >= 100) g_faces[i] = portrait::of_character(w.char_id[i]);   // chosen; at the title screen: the room's
        if (net::seat_here(i)) ++g_p.players, g_p.faces.push_back(g_faces[i]);
    }
    g_post->set(g_p);
}

void stop() {
    if (!g_post) return;
    status::set("listed_relays", (long long)g_post->status().posted);
    g_post->close();
    g_post.reset();
}

}  // namespace ffcc::listing
