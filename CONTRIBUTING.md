# Contributing

Thanks for helping with the port. The most useful help is a good bug report; this page says what
one needs, and when a pull request is welcome.

## Before you start

- **Bugs:** open an issue (see [Reporting a bug](#reporting-a-bug)).
- **Ideas for features:** welcome as issues too, as suggestions. Features are built by the
  maintainers, so pull requests for features are not accepted (see [Pull requests](#pull-requests)).
- **Fixing a bug yourself:** comment on its issue first, so that two people don't chase the same one.

## Building

The steps are in the README's [Building from source](README.md#building-from-source), including
which script to run again after a change to which folder. Two rules:

- **The submodules are never edited.** Changes to the game go in `decomp-patches/`, changes to
  sms-pc-port in `patches/sms-port/`, changes to citro3d in `patches/citro3d/`, as patch files the scripts apply to copies under `build/`.
- **A `.cia` for your own tests:** `make MODE=game cia ISO=/path/to/GMSE01.iso`, after
  `scripts/cia/build_tools.sh` (macOS) or with `makerom` and `bannertool` on your `PATH`.

## Testing

**In Azahar** first. `sdmc:/sms/autorun.txt` drives unattended runs; the main keys:

| Key | What it does |
|---|---|
| `boot_stage = 1-0` | Boot straight into a stage and episode (1 Delfino Plaza, 2 Bianco Hills, 3 Ricco Harbor, ...) |
| `boot_once = on` | `boot_stage` only for the boot: exits and deaths then go where the game sends them, instead of back to the boot stage |
| `stage_tour = 2-0:300,3-0:300,...` | Boots the first stage, then after that many game frames of free play warps straight to the next stage-episode; quits after the last. Plaza (1-0) asks about its arrival movie when warped to, so put it last |
| `input_record = on` | Records the pad's changes by game frame to `sdmc:/sms/input.txt` (the run before moves to `input-prev.txt`). Also read from settings.txt, to record a hand-played session |
| `input_replay = <file>` | Plays a recording from `sdmc:/sms/` back instead of the pad, by game frame, and quits when it ends. Start it from the same stage and save as the recording |
| `skip_movies = on` | Skip the movies |
| `test_movie = N` | Play movie N (0-19, `TMovieDirector`'s table) in place of the first one, at boot |
| `quit_after = 30` | Quit after that many seconds of play |
| `gpu_selftest = on` | Before the game, draw a few test frames, one draw path each, with a `[gputest]` log line per step, to find which one hangs the GPU. Off by default: its squares stayed on screen until the game's first frame |
| `audio_bench = on` | At start, time the software mixer and the voice decoder and check the decoder against the mixer's (an `[audio] bench` line). Off by default: it took about 0.75 s before the game started |
| `buttons = 28:ZR+SUP:4` | Hold buttons at a time, for a while (A B X Y L R ZL ZR START SELECT, D-pad UP DOWN LEFT RIGHT, Circle Pad SUP SDOWN SLEFT SRIGHT, C-stick CUP CDOWN CLEFT CRIGHT) |
| `shots = 29,31.5` | Save the frame at those times (`sdmc:/sms/shot-<tenths>.ppm`) |
| `teleport = 27:1200,900,-3400,90;40:0,500,0` | Put Mario at x,y,z (and facing that many degrees) at the first moment of play from that many seconds on, in order, with no spaces. The bottom screen shows where Mario is and which way he faces, and so do the log's `[mar]` lines |
| `wipes = 34:2,36:1` | Ask the game for that screen wipe at that many seconds, in order (`hx_wiper.c`: 1 iris open, 2 iris close, 3/4 corner circles, 5/6 mosaic, 7/8 spiral, 9/10 sweep, 11 door, 13 game over), to see every wipe without reaching it in play |
| `debug_input = on` | The debug controls (also in `settings.txt`) |
| `texprep_force = on` | Make the ETC1 pack (`sdmc:/sms/etc1/etc1.pak`) again at start, as on a first start, even if it is there: to time or check the first-start pass |
| `pack_textures = check` (settings.txt) | Every texture the pack holds is also converted as the game runs and compared byte for byte; the `[perf]` lines count the same and different ones (#169) |
| `etc1_now = on` | Textures the pack lacks are encoded to ETC1 at upload, on the render thread, and saved beside the pack (slow frames: to fill the card in one run) |
| `vram_check = on` | VRAM texture copies read back and compared with their originals, a few each frame (`[vram] self-check` lines; ZR held at launch does the same) |
| `play_shots = 30,300` | Shots at those game frames of free play, counted from its first frame (saved as `shot-<9000 + frame>`); with `stage_tour`, again on each stage (the n-th stage after the first adds n x 100000 to the name) |

The others are described where `source_game/main.cpp` reads them. Every run writes
`sdmc:/sms/log.txt` (the previous one is kept as `log-prev.txt`); its `[perf]` lines give the frame
time, the GPU's, and each thread's every few seconds, and `[scene]` lines the stage.

**Then on a console.** Azahar doesn't enforce much of what a New 3DS does, so a change that
touches the GPU, threads, memory or the `.cia` isn't done until it has run on hardware. Things that
were fine in Azahar and broke on a console:

- a vertex shader writing an output register more than once, or in pieces, hangs the GPU;
- as a `.cia`, the exheader's `MaxCpu` decides whether the app gets core 1 at all;
- threads still running as the app quits from the HOME Menu kept the process from ending;
- Azahar's speeds aren't a console's: compare frame times measured on the same device.

On a console, `debug_input = on` in `SD:/sms/settings.txt` turns on the touch-screen profiler
(touch the right of the bottom screen, the lowest quarter excepted) and the test modes. Crash dumps
land in `SD:/luma/dumps/arm11/`.

## Pull requests

Pull requests are for **bug fixes only**. Pull requests that add or change features are not
accepted and are closed without review; suggest the feature in an issue instead.

Open a pull request only when you can describe all four of these exactly, in its description:

1. **The bug:** what was wrong, linking its issue if there is one.
2. **How to make it happen:** the steps, stage and episode, on which console or in Azahar, and how
   often (every time, or one try in so many).
3. **What your fix does:** what changed and why that is the cause, not only the symptom.
4. **How you know it is fixed:** the same steps run again with the fix, where, and what happened;
   for anything that may change speed, the frame times before and after on the same device.

A pull request missing any of them is closed. Beyond that:

- One fix per pull request.
- Match the code around your change. Comments say why, not what. Where a change trades accuracy
  for speed, put it behind a setting rather than making it the default. The
  exception is a lossy optimization meant to go unnoticed by a player: it may be on by default only
  with a setting that turns it off, `[lossy]` at the start of that setting's description, and an
  entry in [docs/LOSSY.md](docs/LOSSY.md).
- Nothing from the game: no disc files, extracted assets, art, music or links to them.
- Nothing personal: no `/Users/<name>` paths or real names in files, patches or commit messages.
- AI assistance is welcome, as long as you say so (a `Co-Authored-By:` line in the commit is
  enough) and the result is tested like any other change. See the README's AI disclosure.

## Reporting a bug

Search the open issues first: if yours is there, add what you know to it. A new issue must give the
**game version**: the release you downloaded, as shown on its release page (for example
SMS-3DS v0.2.0a), or the commit you built. Please also give as much of this as applies:

1. **Stage or area:** the stage and episode (for example Bianco Hills, episode 1), or the menu or
   movie, and roughly where in it.
2. **How to make it happen:** the steps from starting the game, and whether it happens every time.
3. **Screenshots or a video**, for anything you can see.
4. **Logs and crash dumps:** `SD:/sms/log.txt` (or `log-prev.txt` if the game has been started
   again since), and for a crash the newest dump in `SD:/luma/dumps/arm11/` (Azahar shows its own
   crash report: paste that instead).

Also say where you play: a New 3DS, New 3DS XL or New 2DS XL, or Azahar (and its version), and
whether you start the `.3dsx` or the `.cia`. If you changed anything in `SD:/sms/settings.txt`,
attach it too.

## Licence

Contributions are under the repository's [MIT licence](LICENSE), the same as the rest of the
port's own code.
