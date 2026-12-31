// port/launcher/swap.h: an update's swap, for both front doors (launcher.cpp, launcher_linux.cpp), which
// include it inside their own namespace after Str, slurp, note, sha256_mem and the fs_* calls below.
//
// The launcher's window (port/online/updater.cpp) leaves a checked package in <package>/ffcc-update:
//   new/REL      the new version's files
//   files.txt    "ffcc-pc update 1", "from 1.6", "to 1.7", then for every file of either version
//                "file OLD NEW SIZE SHA256 REL" (1 or 0: in that version's package; the new file's, else 0 and -)
// and this moves files, one by one:
//   old/REL      the old version's, moved out
//   yours/REL    a file the old version's package didn't have, where the new one has a file: the player's
//   state        swapping | swapped | clearing (it is the new version, only the cleaning is left) | undoing; none: nothing moved
//   up           the new version's window has opened (the window writes it): the old files can go
//   lock         held while a program works here; the state is read again once it is held
// Only a file the package brought is ever moved, but for those in yours/, which come back as REL.yours. The front door's
// own program goes last. The old version waits for the new one's window; when that ends without having opened, the old files
// go back. A swap cut short (a power cut) is taken back at the next start, or gone on with when every file was in place.
// Nothing is moved or deleted for where it lies alone, since a file of ours can go missing (a virus scanner's quarantine):
// a file at home makes way for an old one only when its SHA-256 is the new version's, and is left where none was replaced.
//
// The version that is out does the next update, so what it reads and writes here can't change any more.

// fs_exists(p): anything of that name, and what can't be told; fs_move(from, to): never over another file; fs_dirs(p): the
// folders above p; fs_drop_dir(p): the folder, when empty; fs_delete(p): the file, true when it is gone; fs_tree(p, how):
// kLook: whether a file is in it (or that can't be told), kFolders: its empty folders deleted, kAll: all of it (links not
// followed); fs_put(p, text): on the disk before it returns, over an older one; fs_size(p): -1 when it is no file. Moves and
// deletes try again for up to 2 s while something holds the file, 10 s in all (g_patience, in tenths). swap_lock /
// swap_unlock(drop: its file goes too); kSep, kFrontDoor, kKept (the old front door's name meanwhile, or null: replaced in
// one step). Defined after it, for each system: the four below.
bool swap_front_in();                    // the front door itself: the new one in, the old one kept
bool swap_front_back();
void swap_new_version();                 // starts it; returns when it ended without its window having opened
[[noreturn]] void swap_restart();        // this folder's front door in this program's place, with the same arguments
[[noreturn]] void swap_undo_and_restart();
void swap_empty_dirs(const char* rel);
void nap();                              // a tenth of a second

constexpr int kPatience = 100;
constexpr char kStuck[] = "The update couldn't be taken back. Close every window of the game and open it again. If this comes back, "
                          "unpack the game's download into a new folder and move your user folder there.";

struct SwapFile {
    char *rel, *sha;
    unsigned long long size;
    bool was, now;   // in the old package, in the new one
};
struct Swap {   // zeroed: launcher.cpp has no constructors
    Str dir;    // <package>/ffcc-update
    char* text;
    SwapFile* files;
    int n;
    char *from, *to;
    bool pending;   // the new version runs, and its window hasn't opened yet
    bool own;       // ... and this program holds the lock: no older one waits to put the old files back
};
Swap g_swap;

Str swap_path(const char* part, const char* rel = nullptr) {   // <package>/ffcc-update/part[/rel]
    Str p;
    p.add(g_swap.dir).add(kSep).add(part);
    if (rel) p.add(kSep).add_rel(rel);
    return p;
}
Str swap_home(const char* rel) {   // <package>/rel
    Str p;
    p.add(g_swap.dir);
    while (p.n && p.s[p.n - 1] != kSep[0]) p.s[--p.n] = 0;
    return p.add_rel(rel);
}
bool swap_is_front(const SwapFile& f) { return seq(f.rel, kFrontDoor); }

// "" when nothing was moved; "?" when there is one that can't be read
Str swap_state() {
    const Str at = swap_path("state");
    Str out;
    for (int i = 0; i < 20 && fs_exists(at.s); ++i, nap()) {
        unsigned long long n = 0;
        char* t = slurp(at.s, n);
        if (!t) continue;
        char* p = t;
        out.add(take_line(p));
        release(t);
        break;
    }
    if (!out.n && fs_exists(at.s)) out.add("?");
    return out;
}

void swap_drop_list() {
    release(g_swap.files), release(g_swap.text);
    g_swap.files = nullptr, g_swap.text = g_swap.from = g_swap.to = nullptr;
    g_swap.n = 0;
}

