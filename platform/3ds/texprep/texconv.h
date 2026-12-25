// texconv: a GX texture made into its final PICA form (texel format, power-of-2 size, levels,
// tiled bytes) as the GX back end makes it when a texture is first drawn (gx3ds_backend.cpp's
// textureForMap), in portable C++ with no 3DS calls, so the texture pass (texprep: the console's
// first-run pass and the PC tool) can make the same textures ahead (#169).
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "../pica/pica_draw.h"  // PICA_TF_* (plain C, no 3DS headers)

// The settings that change what a texture becomes (settings.txt; the defaults are the game's).
struct TexconvOptions {
	int tex16 = 1;             // texture_16bit: 0 off, 1 cmpr, 2 on
	bool tex4 = true;          // texture_4bit
	bool rgb5a3Rgba4 = true;   // texture_rgb5a3
	bool hudHalf = true;       // hud_textures
	bool hudRgba4 = true;      // hud_texture_format
	int mips = 2;              // mipmaps: 0 level 0 only, 1 small ones, 2 all
	int reduce = 3;            // texture_reduce: 0 off, 1 mips, 2 all, 3 auto
};

// How the texture is drawn: on a model (perspective), or as a 2D picture (orthographic: the HUD
// and menus).
// TEXCONV_2D_FLAT: orthographic but not a picture (the goop map passes' stamps): no picture's
// halving or RGBA4, no texture_reduce levels either (those are a model's).
enum TexconvUse { TEXCONV_3D = 0, TEXCONV_2D = 1, TEXCONV_2D_FLAT = 2 };

// The levels textureForMap gives a w x h texture of GX format fmt whose sampler has the BTI
// header's minFilter (GXTexFilter) and maxLOD (in eighths): its own mip levels down to 8x8.
int texconvMipLevels(uint32_t fmt, uint32_t w, uint32_t h, uint8_t minFilter, int8_t maxLod8);

struct TexconvResult {
	int tf = PICA_TF_RGBA8;
	uint32_t pw = 0, ph = 0;  // level 0's size
	int levels = 1;           // levels held (the game's, or texture_reduce's smaller ones)
	int extra = 0;            // of them, texture_reduce = auto's (2x2 averages of level 0)
	bool half = false;        // a 2D picture kept at half size (hud_textures)
	uint32_t avg = 0;         // average colour of level 0, 0xRRGGBBAA (the TEV fallback's stand-in)
	uint8_t minA = 255;       // lowest alpha of level 0
	std::vector<uint8_t> data;  // every level, tiled as the PICA reads it, one after another
};

// The texture of GX data (level 0 first, then the game's levels): fmt, w x h, its palette (CI
// formats: tlut and tlutFmt, else null), drawn with mipLevels of its own levels (1: none) as use
// says. False when textureForMap would not make it this way (movies, I8 pictures it uploads
// straight, ETC1 ones: the caller's).
bool texconvMake(const uint8_t* data, uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* tlut, uint32_t tlutFmt, int mipLevels,
                 TexconvUse use, const TexconvOptions& o, TexconvResult* out);

// The smallest PICA format that holds n RGBA8 texels (gx3ds_backend.cpp's choice; see there).
int texconvSmallFormat(const uint8_t* px, size_t n, uint32_t fmt, uint32_t tlutFmt, const TexconvOptions& o);
// Bytes of a w x h level in PICA format tf.
uint32_t texconvLevelBytes(int tf, uint32_t w, uint32_t h);
// RGBA8 texels (rows from the top) tiled into dst as the PICA reads format tf (pica_tex_upload).
void texconvTile(uint8_t* dst, uint32_t w, uint32_t h, const uint8_t* rgba, int tf);
