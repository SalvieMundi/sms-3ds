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
4.8 or more (quarter) texels of the full texture per screen pixel for 60 frames in a row. It goes
back to a larger copy within a few frames once a draw shows it under 2 (or 4) texels a pixel. Mipmapped
textures likewise leave out their largest levels while they are drawn that far away. The game's own
data and behaviour do not change; only the texels the GPU samples do.

**Why it should not show:** at 2 texels a pixel the GPU already skips every other texel of the full
texture when it samples without mip levels. The half-size copy holds the average of each 2x2 block,
so the pixel shows a blend of texels it would otherwise pick from at random, which shimmers less.
Textures drawn closer than that are at full size.

**What it gains:** on Bianco Hills on a New 3DS, every texture whose format the GPU can read from
VRAM fits there (2,369 KB were drawn from FCRAM, now none), and the GPU draws a frame about 4 ms
faster (~50 to ~46 ms). Deciding which size to use costs about 1.4 ms a frame on the render thread.

**Checked:** in Azahar, screenshots side by side with `off` through Bianco Hills' intro and play;
on a New 3DS, by eye through the same runs. No difference was seen.
