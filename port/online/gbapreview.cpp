// port/online/gbapreview.cpp: see gbapreview.h
#include "gbapreview.h"

#include <SDL3/SDL.h>
#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../debug/crc32.h"
#include "../gba/core.h"
#include "../gba/native/native.h"
#include "../gba/pane_layout.h"
#include "../gba/panels.h"
#include "../gba/panes.h"
#include "../hud/menuart.h"
#include "../hud/minimap.h"
#include "../hud/texture.h"
#include "discfile.h"
#include "skin.h"

namespace ffcc::gbapreview {
namespace {

namespace native = ffcc::gba::native;
namespace panels = ffcc::panes::panels;
namespace minimap = ffcc::hud::minimap;
namespace menuart = ffcc::hud::menuart;
using Bytes = std::vector<uint8_t>;

// The files of the disc it is made from, and what they are: a damaged one is never run or drawn
struct Source { const char* path; uint32_t crc; };
enum { kClient, kSprites, kMap, kBold, kThin, kFiles };
constexpr Source kSources[kFiles] = {{"dvd/gba/ffcc_cli.bin", 0x8CADC683u}, {"dvd/gba/objdat.spt", 0xA883C7BBu}, {"dvd/gba/m01_1.mcd", 0x70C73335u},
                                     {"dvd/menu/gc22.fnt", 0x76ED9C7Au}, {"dvd/menu/subfont.fnt", 0x443B93E6u}};

// The session: where the players stand on that map (its units), and what each is told to do
struct Spot { int x, y; };
constexpr int kPlayers = 4;
constexpr Spot kAt[kPlayers] = {{-42, 73}, {-28, 75}, {-46, 46}, {-10, 82}};
const char* const kBonus[kPlayers] = {"Pick up money", "Use items", "Dodge attacks", "Use items"};
struct Mark { uint8_t type; Spot from, to; };
constexpr Mark kMarks[] = {{12, {23, 73}, {23, 88}}};   // a gate

struct Shown {   // one player's GBA
    panels::Picture taken;
    std::vector<uint32_t> whole;   // its whole screen
};

struct Data {
    Bytes file[kFiles];
    Shown player[kPlayers];
    std::string why;
};

// ---- the client and the GameCube's side of its link (port/tests/p3w1_link_test.cpp, game/gba/src/cli/main/link.c) ----------
constexpr int64_t kFrame = 678100;       // a GBA frame in the port's 40.5 MHz ticks
constexpr int64_t kStep = kFrame / 48;   // between two words: the client's queue holds 64 a frame

uint16_t crc16(const uint8_t* p, size_t n) {
    uint16_t c = 0xFFFF;
    for (; n; --n, ++p) {
        c = uint16_t(c ^ *p << 8);
        for (int b = 0; b < 8; ++b) c = uint16_t(c & 0x8000 ? c << 1 ^ 0x1021 : c << 1);
    }
    return uint16_t(~c);
}

uint32_t word(uint8_t a, int b = 0, int c = 0, int d = 0) {   // as the bytes go over the wire
    return uint32_t(a) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24;
}

class Client {
public:
    Client(const std::atomic<bool>& stop, Shown& out) : stop_(stop), out_(out), in_(native::create()) {}
    ~Client() { if (in_) native::destroy(in_); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // "" or what went wrong
    const char* run(Bytes image, const Bytes& sprites, const Bytes& map, int player) {
        if (!in_ || image.size() < 0x200) return "the GBA program could not start";
        // as JoyBus::LoadBin prepares it, and the port's boot (game code, complement, multiboot, player)
        std::memcpy(&image[0xAC], "GCCE", 4);
        image[0xC4] = 1, image[0xC5] = uint8_t(player);
        uint8_t sum = 0xE7;
        for (size_t i = 0xA0; i < 0xBD; ++i) sum = uint8_t(sum - image[i]);
        image[0xBD] = sum;
        if (!native::load(in_, image.data(), image.size(), 0x020000C0u, 0, true)) return "the GBA program is not the game's";
        native::set_hidden(in_, true);
        if (!connect(player)) return "the GBA program did not answer";
        if (!session(sprites, map, player)) return "the GBA program did not take the map";
        native::set_hidden(in_, false);
        native::set_frame_hook(in_, [](native::Instance*, void* self) { static_cast<Client*>(self)->frame_end(); }, this);
        for (int i = 0; i < 90 && !(i > 30 && out_.taken.map); ++i)   // the screen builds up over some frames
            if (!positions(player) || !idle(4)) return "the GBA program stopped";
        native::set_frame_hook(in_, nullptr, nullptr);
        uint64_t n = 0;
        const uint32_t* px = native::finished_frame(in_, &n);
        if (!out_.taken.map || !px || !n) return "the GBA program did not show its map";
        out_.whole.assign(px, px + panels::kPixels);
        for (uint32_t& p : out_.whole) p |= 0xFF000000u;
        return "";
    }

private:
    void frame_end() {
        const auto at = [this](native::Mem m) { size_t n = 0; return static_cast<const uint8_t*>(native::mem(in_, m, &n)); };
        const gba::MemView v{at(native::Mem::Ewram), at(native::Mem::Iwram), at(native::Mem::Vram), at(native::Mem::Pltt), at(native::Mem::Oam), at(native::Mem::Io)};
        if (!v.vram || !v.pltt || !v.oam || !v.io) return;
        const auto r8 = [](const void* c, uint32_t a) {
            native::Instance* in = static_cast<const Client*>(c)->in_;
            return native::peek8(in, native::gba_to_native(in, a));
        };
        const auto r32 = [](const void* c, uint32_t a) {
            native::Instance* in = static_cast<const Client*>(c)->in_;
            return native::peek32(in, native::gba_to_native(in, a));
        };
        panels::take(out_.taken, v, {this, r8, r32}, true);
    }

    bool step() {
        t_ += kStep;
        native::sync(in_, t_);
        return !stop_ && t_ < 1200 * kFrame && native::has_program(in_) && !native::stats(in_).traps;
    }
    int status() {   // -1: its link isn't on
        uint8_t d[5] = {};
        return native::joy(in_, gba::kJoyPoll, d, t_) == 3 ? d[2] : -1;
    }
    uint32_t read() {
        uint8_t d[5] = {};
        uint32_t w = 0;
        if (native::joy(in_, gba::kJoyRead, d, t_) == 5) std::memcpy(&w, d, 4);
        return w;
    }
    void write(uint32_t w) {
        uint8_t d[5] = {};
        std::memcpy(d, &w, 4);
        native::joy(in_, gba::kJoyWrite, d, t_);
    }

    bool connect(int player) {
        uint8_t d[5] = {};
        while (native::joy(in_, gba::kJoyReset, d, t_) != 3)
            if (!step()) return false;
        uint32_t gcce = 0, host = 0x00010000u;
        std::memcpy(&gcce, "GCCE", 4);
        for (int at = 0; at < 6;) {   // its idle word, the game's code, its context, its host's number, ours, ours
            if (!step()) return false;
            const int s = status();
            if (at == 0 || at == 2 || at == 3) {
                if (s != 0x28) continue;
                const uint32_t w = read();
                if (at != 2 || (w & 0xFF) == 1) ++at;
            } else if (s == 0x20) {
                write(at == 1 ? gcce : at == 4 ? host : word(1, player | 1 << 4 | 1 << 6));
                ++at;
            }
        }
        return true;
    }

    // One step of the link: takes the word the client has, if any, and gives it w once it has taken the last
    bool exchange(const uint32_t* w) {
        for (;;) {
            if (!step()) return false;
            const int s = status();
            if (s < 0 || s & 0x30) return false;   // it started over
            if (s & 8) {
                const uint32_t got = read();
                if ((got & 0x3F) == 7) return false;   // refused
                if ((got & 0x3F) == 6) ++taken_;
            }
            if (!w) return true;
            if (!(status() & 2)) return write(*w), true;
        }
    }
    bool send(std::initializer_list<uint32_t> ws) {
        for (uint32_t w : ws)
            if (!exchange(&w)) return false;
        return true;
    }
    bool idle(int frames) {
        for (int64_t to = t_ + frames * kFrame; t_ < to;)
            if (!exchange(nullptr)) return false;
        return true;
    }
    bool answered(int before) {   // the client acknowledged what it was sent
        for (int i = 0; i < 48 * 60 && taken_ == before; ++i)
            if (!exchange(nullptr)) return false;
        return taken_ != before;
    }

    bool message(const Bytes& m) {   // JoyBus::MakeJoyData: m[0] its kind
        const int before = taken_;
        const uint16_t crc = crc16(m.data(), m.size());
        if (!send({word(5, int((m.size() - 1 + 2) / 3) + 2, crc, crc >> 8), word(0x45, int(m.size()), int(m.size() >> 8), m[0])})) return false;
        for (size_t i = 1; i < m.size(); i += 3)
            if (!send({word(0x85, m[i], i + 1 < m.size() ? m[i + 1] : 0, i + 2 < m.size() ? m[i + 2] : 0)})) return false;
        return answered(before);
    }
    bool file(int type, const Bytes& f) {   // JoyBus::SendDataFile
        constexpr size_t kBlock = 0x2FD;
        const size_t blocks = (f.size() + kBlock - 1) / kBlock;
        const uint16_t all = crc16(f.data(), f.size());
        if (!send({word(0x0B, type, int(blocks)), word(0x0B, 0, int(f.size()), int(f.size() >> 8)), word(0x0B, 0, all, all >> 8)})) return false;
        for (size_t b = 0; b < blocks; ++b) {
            const uint8_t* p = &f[b * kBlock];
            const size_t n = std::min(kBlock, f.size() - b * kBlock);
            const uint16_t crc = crc16(p, n);
            const int before = taken_;
            if (!send({word(0x4B, int((n + 2) / 3), int(n), int(n >> 8)), word(0x4B, int(b), crc, crc >> 8)})) return false;
            for (size_t i = 0; i < n; i += 3)
                if (!send({word(0x8B, p[i], i + 1 < n ? p[i + 1] : 0, i + 2 < n ? p[i + 2] : 0)})) return false;
            if (!answered(before)) return false;
        }
        return true;
    }
    bool positions(int player) {   // where the others are, from this player
        int x[kPlayers], y[kPlayers];
        for (int i = 0; i < kPlayers; ++i) x[i] = kAt[i].x - kAt[player].x, y[i] = kAt[i].y - kAt[player].y;
        return send({word(0x11, 0xF, x[0], y[0]), word(0x51, x[1], y[1], x[2]), word(0x91, y[2], x[3], y[3])});
    }

    bool session(const Bytes& sprites, const Bytes& map, int player) {
        const Spot& me = kAt[player];
        Bytes stat(1 + 0x80, 0);   // the names, empty; then who is in which place of the save
        stat[0] = 1;
        for (int b : {0x01, 0x23, 0xFF, 0xFF}) stat.push_back(uint8_t(b));
        for (int i = 0; i < kPlayers; ++i) stat.insert(stat.end(), 2, uint8_t(8));        // hearts, most and now
        stat.push_back(uint8_t(player));                                                  // which look: its tribe is the backdrop's
        for (int b : {40, 43, 42, 46, 0}) stat.push_back(uint8_t(b));                     // STR, DEF, MAG, memories
        stat.insert(stat.end(), 2 + 8 + 4, uint8_t(0));                                   // no family, tastes, gil
        Bytes marks = {3, uint8_t(std::size(kMarks)), uint8_t((1u << std::size(kMarks)) - 1), 0, 0, 0};
        for (const Mark& m : kMarks) {
            marks.push_back(m.type);
            for (int v : {m.from.x, m.from.y, m.to.x, m.to.y}) marks.push_back(uint8_t(v)), marks.push_back(uint8_t(v >> 8));
        }
        Bytes bonus = {7};
        for (const char* t : {"Bonus", kBonus[player]}) bonus.insert(bonus.end(), t, t + std::strlen(t) + 1);
        // 0x14 0x11: the colours for a GBA with a lit screen, a choice the game keeps for each player
        return send({word(0x0A, 1), word(0x14, 0x11, 1), word(0x14, 0x16, 0), word(0x1B, 0)}) && idle(4) && file(0, sprites) && message(stat) &&
               send({word(0x0E, 1, 1, 1), word(0x0F, 0, me.x, me.x >> 8), word(0x4F, 0, me.y, me.y >> 8),
                     word(0x14, 0x0D, 0), word(0x14, 0x0E, 1)}) &&
               idle(4) && message(marks) && message(bonus) && file(1, map) &&   // the map last: its screen is set up again with it
               positions(player) &&
               send({word(0x0F, 0, me.x, me.x >> 8), word(0x4F, 0, me.y, me.y >> 8)});
    }

    const std::atomic<bool>& stop_;
    Shown& out_;
    native::Instance* in_;
    int64_t t_ = 0;
    int taken_ = 0;   // the acknowledgements read
};

std::string prepare(const std::string& disc, const std::atomic<bool>& stop, Data& d) {
    for (int i = 0; i < kFiles; ++i) {
        if (stop) return "stopped";
        if (!discfile::read(disc.c_str(), kSources[i].path, &d.file[i])) return std::string("not on the disc: ") + kSources[i].path;
        if (ffcc::trace::Crc32{}.bytes(d.file[i].data(), d.file[i].size()).value != kSources[i].crc) return std::string("not the game's: ") + kSources[i].path;
    }
    for (int i = 0; i < kPlayers; ++i)
        if (const char* e = Client(stop, d.player[i]).run(d.file[kClient], d.file[kSprites], d.file[kMap], i); *e) return e;
    return "";
}

// ---- drawing --------------------------------------------------------------------------------------------------------------
struct Page {
    SDL_Renderer* ren = nullptr;
    std::thread thread;
    std::atomic<bool> stop{false}, done{false};
    Data data;                // the thread's until done
    bool ready = false;
    menuart::Font font[2];    // bold, thin
    minimap::Map map;
    struct Drawn {
        std::string of;       // what tex shows
        panels::Picture picture;
        std::vector<uint32_t> scaled;
        ImTextureID tex = 0;
    } drawn[3 * kPlayers];   // up close, in the whole picture, in a larger piece of it
};
Page* g_page = nullptr;
SDL_Renderer* g_ren = nullptr;
std::vector<SDL_Texture*> g_textures;
menuart::Font g_letters;
constexpr float kNear = -1.0f;   // its letters closer together than on the game's screens: headings read as words
std::string g_why;

ImTextureID make_texture(ImTextureID old, uint32_t w, uint32_t h, const void* px) {
    SDL_Texture* t = reinterpret_cast<SDL_Texture*>(static_cast<intptr_t>(old));
    if (!g_ren) return 0;
    if (t && (t->w != int(w) || t->h != int(h))) {
        std::erase(g_textures, t);
        SDL_DestroyTexture(t);
        t = nullptr;
    }
    if (!t) {
        t = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, int(w), int(h));
        if (!t) return 0;
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        g_textures.push_back(t);
    }
    SDL_UpdateTexture(t, nullptr, px, int(w * 4));
    return static_cast<ImTextureID>(reinterpret_cast<intptr_t>(t));
}

// The w x h pixels made tw x th by area: at the page's size the letters stay readable whichever way the renderer scales
void fit(const std::vector<uint32_t>& from, int w, int h, int tw, int th, std::vector<uint32_t>& to) {
    to.resize(size_t(tw) * size_t(th));
    const auto over = [](int i, int n, int tn, int* first, int* last) {   // what the i-th of tn covers, of n
        *first = i * n / tn, *last = std::min(n - 1, ((i + 1) * n - 1) / tn);
    };
    for (int y = 0; y < th; ++y) {
        int y0, y1;
        over(y, h, th, &y0, &y1);
        for (int x = 0; x < tw; ++x) {
            int x0, x1;
            over(x, w, tw, &x0, &x1);
            int64_t sum[4] = {}, all = 0;
            for (int j = y0; j <= y1; ++j)
                for (int i = x0; i <= x1; ++i) {   // in units of 1/(tw * th) of a pixel
                    const int64_t part = int64_t(std::min((x + 1) * w, (i + 1) * tw) - std::max(x * w, i * tw)) *
                                         int64_t(std::min((y + 1) * h, (j + 1) * th) - std::max(y * h, j * th));
                    const uint32_t p = from[size_t(j) * size_t(w) + size_t(i)];
                    const int64_t a = part * (p >> 24);
                    all += part, sum[3] += a;
                    for (int s = 0; s < 3; ++s) sum[s] += a * (p >> 8 * s & 0xFF);
                }
            uint32_t p = 0;
            if (sum[3] > 0) {
                p = uint32_t(sum[3] / all) << 24;
                for (int s = 0; s < 3; ++s) p |= uint32_t(sum[s] / sum[3]) << 8 * s;
            }
            to[size_t(y) * size_t(tw) + size_t(x)] = p;
        }
    }
}

// Player c's picture as the panes make it, w x h window pixels large: its texture
ImTextureID picture(int c, int w, int h, bool right, bool line, const Look& look, int set = 0) {
    Page::Drawn& d = g_page->drawn[c + set * kPlayers];
    const std::string of = std::string(line ? "line" : look.panels ? "panels" : "whole") + std::to_string(w) + (right ? "r" : "l") + (look.stats ? "s" : "-") + (look.hearts ? "h" : look.bonus_on_map ? "m" : "-") + (look.label ? "n" : "-");
    if (d.of == of) return d.tex;
    d.of = of;
    const Shown& s = g_page->data.player[c];
    if (line || look.panels) {
        d.picture = s.taken;   // drawing edits what was taken
        panels::draw(d.picture, right, line, {look.stats, look.bonus_on_map, line, look.hearts, look.label});
    } else {
        d.picture.pixels = s.whole;
    }
    fit(d.picture.pixels, panels::kW, panels::kH, w, h, d.scaled);
    return d.tex = make_texture(d.tex, uint32_t(w), uint32_t(h), d.scaled.data());
}

// One map for all, with the players' bonus conditions in their corners (panes.cpp shared_map_rect, bonus_text)
void draw_shared(ImDrawList* list, const ImVec2& at, const ImVec2& size, const Look& look, float s, int set) {
    const float u = size.y / 448.0f, area[4] = {at.x, at.y, size.x, size.y};
    const float w = std::round(160 * s), h = std::round(128 * s);
    const float r[4] = {std::round(at.x + (size.x - w) * 0.5f), std::round(look.top ? at.y + 4 * s : at.y + size.y - 4 * s - h), w, h};
    std::vector<minimap::Marker> players;
    for (int i = 0; i < kPlayers; ++i) players.push_back({'P', i, kAt[i].x, kAt[i].y});
    uint8_t objs[8 + 12 * std::size(kMarks)] = {uint8_t(std::size(kMarks)), 0, 0, 0, uint8_t((1u << std::size(kMarks)) - 1)};
    for (size_t i = 0; i < std::size(kMarks); ++i) {
        uint8_t* o = objs + 8 + i * 12;
        const Mark& m = kMarks[i];
        o[0] = m.type;
        const int16_t v[4] = {int16_t(m.from.x), int16_t(m.from.y), int16_t(m.to.x), int16_t(m.to.y)};
        std::memcpy(o + 4, v, sizeof v);
    }
    const Bytes& file = g_page->data.file[kMap];
    minimap::draw_shared(list, g_page->map, file.data(), file.size(), objs, players, minimap::window_of(players, 5, 4), s, r);
    for (int chan = 0; chan < kPlayers; ++chan) {
        if (look.font != "gba") {
            panes::bonus_text(list, g_page->font[look.font == "thin"], kBonus[chan], chan, area, u, 1.0f);
            continue;
        }
        float p[4] = {0, 0, std::max(1.0f, std::round(float(panels::kW) * s)), std::max(1.0f, std::round(float(panels::kH) * s))};
        const ImTextureID tex = picture(chan, int(p[2]), int(p[3]), chan & 1, true, look, set);
        panes::bonus_place(chan, area, u, s, g_page->drawn[chan + set * kPlayers].picture.capital, p);
        if (tex) list->AddImage(tex, ImVec2(p[0], p[1]), ImVec2(p[0] + p[2], p[1] + p[3]));
    }
}

}  // namespace

void open(SDL_Renderer* ren, const char* disc) {
    if (g_page) return;
    g_page = new Page;
    g_page->ren = g_ren = ren;
    if (!ren || !disc || !*disc) {
        g_why = ren ? "no disc image" : "no renderer";
        g_page->done = true;
        return;
    }
    hud::set_texture_maker(&make_texture);
    g_page->thread = std::thread([p = g_page, path = std::string(disc)] {
        const uint64_t from = SDL_GetTicks();
        p->data.why = prepare(path, p->stop, p->data);
        std::fprintf(stderr, "[launcher] the GBA screens page's picture: %s, %d ms\n", p->data.why.empty() ? "ready" : p->data.why.c_str(), int(SDL_GetTicks() - from));
        p->done = true;
    });
}

State state() {
    if (!g_page) return State::Off;
    if (!g_page->done) return State::Working;
    if (g_page->thread.joinable()) {
        g_page->thread.join();
        g_why = g_page->data.why;
        for (int i = 0; i < 2 && g_why.empty(); ++i)
            if (!menuart::read_font(g_page->data.file[kBold + i], kSources[kBold + i].path, g_page->font[i])) g_why = std::string("not a font: ") + kSources[kBold + i].path;
        g_page->ready = g_why.empty();
    }
    return g_page->ready ? State::Ready : State::Failed;
}

const std::string& why() { return g_why; }

bool draw(ImDrawList* list, const ImVec2& at, const ImVec2& size, const Look& look) {
    if (state() != State::Ready) return false;
    const ImVec2 p(std::round(at.x), std::round(at.y));
    const int w = std::max(1, int(size.x)), h = std::max(1, int(size.y));
    const ImTextureID tex = picture(0, w, h, false, false, look);
    if (!tex) return false;
    list->AddImage(tex, p, ImVec2(p.x + float(w), p.y + float(h)));
    return true;
}

bool draw_screen(ImDrawList* list, const ImVec2& at, const ImVec2& size, const Look& look, bool close) {
    if (state() != State::Ready) return false;
    constexpr int kW720 = 1280, kH720 = 720;   // the places are the same part of the picture at every resolution
    const float f = size.y / float(kH720), s = panes::layout::scale(look.size, kW720, kH720);
    if (look.shared) {
        draw_shared(list, at, size, look, s * f, close ? 2 : 1);
        return true;
    }
    const bool hearts = look.panels && look.hearts;
    const int lines = look.panels && (hearts || (look.bonus_on_map && !look.stats)) ? panes::layout::kStatusH : panels::kH;
    for (int chan = 0; chan < (look.one ? 1 : kPlayers); ++chan) {
        float r[4];
        const float area[4] = {0, 0, float(kW720), float(kH720)};
        if (look.one && look.middle && !look.corner) panes::layout::middle(area, s, look.own_top, lines, 0, look.panels && !look.stats ? panes::layout::kStatusX : panels::kW, r);
        else panes::layout::rect(chan, kW720, kH720, s, !look.corner, false, look.one, lines, true, look.one ? 0 : lines, !look.one, r);
        const float x = std::round(at.x + r[0] * f), y = std::round(at.y + r[1] * f), w = std::round(r[2] * f), h = std::round(r[3] * f);
        if (const ImTextureID tex = picture(chan, int(w), int(h), chan & 1, false, look, close ? 2 : 1)) list->AddImage(tex, ImVec2(x, y), ImVec2(x + w, y + h));
    }
    if (hearts) {
        const float whole[4] = {at.x, at.y, size.x, size.y};
        for (int chan = 0; chan < kPlayers; ++chan) panes::bonus_text(list, g_page->font[look.font == "thin"], kBonus[chan], chan, whole, size.y / 448.0f, 1.0f);
    }
    return true;
}

bool font_open(SDL_Renderer* ren, const char* disc) {
    if (font_ready()) return true;
    if (!ren || !disc || !*disc) return false;
    g_ren = ren;
    hud::set_texture_maker(&make_texture);
    Bytes b;
    const Source& s = kSources[kBold];
    return discfile::read(disc, s.path, &b) && ffcc::trace::Crc32{}.bytes(b.data(), b.size()).value == s.crc && menuart::read_font(b, s.path, g_letters);
}

bool font_ready() { return g_letters.ok; }

bool font_has(const char* text) {
    if (!font_ready() || !*text) return false;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p)
        if (!g_letters.glyphs[*p].ok) return false;
    return true;
}

