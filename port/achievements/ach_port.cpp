// port/achievements/ach_port.cpp: ffcc-pc's side of the shared RetroAchievements client (see ach_port.h):
// the settings file, the notices on Aurora's ImGui, the disc's hash, and the hooks main.cpp calls.
#include "ach_port.h"

#include <aurora/aurora.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>

#include "../compat/linux/android_app.h"
#endif

#include "../hud/warmup.h"
#include "../phone.h"
#include "../status.h"
#include "achievements.h"
#include "achievements_game.h"
#include "host_sdl.h"
#include "options.h"

extern "C" {
#include "rhash/md5.h"
}

// ra_view.cpp (the game's flags; ffcc-skeleton.exe has stand-ins): FFCC_RA_VIEW_CHECK's per-frame check
extern "C" void port_ra_view_check(long long row);
extern "C" void port_ra_view_finish(void);
// ra_read.cpp: a frame's view captured, and the reads from a captured one
extern "C" int port_ra_capture(uint8_t* out, int plant);
extern "C" void port_ra_use(const uint8_t* img, const uint8_t* rows);
extern "C" uint32_t port_ra_view_size(void);

namespace {

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}
bool env_on(const char* n) {
    const char* v = env(n);
    return v && std::strcmp(v, "0") != 0;
}

std::string user_dir() {
    if (const char* u = env("FFCC_USER_DIR")) return u;
    return options_exe_dir() + "/user";   // main.cpp's default
}

// ---- notices ------------------------------------------------------------------------------------
struct Notice {
    std::string lines[3];
    int n = 0, ms = 0;
    std::vector<uint32_t> img;
    int w = 0, h = 0;
};
std::mutex g_mu;
std::deque<Notice> g_queue;
Notice g_cur;
bool g_cur_on = false;
std::chrono::steady_clock::time_point g_cur_end, g_osd_end;
std::string g_osd;
long long g_notices_shown = 0, g_notice_frames = 0;

void queue(const char* const* lines, int n, int ms, const uint32_t* argb, int w, int h) {
    Notice x;
    x.n = std::max(0, std::min(n, 3));
    for (int i = 0; i < x.n; ++i) x.lines[i] = lines[i] ? lines[i] : "";
    x.ms = ms;
    if (argb && w > 0 && h > 0 && w <= 256 && h <= 256) {
        x.img.assign(argb, argb + size_t(w) * h);
        x.w = w, x.h = h;
    }
    std::lock_guard<std::mutex> g(g_mu);
    if (g_queue.size() < 16) g_queue.push_back(std::move(x));
}

void text(ImDrawList* l, ImFont* f, float size, ImVec2 p, ImU32 c, const std::string& s, float wrap = 0) {
    l->AddText(f, size, ImVec2(std::round(p.x), std::round(p.y)), c, s.c_str(), nullptr, wrap);
}

// ---- the settings file: <user>/achievements.ini, [section] key=value -------------------------------
struct Section {
    std::string name;
    std::vector<std::string> lines;
};

std::vector<Section> ini_read() {
    std::vector<Section> out(1);   // out[0]: the lines before any [section]
    // io: a settings file of a few lines: small reads are fine (tools/port/lowio_scan.py)
    FILE* f = std::fopen((user_dir() + "/" ACH_INI_NAME).c_str(), "rb");
    if (!f) return out;
    char buf[1024];
    while (std::fgets(buf, sizeof buf, f)) {
        std::string s(buf);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (s.size() > 2 && s.front() == '[' && s.back() == ']') {
            out.push_back({s.substr(1, s.size() - 2), {}});
            continue;
        }
        out.back().lines.push_back(s);
    }
    std::fclose(f);
    return out;
}