bool swap_load() {
    if (g_swap.files) return true;
    unsigned long long n = 0;
    char* t = nullptr;
    for (int i = 0; !t && i < 20 && fs_exists(swap_path("files.txt").s); ++i)
        if (!(t = slurp(swap_path("files.txt").s, n))) nap();
    if (!t) return false;
    int lines = 0;
    for (const char* c = t; *c; ++c) lines += *c == '\n';
    g_swap.text = t;
    g_swap.files = (SwapFile*)alloc(sizeof(SwapFile) * (size_t)(lines + 1));
    g_swap.n = 0;
    char* p = t;
    bool ok = g_swap.files && seq(take_line(p), "ffcc-pc update 1"), front = false;
    while (ok && *p) {
        char* q = take_line(p);
        char* k = tok(q);
        if (seq(k, "from")) g_swap.from = rest(q);
        else if (seq(k, "to")) g_swap.to = rest(q);
        else if (seq(k, "file") && g_swap.n <= lines) {
            SwapFile& f = g_swap.files[g_swap.n++];
            f.was = seq(tok(q), "1"), f.now = seq(tok(q), "1");
            ok = u64(tok(q), f.size);
            f.sha = tok(q);
            f.rel = rest(q);
            int len = 0;
            while (f.sha[len]) ++len;
            ok = ok && *f.rel && (len == 64 || !f.now);
            front = front || (swap_is_front(f) && f.now);
        } else ok = false;
    }
    if (ok && front && g_swap.from && g_swap.to) return true;
    swap_drop_list();
    return false;
}

// The file at home is the new version's, byte for byte
bool swap_is_new(const SwapFile& f) {
    const Str at = swap_home(f.rel);
    if (!f.now || fs_size(at.s) != (long long)f.size) return false;
    for (int i = 0; i < 20; ++i, nap()) {
        unsigned long long n = 0;
        if (char* b = slurp(at.s, n)) {
            char have[65];
            sha256_mem(b, (size_t)n, have);
            release(b);
            return n == f.size && seq(have, f.sha);
        }
    }
    return false;
}
bool swap_front_is_new() {
    for (int i = 0; i < g_swap.n; ++i)
        if (swap_is_front(g_swap.files[i])) return swap_is_new(g_swap.files[i]);
    return false;
}
bool swap_move(const Str& from, const Str& to) {
    fs_dirs(to.s);
    if (fs_move(from.s, to.s)) return true;
    Str m;
    note(m.add("update: can't move ").add(from).add(" to ").add(to).s);
    return false;
}

// A file at home that is neither version's: kept beside it
bool swap_aside(const Str& from, const char* rel) {
    Str to = swap_home(rel);
    do to.add(".yours"); while (fs_exists(to.s) && to.n < (int)sizeof to.s - 8);
    return swap_move(from, to);
}
// Every file of the new version is at home: there with its size, or (bytes) with its SHA-256
bool swap_all_in(bool bytes) {
    for (int i = 0; i < g_swap.n; ++i) {
        const SwapFile& f = g_swap.files[i];
        if (!f.now || (bytes ? swap_is_new(f) : fs_size(swap_home(f.rel).s) == (long long)f.size)) continue;
        Str m;
        note(m.add("update: not the new version's: ").add(f.rel).s);
        return false;
    }
    return true;
}
bool swap_holds_files() { return fs_tree(swap_path("old").s, kLook) || fs_tree(swap_path("yours").s, kLook); }

bool swap_lock_soon() {   // the program that held it is ending
    for (int i = 0; i < 30; ++i, nap())
        if (swap_lock()) return true;
    return false;
}

// The new files in, the old ones kept. False: something couldn't be moved (then swap_back)
bool swap_forward() {
    g_patience = kPatience;
    for (int i = 0; i < g_swap.n; ++i) {   // all of it is there before anything moves
        const SwapFile& f = g_swap.files[i];
        if (f.now && fs_size(swap_path("new", f.rel).s) != (long long)f.size) {
            Str m;
            note(m.add("update: missing in ffcc-update: ").add(f.rel).s);
            return false;
        }
    }
    // and nothing of an earlier one, which this would take for its own
    if (swap_holds_files() || !fs_delete(swap_path("up").s) || (kKept && fs_exists(swap_home(kKept).s) && !swap_aside(swap_home(kKept), kKept))) {
        note("update: an earlier one left files behind");
        return false;
    }
    if (!fs_put(swap_path("state").s, "swapping\n")) return false;
    for (int i = 0; i < g_swap.n; ++i) {
        const SwapFile& f = g_swap.files[i];
        const Str at = swap_home(f.rel);
        if (f.was && !swap_is_front(f) && fs_size(at.s) >= 0 && !swap_move(at, swap_path("old", f.rel))) return false;
    }
    for (int i = 0; i < g_swap.n; ++i) {
        const SwapFile& f = g_swap.files[i];
        if (!f.now || swap_is_front(f)) continue;
        const Str at = swap_home(f.rel);
        if (fs_exists(at.s) && !swap_move(at, swap_path("yours", f.rel))) return false;
        if (!swap_move(swap_path("new", f.rel), at)) return false;
    }
    if (!swap_front_in()) return false;
    return fs_put(swap_path("state").s, "swapped\n");
}

