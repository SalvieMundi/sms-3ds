/* PICA200 draw path for the GX back end (platform/3ds/gx/gx3ds_backend.cpp).
 *
 * The back end transforms GX vertices on the CPU into homogeneous positions in GameCube EFB
 * pixels (x right 0..640, y down 0..PICA_EFB_HEIGHT, z the GameCube depth 0..1, all times w)
 * and hands them here. This file owns citro3d and is built with the toolchain's defaults (it
 * includes libctru/citro3d headers, whose structs use variable-size enums), so its interface
 * uses plain integers only: the back end is built with the GameCube ABI (4-byte enums).
 *
 * All calls must come from one thread (the game thread, which runs GX). */
#ifndef SMS3DS_PICA_DRAW_H
#define SMS3DS_PICA_DRAW_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PICA_EFB_WIDTH  640
#define PICA_EFB_HEIGHT 448

/* PicaState.stencil: the 3DS's stencil byte, which GX lacks (decomp patch 3ds-0086). */
#define PICA_STENCIL_OFF      0
#define PICA_STENCIL_MARK     1 /* where the draw passes the depth test, marked */
#define PICA_STENCIL_UNMARK   2 /* ...unmarked */
#define PICA_STENCIL_UNMARKED 3 /* drawn where nothing is marked; marks found are cleared */

#define PICA_MAX_TEX    3 /* texture units with their own coordinates (TEXTURE0-2) */
#define PICA_MAX_STAGES 6 /* texture combiner stages */

typedef struct {
	float x, y, z, w;            /* EFB pixels and GameCube depth - 1, homogeneous */
	float tc[PICA_MAX_TEX][2];   /* texture coordinates per unit (normalised; v = 0 is the image's top row) */
	uint8_t rgba[4];
} PicaVtx;

/* A texture owned by this file (an opaque C3D_Tex). */
typedef struct PicaTex PicaTex;

/* One texture combiner stage, in PICA values: sources (GPU_TEVSOURCES of GPU_TEVSRC),
 * operands (GPU_TEVOPERANDS of GPU_TEVOP_RGB / GPU_TEVOP_A), GPU_COMBINEFUNC, GPU_TEVSCALE,
 * and the stage's constant colour (0xAABBGGRR). */
typedef struct {
	uint16_t src_rgb, src_alpha;
	uint16_t op_rgb, op_alpha;
	uint8_t func_rgb, func_alpha;
	uint8_t scale_rgb, scale_alpha;
	uint32_t color;
} PicaTevStage;

/* PICA values (GPU_TESTFUNC, GPU_BLENDFACTOR), filled by the back end from BP registers. The
 * PICA side compares states bytewise: zero the whole struct before filling it. */
typedef struct {
	uint8_t depth_test, depth_func, depth_write;
	uint8_t stencil;                                  /* 3DS-only stencil use (PICA_STENCIL_*; GX has none) */
	uint8_t blend, blend_eq, blend_src, blend_dst;     /* colour: GPU_BLENDEQUATION, GPU_BLENDFACTOR */
	uint8_t blend_aeq, blend_asrc, blend_adst;        /* alpha */
	uint32_t blend_color;                             /* constant (0xAABBGGRR) */
	uint8_t write_mask;                               /* GPU_WRITE_RED..ALPHA (depth: depth_write) */
	uint8_t cull;                                     /* GPU_CULLMODE */
	uint8_t scissor;                                  /* scissor box in EFB pixels: x0, y0 (top) to x1, y1 */
	uint16_t sc_x0, sc_y0, sc_x1, sc_y1;
	uint8_t alpha_test, alpha_func, alpha_ref; /* GPU_TESTFUNC */
	uint8_t alpha_test2, alpha_func2, alpha_ref2; /* second pass for a test passing two alpha ranges */
	PicaTex* tex[PICA_MAX_TEX];                /* texture units; null: unused */
	uint8_t wrap_s[PICA_MAX_TEX], wrap_t[PICA_MAX_TEX]; /* GPU_TEXTURE_WRAP_PARAM */
	uint8_t linear[PICA_MAX_TEX];              /* bilinear filtering: bit 0 magnified, bit 1 minified, bit 2 between mip levels */
	int16_t lod_bias[PICA_MAX_TEX];            /* mip LOD bias, 1/256 units (mipmapped textures) */
	uint8_t depth_bias;                        /* depth moved slightly toward the camera (decals) */
	uint8_t proj0;                             /* CPU vertices: unit 0's coordinate is projective, (s q, t q) in
	                                            * tc[0] and q in tc[2][0], divided per pixel */
	uint8_t nstages;                           /* combiner stages used; 0: vertex colour only */
	uint8_t buf_rgb, buf_alpha;                /* combiner buffer update masks (bit i: stage i) */
	uint32_t buf_color;                        /* combiner buffer's initial colour (0xAABBGGRR) */
	PicaTevStage stage[PICA_MAX_STAGES];
} PicaState;

/* Lazily initialises citro3d and the top-screen render target. Returns 0 on failure. */
int pica_init(void);
/* The GX shader with projective texgens on the GPU path (shaders/gx_proj.v.pica) in place of
 * gx_pass (settings.txt gpu_projective = on): asked for before the renderer starts (pica_init loads
 * it); 0 when too late. pica_gx_projective: it is loaded. */