// ---- the disc's hash ------------------------------------------------------------------------------
uint32_t be32(const unsigned char* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

struct State {
    bool started = false;
    std::string off = "not started";
} g;

// ---- online: the conditions on confirmed ticks only -----------------------
// Each frame a tick runs is captured under that tick (its view and the rows the tick ran with); a later run of
// the tick (a rollback's replay) replaces every capture from it on; a tick the session confirms has its frames
// evaluated in order and dropped. The client itself is never rolled back: it only ever sees the confirmed
// timeline, one frame after the other, so nothing of it needs a snapshot (tools/p6/state_census.toml).
constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr size_t kMaxHeld = 512;   // frames held (~37 MB of views at most); measured needs
struct NetEvent {
    long long row = -1;   // -1: a soft reset
    std::vector<uint8_t> view;
    uint8_t rows[16] = {};
};
struct NetTick {
    uint32_t tick = 0;
    std::vector<NetEvent> ev;
};
struct Net {
    bool on = false, live = false, plant = false, layout_plant = false;
    long long reset_at = -1;
    uint32_t cur = kNone;    // the tick being run
    uint32_t next = 0;       // the first tick not yet evaluated (every tick before it was confirmed)
    uint8_t rows[16] = {};   // the rows of the tick being run (FFCC_RA_NET_PLANT's region)
    long long frames = 0, ticks = 0, resets = 0, replaced = 0, rerun = 0, dropped = 0, before = 0, peak = 0;
    long long last_row = -1;
    uint32_t last_tick = kNone;
    uint64_t hash = 0xcbf29ce484222325ull;
    size_t held = 0;
} gn;
std::deque<NetTick> g_net;                  // the ticks not yet evaluated, in order
std::vector<std::vector<uint8_t>> g_spare;  // views to reuse

void fnv(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) gn.hash = (gn.hash ^ b[i]) * 0x100000001b3ull;
}

void recycle(NetTick& t) {
    for (NetEvent& e : t.ev) {
        if (e.row >= 0) {
            --gn.held;
            if (g_spare.size() < 64) g_spare.push_back(std::move(e.view));
        }
    }
    t.ev.clear();
}

// one confirmed frame (or a reset) through the client, as single player does it at the frame's start
void evaluate(uint32_t tick, NetEvent& e) {
    if (e.row < 0) {
        ++gn.resets;
        std::fprintf(stderr, "[achievements] online: a soft reset at tick %u, after row %lld (rc_client_reset)\n", tick,
                     gn.last_row);
        achievements_restore({});
        return;
    }
    port_ra_use(e.view.data(), gn.plant ? e.rows : nullptr);
    achievements_frame(uint64_t(e.row));
    port_ra_use(nullptr, nullptr);
    ++gn.frames;
    fnv(&tick, sizeof tick);
    fnv(&e.row, sizeof e.row);
    fnv(e.view.data(), e.view.size());
    if (gn.plant) fnv(e.rows, sizeof e.rows);
    gn.last_row = e.row;
    gn.last_tick = tick;
}

}  // namespace

// ---- what achievements.cpp needs (options.h, host_sdl.h) -------------------------------------------
std::string options_exe_dir(void) {
#ifdef _WIN32
    char p[MAX_PATH * 2] = {};
    GetModuleFileNameA(nullptr, p, sizeof p);
    std::string s(p);
#elif defined(__ANDROID__)
    const std::string s = ffcc::droid::library();
#else
    std::string s;
    char p[4096] = {};
    const ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    if (n > 0) s.assign(p, size_t(n));
#endif
    const size_t cut = s.find_last_of("\\/");
    return cut == std::string::npos ? std::string(".") : s.substr(0, cut);
}

std::string options_ini_get(const char* section, const char* key, const std::string& def) {
    const std::string k = std::string(key) + "=";
    for (const Section& s : ini_read()) {
        if (s.name != section) continue;
        for (const std::string& l : s.lines)
            if (l.compare(0, k.size(), k) == 0) return l.substr(k.size());
    }
    return def;
}

bool options_ini_write(const char* section, const std::vector<std::pair<std::string, std::string>>& kv,
                       const char* comment) {
    std::vector<Section> all = ini_read();
    all.erase(std::remove_if(all.begin() + 1, all.end(), [&](const Section& s) { return s.name == section; }), all.end());
    if (!kv.empty()) {
        Section s{section, {}};
        if (comment && *comment) s.lines.push_back(std::string("# ") + comment);
        for (const auto& p : kv) s.lines.push_back(p.first + "=" + p.second);
        all.push_back(std::move(s));
    }
    const std::string path = user_dir() + "/" ACH_INI_NAME, tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = true;
    for (size_t i = 0; i < all.size(); ++i) {
        if (i) ok = ok && std::fprintf(f, "[%s]\n", all[i].name.c_str()) > 0;
        for (const std::string& l : all[i].lines) ok = ok && std::fprintf(f, "%s\n", l.c_str()) >= 0;
    }
    ok = std::fclose(f) == 0 && ok;
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
#ifdef _WIN32
    return MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return std::rename(tmp.c_str(), path.c_str()) == 0;
#endif
}

