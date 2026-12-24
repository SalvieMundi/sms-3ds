# Super Mario Sunshine – New Nintendo 3DS port (alpha)

A native port of Super Mario Sunshine (GMSE01, NTSC-U) to the New Nintendo 3DS. The decompiled
game code is compiled for the 3DS's ARM CPU, its GameCube graphics (GX) are translated to the
3DS's PICA200 GPU, and its sound plays on the 3DS's DSP. No game data, art or music is included:
the port reads everything from **your own disc image** on the SD card.

## Status: 0.2.0-alpha

An alpha: the whole game plays, but it is still being sped up and fixed. Please report what you
find in the issue tracker.

What works:

- The game, from the opening to the final Bowser fight, on a New 3DS, New 3DS XL or New 2DS XL.
- Music and sound on the DSP; the movies, at their full 30 frames a second.
- Saves, as memory card files on the SD card (`SD:/sms/card-a/`).
- The bottom screen: the HUD (health, water, coins, Shines) and a map of the stage that follows
  Mario, with goop, moving platforms and collectables; tap FLUDD's tank to switch nozzles. It can
  be turned off (`touch_screen`), and the HUD then goes back to the top screen.
- A settings panel on the file select's bottom screen for the controls (gyroscope, inverting, the
  sticks' sensitivity and dead zones) and the touch screen.
- Widescreen on the top screen, gyroscope aiming, and stereoscopic 3D (experimental).
- Launching from the Homebrew Launcher, or from the HOME Menu once the CIA is installed.

### Speed