int pica_set_projective_shader(int on);
int pica_gx_projective(void);

/* Room for `nverts` vertices and `nidx` indices in this frame's GPU-visible ring. Begins a
 * frame first if none is open. Returns 0 (and draws nothing) when the ring or the command
 * buffer is full. */
int pica_alloc(uint32_t nverts, uint32_t nidx, PicaVtx** verts, uint16_t** idx);

/* EFB pixel to EFB texture pixel: x right, rows from the texture's first (bottom) row. */
#define PICA_EFB_TEX_W 512
#define PICA_EFB_TEX_H 256

/* Textures: power-of-two sizes from 8 to 1024. pica_tex_upload takes RGBA8 rows, top row
 * first, and tiles them for the PICA. Returns null when out of linear memory. */
PicaTex* pica_tex_create(uint32_t w, uint32_t h);
void pica_tex_upload(PicaTex* t, const uint8_t* rgba);
/* The same in a smaller texel format (pica_tex_upload still takes RGBA8 and packs it): half or a
 * quarter of the memory and of the GPU's texture reads. */
enum { PICA_TF_RGBA8, PICA_TF_RGB565, PICA_TF_RGBA5551, PICA_TF_RGBA4, PICA_TF_LA8, PICA_TF_L8, PICA_TF_ETC1, PICA_TF_ETC1A4,
       /* L4 and I4: their VRAM copy is L8 (vram_try: the GPU breaks down reading L4 from VRAM) */
       PICA_TF_RGB8 /* 24 bits, opaque */, PICA_TF_LA4 /* 4-bit grey and 4-bit alpha */,
       PICA_TF_L4 /* 4-bit grey, opaque: half a byte a texel */,
       /* intensity (grey, alpha the same as grey: GX's I8 and I4): stored as L8 and L4, and the
        * combiner stages read a unit's alpha from its red while one is bound (set_stage) */
       PICA_TF_I8, PICA_TF_I4 };
PicaTex* pica_tex_create_fmt(uint32_t w, uint32_t h, int fmt);
int pica_tex_format(const PicaTex* t);
void pica_tex_free(PicaTex* t);
/* A texture in format fmt (PICA_TF_*) with levels mip levels (each half the last, down to 8x8 at
 * most), sampled with linear mipmapping and the given LOD bias. Levels are uploaded one by one
 * (RGBA8, packed as pica_tex_upload packs), the largest first; the last one makes them visible to
 * the GPU. */
PicaTex* pica_tex_create_mip(uint32_t w, uint32_t h, int levels, float lodBias, int fmt);  /* fmt: PICA_TF_* */
void pica_tex_upload_level(PicaTex* t, int level, const uint8_t* rgba);
/* etc1_textures: a level's texels already in t's layout (an ETC1 or ETC1A4 encode) copied in. */
void pica_tex_upload_level_raw(PicaTex* t, int level, const void* data);
/* One level's texels as t holds them, and their size (null past its levels). */
const void* pica_tex_level_data(PicaTex* t, int level, uint32_t* size);
/* The encodes made (the GX back end's worker): counted, and the worst ones logged; and their count,
 * milliseconds and colour error as PSNR (dB) so far. */
void pica_etc1_note(uint32_t w, uint32_t h, int alpha, uint64_t err, uint64_t ticks);
void pica_etc1_stats(uint32_t* encodes, float* ms, float* db);
/* t drawn from FCRAM, never given a VRAM copy (a texture about to be replaced: its ETC1 version). */
/* A worker thread for the GX back end (its ETC1 encodes), on core 2 at the lowest priority: 0 when
 * none could start. pica_worker_wait: its wait for work (signalled, or 100 ms), parking it once the
 * app quits and holding it while the app is suspended. */
int pica_worker_start(void (*fn)(void*));
void pica_worker_signal(void);
void pica_worker_wait(void);
int pica_tex_where(const PicaTex* t);  /* 1 its VRAM copy is drawn, 2 kept in FCRAM (rewritten often), 0 FCRAM */
/* Textures written directly (as PICA_TF_I8 by the GX back end): pica_tex_data is the texture's
 * memory in the PICA's tiled layout (8x8 tiles, Morton order, rows from the image's bottom);
 * pica_tex_written makes the writes visible to the GPU. */
void* pica_tex_data(PicaTex* t);
void pica_tex_written(PicaTex* t);
/* Kept in linear FCRAM, never copied into VRAM (a texture the CPU rewrites as it likes: #283's maps). */
void pica_tex_no_vram(PicaTex* t);
/* The next pica_efb_readback is written in the PICA's own L8 layout into its destination, a pw x ph
 * texture the GPU samples directly (#283's native goop maps), not in GX's tiles. */
void pica_efb_readback_native(int pw, int ph);
/* The image fills (us, ut) of the texture from its corner at image row 0 (a picture copied at its
 * own size into a power-of-two texture): draws scale their coordinates by them. 0, 0: no scale. */
void pica_tex_set_uv_scale(PicaTex* t, float us, float ut);
int pica_tex_uv_scale(const PicaTex* t, float* us, float* ut);
uint32_t pica_tex_bytes(const PicaTex* t);
/* Draw trace checks: level 0 against an upload of rgba (or raw, in its layout) as the GPU reads it,
 * the differing bytes returned; and the physical address of its memory (vram: of its VRAM copy). */
