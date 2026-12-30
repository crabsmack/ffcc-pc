// port/p6/replay_plan.h: which fields of a rollback's replay must record their draws.
//
// A replayed field runs quietly (Aurora patch 0029: its draws are dropped) unless something a later picture shows
// depends on its draws. What depends on what is read from the fields' last runs (Aurora patch 0067's event log,
// with the port's VI waits): a draw writes the target it draws into; an EFB-to-texture copy reads a rect of its
// target into a texture; a draw that samples a copy's texture reads that copy; a clear, a VI wait (the frame
// restarted: the target starts afresh) and an offscreen pass's start (its depth cleared) end what came before.
//
// Walked backward from the replay's end, where the live frames take over and want: the main target whole (the
// live frame continues it), an offscreen pass's colour (passes reuse their target; Aurora clears its depth at
// each start) and the copy textures `carried` names: port/p6/sim.cpp names every one (the last copy of each
// texture is drawn; predicting which ones the live frames re-copy before sampling failed in R6), Carried's history
// rule is its control (FFCC_RB_PLAN_CARRIED=1). A copy whose texture is wanted wants its rect of its target, and
// takes the want off its texture (an earlier copy's content is overwritten); a draw that writes a wanted part
// of its target is needed, wants all of its target (it reads what it blends with and tests against) and makes
// the textures it samples wanted; a field with a needed draw records its draws (`draw`); a VI wait after which
// the main target is wanted restarts the frame there (`restart`), as the unrolled run did. A field with no log
// (never run, or more events than Aurora's ring holds) draws and wants every texture.
//
// Pure (no Aurora, no game): tested by port/tests/rc80_replay_plan_test.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ffcc::rplan {

// event kinds: Aurora's (aurora/resim.h AURORA_GX_EV_*) and the port's VI wait
enum : uint8_t { kDraw = 1, kSample = 2, kCopy = 3, kClear = 4, kOffBegin = 5, kOffEnd = 6, kViWait = 7 };
// flags: Aurora's AURORA_GX_CLEAR_* / AURORA_GX_EV_* bits
enum : uint32_t { kColor = 1, kAlpha = 2, kDepth = 4, kWhole = 8, kFull = 16, kOffscreen = 32, kResim = 64 };
// why a field draws (Result::why bits)
enum : uint8_t { kWhyPicture = 1, kWhyCopy = 2, kWhyUnknown = 4 };

struct Ev {
    uint8_t kind = 0;
    uint32_t flags = 0;   // DRAW: what it may write; CLEAR: what it cleared; kOffscreen: of an offscreen pass
    const void* dest = nullptr;   // SAMPLE, COPY
    int32_t x = 0, y = 0, w = 0, h = 0;   // COPY: its source; CLEAR: the cleared rect
};

struct Field {
    bool known = false;   // the log is whole
    std::vector<Ev> ev;   // in order
    uint32_t id = 0;      // the field's number (Carried counts a frame's proof once, however often it is run again)
};

struct Result {
    std::vector<uint8_t> draw;      // per field of the span: record its draws
    std::vector<uint8_t> restart;   // per field: its VI wait restarts the frame
    std::vector<uint8_t> why;       // per field: kWhy* bits
    // the wanted copies, latest first: (field index in the span, destination)
    std::vector<std::pair<uint32_t, const void*>> copies;
    std::vector<uint32_t> copy_nth;   // per entry of copies: which copy into that destination within its field (0-based)
    // a wanted target part reached the span's start: its content is the restored point's (not the replay's)
    bool open = false;
};

using CarriedFn = bool (*)(const void* dest, void* ctx);

// fields[0..n): the replay's fields from the one about to run to the last before the live ones
Result plan(const Field* fields, size_t n, CarriedFn carried, void* ctx);

// Which copies are wanted at a replay's end, learned from every field's log in order (live or replayed; frames end at
// VI waits). Carried: a texture sampled in a frame before that frame copies it. Wanted: a carried texture, and every
// texture not yet proven frame-local, i.e. copied in fewer than kProven frames that never sampled it before their copy
// (a new effect's texture, copied in a replayed field and first sampled by the live frame after it, was
// left quiet by "carried only": 650 live frames of one R6 peer sampled its undrawn copy).
class Carried {
public:
    static constexpr uint32_t kProven = 2;
    void feed(const Field& f);
    bool has(const void* dest) const;       // carried
    bool wanted(const void* dest) const;    // carried, or not yet proven frame-local
    size_t size() const { return m_carried.size(); }
    static bool fn(const void* dest, void* ctx) { return static_cast<const Carried*>(ctx)->wanted(dest); }

private:
    struct Copied {
        const void* dest;
        uint64_t frame;   // the frame it was last copied in
        uint32_t local;   // distinct frames that copied it before any sample of it in them
        uint32_t proof;   // the field whose VI wait ended the last frame counted (a replay runs a field
                          // again; its frame proves nothing new, or one frame seen twice reads as kProven)
    };
    Copied* find(const void* dest);
    uint64_t m_frame = 1;
    std::vector<Copied> m_copied;
    std::vector<const void*> m_carried;
};

}  // namespace ffcc::rplan
