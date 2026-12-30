# rcheevos (vendored)

[rcheevos](https://github.com/RetroAchievements/rcheevos) v12.5.0, MIT (LICENSE), for the port's
RetroAchievements support in casual mode (`port/achievements/`).


Taken unmodified from the release tarball (GitHub `RetroAchievements/rcheevos/tarball/v12.5.0`,
SHA-256 `ce1cdd2770c12a2b337b000e1f99bb7e133f08ceaf8e3f3a7bc9a70481b7f652`, checked 2026-12-14), with the
parts the port doesn't build left out: the RAIntegration and libretro glue, rhash's disc, zip and
encrypted-file hashing (the port hashes the disc itself: `port/achievements/ach_port.cpp`, ported from
the tarball's `src/rhash/hash_disc.c` `rc_hash_gamecube`
and checked against it), the tests and the Visual Studio visualizers. Built by `tools/port/build.py` (`RC_UNITS`, C with
its own flags) and `tools/linux/inwsl.py`; its notice ships in the package's LICENSES/ (`tools/port/package.py`).

To update: unpack the new release over these directories, delete the same parts, rebuild, and check that
achievements still load.