uint32_t pica_tex_check(PicaTex* t, const uint8_t* rgba, const void* raw, uint32_t* bytes, uint32_t* first);
uint32_t pica_tex_phys(const PicaTex* t, int vram);

/* EFB copies: a copy texture holds a window of the EFB (EFB pixels: x, y, w, h) stretched over
 * the whole of it, the window's top row at t = 1. pica_copy_tex_layout gives the texture's size
 * and the window for a copy of the rectangle (x, y, w, h) (half: the GX copy halves it). exact:
 * a window of the EFB texture's own texels around the rectangle (power-of-two sides), so a copy
 * drawn back and copied again comes back unchanged (maps the game edits this way, as the
 * goop's); otherwise the window is the rectangle, at the EFB texture's resolution or the GX
 * copy's size when smaller, each side the nearest power of two. rgb565: a copy without alpha
 * (half the bytes). yscale: GX rows per EFB row in the pass that drew it (more than 1 when its
 * viewport reaches past the EFB's PICA_EFB_HEIGHT rows, which the pass was drawn squeezed into:
 * a goop map 512 rows tall); the window stays in GX rows. pica_efb_uv maps an EFB pixel position
 * to texture coordinates in the EFB texture. */
void pica_copy_tex_layout(float x, float y, float w, float h, int half, int exact, float yscale, uint16_t* tw,
                          uint16_t* th, float win[4]);
PicaTex* pica_copy_tex_create(uint32_t tw, uint32_t th, int rgb565);
/* The same where there is room already: no textures made to give way (a coarser copy's retries). */
PicaTex* pica_copy_tex_try(uint32_t tw, uint32_t th, int rgb565);
/* A one-byte map's copy texture (RGBA8): with goop_pack on, a channel of one shared with maps of its
 * size. Freed with pica_tex_free as any. */
PicaTex* pica_copy_tex_create_map(uint32_t tw, uint32_t th);
void pica_set_goop_pack(int on);
void pica_goop_pack_stats(uint32_t* maps, uint32_t* textures);
int pica_copy_tex_fits(const PicaTex* t, uint32_t tw, uint32_t th, int rgb565);
/* Whether t is of that format and at least tw x th (a copy's texture kept at another size). */
int pica_copy_tex_at_least(const PicaTex* t, uint32_t tw, uint32_t th, int rgb565);
/* Draws the window win (x, y, w, h; EFB pixels, rows as GX's: divided by yscale in the EFB) of the
 * EFB into dst. alpha_one: the EFB format has no alpha. chan: -1 as is; 0-3 that channel (r, g, b,
 * a) in all four (one-channel copy formats, as GX reads them back); 5 red in rgb, alpha kept (RA4,
 * RA8). */
void pica_efb_copy_to_ch(PicaTex* dst, int alpha_one, int chan, const float win[4], float yscale);
/* The same from the EFB's depth buffer (a Z copy: GX's pixel format Z24): its 32-bit texels as
 * they are, depth's three bytes and the stencil byte (pica_efb_readback chan 6 makes GX's Z24X8
 * of them). */
void pica_efb_depth_copy_to(PicaTex* dst, const float win[4], float yscale);
void pica_efb_uv(float x, float y, float* s, float* t);
/* A map pass over GX pixels (0, 0) to (right, bottom): until called again with 0, 0, they go onto
 * the EFB texture texel for texel (or as finely as its 512x256 holds them), the GX top row at its
 * top, rather than at render_size's scale. The draws, scissors, clears and copies in between use
 * it (a map the game draws back and copies, such as a goop map, kept at its own resolution). */
void pica_efb_map_pass(float right, float bottom);
/* Asks for the copy just made into t (an RGBA8 copy texture) to be written to the game's memory
 * at dest (two frames later): dw x dh texels of a one-byte GX format (8x4 tiles, tilesPerRow
 * tiles a row), channel chan (0-3: r, g, b, a; 4: luminance) of the source rectangle (EFB
 * pixels); chan 6: a depth copy (pica_efb_depth_copy_to) as GX's Z24X8 (4x4 tiles of 64 bytes,
 * tilesPerRow of them a row). */
void pica_efb_readback(PicaTex* t, void* dest, int dw, int dh, int tilesPerRow, int chan, float x, float y, float w,
                       float h);
/* The same, and *done set to doneVal once dest is written (the GX peeks: EFB values the game reads
 * back, gx3ds_backend.cpp peekZ / peekColor). */
void pica_efb_readback_flag(PicaTex* t, void* dest, int dw, int dh, int tilesPerRow, int chan, float x, float y,
                            float w, float h, volatile uint32_t* done, uint32_t doneVal);
/* A depth copy's readback left as the copy texture's own texels (the part covering the source
 * rectangle), for a reader that wants only a few points of it: pica_rb_raw_z24 decodes one. dest
 * holds cap bytes; if the part doesn't fit, the readback is converted as chan 6 instead (dw x dh,
 * (dw + 3) / 4 tiles a row), which pica_rb_raw_z24 also reads. */
void pica_efb_readback_raw_z(PicaTex* t, void* dest, uint32_t cap, int dw, int dh, float x, float y, float w, float h,
                             volatile uint32_t* done, uint32_t doneVal);
