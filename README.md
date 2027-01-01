# ffcc-pc

**Final Fantasy Crystal Chronicles** (GameCube, 2004) as a native game for Windows, Linux and Android. Play alone, with friends on one PC, or online,
with no Game Boy Advances or link cables: each player's map and menus are drawn in the game's window.

**Thank you to [FFCC-Decomp](https://github.com/zcanann/FFCC-Decomp).** This port is built on the decompilation of the game by
[zcanann](https://github.com/zcanann) and its contributors, who turned the original back into readable source code. Without
their hard work, none of this would be possible.

**[Download the latest release](https://github.com/crabsmack/ffcc-pc/releases)** for Windows, Linux or Android.

**You need your own copy of the game.** The port runs only from a dump of the USA disc (`GCCE01`, 1,459,978,240 bytes,
SHA-1 `3aced85176e0d3299fc86e06fece2fc25996e914`) and refuses any other image. Neither the downloads nor this repository
hold the disc's files.

![Two players fight the Giant Crab, with one shared map at the bottom](docs/media/crab-fight.jpg)

| ![The caravan on the world map](docs/media/world-map.jpg) | ![Choosing the party in the village](docs/media/choosing-the-party.jpg) |
|---|---|

## What it does

- **Single player and local multiplayer**, 1-4 players. The GBA side (commands, menus, radar, maps) runs
  inside the port, with one shared map or a screen for each player.
- **Online play** for 2-4 players, with rollback. Join with a code, or show your game as a lobby for anyone to find, with a
  password if you like. If a guest drops out, the others play on.
- **The picture:** widescreen and ultrawide, any resolution, MSAA, anisotropic filtering, longer draw distance,
  sharper shadows, CRT and other post effects, texture packs. Each is an option.
- **Frame rate:** 60, 90 or 120 frames a second to suit your display, with the game's logic at its own speed.
  Or the original 30.
- **Conveniences:** a button for each battle command, photo mode, screenshots, saves imported from Dolphin, and
  [RetroAchievements](https://retroachievements.org) in casual mode.

## Online

![The launcher's Online page, with a list of lobbies to join](docs/media/lobbies.png)

One player hosts on the launcher's Online page; the others join from the list of lobbies or with the host's code. Everyone
needs their own disc image, and brings a character of their own or plays one from the host's save. The launcher asks the
host's router to open the port. If the router doesn't, the two PCs still
try to reach each other directly (STUN and hole punching), which works with many home routers. If that fails too, forward UDP port
7000 to the host's PC, or have everyone join one VPN.

Different releases can play together unless a release says otherwise, and the launcher tells you when they can't.

## Download and play

1. Get the newest version from the [releases page](https://github.com/crabsmack/ffcc-pc/releases): `ffcc-pc-windows.zip` or
   `ffcc-pc-linux.tar.gz`.
2. Unpack it anywhere you can write to and start `ffcc-pc.exe` (on Linux, `./ffcc-pc`).
3. Choose your disc image. The first start checks it and completes the game's files from it.
4. In the launcher, press **Start game**. For more players on one PC, check the number under **Players** on the Play page first,
   and connect a controller for each.

The launcher also has pages for the options, the GBA screens, the controls and online play, and can import your save
from Dolphin.

You need a GPU with Direct3D 12 or Vulkan (on Linux, Vulkan), a CPU with FMA3 (Intel Haswell, AMD Piledriver or later),
and Windows 10 or 11 (x64) or a 64-bit Linux with glibc 2.39 or later (Ubuntu 24.04, Debian 13, Fedora 40 or newer).

### On Android

You need Android 10 or later on a 64-bit ARM phone or tablet with Vulkan.

1. Copy your disc image to the phone. Here a compressed one (`.rvz`, `.gcz`, `.wia`, `.ciso`) works too, if the disc in it is an exact copy.
2. Open `ffcc-pc-android.apk` from the [releases page](https://github.com/crabsmack/ffcc-pc/releases). Android asks once whether your
   browser may install apps.
3. Start the app and choose the disc image. It is checked once.

Play with the buttons on the screen, or with a controller, which hides them. The launcher is the same as on a PC: single player, several
players with controllers, online games with Windows, Linux and Android, and achievements. Texture packs, mods and photo mode are only on Windows and Linux.

[docs/PLAY.md](docs/PLAY.md) covers the options, the GBA keys, online play, texture packs, your saves, and how to report
a problem.

### Controls

In single player the game reads the GameCube's buttons; in multiplayer, locally or online, each player's GBA is their
controller. These are the defaults:

| Controller (Xbox layout) | Keyboard | Single player (GameCube) | Multiplayer (GBA) |
|---|---|---|---|
| left stick | W A S D | Control stick | D-pad |
| D-pad | arrow keys | D-pad | D-pad |
| right stick | I J K L | C-stick | |
| A | Space | A | A |
| B | Left Shift | B | B |
| X | F | X | B |
| Y | R or C | Y (menu) | Select (menu) |
| LB / RB, or LT / RT | Q / E | L / R | L / R |
| Start | Enter | START | Start |

Back, or M, shows and hides the map; Esc opens the options; F8 is photo mode, F12 takes a screenshot, F11 switches full screen.
The launcher's Controls page changes the buttons and keys.

## ⚠️ Experimental features

**These are still in development and may not work properly yet.** They are off by default.

- **5-8 players**, on one PC or online. Optionally, monsters' health keeps rising with the party past four players, and
  the chalice's circle and the camera's view widen to fit everyone. **Not yet online tested!**
- **Mog in multiplayer:** he joins a party of 2-4, carries the chalice when asked, and casts spells.
- **Mog finding his way:** in single player, when he falls far behind he walks the way you went.
- **Split camera:** online, in towns, your picture follows your own character.
- **Walking apart in towns:** players no longer have to stay on one screen together.
- **Talking at the same time:** several players can talk to the same merchant, smith or simple town character at once.
- **Per-pixel lighting:** torches, lamps and spells light their surroundings more smoothly than on the console.
- **Uncapped frame rate:** as many frames a second as your display can show, past 120.
- **Mods:** the game changes only when you add one, and online everyone needs the same ones.
  [docs/MODDING.md](docs/MODDING.md) has a first mod to follow. A mod can
  - replace or add any file on the disc: models, music, maps;
  - change the game's tables (characters, monsters, items, text) and its scripts, edited as text;
  - run native code of its own, through a small C interface.

## Build from source

On Windows you need:

- Visual Studio 2022 or its Build Tools, with "Desktop development with C++" (the MSVC toolset and a Windows SDK);
- [Python](https://www.python.org) 3.13 or later, and [Git](https://git-scm.com);
- about 5 GB of free disk space, and your disc image.

```sh
git clone https://github.com/crabsmack/ffcc-pc
cd ffcc-pc
python -I tools/port/play.py --disc "PATH/TO/your USA disc.iso"
```

The first run downloads its own compiler and libraries (each checked against a pinned hash), builds everything under
`artifacts/`, and starts the game without the launcher. Expect 5 to 20 minutes. Later runs start in seconds and remember the
disc:

```sh
python -I tools/port/play.py                          # single player
python -I tools/port/play.py --players 2              # local multiplayer, a controller each
python -I tools/port/play.py --options                # every option and its value
python -I tools/port/play.py --option widescreen=16:9 --option frame_rate=60
```

The Linux version is built from Windows, in WSL: `python -I tools/linux/env.py` sets up a distribution of its own once, then
`python -I tools/linux/build.py` builds it.

The Android app is built on Windows too. Besides the above it needs the Android SDK with NDK 28.2.13676358 (`ANDROID_HOME`), a JDK 17 or
later (`ANDROID_JDK`), Gradle, and Rust 1.99.1 with the target `aarch64-linux-android`. The first time:

```sh
python -I tools/android/build.py --app --fetch --online
```

It puts a test app, signed with your debug key, at `artifacts/android/port/<name>/app/ffcc-dev.apk`. That file holds bytes of your disc: keep it to
yourself.

## How it is put together

- `game/`: the decompiled game, with the port's changes behind `TARGET_PC`;
- `port/`: the port's own code (runtime, options, GBA, online play, mods);
- `tools/`: the build, `play.py` and the mod tools;
- `config/pins.toml`: every downloaded input, by version and hash.

This repository is exported from a private working repository, so each update arrives as one commit. Some comments still
hold that repository's short task labels (`P5`, `R6`, `W14`), or name test tools, scenarios and "design notes" that stay
there.

Issues and pull requests are welcome here. Before you open a pull request, please run
`python -I tools/datascan.py`, which checks that a change holds no game data (set `FFCC_ISO` to your disc image first).

## Licence and credits

The port's own code is [MIT](LICENSE). The decompiled code is CC0 (except the libraries in `game/gba/lib/`), by the
[FFCC-Decomp](https://github.com/zcanann/FFCC-Decomp) contributors. [NOTICE.md](NOTICE.md) lists everything else the port is
built on. Not affiliated with Square Enix or Nintendo.
