# Lossy optimizations

The port's defaults aim to look and behave exactly like the GameCube. Where the New 3DS cannot keep
up that way, a default may give up exactness in a way a player should not notice. Each such
default is listed here and follows three rules:

- a setting in `settings.txt` turns it off, and the setting's description begins with `[lossy]`;
- the boot log says when it is on (`lossy` in its `[3ds]` line);
- this file says what it changes, why that should not show, and how it was checked.

To compare with the exact behaviour, turn the setting off. Accuracy trades that would be noticed
stay off by default (CONTRIBUTING.md).

## `texture_reduce = auto`

**What changes:** large 3D textures (64 texels a side or more, without mip levels of their own, and
not fonts) get half- and quarter-size copies made by 2x2 averaging when they are loaded. Their VRAM
copy is the half or quarter one while every draw of the texture shows it at 2.4 or more (half) or
4.8 or more (quarter) texels of the full texture per screen pixel for 60 frames in a row. Each draw
is measured every 20 frames, the draws taking turns, so the texture goes back to a larger copy within
20 frames (under a second) once a draw shows it under 2 (or 4) texels a pixel. Mipmapped
textures likewise leave out their largest levels while they are drawn that far away. It acts only once a
texture of the stage has found no room in VRAM: until then everything fits at full size and a
smaller copy would save nothing, so nothing is measured or switched (the title's file select stays
at full size). Once it acts it stays on until the next stage. The game's own
data and behaviour do not change; only the texels the GPU samples do.

**Why it should not show:** at 2 texels a pixel the GPU already skips every other texel of the full
texture when it samples without mip levels. The half-size copy holds the average of each 2x2 block,
so the pixel shows a blend of texels it would otherwise pick from at random, which shimmers less.
Textures drawn closer than that are at full size.

**What it gains:** on Bianco Hills on a New 3DS, every texture whose format the GPU can read from
VRAM fits there (2,369 KB were drawn from FCRAM, now none), and the GPU draws a frame about 4 ms
faster (~50 to ~46 ms). Deciding which size to use costs 0.2-0.4 ms a frame on the render thread
(measured on a New 3DS in Pinna Park, Ricco Harbor and Bianco Hills; it was 0.7-1.3 ms when each
draw was measured every 4 frames).

**Checked:** in Azahar, screenshots side by side with `off` through Bianco Hills' intro and play;
on a New 3DS, by eye through the same runs. No difference was seen.

## `tiny_draws = 2`

**What changes:** a draw of a stored (resident) mesh with one matrix, whose part on screen fits in a
box no more than 2 drawn pixels from its middle to its side (about 4 pixels across), is left out.
The box is the one around the mesh's chunks that are on screen, so a draw counts as tiny only when
all of it is. Animated (skinned) meshes, such as characters, are left to `tiny_skinned` below; draws
without stored boxes are never left out. The game's own data and behaviour do not change; only those draws' pixels do.

**Why it should not show:** at that size an object covers a handful of pixels at most, far away.

**What it gains:** on a New 3DS in Pinna Park, standing still, ~146 draws a frame left out: the
frame from ~71 to ~69 ms, the renderer's submit time from ~12.1 to ~10.6 ms, and the GPU's drawing
from 39.9 to 35.6 ms. In Azahar, ~31 draws a frame are left out in Bianco Hills.

**Checked:** by eye in Azahar, in Bianco Hills and Pinna Park, standing still and during Pinna
Park's opening chase, at 1, 2, 4, 6 and 8 pixels; and played by hand at 6, 4 and 2. Nothing was
seen until 12, where far objects visibly went missing. At 2, played by hand while looking for it,
nothing could be caught popping in or out. At 4 (about twice the draws left out in Pinna
Park) far objects can be caught popping in and out when looked for, so it is not the default, but
it is the next step if more speed is needed.

## `tiny_skinned = 1`

**What changes:** an animated (skinned) stored mesh, such as a character or an enemy, whose whole
body on screen fits within 1 drawn pixel of its middle (about 2 pixels across) is left out. Its size
comes from one box per bone around the vertices that bone moves, each moved by the bone's matrix as
it is when drawn, so the measure follows the pose; a mesh partly near the camera is always drawn.
The same boxes also leave out animated meshes wholly off screen, which is exact (nothing on screen
changes) and is not part of this setting. The game's own data and behaviour do not change; only
those draws' pixels do.

**Why it should not show:** at that size a character is a dot of one or two pixels, far away; the
cutoff is half of `tiny_draws`' because a moving thing popping is easier to see than a still one.

