/* ETC1 and ETC1A4 encoding for PICA textures (etc1_enc.c). */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* How hard the encoder searches. fast: each half's base its average (the cheap encoder);
 * otherwise each half's base refitted to its texels' chosen offsets, for the rtab tables the cheap
 * estimate ranks best, iters times, then the 27 bases one step around it tried for the `tables`
 * best of those (0: none). */
typedef struct {
	int fast, rtab, iters, tables;
} Etc1Effort;
/* texprep's for the few textures on its kThoroughList: on the disc's textures 34.8 dB on average
 * against the fast encoder's 32.8, at about 25 times its time. */
#define ETC1_EFFORT_THOROUGH {0, 8, 2, 1}
#define ETC1_EFFORT_FAST {1, 0, 0, 0}

/* dst: the texture's level in the PICA's layout; rgba: w x h RGBA8 from the image's top row (as
 * pica_tex_upload takes it); alpha: ETC1A4 (a 4-bit alpha word before each block). w and h are
 * multiples of 8. Returns the colour error: the sum of squared differences over red, green and
 * blue of the texels that count. */
uint64_t etc1_encode_tex(void* dst, uint32_t w, uint32_t h, const uint8_t* rgba, int alpha, const Etc1Effort* effort);

#ifdef __cplusplus
}
#endif