void host_notice(const char* const* lines, int n, int ms) { queue(lines, n, ms, nullptr, 0, 0); }
void host_notice_image(const char* const* lines, int n, int ms, const uint32_t* argb, int w, int h) {
    queue(lines, n, ms, argb, w, h);
}
void host_osd(const char* t) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_osd = t ? t : "";
    g_osd_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);   // wall: a message shown for 2 s
}

namespace ffcc::ach {

bool disc_hash_input(const char* disc_path, std::string* out, std::string* why) {
    // rcheevos 12.5.0 src/rhash/hash_disc.c rc_hash_gamecube / rc_hash_nintendo_disc_partition (part 0, no
    // shift), as tools/ra_hash.py: the magic at 0x1C; the header and apploader (0x2440 + 0x20 + the body and
    // trailer sizes at 0x2454 / 0x2458, at most 1 MiB) from 0; main.dol's 18 segments, each read at the
    // disc offset its table gives (rcheevos seeks part_offset + offset, not the DOL's start + offset)
    out->clear();
    // io: one read per piece, the largest main.dol's text (1.8 MB), each into its own buffer at once
    FILE* f = disc_path ? std::fopen(disc_path, "rb") : nullptr;
    if (!f) {
        *why = std::string("can't open the disc ") + (disc_path ? disc_path : "(none)");
        return false;
    }
    auto at = [&](uint64_t off, size_t n, std::string* to) -> bool {
        to->assign(n, '\0');
#ifdef _WIN32
        if (_fseeki64(f, int64_t(off), SEEK_SET) != 0) return false;
#else
        if (fseeko(f, off_t(off), SEEK_SET) != 0) return false;
#endif
        return n == 0 || std::fread(&(*to)[0], 1, n, f) == n;
    };
    std::string magic, sizes, header, table, seg;
    bool ok = at(0x1C, 4, &magic) && !std::memcmp(magic.data(), "\xC2\x33\x9F\x3D", 4);
    if (!ok) {
        std::fclose(f);
        *why = "not a GameCube disc";
        return false;
    }
    ok = at(0x2440 + 0x14, 8, &sizes);
    const uint64_t hs = ok ? std::min<uint64_t>(0x2440u + 0x20u + uint64_t(be32((const unsigned char*)sizes.data())) +
                                                     be32((const unsigned char*)sizes.data() + 4), 1u << 20)
                           : 0;
    ok = ok && at(0, size_t(hs), &header);
    const uint32_t dol = ok ? be32((const unsigned char*)header.data() + 0x420) : 0;
    ok = ok && at(dol, 0xD8, &table);
    if (ok) *out = header;
    for (int i = 0; ok && i < 18; ++i) {
        const uint32_t off = be32((const unsigned char*)table.data() + 4 * i);
        const uint32_t n = be32((const unsigned char*)table.data() + 0x90 + 4 * i);
        if (!n) continue;
        ok = n < (64u << 20) && at(off, n, &seg);
        if (ok) *out += seg;
    }
    std::fclose(f);
    if (!ok) *why = "a short read of the disc";
    return ok;
}

int hash_entry(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--ra-hash") != 0) continue;
        std::string in, why;
        if (!disc_hash_input(argv[i + 1], &in, &why)) {
            std::fprintf(stderr, "[achievements] --ra-hash: %s\n", why.c_str());
            return 1;
        }
        md5_state_t st;
        md5_byte_t d[16];
        md5_init(&st);
        md5_append(&st, reinterpret_cast<const md5_byte_t*>(in.data()), int(in.size()));
        md5_finish(&st, d);
        for (int k = 0; k < 16; ++k) std::printf("%02x", d[k]);
        std::printf("\n");
        return 0;
    }
    return -1;
}

