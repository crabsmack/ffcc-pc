# Modding the port

How to change the game with mods: files replaced from a mods folder, scripts and data tables edited
as text, and native code through the mod API. Mods are yours to make and run; **nothing
made from the game's files goes into git** (`tools/datascan.py`
refuses disc files, their text dumps and mod folders under any name).

## Your first mod: more hearts

This gives every playable character eight hearts from the start. You need Python and this repository (for the text tools),
and your disc image. Run everything from the repository's folder.

1. Copy the game's scripts and tables out of your disc image, once:

   ```sh
   export FFCC_ISO="path/to/your disc.iso"      # PowerShell: $env:FFCC_ISO = "path/to/your disc.iso"
   python -I tools/p7/p7disc.py
   ```

2. Turn the characters' table into text:

   ```sh
   python -I tools/p7/cfd.py dump artifacts/p7/disc/dvd/cft/param.cfd artifacts/p7/param.cfdt
   ```

3. Open `artifacts/p7/param.cfdt` in a text editor. The first `.data` block starts with eight rows, `r 0` to `r 7`: the
   playable characters. Change `maxHp=8` to `maxHp=16` in each. Two points are one heart, and 16 is the most the game allows.
4. Make the table again, inside a new mod called `first`:

   ```sh
   mkdir -p artifacts/play/mods/first/dvd/cft
   python -I tools/p7/cfd.py build artifacts/p7/param.cfdt artifacts/play/mods/first/dvd/cft/param.cfd
   ```

5. A build from source finds the mod there. For a downloaded version, copy the `first` folder into `user/mods/` beside the
   game. Start the game and load a save or make a new character: the hearts are at the top of the screen.

It works with saves you already have (the new hearts start empty there: heal to fill them), and taking the folder out again
undoes it. Online, everyone needs the same mods.

## 1. The mods folder

Mods are on only when the port is given a mods folder: `play.py` uses `<artifacts>/play/mods` when it
exists (`--mods DIR` another, `--no-mods` none), tools pass `FFCC_MODS=<dir>`, and the downloads use
`user/mods/`. Without one nothing about the game changes.

```
mods/
  order.txt              optional: the load order, one mod a line ('#' comments); else name order
  hp/                    one folder per mod
    mod.toml             optional: name = "...", version = "...", plugin = "hp.dll"
    hp.dll               the plugin, if any (a file at the mod's own root, named by mod.toml)
    dvd/cft/param.cfd    files mirroring the disc: this one replaces the disc's dvd/cft/param.cfd
```

A later mod's file wins over an earlier one's; a path the disc doesn't have is added. Files at a
mod's own root (`mod.toml`, notes, the plugin) are never disc files. The run's status reports the
list, the files and a digest of them (`mods_*`, port/p7/mods.h).

**Comparison runs refuse mods** (exit 7): the corpus checks, lockstep comparisons and anything with a
trace or load reference measure the unmodified game. The mod tests set `FFCC_MODS_COMPARE=1`.

## 2. Scripts and tables as text

First, `python -I tools/p7/p7disc.py` (with `FFCC_ISO` set to your disc image) copies the disc's scripts and tables to
`<artifacts>/p7/disc/dvd/cft/`.

- **Scripts** (`dvd/cft/*.cft`: events, characters, quests) come in two text forms. Both turn back into exactly the
  original file if you change nothing.
  - **Readable, like C:** `python -I tools/p7/cflat_dec.py X.cft X.cfc`, edit the `.cfc`, then
    `python -I tools/p7/cflat_cc.py X.cfc OUTDIR`. Functions, classes and globals have the game's own names. Start with this
    one. Its few additions to C are listed at the top of `tools/p7/cflat_dec.py`.
  - **Assembly**, one instruction a line: `python -I tools/p7/cfa.py dis X.cft X.cfa`, edit, then
    `python -I tools/p7/cfa.py asm X.cfa OUTDIR`. Every jump is worked out again for you.

  Put the new `X.cft` in a mod at `dvd/cft/X.cft`.
- **Data tables** (`dvd/cft/*.cfd`: characters, items, letters, battle tables, dialogue):
  `python -I tools/p7/cfd.py dump X.cfd X.cfdt`, edit the named fields (`maxHp=8`), then
  `cfd.py build X.cfdt X.cfd`.

Both texts are the game's data: keep them in `<artifacts>/`, never in the repo.

## 3. Native plugins

A plugin is a DLL with a C interface, one header: [port/mods/ffcc_mod.h](../port/mods/ffcc_mod.h)
(API version 1). Any compiler that targets x86-64 Windows builds one from that header alone; the port
is never linked against it. **A plugin is native code run with your rights, at your own risk**: the
port loads it only from a mod's folder and only with mods on, and does not sandbox it.

### Quick start

A plugin exports `ffcc_mod_api_version` (the macro) and `ffcc_mod_init`, which registers what the mod
does through the API table it is given:

<!-- plugin_tests: quickstart.c -->
```c
#include "ffcc_mod.h"

typedef struct Hello {
    uint32_t steps;
} Hello;

static Hello g_hello; /* sim state: registered below, so rollback and replays restore it */

static void count(void* user, const FfccFrame* frame) {
    (void)frame;
    ((Hello*)user)->steps++;
}

FFCC_MOD_DEFINE_VERSION()

FFCC_MOD_EXTERN_C FFCC_MOD_EXPORT int ffcc_mod_init(const FfccModApi* api, FfccMod* mod) {
    if (api->add_state(mod, "hello", &g_hello, sizeof g_hello)) return 1;
    if (api->on_frame(mod, FFCC_FRAME_PRE, &count, &g_hello)) return 1;
    api->log(mod, "hello from a plugin");
    return 0;
}
```