**What it gains:** on a New 3DS in Pinna Park (Shadow Mario's chase and the park's crowd), ~60 tiny
and ~10-20 off-screen animated draws a frame left out: the renderer from ~69.5 to ~65.5 ms a frame,
measured with this switched on and off every other perf window in one run. The check itself costs
~1.1 ms a frame there and is counted in that.

**Checked:** by eye on the console in Pinna Park, during the opening chase: no object
seen popping in or out.


## `movie_decode = half`

**What changes:** the game's movies (THP) are decoded at half their width and height: each 8x8 block
of the JPEG picture is turned into 4x4 pixels from its 4x4 lowest frequencies, as JPEG decoders do
when asked for a smaller picture, and the result is drawn with bilinear filtering instead of the
player's nearest sampling. A 448-line movie becomes 224 lines, drawn on the 240-line top screen. The
game's own data and behaviour do not change; only the movie's pixels do. Plaza's warp gates, whose
movie the game reads back on the CPU, are decoded at full size as before.

**Why it should not show:** the top screen shows the movie at about half its size anyway, so at
full size every other row and column of pixels was never seen; half-size decoding keeps the blur
of those pixels instead of picking among them. The bilinear filtering also softens the JPEG blocks
the movies were made with.

**What it gains:** on a New 3DS, the opening movie decodes at 26-30 frames a second instead of
21-25.5 (a frame's pixels in 5.6-8.7 ms on core 1 instead of 10-15). With each plane's two textures
(the decoder no longer waiting for the render side) it holds its own 30 frames a second, decoding a
frame in 10-12 ms.

**Checked:** on a New 3DS by eye through the opening movie, against full size: it looked smoother
and no worse (a little softer, the JPEG blocks less visible). A first version drawn with the
player's nearest sampling doubled or skipped rows of pixels; drawing it bilinear fixed that. In
Azahar, the opening movie's frames and Plaza's warp gate by screenshot.

## `grass_matrices = on`

**What changes:** the game draws its grass (Pianta Village's fields, a few tufts high in Bianco
Hills) as one triangle a blade, all of them sent vertex by vertex every frame: 5,850 blades and
17,550 vertices in Pianta Village. Each blade's vertices move only by what every blade shares: the
two base corners by the camera-facing width, the tip by one of ten sway values. So each group of
blades is recorded once as display lists (decomp patch 3ds-0060), each vertex where the blade
stands with the index of a position matrix, and the frame loads those few matrices: the view moved
by the width or the sway. The lists stay resident, so the game, GX and render threads no longer
handle the vertices each frame. The game's own data and behaviour do not change; only where the
GPU puts the blades' vertices does, by rounding: the view and the shift are multiplied first, which
rounds differently by a small fraction of a unit (the far grass's positions are still the same
whole numbers before the view).

**Why it should not show:** the difference is far below a pixel. The game's own quirk is kept: the
far grass's tips stand higher by the group's height (zero in Pianta Village; Bianco Hills' grass,
the only grass up high, is always drawn as near grass).

**Checked:** in Azahar at Pianta Village, the same moment with this on and off: the ground's
30,600 pixels identical. A tour Pianta Village, Bianco Hills (near grass), Pianta Village again
(lists freed and made again) without errors.
On the New 3DS at Pianta Village, the same moment looked at up close in several patches: no
difference seen.

**What it gains:** New 3DS, Pianta Village, the setting flipped every few seconds in one run (22
windows each): frame 50.1 to 45.1 ms, the game thread 48.0 to 43.1 ms, the GX thread 41.3 to 34.4 ms,
the render thread 41.0 to 38.2 ms (its vertex copy 6.0 to 3.6 ms), the GPU 37.5 to 36.4 ms.

**Off:** `grass_matrices = off` in `settings.txt` sends the blades vertex by vertex as the GameCube
does.

## `etc1_textures = on`

**What changes:** most of the game's textures are stored on the disc compressed (CMPR, 4 bits a
texel). The 3DS's GPU cannot read that format, so they used to be decoded to 16 bits a texel at
load: four times the memory, and four times what the GPU reads to draw them. With this on, they are
re-encoded once, ahead of play, to ETC1 (or ETC1A4 where they have transparency), a compressed
format the GPU reads directly, and kept in `sms/etc1/etc1.pak` on the SD card. The game reads each
texture's encode from there instead of decoding it. It is a second lossy step on top of the disc's
own: ETC1 picks its colours per 4x2 block differently from CMPR, so soft gradients and sharp colour
edges can come out a little differently.