void start(bool played, bool online, bool spectator, const char* disc_path) {
    g.started = true;
    const bool fake = env("FFCC_RA_FAKE") != nullptr;
    if (online && spectator) {
        g.off = "spectator";   // a spectator plays no seat: none for it
    } else if (!played && !fake) {
        g.off = "not played";   // a harness, a TAS, a corpus run: the test server only
    } else if (!achievements_enabled_ini()) {
        g.off = "disabled";
    } else if (achievements_signed_in_user().empty() && !(fake && env("FFCC_RA_USER") && env("FFCC_RA_TOKEN"))) {
        g.off = "not signed in";   // nothing read, sent or drawn
    } else {
        std::string in, why;
        if (!disc_hash_input(disc_path, &in, &why)) {
            g.off = "no hash";
            std::fprintf(stderr, "[achievements] off: %s\n", why.c_str());
        } else {
            achievements_rom(reinterpret_cast<const uint8_t*>(in.data()), in.size());
            achievements_init(played);
            g.off = achievements_on() ? "" : "not started";
        }
    }
    if (!g.off.empty()) std::fprintf(stderr, "[achievements] off: %s\n", g.off.c_str());
    if (online && achievements_on()) {   // this seat's own client, on the confirmed timeline
        gn.on = true;
        gn.live = fake && env_on("FFCC_RA_NET_LIVE");    // the control (test server only)
        gn.plant = fake && env_on("FFCC_RA_NET_PLANT");  // the rows region (test server only)
        gn.layout_plant = env_on("FFCC_RA_LAYOUT_PLANT");
        if (const char* r = fake ? env("FFCC_RA_NET_RESET_AT") : nullptr) gn.reset_at = std::atoll(r);
        std::fprintf(stderr, "[achievements] online: %s%s%s\n",
                     gn.live ? "LIVE (the control): every run's frames evaluated as they run, predicted and replayed ones too"
                             : "the conditions on confirmed ticks only (each frame's view captured as it runs, evaluated "
                               "once its tick is confirmed)",
                     gn.plant ? "; the rows plant at 0x3000" : "", gn.reset_at >= 0 ? "; a reset planted" : "");
    }
}

void frame(long long row) {
    static const bool check = env_on("FFCC_RA_VIEW_CHECK");
    if (check) port_ra_view_check(row);
    if (!gn.on || gn.cur == kNone) {   // single player, or a frame before the session's first tick (every seat alike)
        if (gn.on) ++gn.before;
        achievements_frame(uint64_t(row));
        return;
    }
    if (gn.live) {   // the control: this run's frame as it runs, whatever its tick's rows turn out to be
        port_ra_use(nullptr, gn.plant ? gn.rows : nullptr);
        achievements_frame(uint64_t(row));
        port_ra_use(nullptr, nullptr);
        ++gn.frames;
        return;
    }
    if (gn.cur < gn.next) {   // a tick already evaluated, run again (a replay's frame pre-roll): its frames were counted
        ++gn.rerun;
        return;
    }
    if (g_net.empty() || g_net.back().tick != gn.cur) g_net.push_back(NetTick{gn.cur, {}});
    NetEvent e;
    e.row = row;
    if (!g_spare.empty()) {
        e.view = std::move(g_spare.back());
        g_spare.pop_back();
    }
    e.view.resize(port_ra_view_size());
    port_ra_capture(e.view.data(), gn.layout_plant ? 1 : 0);
    std::memcpy(e.rows, gn.rows, sizeof e.rows);
    g_net.back().ev.push_back(std::move(e));
    if (++gn.held > size_t(gn.peak)) gn.peak = (long long)gn.held;
    // never evaluated: counted (a session this far behind its confirmations). gn.held counts what g_net holds;
    // with both outside the snapshot they agree (when a rollback restored gn alone, this loop never ended)
    while (gn.held > kMaxHeld && !g_net.empty()) {
        NetTick& t = g_net.front();
        auto it = std::find_if(t.ev.begin(), t.ev.end(), [](const NetEvent& x) { return x.row >= 0; });
        if (it == t.ev.end()) {
            g_net.pop_front();
            continue;
        }
        t.ev.erase(it);
        --gn.held;
        ++gn.dropped;
    }
}

void reset() {
    if (gn.on && !gn.live && gn.cur != kNone) {   // online: an event of its tick, applied once the tick is confirmed
        if (gn.cur < gn.next) return;              // a re-run of a tick whose reset was already applied
        if (g_net.empty() || g_net.back().tick != gn.cur) g_net.push_back(NetTick{gn.cur, {}});
        g_net.back().ev.push_back(NetEvent{});
        return;
    }
    achievements_restore({});   // rc_client_reset: the progress from the start (FFCC_RA_SKIP_RESTORE: kept)
}