/* The depth (24 bits) at destination texel (x, y) of a readback written by pica_efb_readback_raw_z. */
uint32_t pica_rb_raw_z24(const void* dest, int x, int y);
/* The readback asked for dest this frame tagged (the backend's frame number), for
 * pica_efb_readback_same. */
void pica_efb_readback_tag(const void* dest, uint32_t tag);
/* The newest change number of the readbacks written into any part of [p, p + bytes) (0: none lately). */
uint32_t pica_readback_gen(const void* p, uint32_t bytes);
/* 1 with out[v] = how many of [p, p + bytes)'s bytes hold v, as of change number gen, when the
 * readbacks keep that count for exactly that memory; 0: count it yourself. */
int pica_readback_hist(const void* p, uint32_t bytes, uint32_t gen, uint32_t out[256]);
/* A new stage: the readbacks' byte counts are counted from memory again (the game set it up). */
void pica_readback_new_stage(void);
/* 1 when dest's latest readback wrote exactly what the one before it did and that one was tagged
 * one less (two copies in a row came out the same); *tag: the latest one's tag. */
int pica_efb_readback_same(const void* dest, uint32_t* tag);
/* The draws that follow on the bottom screen (1: the HUD there, settings.txt hud_screen) or the
 * EFB (0). Its picture is made at the first call; without VRAM for it the draws stay on the EFB. */
void pica_bottom_pass(int mode);
/* The stage's map under the bottom screen's HUD (mapview_3ds.cpp): fn draws it, on the render thread, each
 * frame the HUD clears the picture; pica_bottom_tris its draws (pixels of the 320x240 screen; t NULL:
 * one colour; rgba 0xRRGGBBAA, blended by its alpha). */
void pica_set_bottom_under(int (*prepare)(void), void (*paint)(void)); /* prepare: 1 when it differs from the last frame */
void pica_set_bottom_skip(int on); /* an unchanged bottom screen not drawn again (default on) */
void pica_bottom_tris(void* tex /* C3D_Tex* */, const float* xy, const float* uv, int n, uint32_t rgba);
/* Two textures (the map's goop and water), each at its own coordinates: tex's colour times rgba's, where
 * tex1's red reaches threshold at rgba's alpha and else nothing; threshold below 0: tex1's red a plain mask,
 * times tex's alpha and rgba's (tex repeating) */
void pica_bottom_tris2(void* tex, void* tex1, const float* xy, const float* uv, const float* uv1, int n, uint32_t rgba, int threshold);
/* The citro3d texture a draw would sample for t (its VRAM copy once there) */
void* pica_tex_c3d(PicaTex* t);
/* The channel a one-byte map's copy keeps its value in (0 red .. 3 alpha): its own in a texture it shares
 * with maps of its size (goop_pack), else red. */
int pica_tex_map_chan(PicaTex* t);
/* The channel of tex1 the next pica_bottom_tris2 reads its map from (0 red .. 3 alpha); back to red after it. */
void pica_bottom_map_chan(int chan);
/* A rectangle (GX pixels) for pica_bottom_pass's save and restore modes; 0 when the cache cannot hold it. */
int pica_bottom_rect(int slot, int x0, int y0, int x1, int y1);
/* 1 once after the bottom screen's picture was cleared for a frame without the HUD (then 0 again). */
int pica_bottom_lost(void);
/* 1 if the two rectangles (pica_bottom_rect slots) share no tile of the bottom screen's picture. */
int pica_bottom_apart(int slotA, int slotB);
/* Before the renderer starts: make the bottom screen's picture (settings.txt hud_screen = bottom). */
void pica_set_hud_bottom(int on);
/* Before the renderer starts: keep 64 KB of VRAM to restore the HUD's unchanged parts from
   (settings.txt hud_redraw = changes; always redraws all of it and needs none). */
void pica_set_hud_cache(int on);
/* The HUD drawn into its own see-through layer, laid over the bottom screen's map each frame (before
 * the first frame); pica_hud_layer: it was made (VRAM). */
void pica_set_hud_layer(int on);
int pica_hud_layer(void);
/* The EFB-copy textures' VRAM arena: in use now, most in use so far, and its size (0: none). */
void pica_copy_arena(uint32_t* usedKB, uint32_t* peakKB, uint32_t* totalKB);
/* KB of the EFB copies' VRAM region lent to textures (they give it back at a new stage, or when a copy
 * finds no room). */
uint32_t pica_copy_region_lent_kb(void);
/* A new stage loads: the textures lent the copies' region give it back, so the stage's copies find it
 * whole. Any thread. */
void pica_vram_new_stage(void);
/* Resident vertex pages copied into VRAM (settings.txt vertex_vram; on by default). A draw of a
 * page's bytes [from, end) of arena generation gen: where to draw the page from (its copy or it). */
void pica_set_vertex_vram(int on);
const void* pica_vertex_vram(const void* page, uint32_t gen, uint32_t from, uint32_t end);
/* The EFB's spare rows lent to resident vertices (pica_draw.c, s_spareAt): KB lent now (0 once a
 * stage's map pass took them back), KB of copies there, take-backs so far. */
void pica_efb_spare_stats(uint32_t* lentKB, uint32_t* usedKB, uint32_t* takes);
void pica_vertex_vram_stats(uint32_t* kb, uint32_t* segs, uint32_t* permille, uint32_t* copies, uint32_t* gaveTex,
                            uint32_t* gaveCopies, uint32_t* swaps);