The pack is made on the first start with this on (the screen says so; about a minute on a New 3DS,
reading the disc image with all three cores, and never again), or ahead on a PC with
`tools/texprep`. Both make the same file, byte for byte. Each encode holds the texture's
`texture_reduce` half and quarter sizes too, made by the same 2x2 averaging.

The encoder is the fast kind (each half-block's average colour as its base). The few textures where
that visibly spoils the look are on an exception list (`kThoroughList` in
`platform/3ds/texprep/texprep.cpp`, by the texture's data hash) and get a thorough search instead:
so far one, the grass Mario stands on in Pianta Village. Add one there when a texture is noticed.
Textures the game makes or changes while it runs are not on the disc and keep the 16-bit path.

**Why it should not show:** across the disc's 754 compressed textures the encodes average 33.6 dB
against the decoded disc colours; at the screen's size and through the game's own filtering the
difference was not seen, except for the Pianta grass, which the exception list fixed.

**Checked:** Azahar, the same Pianta Village moment with this on and off: the ground's average
difference 5.8 of 255, mostly Mario's pose (separate runs), nothing seen in a crop at three times
the size. A nine-stage tour found 511 of the 514 compressed textures it drew in the pack (the other
three are changed by the game after loading). On the New 3DS: Ricco Harbor played with no difference
seen, Pianta Village's grass looked at up close after the exception list, and the first-start pass
made a pack identical to the PC tool's (all 754 encodes).

**What it gains:** New 3DS, Ricco Harbor, the same 90 seconds with this off and on (the last 12
windows each): frame 45.1 to 41.1 ms, the GPU 44.5 to 40.2 ms. Textures in the GPU's own memory
3,062 to 1,887 KB, with every texture now fitting there; what the GPU reads from main memory 695 to
23 KB a frame.

**Off:** `etc1_textures = off` in `settings.txt` decodes them to 16 bits as before (the pack is
then not read or made). `etc1_min_quality = <dB>` keeps textures whose encode scores under that
decoded, without remaking the pack (each encode's score is stored in it); 0 (the default) keeps
none decoded.

## `texture_rgb5a3 = rgba4`

**What changes:** RGB5A3 textures that mix opaque and see-through texels are stored in RGBA4 (16 bits
a texel) instead of RGBA8 (32). In RGB5A3 a see-through texel has 4 bits a colour channel and 3 of
alpha, which RGBA4 holds exactly; an opaque one has 5 bits a channel, of which RGBA4 keeps 4. So only
the opaque texels change, each channel by at most one step of 32. The HUD's textures have been stored
this way since `hud_texture_format`.

**Why it should not show:** the loss is a step of 1/32 in the opaque texels' colours, under what the
GameCube's own RGB5A3 already rounds to; it could show only as faint banding in a very smooth
gradient.

**What it gains:** in a count over nine stages (Azahar, 2026-12-14) these were the only textures still
kept in 32 or 24 bits: 2-443 KB a stage (Bianco Hills the most), about 23 textures in all. Half of
that is saved, in memory and in the bytes the GPU reads.

**Checked:** in Azahar, screenshots of the same moments with `exact` and `rgba4` (see the PR).

**Turn it off:** `texture_rgb5a3 = exact`.

## `shine_shadow_shells = 1`

**What changes:** Delfino Plaza's Shine shadow (a dome of light over the Shine Gate, with
everything outside it darkened) is drawn as one shell instead of the game's five. The game's five
shells, 25 units apart at a radius of about 8,000, step the darkening in at the dome's wall; one
shell, in the middle of that band, gives the same light and darkness with a single hard edge.

**Why it should not show:** the five steps span 100 units at the far side of a dome 16,000 units
across: a band of a few pixels at the shadow's edge. Away from that band every pixel is the same.

**What it gains:** on a New 3DS in Delfino Plaza at Mario's start, standing still, drawn as the game
draws it (`shine_shadow_one_pass = off`), alternating in one run: the frame from 44.0 to 41.5 ms.
Each shell costs a pass over the screen or more however the shadow is drawn
(`shine_shadow_one_pass`), so fewer shells save time either way.

**Checked:** played by hand in Azahar across Delfino Plaza, inside and outside the dome and along its
wall, with one shell and with five.

## `screen_bits = 16`

**What changes:** the pictures sent to both screens, and the screens' own buffers, are kept in
RGB565 (5, 6 and 5 bits of red, green and blue) instead of RGB8. The game still draws into a
32-bit picture (RGBA8), so lighting, blending and EFB copies keep their full precision; only the
last step, the present pass that writes that picture onto the screen's, drops to 16 bits. The
bottom screen was already RGB565 before `screen_copy = one`. With `screen_dither = on` (the
default) the present pass adds a fixed 8x8 ordered pattern, half a step of RGB565 either way, as it
writes.

**Why it should not show:** most of the frame is textured, and texture detail hides the coarser
steps. Without the dither, only the smoothest gradients banded: skyboxes and large, smoothly
transparent effects. The dither turns those bands into a fine, even grain that the 3DS's screen
hides. Turn the dither off and the bands show in those places.

**What it gains:** about 506 KB of VRAM, given to the texture pool (3,537 to 4,043 KB) for
textures and resident vertices. Each frame's screen transfer moves a third fewer bytes. On a
New 3DS, in a nine-stage tour against RGB8, frames were 0.4 ms faster on average and none slower
(Pianta Village 40.9 to 39.6, Ricco Harbor 41.8 to 41.1). The GPU drew each frame 0.4-2.4 ms
faster on every stage. Sirena Beach's resident vertices went from 515 KB to 1,032 KB (all of what
its draws read), and long frames fell from 173 to 159 over the tour. The dither is one more texture
stage on the one present quad (about 96,000 pixels, its 8x8 pattern always in the texture cache);
it has not been timed on its own.

**Checked:** on a New 3DS through the nine-stage tour, without the dither: banding only in
skyboxes and large, smoothly transparent effects, less intrusive on the 3DS's screen than on a
monitor. In Azahar with the dither, across Delfino Plaza: the banding was gone except when staring
straight at the sky in first person, and much reduced even then.

## `audio_update_interval = 2`

**What changes:** JAudio updates each playing voice (its volume, pitch and pan envelopes) every
second 2.5 ms subframe instead of every one. JAudio divides its envelope and slide rates by the
interval, so their timing holds; only the steps between updates are twice as long.

**Why it should not show:** the 3DS's DSP takes a voice's state once per 4.9 ms frame, so updates
every 2.5 ms were already partly thrown away.

**What it gains:** about half of JAudio's voice work: 0.5-0.6 ms a frame less in Delfino Plaza on a
New 3DS (docs/audio-3ds.md).

**Checked:** on a New 3DS through a nine-stage tour: no audible difference.

## `far_move`, `cull_move`, `far_pose`, `cull_sound`, `cull_clock`, `cull_shadow` (off)

All six are off by default since Bianco Hills episode 1's Shine stopped high in the air on its way
down with them on (console): skipped steps and clock ticks broke a scripted sequence, and none of
them alone gained much. They remain as settings, each `on` to try it.

**What changes:** actors (enemies, NPCs, map objects) more than 3000 units from Mario do less work
in free play (decomp patch 3ds-0082):

- `far_move` (on screen) and `cull_move` (culled by the game: off screen or past its far distance)
  move them every other frame, each step doubled, so they cover the same ground;
- `far_pose` calculates the animation and skeleton of those on screen every other frame, the last
  pose kept between;
- `cull_sound`, `cull_clock` and `cull_shadow` give culled ones no animation sounds, an animation
  clock that advances every other frame, and no shadow request.

Bosses, actors with collision others stand on (Bowser's bath, platforms), actors with no size, and
cutscenes are left alone. `far_move_dist`, `cull_move_dist` and `far_pose_dist` set the distance.

**Why it should not show:** at 3000 units an actor is a few pixels tall, and a pose or position
held for one 30 fps frame is not seen at that size. The culled ones are not drawn at all, and their
sounds are too far away to hear.

**What it gains:** on a New 3DS, in a nine-stage tour against all of them off: the game thread 0.8
ms a frame less and the GX thread 1.2 ms less on average, the frame 0.5 ms less (Pinna Park 48.2 to
45.6, Pianta Village 40.7 to 39.7, Sirena Beach 36.4 to 35.6, with audio_update_interval = 2 on
too). The GPU drew 0.1 ms more on average.

**Checked:** in Azahar by hand in Delfino Plaza, Bianco Hills' first episode with its intro, and
the Bowser fight; on a New 3DS through the nine-stage tour. `cull_far` (culling actors sooner)
stays at 1: below it, Pianta Village's Chain Chomps and Delfino Plaza's objects popped in and out.