void net_tick(uint32_t tick, const uint16_t* rows, int seats) {
    if (!gn.on) return;
    gn.cur = tick;
    std::memset(gn.rows, 0, sizeof gn.rows);
    for (int s = 0; s < seats && s < 8; ++s) gn.rows[2 * s] = uint8_t(rows[s] >> 8), gn.rows[2 * s + 1] = uint8_t(rows[s]);
    if (gn.live) return;
    // a run of `tick` replaces every capture from it on (the state from here is being made again)
    const uint32_t from = std::max(tick, gn.next);
    while (!g_net.empty() && g_net.back().tick >= from) {
        for (const NetEvent& e : g_net.back().ev) gn.replaced += e.row >= 0;
        recycle(g_net.back());
        g_net.pop_back();
    }
    if (gn.reset_at >= 0 && tick == uint64_t(gn.reset_at)) reset();   // the test's planted reset, on every run of T
}

void net_confirmed(uint32_t through) {
    if (!gn.on || gn.live) return;
    // never past the tick this seat ran last: a tick not run yet has no captures, and marking it evaluated would skip
    // its frames when it runs (seat 1's TL lines skipped tick 2,986 once in an R17 session, which net.cpp's TL
    // code allows only if the confirmation passed the tick before it ran here (read from the code, not traced); that
    // tick held no frame)
    if (gn.cur != kNone && through > gn.cur + 1) through = gn.cur + 1;
    if (through <= gn.next) return;
    while (!g_net.empty() && g_net.front().tick < through) {
        NetTick& t = g_net.front();
        for (NetEvent& e : t.ev) evaluate(t.tick, e);
        ++gn.ticks;
        recycle(t);
        g_net.pop_front();
    }
    gn.next = through;
}

void compose() {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    const auto now = std::chrono::steady_clock::now();
    std::string osd;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_cur_on && now >= g_cur_end) g_cur_on = false;
        if (!g_cur_on && !g_queue.empty()) {
            g_cur = std::move(g_queue.front());
            g_queue.pop_front();
            g_cur_on = true;
            g_cur_end = now + std::chrono::milliseconds(g_cur.ms);
            ++g_notices_shown;
        }
        if (!g_osd.empty() && now < g_osd_end) osd = g_osd;
    }
    if (!g_cur_on && osd.empty()) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    const float W = float(ws.native_fb_width), H = float(ws.native_fb_height);
    if (W <= 0 || H <= 0) return;
    const float s = std::max(0.5f, std::min(H / 1080.0f, W / 1920.0f * 1.25f)) * ffcc::phone::kLarger;
    ImFont* font = ffcc::hud::warmup::font() ? ffcc::hud::warmup::font() : ImGui::GetFont();
    if (!font) return;
    ImDrawList* list = ImGui::GetForegroundDrawList();
    if (g_cur_on) {
        const float fs[3] = {28.0f * s, 26.0f * s, 22.0f * s};
        const float img = g_cur.w ? std::round(72.0f * s) : 0.0f, pad = std::round(14.0f * s);
        const float widest = W * (ffcc::phone::kLarger > 1 ? 0.54f : 0.9f);   // between the buttons on a phone's screen
        const float wrap = widest - img - (img ? pad : 0) - 2 * pad;   // a line past it goes on below
        float tw = 0, more = 0, lh[3] = {fs[0], fs[1], fs[2]};
        for (int i = 0; i < g_cur.n; ++i) {
            const ImVec2 ts = font->CalcTextSizeA(fs[i], 1e9f, wrap, g_cur.lines[i].c_str());
            tw = std::max(tw, ts.x), lh[i] = std::max(fs[i], ts.y), more += lh[i] - fs[i];
        }
        const float pw = std::min(widest, tw + img + (img ? pad : 0) + 2 * pad);
        const float ph = std::max(img, fs[0] + fs[1] + fs[2] + 8 * s + more) + 2 * pad;
        const ImVec2 p0(std::round((W - pw) * 0.5f), std::round(H - ph - 40.0f * s)), p1(p0.x + pw, p0.y + ph);
        list->AddRectFilled(p0, p1, IM_COL32(8, 16, 40, 235), 10.0f * s);
        list->AddRect(p0, p1, IM_COL32(230, 200, 110, 220), 10.0f * s, 0, std::max(1.0f, 1.5f * s));
        if (g_cur.w) {   // the badge: each pixel a rect (32 x 32, a few hundred draws for 5 s)
            const float px = img / float(g_cur.w), x0 = p0.x + pad, y0 = p0.y + (ph - img) * 0.5f;
            for (int y = 0; y < g_cur.h; ++y)
                for (int x = 0; x < g_cur.w; ++x) {
                    const uint32_t c = g_cur.img[size_t(y) * g_cur.w + x];
                    if (!(c >> 24)) continue;
                    list->AddRectFilled(ImVec2(x0 + x * px, y0 + y * px), ImVec2(x0 + (x + 1) * px, y0 + (y + 1) * px),
                                        IM_COL32((c >> 16) & 255, (c >> 8) & 255, c & 255, c >> 24));
                }
        }
        float y = p0.y + pad;
        const ImU32 col[3] = {IM_COL32(240, 210, 120, 255), IM_COL32(235, 240, 255, 255), IM_COL32(170, 185, 215, 255)};
        for (int i = 0; i < g_cur.n; ++i) {
            text(list, font, fs[i], ImVec2(p0.x + pad + img + (img ? pad : 0), y), col[i], g_cur.lines[i], wrap);
            y += lh[i] + 4 * s;
        }
        ++g_notice_frames;
    }
    if (!osd.empty()) {
        const float fs = 24.0f * s;
        const ImVec2 ts = font->CalcTextSizeA(fs, 1e9f, 0, osd.c_str());
        const ImVec2 p0(std::round(W - ts.x - 40 * s), std::round(30 * s));
        list->AddRectFilled(ImVec2(p0.x - 10 * s, p0.y - 6 * s), ImVec2(p0.x + ts.x + 10 * s, p0.y + ts.y + 6 * s),
                            IM_COL32(8, 16, 40, 200), 6.0f * s);
        text(list, font, fs, p0, IM_COL32(235, 240, 255, 255), osd);
    }
}