/* Testing (autorun.txt copy_arena_kb): a smaller arena, set before the renderer starts. */
void pica_set_copy_arena_kb(uint32_t kb);
/* Testing (autorun.txt vram_hog_kb): that much VRAM taken away at the start. */
void pica_set_vram_hog_kb(uint32_t kb);
/* The bytes of texture VRAM copies dropped so far to make room for EFB copies. */
uint32_t pica_vram_given_to_copies(void);
uint32_t pica_readbacks(void);
uint32_t pica_copies(void);
/* Debug viewer: cycles what the top screen shows between the EFB (0) and each EFB copy of the
 * previous frame (1..n); returns the new view. */
int pica_cycle_view(void);
int pica_view(void);
int pica_view_count(void);

/* ---- GX mode: GameCube vertices transformed by the vertex shader -------------------------
 * The vertices are the GX front half's packed format (position at 0; see gx_internal.h
 * VtxFmtLayout); fields the draw does not use are skipped. Offsets are -1 for absent fields:
 * those read fixed values (normal (0, 0, 1), matrix index fixed_idx). */
#define PICA_GX_MTX_ROWS 30 /* XF position/normal matrix rows the shader can index (PNMTX0-9) */

typedef struct {
	uint16_t stride;
	int16_t off_nrm, off_clr, off_tex[3], off_mtx;
	int16_t fixed_idx;
	uint8_t ind_off; /* unit 0's coordinate moved per vertex: (s, t) floats from pica_gx_ind_off (v7) */
} PicaGxLayout;

typedef struct {
	float F[4][4];  /* view space -> clip: pica_gx_projection */
	float EV[4], EK; /* stereo: the eye's shift in clip space, and the distance it starts at (pica_gx_eye) */
	float T[6][4];  /* texture unit u: rows 2u, 2u+1 over its source vector */
	float TQ[4];    /* unit 0's q row when its texgen is projective (PicaState.proj0), as texcoord0w */
	float TQ1[4];   /* then units 1 and 2's, divided per vertex: their q row, or (0, 0, 0, 1) */
	float W[6][4];  /* unit u's source: W[2u] = (pos, normal, tex a, tex b), W[2u+1].x = tex c */
	float CS[4];    /* colour = vertex colour * CS + CM (0..1): the channel's material */
	float CM[4];
	/* GX lighting, when lit (gx_pass.v.pica): the material times clamp(AMB + each light's LC times
	 * its diffuse term max(N.L, LF.x) * LF.y + LF.z), L from the vertex to LP (view space); a spot
	 * light (bit i of attn) also times max(0, LA . (1, c, c^2)) / (LK . (1, d, d^2)), c = max(L . LD, 0),
	 * d the distance to it. */
	float AMB[4];
	float LP[2][4], LC[2][4], LF[2][4];
	float LA[2][4], LK[2][4], LD[2][4];
	uint8_t lit, lights; /* lit: lighting with normals; lights: 0-2 */
	uint8_t attn;        /* bit i: light i is attenuated (LA, LK, LD); bit 4 + i: as a specular light */
	uint8_t pdv;         /* units 1 and 2's texgens are projective, with one q row (TQ1) */
} PicaGxUniforms;

/* The free tail of this frame's vertex ring (begins a frame if none is open): a batch can be
 * decoded there and drawn in place. pica_ring_claim then reserves the bytes it used; it fails
 * (returns 0) when anything else took ring space meanwhile. */
void* pica_ring_tail(uint32_t* avail);
int pica_ring_claim(const void* p, uint32_t bytes);

/* Room for raw vertex bytes and indices in this frame's ring (as pica_alloc). */
int pica_alloc_raw(uint32_t vbytes, uint32_t nidx, void** verts, uint16_t** idx);
/* F for GX-mode draws: the PICA projection applied after o (view space -> EFB pixels and
 * GameCube depth, homogeneous; rows). */
void pica_gx_projection(const float o[4][4], PicaGxUniforms* u);
/* Stereo (#87): the next projections' eye shift (EFB pixels at infinity, 0: none) and the view
 * distance it starts at; nearer is drawn at the screen's depth. */
void pica_gx_eye(float shift, float converge);
/* Draws GX-mode triangles. pos_rows/nrm_rows are XF matrix rows 0-29 (normal rows padded); the
 * position rows in matrices_dirty (bit r: row r changed since the last call) are uploaded again,
 * where they differ. Returns 0 when the layout cannot be expressed (draw it in CPU mode instead). */
int pica_draw_gx(const void* verts, uint32_t nverts, const PicaGxLayout* L, const uint16_t* idx, uint32_t nidx,
                 const PicaGxUniforms* u, uint32_t matrices_dirty, const float (*pos_rows)[4], const float (*nrm_rows)[4],
                 const PicaState* st);

/* Draws triangles from the last pica_alloc. */
void pica_draw_triangles(const PicaVtx* verts, const uint16_t* idx, uint32_t nidx, const PicaState* st);
/* The caller's promise for the next pica_draw_gx or pica_draw_triangles (0: none): its state (and
 * for pica_draw_gx its layout) is as it was the last time the caller gave this same number with
 * the same state object. The draw then skips comparing them with what was sent last. */