Build it with the port's clang (`python -I tools/toolchain.py --json OUT` names it, `llvm.clang`), with
`$FFCC` the repo, `$SRC` the source and `$OUT` the DLL:

<!-- plugin_tests: build -->
```sh
"$CLANG" --target=x86_64-pc-windows-msvc -O2 -shared -nostdlib -fuse-ld=lld -Wl,-noentry -Wl,-Brepro -I "$FFCC/port/mods" "$SRC" -o "$OUT"
```

`-nostdlib -Wl,-noentry`: no C runtime, so the DLL depends on nothing but the port. A plugin that uses
floats then needs `int _fltused = 0;` (the sample has it); one that wants the C runtime drops both flags
(the DLL then needs the MSVC runtime installed). MSVC: `cl /LD /O2 /I %FFCC%\port\mods hello.c`.

Install: `mods/hello/hello.dll` and `mods/hello/mod.toml`:

```toml
name = "Hello"
version = "1.0"
plugin = "hello.dll"
```

The run's status then has `mods_plugins` = `hello` and `mods_cb_pre` = the steps it counted;
stderr has `[mod hello] hello from a plugin`.

### What a plugin registers (inside `ffcc_mod_init` only)

| Call | What |
|---|---|
| `on_frame(mod, FFCC_FRAME_PRE / FFCC_FRAME_POST, fn, user)` | `fn(user, frame)` before / after every sim step (one VI field; the game's frame runs inside them), with every game thread parked: game state may be read and changed here (`player_get` / `player_set`, `gc_ptr`) |
| `on_present(mod, fn, user)` | `fn(user, present)` at each present: draw with `draw_rect`, `draw_text` (pixels from the window's top left, `0xRRGGBBAA`) |
| `add_builtin(mod, FFCC_MOD_BUILTIN(n), fn, user)` | a CFlat system function scripts can call (below); `fn(user, args, argc)` returns the call's value |
| `add_file(mod, "dvd/x/y.bin", data, size)`, `add_file_from(mod, "dvd/x/y.bin", "data/y.bin")` | a disc file replaced or added, from memory or from a file of the mod's folder; it wins over the same mod's loose file of that path, a later mod wins over it |
| `add_state(mod, "name", ptr, size)` | the plugin's sim state, a section `mod:<mod>.<name>` of the snapshot table |

Any time: `log(mod, text)` (stderr), `set_status(mod, key, value)` (status `mod_<mod>_<key>`). Each
call returns `FFCC_MOD_OK` or an `FFCC_MOD_E_*` code; a nonzero return from `ffcc_mod_init` refuses
the run (exit 7, `mods_error` says which plugin), as does a missing DLL, a missing export or another
API version.

### The determinism contract

The game runs as a deterministic simulation: the same inputs give the same game, rollback
restores a saved state and replays fields, and online peers compare digests of it. A plugin keeps
that only if:

1. **Everything a sim callback or builtin keeps from one step to the next is in `add_state` memory.**
   The DLL's own statics and heap are not in the snapshot: after a rollback they would be wrong.
2. Sim code reads only the game, its own state and its arguments: no clock, files, threads, host input
   or randomness of its own.
3. State sections are plain data (no pointers: the portable digest reads host addresses as 0).
4. Present callbacks draw; they never write game or state memory. They are skipped in replayed fields.

Plugins need the sim step (on by default; `FFCC_SIM_STEP=0` refuses them) and are refused in comparison
runs like files.

### Script builtins

Indices `FFCC_MOD_BUILTIN(0)` (-16384) to `FFCC_MOD_BUILTIN(255)` (-16639) are reserved for plugins
(the game's own system functions use -1 to -253). A script calls one after declaring it: in the
script's `.cfa` text, append a block to the `FUNC` chunk (its count, the chunk's first number, + 1)
shaped like the library's `wait` (F1), with the builtin's name, `INFO` kind 1 and the index, one `VAL`
per argument, and `RET` `v 0 0x01 1` for an int:

```
    ; F568 sample_scale
    .chunk "BLCK" 0 0 {
      .raw "NAME" 0 0 "sample_scale\x00"
      .words "INFO" 0 0 1 1 -16384 -1 0 0 0 0
      .vals "VAL " 1 0
        v 1 0x01 0 ; x
      .end
      .vals "RET " 0 0
        v 0 0x01 1
      .end
      .code 0 0
      .end
    }
```

then call it as the library calls `wait`: push the arguments, `call 568 0xffff` (the block's index):
the value is on the stack after the call. With no plugin bound to the index the call returns 0 (status
`mods_builtin_unbound`). A builtin runs on the game's thread inside the sim, under the same contract
as a sim callback.

### Online play

A session seals the mod list: the status' `mods_digest` (the files) and
`mods_plugins_digest` (each plugin's mod name and DLL bytes); a peer whose mods differ is refused.

## 4. The sample

[port/mods/sample/sample.c](../port/mods/sample/sample.c), built with the line above: a builtin
`sample_scale(x)` = 2x at -16384; a "gil bonus" (after every 64th sim step, one gil to every player in
the party), its counts registered as `mod:sample.state`; an overlay with the counts; and an added file
`dvd/sample/readme.txt`. Measured: the title's script edited to `treasure_get_flag_1 = sample_scale(1)` runs exactly
as the hand edit `= 2` (every trace row equal); the dungeon's gil rows carry the bonus; nothing of it
with mods off; and the sample built with `-DSAMPLE_UNREGISTERED` (the same counts kept unregistered)
caught by the perturbed probe.