Measured on a New 3DS: the same unattended tour of nine stages (a stage's loading, its opening
and 15 seconds of play each, all counted) in this version and in v0.1.3-beta, the last release of
the port this one continues. Frames a second over the whole stage (the game's own cap is 30), and
in brackets the slowest few-second stretch.

With matched settings, each version drawing everything (v0.1.3-beta's `lite` detail cuts off and
its `heat_haze` on, this version's own lossy settings off; both keep the compressed textures, the
Shine shadow's single shell and the sound updated every other frame):

| Stage | v0.1.3-beta | 0.2.0-alpha |
|---|---|---|
| Bianco Hills | 21.0 fps (9 lowest) | 21.8 fps (9 lowest) |
| Ricco Harbor | 22.0 fps (14 lowest) | 23.8 fps (16 lowest) |
| Gelato Beach | 23.1 fps (18 lowest) | 23.6 fps (18 lowest) |
| Pinna Park | 20.8 fps (1 lowest7) | 20.4 fps (15 lowest) |
| Sirena Beach | 24.9 fps (22 lowest) | 26.7 fps (19 lowest) |
| Noki Bay | 21.7 fps (14 lowest) | 27.3 fps (16 lowest) |
| Pianta Village | 15.4 fps (12 lowest) | 21.5 fps (15 lowest) |
| Bowser's fight | 10.5 fps (8 lowest) | 25.7 fps (18 lowest) |
| Delfino Plaza | 16.8 fps (10 lowest) | 23.6 fps (14 lowest) |

v0.1.3-beta's heat haze only copied the screen and never drew the distortion, so its numbers
leave out work this version does in every stage but Pianta Village at night.

With each version's own release settings (v0.1.3-beta's `lite = plus` and no heat haze, which
show as visual glitches; this version's lossy defaults, listed in `docs/LOSSY.md`, chosen to go
unnoticed), this version runs Bianco 22.7, Ricco 24.7, Gelato 24.1, Pinna 20.7, Sirena 27.3,
Noki 27.4, Pianta 23.7, Bowser 26.3 and Plaza 24.0 frames a second. The opening movie decodes at
30 frames a second, against 9 to 13 in v0.1.3-beta.

### Fixed since v0.1.3-beta

Among them (the issue tracker has the rest):

- The final Bowser fight ran at about 10 frames a second; it now runs at about 26.
- Out of memory entering the Sand Bird stage after a long session (#222), memory lost for the
  rest of a session after some stage changes (#78, #228), and a crash entering Delfino Plaza from
  the title screen (#204).
- A possible GPU freeze and garbage textures near the warp gates (#158).
- Regular hitches of 60 to 80 ms in busy stages (#170, #248), and textures switching version in
  the first frames of play (#161).
- Drawing errors: Pianta NPCs with neon skin (#193), inverted palm shadows at Gelato Beach
  (#117), the Plaza statue drawn black after a Shine (#179), a white ocean behind the file select
  (#176), Hotel Delfino's Boos drawn white (#238), the warp gates' ripple (#138) and the heat haze
  showing the wrong part of the screen (#225).
- Bowser Jr. and Peach dropping from high above at the final stage's start (#113), and a blowing
  noise after NPC conversations (#216).

Known issues:

- Most stages run in the low-to-mid 20s of frames a second, Pinna Park and Bianco Hills about 20,
  below the game's 30.
- Stereoscopic 3D is slower, and leaves out the effects that paste a copy of the screen.
- The Old 3DS is not supported: it is too slow.

## Installing

You need:

- A New 3DS, New 3DS XL or New 2DS XL with custom firmware (Luma3DS).
- Your own Super Mario Sunshine disc image: USA (GMSE01), a plain 1.4 GB `.iso`.
- For sound, the DSP firmware dump `SD:/3ds/dspfirm.cdc` (run DSP1 once if you never have).

Each release has four downloads:

| Download | What it is |
|---|---|
| **Plain 3DS app** (`sms3ds.3dsx`) | The game alone, for the Homebrew Launcher. |
| **Windows Setup** (`SMS-3DS-Setup-<version>-Windows.zip`) | The setup app, which puts everything on the SD card for you, the CIA for the HOME Menu included. |
| **macOS Setup** (`SMS-3DS-Setup-<version>-macOS.zip`) | The same, for macOS 11 or later. |
| **Linux Setup** (`SMS-3DS-Setup-<version>-Linux.zip`) | The same, for Linux. |

### The easy way: the setup app

Unzip your system's Setup download and open its launcher: `SMS-3DS Setup.bat` (Windows),
`SMS-3DS Setup.command` (macOS) or `SMS-3DS Setup.sh` (Linux). It needs Python 3.8 or newer
(https://www.python.org/downloads/; on Linux also `python3-tk`, as `sudo apt install python3-tk`).
The first time on macOS, the launcher is refused as from an unidentified developer: right-click it,
choose Open, then Open. Everything else in the zip is in its `app/` folder, which you never need to
open. The setup app asks:

1. for your disc image, once (it remembers it);
2. where your SD card is: in a card reader on your computer, or in the 3DS over Wi-Fi, with an FTP
   app such as ftpd running on the console (the 1.4 GB disc image takes a while that way);
3. how you want to start the game: from the Homebrew Launcher (a `.3dsx`) or from the HOME Menu (a
   `.cia`, made with your own disc's icon, banner and sound).

It then puts on the card whatever is missing: the disc image, the texture pack and the bottom
screen's maps (both made on your computer in seconds), the settings and the game. For the HOME
Menu, install the CIA it put in `SD:/cias/` with FBI (SD → cias → sms3ds.cia → Install CIA).
Please don't share that CIA: it carries art and music from your disc.

### By hand: the plain 3DS app

Copy these to the SD card:

```
SD:/sms/GMSE01.iso            your disc image
SD:/3ds/sms3ds/sms3ds.3dsx    the Plain 3DS app download
```

Then start the game from the Homebrew Launcher. It writes its default settings to
`SD:/sms/settings.txt` at its first start; they can also be changed on the file select screen.

### The first start

The first start prepares whatever the setup app didn't, from your disc image, once each, with a
screen showing the progress:

- the texture pack, `SD:/sms/etc1/etc1.pak` (about 70 seconds);
- the bottom screen's maps, `SD:/sms/maps/maps.pak` (about 5 minutes).

With the setup app both are already there, unless your computer refused to run its tools (Windows'
Smart App Control can block them); the game then makes them itself. Later starts go straight to the
game, unless a file is deleted or a new version of the port needs a newer one. If the disc image is
missing or isn't the USA release, the game says so and exits.

The HOME Menu's CIA is made only by the setup app: no `.cia` is published, because its icon (the
Shine Sprite), banner (the title logo) and banner sound (the first seconds of the title theme) come
from your own disc.

## Controls

| 3DS | Game |
|---|---|
| Circle Pad | Control stick |
| C-Stick (New 3DS) | C-stick (camera) |
| A, B, X, Y | A, B, X, Y |
| L, R | L and R, pressed all the way |
| ZL | L (crouch, ground pound) |
| SELECT | Z |
| ZR | R pressed part of the way: FLUDD sprays while Mario moves (or R's opposite: `zr_press`) |
| D-pad, START | D-pad, START |
| Touch FLUDD's tank (bottom screen) | X: switch nozzles (`touch_fludd`) |
| Drag the map (bottom screen) | Look around the stage's map |
| Touch "Skip" (bottom screen, during a movie) | A: skip the movie |
| Gyroscope | Aims in first person and with R held (`gyro`) |
| START + SELECT | Quit |

## Settings

`SD:/sms/settings.txt` is read at start, and each setting there has a comment saying what it does.
The controls' settings (the gyroscope, inverting, the sticks' sensitivity and dead zones) can also be
set in the game: on the file select screen, the bottom screen shows them, worked by touch, and its
SAVE button puts them in use and writes them to `settings.txt` (with the HUD on the bottom screen,
the default). The ones a player may want:

- `audio_thread = core2`: JAudio on its own core (the zip's `settings.txt` sets it).
- `texture_16bit`: `cmpr` (the default) keeps every texture's colours exact but the compressed
  (CMPR) ones', whose in-between colours are off by at most 4 of 255; `off` makes those exact too
  (about 2.4 MB more memory in Delfino Plaza); `on` stores every texture in 16 bits (v0.1.3-beta's:
  less memory, banding in smooth colours).
- `texture_rgb5a3`: `rgba4` (the default) stores RGB5A3 textures that mix opaque and see-through
  texels in 16 bits instead of 32: half their memory, the see-through texels exact, the opaque ones
  with 16 shades a channel instead of 32. `exact` keeps them in 32 bits.
- `texture_4bit`: `on` (the default) stores grey textures in 4-bit steps (the game's I4 data and
  the like) in 4 bits a texel in main memory, exact, half the memory; a copy in the GPU's own memory
  is 8 bits a texel, as a New 3DS's GPU breaks down reading 4-bit ones there. `off` stores them in 8
  bits everywhere: as fast, more of the GPU's memory and main memory used.
- `game_memory`: `reduced` (the default) gives the game 21 MB of main memory instead of the
  GameCube's 24: its fixed 5 MB heap is 2 MB, measured in play to use about 0.7 MB, and the 3 MB
  saved go to the 3DS's own heap, which was running out in long sessions. `full` gives back the
  GameCube's 24 MB, should a stage ever run short.
- `aspect`: the picture on the top screen: `stretch` stretches the GameCube's 4:3
  over the screen's 5:3, `4:3` shows it unstretched with black bars at the sides, and `wide`
  widens the 3D view to fill the screen unstretched (the default; the HUD stays stretched).
- `movie_aspect`: the movies' shape: `stretch` (the default) fills the whole screen, cropping the
  bars baked into a 4:3 movie, `wide` shows every movie at the widescreen movies' 1.87:1, `4:3`
  every movie at 4:3, and `original` shows each at its own file's shape (some are 4:3, most 1.87:1).
- `etc1_textures`: `on` (the default) or `off`: the game's compressed textures stay compressed on
  the 3DS (a quarter of the memory, faster drawing), read from `SD:/sms/etc1/etc1.pak`, which the
  first start makes from your disc. A lossy default: docs/LOSSY.md says what it changes.
- `pack_textures`: `on` (the default), `off` or `check`: textures are taken ready-made from the
  texture pack, each disc file's read while it loads, instead of converted when first drawn: shorter
  stage starts, and less work for the renderer. The texels are the same either way; `off` converts
  them as the game runs, and `check` does both and logs any texture that differs (for testing).
- `render_size`: the pixels the game draws, `400x240` by default (1:1 with the screen), at most
  `512x256`; fewer is less GPU work but less detail.
- `r_press`: `hard` or `soft`, R's press.
- `zr_press`: `soft` (ZR is always the soft press) or `opposite` (ZR is whichever press R isn't).
- `stick_deadzone`, `cstick_deadzone`: how far the Circle Pad and the C-stick must move before
  they count (15 of about 156 each); raise them if Mario drifts or the camera creeps.
- `stick_sensitivity`, `cstick_sensitivity`: how sensitive the Circle Pad and the C-stick are, 0 to
  100 (default 50 for the Circle Pad, 70 for the C-stick). Higher: a small push counts for more
  (100: any push is a full one). Lower: more travel before Mario runs (0: only a full push counts).
  70 is how the port answered before.
- `invert_camera`: `horizontal` (the default, as the GameCube game), `off`, `vertical` or `both`:
  inverts the camera (C-stick). `off` is right turns right and up looks up.
- `invert_aim`: `vertical` (the default, as the GameCube game), `off`, `horizontal` or `both`:
  inverts aiming (the Circle Pad with R held and the spray nozzle on, in first person and on Pinna
  Park's coaster). `off` is right aims right and up aims up.
- `stage_warmup`: `on` (the default) or `off`: a stage's first frames, slow while everything in view
  is seen for the first time, are not shown (the screen keeps the loading cover) and its sound waits,
  so it starts smoothly. The start of its opening fade or wipe is cut by as much. Its first two frames
  draw the whole stage, not only what is in view, so what the camera turns to later (an opening
  flyover, say) has been seen already and hitches less.
- `touch_fludd`: `on` (the default) or `off`: tapping FLUDD's tank on the bottom screen switches
  nozzles, as X does (with the HUD on the bottom screen).
- `touch_screen`: `on` (the default) or `off`: off leaves the bottom screen dark in the stages, with
  its backlight off: no map, no HUD there (it is drawn on the top screen, as on the GameCube) and no
  touch, for a little speed. The title and the file select keep the bottom screen, so the settings
  panel can turn it back on. Also in the panel, as Touch Screen.
- `health_meter`: `always` (the default) or `hurt`: the health meter stays in its corner the whole
  time, or shows only while Mario is hurt, as on the GameCube (with the HUD on the bottom screen).
- `gyro`: `on` (the default) or `off`: aiming with the gyroscope in first person and with R held,
  turning the console turns the aim.
- `gyro_sensitivity_h`, `gyro_sensitivity_v`: how far the aim turns for each degree the console
  turns, side to side (0.7 by default) and up and down (0.67); 1.0 is one to one.
- `gyro_deadzone`: turns slower than this, in degrees a second (1.0 by default), count as the
  console held still; raise it if the aim creeps, lower it for finer aiming.
- `stereo`: `on` (the default) or `off`: stereoscopic 3D with the 3D slider (experimental). Each
  frame is drawn twice, so 3D runs slower, and effects that paste a copy of the screen (the heat
  haze, the distance blur) are left out while the slider is up.
- `debug_input = on`: the port's debug and test controls (the touch screen, buttons held at
  launch). Off by default.

## Building from source

The build runs on macOS or Linux. It needs:

- devkitPro with the `3ds-dev` group (devkitARM, libctru, citro3d, picasso, 3dsxtool):
  https://devkitpro.org/wiki/Getting_Started, then `sudo dkp-pacman -S 3ds-dev`.
- git, make, patch and Python 3.

```sh
git clone --recursive https://github.com/SalvieMundi/sms-3ds.git
cd sms-3ds
export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM

scripts/apply_patches.sh            # build/decomp-patched: the decomp with sms-pc-port's and decomp-patches/ applied
scripts/prepare_pcport.sh           # build/pcport-3ds: sms-pc-port with patches/sms-port/ applied
scripts/build_game_lib.sh -j8       # build/libsms_game.a: the game, JSystem and the movie player
scripts/build_platform_lib.sh -j8   # build/libsms_platform.a: sms-pc-port's SDK layer and the 3DS's
scripts/undefined_symbols.sh        # what the game needs from the layers below it
scripts/link_test.sh                # build/linktest/gx_stubs.o (its trial link then fails: expected)
scripts/build_gx_lib.sh             # build/libsms_gx.a: GX's front half and the 3DS renderer
scripts/build_citro3d.sh            # build/citro3d/lib/libcitro3d.a: citro3d with patches/citro3d/ applied
make MODE=game -j8                  # sms3ds.3dsx
```

The submodules (`decomp/`, `ext/sms-pc-port/`, `ext/citro3d/`) are never modified: the scripts patch copies of
them under `build/`. What to run again after a change:

- `source_game/`, `platform/3ds/pica/` or `shaders/`: `make MODE=game` only (they are the app's).
- `platform/3ds/*.c*`: `scripts/build_platform_lib.sh`; `platform/3ds/gx/`: `scripts/build_gx_lib.sh`.
- `decomp-patches/`: `scripts/apply_patches.sh`, then the game library.
- `patches/sms-port/`: `scripts/prepare_pcport.sh`, then all three libraries.
- `patches/citro3d/`: `scripts/build_citro3d.sh`, then `make MODE=game`.

A local build's icon can be any 48x48 PNG at `meta/icon.png` (not in the repository). With the
tools that `scripts/cia/build_tools.sh` builds (on a Mac the macOS ones; on Linux the Windows and
Linux ones, with mingw-w64), `make MODE=game cia ISO=/path/to/GMSE01.iso` writes
`build/cia/sms3ds.cia`, and `scripts/cia/package.sh <version>` writes a release's downloads to
`build/release/<version>/`: the plain `sms3ds.3dsx` and a setup kit for each system whose tools are
built. Pushing a tag such as `v0.2.0-alpha` does all of this on GitHub
(`.github/workflows/release.yml`) and publishes the release as "SMS-3DS v0.2.0a", with its notes
from `scripts/cia/release_notes.py`.

## Layout

```
source_game/       the 3DS app: entry point, settings, the main loop
platform/3ds/      3DS stand-ins for the GameCube SDK: pad, DSP audio, disc, movies, profiler
  gx/                GX -> PICA200: the renderer (gx3ds_backend.cpp) and the TEV compiler
  pica/              citro3d drawing, EFB copies, the GPU command ring
shaders/           PICA200 vertex shaders (.v.pica)
decomp/            the decompilation (chasem-dev/sms-english), a submodule
ext/sms-pc-port/   the PC port (chasem-dev/sms-pc-port), a submodule
ext/citro3d/       citro3d (devkitPro/citro3d, v1.7.1, the version devkitPro ships), a submodule
decomp-patches/    3DS-only edits to the decomp
patches/sms-port/  3DS-only edits to sms-pc-port
patches/citro3d/   edits to citro3d (fewer GPU commands a draw)
scripts/           the build steps; scripts/cia/: the CIA builder and the release packaging
docs/              PORTING.md (prior art, design), LOSSY.md (each lossy default and its off switch), STAGE1.md, audio-3ds.md, native-j3d.md
source/            the first bring-up app (make without MODE=game)
```

## Contributing

Pull requests and bug reports are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md) for how to build,
test and submit a change, and what to include in a bug report.

## AI disclosure

This port was made with heavy AI assistance, and tested rigorously.

- **Written with AI:** nearly all of its code, scripts, patches and documentation were written by
  Claude, Anthropic's model, working through Claude Code: the 3DS platform layer, the GX-to-PICA
  renderer and its TEV compiler, the 3DS patches to sms-pc-port and the decompilation, the CIA
  builder, and this README. The commits Claude wrote carry a `Co-Authored-By: Claude` line.
- **Directed and tested by people:** ikevik started the port and led it to v0.1.2-beta;
  SalvieMundi leads it since. Each decided what to build and what to trade away, and tested the work throughout, in the Azahar emulator and on a real New 3DS:
  play-testing through the whole game on the console, profiling runs there, before-and-after
  builds of each change, a checker that tests the renderer's materials against the GameCube's own
  arithmetic, and builds from a clean copy of the tree.

The game's own code is the decompilation and the PC port in the credits below: this repository
builds a 3DS port on top of them. Expect mistakes all the same; please report problems in the
issue tracker.

## Credits

The port is built from, or takes code from:

| Project | What the port takes from it |
|---|---|
| [doldecomp/sms](https://github.com/doldecomp/sms) | The Super Mario Sunshine decompilation (CC0). sms-english forked from it; game code that looks wrong in sms-english is checked against it. |
| [chasem-dev/sms-english](https://github.com/chasem-dev/sms-english) | The decompilation the game code is built from (`decomp/`, CC0), complete for the US version (GMSE01). |
| [chasem-dev/sms-pc-port](https://github.com/chasem-dev/sms-pc-port) | The native PC port this one is built on (`ext/sms-pc-port/`, MIT): its stand-ins for the GameCube SDK, its GX front end and texture decoders, and its decomp patches. The 3DS changes to it are in `patches/sms-port/`. |
| [chasem-dev/sms-switch](https://github.com/chasem-dev/sms-switch) | The POSIX shim headers in `platform/3ds/include/` (MIT), and the layout of a console port on top of sms-pc-port. |
| [chasem-dev/sms-launcher](https://github.com/chasem-dev/sms-launcher) | The bring-your-own-disc model: the player's disc image is checked, and nothing from it ships. |
| [devkitPro](https://devkitpro.org): devkitARM, [libctru](https://github.com/devkitPro/libctru), [citro3d](https://github.com/devkitPro/citro3d) | The toolchain, the 3DS system library and the GPU library. citro3d (`ext/citro3d/`, zlib licence) is built from source with the edits in `patches/citro3d/`. |
| [3DSGuy/Project_CTR](https://github.com/3DSGuy/Project_CTR) | makerom, which builds the .cia (`scripts/cia/`). |
| [diasurgical/bannertool](https://github.com/diasurgical/bannertool) | bannertool (Steveice10's, in diasurgical's fork), which makes the HOME Menu icon and banner. |

It also learned from:

| Project | What it showed |
|---|---|
| [2gifts/melee-3ds](https://github.com/2gifts/melee-3ds) | A decompilation ported to the New 3DS. Its CIA builder, which makes the HOME Menu art from the player's own disc, is the model for `scripts/cia/`. |
| [MiniBandit/MKW-3DS](https://github.com/MiniBandit/MKW-3DS) | Renderer ideas for citro3d (translate once rather than every frame; leave out GPU state that has not changed) and the same builder approach. |
| [Dolphin](https://github.com/dolphin-emu/dolphin) | How the GameCube's GPU behaves: TEV arithmetic (the TEV compiler's checker), lighting and texture formats. |
| [Azahar](https://github.com/azahar-emu/azahar) | The 3DS emulator every change is tested in first. |

More prior art, and what was taken from each, is in `docs/PORTING.md`.

## Licence

The port's own code is under the MIT licence: see [`LICENSE`](LICENSE). The parts taken from other
projects keep their own licences and notices:

- `platform/3ds/gx/gx3ds_texdecode.cpp` and the shim headers in `platform/3ds/include/` come from
  sms-pc-port and sms-switch (MIT, SoftwareAura LLC; `ext/sms-pc-port/LICENSE`);
- citro3d (`ext/citro3d/`, built with the edits in `patches/citro3d/`) is under the zlib licence;
- the decompilation (`decomp/`) is CC0, and sms-pc-port (`ext/sms-pc-port/`) is MIT.

None of it covers Super Mario Sunshine itself, which belongs to Nintendo: the port plays your own
disc image, and nothing from the game is in this repository or its releases.