extern uint32_t pica_draw_same;
/* With PicaGxLayout.ind_off: the next pica_draw_gx's per-vertex offsets of unit 0's coordinate, two
 * floats a vertex, numbered as its vertices (entries no index reaches may lie outside the buffer:
 * never read). Added after the texgen, times q for a projective one, as the CPU path's split adds
 * them. */
extern const float* pica_gx_ind_off;
/* The start of this frame's vertex ring (pica_ring_tail's memory, and pica_alloc_raw's). */
const void* pica_ring_start(void);

/* Clears colour (0xRRGGBBAA) and depth (24-bit) of the frame in progress, or of the next one. */
void pica_clear(uint32_t rgba, uint32_t depth24);
/* Clears an EFB rectangle (EFB pixels) of the frame in progress, in order with its draws, as a
 * texture copy's clear does. */
void pica_clear_rect(float x, float y, float w, float h, uint32_t rgba, uint32_t depth24);

/* Ends and presents the frame in progress (a GX display copy): the EFB onto the top screen. */
void pica_present(void);
/* The next pica_present's frame kept off the top screen (1), which keeps its last picture: a stage's
 * warm-up (gx3ds_backend.cpp, GX3DS_HideFrames). */
void pica_present_hide(int on);

/* Draws and drops made because the ring or command buffer was full (for the status screen). */
uint32_t pica_dropped(void);
/* The most vertex-ring bytes a frame used since the last call, and one frame's capacity. */
uint32_t pica_ring_peak(void);
uint32_t pica_ring_capacity(void);
/* Kernel threads this process holds now, or -1 if unknown (the limit is 32: [perf] watches for leaks). */
int pica_kernel_threads(void);
/* Draws dropped so far because a vertex/index ring or the GPU command buffer was full. */
void pica_drop_reasons(uint32_t* ring, uint32_t* cmdbuf);
/* Most GPU command bytes a frame used since the last call (reset by it), and the buffer's size. */
uint32_t pica_cmd_peak(void);
uint32_t pica_cmd_capacity(void);
/* Linear (GPU-visible) memory still free, in bytes. */
uint32_t pica_linear_free(void);
/* A texture that finds no linear memory calls fn(bytes wanted) first, which frees what it can
 * (returns the bytes freed), then tries once more (#228). Counts: failed for good, saved so. */
void pica_set_linear_relief(size_t (*fn)(size_t want));
void pica_tex_linear_stats(uint32_t* failed, uint32_t* relieved);
/* Mid-frame submissions of the command list so far (the GPU starts on a frame's first parts). */
uint32_t pica_splits(void);
/* The GX queue's entry counters, for stall reports. */
const char* pica_queue_state(void);
/* Mid-frame submission on (default) or off. */
void pica_set_split(int on);
/* Overlapped frames: the CPU builds the next frame while the GPU draws the last (pica_draw.c). */
void pica_set_overlap(int on);
/* Linear memory for resident vertices, written back for the GPU with pica_flush; pica_gpu_idle
 * waits for every frame handed to the GPU. */
void* pica_linear_alloc(uint32_t bytes);
void pica_linear_free_block(void* p);
void pica_flush(const void* p, uint32_t bytes);
void pica_gpu_idle(void);
/* Before the first frame: the 5 MB vertex ring (for the CPU vertex path or no resident vertices). */
void pica_set_big_ring(int on);
/* Starts fn(arg) on another CPU core (2, else 1), detached; returns the core, or -1. Two one-shot
 * events (0, 1) for it and the thread that started it to wake each other. */
int pica_thread_start(void (*fn)(void*), void* arg);
/* Starts fn(arg) on core 1 for the GX thread (events 2 and 3); returns 1, or -1. */
int pica_gx_thread_start(void (*fn)(void*), void* arg);
void pica_event_wait(int i);
void pica_event_signal(int i);
void pica_poll_pause(void);  /* between a polling thread's checks (ends its slice in Azahar) */
int pica_overlap(void);
/* GPU completions the frame-start watchdog had to supply (the hardware never reported them). */
uint32_t pica_lost_completions(void);
/* System ticks spent waiting in C3D_FrameBegin for the GPU to finish the previous frame. */
uint64_t pica_wait_ticks(void);
/* Sum of citro3d's GPU drawing time (ms) over the frames begun so far. */
double pica_gpu_ms_sum(void);
/* System ticks so far in each part of pica_present's frame end (overlapped frames). */
enum {
	PICA_END_PASS,       /* the present pass: the EFB drawn onto the top screen */
	PICA_END_RINGS,      /* vertex and index rings written back */
	PICA_END_PARTS,      /* waiting for parts sent mid-frame */
	PICA_END_SUBMIT,     /* the last command list queued */
	PICA_END_HEAP_FLUSH, /* the whole linear heap written back */
	PICA_END_WAIT,       /* waiting for the GPU's previous frame */
	PICA_END_RB_INVAL,   /* readback buffers' cache invalidated */
	PICA_END_RB_CONVERT, /* readbacks converted into the game's memory */
	PICA_END_RB_FETCH,   /* readback buffers allocated, copies from VRAM queued */
	PICA_END_RUN,        /* screen transfer queued, the queue started */
	PICA_END_COUNT
};
void pica_end_ticks(uint64_t out[PICA_END_COUNT]);
/* Cycles the GPU test mode (0 normal, 1 game draws scissored to 8x8 pixels); returns the new mode. */
int pica_cycle_gpu_test(void);
int pica_gpu_test(void);
void pica_set_gpu_test(int mode);  /* 0 normal, else a test (pica_draw.c, s_gpuTest: 1-9) */
int pica_gpu_test_seen(void);     /* a test may have touched the frame being drawn: keep map copies */
/* Before pica_init: the pixels the game draws (settings.txt render_size, at most 512x256) and the
 * picture's shape on the top screen (aspect: 0 stretched to 5:3, 1 4:3 pillarboxed). */