// Everything where it was: again after a stop at any point of it, or of swap_forward, and with any of our files gone
bool swap_back() {
    if (!swap_state().n) return true;   // nothing was moved
    g_patience = kPatience;
    if (!fs_put(swap_path("state").s, "undoing\n")) return false;
    bool ok = true;
    for (int i = 0; i < g_swap.n; ++i) {
        const SwapFile& f = g_swap.files[i];
        if (swap_is_front(f)) continue;
        const Str at = swap_home(f.rel), in = swap_path("new", f.rel), old = swap_path("old", f.rel), mine = swap_path("yours", f.rel);
        const bool was = fs_exists(old.s), had = fs_exists(mine.s), staged = fs_exists(in.s);
        // The one at home goes only when it replaced one, or came where none was; an old file never moved has none in old/
        if (fs_exists(at.s) && (was || had || (f.now && !f.was && !staged))) {
            if (swap_is_new(f)) {
                if (staged ? !fs_delete(at.s) : !swap_move(at, in)) {
                    ok = false;
                    continue;
                }
                if (!f.was) swap_empty_dirs(f.rel);
            } else if ((was || had) && !swap_aside(at, f.rel)) {
                ok = false;
                continue;
            }
        }
        if (was) ok = swap_move(old, at) && ok;
        else if (had) ok = swap_move(mine, at) && ok;
    }
    return swap_front_back() && ok;
}

void swap_empty_dirs(const char* rel) {   // the folders a file has left empty
    Str p = swap_home(rel);
    const int root = g_swap.dir.n - 11;   // "ffcc-update"
    for (;;) {
        while (p.n > root && p.s[p.n - 1] != kSep[0]) p.s[--p.n] = 0;
        if (p.n <= root) return;
        p.s[--p.n] = 0;
        if (!fs_drop_dir(p.s)) return;
    }
}

// The folder goes, unless a file of the old version or the player's is still in it. The state goes first and the list after
// it: a state that stays can still be read with its list. The lock is let go of last, in any case.
bool swap_clear() {
    g_patience = kPatience;
    bool ok = !swap_holds_files();
    if (ok) {
        const char* const empty[] = {"old", "yours"};
        for (const char* f : empty) fs_tree(swap_path(f).s, kFolders);
        ok = fs_delete(swap_path("state").s);
    }
    if (ok) {
        fs_tree(swap_path("new").s, kAll);
        const char* const files[] = {"files.txt", "up", "state.new", "front.new"};
        for (const char* f : files) fs_delete(swap_path(f).s);
    }
    swap_unlock(ok);
    if (ok) fs_drop_dir(g_swap.dir.s);   // (a file that isn't the update's stays, and the folder with it)
    return ok && !fs_exists(g_swap.dir.s);
}

// State "clearing", and the lock held: the old files go, a file of the player's comes back beside the new one
void swap_finish() {
    g_patience = kPatience;
    for (int i = 0; i < g_swap.n; ++i) {
        const SwapFile& f = g_swap.files[i];
        const Str mine = swap_path("yours", f.rel);
        if (fs_exists(mine.s)) swap_aside(mine, f.rel);
        if (f.was && !f.now) swap_empty_dirs(f.rel);
    }
    Str m;
    m.add("update: now ").add(g_swap.to ? g_swap.to : "the new version");
    bool ok = !kKept || fs_delete(swap_home(kKept).s);
    if (ok) {
        fs_tree(swap_path("old").s, kAll);
        ok = swap_clear();
    } else swap_unlock(false);
    note(m.add(ok ? "" : " (the rest of ffcc-update goes at a later start)").s);
    g_swap.pending = g_swap.own = false;
}

// While the new version's window is open, and after it: true once nothing is left to do here
bool swap_settle() {
    if (!fs_exists(swap_path("state").s)) {   // another program saw to it
        if (g_swap.own) swap_unlock(false);
        g_swap.pending = g_swap.own = false;
        return true;
    }
    if (!fs_exists(swap_path("up").s) || (!g_swap.own && !swap_lock())) return false;
    g_swap.own = true;
    if (!seq(swap_state().s, "swapped") || !swap_all_in(false)) {   // a file of it has gone: the next start sees to it
        swap_unlock(false);
        g_swap.pending = g_swap.own = false;
        return true;
    }
    if (!fs_put(swap_path("state").s, "clearing\n")) return false;
    swap_finish();
    return true;
}