float font_width(const char* text, float high) {
    if (!font_ready()) return 0;
    const menuart::Font& f = g_letters;
    const menuart::Ink i = menuart::ink(f, text, kNear);
    return (i.right - i.left) * high / std::max(1.0f, float(f.ink_bottom - f.ink_top));
}

float font_text(ImDrawList* list, const char* text, const ImVec2& at, float high, unsigned rgba, bool right, float alpha, bool edge) {
    if (!font_ready()) return 0;
    menuart::Font& f = g_letters;
    const menuart::Ink i = menuart::ink(f, text, kNear);
    const float k = high / std::max(1.0f, float(f.ink_bottom - f.ink_top)), w = (i.right - i.left) * k;
    menuart::draw_text(list, f, text, at, right ? -w - i.left * k : -i.left * k, -i.top * k, 1.0f, k, kNear, edge ? 0x0A0A14FF : menuart::kNoEdge, rgba, alpha);
    return w;
}

// an item of ImGui's whose label is drawn over it, from x on
template <class F> static bool lettered(const char* label, F item) {
    if (!font_has(label)) return item();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));
    const bool r = item();
    ImGui::PopStyleColor();
    return r;
}

static void letter_over(const char* label, float x, float size) {
    if (!font_has(label)) return;
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    const float high = std::round(ImGui::GetFontSize() * size);
    font_text(ImGui::GetWindowDrawList(), label, ImVec2(a.x + x, std::round((a.y + b.y - high) / 2)), high, skin::kInkRgba, false, ImGui::GetStyle().Alpha);
}