void pica_set_render_size(int w, int h);
/* The drawn pixels per GX pixel across and down (render_size over 640x448). */
void pica_render_scale(float* kx, float* ky);
/* Textures moved out of VRAM to make one stretch for a larger one drawn often (so far). */
uint32_t pica_vram_moved(void);
/* Textures that found no room in VRAM when they wanted a copy there (so far). */
uint32_t pica_vram_no_room(void);
/* The texture's VRAM copy without its first `skip` levels (drawn at that size; 0: all of it); the
 * copy is made again when this changes, the texture drawn from FCRAM meanwhile. */
void pica_tex_set_vram_skip(PicaTex* t, int skip);
/* The texture drawn with its level 0 alone whenever it is drawn whole: its other levels are only
 * for VRAM copies at a smaller size (pica_tex_set_vram_skip). */
void pica_tex_level0_only(PicaTex* t);
void pica_set_aspect_43(int on);
float pica_efb_pixel_aspect(void); /* one EFB pixel's width over its height on the top screen */
void pica_set_heap_flush(int on);  /* 0: no whole-linear-heap flush at frame end (pica_draw.c; on by default) */
int pica_heap_flush(void);
/* Non-zero: the draws that follow are scissored to 8x8 pixels (per-object GPU cost). */
void pica_set_draw_cut(int cut);
/* Textures in VRAM while space allows (on by default). */
void pica_set_vram_textures(int on);
/* 1 (default): VRAM to the textures draws bind most (vram_place); 0: first come, first served. */
void pica_set_vram_placement(int byUse);
uint32_t pica_vram_displaced(void); /* VRAM copies that gave way to textures bound more often */
/* Checks VRAM texture copies against their originals now and then ([vram] log lines). */
void pica_set_vram_check(int on);
/* Unchanged GPU settings skipped piece by piece (on by default); off: a draw whose state differs
 * at all sends all of it again, as before. */
void pica_set_state_skip(int on);
/* Writes the goop map readbacks as sdmc:/sms/goop-*.pgm files at readbacks 0, 1, 30 and 300. */
void pica_set_readback_dumps(int on);
uint32_t pica_vram_copies(void);
uint32_t pica_vram_evicted(void);
uint32_t pica_vram_animated(void);
void pica_tex_stats(uint32_t* vramKB, uint32_t* vramCount, uint32_t* linKB, uint32_t* linCount, uint32_t* vramFreeKB);
/* 4-bit grey textures (L4, I4) holding an L8 copy in VRAM (the GPU reads L4 only from FCRAM): how many,
 * their copies' KB, and KB expanded into such copies so far. */
void pica_l4_vram_stats(uint32_t* count, uint32_t* kb, uint32_t* expandedKB);
/* For a hang report: what the renderer is doing on the game thread, and draws in this frame. */
const char* pica_where(void);
/* Stereoscopic 3D (#87): a right-eye top screen target (before pica_init), whether it exists, and
 * the left eye's picture put on the top screen with the frame left open for the right eye's draws
 * (pica_present then puts the right eye's on the right-eye target and ends the frame). */
void pica_set_stereo(int on);
/* The top screen's framebuffers in VRAM (#210; before pica_init): two, 562 KB (0: libctru's, in
 * FCRAM); pica_screen_vram: whether they were taken. */
void pica_set_screen_vram(int on);
void pica_set_screen_copy_one(int on);
void pica_set_screen_bits(int bits); /* settings.txt screen_bits: 16 = RGB565 screens [lossy] */
void pica_set_screen_dither(int on); /* settings.txt screen_dither (with screen_bits = 16) */
int pica_screen_vram(void);
int pica_stereo_ready(void);
float pica_slider_3d(void); /* the 3D slider, 0 to 1 (osGet3DSliderState) */
void pica_force_slider_3d(float v); /* (testing: the slider read as v) */
void pica_present_left(void);
uint32_t pica_frame_draws(void);
/* Runs a frame's pieces one at a time and logs which, if any, the GPU never finishes ([gputest]
 * lines); returns 0 at the first that hangs. Call before the game thread starts. */
int pica_selftest(void);
/* Times the GPU's per-vertex cost under several vertex setups ([vbench] lines, about a second).
 * Call after pica_selftest, before frames overlap. Touch held at launch (main.cpp). */
void pica_vertex_bench(void);
/* GPU state sent so far: texture binds, combiner stages, matrix-row uniforms, other uniform
 * vectors, bool uniforms, draws. */
void pica_state_stats(uint32_t out[6]);
/* Counts so far of what the GPU does besides the GX-mode draws: CPU-path draws, EFB copies, their
 * pixels, copies' rectangle clears, their pixels, EFB fills, render-target switches. */