// At every start, before anything of the package is used
void swap_start(const Str& pkg) {
    g_swap.dir.add(pkg).add(kSep).add("ffcc-update");
    g_patience = kPatience;
    Str x;
    const bool started_by_old = env("FFCC_UPDATE_CHILD", x), taken_back = env("FFCC_UPDATE_FAILED", x);
    env_drop("FFCC_UPDATE_CHILD");
    if (!fs_exists(g_swap.dir.s)) return;
    const Str seen = swap_state();
    if (started_by_old && seq(seen.s, "swapped") && swap_load()) {   // the old version holds the lock and waits for the window
        g_swap.pending = true;
        return;
    }
    for (int i = 0; !swap_lock(); nap()) {
        if (!seen.n) return;                       // another window downloads one
        if (!swap_state().n) swap_restart();       // it is done, or taken back: this program may not be the folder's any more
        if (++i == 30) fail_plain(kUpdating, "The game is being updated. It opens by itself.");
    }
    const Str state = swap_state();   // (what was read before the lock may be over)
    if (!state.n) {
        swap_clear();
        if (seen.n) swap_restart();
        return;
    }
    const bool listed = swap_load();
    if (seq(state.s, "clearing")) {
        swap_finish();
        return;
    }
    if (!listed) {
        if (swap_holds_files()) fail_plain(kUpdating, kStuck);
        note("update: no list, and nothing of the old version is held: cleared");
        if (kKept && fs_exists(swap_home(kKept).s) && !fs_exists(swap_home(kFrontDoor).s)) swap_move(swap_home(kKept), swap_home(kFrontDoor));
        swap_clear();
        return;
    }
    if (!seq(state.s, "swapped") && !seq(state.s, "swapping") && !seq(state.s, "undoing")) fail_plain(kUpdating, kStuck);   // (can't be read)
    if (seq(state.s, "swapped") ? swap_all_in(false) : seq(state.s, "swapping") && swap_all_in(true) && fs_put(swap_path("state").s, "swapped\n")) {
        note("update: every file is in place: going on with the new version");
        g_swap.pending = g_swap.own = true;
        swap_settle();   // (its window had opened already)
        return;
    }
    note("update: cut short: the old version's files go back");
    if (!taken_back) swap_undo_and_restart();
    if (!swap_back()) fail_plain(kUpdating, kStuck);   // (put back a moment ago, and the state couldn't be deleted: once is enough)
    swap_clear();
    swap_drop_list();
}

// This program can't go on as the new version: the old files back, and the old version started in its place
[[noreturn]] void swap_undo_and_restart() {
    if (!swap_back()) fail_plain(kUpdating, kStuck);
    env_set("FFCC_UPDATE_FAILED", g_swap.to);
    swap_clear();
    swap_restart();
}

// Before a program that is the new version, not yet proven, ends with a message (fail)
void swap_give_up() {
    if (g_swap.pending && g_swap.own) swap_undo_and_restart();
}

// The window has closed: it had opened, or this isn't the version to keep
void swap_after_window() {
    if (!g_swap.pending) return;
    const Str up = swap_path("up");
    for (int i = 0; i < 10; ++i, nap()) {
        if (swap_settle()) return;
        if (!fs_exists(up.s)) break;
    }
    if (!g_swap.own && !fs_exists(up.s) && swap_lock()) {   // the old version isn't waiting any more
        g_swap.own = true;
        if (swap_settle()) return;   // (it, or another start, has seen to it)
    }
    if (fs_exists(up.s)) {   // (put right at the next start)
        if (g_swap.own) swap_unlock(false);
        g_swap.pending = g_swap.own = false;
        return;
    }
    note("update: this version's window didn't open");
    swap_give_up();
    leave(kUpdating);   // the old version is waiting, and puts itself back
}

// The window's plan "update": the files swapped, the new version started. Returns when the old version stays (its files are
// back); else this program ends with the new one's window open.
void swap_run() {
    Str failed;
    g_patience = kPatience;
    if (!swap_lock_soon()) note("update: ffcc-update is in use");
    else if (swap_state().n || !swap_load()) {
        note("update: no files.txt to go by, or an earlier update isn't over");
        swap_unlock(false);
    } else {
        failed.add(g_swap.to);
        Str m;
        note(m.add("update: from ").add(g_swap.from).add(" to ").add(g_swap.to).s);
        if (swap_forward()) {
            note("update: every file is in place: starting the new version");
            swap_new_version();   // returns when its window never opened
            note("update: the new version didn't open its window");
        }
        note("update: the old version's files go back");
        if (!swap_back()) fail_plain(kUpdating, kStuck);
        swap_clear();
    }
    env_set("FFCC_UPDATE_FAILED", failed.n ? failed.s : "the new version");
    swap_drop_list();
}
