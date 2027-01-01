# Credits and third-party code

Final Fantasy Crystal Chronicles is the work and trademark of its owners. This project is not
affiliated with or endorsed by Square Enix or Nintendo, and includes none of the disc's files.

## The decompilation

The game's code in `game/` comes from [FFCC-Decomp](https://github.com/zcanann/FFCC-Decomp) by zcanann
and its contributors (CC0-1.0, except `game/gba/lib/`, listed below), at the commit pinned in
`config/pins.toml`. This port exists because of their work. The port's changes to it sit behind `TARGET_PC`
and `AVOID_UB` guards. The decompilation's files that hold the game's larger tables and texts are not here:
the build takes them from the pinned decompilation or from your disc. Some short messages and small tables
remain inside the decompiled code itself.

## In this repository

| What | Where | Licence |
|---|---|---|
| newlib's C library, from [pret/agbcc](https://github.com/pret/agbcc) | `game/gba/lib/libc/` | BSD and similar, in its `COPYING.NEWLIB` |
| The GBA sound engine and BIOS calls, from [pret/pokeruby](https://github.com/pret/pokeruby) and [pret/pokeemerald](https://github.com/pret/pokeemerald) | `game/gba/lib/m4a/`, `game/gba/lib/libagbsyscall/` | none stated there |
| [rcheevos](https://github.com/RetroAchievements/rcheevos) | `external/rcheevos/` | MIT |
| [stb_image](https://github.com/nothings/stb) | `external/stb/` | MIT or public domain |
| The GBA renderer, written after [mGBA](https://github.com/mgba-emu/mgba)'s | `port/gba/ppu/` | MPL-2.0 |
| The sharpen filter, after AMD's FidelityFX CAS | Aurora patch 0045 | MIT |

## Fetched by the build and linked into the port

| What | Used for | Licence |
|---|---|---|
| [Aurora](https://github.com/encounter/aurora), with the patches in `tools/aurora/patches/` | The GameCube SDK's graphics, input, disc and card calls on a PC | MIT |
| [Dawn](https://github.com/encounter/dawn) | WebGPU, under Aurora | BSD-3-Clause |
| [SDL3](https://github.com/libsdl-org/SDL) | Windows, input, audio | Zlib |
| [nod](https://github.com/encounter/nod) | Reading the disc image | MIT or Apache-2.0 (the Android app's is built from source, with its Rust crates: MIT, Apache-2.0, BSD, Zlib and similar) |
| DirectX Shader Compiler, dxil.dll (in Dawn's package) | Shaders on Direct3D 12 | NCSA; Microsoft's terms |
| Dear ImGui, FreeType, fmt, Abseil, libpng, zlib-ng, Zstandard, xxHash, SQLite, nlohmann/json | Aurora's own dependencies | MIT, FTL, MIT, Apache-2.0, libpng, Zlib, BSD-3-Clause, BSD-2-Clause, public domain, MIT |
| [mGBA](https://github.com/mgba-emu/mgba) (its GBA core, unmodified) | The Game Boy Advances, when emulated | MPL-2.0 |
| [WABT](https://github.com/WebAssembly/wabt) (`wasm2c` and its runtime header) | The GBA programs as native code | Apache-2.0 |
| [recomp-net](https://github.com/RetroPortingToolKit/recomp-net), with the patches in `tools/p6/patches/` | Online play: sessions, transports, the rollback driver | MIT |
| [rbengine](https://github.com/RetroPortingToolKit/rbengine) | Online play: the rollback snapshots | MIT |
| [libsecp256k1](https://github.com/bitcoin-core/secp256k1) | Online play: the open game list's keys and signatures | MIT |

[Dolphin](https://dolphin-emu.org) (GPL) was the reference the port was compared with during development.
None of its code is in the port.
