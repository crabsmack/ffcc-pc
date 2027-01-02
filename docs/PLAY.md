# Playing

The [README](../README.md#download-and-play) says how to install and start the game. This guide is for the downloads; what is
different when you [build it yourself](#building-it-yourself) is at the end.

## Your files

Everything the game writes goes to `user/` beside the game. If that folder can't be written to, it is
`%LOCALAPPDATA%\ffcc-pc` on Windows and `~/.local/share/ffcc-pc` on Linux. The launcher's Play page opens the folder.
Back it up to keep your saves.

| Path | What |
|---|---|
| `USA/Card A/` | **your save**, for single player and for online games you host |
| `settings.ini`, `input.json` | the options, and the buttons and keys |
| `screenshots/` | screenshots and photo mode's pictures |
| `textures/GCCE01/` | texture packs |
| `mods/` | mods ([MODDING.md](MODDING.md)) |
| `logs/` | each run's log, and crash reports |

**A save from Dolphin or a GameCube:** on the Play page, beside **Your save**, press **Import...**, then the save's `.gci` file or a whole memory
card image (`.raw`). Only a save from the USA release works.

**On Android** the files are in the app's own folder, which most file managers can't open. On the start screen, **Import** takes a save
from Dolphin or the PC (`.gci` or `.raw`), **Export** puts a copy of yours where you choose, and **Share the log** is for reporting a problem.
Removing the app removes your save: export it first.

**To quit,** press Esc, or hold the right stick's click, and choose Quit game at the bottom of the list, or close the
window. A save being written is finished first. Killing the process can lose the last save. The host leaving an online game ends it for everyone.

## Options

The launcher's Options and GBA screens pages have them, each with a line on what it does. The name in brackets is the one in
`settings.ini`, and for `--option NAME=VALUE` on the command line; the launcher shows a value's `_` as a space. Options that change the controls or the gameplay are off until you turn them on, except
GBA fast boot, which only shortens the GBAs' start.

| Option | Values | What it does |
|---|---|---|
| Widescreen (`widescreen`) | `off`, `16:9`, `21:9`, `auto` | shows more of the scene to the sides (`auto`: the window's shape); off is the original 4:3 |
| Frame rate (`frame_rate`) | `off`, `60`, `120`, `auto`, `display` | draws frames in between the game's 30 a second. `auto` picks 60, 90 or 120 to suit the display. On a G-Sync or FreeSync screen choose `120`; on a 144 or 165 Hz screen without either, choose `60` if motion looks uneven. It adds about 33 ms of input delay. `display` is experimental |
| Resolution (`resolution`) | `window`, `1x` to `4x` | the picture's own resolution: the window's, or a multiple of the console's |
| MSAA (`msaa`) | `off`, `4x` | smoother edges |
| Anisotropy (`anisotropy`) | `off`, `4x`, `16x` | sharper floors and paths into the distance |
| Draw distance (`draw_distance`) | `off`, `far` | keeps distant monsters drawn instead of fading them out |
| Shadow resolution (`shadow_resolution`) | `game`, `auto`, `2x`, `4x`, `8x` | smoother shadow edges |
| Lighting (`lighting`) | `vertex` (shown as original), `pixel` (per pixel) | `pixel`: torches, lamps and spells light the scene more smoothly (experimental) |
| Resampler (`resampler`) | `bilinear` (shown as simple), `area` (smooth) | how a picture larger than the window is scaled down |
| Lens flare (`lens_flare`) | `off`, `occluded` (shown as on) | lens flares hidden behind scenery, as on the console |
| Movie filter (`movie_filter`) | `game`, `smooth` | the opening movie's scaling |
| FXAA (`fxaa`), Sharpen (`sharpen`), Color space (`color_space`), Gamma (`gamma`), CRT (`crt`) | see the launcher | effects on the finished picture, all off by default |
| Graphics warm-up (`pipeline_warmup`) | `off`, `on` | compiles the shaders it knows before the game starts, so nothing pops in |
| Texture pack (`texture_pack`), Texture dump (`texture_dump`) | `off`, `on` | texture packs (below) |
| HUD placement (`hud_placement`) | `edges`, `16:9` | where the status blocks sit on ultrawide screens |
| Button prompts (`button_prompts`) | `auto`, `gamecube`, `xbox`, `playstation`, `switch`, `keyboard` | the buttons the game's texts show: yours, controller or keyboard, or always one kind. Use `gamecube` with a texture pack that has its own buttons |
| GBA screens (`gba_screens`) | `panels`, `full`, `corner` | multiplayer: how your GBA is drawn over the game: only its map and windows, the whole screen, or the whole screen in the window's corner |
| GBA maps (`gba_maps`) | `shared`, `each` | several players on one PC: one map with what everyone's GBA shows, or a screen each |
| GBA online (`gba_online`) | `own`, `shared`, `all` | online: only your own GBA, one shared map, or everyone's |
| GBA map place (`gba_map_place`) | `bottom`, `top` | where the shared map sits, in the middle of the picture |
| GBA own place (`gba_own_place`) | `bottom`, `top`, `side` | online: where your own GBA screen sits (`side`: by your hearts) |
| Start without everyone (`party_start`) | `hold`, `press` | multiplayer, choosing characters: `hold` asks you to hold Start while somebody hasn't chosen yet. `press`: as in the original, one press starts without them |
| GBA menu close (`gba_menu_close`) | `map`, `stay` | `map`: the menu button opens your menu straight away, and closing it goes back to the map. `stay`: as in the original, your GBA stays on the section you closed, and B there opens the menu |
| GBA stats (`gba_stats`) | `hidden`, `shown` | the strength, defence and magic panel beside the map and menus. Hidden, it still shows on the Equip screen |
| GBA bonus (`gba_bonus`), GBA bonus font (`gba_bonus_font`) | `hearts`, `map`, `below` | where each player's bonus condition is written, and its lettering. `hearts`: by their hearts, online the other players' too. `map`, `below`: only on or under their own map |
| GBA map name (`gba_map_label`) | `on`, `off` | names what your map shows. In a dungeon the game gives each player something else: the map, the monsters, the treasure or data on the last enemy hit |
| Overlay scale (`overlay_scale`) | `auto`, `0.75`, `1.5`, `2` | the size of the maps, the GBA screens and the radar |
| TV radar (`tv_radar`) | `off`, `faithful` (shown as original), `all_in_one` | the GBA's radar in single player. `all_in_one` shows every monster and chest in range, more than the original did |
| Bonus condition (`bonus_condition`) | `shown`, `hidden` | single player: what earns bonus points in this dungeon, by your hearts |
| Volume (`volume`) | `100` to `0` | how loud the game is, from the title screen on, on top of the game's own sound settings |
| Menu view (`menu_view`) | `native`, `large`, `off` | online: your menus (items, shops, the smithy) over the whole window, as an enlarged GBA screen, or on the GBA screen as it is. Several players on one PC use their GBAs' menus |
| HUD (`hud`) | `off`, `native` | multiplayer: each player's map, commands and status drawn in the window instead of the GBA screens (experimental) |
| Message windows (`mes_windows`) | `all`, `own` | online: `all` shows every player's message windows, `own` yours larger and the others' as small boxes |
| Screenshot (`screenshot_key`), Photo mode (`photo_mode`), Options menu (`options_menu`) | keys | below |
| NPC talk (`npc_talk`) | `off`, `concurrent` | several players can talk to the same merchant, smith or simple town character at once (experimental) |
| Max players (`max_players`), Player HP scaling (`player_hp_scaling`), Party circle (`party_circle`) | see the launcher | 5-8 players (experimental) |
| Mog path (`mog_path`) | `game`, `remembered` | single player: with `remembered`, when Mog falls far behind he walks the way you went, instead of heading straight for you as in the original (experimental) |
| Mog in multiplayer (`mog_multiplayer`), Mog spell counters (`mog_spell_counters`) | see the launcher | Mog in multiplayer (experimental) |
| Split camera (`split_camera`) | `off`, `on` | online, in towns: your picture follows your own character (experimental) |
| Town split (`town_split`) | `off`, `on` | multiplayer: players may walk apart in towns (experimental) |
| GBA fast boot (`gba_fast_boot`) | `on`, `off` | multiplayer: the GBAs start without the console's 15-second transfer |

Online, the host's gameplay options apply to everyone; picture, HUD and key options stay each player's own.

## Keys

- **Full screen:** F11, and again for the window. The window comes back as you left it: its size, its place (on Windows), maximized or full screen.
- **Options during the game:** Esc, or hold the right stick's click. Open a section with Enter, A or a click. Offline the game pauses; online it goes on. Rows marked "next start" change
  when you start the game again. Single buttons are changed in the launcher.
  On Android it is the Options button, or Back.
- **Screenshot:** F12.
- **Photo mode:** F8 stops the game on the current picture and gives you a free camera; a panel lists the
  controls, and F8 or Esc goes back to the game. Not online.

The game's own controls are in the [README](../README.md#controls); Back, or M, shows and hides the map.

**To change buttons and keys,** open the launcher's Controls page: click an action under the picture of the controller, then press
the button it should have. "Add a button" keeps the one it has too. Each place in the command list (Command 1 to 8) can have a button, a stick click or a stick direction
of its own, which uses it at once.

## Multiplayer and the GBA screens

For several players on one PC, connect a controller for each and start the game from the launcher's Play page: each player gets a GBA. **Players**
there follows the controllers connected until you choose a number yourself (or start with `ffcc-pc.exe --players 2`). As on the console, the GBAs are then the controllers, and each is
driven by its player's own controller. By default one shared map shows what every player's GBA would, a player's menus open
in their corner, and their bonus condition is written beside their hearts. Online you see only your own map, and your menus
use the whole window without pausing anyone. The `gba_` options above change all of this.

The [README](../README.md#controls) has the GBA's buttons on a controller and on player 1's keys. Player 2 can use the keypad: 8, 4, 5
and 6 to move, 0 for A, . for B, + for Select, Enter for Start, 7 and 9 for L and R.

The launcher works by controller too: the D-pad or left stick moves, A chooses, B goes back, and the shoulder buttons change the page.

Controllers go to players in the order they are found, and an unplugged one's player waits for it.

**GBA sound.** The GBA program's sound driver is in the GBA's BIOS. Without a BIOS dump of your own the GBAs are silent, and everything
else is the same. For now only a [build of your own](#building-it-yourself) finds the dump by itself; for the downloads, set the
environment variable `FFCC_GBA_BIOS` to its path.

**5-8 players** (experimental): set Max players (`max_players`) to 8. Player N plays the caravan's N-th character, so the save needs that many.

## Online

Two to four players, each with their own disc image. When a new version is out, the launcher shows an **Update** button: it downloads the version from GitHub, checks it,
and opens again on it. Your saves, settings, mods and disc stay as they are, and if anything goes wrong the old version comes back. Nothing is installed
until you press it. The launcher asks GitHub when it starts and every hour it stays open, unless you turn off "Check for new versions" on the Options page. A copy installed by
RecompLauncher is updated there. Different versions can play together unless a release says otherwise; the launcher tells you when they can't.

1. The host opens the launcher's Online page, chooses the save file, presses Host and gets a code to send to the others. Up to four can play; the host starts
   with whoever is in.
2. The others choose Join a game, paste the code and press Join!

The game runs in the host's save, and the host's caravan carries on from there afterwards. The file is loaded in the game's own menu, so load the one
chosen in the launcher. Before joining, a guest chooses whom to play as:

- **A character from the host's save**: the guest's own save isn't changed.
- **My own character**: one of the guest's own characters visits the host's village and comes home with the artifacts, items,
  equipment and gil it had when the host last saved in the game. Ask the host to save before you stop.

**Lobbies** let players find each other without a code. "Show this game as a lobby" is ticked by default: give the lobby a
name, and a password if only friends should get in. Others find it on the Play page and under Join a game. Games being played and games on another
version are grey; click a version to open its download page. The list has no server of its own: it goes through public message relays
(Nostr), which the launcher contacts when you host with the lobby ticked and to show the list. A listing holds the game's name,
version, players, their characters' portrait numbers and gameplay settings, no address. Whoever joins learns the host's internet
address, and the host theirs, as with a code.

When a player drops out, the game goes on for everyone else after a short pause: their character follows player 1, and player 1's L and R
together press A for them. To bring them back, save and host again. When the host leaves, the session ends.

On Android an online game goes on while you are in another app or the screen is off; a game of your own waits for you. At your first online game Android asks
whether the app may show a notice while it does; the game goes on either way.

The launcher asks the host's router to open the port and says whether it worked. If it didn't, the two PCs can
often still reach each other directly (STUN and hole punching). From the lobby list that happens by itself. With a code, the guest's launcher
shows a reply code after a few seconds: send it to the host, who pastes it under "A player can't reach you?" on the Online page. If
that fails too, forward UDP port 7000 on the router to the host's PC, or have everyone join one VPN.

## Texture packs

Packs in Dolphin's format work as they are. For more than one, give each its own folder in `user/textures/` and pick one with the option Texture pack (`texture_pack`). For a single pack: put the `tex1_...` PNG or DDS files in `user/textures/GCCE01/`, in any
sub-folders. The option Texture dump (`texture_dump`) writes each texture the game draws to `user/texture_dumps/`, under the name its
replacement needs. The game draws each paletted texture (the logo, menu text) as two halves, so those need both
halves replaced.

## Reporting a problem

Press "Report a problem" on the launcher's Play page. It saves the logs as a zip and opens a new issue here: drag the zip into it, and
say what you were doing and where. Issues are public. The launcher takes folder names, user names and network addresses out of
the zip first. Never attach a save, a disc image or anything taken from the disc.

## Building it yourself

`python -I tools/port/play.py` builds the port if anything changed and starts the game, without the launcher. `--help` lists every
flag.

- **Files:** what it keeps is in `artifacts/play/` (online: `artifacts/play-online/`). Your saves are the memory card
  `user/MemoryCardA.USA.raw`; `backups/` has the last 10 versions of it. `--card FILE.raw` starts from a copy of a card image.
  Mods go in `mods/`, and each launch's log, status and crash report are in `sessions/<time>/`.
- **Options:** `--options` prints every option with its value, and `--option NAME=VALUE` sets one for a launch.
  `npc_talk`, `mog_multiplayer` and 5-8 players change the game's scripts, so the first time a mod is built from your disc: seconds
  for `npc_talk`, about four minutes for the others. Online, every player needs the same gameplay options.
- **Window:** `--window 1920x1080` or `--fullscreen`.
- **Controls:** the bindings are in `user/input.json`.
- **Players:** `--players 2` (to 4) for several players on one PC.
- **GBA sound:** put your BIOS dump at `artifacts/bios/gba_bios.bin` (its SHA-1 is in `config/pins.toml`). `--gba-volume PCT`,
  `--gba-mute 2` and `--no-gba-sound` adjust it.
- **Online:** every player builds the same commit. `--input-delay` (2 by default) trades input delay for fewer corrections.

  ```sh
  # two players: the host, then the other player
  python -I tools/port/play.py --netplay lan --seat 0 --seats 2
  python -I tools/port/play.py --netplay lan --seat 1 --seats 2 --peer HOST:7000
  # four players: the host, then player 3
  python -I tools/port/play.py --netplay hub --seat 0 --seats 4
  python -I tools/port/play.py --netplay hub --seat 2 --seats 4 --peer HOST:7000
  ```

- **A problem:** attach `stdout.log`, `status.json` and any `crash.json` from that launch's `sessions/` folder to an issue. They can
  hold your folder names and players' network addresses, so read them first. If the game freezes, start it again with
  `--watchdog 10` and repeat what you did: the log then ends with where it was stuck.