void finish() {
    if (!g.started) return;
    port_ra_view_finish();
    ffcc::status::set("achievements_off", g.off.c_str());
    if (gn.on) {   // what the session evaluated, and what it never confirmed
        long long unconfirmed = 0;
        for (const NetTick& t : g_net)
            for (const NetEvent& e : t.ev) unconfirmed += e.row >= 0;
        char h[24];
        std::snprintf(h, sizeof h, "%016llx", (unsigned long long)gn.hash);
        ffcc::status::set("ach_net", gn.live ? "live" : "confirmed");
        ffcc::status::set("ach_net_frames", gn.frames);
        ffcc::status::set("ach_net_ticks", gn.ticks);
        ffcc::status::set("ach_net_last_tick", gn.last_tick == kNone ? -1LL : (long long)gn.last_tick);
        ffcc::status::set("ach_net_last_row", gn.last_row);
        ffcc::status::set("ach_net_next", (long long)gn.next);
        ffcc::status::set("ach_net_resets", gn.resets);
        ffcc::status::set("ach_net_replaced", gn.replaced);
        ffcc::status::set("ach_net_rerun_ignored", gn.rerun);
        ffcc::status::set("ach_net_unconfirmed", unconfirmed);
        ffcc::status::set("ach_net_dropped", gn.dropped);
        ffcc::status::set("ach_net_before_tick0", gn.before);
        ffcc::status::set("ach_net_peak", gn.peak);
        ffcc::status::set("ach_net_eval_hash", h);
        std::fprintf(stderr,
                     "[achievements] online: %lld frames evaluated from %lld confirmed ticks that held one or a reset (the "
                     "last tick %lld, row %lld), "
                     "%lld replaced by a later run, %lld never confirmed, %lld dropped, peak %lld held, hash %s\n",
                     gn.frames, gn.ticks, gn.last_tick == kNone ? -1LL : (long long)gn.last_tick, gn.last_row, gn.replaced,
                     unconfirmed, gn.dropped, gn.peak, h);
    }
    if (achievements_on()) {
        achievements_finish();
        ffcc::status::set("achievements", achievements_counters_json().c_str());
    }
    ffcc::status::set("achievement_notices", g_notices_shown);
    ffcc::status::set("achievement_notice_frames", g_notice_frames);
}

}  // namespace ffcc::ach
