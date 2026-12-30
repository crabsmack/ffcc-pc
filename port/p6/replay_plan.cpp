// port/p6/replay_plan.cpp: the replay's draw plan (port/p6/replay_plan.h has the design).
#include "replay_plan.h"

#include <algorithm>

namespace ffcc::rplan {
namespace {

constexpr uint32_t kAll = kColor | kAlpha | kDepth;
constexpr size_t kMaxParts = 16;   // more wanted rects than this: one whole part (conservative)

// What of one target (the main EFB, or the offscreen passes' target) a later picture wants.
struct Target {
    struct Part {
        bool whole = false;
        int32_t x = 0, y = 0, w = 0, h = 0;
        uint32_t comps = 0;   // kColor / kAlpha / kDepth
        uint8_t why = 0;      // kWhy* of what wants it
    };
    std::vector<Part> parts;

    bool empty() const { return parts.empty(); }
    uint32_t comps() const {
        uint32_t c = 0;
        for (const Part& p : parts) c |= p.comps;
        return c;
    }
    uint8_t why() const {
        uint8_t w = 0;
        for (const Part& p : parts) w |= p.why;
        return w;
    }
    void add_whole(uint32_t comps, uint8_t why) {
        for (Part& p : parts)
            if (p.whole) {
                p.comps |= comps;
                p.why |= why;
                return;
            }
        Part p;
        p.whole = true;
        p.comps = comps;
        p.why = why;
        parts.push_back(p);
    }
    void add_rect(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t comps, uint8_t why) {
        if (parts.size() >= kMaxParts) {
            add_whole(comps, why);
            return;
        }
        Part p;
        p.x = x, p.y = y, p.w = w, p.h = h;
        p.comps = comps;
        p.why = why;
        parts.push_back(p);
    }
    // a clear of `flags`' components over the rect (or the whole target)
    void clear(uint32_t flags, int32_t x, int32_t y, int32_t w, int32_t h) {
        const uint32_t c = flags & kAll;
        if (!c) return;
        for (Part& p : parts) {
            const bool covered = (flags & kWhole) ||
                                 (!p.whole && x <= p.x && y <= p.y && x + w >= p.x + p.w && y + h >= p.y + p.h);
            if (covered) p.comps &= ~c;
        }
        parts.erase(std::remove_if(parts.begin(), parts.end(), [](const Part& p) { return p.comps == 0; }), parts.end());
    }
};

}  // namespace

Result plan(const Field* fields, size_t n, CarriedFn carried, void* ctx) {
    Result r;
    r.draw.assign(n, 0);
    r.restart.assign(n, 0);
    r.why.assign(n, 0);
    Target main, off;
    main.add_whole(kAll, kWhyPicture);          // the live frame continues the main target
    off.add_whole(kColor | kAlpha, kWhyPicture);   // the next pass starts with its depth cleared, its colour kept
    bool want_all = false;   // a field without a log: every texture's earlier content may be sampled
    std::vector<std::pair<const void*, bool>> tex;   // a texture's want, where it differs from the default
    const auto wanted = [&](const void* d) {
        for (const auto& [k, v] : tex)
            if (k == d) return v;
        return want_all || (carried && carried(d, ctx));
    };
    const auto set_want = [&](const void* d, bool v) {
        for (auto& [k, w] : tex)
            if (k == d) {
                w = v;
                return;
            }
        tex.emplace_back(d, v);
    };
    for (size_t i = n; i-- > 0;) {
        const Field& f = fields[i];
        // a field whose last run logged nothing at all (no draw, no VI wait: the game busy, a load) may draw when it is
        // run again (field 729 at the boot, empty in its live run, drew in its replay; left quiet, the live frame
        // after it lacked that draw): known as nothing only from a run that did something
        if (!f.known || f.ev.empty()) {
            r.draw[i] = 1;
            r.why[i] |= kWhyUnknown;
            want_all = true;
            tex.clear();
            continue;
        }
        for (size_t k = f.ev.size(); k-- > 0;) {
            const Ev& e = f.ev[k];
            Target& t = (e.flags & kOffscreen) ? off : main;
            switch (e.kind) {
            case kViWait:
                if (!main.empty()) {
                    r.restart[i] = 1;
                    main.parts.clear();
                }
                break;
            case kOffBegin:
                off.clear(kWhole | kDepth, 0, 0, 0, 0);   // Aurora clears a pass's depth at its start
                break;
            case kOffEnd:
                break;
            case kDraw:
                if (t.comps() & e.flags & kAll) {
                    const uint8_t why = t.why();
                    r.draw[i] = 1;
                    r.why[i] |= why;
                    t.add_whole(kAll, why);   // it reads what it blends with and tests against
                }
                break;
            case kSample:
#ifndef RPLAN_PLANT_NO_SAMPLES   // the test's plant (tools/port/replay_plan_tests.py): a sampled copy's field skipped
                if (!t.empty()) set_want(e.dest, true);
#endif
                break;
            case kCopy:
                if (wanted(e.dest)) {
                    t.add_rect(e.x, e.y, e.w, e.h, kAll, kWhyCopy);
                    set_want(e.dest, false);
                    r.copies.emplace_back(uint32_t(i), e.dest);
                    uint32_t nth = 0;   // the copies into it earlier in the field
                    for (size_t j = 0; j < k; ++j) nth += f.ev[j].kind == kCopy && f.ev[j].dest == e.dest;
                    r.copy_nth.push_back(nth);
                }
                break;
            case kClear:
                t.clear(e.flags, e.x, e.y, e.w, e.h);
                break;
            default:
                break;
            }
        }
    }
    r.open = !main.empty();
    return r;
}

void Carried::feed(const Field& f) {
    if (!f.known) return;
    for (const Ev& e : f.ev) {
        if (e.kind == kViWait) {
            // a frame ends: each texture it copied (and never sampled before that copy in it) is one frame more local
            for (auto& c : m_copied)
                if (c.frame == m_frame && f.id > c.proof) {   // a frame not counted yet (a later field than the last)
                    ++c.local;
                    c.proof = f.id;
                }
            ++m_frame;
        } else if (e.kind == kCopy) {
            Copied* c = find(e.dest);
            if (!c) {
                m_copied.push_back({e.dest, m_frame, 0, 0});
            } else {
                c->frame = m_frame;
            }
        } else if (e.kind == kSample) {
            const Copied* c = find(e.dest);
            if ((!c || c->frame != m_frame) && !has(e.dest)) m_carried.push_back(e.dest);
        }
    }
}

Carried::Copied* Carried::find(const void* dest) {
    for (auto& c : m_copied)
        if (c.dest == dest) return &c;
    return nullptr;
}

bool Carried::has(const void* dest) const {
    return std::find(m_carried.begin(), m_carried.end(), dest) != m_carried.end();
}

bool Carried::wanted(const void* dest) const {
    if (has(dest)) return true;
    for (const auto& c : m_copied)
        if (c.dest == dest) return c.local < kProven;
    return true;   // never seen: nothing proves the frame that copies it uses it alone
}

}  // namespace ffcc::rplan