bool radio(const char* label, bool on) {
    const bool r = lettered(label, [&] { return skin::radio(label, on); });
    letter_over(label, ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x, 0.7f);
    return r;
}

bool folding(const char* label) {
    if (!font_has(label)) return ImGui::CollapsingHeader(label);
    const std::string id = std::string("##fold_") + label;   // the arrow keeps its colour
    const bool r = ImGui::CollapsingHeader(id.c_str());
    letter_over(label, ImGui::GetFontSize() + 3 * ImGui::GetStyle().FramePadding.x, 0.66f);
    return r;
}

void text(const ImVec4& colour, const char* t) {
    if (!font_has(t)) return ImGui::TextColored(colour, "%s", t);
    const float line = ImGui::GetTextLineHeight(), high = std::round(line * 0.62f);
    ImGui::TextColored(ImVec4(0, 0, 0, 0), "%s", t);   // the item, for its place and what follows it
    const ImVec2 at = ImGui::GetItemRectMin();
    const auto byte = [](float v) { return unsigned(std::clamp(v, 0.f, 1.f) * 255 + 0.5f); };
    font_text(ImGui::GetWindowDrawList(), t, ImVec2(at.x + 1, std::round(at.y + (line - high) / 2)), high,
              byte(colour.x) << 24 | byte(colour.y) << 16 | byte(colour.z) << 8 | 255, false, ImGui::GetStyle().Alpha);
}

void close() {
    if (g_page) {
        g_page->stop = true;
        if (g_page->thread.joinable()) g_page->thread.join();
        delete g_page;
        g_page = nullptr;
    }
    for (SDL_Texture* t : g_textures) SDL_DestroyTexture(t);
    g_textures.clear();
    g_letters = {};
    g_ren = nullptr;
}

}  // namespace ffcc::gbapreview