void pica_fixed_stats(uint32_t out[7]);
/* On: every draw is submitted and waited for on its own, and one the GPU never finishes is logged
 * ([gpucheck] lines) with its layout, textures and combiner stages. Very slow. */
void pica_set_gpu_check(int on);
/* Readbacks of one-channel maps packed four texels to a pixel on the GPU before they are fetched
 * (on by default; off: fetched as RGBA8, as before: for A/B runs). */
void pica_set_readback_pack(int on);
/* Packed readbacks compared with the map's last on the GPU and converted only in the tiles that
 * changed (#79; on by default; off: converted whole, for A/B runs). */
void pica_set_readback_tiles(int on);
void pica_efb_readback_rect(int ok, const float* rects, int n, int lo, int hi);
void pica_set_readback_rect_check(int on); /* autorun.txt readback_rect_check (testing) */
/* The destination of this frame's readback was written by the CPU since its last readback (the
 * stage set it up again): it is converted whole, not only where the map changed. */
void pica_efb_readback_full(const void* dest);
/* A new stage: the readbacks' pack, mask and scratch targets not used in this frame freed. */
void pica_readback_stage_sweep(void);
/* Quitting: no more GPU work is submitted from any thread after this. */
void pica_request_stop(void);

/* The render thread's zone (#147): what it is doing in one byte, which the zone sampler on core 2
 * counts every 100 us (prof_3ds.cpp, autorun.txt gx_zones) beside the GX thread's GXPC_Zone. Its
 * named [perf] phases covered only about half of its busy time on a console; the samples cover all
 * of it, untimed parts included, without reading the tick counter thousands of times a frame.
 * The writes exist only in profile builds: the GX library built with GX_ZONES=1 (the backend's
 * zones) and the game with make ZONES=1 (pica_draw.c's, inside submit and present). */
enum PicaRenderZone {
	RZ_LOOP,        /* the ring's loop between records */
	RZ_IDLE,        /* nothing queued: polling or asleep */
	RZ_STATE,       /* a state record's registers taken in */
	RZ_DRAW_SETUP,  /* a draw record unpacked, map pass checks, the draw's own checks before TEV */
	RZ_SKIN,        /* skinned culling */
	RZ_TEV,         /* TEV setup: the fast-state check, cache lookup, translation */
	RZ_TEX,         /* textures for the draw's maps (textureForMap) */
	RZ_PROJ,        /* projective texgen and stereo view checks */
	RZ_DENSITY,     /* texture_reduce's density measuring */
	RZ_INDIRECT,    /* indirect planning and the indirect GPU draws */
	RZ_UNIFORMS,    /* drawGpu's checks and uniforms: texgen matrices, lights, colours, projection */
	RZ_XFORM,       /* drawGpu's vertex and index copies into the ring */
	RZ_SUBMIT,      /* pica_draw_gx, where not split below */
	RZ_CPU_PATH,    /* a draw transformed on the CPU */
	RZ_MAP_NOTE,    /* map pass bookkeeping after a draw (mpNoteDraw) */
	RZ_J3D,         /* native J3D records: materials, XF words, verify signatures */
	RZ_COPY,        /* an EFB copy record, besides its parts below */
	RZ_COPY_GPU,    /* the copy's GPU work */
	RZ_READBACK,    /* a copy read back to memory (the CPU converts it) */
	RZ_PEEK,        /* the CPU's depth and colour peeks */
	RZ_SCREEN,      /* bottom screen pass switches */
	RZ_PRESENT,     /* the display copy: pica_present, besides the GPU waits */
	RZ_P_STATE,     /* pica_draw_gx: apply_state (blend, depth, combiners, textures) */
	RZ_P_UNIF,      /* pica_draw_gx: layout, matrix rows and uniforms */
	RZ_P_BUFFER,    /* pica_draw_gx: the vertex buffer set (set_buffer2) */
	RZ_P_DRAW,      /* pica_draw_gx: citro3d's draw call, the second pass, mid-frame splits */
	RZ_GPU_WAIT,    /* waiting for the GPU: frame begin, overlapped frame end, drained parts */
	RZ_U_CULL,      /* drawGpu: chunkCull, the batch's off-screen chunks left out */
	RZ_U_TEXGEN,    /* drawGpu: texture units' texgen rows composed */
	RZ_U_LIGHT,     /* drawGpu: colour channels and lights */
	RZ_U_PROJ,      /* drawGpu: projection, stereo, pica_gx_projection */
	RZ_U_ROWS,      /* drawGpu: matrix rows refreshed where XF memory changed */
	RZ_COUNT
};
extern volatile uint8_t GX3DS_RZone;
#if GX_ZONES
#define PICA_RZONE(z) (GX3DS_RZone = (uint8_t)(z))
#define PICA_RZONE_SAVE() const uint8_t rz_prev_ = GX3DS_RZone
#define PICA_RZONE_RESTORE() (GX3DS_RZone = rz_prev_)
#else
#define PICA_RZONE(z) ((void)0)
#define PICA_RZONE_SAVE() ((void)0)
#define PICA_RZONE_RESTORE() ((void)0)
#endif

#ifdef __cplusplus
}
#endif
#endif
