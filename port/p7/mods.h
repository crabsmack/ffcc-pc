// port/p7/mods.h: loose-file overrides
// (docs/MODDING.md).
//
// Off unless FFCC_MODS names a directory (tools; play.py passes <artifacts>/play/mods when it exists,
// P8's package mods/ beside the exe); then nothing else about the run changes but the files it
// overlays. Layout: <FFCC_MODS>/<mod>/<disc path>, e.g. <FFCC_MODS>/hp/dvd/cft/param.cfd replaces the
// disc's dvd/cft/param.cfd. The mods are <FFCC_MODS>/order.txt's names, one a line ('#' starts a
// comment), else every subdirectory in name order; a later mod's file wins over an earlier one's. A
// file whose path is not on the disc is added (Aurora gives it a new entry number). Files at a mod's
// own root are never overlaid (the disc's root holds only game.MAP and opening.bnr): that is where a
// mod keeps its optional `mod.toml` (`name = "..."`, `version = "..."`, `plugin = "..."`: D4) and
// notes. No archives (Q-c).
//
// a mod.toml `option = "NAME=VALUE"` makes the mod an option's: it is loaded
// only while that option (port/options.h) has that value, and skipped otherwise (status
// mods_option_unloaded; nothing of it in the digest). An option listed in mods.cpp kModOptions
// (npc_talk) that is on with no such mod loaded stops the run (mods_error, exit 7). Status
// mods_options: the "NAME=VALUE" the loaded mods provide.
//
// built-in option mods. The options with a `needs` mod in the registry
// (port/options.cpp: max_players, npc_talk, mog_multiplayer) that are on and that no mod of FFCC_MODS
// provides are served from <exe dir>/option-mods/<mod>/ (FFCC_MODS_BUILTIN=DIR another folder, "-" none):
// the one folder whose mod.toml `option` ("a=x,b=y": loaded only while each holds) is exactly that set,
// after its mod.toml `base` chain (folders it was built over, loaded first, their own `option` not asked),
// all after the user's mods, with or without FFCC_MODS. The release package ships every combination
// there (tools/port/package.py: built from the disc's scripts, hollowed, refilled by the front door): the
// mods replace the same scripts, so each set is built over the others' scripts. A built-in is built over
// the disc's files (or its base's), so one replacing a file a user's mod replaces stops the run
// (mods_error, exit 7) instead of undoing that mod; it may not name a plugin. Status mods_builtin ("a,b":
// the chain, base first), mods_builtin_dir, mods_builtin_unmet (the wanted set when the folder has none
// for it); its files are in mods_files and mods_digest like any mod's.
//
// The files go to Aurora's own DVD overlay (aurora/dvd.h aurora_dvd_overlay_files: the game's
// DVDOpen/DVDFastOpen of that path reads the host file through the same DVD worker and completion
// hooks as a disc file, so deliveries stay at field boundaries). Status (only with FFCC_MODS set):
// mods_dir, mods_list ("a,b": the load order), mods_meta ("a=Name@1.0,b=..." for the mods with a
// mod.toml), mods_files (overlaid), mods_replaced, mods_added, mods_refused, mods_skipped (root
// files), mods_bytes, mods_digest (FNV-1a 64 of each winning file's lower-case path, size and bytes,
// in path order, 16 hex digits; "0000000000000000" with no files: the value a P6 session seal and a
// comparison tool check; tools/p7/mods_tests.py recomputes it).
//
// A comparison run (a trace or load reference) refuses mods with files (status mods_error, exit 7)
// unless FFCC_MODS_COMPARE=1 (the overlay's own checks, Q-b); port/main.cpp applies that rule.
#pragma once

#include <string>

namespace ffcc::mods {
// Call once, after aurora_dvd_open and before the first DVD command. "" when there is nothing to
// do or the overlay is registered, else why not (the run then exits 7).
std::string init();
// The mods' digest (0 with no mods), the files overlaid (a plugin's registered files included).
unsigned long long digest();
int files();
// the plugins loaded (port/p7/plugins.h: a mod's mod.toml `plugin`, loaded after its loose files;
// the files it registers overlaid as its own, winning over its loose files of the same path). A
// comparison run refuses plugins as it refuses files (main.cpp).
int plugins();
// true when a built-in option mod (the folder above) serves "NAME=VALUE", alone or with others
// (netcli's 5-8 player line asks for max_players=8 before init)
bool builtin_serves(const std::string& kv);
}  // namespace ffcc::mods
