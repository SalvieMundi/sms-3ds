/* PICA200 draw path for the GX back end: see pica_draw.h. */
#include "pica_draw.h"
#include "pad_3ds.h" /* sms3ds_park */

#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "gx_pass_shbin.h"
#include "gx_proj_shbin.h" /* gx_pass with projective texgens on the GPU path (gpu_projective = on) */
#include "vshader_shbin.h" /* the bring-up shader: [vbench] I1 (two outputs) */

/* The bottom screen's picture (RGB565, as the screen is set while it shows: main.cpp) */
#define BOTTOM_TRANSFER_FLAGS                                                                      \
	(GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |                 \
	 GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) | \
	 GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
/* The top screen's picture (s_top), RGB8 as the screen is: nothing reads its alpha (one opaque
 * quad of the EFB texture over it), so RGBA8 only cost 94 KB more of VRAM. */
#define DISPLAY_TRANSFER_FLAGS8                                                                    \
	(GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |                 \
	 GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
	 GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))
/* settings.txt screen_bits = 16 [lossy] (pica_set_screen_bits): the top screen's picture and
 * buffers in RGB565, as the bottom screen's already were (and with screen_copy = one, the bottom's
 * in RGB565 again rather than RGB8). A third less of each in VRAM, about 506 KB with screen_copy =
 * one, given to the texture pool; each screen transfer moves a third fewer bytes. The picture keeps
 * 5, 6 and 5 bits of red, green and blue: gradients (the sky) may band. Set before pica_init. */
static int s_scr16 = 1;
void pica_set_screen_bits(int bits) { s_scr16 = bits == 16; }
/* (s_scr16) The present quad dithered: an 8x8 ordered pattern, half a step of RGB565 either way,
 * added as the EFB's RGBA8 picture is written into the 16-bit one, so smooth gradients (the sky)
 * show a fine grain rather than bands. One texture stage on one quad a frame. */
static C3D_Tex s_ditherTex;
static int s_ditherOk, s_presentDither, s_dither = 1;
void pica_set_screen_dither(int on) { s_dither = on != 0; }
static void dither_init(void)
{
	static const uint8_t bayer[8][8] = {{0, 32, 8, 40, 2, 34, 10, 42},  {48, 16, 56, 24, 50, 18, 58, 26},
	                                    {12, 44, 4, 36, 14, 46, 6, 38},  {60, 28, 52, 20, 62, 30, 54, 22},
	                                    {3, 35, 11, 43, 1, 33, 9, 41},   {51, 19, 59, 27, 49, 17, 57, 25},
	                                    {15, 47, 7, 39, 13, 45, 5, 37},  {63, 31, 55, 23, 61, 29, 53, 21}};
	if (!C3D_TexInit(&s_ditherTex, 8, 8, GPU_RGBA8)) return;
	uint8_t* d = (uint8_t*)s_ditherTex.data;
	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 8; x++) {
			const int m = (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3;
			const float t = (bayer[y][x] + 0.5f) / 64.0f - 0.5f; /* -0.5 .. 0.5 */
			uint8_t* p = d + (size_t)m * 4;                     /* A B G R */
			p[0] = 255;
			p[1] = (uint8_t)(128 + (int)lroundf(t * 8.0f)); /* blue: 5 bits, a step of 8 */
			p[2] = (uint8_t)(128 + (int)lroundf(t * 4.0f)); /* green: 6 bits, a step of 4 */
			p[3] = (uint8_t)(128 + (int)lroundf(t * 8.0f)); /* red */
		}
	C3D_TexFlush(&s_ditherTex);
	C3D_TexSetFilter(&s_ditherTex, GPU_NEAREST, GPU_NEAREST);
	C3D_TexSetWrap(&s_ditherTex, GPU_REPEAT, GPU_REPEAT);
	s_ditherOk = 1;
}
#define SCR_BPP (s_scr16 ? 2u : 3u)
#define DISPLAY_TRANSFER_FLAGS (s_scr16 ? BOTTOM_TRANSFER_FLAGS : DISPLAY_TRANSFER_FLAGS8)

/* A frame's vertices and indices live in one half of each ring; the other half belongs to the
 * frame the GPU may still be drawing. */
/* Per frame. Delfino Plaza peaks near 2.4 MB with resident vertices (the rest of linear memory goes
 * to them); without them, or on the CPU vertex path, it needs 5 MB (pica_set_big_ring). */
static uint32_t s_vringBytes = 3584u << 10;
#define VTX_RING_BYTES s_vringBytes
#define IDX_RING_BYTES (1u << 20)
#define CMDBUF_BYTES   (1u << 20)
/* Command-buffer words a draw may not eat into: the rest of the frame's state and its end. */
#define CMDBUF_RESERVE_WORDS (32u << 10 >> 2)

/* The frame is drawn into an offscreen "EFB" texture (unrotated, covering the GameCube's
 * 640x448 EFB), so EFB copies can be GPU texture copies of it; a display copy draws it onto
 * the rotated top screen as one quad. */
#define EFB_TEX_W 512
#define EFB_TEX_H 256
/* The EFB texture is stored sideways (#218): EFB_TEX_H texels wide, EFB_TEX_W rows, the picture's
 * columns along its rows. A texture's memory runs its rows last first, so the rows past the
 * picture's last column (400 of 512 at render_size 400x240) are the first bytes of its memory,
 * which can be lent out on stages that never draw there. The EFB's texel (u across the picture,
 * v up from its bottom row, as pica_efb_uv lays it) is the texture's column EFB_TEX_H - v and row
 * u: a quarter turn, so triangles keep their facing. */

static int s_ready, s_failed, s_in_frame;
void pica_set_big_ring(int on) { if (!s_ready) s_vringBytes = (on ? 5120u : 3584u) << 10; }
/* The part of the EFB texture the game draws into (settings.txt render_size), from its first column
 * and its EFB-bottom row: the texture keeps its power-of-two size, and fewer pixels drawn is less
 * GPU fill, at the cost of finer detail and of coarser screen copies (the water's; map passes keep
 * the goop's maps at their own resolution: pica_efb_map_pass). */
static uint16_t s_efbW = EFB_TEX_W, s_efbH = EFB_TEX_H;
static int s_aspect43; /* settings.txt aspect = 4:3: the picture pillarboxed rather than stretched to 5:3 */
void pica_set_render_size(int w, int h)
{
	if (s_ready) return;
	s_efbW = (uint16_t)(w < 64 ? 64 : w > EFB_TEX_W ? EFB_TEX_W : w);
	s_efbH = (uint16_t)(h < 64 ? 64 : h > EFB_TEX_H ? EFB_TEX_H : h);
}
void pica_set_aspect_43(int on) { if (!s_ready) s_aspect43 = on; }
/* A map pass (pica_efb_map_pass): EFB texels per GX pixel across and down, the GX top row at the
 * texture's top; 0 outside one. Otherwise the drawn part's scale (render_size) with the GX top row
 * at its top. efb_kx/ky/top: that mapping, for every conversion from GX pixels to EFB texels. */
static float s_mapKx, s_mapKy;
static inline float efb_kx(void) { return s_mapKx > 0.0f ? s_mapKx : (float)s_efbW / PICA_EFB_WIDTH; }
static inline float efb_ky(void) { return s_mapKy > 0.0f ? s_mapKy : (float)s_efbH / PICA_EFB_HEIGHT; }
void pica_render_scale(float* kx, float* ky)
{
	*kx = (float)s_efbW / PICA_EFB_WIDTH;
	*ky = (float)s_efbH / PICA_EFB_HEIGHT;
}
static inline float efb_top(void) { return s_mapKx > 0.0f ? (float)EFB_TEX_H : (float)s_efbH; }
static inline uint16_t efb_vw(void) { return s_mapKx > 0.0f ? EFB_TEX_W : s_efbW; }
static inline uint16_t efb_vh(void) { return s_mapKx > 0.0f ? EFB_TEX_H : s_efbH; }
/* How much wider than tall one EFB pixel shows on the top screen: the 640x448 EFB over 400 (or, 4:3,
 * 320) of the screen's columns and its 240 rows. 2D drawn to look round on it divides its width by this. */
float pica_efb_pixel_aspect(void) { return (s_aspect43 ? 320.0f : 400.0f) / PICA_EFB_WIDTH * PICA_EFB_HEIGHT / 240.0f; }
static C3D_RenderTarget* s_top;
static C3D_RenderTarget* s_efb;
/* The bottom screen's picture (pica_bottom_pass: the HUD there, settings.txt hud_screen): portrait as
 * the screen, RGB565, no depth (the HUD tests none); made at the first pass. s_botOn: draws go there,
 * GX pixels (640x448) over the whole screen through a tilted projection. */
static C3D_RenderTarget* s_bot;
static int s_botOn, s_botDrawn, s_botShown, s_botWanted, s_botCacheWanted;
/* The HUD there redrawn only where it changed (pica_bottom_pass's modes): one rectangle of the
 * picture (the counters, which the HUD's sparkles fly over) saved after the HUD draws it and put
 * back before the sparkles are drawn again. s_botRect: the rectangles the game sets (GX pixels),
 * a ring so that each save or restore uses the one current when it was queued. */
#define BOT_CACHE_BYTES (64u << 10)
static uint8_t* s_botCache;
static int16_t s_botRect[16][4];
/* While the HUD is redrawn in part, its draws kept inside that part (its portrait pixels; 0: no
 * clip). s_botLost: the picture was cleared for a frame without the HUD (pica_bottom_lost). */
static int s_botClip, s_botClipU0, s_botClipV0, s_botClipU1, s_botClipV1;
static volatile int s_botLost;
void pica_set_hud_bottom(int on) { if (!s_ready) s_botWanted = on != 0; }
/* Drawn first on the bottom screen's picture each frame the HUD clears it (pica_bottom_pass 1), under the
 * HUD: the stage's map (source_game/mapview_3ds.cpp). On the render thread. */
static int (*s_botUnder)(void);   /* the map's state for this frame; 1: it differs from the last */
static void (*s_botPaint)(void);  /* ... and painted */
void pica_set_bottom_under(int (*prepare)(void), void (*paint)(void)) { s_botUnder = prepare, s_botPaint = paint; }
/* An unchanged bottom screen not drawn again (pica_set_bottom_skip; autorun bottom_skip = off: drawn
 * every frame): with the HUD's layer, a frame where the map's state and the layer are as they were
 * neither draws the screen nor hands it over (its copy to the display cost the GPU about 1.4 ms a
 * frame: bottom screen probe, console, 18 Dec); the screen shows what it showed. */
static int s_botSkip = 1;
static int s_botTouched;          /* the layer drawn on this frame (the HUD changed) */
static int s_botComposedLayer;    /* the last composed frame laid the layer over (s_botDrawn then) */
static int s_botComposeForce = 1; /* the next frame composed whatever happens (the first) */
static uint32_t s_botSkipped, s_botComposed;
void pica_set_bottom_skip(int on) { s_botSkip = on != 0; }
/* The HUD's own layer (pica_set_hud_layer, before the first frame: the bottom screen's map). With a
 * map under the HUD, the HUD's picture cannot stay on the screen between frames, as hud_redraw =
 * changes keeps it: the map moves under it. So the HUD is drawn into this see-through texture instead
 * (the same redraw only where it changed, its clears transparent, its draws writing coverage as
 * premultiplied alpha), and each frame the screen is cleared, the map drawn and the layer laid over it
 * (present_bottom). RGBA4. A texture is 256x512 at the least (powers of two), but only its 320 rows
 * the picture takes are allocated: a 256x320 render target (160 KB of VRAM, not 256), read as a
 * 256x512 texture whose memory would start 96 KB before it. The rows run last first in memory, so
 * the 192 rows never read (the texture's top) are the ones left out. */
#define HUD_LAYER_SKIP (192u * 256u * 2u)
static int s_hudLayerWanted, s_hudLayer;
static C3D_Tex s_hudTex;
static C3D_RenderTarget* s_hudRT;
void pica_set_hud_layer(int on) { s_hudLayerWanted = on != 0; }
int pica_hud_layer(void) { return s_hudLayer; }
static int s_stereoWanted;            /* pica_set_stereo */
/* The top screen's framebuffers in VRAM (#210; pica_set_screen_vram, settings.txt screen_vram):
 * libctru's are in FCRAM, and the frame's transfer into them took the GPU 2.6-3.6 ms a frame on a
 * New 3DS (FCRAM shared with three busy cores), into VRAM 1.2. Two top-screen buffers, 562 KB,
 * whether 3D is on or not (no VRAM moved when the slider moves): a frame drawn once goes into the
 * one not shown, and they are shown in turn; a stereo frame takes both, one an eye, so its
 * transfer may show while the screen is read (a tear). Taken before the texture pool; presented
 * with gspPresentBuffer as libctru's gfxPresentFramebuffer does (BGR8, stride 720; mode: the
 * format | 0x40 in 2D or 0x20 with 3D on | 0x300 for VRAM buffers). Only with overlapped frames
 * (they do the transfers themselves); else libctru's. */
static int s_scrVramWanted = 1;
static uint8_t* s_scrBuf[2];          /* the two buffers */
static int s_scrOn;                   /* both taken */
static int s_scrShown;                /* the buffer on the screen (2: both, a stereo frame's) */
static int s_scrSet;                  /* gspPresentBuffer's register set, in turn */
static int s_scrNext[2];              /* each queue's: the buffer its frame went into (2: both) */
void pica_set_screen_vram(int on) { if (!s_ready) s_scrVramWanted = on != 0; }
/* settings.txt screen_copy = one (#219, the default): both screens' pictures in one transfer. Each GSP job after the
 * frame's first waits for GSP to get time on core 1 (the GX thread holds 80% of it): about 1.5 ms
 * before the second screen's copy. With both pictures in one render target (the top's 400 rows, then
 * the bottom's 320, both 240 wide and RGB8) and both screens' buffers in VRAM, each pair in one
 * block, one transfer sends both. Costs about 525 KB of VRAM more (the bottom's buffers, its picture
 * in RGB8). With screen_vram, overlapped frames and the HUD on the bottom without its cache
 * (hud_redraw = always); a stereo frame (the 3D slider up) still sends the eyes and the bottom apart. */
static int s_oneCopyWanted, s_oneCopy;
static int s_botBuf;                  /* (s_oneCopy) the buffer the bottom screen shows: s_scrBuf[i]'s bottom part */
static int s_botSet;                  /* its gspPresentBuffer register set, in turn */
static int s_botNext[2];              /* each queue's: the buffer its bottom picture went into */
#define ONE_TOP_BYTES (240u * 400u * SCR_BPP)
#define ONE_BYTES (240u * 720u * SCR_BPP)
void pica_set_screen_copy_one(int on) { if (!s_ready) s_oneCopyWanted = on != 0; }
int pica_screen_vram(void) { return s_scrOn; }
static C3D_RenderTarget* s_topR;      /* the right eye's top screen picture (stereo) */
static int s_eyeR;                    /* pica_present_left done: this frame's present is the right eye's */
void pica_set_stereo(int on) { if (!s_ready) s_stereoWanted = on != 0; }
/* Stereo with the screen's buffers ours (screen_vram): one picture for both eyes, the left eye's
 * sent to its buffer before the right eye's is drawn over it; 281 KB of VRAM less than s_topR. */
static int s_topShared;
static int s_leftSent;                /* this frame's left eye in s_scrBuf[0] already */
int pica_stereo_ready(void) { return s_topR != NULL || s_topShared; }
static float s_sliderForced = -1.0f; /* pica_force_slider_3d (testing: autorun.txt stereo_slider) */
void pica_force_slider_3d(float v) { s_sliderForced = v; }
float pica_slider_3d(void) { return s_sliderForced >= 0.0f ? s_sliderForced : osGet3DSliderState(); }
void pica_set_hud_cache(int on) { if (!s_ready) s_botCacheWanted = on != 0; }
static inline C3D_RenderTarget* game_rt(void) { return s_botOn ? (s_hudLayer ? s_hudRT : s_bot) : s_efb; }
static C3D_Tex s_efbTex;
/* The EFB's spare rows (#218, see efb_spare_alloc): */
static uint8_t* s_spareAt[2];   /* colour, depth: the stretches' starts (the buffers' starts) */
static uint32_t s_spareBytes;   /* each stretch's size (0: none, render_size as wide as the EFB) */
static uint32_t s_spareRows;    /* the rows they are (picture columns from EFB_TEX_W - s_spareRows on) */
static int s_spareLend;         /* lent now: no map pass of this stage has needed the rows */
static int s_spareKept;         /* a map pass of this stage needed them: not lent until the next stage */
static uint32_t s_spareFrom;    /* lent from this frame on (efb_spare_frame) */
#define SPARE_WAIT 120          /* frames into a stage before they are lent */
static DVLB_s* s_dvlb;
static shaderProgram_s s_prog;
/* Vertex shader uniforms (shaders/gx_pass.v.pica) and the vertex mode they are set up for. */
static int s_uEV = -1, s_uEK = -1;
static int s_uF, s_uP, s_uN, s_uT, s_uTQ, s_uTQ1, s_uW, s_uCS, s_uCM, s_uAMB, s_uLP, s_uLC, s_uLF, s_uLA, s_uLK, s_uLD, s_bCpu;
static int s_bLit, s_bL[2], s_bA[2], s_bS[2], s_bTu[3], s_bTd[3], s_bPj; /* the GX shader's per-draw shortcuts */
static int s_projShader; /* gx_proj.v.pica is bound (pica_set_projective_shader) */
static C3D_Tex s_projTex; /* unit 0's texture in projection mode (PicaState.proj0) */
enum { MODE_NONE = -1, MODE_CPU = 0, MODE_GX = 1 };
static int s_mode = MODE_NONE;
static const C3D_Mtx* s_cpuProj; /* what F holds in CPU mode */
static int s_fIsCpu;              /* F currently holds s_cpuProj */
/* gx_setup's uniforms (all but the matrix rows) as the last GX draw sent them, and whether the
 * shader still holds them (cleared by whatever else writes those slots). */
static PicaGxUniforms s_uSent;
static int s_uSentValid;
static uint8_t s_uSentProj;
static PicaGxLayout s_gxLayout;   /* attribute setup of the last GX-mode draw */
static int s_gxLayoutValid;
static int s_gxMatricesLoaded;
static C3D_Mtx s_projTop; /* EFB pixels onto the rotated top screen (the present quad) */
static C3D_Mtx s_projEfb; /* EFB pixels onto the EFB texture (game draws) */
/* s_projEfb for the mapping in use: GX pixels over the viewport (efb_vw x efb_vh texels), so that
 * a GX pixel lands on efb_kx x efb_ky texels, the GX top row on the viewport's top. */
static C3D_Mtx s_projQuad; /* GX pixels (640x448) over the whole target: EFB copies' quads */
static void efb_proj_make(void)
{
	if (s_botOn) /* the bottom screen, rotated as the top one's present pass draws it */
		Mtx_OrthoTilt(&s_projEfb, 0.0f, (float)PICA_EFB_WIDTH, (float)PICA_EFB_HEIGHT, 0.0f, 0.0f, 1.0f, true);
	else {
		/* Upright, then turned onto the sideways texture: clip x from the upright clip y (the
		 * viewport's columns run against the picture's rows), clip y from its clip x. */
		Mtx_Ortho(&s_projEfb, 0.0f, efb_vw() / efb_kx(), efb_vh() / efb_ky(), 0.0f, 0.0f, 1.0f, true);
		const C3D_FVec r0 = s_projEfb.r[0], r1 = s_projEfb.r[1];
		s_projEfb.r[0] = FVec4_Scale(r1, -1.0f);
		s_projEfb.r[1] = r0;
	}
	s_projEfb.r[2].x = 0.0f;
	s_projEfb.r[2].y = 0.0f;
	s_projEfb.r[2].z = 1.0f;
	s_projEfb.r[2].w = 0.0f;
}
static C3D_Tex s_efbDepthTex; /* the EFB's depth buffer as an RGBA8 texture (Z copies) */

static uint8_t* s_vring[2];
static uint8_t* s_iring[2];
static uint32_t s_half, s_vused, s_iused;
static uint32_t s_vflushed, s_iflushed; /* ring bytes already written back for the GPU */
static uint32_t s_dropped, s_copies;
static uint32_t s_dropRing, s_dropCmd; /* why draws were dropped (pica_drop_reasons) */
static u32* s_cmdFrameStart;           /* where this frame's commands begin */
static uint32_t s_cmdPeakWords;        /* most command words a frame used (pica_cmd_peak) */
/* Mid-frame GPU submission (maybe_split). */
extern u8 __C3D_Context[];
void gxCmdQueueInterrupt(GSPGPU_Event irq); /* libctru gxqueue.c: GSP interrupt handler, not in its headers */
static gxCmdQueue_s* s_queue;    /* citro3d's GX queue, or NULL: no mid-frame submission */
static uint32_t s_splitAtWords;  /* cmd_words_used() at this frame's last split */
static uint32_t s_splits;        /* mid-frame submissions so far (pica_splits) */
static u16 s_partEntries; /* queue entries up to and including this frame's last part */
static uint32_t s_lostCompletions; /* GPU completions the watchdog supplied (pica_lost_completions) */
/* Off by default: with parts in flight, GSP stopped reporting GPU completions altogether after
 * a while (levels loading in Delfino Plaza; every later command "sent, 0 done"). R at launch. */
static int s_splitOff = 1; /* pica_set_split(0): whole frames only, as citro3d does */
void pica_set_split(int on) { s_splitOff = !on; }

static uint32_t s_ringPeak, s_ringPeakNow; /* vertex ring bytes used: most in a frame (pica_ring_peak) */

/* Copy viewer (pica_set_view): 0 shows the EFB as usual, n shows the n-th EFB copy made in the
 * previous frame instead, to inspect render-to-texture passes. */
#define MAX_VIEW_COPIES 4
static PicaTex* s_frameCopies[MAX_VIEW_COPIES];
static PicaTex* s_lastFrameCopies[MAX_VIEW_COPIES];
static uint8_t* s_pool; /* the textures' VRAM (pool_init, with the textures below) */
static uint32_t s_poolSize, s_poolUsed;
static void pool_init(void);
static int s_nFrameCopies, s_nLastFrameCopies, s_view;

static uint32_t s_clear_rgba = 0x000000FF, s_clear_depth = 0; /* stored: 1 - GameCube depth */
static int s_clear_pending = 1;

/* Last state sent, so unchanged state is not re-sent for every batch. */
static PicaState s_last;
static int s_last_valid;
/* Texture-content generation: bumped when texels may have changed (apply_state binds again). */
static uint32_t s_texGen;
/* pica_set_state_skip(0): unchanged settings are set again anyway (to compare). */
static int s_skipOff;

/* pica_request_stop: quitting. Every entry point goes through pica_init, so nothing new reaches
 * the GPU after this, and what is in flight finishes before the screens are shut down. */
static volatile int s_stopping;
static u32 s_stopThread; /* the thread that asked (the main thread, quitting): it never parks */
void pica_request_stop(void)
{
	svcGetThreadId(&s_stopThread, CUR_THREAD_HANDLE);
	__dmb();
	s_stopping = 1;
}
/* The HOME Menu (an APT suspend): the thread that draws stops between frames (below). */
static volatile int s_suspendReq;
static void suspend_pause(void);
static void pica_apt_hook(APT_HookType hook, void* param);
static aptHookCookie s_aptCookie;
static u32 s_initThread; /* the thread that made the context (the main thread): it never pauses */
/* In the GPU waits' loops: once the app is quitting, the thread waiting (the render thread) parks
 * rather than poll on, the GPU's completions gone with gfxExit (pad_3ds.h, sms3ds_park). */
static void park_if_stopping(void)
{
	if (!s_stopping) return;
	u32 id = 0;
	svcGetThreadId(&id, CUR_THREAD_HANDLE);
	if (id != s_stopThread) sms3ds_park();
}

/* libctru's linear heap has no lock of its own: with the GX back end's render thread
 * (gx3ds_backend.cpp) the game thread (resident vertices) and the render thread (textures, frames)
 * both allocate from it. Every linear allocation and free here takes this. */
static LightLock s_linLock = 1; /* 1: unlocked */
#define LIN_LOCK() LightLock_Lock(&s_linLock)
#define LIN_UNLOCK() LightLock_Unlock(&s_linLock)

/* VRAM for the EFB-copy textures first: 1.25 MB of the texture pool (s_copyLo to s_copyHi), where
 * copies go before anywhere else (copy_arena_alloc). Made from VRAM at large, a copy texture could
 * find it free but split into smaller pieces by texture copies (vram_try), and one that gets no
 * VRAM leaves the game sampling raw memory at its address (noise on screen). 1.25 MB: Bianco
 * Hills' copies take 1028 KB, Delfino Plaza's 772, Pianta Village's 708 (its goop map alone 512),
 * Noki Bay's 420; a copy that finds no room there gets VRAM elsewhere, made by evicting texture
 * copies if needed (pica_copy_tex_create).
 * Once a stage's copies are made, what they leave of it is lent to textures (copy_region_lend):
 * held apart for good, it was VRAM no texture could use (Noki Bay: 860 KB). Lent only once no copy
 * has been made for a while, and taken back at each new stage, before its copies come. */
#define COPY_ARENA_BYTES (1280u << 10)
#define COPY_UNIT 4096u
#define COPY_UNITS (COPY_ARENA_BYTES / COPY_UNIT)
static uint32_t s_copyRegion;         /* the copies' region's size (0: none) */
static uint32_t s_copyLo, s_copyHi;   /* and where it is in the pool (offsets) */
static uint32_t s_copyArenaUnits = COPY_UNITS; /* (pica_set_copy_arena_kb: smaller, for tests) */
static uint32_t s_vramHogKB; /* (pica_set_vram_hog_kb: VRAM taken away at the start, for tests) */
void pica_set_vram_hog_kb(uint32_t kb) { s_vramHogKB = kb; }
void pica_set_copy_arena_kb(uint32_t kb)
{
	const uint32_t u = (kb << 10) / COPY_UNIT;
	s_copyArenaUnits = u < 1 ? 1 : u > COPY_UNITS ? COPY_UNITS : u;
}
static uint32_t s_copyBytes, s_copyBytesPeak; /* copies' bytes in the region */
#define COPY_SMALL (256u << 10) /* copy_arena_alloc: smaller copies from the region's top */
/* Lending (copy_region_lend): frames since a copy was last made or found no room, and since a new
 * stage (pica_vram_new_stage) took the region back. */
#define COPY_LEND_AFTER 120
static uint32_t s_copyQuietFrame, s_lendBackFrame;
static volatile int s_lendBackReq;

/* The GX shader's uniform registers (gx_pass.v.pica or gx_proj.v.pica, whichever is bound). */
static void gx_shader_uniforms(void)
{
	shaderInstance_s* vs = s_prog.vertexShader;
	s_uF = shaderInstanceGetUniformLocation(vs, "F");
	s_uEV = shaderInstanceGetUniformLocation(vs, "EV");
	s_uEK = shaderInstanceGetUniformLocation(vs, "EK");
	s_uP = shaderInstanceGetUniformLocation(vs, "P");
	s_uN = shaderInstanceGetUniformLocation(vs, "N");
	s_uT = shaderInstanceGetUniformLocation(vs, "T");
	s_uTQ = shaderInstanceGetUniformLocation(vs, "TQ");
	s_uTQ1 = shaderInstanceGetUniformLocation(vs, "TQ1");
	s_uW = shaderInstanceGetUniformLocation(vs, "W");
	s_uCS = shaderInstanceGetUniformLocation(vs, "CS");
	s_uCM = shaderInstanceGetUniformLocation(vs, "CM");
	s_uAMB = shaderInstanceGetUniformLocation(vs, "AMB");
	s_uLP = shaderInstanceGetUniformLocation(vs, "LP");
	s_uLC = shaderInstanceGetUniformLocation(vs, "LC");
	s_uLF = shaderInstanceGetUniformLocation(vs, "LF");
	s_uLA = shaderInstanceGetUniformLocation(vs, "LA");
	s_uLK = shaderInstanceGetUniformLocation(vs, "LK");
	s_uLD = shaderInstanceGetUniformLocation(vs, "LD");
	s_bCpu = shaderInstanceGetUniformLocation(vs, "cpu");
	s_bLit = shaderInstanceGetUniformLocation(vs, "lit");
	s_bL[0] = shaderInstanceGetUniformLocation(vs, "l0");
	s_bL[1] = shaderInstanceGetUniformLocation(vs, "l1");
	s_bA[0] = shaderInstanceGetUniformLocation(vs, "a0");
	s_bA[1] = shaderInstanceGetUniformLocation(vs, "a1");
	s_bS[0] = shaderInstanceGetUniformLocation(vs, "s0");
	s_bS[1] = shaderInstanceGetUniformLocation(vs, "s1");
	s_bPj = shaderInstanceGetUniformLocation(vs, "pj");
	for (int k = 0; k < 3; k++) {
		char n[4] = {'t', 'u', (char)('0' + k), 0};
		s_bTu[k] = shaderInstanceGetUniformLocation(vs, n);
		n[1] = 'd';
		s_bTd[k] = shaderInstanceGetUniformLocation(vs, n);
	}
}

/* gx_proj.v.pica in place of gx_pass (settings.txt gpu_projective = on): draws with projective
 * texgens on the GPU path (pica_gx_projective). Asked for before the renderer starts: pica_init loads
 * it in gx_pass's place. Swapping the program after pica_init drew nothing right but the CPU path's
 * draws in Azahar (a black scene), for any program whose uniforms sit elsewhere than gx_pass's
 * (gx_pass itself swapped in drew right; gx_pass with two more uniforms loaded by pica_init did too). */
static int s_projWanted;
int pica_set_projective_shader(int on)
{
	if (!on) return s_projShader;
	if (s_ready) {
		fprintf(stderr, "[pica] gpu_projective asked for after the renderer started: left on the CPU path\n");
		return s_projShader;
	}
	s_projWanted = 1;
	return 1;
}

int pica_gx_projective(void) { return s_projShader; }

int pica_init(void)
{
	if (s_stopping) return 0;
	if (s_ready) return 1;
	if (s_failed) return 0;
	if (!C3D_Init(CMDBUF_BYTES)) goto fail;
	svcGetThreadId(&s_initThread, CUR_THREAD_HANDLE);
	aptHook(&s_aptCookie, pica_apt_hook, NULL);
	s_top = C3D_RenderTargetCreate(240, 400, s_scr16 ? GPU_RB_RGB565 : GPU_RB_RGB8, -1); /* no depth: the present pass needs none */
	if (!s_top) goto fail;
	C3D_RenderTargetSetOutput(s_top, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
	if (s_oneCopyWanted && !(s_scrVramWanted && s_botWanted && !s_botCacheWanted))
		fprintf(stderr, "[pica] screen_copy = one: needs screen_vram and the HUD on the bottom screen redrawn each "
		                "frame (hud_redraw = always): two transfers\n");
	else if (s_oneCopyWanted) { /* the top's picture moved to the front of a block that holds the bottom's after it */
		uint8_t* const both = (uint8_t*)vramAlloc(ONE_BYTES);
		if (both) {
			vramFree(s_top->frameBuf.colorBuf);
			s_top->frameBuf.colorBuf = both;
			s_oneCopy = 1;
		}
	}
	if (s_scrVramWanted) { /* (before the texture pool takes the rest of VRAM) */
		s_scrBuf[0] = (uint8_t*)vramAlloc(s_oneCopy ? ONE_BYTES : ONE_TOP_BYTES);
		s_scrBuf[1] = s_scrBuf[0] ? (uint8_t*)vramAlloc(s_oneCopy ? ONE_BYTES : ONE_TOP_BYTES) : NULL;
		s_scrOn = s_scrBuf[1] != NULL;
		if (!s_scrOn && s_scrBuf[0]) vramFree(s_scrBuf[0]), s_scrBuf[0] = NULL;
		fprintf(stderr, "[pica] the top screen's framebuffers: %s (screen_vram)\n",
		        s_scrOn ? (s_scr16 ? "two in VRAM, 375 KB, RGB565 (screen_bits = 16) (2D: shown in turn; 3D: one an eye)"
		                           : "two in VRAM, 562 KB (2D: shown in turn; 3D: one an eye)")
		                : "libctru's, in FCRAM");
		if (!s_scrOn && s_scr16) gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
	}
	if (s_stereoWanted && s_scrOn) { /* the right eye drawn into s_top too (s_topShared) */
		s_topShared = 1;
		gfxSet3D(true);
		fprintf(stderr, "[pica] stereoscopic 3D: the right eye drawn into the top screen's picture after the left's is sent (screen_vram)\n");
	} else if (s_stereoWanted) { /* (before the texture pool takes the rest of VRAM, as the bottom screen's) */
		s_topR = C3D_RenderTargetCreate(240, 400, s_scr16 ? GPU_RB_RGB565 : GPU_RB_RGB8, -1);
		if (s_topR) {
			C3D_RenderTargetSetOutput(s_topR, GFX_TOP, GFX_RIGHT, DISPLAY_TRANSFER_FLAGS);
			gfxSet3D(true);
		}
		fprintf(stderr, s_topR ? "[pica] stereoscopic 3D: a right-eye top screen (240x400 RGB8, 281 KB of VRAM)\n"
		                       : "[pica] stereoscopic 3D: no VRAM for the right eye's picture, 3D off\n");
	}
	if (s_botWanted) { /* (before the texture pool takes the rest of VRAM) */
		if (s_oneCopy && !s_scrOn) { /* (no screen buffers: the block given back) */
			uint8_t* const both = (uint8_t*)s_top->frameBuf.colorBuf;
			s_top->frameBuf.colorBuf = vramAlloc(ONE_TOP_BYTES);
			vramFree(both);
			s_oneCopy = 0;
		}
		if (s_oneCopy && (s_bot = C3D_RenderTargetCreate(240, 320, s_scr16 ? GPU_RB_RGB565 : GPU_RB_RGB8, -1))) {
			vramFree(s_bot->frameBuf.colorBuf);
			s_bot->frameBuf.colorBuf = (uint8_t*)s_top->frameBuf.colorBuf + ONE_TOP_BYTES;
		} else {
			if (s_oneCopy) s_oneCopy = 0;
			s_bot = C3D_RenderTargetCreate(240, 320, GPU_RB_RGB565, -1);
		}
		if (s_bot && !s_oneCopy) C3D_RenderTargetSetOutput(s_bot, GFX_BOTTOM, GFX_LEFT, BOTTOM_TRANSFER_FLAGS);
		if (s_oneCopyWanted)
			fprintf(stderr, s_oneCopy ? "[pica] screen_copy = one: both screens in one transfer, their pictures and "
			                            "buffers in VRAM together (about 525 KB more)\n"
			                          : "[pica] screen_copy = one: no VRAM for it, two transfers\n");
		if (s_bot && s_botCacheWanted) /* (hud_redraw = always never restores from it) */
			s_botCache = (uint8_t*)vramAlloc(BOT_CACHE_BYTES);
		s_botShown = s_bot != NULL; /* (so the first frame clears it: the screen's memory starts unset) */
		if (s_bot && s_botCache && s_hudLayerWanted && (s_hudRT = C3D_RenderTargetCreate(256, 320, GPU_RB_RGBA4, -1))) {
			uint8_t* const data = (uint8_t*)s_hudRT->frameBuf.colorBuf - HUD_LAYER_SKIP;
			if ((uintptr_t)data >= OS_VRAM_VADDR) {
				memset(&s_hudTex, 0, sizeof s_hudTex);
				s_hudTex.data = data;
				s_hudTex.width = 256, s_hudTex.height = 512;
				s_hudTex.fmt = GPU_RGBA4;
				s_hudTex.size = 256 * 512 * 2;
				s_hudTex.param = GPU_TEXTURE_MODE(GPU_TEX_2D);
				C3D_TexSetFilter(&s_hudTex, GPU_NEAREST, GPU_NEAREST);
				s_hudLayer = 1;
			} else {
				C3D_RenderTargetDelete(s_hudRT), s_hudRT = NULL;
			}
		}
		if (s_hudLayerWanted)
			fprintf(stderr, s_hudLayer ? "[pica] the HUD's own layer, laid over the map: 256x320 RGBA4, 160 KB of VRAM\n"
			                : !s_botCacheWanted ? "[pica] no HUD layer (hud_redraw = always): the HUD redrawn whole each frame\n"
			                                    : "[pica] no VRAM for the HUD's layer: the HUD redrawn whole while a map is shown\n");
		fprintf(stderr, !s_bot      ? "[pica] no VRAM for the bottom screen's picture: the HUD stays on the top screen\n"
		                : s_oneCopy ? "[pica] the HUD drawn on the bottom screen (240x320 RGB8, after the top's picture)\n"
		                            : "[pica] the HUD drawn on the bottom screen (240x320 RGB565, 150 KB of VRAM)\n");
	}

	s_dvlb = s_projWanted ? DVLB_ParseFile((u32*)gx_proj_shbin, gx_proj_shbin_size)
	                      : DVLB_ParseFile((u32*)gx_pass_shbin, gx_pass_shbin_size);
	if (!s_dvlb) goto fail;
	shaderProgramInit(&s_prog);
	shaderProgramSetVsh(&s_prog, &s_dvlb->DVLE[0]);
	C3D_BindProgram(&s_prog);
	gx_shader_uniforms();
	/* Every vertex uniform sent once, as zero. citro3d sends only the ones set since, and vunif sets
	 * only the ones whose value differs from citro3d's copy, which starts at zero: one first wanted
	 * as zero was never sent, and the GPU kept what the program before left there (some black
	 * effects came out lime green). The old start-up self-test had been sending them. */
	for (int i = 0; i < C3D_FVUNIF_COUNT; i++) C3D_FVUnifSet(GPU_VERTEX_SHADER, i, 0.0f, 0.0f, 0.0f, 0.0f);
	s_projShader = s_projWanted && s_uTQ >= 0 && s_uTQ1 >= 0;

	if (s_scr16) dither_init();
	if (!C3D_TexInitVRAM(&s_efbTex, EFB_TEX_H, EFB_TEX_W, GPU_RGBA8)) goto fail;
	s_efb = C3D_RenderTargetCreateFromTex(&s_efbTex, GPU_TEXFACE_2D, 0, GPU_RB_DEPTH24_STENCIL8);
	if (!s_efb) goto fail;
	/* Its depth buffer read as a texture (Z copies): D24S8 texels are laid out as RGBA8 ones. */
	memset(&s_efbDepthTex, 0, sizeof s_efbDepthTex);
	s_efbDepthTex.data = s_efb->frameBuf.depthBuf;
	/* The spare rows (s_spareAt): whole 8-row tiles past the picture's last column. */
	s_spareRows = (uint32_t)(EFB_TEX_W - s_efbW) & ~7u;
	s_spareBytes = s_spareRows * EFB_TEX_H * 4u;
	s_spareAt[0] = (uint8_t*)s_efbTex.data;
	s_spareAt[1] = (uint8_t*)s_efb->frameBuf.depthBuf;
	{
		/* Not the depth buffer's in Azahar: it keeps the depth buffer as a surface of its own and
		 * writes all of it back to emulated VRAM, rows never drawn included, each 24-bit depth
		 * through a float (vertex bytes there came back a unit off: the segment self-check, 22 Dec,
		 * where the console's found nothing in 900 checks). Citra's descendants answer this call. */
		s64 emu = 0;
		if (R_SUCCEEDED(svcGetSystemInfo(&emu, 0x20000, 0)) && emu) s_spareAt[1] = NULL;
	}
	if (!s_efbTex.data || !s_efb->frameBuf.depthBuf) s_spareBytes = 0;
	s_spareLend = 0;
	s_spareFrom = SPARE_WAIT;
	fprintf(stderr, "[pica] the EFB's spare rows: %lu, %lu KB at %p (colour) and %p (depth%s), lent to resident vertices\n",
	        (unsigned long)s_spareRows, (unsigned long)(s_spareBytes >> 10), (void*)s_spareAt[0], (void*)s_spareAt[1],
	        s_spareAt[1] ? "" : ": not in an emulator");
	s_efbDepthTex.fmt = GPU_RGBA8;
	s_efbDepthTex.size = EFB_TEX_W * EFB_TEX_H * 4;
	s_efbDepthTex.width = EFB_TEX_H;
	s_efbDepthTex.height = EFB_TEX_W;
	s_efbDepthTex.param = GPU_TEXTURE_MAG_FILTER(GPU_NEAREST) | GPU_TEXTURE_MIN_FILTER(GPU_NEAREST) |
	                      GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_EDGE) | GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_EDGE);
	C3D_TexSetFilter(&s_efbTex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(&s_efbTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	if (s_vramHogKB) { /* in 256 KB pieces: VRAM is two banks of 3 MB */
		uint32_t kb = 0;
		while (kb + 256 <= s_vramHogKB && vramAlloc(256u << 10)) kb += 256;
		fprintf(stderr, "[pica] %lu KB of VRAM taken away (vram_hog_kb, testing)\n", (unsigned long)kb);
	}
	pool_init();
	if (!s_copyRegion)
		fprintf(stderr, "[pica] no %lu KB of VRAM for the EFB-copy textures: each takes its own\n",
		        (unsigned long)(s_copyArenaUnits * (COPY_UNIT >> 10)));
	if (s_copyRegion && s_copyArenaUnits != COPY_UNITS)
		fprintf(stderr, "[pica] the EFB-copy textures' arena: %lu KB (copy_arena_kb, testing)\n",
		        (unsigned long)(s_copyArenaUnits * (COPY_UNIT >> 10)));

	/* EFB pixels (y down). Depth: z = (GameCube depth - 1) w (PicaVtx.z, F's third row), and the
	 * depth map -z/w stores 1 - the GameCube's depth: the compare functions flip (depth_func_rev),
	 * clears and depth copies complement. The PICA works z out in float24 (16 bits of fraction):
	 * as the GameCube depth itself, near 1 for all but the nearest things (near plane 10, far
	 * 300000: 0.999 at 8000 units), a step was some 50 world units there, so the sea came through
	 * Delfino Plaza's quay; 1 - depth is small there and keeps its precision. */
	/* 4:3: the EFB's width onto the middle 320 of the screen's 400 columns (40 black on each side). */
	const float side = s_aspect43 ? PICA_EFB_WIDTH * (40.0f / 320.0f) : 0.0f;
	Mtx_OrthoTilt(&s_projTop, -side, (float)PICA_EFB_WIDTH + side, (float)PICA_EFB_HEIGHT, 0.0f, 0.0f, 1.0f, true);
	efb_proj_make();
	Mtx_Ortho(&s_projQuad, 0.0f, (float)PICA_EFB_WIDTH, (float)PICA_EFB_HEIGHT, 0.0f, 0.0f, 1.0f, true);
	C3D_Mtx* m[2] = {&s_projTop, &s_projQuad};
	for (int i = 0; i < 2; i++) {
		m[i]->r[2].x = 0.0f;
		m[i]->r[2].y = 0.0f;
		m[i]->r[2].z = 1.0f;
		m[i]->r[2].w = 0.0f;
	}
	C3D_DepthMap(true, -1.0f, 0.0f);

	C3D_CullFace(GPU_CULL_NONE);

	for (int i = 0; i < 2; i++) {
		LIN_LOCK();
		s_vring[i] = (uint8_t*)linearAlloc(VTX_RING_BYTES);
		s_iring[i] = (uint8_t*)linearAlloc(IDX_RING_BYTES);
		LIN_UNLOCK();
		if (!s_vring[i] || !s_iring[i]) goto fail;
	}
	s_ready = 1;
	{
		/* Only with the queue layout this was written for (32 entries, set by C3D_Init). */
		gxCmdQueue_s* q = (gxCmdQueue_s*)__C3D_Context;
		s_queue = q->entries && q->maxEntries == 32 && q->numEntries <= q->maxEntries ? q : NULL;
		if (!s_queue) fprintf(stderr, "[pica] citro3d queue not as expected: no mid-frame GPU submission\n");
	}
	fprintf(stderr, "[pica] citro3d ready: EFB %dx%d drawn at %ux%u (render_size) in a %dx%d texture (stored sideways, %dx%d) -> top screen "
	        "400x240 %s (aspect), rings %u+%u KB x2\n", PICA_EFB_WIDTH, PICA_EFB_HEIGHT, s_efbW, s_efbH, EFB_TEX_W, EFB_TEX_H, EFB_TEX_H, EFB_TEX_W,
	        s_aspect43 ? "4:3, pillarboxed" : "stretched", (unsigned)(VTX_RING_BYTES >> 10), IDX_RING_BYTES >> 10);
	return 1;
fail:
	s_failed = 1;
	fprintf(stderr, "[pica] citro3d init failed (linear free %lu KB)\n", (unsigned long)(linearSpaceFree() >> 10));
	return 0;
}

/* ---- textures ------------------------------------------------------------------------- */
struct PicaTex {
	C3D_Tex tex;
	uint32_t bytes;
	int fmt; /* PICA_TF_* (pica_tex_upload's packing) */
	C3D_RenderTarget* rt; /* EFB copy textures are drawn into */
	void* vram;           /* non-null: a copy of tex.data in VRAM (vram_copy) */
	C3D_Tex vtex;         /* tex, pointing at the VRAM copy (bound once vready) */
	uint8_t vready, vpending, dead, noVram;
	uint8_t copyLinear;             /* EFB copy textures: in linear FCRAM (no VRAM was left) */
	uint8_t copyPool;               /* EFB copy textures: in the textures' VRAM (pool_copy_alloc) */
	uint8_t copyRegion;             /* EFB copy textures: in the copies' region (copy_arena_alloc) */
	float wx, wy, ww, wh;           /* EFB copy textures: the EFB window (EFB pixels) of their latest copy */
	uint32_t lastUse, vramUse, vcopyFrame, vtryFrame; /* frame numbers (s_frameNo) */
	uint32_t heatWin;          /* how often draws bind it (tex_heat): the window heatCur counts in */
	uint16_t heatCur, heatPrev; /* binds in that window and in the one before */
	/* A VRAM copy of part of its levels (pica_tex_set_vram_skip): vskip levels left out at the top
	 * (wanted), vskipNow those of the copy there is, whose size is vbytes from voff in tex.data.
	 * level0Only: drawn with level 0 alone at full size (levels made for the smaller VRAM copies of a
	 * texture the GameCube draws without levels). */
	uint32_t vbytes, voff;
	uint32_t vslot; /* the VRAM it takes: vbytes, and room for the levels Azahar adds (vram_try) */
	uint8_t vskip, vskipNow, level0Only;
	uint8_t v8; /* L4 (and I4) data whose VRAM copy is L8, expanded on the way (vram_copy): the GPU reads L4 only
	             * from FCRAM (vram_try) */
	/* goop_pack: one-byte maps of one size sharing an RGBA8 copy texture, a channel each. A map's
	 * texture is then a view (pack: the texture it shares, chan1: its channel + 1), whose tex and
	 * rt are the shared one's; the shared one's packUsed has a bit per channel taken. */
	struct PicaTex* pack;
	uint8_t chan1, packUsed;
	/* An image smaller than the texture, in its corner (pica_tex_set_uv_scale): draws scale their
	 * coordinates by (us, ut). 0: the image fills the texture. */
	float us, ut;
};

/* A texture freed while a frame may still be drawing with it waits for two frame starts. The lists
 * grow as needed (#78): a stage change frees the stage's textures all at once, over 256 in Delfino
 * Plaza (361 leaving it once), and a fixed 256 left the rest unfreed for the rest of the session,
 * 105 textures and 5 MB of linear memory in that case. */
static PicaTex** s_dead[2];
static int s_ndead[2], s_capDead[2];

static void tex_count(const PicaTex* t, int sign);
static void vram_unpend(PicaTex* t);
static void vram_drop(PicaTex* t);
static void copy_tex_mem_free(PicaTex* t);
static int s_copyTexCount; /* EFB-copy textures in VRAM (copy_reserve, below) */
static int s_dead_due = 1; /* a frame has started since release_dead last ran */
/* VRAM copies of textures dropped while a frame the GPU may still be drawing could read them
 * (vram_make_room_later): freed by release_dead two frame starts on, as the textures freed then. */
#define VRAM_LATER 64
static void* s_vlater[2][VRAM_LATER];
static int s_nvlater[2];
static void pool_free(void* p);

static void copy_region_take_back(void);
static void pack_release(PicaTex* v);
static void release_dead(void)
{
	/* Runs just before C3D_FrameBegin, outside a frame (citro3d panics on C3D_RenderTargetDelete
	 * inside one: the EFB-copy textures freed at FLUDD's prompt). s_dead[1] holds the textures
	 * freed two frames ago; the C3D_FrameBegin of the last frame waited for the GPU to finish
	 * the frame that could still draw with them, so they can go. */
	for (int i = 0; i < s_ndead[1]; i++) {
		PicaTex* t = s_dead[1][i];
		if (t->pack) { /* a packed map: its channel free, the shared texture with the last of them */
			pack_release(t);
			free(t);
			continue;
		}
		if (t->vram) vram_drop(t);
		if (t->vpending) vram_unpend(t);
		if (t->rt) {
			C3D_RenderTargetDelete(t->rt);
			s_copyTexCount--;
		} else {
			tex_count(t, -1);
		}
		if (t->rt) {
			copy_tex_mem_free(t);
		} else {
			LIN_LOCK();
			C3D_TexDelete(&t->tex);
			LIN_UNLOCK();
		}
		free(s_dead[1][i]);
	}
	PicaTex** const list = s_dead[1]; /* (the two lists swapped: the one just emptied takes new frees) */
	const int cap = s_capDead[1];
	s_dead[1] = s_dead[0], s_capDead[1] = s_capDead[0], s_ndead[1] = s_ndead[0];
	s_dead[0] = list, s_capDead[0] = cap, s_ndead[0] = 0;
	for (int i = 0; i < s_nvlater[1]; i++) pool_free(s_vlater[1][i]);
	memcpy(s_vlater[1], s_vlater[0], sizeof(void*) * (size_t)s_nvlater[0]);
	s_nvlater[1] = s_nvlater[0];
	s_nvlater[0] = 0;
}

/* VRAM copies of textures. The GPU reads VRAM faster than FCRAM, where its reads also compete
 * with the CPU's; but the CPU may not write VRAM (a data abort), so each texture stays in linear
 * FCRAM, where it is written, and the GPU copies it into VRAM (GX TextureCopy) at the head of
 * the frame's GX queue, before the frame's draws, which then bind the VRAM copy. Only with
 * overlapped frames, whose queue is filled while stopped (ovl_frame_begin); copies that do not
 * fit in this frame's queue wait for the next frame start, drawn from FCRAM meanwhile.
 * A texture gets its VRAM copy when a draw first binds it (vram_try), so VRAM holds what the
 * current scene draws with; copies of textures no draw has bound for a while make room
 * (vram_place), for other textures and for the EFB-copy textures (pica_copy_tex_create). */
/* VRAM kept free for EFB-copy textures that do not fit in their region (s_copyRegion), or for all of
 * them when it could not be made: 8 of them (the back end keeps up to 16, kMaxEfbCopies, most of
 * them small goop maps), one more while a replaced one waits out its two frames, each at most a
 * whole-EFB texture. */
#define COPY_TEX_BYTES (EFB_TEX_W * EFB_TEX_H * 4u)
static uint32_t s_frameNo;
/* An EFB copy that found no VRAM (pica_copy_tex_create): its size kept free of textures too for
 * the next 20 s (600 frames), so that they do not take back what was made for it. */
static uint32_t s_copyShort, s_copyShortFrame;
static uint32_t copy_reserve(void)
{
	const int left = 9 - s_copyTexCount;
	if (s_copyShort && s_frameNo - s_copyShortFrame > 600) s_copyShort = 0;
	return (!s_copyRegion && left > 0 ? (uint32_t)left * COPY_TEX_BYTES : 0) + (64u << 10) + s_copyShort;
}
#define VRAM_IDLE 30 /* frames a texture goes unbound before its VRAM copy may go */
/* Placement by use (vram_place): how often draws bind a texture, counted in windows of VRAM_WIN
 * frames (the current one and the one before); a texture bound at least VRAM_HOT times in them may
 * take the place of copies bound less than half as often that have been in VRAM VRAM_STAY frames. */
#define VRAM_WIN 32
#define VRAM_HOT 8
#define VRAM_STAY 90
#define VRAM_MAX 1024
static PicaTex* s_vlist[VRAM_MAX]; /* textures with a VRAM copy */
static int s_nvlist;
static uint32_t s_vramEvicted, s_vramAnimated, s_vramDisplaced, s_vramMoved;
uint32_t pica_vram_moved(void) { return s_vramMoved; }
static uint32_t s_vramNoRoom; /* textures that found no VRAM room (so far) */
uint32_t pica_vram_no_room(void) { return s_vramNoRoom; }
static int s_vramPlace = 1; /* 1: VRAM to the textures draws bind most (vram_place); 0: first come, first served */
void pica_set_vram_placement(int byUse) { s_vramPlace = byUse; }
uint32_t pica_vram_displaced(void) { return s_vramDisplaced; }
#define VRAM_PENDING 1024
static int s_vramTex = 1;
static uint32_t s_vramTexBytes, s_vramTexCount, s_linTexBytes, s_linTexCount, s_vramCopies;
static PicaTex* s_vpend[VRAM_PENDING];
static int s_nvpend;
static int ovl_queue_room(void);
static int s_ovl; /* overlapped frames (defined with them, below) */
void pica_set_vram_textures(int on) { s_vramTex = on; }
void pica_tex_stats(uint32_t* vramKB, uint32_t* vramCount, uint32_t* linKB, uint32_t* linCount, uint32_t* vramFreeKB)
{
	*vramKB = s_vramTexBytes >> 10;
	*vramCount = s_vramTexCount;
	*linKB = s_linTexBytes >> 10;
	*linCount = s_linTexCount;
	*vramFreeKB = (uint32_t)((vramSpaceFree() + s_poolSize - s_poolUsed) >> 10);
}
uint32_t pica_vram_copies(void) { return s_vramCopies; }
uint32_t pica_vram_evicted(void) { return s_vramEvicted; }
uint32_t pica_vram_animated(void) { return s_vramAnimated; }
static void tex_count(const PicaTex* t, int sign)
{
	if (t->vram) {
		s_vramTexBytes += sign * (int)(t->vbytes ? t->vbytes : t->bytes); /* (EFB-copy textures: all of it) */
		s_vramTexCount += sign;
	} else {
		s_linTexBytes += sign * (int)t->bytes;
		s_linTexCount += sign;
	}
}
/* Called when a texture finds no linear memory: frees what can go (the texture pack's read-ahead)
 * and returns the bytes freed (#228). Set by the GX back end. */
static size_t (*s_linRelief)(size_t want);
static uint32_t s_texNoLinear, s_texRelieved, s_texNoLinearSaid;
void pica_set_linear_relief(size_t (*fn)(size_t want)) { s_linRelief = fn; }
void pica_tex_linear_stats(uint32_t* failed, uint32_t* relieved)
{
	*failed = s_texNoLinear;
	*relieved = s_texRelieved;
}
static bool tex_init(C3D_Tex* tex, uint32_t w, uint32_t h, int maxLevel, GPU_TEXCOLOR fmt)
{
	C3D_TexInitParams p = {(u16)w, (u16)h, (u8)maxLevel, fmt, GPU_TEX_2D, false};
	LIN_LOCK();
	bool ok = C3D_TexInitWithParams(tex, NULL, p);
	LIN_UNLOCK();
	/* A texture without memory was drawn as nothing (white, or the last bound): in Bianco Hills'
	 * third episode its goop map's source, so the map came out fully covered. Linear memory then
	 * held 3.5 MB of textures read ahead that are only there to save SD card reads. */
	if (!ok && s_linRelief) {
		const size_t want = (size_t)w * h * 4 * 4 / 3;  /* (at most: 32 bits a texel, every level) */
		if (s_linRelief(want)) {
			LIN_LOCK();
			ok = C3D_TexInitWithParams(tex, NULL, p);
			LIN_UNLOCK();
			if (ok) s_texRelieved++;
		}
	}
	if (!ok) {
		s_texNoLinear++;
		if (s_texNoLinearSaid < 8) {
			s_texNoLinearSaid++;
			fprintf(stderr, "[pica] texture %lux%lu (%d levels): no linear memory, %lu KB free; not drawn (%lu so far)\n",
			        (unsigned long)w, (unsigned long)h, maxLevel + 1, (unsigned long)(linearSpaceFree() >> 10),
			        (unsigned long)s_texNoLinear);
		}
	}
	return ok;
}
/* The textures' VRAM: one block taken at start-up (pool_init), handed out here. libctru's allocator
 * takes the first gap that fits, so textures evicted wherever they were left VRAM in pieces: in
 * Bianco Hills 1128 KB free and no 128 KB of it in one piece. Here, a texture that finds no gap
 * takes the stretch of VRAM whose textures are worth least to give up (pool_window). The EFB-copy
 * textures that do not fit in their arena take stretches here too, which textures leave alone. */
#define POOL_ALIGN 128u
#define POOL_MAX (VRAM_MAX + 128)
#define POOL_SLACK (64u << 10) /* VRAM left outside the pool, for small EFB copies first */
typedef struct {
	uint32_t off, size;
	PicaTex* t;   /* the texture whose VRAM copy it holds, or the EFB-copy texture; NULL: freed two
	               * frame starts on (vram_drop_later) */
	uint8_t copy; /* 1: an EFB-copy texture's memory (or a gap between pieces): never given to a
	               * texture; 2: a copy of resident vertices (vertex_vram), which gives way when asked
	               * (s_winVtx), freed two frame starts on */
} PoolEnt;
static PoolEnt s_pent[POOL_MAX]; /* by address */
static int s_npent;
static uint32_t s_vramGivenToCopies;

static void* pool_put(int at, uint32_t off, uint32_t size, PicaTex* t, int copy);
/* Free VRAM at start-up is in pieces (one in each 3 MB bank): the pool spans them, the memory between
 * them held by entries nothing gives up. */
static void pool_init(void)
{
	uint8_t* part[4];
	uint32_t size[4];
	int n = 0;
	while (n < 4 && vramSpaceFree() > POOL_SLACK + (64u << 10)) {
		uint32_t want = ((uint32_t)vramSpaceFree() - POOL_SLACK) & ~(POOL_ALIGN - 1);
		for (; want >= (64u << 10); want -= 32u << 10)
			if ((part[n] = (uint8_t*)vramAlloc(want))) break;
		if (want < (64u << 10)) break;
		size[n++] = want;
	}
	if (!n) return;
	for (int i = 1; i < n; i++) /* by address */
		for (int j = i; j > 0 && part[j] < part[j - 1]; j--) {
			uint8_t* p = part[j];
			const uint32_t z = size[j];
			part[j] = part[j - 1];
			size[j] = size[j - 1];
			part[j - 1] = p;
			size[j - 1] = z;
		}
	s_pool = part[0];
	s_poolSize = (uint32_t)(part[n - 1] + size[n - 1] - s_pool);
	/* The copies' region: the start of the last piece (VRAM's second bank, after the EFB's colour
	 * buffer), as the arena it replaces was. Copies there leave the textures mostly in the first
	 * bank, away from the colour buffer every pixel writes: with the region at the start of the
	 * first piece instead, the textures moved to the second bank and a New 3DS's GPU took ~3 ms a
	 * frame longer over Bianco Hills (46 -> 49 ms, the same work). */
	const uint32_t want = s_copyArenaUnits * COPY_UNIT;
	int rp = n - 1;
	if (size[rp] < want + (512u << 10)) rp = 0;
	if (size[rp] >= want + (512u << 10)) {
		s_copyRegion = want;
		s_copyLo = (uint32_t)(part[rp] - s_pool);
		s_copyHi = s_copyLo + want;
	}
	uint32_t kb = 0;
	for (int i = 0; i < n; i++) {
		kb += size[i] >> 10;
		if (i) pool_put(s_npent, (uint32_t)(part[i - 1] + size[i - 1] - s_pool), (uint32_t)(part[i] - part[i - 1] - size[i - 1]), NULL, 1);
	}
	fprintf(stderr, "[pica] texture VRAM: %lu KB in %d pieces (%lu KB left outside), EFB copies' first %lu KB at %p\n",
	        (unsigned long)kb, n, (unsigned long)(vramSpaceFree() >> 10), (unsigned long)(s_copyRegion >> 10),
	        (void*)(s_pool + s_copyLo));
}
static uint32_t pool_end(int i) { return s_pent[i].off + s_pent[i].size; }
static uint32_t pool_round(uint32_t bytes) { return (bytes + POOL_ALIGN - 1) & ~(POOL_ALIGN - 1); }
static void* pool_put(int at, uint32_t off, uint32_t size, PicaTex* t, int copy)
{
	if (s_npent >= POOL_MAX) return NULL;
	memmove(&s_pent[at + 1], &s_pent[at], sizeof(PoolEnt) * (size_t)(s_npent - at));
	s_pent[at] = (PoolEnt){off, size, t, (uint8_t)copy};
	s_npent++;
	s_poolUsed += size;
	return s_pool + off;
}
/* The first gap of `bytes` outside [aLo, aHi) (the copies' region, or nothing: 0, 0). */
static void* pool_first_fit(uint32_t bytes, PicaTex* t, int copy, uint32_t aLo, uint32_t aHi)
{
	const uint32_t size = pool_round(bytes);
	uint32_t at = 0;
	for (int i = 0; i <= s_npent; i++) {
		const uint32_t lim = i < s_npent ? s_pent[i].off : s_poolSize;
		const uint32_t l1 = lim < aLo ? lim : aLo, a2 = at > aHi ? at : aHi;
		if (l1 > at && l1 - at >= size) return pool_put(i, at, size, t, copy);
		if (lim > a2 && lim - a2 >= size) return pool_put(i, a2, size, t, copy);
		if (i < s_npent) at = pool_end(i);
	}
	return NULL;
}
/* The last gap of `bytes`, at its end: small textures from the pool's top, large ones from its
 * bottom (pool_first_fit), so the gaps the small ones leave do not split the room large ones need
 * (texture_reduce = auto's many small textures left 1.3 MB free in Bianco Hills, no 512 KB of it
 * in one piece, and the ground drawn from FCRAM). */
#define POOL_SMALL (64u << 10)
static void* pool_last_fit(uint32_t bytes, PicaTex* t, int copy, uint32_t aLo, uint32_t aHi)
{
	const uint32_t size = pool_round(bytes);
	for (int i = s_npent; i >= 0; i--) {
		const uint32_t at = i ? pool_end(i - 1) : 0, lim = i < s_npent ? s_pent[i].off : s_poolSize;
		const uint32_t l1 = lim < aLo ? lim : aLo, a2 = at > aHi ? at : aHi;
		if (lim > a2 && lim - a2 >= size) return pool_put(i, lim - size, size, t, copy);
		if (l1 > at && l1 - at >= size) return pool_put(i, l1 - size, size, t, copy);
	}
	return NULL;
}
/* Whether textures may use the copies' region (lent): the part of the pool they keep out of is
 * then none (*lo = *hi = 0), else the region. */
static int copy_region_lend(uint32_t* lo, uint32_t* hi)
{
	const int lend = s_copyRegion && !s_lendBackReq && s_frameNo - s_copyQuietFrame > COPY_LEND_AFTER &&
	                 s_frameNo - s_lendBackFrame > COPY_LEND_AFTER;
	*lo = lend ? 0 : s_copyLo;
	*hi = lend ? 0 : s_copyHi;
	return lend;
}
static int pool_find(const void* p)
{
	const uint32_t off = (uint32_t)((const uint8_t*)p - s_pool);
	int lo = 0, hi = s_npent - 1;
	while (lo <= hi) {
		const int m = (lo + hi) / 2;
		if (s_pent[m].off == off) return m;
		if (s_pent[m].off < off) lo = m + 1;
		else hi = m - 1;
	}
	return -1;
}
/* The EFB's spare rows (#218): stored sideways, the EFB's colour and depth buffers each start with
 * the rows past the picture's last column (112 rows, 112 KB each, at render_size 400x240). Nothing
 * draws there but a map pass wider than the picture (Ricco Harbor's, Pianta Village's and Delfino
 * Airstrip's goop maps), so until a stage draws one they are lent to copies of resident vertices,
 * and only to them: segments come and go whole, where textures would leave the stretch in pieces.
 * Lent only once a stage has drawn SPARE_WAIT frames without such a pass: the stages that have one
 * draw it each frame from the start, and keep their vertex copies where they would be without the
 * rows. Lent from the start, the copies were laid out around them, and when a map pass took them
 * back a few seconds in, the larger ones found no gap left in the pool (Sirena Beach: 1845 KB of
 * copies, then 954 KB for good, where it held 1316 KB without the lending; console, 22 Dec).
 * Taken back at that map pass all the same (efb_spare_take), should one come later: the segments
 * there go back to FCRAM at once, and the GPU, running its commands in order, has read them for
 * every draw queued before the pass writes there. The EFB's clears leave the lent rows alone
 * (efb_clear). */
static uint32_t s_spareUsed, s_spareTakes; /* (for [perf]) bytes lent now; take-backs so far */
#define SPARE_BLKS 96
typedef struct {
	uint8_t* p;
	uint32_t size;
} SpareBlk;
static SpareBlk s_spareBlk[SPARE_BLKS]; /* by address */
static int s_nSpareBlk;
static int efb_spare_has(const void* p)
{
	const uint8_t* q = (const uint8_t*)p;
	for (int r = 0; r < 2; r++)
		if (s_spareAt[r] && q >= s_spareAt[r] && q < s_spareAt[r] + s_spareBytes) return 1;
	return 0;
}
static void* efb_spare_alloc(uint32_t size)
{
	if (!s_spareLend || !s_spareBytes || s_nSpareBlk >= SPARE_BLKS) return NULL;
	for (int r = 0; r < 2; r++) {
		uint8_t* at = s_spareAt[r];
		if (!at) continue;
		uint8_t* const end = at + s_spareBytes;
		int i = 0;
		while (i < s_nSpareBlk && s_spareBlk[i].p < at) i++;
		for (;; i++) {
			uint8_t* lim = i < s_nSpareBlk && s_spareBlk[i].p < end ? s_spareBlk[i].p : end;
			if ((uint32_t)(lim - at) >= size) {
				memmove(&s_spareBlk[i + 1], &s_spareBlk[i], sizeof(SpareBlk) * (size_t)(s_nSpareBlk - i));
				s_spareBlk[i] = (SpareBlk){at, size};
				s_nSpareBlk++;
				s_spareUsed += size;
				return at;
			}
			if (lim == end) break;
			at = s_spareBlk[i].p + s_spareBlk[i].size;
		}
	}
	return NULL;
}
static int efb_spare_free(const void* p)
{
	for (int i = 0; i < s_nSpareBlk; i++)
		if (s_spareBlk[i].p == (const uint8_t*)p) {
			s_spareUsed -= s_spareBlk[i].size;
			memmove(&s_spareBlk[i], &s_spareBlk[i + 1], sizeof(SpareBlk) * (size_t)(s_nSpareBlk - i - 1));
			s_nSpareBlk--;
			return 1;
		}
	return 0;
}
/* The EFB cleared: all of it, or, while its spare rows are lent, the rest (each buffer's memory from
 * the end of those rows: citro3d's clear fills from colorBuf over width x height texels). */
static void efb_clear(void)
{
	C3D_FrameBuf* fb = &s_efb->frameBuf;
	if (!s_spareLend || !s_spareBytes) {
		C3D_RenderTargetClear(s_efb, C3D_CLEAR_ALL, s_clear_rgba, s_clear_depth);
		return;
	}
	void *c = fb->colorBuf, *d = fb->depthBuf;
	const u16 h = fb->height;
	fb->colorBuf = (u8*)c + s_spareBytes;
	fb->depthBuf = (u8*)d + s_spareBytes;
	fb->height = (u16)(h - s_spareRows);
	C3D_RenderTargetClear(s_efb, C3D_CLEAR_ALL, s_clear_rgba, s_clear_depth);
	fb->colorBuf = c, fb->depthBuf = d, fb->height = h;
}

static void efb_spare_take(void);
void pica_efb_spare_stats(uint32_t* lentKB, uint32_t* usedKB, uint32_t* takes)
{
	*lentKB = s_spareLend ? ((s_spareAt[0] != NULL) + (s_spareAt[1] != NULL)) * s_spareBytes >> 10 : 0;
	*usedKB = s_spareUsed >> 10;
	*takes = s_spareTakes;
}

/* The entries for the memory between the pool's pieces are never freed. An EFB copy's own memory from
 * libctru, at the start of that memory, once freed such an entry: textures were then given the EFB-copy
 * arena's VRAM, and palm leaves and HUD icons drawn blank in Bianco Hills (Azahar). */
static void pool_free(void* p)
{
	if (efb_spare_free(p)) return;
	const int i = pool_find(p);
	if (i < 0 || (s_pent[i].copy == 1 && !s_pent[i].t)) return;
	s_poolUsed -= s_pent[i].size;
	memmove(&s_pent[i], &s_pent[i + 1], sizeof(PoolEnt) * (size_t)(s_npent - i - 1));
	s_npent--;
}

static void heat_roll(PicaTex* t)
{
	const uint32_t w = s_frameNo / VRAM_WIN;
	if (t->heatWin == w) return;
	t->heatPrev = w - t->heatWin == 1 ? t->heatCur : 0;
	t->heatCur = 0;
	t->heatWin = w;
}
/* Binds by draws in the last one to two windows. */
static uint32_t tex_heat(PicaTex* t)
{
	heat_roll(t);
	return (uint32_t)t->heatPrev + t->heatCur;
}
/* Unbound for VRAM_IDLE frames, and no copy into it that the GPU may still be making. */
static int vram_idle(const PicaTex* t) { return s_frameNo - t->vramUse >= VRAM_IDLE && s_frameNo - t->vcopyFrame > 2; }
/* Bound, or copied into, in a frame the GPU may still be drawing. */
static int vram_recent(const PicaTex* t) { return s_frameNo - t->vramUse < 3 || s_frameNo - t->vcopyFrame <= 2; }

enum { WIN_TEX, WIN_COPY_NOW, WIN_COPY_LATER, WIN_VTX };
static int vm_seg_cost(uint32_t off, uint64_t* cost);
/* Whether entry e may give way, and what that costs (what its texture is worth to the frame), for:
 * WIN_TEX, texture `t` worth `h` (0: only idle textures give way); WIN_COPY_NOW, an EFB copy, now
 * (textures not drawn in a frame the GPU may still be drawing); WIN_COPY_LATER, an EFB copy two
 * frames on (any texture). */
static int s_winVtx; /* pool_window: copies of resident vertices give way too (they are freed later) */
static int pool_gives_way(const PoolEnt* e, int why, const PicaTex* t, uint32_t h, uint64_t* cost)
{
	if (why == WIN_VTX) /* (a vertex copy read more: only those read less than half as much per byte) */
		return e->copy == 2 && vm_seg_cost(e->off, cost);
	if (e->copy == 2) { /* resident vertices come after textures and EFB copies, whatever they are worth */
		if (!s_winVtx || why == WIN_COPY_NOW) return 0;
		*cost = 1;
		return 1;
	}
	PicaTex* v = e->t;
	if (!v || e->copy || v == t) return 0;
	if (vram_idle(v)) {
		*cost = 0;
		return 1;
	}
	if (why != WIN_COPY_LATER && vram_recent(v)) return 0;
	if (why == WIN_TEX && !(h && s_frameNo - v->vcopyFrame >= VRAM_STAY && !v->vpending && tex_heat(v) * 2 < h)) return 0;
	*cost = (uint64_t)tex_heat(v) * ((v->vbytes >> 10) + 1) + 1;
	return 1;
}
/* The stretch of `bytes` whose entries cost least to give up: entries [*first, *last) go, and the
 * stretch starts at *start. */
/* (Within [from, limit), and outside [aLo, aHi).) */
static int pool_window(uint32_t bytes, int why, const PicaTex* t, uint32_t h, uint32_t from, uint32_t limit,
                       uint32_t aLo, uint32_t aHi, int* first, int* last, uint32_t* start)
{
	const uint32_t size = pool_round(bytes);
	uint64_t best = UINT64_MAX;
	for (int i = 0; i <= s_npent; i++) {
		const uint32_t at = i ? pool_end(i - 1) : 0;
		if (at < from || (at < aHi && at + size > aLo)) continue;
		if (at + size > limit) break;
		uint64_t sum = 0;
		for (int j = i;; j++) {
			const uint32_t lim = j < s_npent ? s_pent[j].off : s_poolSize;
			if (lim - at >= size) {
				if (sum < best) {
					best = sum;
					*first = i;
					*last = j;
					*start = at;
				}
				break;
			}
			uint64_t c;
			if (j >= s_npent || !pool_gives_way(&s_pent[j], why, t, h, &c)) break;
			sum += c;
			if (sum >= best) break;
		}
		if (best == 0) break;
	}
	return best != UINT64_MAX;
}
static void vram_drop(PicaTex* t);
static bool vram_drop_later(PicaTex* t);
static void vram_make_room_moving(PicaTex* t, uint32_t h, int withVtx);
static int vm_drop_at(uint32_t off);
static void vm_hold(void);
static uint32_t s_vmGaveTex, s_vmGaveCopies, s_vmBytes;
/* How the entries of a stretch pool_window found give way (pool_clear). */
typedef struct {
	uint8_t later; /* freed two frame starts on (the GPU may still read them), else now */
	uint8_t wait;  /* textures given up wait VRAM_IDLE frames before asking again: CLEAR_WAIT_* */
	uint8_t given; /* their bytes count as given to EFB copies */
	uint32_t *idle, *busy; /* counts of textures given up, idle (vram_idle) and not */
	uint32_t* vtx; /* count of resident vertices' copies given up (always freed later) */
} PoolClear;
enum { CLEAR_WAIT_NONE, CLEAR_WAIT_BUSY, CLEAR_WAIT_ALL };
/* Entries [first, last) give way as `how` says, the last first (a drop now moves the entries after
 * it). Returns 0 if the list of later frees filled first (the rest stay). */
static int pool_clear(int first, int last, const PoolClear* how)
{
	for (int k = last - 1; k >= first; k--) {
		if (s_pent[k].copy == 2) {
			if (vm_drop_at(s_pent[k].off) && how->vtx) (*how->vtx)++;
			continue;
		}
		PicaTex* v = s_pent[k].t;
		if (!v) continue; /* (already freed later) */
		const int idle = vram_idle(v);
		if (how->later) {
			if (!vram_drop_later(v)) return 0;
		} else {
			vram_drop(v);
		}
		if (how->given) s_vramGivenToCopies += v->vbytes;
		if (how->wait == CLEAR_WAIT_ALL || (how->wait == CLEAR_WAIT_BUSY && !idle)) v->vtryFrame = s_frameNo;
		(*(idle ? how->idle : how->busy))++;
	}
	return 1;
}
static int pool_vtx_in(int first, int last)
{
	int n = 0;
	for (int k = first; k < last; k++) n += s_pent[k].copy == 2;
	return n;
}
/* VRAM for texture t, which a draw binds: a gap, else the stretch whose textures are worth least to give
 * up: unbound lately, or (placement by use) bound less than half as often as t and in VRAM VRAM_STAY
 * frames. Never textures bound in the last 3 frames (vram_recent): once such a texture's place was
 * given at once, with t's copy into it held back two frame starts, and in Delfino Plaza (Azahar and a
 * New 3DS, about one run in three) the goop map, drawn every frame into its own next copy, was the
 * one giving way: a stripe of another texture's texels went into the map for good, drawn as goop
 * fighting the ground. Bianco Hills' FCRAM texture reads: 2249 KB a frame (2130 with such textures
 * giving way, 2575 first come, first served).
 * First come, first served, the textures of the first frames of a stage held VRAM while the ones
 * drawn most stayed in FCRAM (Bianco Hills on a New 3DS: a 256x256 drawn 8 times a frame and
 * 256x1024 ground textures outside, 60-160 textures drawn less often in). */
static void* vram_place(PicaTex* t)
{
	const int roomInAll = s_poolSize - s_poolUsed >= pool_round(t->vslot) + copy_reserve();
	if (roomInAll) {
		/* Outside the copies' region first; in it only while it is lent. */
		uint32_t lo, hi;
		const int lend = copy_region_lend(&lo, &hi);
		void* p = t->vslot < POOL_SMALL ? pool_last_fit(t->vslot, t, 0, lo, hi)
		                                 : pool_first_fit(t->vslot, t, 0, s_copyLo, s_copyHi);
		if (!p && t->vslot >= POOL_SMALL && lend) p = pool_first_fit(t->vslot, t, 0, 0, 0);
		if (p) return p;
	}
	const uint32_t h = s_vramPlace && tex_heat(t) >= VRAM_HOT ? tex_heat(t) : 0;
	int first, last;
	uint32_t start;
	uint32_t lo, hi;
	copy_region_lend(&lo, &hi);
	if (s_npent + 1 >= POOL_MAX || !pool_window(t->vslot, WIN_TEX, t, h, 0, s_poolSize, lo, hi, &first, &last, &start)) {
		if (h && roomInAll) vram_make_room_moving(t, h, 0);
		return NULL;
	}
	const PoolClear how = {0, CLEAR_WAIT_BUSY, 0, &s_vramEvicted, &s_vramDisplaced, NULL};
	pool_clear(first, last, &how);
	return pool_put(first, start, pool_round(t->vslot), t, 0);
}
/* Room in all but no gap for t, drawn often (worth h): the textures smaller than t in the stretch
 * costing least to give up go back to FCRAM (freed two frame starts on: the GPU may still read them)
 * and find other gaps later; t takes the stretch at its next try. Once a second at most.
 * withVtx (vm_make_room_for, room only with vertex copies counted as free): copies of resident
 * vertices in the stretch go too, at almost no cost, and the stretch must hold some (else it is the
 * textures-only case's). (A large texture, Ricco Harbor's 672 KB RGB565 ones, found no stretch
 * without a texture drawn in the last frames and stayed in FCRAM while vertex copies held 1.3 MB.) */
static uint32_t s_moveFrame;
static void vram_make_room_moving(PicaTex* t, uint32_t h, int withVtx)
{
	if (withVtx) {
		if (!h || s_vmBytes <= s_spareUsed || s_poolSize - s_poolUsed + s_vmBytes - s_spareUsed < pool_round(t->vslot) + copy_reserve()) return;
	} else if (s_moveFrame && s_frameNo - s_moveFrame < 60) {
		return;
	}
	int first, last;
	uint32_t start, lo, hi;
	copy_region_lend(&lo, &hi);
	s_winVtx = withVtx;
	const int ok = pool_window(t->vslot, WIN_COPY_LATER, NULL, 0, 0, s_poolSize, lo, hi, &first, &last, &start);
	s_winVtx = 0;
	if (!ok) return;
	for (int k = first; k < last; k++)
		if (s_pent[k].copy != 2 && (!s_pent[k].t || s_pent[k].t->vslot >= t->vslot)) return;
	const int vtx = pool_vtx_in(first, last);
	if (withVtx && !vtx) return;
	if (!withVtx) s_moveFrame = s_frameNo;
	const PoolClear how = {1, CLEAR_WAIT_ALL, 0, &s_vramMoved, &s_vramMoved, &s_vmGaveTex};
	pool_clear(first, last, &how);
	if (vtx) vm_hold();
	/* t tries again 3 frames on, once the stretch is freed (two frame starts) and before the textures
	 * moved out try again (VRAM_IDLE): trying with them, they took their places back first. */
	t->vtryFrame = s_frameNo - VRAM_IDLE + 3;
}
/* No place for t, a texture a draw binds, even with the textures worth less giving way: the stretch
 * it could have if copies of resident vertices in it gave way too (with idle textures and those
 * worth less), the textures before vertices. Those go (freed two frame starts on), t tries again 3
 * frames on, and no new vertex copies are made meanwhile, so the stretch is t's. The vertex copies
 * are placed from the pool's top (small textures' end), large textures from its bottom: they meet
 * only once VRAM is full, and then the vertices move. */
static void vm_make_room_for(PicaTex* t)
{
	int first, last;
	uint32_t start, lo, hi;
	copy_region_lend(&lo, &hi);
	const uint32_t h = s_vramPlace && tex_heat(t) >= VRAM_HOT ? tex_heat(t) : 0;
	s_winVtx = 1;
	const int ok = s_npent + 1 < POOL_MAX &&
	               pool_window(t->vslot, WIN_TEX, t, h, 0, s_poolSize, lo, hi, &first, &last, &start);
	s_winVtx = 0;
	if (!ok) {
		vram_make_room_moving(t, h, 1);
		return;
	}
	/* (vram_place found nothing without them: nothing changes with them either) */
	if (!pool_vtx_in(first, last)) return;
	const PoolClear how = {1, CLEAR_WAIT_NONE, 0, &s_vramDisplaced, &s_vramDisplaced, &s_vmGaveTex};
	pool_clear(first, last, &how);
	vm_hold();
	t->vtryFrame = s_frameNo - VRAM_IDLE + 3;
}
static void vram_copy(PicaTex* t);
/* A draw binds t: give it a VRAM copy if there is (or can be made) room. */
static void vram_try(PicaTex* t)
{
	if (t->noVram || !s_pool) return;
	/* L4 (and I4, stored as L4) is never read from VRAM: its VRAM copy is L8, twice the size, the
	 * texels expanded on the way (vram_copy). Read as L4 from VRAM, a New 3DS's GPU broke down within
	 * seconds of Pianta Village's first L4 copies: frames stopped finishing, or the whole console locked
	 * up, or garbage showed that stayed in other apps and the HOME menu until a reboot (2026-12-06 and
	 * 12-10, about 20 console runs). Not the copies (made and never read: no trouble), not our VRAM
	 * writes (all checked against the pool), and no isolated draw reproduced it: L4 from VRAM at any
	 * size, alignment, bank, filter, wrap, coordinates (NaN, 1e5, shrunk 20 texels a pixel), unit, two
	 * or three L4 units in a draw, beside DMA copies and fills, drew without fault, and clearing the
	 * texture cache around each draw reading one did not help. Azahar draws it right. It took the
	 * game's own mix of draws: the GPU's texture unit, it seems. */
	t->v8 = t->tex.fmt == GPU_L4;
	if (t->vtryFrame && s_frameNo - t->vtryFrame < VRAM_IDLE) return; /* no room lately */
	t->vtryFrame = s_frameNo;
	if (s_nvlist >= VRAM_MAX) return;
	/* voff: where the copied levels start in tex.data; vbytes: their size in VRAM (twice their size in
	 * tex.data when v8) */
	const uint32_t size0 = t->tex.size << t->v8; /* level 0's bytes in VRAM */
	t->voff = t->vskip ? (uint32_t)C3D_TexCalcTotalSize(t->tex.size, t->vskip - 1) : 0;
	/* (Drawn with one level: only that one.) */
	t->vbytes = t->level0Only ? (uint32_t)C3D_TexCalcLevelSize(size0, t->vskip) : ((t->bytes - t->voff) << t->v8);
	/* Azahar takes a copy of a texture's lower levels for a texture with as many levels as the
	 * texture it came from (AccelerateTextureCopy: its destination takes the source surface's level
	 * count), and writes those levels back into memory later: past the copy, over whatever the pool
	 * put there (a 32x32 texture's 8x8 level put 80 bytes over resident vertices in Ricco Harbor:
	 * a stretched vertex). The slot holds them; a console writes only vbytes. */
	t->vslot = t->vbytes;
	if (t->vskip && !t->level0Only) {
		const uint32_t chain = (uint32_t)C3D_TexCalcTotalSize(C3D_TexCalcLevelSize(size0, t->vskip), t->tex.maxLevel);
		if (chain > t->vslot) t->vslot = chain;
	}
	t->vskipNow = t->vskip;
	void* p = vram_place(t);
	if (!p) {
		s_vramNoRoom++;
		vm_make_room_for(t);
		return;
	}
	tex_count(t, -1);
	t->vram = p;
	t->vramUse = s_frameNo;
	tex_count(t, 1);
	s_vlist[s_nvlist++] = t;
	t->vtryFrame = 0;
	vram_copy(t);
}
static void vlist_remove(PicaTex* t)
{
	for (int i = 0; i < s_nvlist; i++)
		if (s_vlist[i] == t) {
			s_vlist[i] = s_vlist[--s_nvlist];
			break;
		}
}
static void vram_drop(PicaTex* t)
{
	vlist_remove(t);
	if (t->vpending) vram_unpend(t);
	tex_count(t, -1);
	pool_free(t->vram);
	t->vram = NULL;
	t->vready = 0;
	tex_count(t, 1);
}
/* t's draws go back to FCRAM now; its VRAM is freed two frame starts on (release_dead). */
static bool vram_drop_later(PicaTex* t)
{
	if (s_nvlater[0] >= VRAM_LATER) return false;
	const int i = pool_find(t->vram);
	if (i >= 0) s_pent[i].t = NULL;
	vlist_remove(t);
	if (t->vpending) vram_unpend(t);
	tex_count(t, -1);
	s_vlater[0][s_nvlater[0]++] = t->vram;
	t->vram = NULL;
	t->vready = 0;
	tex_count(t, 1);
	return true;
}
/* For an EFB-copy texture: `bytes` of the pool, from a gap or from textures not drawn in a frame the
 * GPU may still be drawing, the least worth first. */
/* EFB copy c's `bytes` within [from, limit), from textures not drawn in a frame the GPU may still be
 * drawing, freed now. */
static void* pool_copy_take(uint32_t bytes, PicaTex* c, uint32_t from, uint32_t limit)
{
	int first, last;
	uint32_t start;
	if (s_npent + 1 >= POOL_MAX || !pool_window(bytes, WIN_COPY_NOW, NULL, 0, from, limit, 0, 0, &first, &last, &start))
		return NULL;
	const PoolClear how = {0, CLEAR_WAIT_NONE, 1, &s_vramEvicted, &s_vramEvicted, NULL};
	pool_clear(first, last, &how);
	return pool_put(first, start, pool_round(bytes), c, 1);
}
static void* pool_copy_alloc(uint32_t bytes, PicaTex* c)
{
	void* p = pool_first_fit(bytes, c, 1, 0, 0);
	return p ? p : pool_copy_take(bytes, c, 0, s_poolSize);
}

/* For an EFB copy with no room even then (every texture in VRAM drawn lately): textures give way,
 * whatever their age (they draw from FCRAM meanwhile, and wait VRAM_IDLE frames before trying for
 * VRAM again), the stretch of `bytes` and a quarter more worth least, freed two frames on. A copy can
 * go nowhere else, a texture can: the copy is coarser or lost only until then. Once per 3 frames, so a
 * copy failing each frame meanwhile does not take more, and when no copy has been made since the last
 * time, at twice the last wait, up to 10 s: a Bianco Hills test with 3 MB of VRAM taken away gave up
 * 4 MB of textures in 40 s. */
static uint32_t s_vlaterFrame;
static uint32_t s_vlaterGap = 3;
static int s_copyMadeSince;
static void vram_make_room_later(uint32_t bytes)
{
	if (s_vlaterFrame && s_frameNo - s_vlaterFrame < s_vlaterGap) return;
	if (s_vlaterFrame) s_vlaterGap = s_copyMadeSince ? 3 : s_vlaterGap * 2 > 300 ? 300 : s_vlaterGap * 2;
	s_vlaterFrame = s_frameNo;
	s_copyMadeSince = 0;
	int first, last;
	uint32_t start;
	/* (copies of resident vertices give way too, at less cost than any texture) */
	s_winVtx = 1;
	const int ok = pool_window(bytes + bytes / 4, WIN_COPY_LATER, NULL, 0, 0, s_poolSize, 0, 0, &first, &last, &start);
	s_winVtx = 0;
	if (!ok) return;
	vm_hold();
	const PoolClear how = {1, CLEAR_WAIT_ALL, 1, &s_vramEvicted, &s_vramEvicted, &s_vmGaveCopies};
	pool_clear(first, last, &how);
}
uint32_t pica_vram_given_to_copies(void) { return s_vramGivenToCopies; }
static void vram_unpend(PicaTex* t)
{
	for (int i = 0; i < s_nvpend; i++)
		if (s_vpend[i] == t) {
			s_vpend[i] = s_vpend[--s_nvpend];
			break;
		}
	t->vpending = 0;
}
/* The L8 texels of L4 data (vram_copy), in linear memory the copy reads when the frame's queue runs:
 * one buffer per ring half, reused when the vertex ring's half is (the queue that read it has run). */
#define STAGE_BYTES (256u << 10) /* (a 256x256 L4 with its levels is 170 KB as L8) */
static void cache_flush(const void* p, uint32_t n);
static uint8_t* s_stage[2];
static uint32_t s_stageUsed;
static uint32_t s_stageBytes; /* (for [perf]) bytes expanded */
static const uint8_t* stage_l4_as_l8(const uint8_t* src, uint32_t bytes8)
{
	if (!s_stage[0]) {
		LIN_LOCK();
		s_stage[0] = (uint8_t*)linearAlloc(STAGE_BYTES);
		s_stage[1] = (uint8_t*)linearAlloc(STAGE_BYTES);
		LIN_UNLOCK();
		if (!s_stage[0] || !s_stage[1]) return NULL;
	}
	if (s_stageUsed + bytes8 > STAGE_BYTES) return NULL;
	uint8_t* d = s_stage[s_half] + s_stageUsed;
	/* L4 and L8 lay texels out alike (8x8 tiles, Morton order inside), levels one after another: byte i
	 * of L4 holds texels 2i (low half) and 2i + 1 */
	static uint8_t lut[256][2];
	if (!lut[255][0])
		for (int b = 0; b < 256; b++) lut[b][0] = (uint8_t)((b & 15) * 17), lut[b][1] = (uint8_t)((b >> 4) * 17);
	for (uint32_t i = 0; i < bytes8 / 2; i++) memcpy(d + 2 * i, lut[src[i]], 2);
	cache_flush(d, bytes8);
	s_stageUsed += (bytes8 + 15u) & ~15u;
	s_stageBytes += bytes8;
	return d;
}
void pica_l4_vram_stats(uint32_t* count, uint32_t* kb, uint32_t* expandedKB)
{
	uint32_t n = 0, b = 0;
	for (int i = 0; i < s_nvlist; i++)
		if (s_vlist[i]->v8) n++, b += s_vlist[i]->vbytes;
	*count = n;
	*kb = b >> 10;
	*expandedKB = s_stageBytes >> 10;
}
/* Queues the copy into VRAM if this frame's queue has room, else for the next frame start. */
static int s_vfyOn; /* off unless asked for (pica_set_vram_check) */
static void vram_copy(PicaTex* t)
{
	/* Rewritten again within a few frames (animated: water, movies): such a texture stays in
	 * FCRAM. Its copies cost a DMA every frame, and a copy could read the FCRAM original while
	 * the CPU rewrites it for the next frame. Its VRAM copy goes unbound and is evicted later. */
	if (t->vcopyFrame && s_frameNo - t->vcopyFrame < 8) {
		t->noVram = 1;
		t->vready = 0;
		if (t->vpending) vram_unpend(t);
		s_vramAnimated++;
		return;
	}
	const uint8_t* src = (const uint8_t*)t->tex.data + t->voff;
	if (s_in_frame && s_ovl && ovl_queue_room() && t->v8) {
		src = stage_l4_as_l8(src, t->vbytes);
		if (!src) goto later; /* (this frame's staging is full) */
	}
	if (s_in_frame && s_ovl && ovl_queue_room()) {
		GX_TextureCopy((u32*)src, 0, (u32*)t->vram, 0, t->vbytes, 8);
		s_texGen++;
		t->vready = 1;
		t->vcopyFrame = s_frameNo;
		s_vramCopies++;
		if (t->vpending) vram_unpend(t);
	} else {
	later:
		t->vready = 0;
		if (!t->vpending && s_nvpend < VRAM_PENDING) {
			t->vpending = 1;
			s_vpend[s_nvpend++] = t;
		}
	}
}
/* At a frame start, with the frame's queue bound and empty. */
static void vram_drain(void)
{
	for (int i = s_nvpend - 1; i >= 0 && ovl_queue_room(); i--) {
		PicaTex* t = s_vpend[i];
		if (t->dead || t->noVram) continue;
		vram_copy(t);
	}
}
/* ---- resident vertices in VRAM (settings.txt vertex_vram) ---------------------------------- */
/* The GX back end's resident pages (its display-list arena, in FCRAM): the parts draws read are
 * copied into the VRAM the EFB copies and textures leave, the most read per byte first, until it is
 * full, and draws read them there. A New 3DS's GPU reads vertices from FCRAM at the shader's pace
 * only while the CPU cores leave memory alone, which in play they never do: with two cores copying
 * memory, an index cost 97-104 ns with 36-byte vertices in FCRAM and 42-48 in VRAM (214 vs 42 with
 * 56 bytes; [vbench], 2026-12-08). Indices stay in FCRAM: in VRAM they gained nothing.
 * A copy is a segment of a page: 8 KB chunks, joined where a draw reads across their boundary (so
 * a draw reads one segment or none) and, else, up to VM_SEG_MAX while each is read; the GPU reads
 * a segment through a base address that many bytes before it (its offsets in the page kept).
 * Exact: a segment holds the page's bytes, written once (pages are only appended to, and emptied
 * with a new arena generation; a segment holds only what draws had reached). Order: EFB copies,
 * then textures, then vertices: a texture or a copy finding no room takes vertex copies' place
 * (vm_make_room_for, vram_make_room_later), and none are made for VM_HOLD frames after. */
#define VM_SH 13                 /* chunks of 8 KB */
#define VM_SEG_MAX (64u << 10)   /* a segment joined only for being read, at most this */
#define VM_PAGES 128
#define VM_SEGS 512
#define VM_CANDS 1024
#define VM_WINDOW 30             /* frames between decisions */
#define VM_MARGIN (32u << 10)    /* pool room left free (a texture new to the scene, before it asks) */
#define VM_HOLD 10               /* frames without new copies after some gave way */
#define VM_SWAP_BYTES (256u << 10) /* copies a window gives up for ones read twice as much per byte */
typedef struct {
	const uint8_t* page; /* NULL: a free slot */
	uint32_t gen, end;   /* its arena generation; bytes from its start draws reached */
	uint32_t nch;        /* chunks its arrays hold */
	uint32_t* heat;      /* bytes draws read in each chunk: [0, nch) this window, [nch, 2 nch) the last */
	uint8_t* cross;      /* 1: a draw read across the chunk's end into the next */
	uint32_t lastFrame;
	int16_t first, lastSeg; /* its segments (a list through VSeg.next), the one a draw found last */
} VPage;
typedef struct {
	int16_t pg, next;    /* pg -1: a free slot */
	uint32_t lo, hi;     /* the page's bytes it holds */
	uint8_t* vram;       /* its pool entry (copy 2) */
	uint32_t size, heat; /* the entry's size; bytes draws read from it in the last window */
	uint32_t hash, madeFrame; /* (vertex_vram_check: the page's bytes when copied, and when) */
	uint8_t checked; /* (vertex_vram_check: looked at since it was made) */
} VSeg;
typedef struct {
	int16_t pg, seg;     /* seg: the copy holding it, or -1 */
	uint32_t lo, hi, heat;
} VCand;
static VPage s_vp[VM_PAGES];
static VSeg s_vs[VM_SEGS];
static VCand s_vc[VM_CANDS];
static int s_nvc, s_vcNext; /* candidates, the next one to place */
static int s_vmOn = 1, s_vmLastPg = -1, s_vmGenSeen;
static uint32_t s_vmGenNow, s_vmFrame, s_vmHeldUntil, s_vmSegs;
static uint64_t s_vmReadVram, s_vmReadAll; /* bytes draws read: from VRAM copies, in all (for [perf]) */
static uint32_t s_vmCopies, s_vmSwaps, s_vmNoRoom;
void pica_set_vertex_vram(int on) { s_vmOn = on; }
static void vm_hold(void) { s_vmHeldUntil = s_frameNo + VM_HOLD; }

static int vm_page_grow(VPage* p, uint32_t end)
{
	const uint32_t need = (end + (1u << VM_SH) - 1) >> VM_SH;
	if (need <= p->nch) return 1;
	uint32_t n = p->nch ? p->nch : 8;
	while (n < need) n *= 2;
	uint32_t* h = (uint32_t*)calloc(2 * (size_t)n, 4);
	uint8_t* c = (uint8_t*)calloc(n, 1);
	if (!h || !c) {
		free(h);
		free(c);
		return 0;
	}
	if (p->nch) {
		memcpy(h, p->heat, p->nch * 4u);
		memcpy(h + n, p->heat + p->nch, p->nch * 4u);
		memcpy(c, p->cross, p->nch);
	}
	free(p->heat);
	free(p->cross);
	p->heat = h;
	p->cross = c;
	p->nch = n;
	return 1;
}

/* A draw of resident vertices: the page it reads, `from` to `end` bytes from its start. The page's
 * start to draw from: a segment's base when one holds them, else the page. */
static int s_vmReady; /* (vm_frame has set the segment slots free) */
const void* pica_vertex_vram(const void* page, uint32_t gen, uint32_t from, uint32_t end)
{
	if (!s_vmOn || end <= from || !s_vmReady) return page;
	if (gen != s_vmGenNow) {
		s_vmGenNow = gen;
		s_vmGenSeen = 1;
		s_vmLastPg = -1;
	}
	s_vmReadAll += end - from;
	int pi = s_vmLastPg;
	if (pi < 0 || s_vp[pi].page != page || s_vp[pi].gen != gen) {
		pi = -1;
		int fr = -1;
		for (int i = 0; i < VM_PAGES; i++) {
			if (s_vp[i].page == page && s_vp[i].gen == gen) {
				pi = i;
				break;
			}
			if (fr < 0 && !s_vp[i].page) fr = i;
		}
		if (pi < 0) {
			if (fr < 0) return page;
			VPage* n = &s_vp[fr];
			memset(n, 0, sizeof *n);
			n->page = (const uint8_t*)page;
			n->gen = gen;
			n->first = n->lastSeg = -1;
			pi = fr;
		}
		s_vmLastPg = pi;
	}
	VPage* p = &s_vp[pi];
	if (!vm_page_grow(p, end)) return page;
	if (end > p->end) p->end = end;
	p->lastFrame = s_frameNo;
	const uint32_t c0 = from >> VM_SH, c1 = (end - 1) >> VM_SH;
	for (uint32_t c = c0; c <= c1; c++) {
		const uint32_t a = c << VM_SH, b = a + (1u << VM_SH);
		p->heat[c] += (end < b ? end : b) - (from > a ? from : a);
		if (c < c1) p->cross[c] = 1;
	}
	int si = p->lastSeg;
	if (si < 0 || s_vs[si].pg != pi || from < s_vs[si].lo || end > s_vs[si].hi)
		for (si = p->first; si >= 0; si = s_vs[si].next)
			if (from >= s_vs[si].lo && end <= s_vs[si].hi) break;
	if (si < 0) return page;
	p->lastSeg = (int16_t)si;
	s_vmReadVram += end - from;
	return s_vs[si].vram - s_vs[si].lo;
}
/* Segment si's copy freed two frame starts on (the GPU may still read it); 0 when that list is full. */
static int vm_seg_drop(int si)
{
	VSeg* g = &s_vs[si];
	if (g->pg < 0) return 1;
	if (s_nvlater[0] < VRAM_LATER) s_vlater[0][s_nvlater[0]++] = g->vram;
	else if (!s_spareLend && efb_spare_has(g->vram)) efb_spare_free(g->vram); /* (taken back: efb_spare_take) */
	else return 0;
	VPage* p = &s_vp[g->pg];
	for (int16_t* at = &p->first; *at >= 0; at = &s_vs[*at].next)
		if (*at == si) {
			*at = g->next;
			break;
		}
	if (p->lastSeg == si) p->lastSeg = -1;
	s_vmBytes -= g->size;
	s_vmSegs--;
	g->pg = -1;
	for (int i = 0; i < s_nvc; i++)
		if (s_vc[i].seg == si) s_vc[i].seg = -1;
	return 1;
}
/* The segment at pool offset off gives way. */
static int vm_drop_at(uint32_t off)
{
	uint8_t* v = s_pool + off;
	for (int i = 0; i < VM_SEGS; i++)
		if (s_vs[i].pg >= 0 && s_vs[i].vram == v) return vm_seg_drop(i);
	return 0;
}
static void vm_page_forget(int pi)
{
	VPage* p = &s_vp[pi];
	while (p->first >= 0)
		if (!vm_seg_drop(p->first)) return; /* (the rest next frame) */
	free(p->heat);
	free(p->cross);
	memset(p, 0, sizeof *p);
	for (int i = 0; i < s_nvc; i++)
		if (s_vc[i].pg == pi) s_vc[i].pg = -1;
	if (s_vmLastPg == pi) s_vmLastPg = -1;
}
/* WIN_VTX: the candidate a stretch is sought for, and the cost of segment copies in it. */
static uint32_t s_vmWinHeat, s_vmWinSize;
static int vm_seg_cost(uint32_t off, uint64_t* cost)
{
	uint8_t* v = s_pool + off;
	for (int i = 0; i < VM_SEGS; i++) {
		const VSeg* g = &s_vs[i];
		if (g->pg < 0 || g->vram != v) continue;
		if ((uint64_t)g->heat * 2 * s_vmWinSize >= (uint64_t)s_vmWinHeat * (g->hi - g->lo)) return 0;
		*cost = (uint64_t)g->heat + 1;
		return 1;
	}
	return 0; /* (one already given up: freed later) */
}
/* A gap of `size` outside [lo, hi). */
static int vm_gap(uint32_t size, uint32_t lo, uint32_t hi)
{
	uint32_t at = 0;
	for (int i = 0; i <= s_npent; i++) {
		const uint32_t lim = i < s_npent ? s_pent[i].off : s_poolSize;
		const uint32_t l1 = lim < lo ? lim : lo, a2 = at > hi ? at : hi;
		if ((l1 > at && l1 - at >= size) || (lim > a2 && lim - a2 >= size)) return 1;
		if (i < s_npent) at = pool_end(i);
	}
	return 0;
}
static int vm_cand_cmp(const void* a, const void* b)
{
	const VCand *x = (const VCand*)a, *y = (const VCand*)b;
	/* read per byte, most first */
	const uint64_t l = (uint64_t)x->heat * (y->hi - y->lo), r = (uint64_t)y->heat * (x->hi - x->lo);
	return l > r ? -1 : l < r ? 1 : 0;
}
/* The segments to hold, from the last window's reads: each page's chunks read, joined where a draw
 * read across, and up to VM_SEG_MAX where not; copies that are no longer one go. */
static void vm_decide(void)
{
	s_nvc = 0;
	for (int pi = 0; pi < VM_PAGES; pi++) {
		VPage* p = &s_vp[pi];
		if (!p->page) continue;
		const uint32_t n = (p->end + (1u << VM_SH) - 1) >> VM_SH;
		const uint32_t* h = p->heat + p->nch;
		for (uint32_t c = 0; c < n && s_nvc < VM_CANDS;) {
			if (!h[c] && !(c && p->cross[c - 1])) {
				c++;
				continue;
			}
			const uint32_t c0 = c;
			uint32_t heat = h[c];
			while (c + 1 < n && (p->cross[c] || (h[c + 1] && ((c + 2 - c0) << VM_SH) <= VM_SEG_MAX))) heat += h[++c];
			c++;
			VCand* k = &s_vc[s_nvc++];
			k->pg = (int16_t)pi;
			k->seg = -1;
			k->lo = c0 << VM_SH;
			k->hi = c << VM_SH < p->end ? c << VM_SH : p->end;
			k->heat = heat;
		}
	}
	/* Each copy that is still a candidate stays as it is; one not read lately stays too while VRAM
	 * has room (a candidate read 0: the first to give way), unless a candidate overlaps it. */
	for (int si = 0; si < VM_SEGS; si++) {
		VSeg* g = &s_vs[si];
		if (g->pg < 0) continue;
		int found = 0, overlap = 0;
		for (int i = 0; i < s_nvc; i++) {
			if (s_vc[i].pg != g->pg) continue;
			if (s_vc[i].lo == g->lo && s_vc[i].hi == g->hi) {
				s_vc[i].seg = (int16_t)si;
				g->heat = s_vc[i].heat;
				found = 1;
				break;
			}
			if (s_vc[i].lo < g->hi && g->lo < s_vc[i].hi) overlap = 1;
		}
		if (found) continue;
		if (overlap || s_nvc == VM_CANDS) {
			vm_seg_drop(si);
			continue;
		}
		VCand* k = &s_vc[s_nvc++];
		k->pg = g->pg;
		k->seg = (int16_t)si;
		k->lo = g->lo;
		k->hi = g->hi;
		k->heat = g->heat = 0;
	}
	qsort(s_vc, (size_t)s_nvc, sizeof s_vc[0], vm_cand_cmp);
	s_vcNext = 0;
	/* Room for the most read: the first that fits in no gap takes a stretch whose vertex copies are
	 * read less than half as much per byte (one a window; textures never move for it). Freed two
	 * frame starts on, it is placed at the next decision, before the ones read less. */
	uint32_t lo, hi;
	copy_region_lend(&lo, &hi);
	for (int i = 0; i < s_nvc; i++) {
		const VCand* k = &s_vc[i];
		if (k->seg >= 0 || k->pg < 0 || !k->heat) continue;
		const uint32_t size = pool_round(k->hi - k->lo);
		if (s_poolSize - s_poolUsed >= size + VM_MARGIN + copy_reserve() && vm_gap(size, lo, hi)) continue;
		s_vmWinHeat = k->heat;
		s_vmWinSize = k->hi - k->lo;
		int first, last;
		uint32_t start;
		if (pool_window(size, WIN_VTX, NULL, 0, 0, s_poolSize, lo, hi, &first, &last, &start) && last > first) {
			const PoolClear how = {1, CLEAR_WAIT_NONE, 0, NULL, NULL, &s_vmSwaps};
			pool_clear(first, last, &how);
		}
		break;
	}
}
/* Self-check (autorun.txt vertex_vram_check): one segment at a time, the GPU copies it back into
 * FCRAM, and two frame starts later (its queue has run) that is compared with the page's bytes it
 * was copied from; mismatches and pool entries that are not the segment's are logged. */
static void cache_invalidate(const void* p, uint32_t n);
static uint32_t vm_hash(const uint8_t* p, uint32_t n)
{
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
	return h;
}
#define VM_CHECK_BYTES (1024u << 10)
static int s_vmCheck;
static uint8_t* s_vmCheckBuf;
static int s_vmCheckSeg = -1, s_vmCheckNext;
static uint32_t s_vmCheckFrame, s_vmCheckLo, s_vmCheckHi, s_vmCheckOk, s_vmCheckBad;
static const uint8_t* s_vmCheckPage;
static uint8_t* s_vmCheckVram;
void pica_set_vertex_vram_check(int on) { s_vmCheck = on; }
static void vm_check(void)
{
	if (!s_vmCheckBuf) {
		LIN_LOCK();
		s_vmCheckBuf = (uint8_t*)linearAlloc(VM_CHECK_BYTES);
		LIN_UNLOCK();
		if (!s_vmCheckBuf) {
			s_vmCheck = 0;
			return;
		}
	}
	if (s_vmCheckSeg >= 0) {
		if (s_frameNo - s_vmCheckFrame < 3) return;
		const VSeg* g = &s_vs[s_vmCheckSeg];
		if (g->pg >= 0 && g->vram == s_vmCheckVram && g->lo == s_vmCheckLo && g->hi == s_vmCheckHi &&
		    s_vp[g->pg].page == s_vmCheckPage) {
			const uint32_t n = s_vmCheckHi - s_vmCheckLo;
			cache_invalidate(s_vmCheckBuf, (n + 15) & ~15u);
			const uint8_t* a = s_vmCheckBuf;
			const uint8_t* b = s_vmCheckPage + s_vmCheckLo;
			uint32_t bad = 0, first = 0;
			for (uint32_t i = 0; i < n; i++)
				if (a[i] != b[i] && !bad++) first = i;
			if (bad) {
				s_vmCheckBad++;
				uint32_t lastBad = first;
				for (uint32_t i = first; i < n; i++)
					if (a[i] != b[i]) lastBad = i;
				fprintf(stderr, "[vmcheck] segment %d of page %p [%lu, %lu) at %p: %lu bytes differ, +%lu to +%lu; page %s since "
				        "its copy (frame %lu, now %lu)\n", s_vmCheckSeg, (const void*)s_vmCheckPage, (unsigned long)s_vmCheckLo,
				        (unsigned long)s_vmCheckHi, (void*)s_vmCheckVram, (unsigned long)bad, (unsigned long)first,
				        (unsigned long)lastBad, vm_hash(b, n) == g->hash ? "UNCHANGED" : "CHANGED", (unsigned long)g->madeFrame,
				        (unsigned long)s_frameNo);
				char hx[2][100];
				for (int w = 0; w < 2; w++)
					for (int i = 0; i < 32; i++) snprintf(hx[w] + 3 * i, 4, "%02x ", (w ? b : a)[(first & ~15u) + i]);
				fprintf(stderr, "[vmcheck]   vram: %s\n[vmcheck]   page: %s\n", hx[0], hx[1]);
			} else {
				s_vmCheckOk++;
			}
			if ((s_vmCheckOk + s_vmCheckBad) % 100 == 0)
				fprintf(stderr, "[vmcheck] %lu segments checked, %lu differed\n", (unsigned long)(s_vmCheckOk + s_vmCheckBad),
				        (unsigned long)s_vmCheckBad);
		}
		s_vmCheckSeg = -1;
	}
	/* New copies first (each soon after it is made), then all in turn. */
	int fresh = -1;
	for (int k = 0; k < VM_SEGS && fresh < 0; k++)
		if (s_vs[k].pg >= 0 && !s_vs[k].checked && s_frameNo - s_vs[k].madeFrame >= 2) fresh = k;
	for (int k = 0; k < VM_SEGS; k++) {
		const int si = fresh >= 0 ? fresh : (s_vmCheckNext + k) % VM_SEGS;
		VSeg* g = &s_vs[si];
		if (g->pg < 0 || g->hi - g->lo > VM_CHECK_BYTES || !ovl_queue_room()) continue;
		g->checked = 1;
		const int pe = pool_find(g->vram);
		if (!efb_spare_has(g->vram) && (pe < 0 || s_pent[pe].copy != 2 || s_pent[pe].size != g->size))
			fprintf(stderr, "[vmcheck] segment %d at %p: pool entry %d (copy %d, size %lu vs %lu)\n", si, (void*)g->vram, pe,
			        pe >= 0 ? s_pent[pe].copy : -1, pe >= 0 ? (unsigned long)s_pent[pe].size : 0, (unsigned long)g->size);
		GX_TextureCopy((u32*)g->vram, 0, (u32*)s_vmCheckBuf, 0, (g->hi - g->lo + 15) & ~15u, 8);
		s_vmCheckSeg = si;
		if (fresh < 0) s_vmCheckNext = si + 1;
		s_vmCheckFrame = s_frameNo;
		s_vmCheckLo = g->lo;
		s_vmCheckHi = g->hi;
		s_vmCheckPage = s_vp[g->pg].page;
		s_vmCheckVram = g->vram;
		break;
	}
}
/* At a frame start, in the frame (its copies run before its draws). */
static void efb_spare_frame(void);
static void vm_frame(void)
{
	if (!s_pool || !s_ovl) return;
	efb_spare_frame();
	if (!s_vmReady) { /* (pg -1: a free slot) */
		for (int i = 0; i < VM_SEGS; i++) s_vs[i].pg = -1;
		s_vmReady = 1;
	}
	if (!s_vmOn) {
		for (int i = 0; i < VM_PAGES; i++)
			if (s_vp[i].page) vm_page_forget(i);
		s_nvc = 0;
		return;
	}
	if (s_vmGenSeen) { /* pages of an older generation are gone */
		s_vmGenSeen = 0;
		for (int i = 0; i < VM_PAGES; i++)
			if (s_vp[i].page && s_vp[i].gen != s_vmGenNow) vm_page_forget(i);
	}
	if (s_frameNo - s_vmFrame >= VM_WINDOW) {
		s_vmFrame = s_frameNo;
		for (int i = 0; i < VM_PAGES; i++) {
			VPage* p = &s_vp[i];
			if (!p->page) continue;
			if (s_frameNo - p->lastFrame > 4 * VM_WINDOW) { /* not drawn lately */
				vm_page_forget(i);
				continue;
			}
			memcpy(p->heat + p->nch, p->heat, p->nch * 4u);
			memset(p->heat, 0, p->nch * 4u);
		}
		vm_decide();
	}
	if (s_vmCheck) vm_check();
	if ((int32_t)(s_frameNo - s_vmHeldUntil) < 0) return;
	/* Copies of the candidates in turn, the most read per byte first, while VRAM has room for them
	 * (beyond VM_MARGIN and what EFB copies keep free), from the pool's top. */
	uint32_t lo, hi;
	copy_region_lend(&lo, &hi);
	for (int made = 0; s_vcNext < s_nvc && made < 4 && ovl_queue_room() && s_npent + 16 < POOL_MAX; s_vcNext++) {
		VCand* k = &s_vc[s_vcNext];
		if (k->seg >= 0 || k->pg < 0 || !k->heat) continue;
		const VPage* p = &s_vp[k->pg];
		const uint32_t bytes = (k->hi - k->lo + 15) & ~15u, size = pool_round(bytes);
		/* The EFB's spare rows first (efb_spare_alloc), then the pool. */
		uint8_t* v = (uint8_t*)efb_spare_alloc(size);
		if (!v && s_poolSize - s_poolUsed < size + VM_MARGIN + copy_reserve()) {
			s_vmNoRoom++;
			continue; /* (a smaller one may fit) */
		}
		int si = 0;
		while (si < VM_SEGS && s_vs[si].pg >= 0) si++;
		if (si == VM_SEGS) {
			if (v) efb_spare_free(v);
			break;
		}
		if (!v) v = (uint8_t*)pool_last_fit(bytes, NULL, 2, lo, hi);
		if (!v) continue;
		/* The GPU reads from the segment's base, k->lo bytes before it: inside VRAM (from 0x1F000000). */
		if ((uintptr_t)v - 0x1F000000u < k->lo) {
			pool_free(v);
			continue;
		}
		GX_TextureCopy((u32*)(p->page + k->lo), 0, (u32*)v, 0, bytes, 8);
		VSeg* g = &s_vs[si];
		if (s_vmCheck) {
			g->hash = vm_hash(p->page + k->lo, k->hi - k->lo);
			g->madeFrame = s_frameNo;
			g->checked = 0;
		}
		g->pg = k->pg;
		g->lo = k->lo;
		g->hi = k->hi;
		g->vram = v;
		g->size = size;
		g->heat = k->heat;
		g->next = s_vp[k->pg].first;
		s_vp[k->pg].first = (int16_t)si;
		k->seg = (int16_t)si;
		s_vmBytes += size;
		s_vmSegs++;
		s_vmCopies++;
		made++;
	}
}
/* For [perf]: the copies now, and the share of what resident draws read since the last call that
 * came from them (per mille); copies given up for textures, for EFB copies, and for vertices read
 * more (so far). */
void pica_vertex_vram_stats(uint32_t* kb, uint32_t* segs, uint32_t* permille, uint32_t* copies, uint32_t* gaveTex,
                            uint32_t* gaveCopies, uint32_t* swaps)
{
	*kb = s_vmBytes >> 10;
	*segs = s_vmSegs;
	*permille = s_vmReadAll ? (uint32_t)(s_vmReadVram * 1000 / s_vmReadAll) : 0;
	*copies = s_vmCopies;
	*gaveTex = s_vmGaveTex;
	*gaveCopies = s_vmGaveCopies;
	*swaps = s_vmSwaps;
	s_vmReadVram = s_vmReadAll = 0;
}

/* Self-check of the VRAM copies (each run, one texture at a time): the GPU copies a texture's
 * VRAM copy back into FCRAM, and two frame starts later (its queue has run by then) it is
 * compared with the FCRAM original it was copied from. Mismatches are logged with the texture's
 * size and format, as are the totals now and then. */
#define VFY_BYTES (1024u << 10)
static uint8_t* s_vfyBuf;
static PicaTex* s_vfyTex;
static uint32_t s_vfyFrame, s_vfyBytes, s_vfyOff, s_vfyNext, s_vfyOk, s_vfyBad, s_vfyLog;
void pica_set_vram_check(int on) { s_vfyOn = on; }
static void vram_verify(void)
{
	if (!s_vfyBuf) {
		LIN_LOCK();
		s_vfyBuf = (uint8_t*)linearAlloc(VFY_BYTES);
		LIN_UNLOCK();
		if (!s_vfyBuf) return;
	}
	if (s_vfyTex) {
		if (s_frameNo - s_vfyFrame < 2) return;
		PicaTex* t = s_vfyTex;
		s_vfyTex = NULL;
		bool live = false;
		for (int i = 0; i < s_nvlist && !live; i++) live = s_vlist[i] == t;
		/* Gone, or copied again since (its original may have changed): no verdict. */
		if (!live || t->dead || t->vpending || (int32_t)(t->vcopyFrame - s_vfyFrame) >= 0) return;
		GSPGPU_InvalidateDataCache(s_vfyBuf, s_vfyBytes);
		const uint8_t* a = (const uint8_t*)t->tex.data + s_vfyOff; /* (a partial copy: its levels) */
		uint32_t first = s_vfyBytes, diff = 0;
		for (uint32_t i = 0; i < s_vfyBytes; i++)
			if (a[i] != s_vfyBuf[i]) {
				if (first == s_vfyBytes) first = i;
				diff++;
			}
		if (!diff) {
			s_vfyOk++;
		} else {
			s_vfyBad++;
			if (s_vfyLog++ < 40)
				fprintf(stderr,
				        "[vram] copy differs: %ux%u fmt %d levels %d skip %d%s, %lu bytes, %lu differ from offset %lu | vram %p "
				        "fcram %p, copied frame %lu, now %lu\n",
				        t->tex.width, t->tex.height, t->fmt, t->tex.maxLevel + 1, t->vskipNow, t->level0Only ? " level0" : "", (unsigned long)s_vfyBytes,
				        (unsigned long)diff, (unsigned long)first, t->vram, t->tex.data, (unsigned long)t->vcopyFrame,
				        (unsigned long)s_frameNo);
		}
		if ((s_vfyOk + s_vfyBad) % 100 == 0)
			fprintf(stderr, "[vram] self-check: %lu copies match, %lu differ\n", (unsigned long)s_vfyOk,
			        (unsigned long)s_vfyBad);
		return;
	}
	if (!s_nvlist || !ovl_queue_room()) return;
	for (int n = 0; n < s_nvlist; n++) {
		PicaTex* t = s_vlist[(s_vfyNext + n) % s_nvlist];
		if (!t->vready || t->v8 || t->vbytes > VFY_BYTES || s_frameNo - t->vcopyFrame <= 2) continue;
		s_vfyNext = (s_vfyNext + n + 1) % s_nvlist;
		GX_TextureCopy((u32*)t->vram, 0, (u32*)s_vfyBuf, 0, t->vbytes, 8);
		s_vfyTex = t;
		s_vfyFrame = s_frameNo;
		s_vfyBytes = t->vbytes;
		s_vfyOff = t->voff;
		return;
	}
}

/* The CPU's caches and what the GPU reads or writes (pica_set_cache_way): 0, the kernel calls GSP
 * makes for GSPGPU_FlushDataCache and GSPGPU_InvalidateDataCache, made on this thread instead; 1,
 * through GSP, as citro3d does; 2, as 0 with the whole heap only written back at each frame's end
 * (svcStoreProcessDataCache), not also dropped from the caches. On the New 3DS GSP did the frame's
 * whole-heap flush (2-3 ms) and the goop map's invalidate (2 ms) on core 1, and the GPU took ~2 ms
 * longer over a frame while either ran (log-reverts, 2026-10-23). A failed kernel call goes
 * through GSP. */
static int s_cacheWay;
static uint32_t s_cacheFails;
void pica_set_cache_way(int way) { s_cacheWay = way; }
int pica_cache_way(void) { return s_cacheWay; }
static int cache_kernel(Result r)
{
	if (R_SUCCEEDED(r)) return 1;
	if (!s_cacheFails++) fprintf(stderr, "[pica] a cache call failed (%08lx): through GSP\n", (unsigned long)r);
	return 0;
}
static void cache_flush(const void* p, uint32_t n)
{
	if (s_cacheWay == 1 || !cache_kernel(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)(uintptr_t)p, n)))
		GSPGPU_FlushDataCache(p, n);
}
static void cache_invalidate(const void* p, uint32_t n)
{
	if (s_cacheWay == 1 || !cache_kernel(svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)(uintptr_t)p, n)))
		GSPGPU_InvalidateDataCache(p, n);
}
static void heap_writeback(void)
{
	extern u32 __ctru_linear_heap, __ctru_linear_heap_size;
	if (s_cacheWay == 2 && cache_kernel(svcStoreProcessDataCache(CUR_PROCESS_HANDLE, __ctru_linear_heap, __ctru_linear_heap_size)))
		return;
	cache_flush((void*)__ctru_linear_heap, __ctru_linear_heap_size);
}

static void tex_flush(PicaTex* t)
{
	s_texGen++; /* bound textures are bound again (apply_state): the bind empties the texture cache */
	cache_flush(t->tex.data, t->bytes);
	if (t->vram && !t->noVram) vram_copy(t);
}

static PicaTex* tex_create(uint32_t w, uint32_t h, GPU_TEXCOLOR fmt, uint32_t bpp)
{
	if (!pica_init()) return NULL;
	PicaTex* t = (PicaTex*)calloc(1, sizeof *t);
	if (!t) return NULL;
	const bool ok = tex_init(&t->tex, w, h, 0, fmt);
	if (!ok) {
		free(t);
		return NULL;
	}
	(void)bpp;
	t->bytes = t->tex.size;
	tex_count(t, 1);
	return t;
}

PicaTex* pica_tex_create(uint32_t w, uint32_t h) { return tex_create(w, h, GPU_RGBA8, 4); }
PicaTex* pica_tex_create_fmt(uint32_t w, uint32_t h, int fmt)
{
	static const GPU_TEXCOLOR kGpu[] = {GPU_RGBA8, GPU_RGB565, GPU_RGBA5551, GPU_RGBA4, GPU_LA8, GPU_L8, GPU_ETC1, GPU_ETC1A4, GPU_RGB8, GPU_LA4, GPU_L4, GPU_L8, GPU_L4};
	static const uint8_t kBpp[] = {4, 2, 2, 2, 2, 1, 0, 1, 3, 1, 0, 1, 0};
	if (fmt < 0 || fmt > PICA_TF_I4) fmt = PICA_TF_RGBA8;
	PicaTex* t = tex_create(w, h, kGpu[fmt], kBpp[fmt]);
	if (t) t->fmt = fmt;
	return t;
}
int pica_tex_format(const PicaTex* t) { return t ? t->fmt : PICA_TF_RGBA8; }
void pica_tex_set_uv_scale(PicaTex* t, float us, float ut)
{
	if (t) t->us = us, t->ut = ut;
}
int pica_tex_uv_scale(const PicaTex* t, float* us, float* ut)
{
	if (!t || t->us == 0.f) return 0;
	*us = t->us, *ut = t->ut;
	return 1;
}
static inline int alpha_in_red(const PicaTex* t) { return t && (t->fmt == PICA_TF_I8 || t->fmt == PICA_TF_I4); }
void* pica_tex_data(PicaTex* t) { return t ? t->tex.data : NULL; }
void pica_tex_no_vram(PicaTex* t)
{
	if (t) t->noVram = 1;
}
void pica_tex_written(PicaTex* t)
{
	if (t) tex_flush(t);
}

/* The PICA stores textures in 8x8 tiles, texels in Morton (Z) order inside a tile, tile rows
 * in memory order from t = 0, and samples t = 0 at the image's bottom: the image is stored
 * bottom row first, so the back end's v = 0 (top row) lands where it samples. */
static inline uint32_t morton8(uint32_t x, uint32_t y)
{
	return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}

static void tex_swizzle(uint32_t* dst, uint32_t w, uint32_t h, const uint8_t* rgba)
{
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t* row = rgba + (size_t)(h - 1 - y) * w * 4;
		uint32_t tileRow = (y >> 3) * (w >> 3) * 64;
		for (uint32_t x = 0; x < w; x++) {
			const uint8_t* p = row + x * 4;
			/* GPU_RGBA8 texel: 0xRRGGBBAA as a little-endian word */
			dst[tileRow + (x >> 3) * 64 + morton8(x & 7, y & 7)] =
			    ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
		}
	}
}

/* tex_swizzle for the 16-, 8- and 4-bit formats: the same tiling, each texel packed from RGBA8. */
static void tex_swizzle_small(void* dst, uint32_t w, uint32_t h, const uint8_t* rgba, int fmt)
{
	uint16_t* d16 = (uint16_t*)dst;
	uint8_t* d8 = (uint8_t*)dst;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t* row = rgba + (size_t)(h - 1 - y) * w * 4;
		const uint32_t tileRow = (y >> 3) * (w >> 3) * 64;
		for (uint32_t x = 0; x < w; x++) {
			const uint8_t* p = row + x * 4;
			const uint32_t i = tileRow + (x >> 3) * 64 + morton8(x & 7, y & 7);
			switch (fmt) {
			case PICA_TF_RGB565: d16[i] = (uint16_t)((p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3); break;
			case PICA_TF_RGBA5551:
				d16[i] = (uint16_t)((p[0] >> 3) << 11 | (p[1] >> 3) << 6 | (p[2] >> 3) << 1 | p[3] >> 7);
				break;
			case PICA_TF_RGBA4: d16[i] = (uint16_t)((p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4); break;
			case PICA_TF_LA8: d16[i] = (uint16_t)(p[0] << 8 | p[3]); break;
			case PICA_TF_LA4: d8[i] = (uint8_t)((p[0] & 0xF0) | p[3] >> 4); break;
			case PICA_TF_L4: /* two texels a byte, the first in the low half */
			case PICA_TF_I4:
				d8[i >> 1] = (uint8_t)(i & 1 ? (d8[i >> 1] & 0x0F) | (p[0] & 0xF0) : (d8[i >> 1] & 0xF0) | p[0] >> 4);
				break;
			case PICA_TF_RGB8: /* bytes blue, green, red */
				d8[3 * i] = p[2];
				d8[3 * i + 1] = p[1];
				d8[3 * i + 2] = p[0];
				break;
			default: d8[i] = p[0]; break; /* L8, I8 */
			}
		}
	}
}

void pica_tex_upload(PicaTex* t, const uint8_t* rgba)
{
	if (!t) return;
	if (t->fmt == PICA_TF_RGBA8)
		tex_swizzle((uint32_t*)t->tex.data, t->tex.width, t->tex.height, rgba);
	else
		tex_swizzle_small(t->tex.data, t->tex.width, t->tex.height, rgba, t->fmt);
	tex_flush(t);
}

PicaTex* pica_tex_create_mip(uint32_t w, uint32_t h, int levels, float lodBias, int fmt)
{
	static const GPU_TEXCOLOR kGpu[] = {GPU_RGBA8, GPU_RGB565, GPU_RGBA5551, GPU_RGBA4, GPU_LA8, GPU_L8, GPU_ETC1, GPU_ETC1A4, GPU_RGB8, GPU_LA4, GPU_L4, GPU_L8, GPU_L4};
	if (!pica_init() || levels < 1) return NULL;
	if (fmt < 0 || fmt > PICA_TF_I4) fmt = PICA_TF_RGBA8;
	PicaTex* t = (PicaTex*)calloc(1, sizeof *t);
	if (!t) return NULL;
	const bool ok = tex_init(&t->tex, w, h, levels - 1, kGpu[fmt]);
	if (!ok) {
		free(t);
		return NULL;
	}
	t->fmt = fmt;
	C3D_TexSetFilterMipmap(&t->tex, GPU_LINEAR);
	C3D_TexSetLodBias(&t->tex, lodBias);
	t->bytes = C3D_TexCalcTotalSize(t->tex.size, levels - 1);
	tex_count(t, 1);
	return t;
}

void pica_tex_upload_level(PicaTex* t, int level, const uint8_t* rgba)
{
	if (!t || level > t->tex.maxLevel) return;
	void* dst = C3D_Tex2DGetImagePtr(&t->tex, level, NULL);
	if (t->fmt == PICA_TF_RGBA8)
		tex_swizzle((uint32_t*)dst, t->tex.width >> level, t->tex.height >> level, rgba);
	else
		tex_swizzle_small(dst, t->tex.width >> level, t->tex.height >> level, rgba, t->fmt);
	if (level == t->tex.maxLevel) tex_flush(t);
}

/* Texels already in t's layout (an ETC1 or ETC1A4 encode of the level) copied into one level. */
void pica_tex_upload_level_raw(PicaTex* t, int level, const void* data)
{
	if (!t || level > t->tex.maxLevel) return;
	uint32_t size = 0;
	void* dst = C3D_Tex2DGetImagePtr(&t->tex, level, &size);
	memcpy(dst, data, size);
	if (level == t->tex.maxLevel) tex_flush(t);
}

/* One level's texels as t holds them (its own layout), and their size: the pack's check (#169). */
const void* pica_tex_level_data(PicaTex* t, int level, uint32_t* size)
{
	*size = 0;
	if (!t || !t->tex.data || level > t->tex.maxLevel) return NULL;
	return C3D_Tex2DGetImagePtr(&t->tex, level, size);
}

/* etc1_textures: the encodes the GX back end's worker made, counted for [perf] and the
 * log's worst ones. */
static uint32_t s_etcEncodes;
static uint64_t s_etcTicks, s_etcErr, s_etcTexels;
void pica_etc1_note(uint32_t w, uint32_t h, int alpha, uint64_t err, uint64_t ticks)
{
	s_etcTicks += ticks;
	s_etcEncodes++;
	s_etcErr += err;
	s_etcTexels += (uint64_t)w * h;
	/* the worst ones, for the log: under 32 dB (mean squared error over 3 channels above ~41) */
	const double mse = (double)err / (3.0 * w * h);
	if (mse > 41.0) {
		static int s_said;
		if (s_said++ < 40)
			fprintf(stderr, "[pica] ETC1%s %lux%lu texture at %.1f dB\n", alpha ? "A4" : "", (unsigned long)w, (unsigned long)h,
			        10.0 * log10(255.0 * 255.0 / mse));
	}
}
void pica_etc1_stats(uint32_t* encodes, float* ms, float* db)
{
	*db = s_etcTexels && s_etcErr ? (float)(10.0 * log10(255.0 * 255.0 * 3.0 * (double)s_etcTexels / (double)s_etcErr)) : 0.f;
	*encodes = s_etcEncodes;
	*ms = (float)((double)s_etcTicks * 1000.0 / SYSCLOCK_ARM11);
}

/* The GX back end's worker (its ETC1 encodes): on core 2 at the lowest priority, in the time the
 * render thread and the audio leave there. */
static LightEvent s_workEvent;
int pica_worker_start(void (*fn)(void*))
{
	LightEvent_Init(&s_workEvent, RESET_ONESHOT);
	return threadCreate(fn, NULL, 32u << 10, 0x3F, 2, true) != NULL;
}
void pica_worker_signal(void) { LightEvent_Signal(&s_workEvent); }
void pica_worker_wait(void)
{
	if (sms3ds_ending) sms3ds_park();
	sms3ds_wait_resumed();
	LightEvent_WaitTimeout(&s_workEvent, 100000000LL);
	if (sms3ds_ending) sms3ds_park();
}

void pica_tex_free(PicaTex* t)
{
	if (!t) return;
	t->dead = 1;
	if (s_ndead[0] == s_capDead[0]) {
		const int cap = s_capDead[0] ? s_capDead[0] * 2 : 256;
		PicaTex** grown = (PicaTex**)realloc(s_dead[0], sizeof(PicaTex*) * (size_t)cap);
		if (!grown) { /* (no memory: leak it rather than free a texture the GPU may read) */
			fprintf(stderr, "[pica] a freed texture kept: no memory to list it\n");
			return;
		}
		s_dead[0] = grown, s_capDead[0] = cap;
	}
	s_dead[0][s_ndead[0]++] = t;
}

uint32_t pica_tex_bytes(const PicaTex* t) { return t ? t->bytes : 0; }
void pica_tex_set_vram_skip(PicaTex* t, int skip)
{
	if (!t || skip < 0 || skip > t->tex.maxLevel) return;
	t->vskip = (uint8_t)skip;
	if (!t->vram) t->vtryFrame = 0; /* (it may fit now) */
}
void pica_tex_level0_only(PicaTex* t)
{
	if (t) t->level0Only = 1;
}

/* Draw trace check: level 0 of t against what an upload of rgba (RGBA8, the texture's size), or
 * of raw (already in t's layout), would have written, as the GPU reads it (the CPU's cache lines
 * of it dropped first; uploads write them back). Returns how many bytes differ (*first: the
 * first's offset); *bytes: level 0's size. */
uint32_t pica_tex_check(PicaTex* t, const uint8_t* rgba, const void* raw, uint32_t* bytes, uint32_t* first)
{
	*bytes = 0;
	*first = 0;
	if (!t || !t->tex.data || t->rt) return 0;
	const uint32_t w = t->tex.width, h = t->tex.height;
	const uint32_t n = t->tex.size; /* level 0 */
	static uint8_t* s_exp;
	static uint32_t s_expBytes;
	if (s_expBytes < n) {
		free(s_exp);
		s_exp = (uint8_t*)malloc(n);
		s_expBytes = s_exp ? n : 0;
		if (!s_exp) return 0;
	}
	if (raw)
		memcpy(s_exp, raw, n);
	else if (t->fmt == PICA_TF_RGBA8)
		tex_swizzle((uint32_t*)s_exp, w, h, rgba);
	else
		tex_swizzle_small(s_exp, w, h, rgba, t->fmt);
	cache_invalidate(t->tex.data, n);
	const uint8_t* a = (const uint8_t*)t->tex.data;
	uint32_t diff = 0;
	for (uint32_t i = 0; i < n; i++)
		if (a[i] != s_exp[i]) {
			if (!diff) *first = i;
			diff++;
		}
	*bytes = n;
	return diff;
}
uint32_t pica_tex_phys(const PicaTex* t, int vram)
{
	if (!t) return 0;
	const void* p = vram ? t->vram : t->tex.data;
	return p ? osConvertVirtToPhys(p) : 0;
}
/* 1: draws bind its VRAM copy; 2: it is kept in FCRAM for good (rewritten often); 0: in FCRAM. */
int pica_tex_where(const PicaTex* t)
{
	if (!t) return 0;
	if (t->noVram) return 2;
	return t->vram && t->vready ? 1 : 0;
}

/* ---- vertex modes ---------------------------------------------------------------------- */
static void set_cpu_proj(const C3D_Mtx* m)
{
	s_cpuProj = m;
	s_fIsCpu = 0;
}

/* CPU mode: PicaVtx vertices (v0 position, v1-v3 texture coordinates, v4 colour). */
static void cpu_mode(void)
{
	if (s_mode != MODE_CPU) {
		C3D_AttrInfo* ai = C3D_GetAttrInfo();
		AttrInfo_Init(ai);
		AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 4);          /* v0: position (EFB pixels, homogeneous) */
		AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);          /* v1-v3: texture coordinates 0-2 */
		AttrInfo_AddLoader(ai, 2, GPU_FLOAT, 2);
		AttrInfo_AddLoader(ai, 3, GPU_FLOAT, 2);
		AttrInfo_AddLoader(ai, 4, GPU_UNSIGNED_BYTE, 4);  /* v4: colour 0..255 */
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bCpu, true);
		s_mode = MODE_CPU;
		s_gxLayoutValid = 0;
	}
	if (!s_fIsCpu && s_cpuProj) {
		C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uF, s_cpuProj);
		s_fIsCpu = 1;
		s_uSentValid = 0; /* F is no longer what the last GX draw sent (gx_setup) */
	}
}

extern uint64_t GX3DS_OursTicks; /* gx3ds_backend.cpp: all timed renderer work */
static uint64_t s_waitTicks;      /* C3D_FrameBegin waits (pica_wait_ticks) */
uint64_t pica_wait_ticks(void) { return s_waitTicks; }
static double s_gpuMsSum;          /* citro3d's GPU time of each finished frame (pica_gpu_ms_sum) */
double pica_gpu_ms_sum(void) { return s_gpuMsSum; }
/* The frame's end split up (pica_end_ticks): each mark adds the ticks since the last one to its
 * part. Only frames ended by pica_present are timed (s_endTimed). */
static uint64_t s_endTicks[PICA_END_COUNT], s_endT;
static int s_endTimed;
static void end_mark(int part)
{
	if (!s_endTimed) return;
	const u64 t = svcGetSystemTick();
	s_endTicks[part] += t - s_endT;
	s_endT = t;
}
void pica_end_ticks(uint64_t out[PICA_END_COUNT]) { memcpy(out, s_endTicks, sizeof s_endTicks); }

/* GPU test (pica_cycle_gpu_test, the profiler): 1 scissors every game draw to 8x8 pixels, so the
 * GPU still transforms every vertex but shades almost no pixels; 2 (GX-mode draws) puts every
 * vertex at one point, so they are still fetched and shaded but nothing is clipped, set up or
 * drawn; 3 sends every GX-mode draw's setup but not the draw. The steps between their GPU times
 * are pixels, clipping and triangle setup, vertex work, and what is left (state, copies).
 * 5 is 1 with the GX-mode shader's work beyond the position left out (no lighting, no texture
 * coordinates), 6 is 5 with only the position (and matrix index) fetched: what lighter shaders and
 * fewer attributes would save. 7 binds one small texture in place of every texture without a VRAM
 * copy, 8 in place of every texture: what textures in main memory, and textures at all, cost.
 * 9 changes nothing drawn: like every test it only leaves out the copies' readbacks (the
 * profiler's game-thread step, while the GX writes are muted and the copies hold nothing real).
 * 10-15 are 3 with more of what the GPU still does left out, for the parts of that: 10 the
 * CPU-path draws, 11 the EFB copies' passes, 12 the copies' clears of their rectangles, 13 the
 * EFB's fill at each frame's start, 14 the GX-mode draws' setup too, 15 all of these (presenting
 * and the screen transfer left). 16-18 split what 15 leaves (#210): 16 is 15 without the present
 * pass (the EFB's quad drawn on the top screen), 17 without the screens' transfers (the screens keep
 * their last picture), 18 without both. */
static int s_gpuTest;
enum { SKIP_CPU = 1, SKIP_COPY = 2, SKIP_RECT = 4, SKIP_FILL = 8, SKIP_SETUP = 16, SKIP_PRESENT = 32, SKIP_XFER = 64 };
/* GX-mode draws left out (tests 3, 10-18) */
static inline int test_no_draws(void) { return s_gpuTest == 3 || (s_gpuTest >= 10 && s_gpuTest <= 18); }
/* Whether tests 10-18 leave out this part (SKIP_*) */
static inline int test_skips(int part)
{
	static const uint8_t kSkips[9] = {SKIP_CPU, SKIP_COPY, SKIP_RECT, SKIP_FILL, SKIP_SETUP, 31, 31 | SKIP_PRESENT,
	                                  31 | SKIP_XFER, 31 | SKIP_PRESENT | SKIP_XFER};
	return s_gpuTest >= 10 && s_gpuTest <= 18 && (kSkips[s_gpuTest - 10] & part);
}
/* What the GPU does besides the GX-mode draws, for [perf] (pica_fixed_stats): CPU-path draws, EFB
 * copies and the pixels drawn into them, copies' rectangle clears and their pixels (in the EFB
 * texture's), EFB fills, render-target switches. */
enum { FX_CPU, FX_COPY, FX_COPY_PX, FX_RECT, FX_RECT_PX, FX_FILL, FX_TARGET, FX_COUNT };
static uint32_t s_fx[FX_COUNT];
void pica_fixed_stats(uint32_t out[FX_COUNT]) { memcpy(out, s_fx, sizeof s_fx); }
static C3D_Tex s_smallTex; /* tests 7 and 8: 8x8 white */
static int s_smallTexReady;
int pica_cycle_gpu_test(void)
{
	s_gpuTest = (s_gpuTest + 1) % 2;
	s_last_valid = 0;
	return s_gpuTest;
}
int pica_gpu_test(void) { return s_gpuTest; }
/* Set from the moment a test starts until the render thread ends a frame with none on (frame_end):
 * the frames that may hold test draws. Their copies of maps the game draws back (the goop) are
 * left out (gx3ds_backend.cpp), so the map in VRAM is as before the test: the goop map is drawn
 * from it each frame, and a copy of a frame whose goop draws were cut would empty it. */
static volatile int s_testSeen;
int pica_gpu_test_seen(void) { return s_testSeen; }
void pica_set_gpu_test(int mode)
{
	if (mode) s_testSeen = 1;
	s_gpuTest = mode;
	s_last_valid = 0;    /* the scissor, the textures: set again */
	s_gxLayoutValid = 0; /* test 6 changes the attributes */
	if ((mode == 7 || mode == 8) && !s_smallTexReady && C3D_TexInit(&s_smallTex, 8, 8, GPU_RGBA8)) {
		memset(s_smallTex.data, 0xFF, s_smallTex.size);
		GSPGPU_FlushDataCache(s_smallTex.data, s_smallTex.size);
		C3D_TexSetFilter(&s_smallTex, GPU_LINEAR, GPU_LINEAR);
		C3D_TexSetWrap(&s_smallTex, GPU_REPEAT, GPU_REPEAT);
		s_smallTexReady = 1;
	}
}
/* One object's draws cut to 8x8 pixels (the profiler's per-object part). */
static int s_drawCut;
void pica_set_draw_cut(int cut)
{
	if (cut != s_drawCut) s_last_valid = 0;
	s_drawCut = cut;
}

/* Where the game thread is in the renderer, for the main thread's hang report (pica_where). */
static const char* volatile s_where = "not started";
static volatile uint32_t s_frameDraws;
const char* pica_where(void) { return s_where; }
static int s_check;                         /* pica_set_gpu_check */
static uint32_t s_checkDraws, s_checkFrames;
static void s_checkFramesInc(void)
{
	if (!s_check) return;
	if (++s_checkFrames % 30 == 0)
		fprintf(stderr, "[gpucheck] %lu frames, %lu draws checked, none hung\n", (unsigned long)s_checkFrames,
		        (unsigned long)s_checkDraws);
}
uint32_t pica_frame_draws(void) { return s_frameDraws; }

/* Overlapped frames (pica_set_overlap). citro3d's C3D_FrameBegin waits for the GPU to finish the
 * previous frame before the CPU may build the next, so CPU and GPU took turns (each about 50-60
 * ms a frame in Delfino Plaza). Instead, two command buffers and two GX queues alternate: frame
 * N is built into one while the GPU runs frame N-1 from the other, and the wait for N-1 moves to
 * the end of frame N, just before N is queued. Each queue is filled while stopped and run whole,
 * once the other has finished, as citro3d does; nothing is added to a running queue (the
 * mid-frame parts above did that, and GSP then lost completions). libctru's queue code (2.x):
 * one queue runs at a time, gxCmdQueueWait waits for whichever runs, gxCmdQueueAdd on a queue
 * that is not running only stores the command. citro3d's frame calls are replaced here: its
 * C3D_FrameBegin would wait, and C3D_FrameDrawOn/C3D_FrameSplit need its own in-frame flag. */
bool C3Di_SplitFrame(u32** pBuf, u32* pSize); /* citro3d internal (base.c), exported */
#define OVL_ENTRIES 96
#define OVL_COPY_LIMIT 64 /* entries texture copies may fill; the rest for the frame's own */
static int s_ovlWanted;           /* pica_set_overlap */
static int s_ovl;                 /* frames are overlapped from the next frame start on */
static gxCmdQueue_s s_ovq[2];
static gxCmdEntry_s s_ovEntries[2][OVL_ENTRIES];
static u32* s_ovCmd[2];
static u32 s_ovCmdWords;
static int s_ovb;                         /* queue and command buffer of the frame being built */
static gxCmdQueue_s* s_ovRunning;         /* queued last; the GPU may still be running it */
static volatile int s_ovSwap[2];          /* the queue ends with a transfer to the top screen */
static volatile int s_ovSwapBot[2];       /* ... and one to the bottom screen (the HUD there) */
static volatile u64 s_ovRunT0, s_ovDoneT; /* when the last queue started and finished */
static u32* s_c3dCmdBuf;                  /* citro3d's command buffer (seen at its frame starts) */
static u32 s_c3dCmdWords;
void pica_set_overlap(int on) { s_ovlWanted = on; }
/* The whole linear heap written back at each frame's end, as C3D_FrameEnd does (pica_set_heap_flush;
 * settings.txt heap_flush). The vertex and index rings, resident vertices, textures and command
 * lists are also flushed by their own ranges, but something the GPU reads still needs the whole
 * heap: with it left out from launch, the GPU stopped completing work at the first scene change
 * (the Nintendo logo to the intro movie), every frame then waiting 500 ms. Left out only while
 * standing in Delfino Plaza it saved the game thread 0.6 ms and the frame 1.1 (the profiler's
 * game-thread steps). On by default until what else needs it is found. */
static int s_heapFlush = 1;
void pica_set_heap_flush(int on) { s_heapFlush = on; }
int pica_heap_flush(void) { return s_heapFlush; }
int pica_overlap(void) { return s_ovl; }

static void ovl_done(gxCmdQueue_s* q)
{
	/* GSP interrupt (libctru's queue callback): the frame is drawn and on its way to the screen. */
	s_ovDoneT = svcGetSystemTick();
	const int i = q == &s_ovq[1];
	if (s_ovSwap[i]) {
		const int stereo = s_ovSwap[i] == 2; /* (a right-eye picture went too: stereo) */
		s_ovSwap[i] = 0;
		if (s_scrOn) {
			const int b = s_scrNext[i];
			const u32 mode = (s_scr16 ? GSP_RGB565_OES : GSP_BGR8_OES) | (gfxIs3D() ? 0x20 : 0x40) | 0x300;
			s_scrSet ^= 1;
			gspPresentBuffer(GFX_TOP, s_scrSet, s_scrBuf[b == 2 ? 0 : b], s_scrBuf[b == 2 ? 1 : b], 240 * SCR_BPP, mode);
			s_scrShown = b;
		} else {
			gfxScreenSwapBuffers(GFX_TOP, stereo);
		}
	}
	if (s_ovSwapBot[i] && s_oneCopy) { /* (as libctru presents the bottom screen: the format | 0x300) */
		s_ovSwapBot[i] = 0;
		const int b = s_botNext[i];
		s_botSet ^= 1;
		gspPresentBuffer(GFX_BOTTOM, s_botSet, s_scrBuf[b] + ONE_TOP_BYTES, s_scrBuf[b] + ONE_TOP_BYTES, 240 * SCR_BPP, (s_scr16 ? GSP_RGB565_OES : GSP_BGR8_OES) | 0x300);
		s_botBuf = b;
	} else if (s_ovSwapBot[i]) {
		s_ovSwapBot[i] = 0;
		gfxScreenSwapBuffers(GFX_BOTTOM, false);
	}
}

/* Switches over from citro3d's own frames, between two frames (the GPU self-test runs on those). */
static int ovl_start(void)
{
	if (!s_queue || !s_c3dCmdBuf) return 0;
	s_ovCmd[0] = s_c3dCmdBuf;
	s_ovCmdWords = s_c3dCmdWords;
	LIN_LOCK();
	s_ovCmd[1] = (u32*)linearAlloc(s_ovCmdWords * 4u);
	LIN_UNLOCK();
	if (!s_ovCmd[1]) {
		fprintf(stderr, "[pica] no linear memory for a second command buffer: frames not overlapped\n");
		s_ovlWanted = 0;
		return 0;
	}
	gxCmdQueueWait(s_queue, -1); /* citro3d's last frame */
	gxCmdQueueStop(s_queue);
	gxCmdQueueClear(s_queue);
	for (int i = 0; i < 2; i++) {
		memset(&s_ovq[i], 0, sizeof s_ovq[i]);
		s_ovq[i].entries = s_ovEntries[i];
		s_ovq[i].maxEntries = OVL_ENTRIES;
		gxCmdQueueSetCallback(&s_ovq[i], ovl_done, NULL);
	}
	s_ovb = 0;
	s_ovRunning = NULL;
	s_ovl = 1;
	fprintf(stderr, "[pica] frames overlapped: the CPU builds the next frame while the GPU draws (%lu KB command "
	        "buffers x2)\n", (unsigned long)(s_ovCmdWords >> 8));
	return 1;
}

/* A missing GPU completion (the watchdogs below), the first few times: the stuck queue's commands
 * and the GPU's registers read back through GSP, to tell which engine stopped and on what. */
static void hang_report(const gxCmdQueue_s* q)
{
	static int n;
	if (n++ >= 3) return;
	fprintf(stderr, "[hang] frame %lu, report %d\n", (unsigned long)s_frameNo, n);
	if (q)
		for (int i = 0; i < q->numEntries; i++) {
			const u32* d = q->entries[i].data;
			static const char* const kType[] = {"DMA", "command list", "memory fill", "display transfer", "texture copy",
			                                    "flush caches"};
			const unsigned ty = d[0] & 0xFF;
			fprintf(stderr, "[hang]   %d %s (%s): %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", i,
			        ty < 6 ? kType[ty] : "?", i < q->lastEntry ? "done" : i < q->curEntry ? "sent" : "queued",
			        (unsigned long)d[1], (unsigned long)d[2], (unsigned long)d[3], (unsigned long)d[4], (unsigned long)d[5],
			        (unsigned long)d[6], (unsigned long)d[7]);
		}
	/* (offsets from 0x1EF00000; GSP takes them from 0x1EB00000, at most 0x80 bytes a read) */
	static const struct { uint32_t off, bytes; const char* what; } kRegs[] = {
	    {0x0000, 0x80, "fills, busy"}, {0x0C00, 0x40, "transfer engine"}, {0x18E0, 0x20, "command list"},
	    {0x1000 + 4 * 0x80, 0x80, "texture units (regs 0x80-0x9f)"}, {0x1000 + 4 * 0x200, 0x80, "vertex buffers (0x200-0x21f)"},
	    {0x1000 + 4 * 0x110, 0x40, "framebuffer (0x110-0x11f)"}};
	for (unsigned k = 0; k < sizeof kRegs / sizeof kRegs[0]; k++) {
		u32 r[32];
		memset(r, 0, sizeof r);
		const Result res = GSPGPU_ReadHWRegs(0x400000 + kRegs[k].off, r, (u8)kRegs[k].bytes);
		fprintf(stderr, "[hang]   %s (+%04lx, %s):", kRegs[k].what, (unsigned long)kRegs[k].off, R_SUCCEEDED(res) ? "read" : "failed");
		for (uint32_t i = 0; i < kRegs[k].bytes / 4; i++) fprintf(stderr, "%s%08lx", i % 8 ? " " : "\n[hang]     ", (unsigned long)r[i]);
		fprintf(stderr, "\n");
	}
	fflush(stderr);
}

/* Waits for the queue the GPU runs, with the watchdog of frame_begin_ex. */
static void ovl_wait_running(void)
{
	if (!s_ovRunning) return;
	PICA_RZONE_SAVE();
	PICA_RZONE(RZ_GPU_WAIT);
	const u64 w0 = svcGetSystemTick();
	u64 since = w0;
	while (!gxCmdQueueWait(s_ovRunning, 0)) {
		park_if_stopping();
		svcSleepThread(200000); /* 0.2 ms */
		if (svcGetSystemTick() - since > SYSCLOCK_ARM11 / 2) {
			fprintf(stderr, "[pica] GPU completion missing for 500 ms (%s): supplied it\n", pica_queue_state());
			hang_report(s_ovRunning);
			gxCmdQueueInterrupt(GSPGPU_EVENT_P3D);
			s_lostCompletions++;
			since = svcGetSystemTick();
		}
	}
	const u64 w = svcGetSystemTick() - w0;
	PICA_RZONE_RESTORE();
	s_waitTicks += w;
	GX3DS_OursTicks += w;
	gxCmdQueueStop(s_ovRunning);
	if (s_ovDoneT > s_ovRunT0) s_gpuMsSum += (double)(s_ovDoneT - s_ovRunT0) / (SYSCLOCK_ARM11 / 1000.0);
	s_ovRunning = NULL;
}

static void ovl_frame_begin(void)
{
	/* This frame's queue last ran two frames ago, and the last frame's end waited for it. */
	gxCmdQueue_s* q = &s_ovq[s_ovb];
	gxCmdQueueClear(q);
	GX_BindQueue(q);
	GPUCMD_SetBuffer(s_ovCmd[s_ovb], s_ovCmdWords, 0);
}
static int ovl_queue_room(void) { return s_ovq[s_ovb].numEntries < OVL_COPY_LIMIT; }

static void readback_arrived(void);
static void readback_finish(void);
/* A screenshot (main.cpp: autorun.txt shots): the EFB as the GPU finished the last frame, saved as
 * sdmc:/sms/shot-<id>.ppm, its 512x256 texels (the texture's first row is the picture's top; 8x8
 * tiles, Morton order inside each). Taken at the next frame's end,
 * once that frame's queue has finished and before the next one (with its clear) runs. */
static volatile int s_shotQ[64];  /* asked for (main thread), saved one a frame (render thread) */
static volatile unsigned s_shotIn, s_shotOut;
void pica_request_shot(int id)
{
	if (s_shotIn - s_shotOut < 64) {
		s_shotQ[s_shotIn % 64] = id;
		__dmb();
		s_shotIn++;
	}
}
static void shot_save(int id)
{
	const C3D_Tex* t = &s_efbTex;
	/* The drawn part only (render_size): the first columns, and the rows ending at the texture's
	 * last row in memory (the EFB's bottom). */
	const int tw = t->width, w = s_efbW, h = s_efbH, col0 = EFB_TEX_H - s_efbH; /* (sideways) */
	char path[48];
	snprintf(path, sizeof path, "sdmc:/sms/shot-%d.ppm", id);
	FILE* f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6 %d %d 255\n", w, h);
	const uint8_t* src = (const uint8_t*)t->data;
	uint8_t* row = (uint8_t*)malloc((size_t)w * 3);
	for (int y = 0; row && y < h; y++) {
		const int c = col0 + y;
		for (int x = 0; x < w; x++) {
			const int r = EFB_TEX_W - 1 - x; /* (memory rows from the texture's top) */
			const int ix = c & 7, iy = r & 7;
			const int m = (ix & 1) | (iy & 1) << 1 | (ix & 2) << 1 | (iy & 2) << 2 | (ix & 4) << 2 | (iy & 4) << 3;
			const uint8_t* p = src + (((size_t)(r >> 3) * (tw >> 3) + (c >> 3)) * 64 + m) * 4; /* A B G R */
			row[x * 3] = p[3];
			row[x * 3 + 1] = p[2];
			row[x * 3 + 2] = p[1];
		}
		fwrite(row, 3, (size_t)w, f);
	}
	free(row);
	fclose(f);
	fprintf(stderr, "[pica] screenshot saved: %s\n", path);
	/* The presented top screen too (240 x 400, the screen's portrait layout): what is shown. */
	snprintf(path, sizeof path, "sdmc:/sms/shot-%d-top.ppm", id);
	const uint8_t* top = (const uint8_t*)s_top->frameBuf.colorBuf;
	if (!top || !(f = fopen(path, "wb"))) return;
	fprintf(f, "P6 240 400 255\n");
	uint8_t trow[240 * 3];
	for (int y = 0; y < 400; y++) {
		for (int x = 0; x < 240; x++) {
			const int ix = x & 7, iy = y & 7;
			const int m = (ix & 1) | (iy & 1) << 1 | (ix & 2) << 1 | (iy & 2) << 2 | (ix & 4) << 2 | (iy & 4) << 3;
			const size_t at = ((size_t)(y >> 3) * 30 + (x >> 3)) * 64 + m;
			if (s_scr16) { /* (RGB565, screen_bits = 16) */
				const uint16_t c = ((const uint16_t*)top)[at];
				trow[x * 3] = (uint8_t)((c >> 11) << 3), trow[x * 3 + 1] = (uint8_t)(((c >> 5) & 63) << 2);
				trow[x * 3 + 2] = (uint8_t)((c & 31) << 3);
				continue;
			}
			const uint8_t* p = top + at * 3; /* B G R */
			trow[x * 3] = p[2];
			trow[x * 3 + 1] = p[1];
			trow[x * 3 + 2] = p[0];
		}
		fwrite(trow, 3, 240, f);
	}
	fclose(f);
	/* The bottom screen's picture (the HUD there, pica_bottom_pass): 240 x 320 portrait, RGB565 (RGB8
	 * with screen_copy = one). */
	if (!s_bot || !s_botShown) return;
	snprintf(path, sizeof path, "sdmc:/sms/shot-%d-bottom.ppm", id);
	const uint16_t* bot = (const uint16_t*)s_bot->frameBuf.colorBuf;
	if (!bot || !(f = fopen(path, "wb"))) return;
	fprintf(f, "P6 240 320 255\n");
	for (int y = 0; y < 320; y++) {
		for (int x = 0; x < 240; x++) {
			const int ix = x & 7, iy = y & 7;
			const int m = (ix & 1) | (iy & 1) << 1 | (ix & 2) << 1 | (iy & 2) << 2 | (ix & 4) << 2 | (iy & 4) << 3;
			const size_t at = ((size_t)(y >> 3) * 30 + (x >> 3)) * 64 + m;
			if (s_oneCopy && !s_scr16) { /* (RGB8: blue, green, red in memory) */
				const uint8_t* p = (const uint8_t*)bot + at * 3;
				trow[x * 3] = p[2], trow[x * 3 + 1] = p[1], trow[x * 3 + 2] = p[0];
				continue;
			}
			const uint16_t c = bot[at];
			trow[x * 3] = (uint8_t)((c >> 11) * 255 / 31);
			trow[x * 3 + 1] = (uint8_t)(((c >> 5) & 63) * 255 / 63);
			trow[x * 3 + 2] = (uint8_t)((c & 31) * 255 / 31);
		}
		fwrite(trow, 3, 240, f);
	}
	fclose(f);
}
static void readback_queue(void);
/* Readbacks converted after the frame's queue starts (pica_set_readback_late; the profiler's revert
 * steps): first, the GPU waited for them, some 3 ms a frame on the New 3DS (invalidating the
 * 256 KB goop map's buffer 2.1, converting it 1.0) whenever it was the frame's limit. */
static int s_rbLate = 1;
void pica_set_readback_late(int on) { s_rbLate = on; }

static void ovl_frame_end(void)
{
	gxCmdQueue_s* q = &s_ovq[s_ovb];
	u32* buf;
	u32 size;
	if (C3Di_SplitFrame(&buf, &size)) GX_ProcessCommandList(buf, size * 4, GX_CMDLIST_FLUSH);
	GPUCMD_SetBuffer(NULL, 0, 0);
	end_mark(PICA_END_SUBMIT);
	if (s_heapFlush) heap_writeback(); /* as C3D_FrameEnd(0): the whole linear heap written back */
	end_mark(PICA_END_HEAP_FLUSH);
	s_where = "waiting for the GPU to finish the previous frame";
	ovl_wait_running();
	end_mark(PICA_END_WAIT);
	if (s_shotOut != s_shotIn) {
		__dmb();
		shot_save(s_shotQ[s_shotOut % 64]);
		s_shotOut++;
	}
	/* The previous frame's copies have arrived: converted into the game's memory once this frame's
	 * queue runs (s_rbLate), else first. */
	readback_arrived();
	if (!s_rbLate) readback_finish();
	end_mark(PICA_END_RB_CONVERT);
	readback_queue();  /* this frame's, fetched from VRAM after its draws */
	end_mark(PICA_END_RB_FETCH);
	/* The previous frame has swapped the screens: this transfer targets the new back buffer. */
	if (test_skips(SKIP_XFER)) { /* (GPU test 17, 18: the screens keep their last picture) */
		s_top->used = false;
		if (s_topR) s_topR->used = false;
		if (s_bot) s_bot->used = false;
	}
	if (s_top->used && s_scrOn && s_leftSent) { /* s_topShared: the left eye sent, s_top the right's */
		s_top->used = false;
		GX_DisplayTransfer((u32*)s_top->frameBuf.colorBuf, GX_BUFFER_DIM(240, 400), (u32*)s_scrBuf[1],
		                   GX_BUFFER_DIM(240, 400), DISPLAY_TRANSFER_FLAGS);
		s_ovSwap[s_ovb] = 2;
		s_scrNext[s_ovb] = 2;
	}
	s_leftSent = 0;
	/* (s_oneCopy) both pictures, into the buffer neither screen shows, in one transfer */
	/* (out of step, after a stereo frame: the bottom keeps its picture a frame, and the top's lands in the
	 * buffer the bottom shows, so the two show the same one from the next frame) */
	if (s_oneCopy && s_top->used && s_bot->used && s_scrShown != 2 && s_scrShown != s_botBuf) s_bot->used = false;
	if (s_oneCopy && s_top->used && s_bot->used && s_scrShown == s_botBuf) {
		const int b = s_scrShown == 0 ? 1 : 0;
		s_top->used = s_bot->used = false;
		GX_DisplayTransfer((u32*)s_top->frameBuf.colorBuf, GX_BUFFER_DIM(240, 720), (u32*)s_scrBuf[b],
		                   GX_BUFFER_DIM(240, 720), DISPLAY_TRANSFER_FLAGS);
		s_ovSwap[s_ovb] = 1, s_scrNext[s_ovb] = b;
		s_ovSwapBot[s_ovb] = 1, s_botNext[s_ovb] = b;
	}
	if (s_oneCopy && s_bot->used) { /* the bottom's alone: into its part of the buffer it does not show */
		const int b = s_botBuf == 0 ? 1 : 0;
		s_bot->used = false;
		GX_DisplayTransfer((u32*)s_bot->frameBuf.colorBuf, GX_BUFFER_DIM(240, 320), (u32*)(s_scrBuf[b] + ONE_TOP_BYTES),
		                   GX_BUFFER_DIM(240, 320), DISPLAY_TRANSFER_FLAGS);
		s_ovSwapBot[s_ovb] = 1, s_botNext[s_ovb] = b;
	}
	if (s_top->used && s_scrOn) { /* into our VRAM buffers: the one not shown; a stereo frame both */
		const int stereo = s_topR && s_topR->used;
		const int b = stereo ? 0 : s_scrShown == 0 ? 1 : 0;
		s_top->used = false;
		GX_DisplayTransfer((u32*)s_top->frameBuf.colorBuf, GX_BUFFER_DIM(240, 400), (u32*)s_scrBuf[b],
		                   GX_BUFFER_DIM(240, 400), DISPLAY_TRANSFER_FLAGS);
		s_ovSwap[s_ovb] = 1;
		s_scrNext[s_ovb] = b;
		if (stereo) {
			s_topR->used = false;
			GX_DisplayTransfer((u32*)s_topR->frameBuf.colorBuf, GX_BUFFER_DIM(240, 400), (u32*)s_scrBuf[1],
			                   GX_BUFFER_DIM(240, 400), DISPLAY_TRANSFER_FLAGS);
			s_ovSwap[s_ovb] = 2;
			s_scrNext[s_ovb] = 2;
		}
	}
	if (s_top->used) {
		s_top->used = false;
		C3D_FrameBufTransfer(&s_top->frameBuf, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
		s_ovSwap[s_ovb] = 1;
		if (s_topR && s_topR->used) { /* stereo: the right eye's picture too, swapped as a pair */
			s_topR->used = false;
			C3D_FrameBufTransfer(&s_topR->frameBuf, GFX_TOP, GFX_RIGHT, DISPLAY_TRANSFER_FLAGS);
			s_ovSwap[s_ovb] = 2;
		}
	}
	if (s_bot && s_bot->used) {
		s_bot->used = false;
		C3D_FrameBufTransfer(&s_bot->frameBuf, GFX_BOTTOM, GFX_LEFT, BOTTOM_TRANSFER_FLAGS);
		s_ovSwapBot[s_ovb] = 1;
	}
	s_ovRunT0 = svcGetSystemTick();
	gxCmdQueueRun(q);
	s_ovRunning = q;
	s_ovb ^= 1;
	end_mark(PICA_END_RUN);
	if (s_rbLate) {
		readback_finish();
		end_mark(PICA_END_RB_CONVERT);
	}
}

const char* pica_queue_state(void);

/* Linear memory for the GX back end's resident vertices (gx3ds_backend.cpp, display-list arena). */
void* pica_linear_alloc(uint32_t bytes)
{
	LIN_LOCK();
	void* p = linearAlloc(bytes);
	LIN_UNLOCK();
	return p;
}
void pica_linear_free_block(void* p)
{
	LIN_LOCK();
	linearFree(p);
	LIN_UNLOCK();
}
void pica_flush(const void* p, uint32_t bytes) { cache_flush(p, bytes); }
/* Waits until the GPU has finished every frame handed to it. */
void pica_gpu_idle(void)
{
	if (s_ovl) ovl_wait_running();
	else if (s_queue) gxCmdQueueWait(s_queue, -1);
}

/* C3D_FrameDrawOn, without citro3d's in-frame check in overlapped frames. */
static void draw_on(C3D_RenderTarget* t)
{
	s_texGen++; /* a texture drawn into is sampled with the texture cache emptied */
	s_fx[FX_TARGET]++;
	if (!s_ovl) {
		C3D_FrameDrawOn(t);
	} else {
		t->used = true;
		C3D_SetFrameBuf(&t->frameBuf);
		C3D_SetViewport(0, 0, t->frameBuf.width, t->frameBuf.height);
	}
	if (t == s_efb && (efb_vw() != EFB_TEX_W || efb_vh() != EFB_TEX_H)) /* (sideways) */
		C3D_SetViewport(EFB_TEX_H - efb_vh(), 0, efb_vh(), efb_vw());
	if (t == s_hudRT && t) C3D_SetViewport(0, 0, 240, 320); /* (the bottom screen's picture in its corner) */
	/* The other targets have no stencil (PicaState.stencil): nothing drawn there tests a mark. */
	if (t != s_efb) {
		C3D_StencilTest(false, GPU_ALWAYS, 0, 0xFF, 0);
		s_last_valid = 0;
	}
}

static void frame_end(void)
{
	if (s_ovl) ovl_frame_end();
	else C3D_FrameEnd(0);
	s_testSeen = s_gpuTest != 0;
}

/* flags: C3D_FRAME_NONBLOCK returns 0 instead of waiting while the GPU is busy. */
static int frame_begin_ex(u8 flags)
{
	/* No C3D_FRAME_SYNCDRAW: that waits for the 3DS's vblank, and this runs on the game thread
	 * while it holds the emulated CPU (sms-pc-port's OS scheduler). The game paces itself on
	 * its emulated VI retrace; blocking here as well left the retrace already due whenever the
	 * game waited for it, so the main thread never slept and lower-priority threads (stage
	 * setup, priority 17) were starved. citro3d still waits for the previous frame's GPU work. */
	if (s_suspendReq) suspend_pause();
	if (s_dead_due) { /* once per started frame, even when a non-blocking begin fails */
		release_dead();
		if (s_lendBackReq) copy_region_take_back();
		s_dead_due = 0;
	}
	if (!s_ovl && s_ovlWanted && s_splitOff && !s_check) ovl_start();
	if (s_ovl) {
		ovl_frame_begin(); /* no wait: the GPU may still be drawing the last frame */
	} else {
	s_where = "C3D_FrameBegin (waiting for the GPU to finish the last frame)";
	{
		/* Time spent waiting here is the GPU (or the screen) holding the game back: counted as
		 * its own [perf] figure and left out of the front half's timers (GX3DS_OursTicks). */
		PICA_RZONE_SAVE();
		PICA_RZONE(RZ_GPU_WAIT);
		const u64 w0 = svcGetSystemTick();
		int ok;
		if (flags & C3D_FRAME_NONBLOCK) {
			ok = C3D_FrameBegin(flags);
		} else {
			/* Waiting for the GPU, with a watchdog: now and then the hardware never reports a GX
			 * command done (libctru then waits forever; seen with mid-frame parts and with the EFB
			 * clear run on its own). No frame takes the GPU 500 ms (80 ms at most so far), so
			 * after that the missing completion is supplied: a hitch instead of a freeze. */
			u64 since = w0;
			while (!(ok = C3D_FrameBegin(flags | C3D_FRAME_NONBLOCK))) {
				park_if_stopping();
				svcSleepThread(200000); /* 0.2 ms */
				if (s_queue && svcGetSystemTick() - since > SYSCLOCK_ARM11 / 2) {
					fprintf(stderr, "[pica] GPU completion missing for 500 ms (%s): supplied it\n",
					        pica_queue_state());
					hang_report(s_queue);
					gxCmdQueueInterrupt(GSPGPU_EVENT_P3D);
					s_lostCompletions++;
					since = svcGetSystemTick();
				}
			}
		}
		const u64 w = svcGetSystemTick() - w0;
		PICA_RZONE_RESTORE();
		s_waitTicks += w;
		GX3DS_OursTicks += w;
		if (!ok) return 0;
		s_gpuMsSum += C3D_GetDrawingTime(); /* the frame just waited for */
	}
	s_c3dCmdBuf = gpuCmdBuf; /* citro3d's buffer, reused by overlapped frames */
	s_c3dCmdWords = gpuCmdBufSize;
	}
	s_where = "in a frame (game code or drawing)";
	s_dead_due = 1;
	s_frameNo++;
	s_cmdFrameStart = gpuCmdBuf;
	s_splitAtWords = 0;
	s_partEntries = 0;
	if (s_vused > s_ringPeakNow) s_ringPeakNow = s_vused;
	s_half ^= 1;
	s_stageUsed = 0;
	s_vused = s_iused = s_vflushed = s_iflushed = 0;
	s_last_valid = 0;
	if (s_clear_pending) {
		if (!test_skips(SKIP_FILL)) {
			efb_clear();
			s_fx[FX_FILL]++;
		}
		s_clear_pending = 0;
	}
	draw_on(game_rt());
	set_cpu_proj(&s_projEfb);
	s_in_frame = 1;
	if (s_ovl) vram_drain(); /* VRAM copies that did not fit in the last frame's queue */
	vm_frame();
	if (s_ovl && s_vfyOn) vram_verify();
	return 1;
}

static void frame_begin(void) { frame_begin_ex(0); }

/* Command-buffer room left in this frame. Not C3D_GetCmdBufUsage(): citro3d updates that only
 * when it splits the command list and never resets it at a frame's start, so after one frame ran
 * the buffer past the limit it kept reporting it full and every later draw was dropped (the
 * screen froze at the goop after FLUDD). libctru's own offset and size are always current. */
static int cmd_room(void) { return gpuCmdBufSize - gpuCmdBufOffset > CMDBUF_RESERVE_WORDS; }

static void flush_rings(void);

/* Handing the GPU the frame in parts. citro3d runs a frame's command list only at C3D_FrameEnd,
 * and SMS issues its draws right after the previous frame's display copy, so the next
 * C3D_FrameBegin waited for the GPU's whole frame (its drawing time and the wait matched to
 * 0.5 ms in Delfino Plaza, about 60 ms): CPU and GPU never worked at once. Every SPLIT_WORDS of
 * commands the list so far is queued and the queue started, and the GPU draws while the CPU
 * makes the rest. citro3d's queue (its context's first member, citro3d 1.7.1) holds 32 entries
 * a frame; the frame's end needs two (its last part and the screen transfer). */
#define SPLIT_WORDS (48u << 10 >> 2)
#define SPLIT_SPARE_ENTRIES 6

static uint32_t cmd_words_used(void);


/* The last part queued has completed (lastEntry counts completions). Only our own parts count:
 * the EFB clear at a frame's start queues a memory fill that waits until the queue first runs.
 * Running that fill early instead left the frame's command list never reported done (17:15
 * build, frame 2); see frame_begin_ex's watchdog for completions the hardware never reports. */
static int queue_idle(void)
{
	return *(volatile u16*)&s_queue->lastEntry >= s_partEntries;
}

/* Before C3D_FrameEnd queues the frame's last part: wait for the parts already running, so the
 * last list is again the only one in flight (see maybe_split). */
static void drain_parts(void)
{
	if (!s_queue || s_splitAtWords == 0) return;
	PICA_RZONE_SAVE();
	PICA_RZONE(RZ_GPU_WAIT);
	const u64 t0 = svcGetSystemTick();
	while (!queue_idle()) {
		park_if_stopping();
		svcSleepThread(100000); /* 0.1 ms */
		if (svcGetSystemTick() - t0 > SYSCLOCK_ARM11 / 4) break; /* 250 ms: the stall report says why */
	}
	const u64 w = svcGetSystemTick() - t0;
	PICA_RZONE_RESTORE();
	s_waitTicks += w;
	GX3DS_OursTicks += w;
}

const char* pica_queue_state(void)
{
	static char buf[96];
	const gxCmdQueue_s* q = s_ovl ? (s_ovRunning ? s_ovRunning : &s_ovq[s_ovb]) : s_queue;
	if (!q) return "queue unknown";
	snprintf(buf, sizeof buf, "GX queue%s %u entries, %u sent, %u done", s_ovl ? " (overlapped)" : "",
	         (unsigned)q->numEntries, (unsigned)q->curEntry, (unsigned)q->lastEntry);
	return buf;
}

static void maybe_split(void)
{
	if (!s_queue || !s_in_frame || s_splitOff) return; /* the GPU check mode ends a frame after each draw */
	const uint32_t used = cmd_words_used();
	if (used - s_splitAtWords < SPLIT_WORDS || s_queue->numEntries + SPLIT_SPARE_ENTRIES > s_queue->maxEntries)
		return;
	/* Only once the GPU has finished every part queued so far. libctru keeps up to three GX
	 * commands in flight and counts their completions by interrupt; two command lists finishing
	 * back to back left it a completion short (GSP merges a repeated interrupt, it seems), and
	 * the next C3D_FrameBegin waited forever (Delfino Plaza, frame 791). One list in flight at a
	 * time cannot lose one. */
	if (!queue_idle()) return;
	flush_rings(); /* the vertices and indices the queued part draws */
	C3D_FrameSplit(GX_CMDLIST_FLUSH);
	s_partEntries = s_queue->numEntries;
	gxCmdQueueRun(s_queue); /* no-op once running; later parts start as they are added */
	s_splitAtWords = cmd_words_used();
	s_splits++;
}

uint32_t pica_splits(void) { return s_splits; }
uint32_t pica_lost_completions(void) { return s_lostCompletions; }

static uint32_t cmd_words_used(void)
{
	return s_cmdFrameStart ? (uint32_t)(gpuCmdBuf - s_cmdFrameStart) + gpuCmdBufOffset : 0;
}

static void count_drop(int ring_full)
{
	s_dropped++;
	if (ring_full) s_dropRing++;
	else s_dropCmd++;
}

int pica_alloc(uint32_t nverts, uint32_t nidx, PicaVtx** verts, uint16_t** idx)
{
	if (!pica_init()) return 0;
	if (!s_in_frame) frame_begin();
	uint32_t vbytes = nverts * (uint32_t)sizeof(PicaVtx);
	uint32_t ibytes = (nidx * 2u + 3u) & ~3u;
	if (nverts > 0xFFFF || s_vused + vbytes > VTX_RING_BYTES || s_iused + ibytes > IDX_RING_BYTES || !cmd_room()) {
		count_drop(cmd_room());
		return 0;
	}
	*verts = (PicaVtx*)(s_vring[s_half] + s_vused);
	*idx = (uint16_t*)(s_iring[s_half] + s_iused);
	s_vused += (vbytes + 15u) & ~15u;
	s_iused += ibytes;
	return 1;
}

int pica_alloc_raw(uint32_t vbytes, uint32_t nidx, void** verts, uint16_t** idx)
{
	if (!pica_init()) return 0;
	if (!s_in_frame) frame_begin();
	uint32_t ibytes = (nidx * 2u + 3u) & ~3u;
	if (s_vused + vbytes > VTX_RING_BYTES || s_iused + ibytes > IDX_RING_BYTES || !cmd_room()) {
		count_drop(cmd_room());
		return 0;
	}
	*verts = s_vring[s_half] + s_vused;
	*idx = (uint16_t*)(s_iring[s_half] + s_iused);
	s_vused += (vbytes + 15u) & ~15u;
	s_iused += ibytes;
	return 1;
}

static void apply_state(const PicaState* st, uint32_t same);
static void second_pass(GPU_Primitive_t prim, int count, const void* idx, const PicaState* st);
static void gpu_check(const char* kind, const PicaGxLayout* L, uint32_t nidx, const PicaState* st);

const void* pica_ring_start(void) { return s_vring[s_half]; }

void* pica_ring_tail(uint32_t* avail)
{
	*avail = 0;
	if (!pica_init()) return NULL;
	if (!s_in_frame) frame_begin();
	*avail = VTX_RING_BYTES - s_vused;
	return s_vring[s_half] + s_vused;
}

int pica_ring_claim(const void* p, uint32_t bytes)
{
	if (!s_in_frame || p != s_vring[s_half] + s_vused || s_vused + bytes > VTX_RING_BYTES) return 0;
	s_vused += (bytes + 15u) & ~15u;
	return 1;
}

/* GX mode: the vertex shader's registers for each GX vertex field. */
enum { REG_POS = 0, REG_NRM, REG_CLR, REG_TA, REG_TB, REG_TC, REG_IDX, NUM_GX_REGS };
enum { REG_IND_OFF = 7 }; /* unit 0's per-vertex offset (PicaGxLayout.ind_off), from a second buffer */
const float* pica_gx_ind_off;

/* Sets up the attribute loaders for a GX vertex layout: the fields the draw uses are read from the
 * buffer in memory order, gaps skipped with padding entries (4-16 bytes each), absent fields given
 * fixed values. Returns the buffer's attribute count and permutation, or 0 when the layout needs
 * more entries than the PICA's 12. */
static int s_gxOffAttr = -1; /* the offsets' attribute number (gx_attribs), -1: fixed */
static int gx_attribs(const PicaGxLayout* L, u64* perm)
{
	struct Field { int off, size, reg, fmt, count; } f[NUM_GX_REGS];
	int nf = 0;
	const int offs[NUM_GX_REGS] = {0, L->off_nrm, L->off_clr, L->off_tex[0], L->off_tex[1], L->off_tex[2], L->off_mtx};
	/* The matrix index is read as 4 bytes (the shader uses the first): the GameCube block has 12. */
	static const int sizes[NUM_GX_REGS] = {12, 12, 4, 8, 8, 8, 4};
	static const int fmts[NUM_GX_REGS] = {GPU_FLOAT, GPU_FLOAT, GPU_UNSIGNED_BYTE, GPU_FLOAT, GPU_FLOAT, GPU_FLOAT,
	                                      GPU_UNSIGNED_BYTE};
	static const int counts[NUM_GX_REGS] = {3, 3, 4, 2, 2, 2, 4};
	for (int r = 0; r < NUM_GX_REGS; r++)
		if (offs[r] >= 0) f[nf++] = (struct Field){offs[r], sizes[r], r, fmts[r], counts[r]};
	/* memory order (insertion sort: at most 7 fields) */
	for (int i = 1; i < nf; i++)
		for (int j = i; j > 0 && f[j].off < f[j - 1].off; j--) {
			struct Field t = f[j];
			f[j] = f[j - 1];
			f[j - 1] = t;
		}
	C3D_AttrInfo* ai = C3D_GetAttrInfo();
	AttrInfo_Init(ai);
	u64 p = 0;
	int entries = 0, at = 0;
	for (int i = 0; i < nf; i++) {
		int gap = f[i].off - at;
		while (gap > 0) {
			int chunk = gap > 16 ? 16 : gap;
			if (chunk & 3 || entries >= 12) return 0;
			p |= (u64)(0xB + chunk / 4) << (4 * entries++); /* 0xC..0xF: 4..16 bytes of padding */
			gap -= chunk;
		}
		int attr = AttrInfo_AddLoader(ai, f[i].reg, (GPU_FORMATS)f[i].fmt, f[i].count);
		if (attr < 0 || entries >= 12) return 0;
		p |= (u64)attr << (4 * entries++);
		at = f[i].off + f[i].size;
	}
	/* The bytes after the last field are padding entries too: on a New 3DS the GPU locked up on a
	 * draw whose loaders covered 49 of its 60-byte vertices (Azahar stepped by the stride anyway). */
	for (int gap = (int)L->stride - at; gap > 0;) {
		int chunk = gap > 16 ? 16 : gap;
		if (chunk & 3 || entries >= 12) return 0;
		p |= (u64)(0xB + chunk / 4) << (4 * entries++);
		gap -= chunk;
	}
	/* v7: unit 0's offsets, from a buffer of their own (gx_setup), or fixed at 0. */
	int offAttr = -1;
	if (L->ind_off) {
		offAttr = AttrInfo_AddLoader(ai, REG_IND_OFF, GPU_FLOAT, 2);
		if (offAttr < 0) return 0;
	} else {
		int attr = AttrInfo_AddFixed(ai, REG_IND_OFF);
		if (attr < 0) return 0;
		C3D_FixedAttribSet(attr, 0.0f, 0.0f, 0.0f, 0.0f);
	}
	s_gxOffAttr = offAttr;
	for (int r = 0; r < NUM_GX_REGS; r++)
		if (offs[r] < 0) {
			int attr = AttrInfo_AddFixed(ai, r);
			if (attr < 0) return 0;
			if (r == REG_IDX)
				C3D_FixedAttribSet(attr, (float)L->fixed_idx, 0.0f, 0.0f, 1.0f);
			else if (r == REG_NRM)
				C3D_FixedAttribSet(attr, 0.0f, 0.0f, 1.0f, 0.0f);
			else
				C3D_FixedAttribSet(attr, 0.0f, 0.0f, 0.0f, 1.0f);
		}
	*perm = p;
	return entries;
}

static int s_gxEntries;
static u64 s_gxPerm;

/* Sets a vertex shader uniform only if it changed: citro3d uploads every vector marked dirty, and
 * a draw used to rewrite all 60 matrix rows and 19 other vectors (about 1.3 KB of GPU commands)
 * though usually one matrix had moved. C3D_FVUnif holds the values last set. */
/* GPU state sent, for [perf] (pica_state_stats): texture binds, combiner stages, matrix-row
 * uniforms, other uniform vectors, bool uniforms, draws (second passes too). */
enum { ST_TEXBIND, ST_STAGE, ST_ROWS, ST_UNIF, ST_BOOL, ST_DRAW, ST_COUNT };
static uint32_t s_stat[ST_COUNT];
void pica_state_stats(uint32_t out[6]) { memcpy(out, s_stat, sizeof s_stat); }

/* A vertex shader uniform, set only if it changed. Compared as bits, not floats: each float compare
 * on the ARM11 waits for the VFP to hand its flags back: a New 3DS's GX-mode draw spent 6.5 us on its
 * uniforms with float compares, 5.2 with these, though most find nothing changed. (Bits: a NaN matches
 * itself, and -0 and 0 differ, which only sends the vector again.) C3D_FVec holds w, z, y, x in order. */
static inline void vunif(int id, float x, float y, float z, float w)
{
	const float in[4] = {w, z, y, x};
	uint32_t a[4], b[4];
	memcpy(a, C3D_FVUnif[GPU_VERTEX_SHADER][id].c, sizeof a);
	memcpy(b, in, sizeof b);
	if ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3])) {
		C3D_FVUnifSet(GPU_VERTEX_SHADER, id, x, y, z, w);
		s_stat[(id >= s_uP && id < s_uP + PICA_GX_MTX_ROWS) || (id >= s_uN && id < s_uN + PICA_GX_MTX_ROWS) ? ST_ROWS
		                                                                                                    : ST_UNIF]++;
	}
}

/* v is (0 or 1, ...) as `ones` says (bit i: component i is 1, else 0), compared as bits for the same
 * reason as vunif's: 0 is any value without magnitude bits (-0 too, as == 0.f has it), 1 has one form. */
static inline int vis(const float* v, unsigned ones)
{
	uint32_t b[4];
	memcpy(b, v, sizeof b);
	uint32_t diff = 0;
	for (int i = 0; i < 4; i++) diff |= (ones >> i) & 1 ? b[i] ^ 0x3F800000u : b[i] << 1;
	return diff == 0;
}
static inline int vzero(const float* v) { return vis(v, 0); }

/* A vertex shader bool, set only if it changed: each set re-sends the bool register. */
static inline void bunif(int id, bool v)
{
	if (s_skipOff || (((C3D_BoolUnifs[GPU_VERTEX_SHADER] >> (id - 0x68)) & 1) != 0) != v)
	{
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, id, v);
		s_stat[ST_BOOL]++;
	}
}

/* The vertex buffer for the next draws, set only if it changed: touching the setup re-sends the
 * buffer registers. Every draw here sets its buffer through this. */
static const void* s_bufVerts;
static const void* s_bufOff;
static u64 s_bufPerm;
static int s_bufStride, s_bufEntries, s_bufValid, s_bufOffAttr;
/* off, offAttr: a second buffer of one float-2 attribute (GX mode's v7), or null. */
static void set_buffer2(const void* verts, int stride, int entries, u64 perm, const void* off, int offAttr)
{
	if (!s_skipOff && s_bufValid && verts == s_bufVerts && stride == s_bufStride && entries == s_bufEntries &&
	    perm == s_bufPerm && off == s_bufOff && (!off || offAttr == s_bufOffAttr))
		return;
	C3D_BufInfo* bi = C3D_GetBufInfo();
	BufInfo_Init(bi);
	BufInfo_Add(bi, verts, stride, entries, perm);
	if (off) BufInfo_Add(bi, off, 8, 1, (u64)offAttr);
	s_bufVerts = verts;
	s_bufOff = off;
	s_bufOffAttr = offAttr;
	s_bufStride = stride;
	s_bufEntries = entries;
	s_bufPerm = perm;
	s_bufValid = 1;
}
static void set_buffer(const void* verts, int stride, int entries, u64 perm)
{
	set_buffer2(verts, stride, entries, perm, NULL, -1);
}

/* The shader's shortcuts for this draw (gx_pass.v.pica): each only skips work whose result the
 * uniforms already fix. Unshaded draws skip the normal and the shade; a unit whose rows T are zero
 * has the coordinate 0 either way; a unit whose source is exactly its own attribute (unit N from
 * v(3+N), the usual case) skips building the source. */
static void gx_shortcuts(const PicaGxUniforms* u)
{
	if (s_gpuTest == 5 || s_gpuTest == 6) { /* only the position and the colour */
		bunif(s_bLit, false);
		for (int k = 0; k < 3; k++) {
			bunif(s_bTu[k], false);
			bunif(s_bTd[k], false);
		}
		return;
	}
	bunif(s_bLit, u->lit != 0);
	bunif(s_bL[0], u->lit && u->lights >= 1);
	bunif(s_bL[1], u->lit && u->lights >= 2);
	bunif(s_bA[0], u->lit && u->lights >= 1 && (u->attn & 0x11) == 0x01);
	bunif(s_bA[1], u->lit && u->lights >= 2 && (u->attn & 0x22) == 0x02);
	bunif(s_bS[0], u->lit && u->lights >= 1 && (u->attn & 0x10));
	bunif(s_bS[1], u->lit && u->lights >= 2 && (u->attn & 0x20));
	for (int k = 0; k < 3; k++) {
		const float* w0 = u->W[2 * k];
		const float* w1 = u->W[2 * k + 1];
		int direct;
		if (k < 2)
			direct = vis(w0, k == 0 ? 4u : 8u) && vzero(w1);
		else
			direct = vzero(w0) && vis(w1, 1u);
		bunif(s_bTu[k], !(vzero(u->T[2 * k]) && vzero(u->T[2 * k + 1])));
		bunif(s_bTd[k], direct);
	}
}

/* The shader's normal matrices (gx_pass.v.pica): matrix k's rows in N[3k..3k+2], uploaded for lit
 * draws; a matrix is sent again only when its rows changed. */
static float s_lnRows[PICA_GX_MTX_ROWS / 3][9];
static uint8_t s_lnValid[PICA_GX_MTX_ROWS / 3];
/* Nine floats' bits the same, without memcmp: newlib's goes a byte at a time. */
static inline int words_same(const float a[9], const float b[9])
{
	uint32_t x[9], y[9];
	memcpy(x, a, sizeof x);
	memcpy(y, b, sizeof y);
	return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3]) | (x[4] ^ y[4]) | (x[5] ^ y[5]) |
	        (x[6] ^ y[6]) | (x[7] ^ y[7]) | (x[8] ^ y[8])) == 0;
}

static void gx_normal_rows(const float (*nrm_rows)[4])
{
	for (int k = 0; k < PICA_GX_MTX_ROWS / 3; k++) {
		float m[9];
		for (int i = 0; i < 3; i++) memcpy(&m[3 * i], nrm_rows[3 * k + i], 12);
		if (s_lnValid[k] && words_same(m, s_lnRows[k])) continue;
		memcpy(s_lnRows[k], m, sizeof m);
		s_lnValid[k] = 1;
		for (int i = 0; i < 3; i++) vunif(s_uN + 3 * k + i, m[3 * i], m[3 * i + 1], m[3 * i + 2], 0.0f);
	}
}

/* The setup a GX-mode draw needs (attribute loaders, state, uniforms, shortcuts, buffer): 0 when the
 * layout cannot be expressed. */
/* pica_draw_same (pica_draw.h), taken once by each draw: the number the caller gave with the state
 * object s_last was set from (apply_state: s_sameSrc, s_sameState) and with the layout gx_setup
 * last took (s_sameLayout). */
uint32_t pica_draw_same;
static int s_sameOff;  /* pica_draw_same ignored (pica_set_draw_same_off; the profiler's revert steps) */
void pica_set_draw_same_off(int on) { s_sameOff = on; }
static const PicaState* s_sameSrc;
static uint32_t s_sameState, s_sameLayout;

/* Field by field (no padding: the bytes memcmp compared), without a call. */
static inline int gx_layout_same(const PicaGxLayout* a, const PicaGxLayout* b)
{
	return a->stride == b->stride && a->off_nrm == b->off_nrm && a->off_clr == b->off_clr && a->off_tex[0] == b->off_tex[0] &&
	       a->off_tex[1] == b->off_tex[1] && a->off_tex[2] == b->off_tex[2] && a->off_mtx == b->off_mtx &&
	       a->fixed_idx == b->fixed_idx && a->ind_off == b->ind_off;
}

static int gx_setup(const void* verts, const PicaGxLayout* L, const PicaGxUniforms* u, uint32_t matrices_dirty,
                    const float (*pos_rows)[4], const float (*nrm_rows)[4], const PicaState* st, uint32_t same);

/* a and b hold the same bits, compared a word at a time, eight between exits: newlib's memcmp (a byte
 * at a time) took longer over these 532 bytes than the uniforms it let gx_setup skip. */
typedef uint32_t __attribute__((may_alias)) gx_word;
_Static_assert(sizeof(PicaGxUniforms) % 4 == 0 && _Alignof(PicaGxUniforms) >= 4, "compared as words");
static inline int gx_unif_same(const PicaGxUniforms* a, const PicaGxUniforms* b)
{
	const gx_word* x = (const gx_word*)a;
	const gx_word* y = (const gx_word*)b;
	enum { N = sizeof *a / 4 };
	int i = 0;
	for (; i + 8 <= N; i += 8) {
		const uint32_t d = (x[i] ^ y[i]) | (x[i + 1] ^ y[i + 1]) | (x[i + 2] ^ y[i + 2]) | (x[i + 3] ^ y[i + 3]) |
		                   (x[i + 4] ^ y[i + 4]) | (x[i + 5] ^ y[i + 5]) | (x[i + 6] ^ y[i + 6]) | (x[i + 7] ^ y[i + 7]);
		if (d) return 0;
	}
	uint32_t d = 0;
	for (; i < N; i++) d |= x[i] ^ y[i];
	return d == 0;
}

int pica_draw_gx(const void* verts, uint32_t nverts, const PicaGxLayout* L, const uint16_t* idx, uint32_t nidx,
                 const PicaGxUniforms* u, uint32_t matrices_dirty, const float (*pos_rows)[4], const float (*nrm_rows)[4],
                 const PicaState* st)
{
	(void)nverts;
	const uint32_t same = s_sameOff ? 0 : pica_draw_same;
	pica_draw_same = 0;
	if (!s_in_frame || nidx == 0) return 1;
	if (test_skips(SKIP_SETUP)) return 1;
	PICA_RZONE_SAVE();
	if (!gx_setup(verts, L, u, matrices_dirty, pos_rows, nrm_rows, st, same)) {
		PICA_RZONE_RESTORE();
		return 0;
	}
	if (test_no_draws()) {  /* the setup without the draw */
		PICA_RZONE_RESTORE();
		return 1;
	}
	s_frameDraws++;
	s_stat[ST_DRAW]++;
	PICA_RZONE(RZ_P_DRAW);
	C3D_DrawElements(GPU_TRIANGLES, (int)nidx, C3D_UNSIGNED_SHORT, idx);
	second_pass(GPU_TRIANGLES, (int)nidx, idx, st);
	gpu_check("GPU-transform draw", L, nidx, st);
	maybe_split();
	PICA_RZONE_RESTORE();
	return 1;
}

static int gx_setup(const void* verts, const PicaGxLayout* L, const PicaGxUniforms* u, uint32_t matrices_dirty,
                    const float (*pos_rows)[4], const float (*nrm_rows)[4], const PicaState* st, uint32_t same)
{
	static PicaGxLayout s_posOnly;
	if (s_gpuTest == 6) { /* only the position and the matrix index fetched */
		s_posOnly = *L;
		s_posOnly.off_nrm = s_posOnly.off_clr = -1;
		for (int k = 0; k < 3; k++) s_posOnly.off_tex[k] = -1;
		L = &s_posOnly;
	}
	/* (same: the layout is as when gx_setup last took it, with the same number) */
	PICA_RZONE(RZ_P_UNIF);
	const int layoutSame = same && same == s_sameLayout;
	s_sameLayout = same;
	if (s_mode != MODE_GX || !s_gxLayoutValid || (!layoutSame && !gx_layout_same(L, &s_gxLayout))) {
		u64 perm;
		int n = gx_attribs(L, &perm);
		if (!n) {
			s_gxLayoutValid = 0;
			s_mode = MODE_NONE; /* the attribute setup was overwritten */
			return 0;
		}
		s_gxEntries = n;
		s_gxPerm = perm;
		s_gxLayout = *L;
		s_gxLayoutValid = 1;
		if (s_mode != MODE_GX) {
			C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bCpu, false);
			s_mode = MODE_GX;
		}
		if (!s_gxMatricesLoaded) matrices_dirty = (1u << PICA_GX_MTX_ROWS) - 1;
	}
	PICA_RZONE(RZ_P_STATE);
	apply_state(st, same);
	PICA_RZONE(RZ_P_UNIF);
	/* The uniforms below as the last GX draw sent them (5 or 6 draws in 7 a frame): none of them
	 * compared again: a New 3DS's draw spent 5.2 us on its uniforms, 4.1 with this (and gx_unif_same,
	 * words_same). Only while nothing else wrote these slots
	 * since: the CPU path's projection (cpu_mode clears s_uSentValid) and anything else (the
	 * self-test, [vbench]: their s_gxMatricesLoaded = 0) start it again, as do the GPU tests, which
	 * change F. */
	const uint8_t proj = s_projShader && st && st->proj0;
	const int uSame = s_uSentValid && s_gxMatricesLoaded && !s_gpuTest && proj == s_uSentProj &&
	                  gx_unif_same(u, &s_uSent);
	if (!s_gxMatricesLoaded) memset(s_lnValid, 0, sizeof s_lnValid);  /* uniforms set elsewhere (self-test, [vbench]) */
	if (matrices_dirty || !s_gxMatricesLoaded) {
		/* the rows whose XF words changed (bit r), or all of them when the uniforms were set elsewhere:
		 * the others hold the values set last */
		uint32_t m = s_gxMatricesLoaded ? matrices_dirty : (1u << PICA_GX_MTX_ROWS) - 1;
		for (; m; m &= m - 1) {
			const int r = __builtin_ctz(m);
			vunif(s_uP + r, pos_rows[r][0], pos_rows[r][1], pos_rows[r][2], pos_rows[r][3]);
		}
		s_gxMatricesLoaded = 1;
	}
	if (u->lit) gx_normal_rows(nrm_rows); /* (the matrices', not u's) */
	if (!uSame) {
		if (u->lit) {
			vunif(s_uAMB, u->AMB[0], u->AMB[1], u->AMB[2], u->AMB[3]);
			for (int i = 0; i < u->lights; i++) {
				vunif(s_uLP + i, u->LP[i][0], u->LP[i][1], u->LP[i][2], 1.0f);
				vunif(s_uLC + i, u->LC[i][0], u->LC[i][1], u->LC[i][2], u->LC[i][3]);
				vunif(s_uLF + i, u->LF[i][0], u->LF[i][1], u->LF[i][2], 0.0f);
				if (u->attn & (0x11u << i)) {
					vunif(s_uLA + i, u->LA[i][0], u->LA[i][1], u->LA[i][2], 0.0f);
					vunif(s_uLK + i, u->LK[i][0], u->LK[i][1], u->LK[i][2], 0.0f);
					vunif(s_uLD + i, u->LD[i][0], u->LD[i][1], u->LD[i][2], 0.0f);
				}
			}
		}
		if (s_gpuTest == 2)
			for (int r = 0; r < 4; r++) vunif(s_uF + r, 0.0f, 0.0f, 0.0f, r == 3 ? 1.0f : 0.0f);
		else if (s_gpuTest == 4) /* the picture shrunk 8x about the centre: nothing crosses the sides */
			for (int r = 0; r < 4; r++) {
				const float k = r < 2 ? 0.125f : 1.0f;
				vunif(s_uF + r, k * u->F[r][0], k * u->F[r][1], k * u->F[r][2], k * u->F[r][3]);
			}
		else
			for (int r = 0; r < 4; r++) vunif(s_uF + r, u->F[r][0], u->F[r][1], u->F[r][2], u->F[r][3]);
		if (s_uEV >= 0) {
			const int test = s_gpuTest == 2 || s_gpuTest == 4;
			vunif(s_uEV, test ? 0.0f : u->EV[0], test ? 0.0f : u->EV[1], test ? 0.0f : u->EV[2], test ? 0.0f : u->EV[3]);
			vunif(s_uEK, u->EK, 0.0f, 0.0f, 0.0f);
		}
		s_fIsCpu = 0;
		for (int r = 0; r < 6; r++) {
			vunif(s_uT + r, u->T[r][0], u->T[r][1], u->T[r][2], u->T[r][3]);
			vunif(s_uW + r, u->W[r][0], u->W[r][1], u->W[r][2], u->W[r][3]);
		}
		if (proj) {
			vunif(s_uTQ, u->TQ[0], u->TQ[1], u->TQ[2], u->TQ[3]);
			vunif(s_uTQ1, u->TQ1[0], u->TQ1[1], u->TQ1[2], u->TQ1[3]);
		}
		vunif(s_uCS, u->CS[0], u->CS[1], u->CS[2], u->CS[3]);
		vunif(s_uCM, u->CM[0], u->CM[1], u->CM[2], u->CM[3]);
		gx_shortcuts(u);
		s_uSent = *u;
		s_uSentValid = !s_gpuTest;
		s_uSentProj = proj;
	}
	if (L->ind_off && (!pica_gx_ind_off || s_gxOffAttr < 0)) return 0;
	PICA_RZONE(RZ_P_BUFFER);
	set_buffer2(verts, L->stride, s_gxEntries, s_gxPerm, L->ind_off ? pica_gx_ind_off : NULL, s_gxOffAttr);
	pica_gx_ind_off = NULL;
	return 1;
}

static float s_gxEyeShift, s_gxEyeK;
void pica_gx_eye(float shift, float converge) { s_gxEyeShift = shift, s_gxEyeK = converge; }
void pica_gx_projection(const float o[4][4], PicaGxUniforms* u)
{
	/* F, EV and EK from the last call while o, s_projEfb and the eye hold the same bits (most draws
	 * of a frame share them): the same values, bit for bit, without the 64 multiplies. */
	static uint32_t s_key[34];
	static float s_F[4][4], s_EV[4];
	static int s_valid;
	uint32_t key[34];  /* (o, s_projEfb, the eye's shift and distance) */
	memcpy(key, o, 64);
	memcpy(key + 16, &s_projEfb, 64);
	memcpy(key + 32, &s_gxEyeShift, 4);
	memcpy(key + 33, &s_gxEyeK, 4);
	uint32_t d = !s_valid;
	for (int i = 0; i < 34; i++) d |= key[i] ^ s_key[i];
	if (!d) {
		memcpy(u->F, s_F, sizeof s_F);
		memcpy(u->EV, s_EV, sizeof s_EV);
		u->EK = s_gxEyeK;
		return;
	}
	for (int i = 0; i < 4; i++) u->EV[i] = s_gxEyeShift * s_projEfb.r[i].x;  /* (x in EFB pixels: column 0) */
	u->EK = s_gxEyeK;
	/* F = PICA projection (EFB pixels -> clip) x O (view -> EFB pixels, homogeneous) */
	const C3D_Mtx* m = &s_projEfb;
	for (int i = 0; i < 4; i++) {
		const float mi[4] = {m->r[i].x, m->r[i].y, m->r[i].z, m->r[i].w};
		for (int j = 0; j < 4; j++)
			u->F[i][j] = mi[0] * o[0][j] + mi[1] * o[1][j] + mi[2] * o[2][j] + mi[3] * o[3][j];
	}
	memcpy(s_key, key, sizeof key);
	memcpy(s_F, u->F, sizeof s_F);
	memcpy(s_EV, u->EV, sizeof s_EV);
	s_valid = 1;
}

/* Stages from `first` on pass the previous stage through, and the combiner buffer is not
 * updated. */
static void passthrough_from(int first)
{
	for (int i = first; i < PICA_MAX_STAGES; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
	C3D_TexEnvBufUpdate(C3D_Both, 0);
}

/* A GameCube alpha test passing two alpha ranges (a <= r1 or a >= r0, the sea's waves) is two
 * PICA draws, one per range: no pixel passes both, so the result is the same. */
static void second_pass(GPU_Primitive_t prim, int count, const void* idx, const PicaState* st)
{
	if (!st->alpha_test2) return;
	C3D_AlphaTest(true, (GPU_TESTFUNC)st->alpha_func2, st->alpha_ref2);
	s_stat[ST_DRAW]++;
	C3D_DrawElements(prim, count, C3D_UNSIGNED_SHORT, idx);
	C3D_AlphaTest(st->alpha_test, (GPU_TESTFUNC)st->alpha_func, st->alpha_ref);
}

/* Unchanged GPU state is not set again, piece by piece (as Mario Kart Wii 3DS's citro3d patch
 * does): citro3d re-sends every register group a setter touched, so a draw whose state differed
 * from the last one in any field used to re-send all six combiner stages, its textures (each bind
 * also empties the GPU's texture cache), the blend, depth, alpha and cull settings and the scissor.
 * Each group is compared with the last state sent (s_last, while s_last_valid: code that sets GPU
 * state on its own clears that). A texture unit also remembers the texture it was given and the
 * texture-content generation then (s_texGen: texels rewritten by the CPU or copied into VRAM). */
static C3D_Tex s_boundTex[PICA_MAX_TEX];
static uint32_t s_boundGen[PICA_MAX_TEX];
static uint8_t s_boundValid[PICA_MAX_TEX];
void pica_set_state_skip(int on) { s_skipOff = !on; }

/* The depth buffer holds 1 - GameCube depth (pica_init): nearer is greater. */
static int depth_func_rev(int f)
{
	switch (f) {
		case GPU_LESS: return GPU_GREATER;
		case GPU_LEQUAL: return GPU_GEQUAL;
		case GPU_GREATER: return GPU_LESS;
		case GPU_GEQUAL: return GPU_LEQUAL;
		default: return f;
	}
}

static int effect_same(const PicaState* a, const PicaState* b)
{
	return a->alpha_test == b->alpha_test && a->alpha_func == b->alpha_func && a->alpha_ref == b->alpha_ref &&
	       a->cull == b->cull && a->depth_test == b->depth_test && a->depth_func == b->depth_func &&
	       a->depth_write == b->depth_write && a->write_mask == b->write_mask && a->blend == b->blend &&
	       a->blend_eq == b->blend_eq && a->blend_src == b->blend_src && a->blend_dst == b->blend_dst &&
	       a->blend_aeq == b->blend_aeq && a->blend_asrc == b->blend_asrc && a->blend_adst == b->blend_adst &&
	       a->blend_color == b->blend_color && a->stencil == b->stencil;
}

/* What each unit's operands read (4 bits a unit): 0 as they say, 1 red for alpha (an intensity
 * texture, PICA_TF_I8 or I4: grey in L8 or L4, so the GPU reads its alpha as 1: alpha_in_red),
 * 2 + c channel c for every one (a packed map, goop_pack). */
static unsigned unit_chans(const PicaState* st)
{
	unsigned m = 0;
	for (int u = 0; u < PICA_MAX_TEX && u < 3; u++) {
		const PicaTex* t = st->tex[u];
		if (t && t->chan1) m |= (1u + t->chan1) << (4 * u);
		else if (alpha_in_red(t)) m |= 1u << (4 * u);
	}
	return m;
}

/* A stage's operands (4 bits each, one per source) that read a texture's alpha, for the units in
 * redA, read its red instead: the same value, as an intensity texture's alpha is its grey.
 * from/toOne: the operand values for alpha and one minus alpha, and for red and one minus red
 * (rgb and alpha operands number them differently). */
static uint16_t red_alpha_ops(uint16_t src, uint16_t op, unsigned chans, unsigned fromA, unsigned fromOneMinusA,
                              unsigned toR, unsigned toOneMinusR, int rgb)
{
	/* A packed map's channel c: every operand reading the texture reads c (one minus: one minus c). */
	static const uint8_t rgbPos[4] = {GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_G, GPU_TEVOP_RGB_SRC_B, GPU_TEVOP_RGB_SRC_ALPHA};
	static const uint8_t rgbNeg[4] = {GPU_TEVOP_RGB_ONE_MINUS_SRC_R, GPU_TEVOP_RGB_ONE_MINUS_SRC_G,
	                                  GPU_TEVOP_RGB_ONE_MINUS_SRC_B, GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA};
	static const uint8_t aPos[4] = {GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_G, GPU_TEVOP_A_SRC_B, GPU_TEVOP_A_SRC_ALPHA};
	static const uint8_t aNeg[4] = {GPU_TEVOP_A_ONE_MINUS_SRC_R, GPU_TEVOP_A_ONE_MINUS_SRC_G, GPU_TEVOP_A_ONE_MINUS_SRC_B,
	                                GPU_TEVOP_A_ONE_MINUS_SRC_ALPHA};
	for (int k = 0; k < 3; k++) {
		const unsigned unit = ((src >> (4 * k)) & 0xF) - GPU_TEXTURE0;
		if (unit >= 3) continue;
		const unsigned code = (chans >> (4 * unit)) & 0xF;
		if (!code) continue;
		const int sh = 4 * k;
		const unsigned o = (op >> sh) & 0xF;
		unsigned to = o;
		if (code == 1) {
			if (o == fromA || o == fromOneMinusA) to = o == fromA ? toR : toOneMinusR;
		} else {
			const unsigned c = code - 2;
			if (rgb) {
				if (o == GPU_TEVOP_RGB_SRC_COLOR || o == GPU_TEVOP_RGB_SRC_ALPHA || o == GPU_TEVOP_RGB_SRC_R ||
				    o == GPU_TEVOP_RGB_SRC_G || o == GPU_TEVOP_RGB_SRC_B)
					to = rgbPos[c];
				else if (o == GPU_TEVOP_RGB_ONE_MINUS_SRC_COLOR || o == GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA ||
				         o == GPU_TEVOP_RGB_ONE_MINUS_SRC_R || o == GPU_TEVOP_RGB_ONE_MINUS_SRC_G ||
				         o == GPU_TEVOP_RGB_ONE_MINUS_SRC_B)
					to = rgbNeg[c];
			} else {
				to = (o & 1) ? aNeg[c] : aPos[c]; /* alpha operands: even a channel, odd one minus it */
			}
		}
		op = (uint16_t)((op & ~(0xFu << sh)) | (to << sh));
	}
	return op;
}

static void set_stage(int i, const PicaTevStage* s, unsigned redA)
{
	C3D_TexEnv* env = C3D_GetTexEnv(i);
	env->srcRgb = s->src_rgb;
	env->srcAlpha = s->src_alpha;
	env->opRgb = s->op_rgb;
	env->opAlpha = s->op_alpha;
	if (redA) { /* (unit_chans) */
		env->opRgb = red_alpha_ops(s->src_rgb, s->op_rgb, redA, GPU_TEVOP_RGB_SRC_ALPHA, GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA,
		                           GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_ONE_MINUS_SRC_R, 1);
		env->opAlpha = red_alpha_ops(s->src_alpha, s->op_alpha, redA, GPU_TEVOP_A_SRC_ALPHA,
		                             GPU_TEVOP_A_ONE_MINUS_SRC_ALPHA, GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_ONE_MINUS_SRC_R, 0);
	}
	env->funcRgb = s->func_rgb;
	env->funcAlpha = s->func_alpha;
	env->scaleRgb = s->scale_rgb;
	env->scaleAlpha = s->scale_alpha;
	env->color = s->color;
}

static void apply_state(const PicaState* st, uint32_t same)
{
	/* the caller's number (pica_draw_same): *st is what it was when s_last was set from it
	 * (s_last = *st, below, or the compare found them equal), so the compare would again */
	if (same && s_last_valid && st == s_sameSrc && same == s_sameState) return;
	s_sameSrc = st;
	s_sameState = same;
	const PicaState* L = s_last_valid ? &s_last : NULL;
	if (L && memcmp(st, L, sizeof *st) == 0) return;
	if (s_skipOff) L = NULL;
	if (!L) memset(s_boundValid, 0, sizeof s_boundValid);
	for (int u = 0; u < PICA_MAX_TEX; u++) {
		if (!st->tex[u]) continue;
		PicaTex* pt = st->tex[u];
		C3D_Tex* tex = &pt->tex;
		C3D_TexSetWrap(tex, (GPU_TEXTURE_WRAP_PARAM)st->wrap_s[u], (GPU_TEXTURE_WRAP_PARAM)st->wrap_t[u]);
		C3D_TexSetFilter(tex, st->linear[u] & 1 ? GPU_LINEAR : GPU_NEAREST, st->linear[u] & 2 ? GPU_LINEAR : GPU_NEAREST);
		C3D_TexSetFilterMipmap(tex, st->linear[u] & 4 ? GPU_LINEAR : GPU_NEAREST);
		C3D_TexSetLodBias(tex, st->lod_bias[u] / 256.0f);
		pt->lastUse = s_frameNo;
		heat_roll(pt);
		if (pt->heatCur < 0xFFFF) pt->heatCur++;
		/* A copy of other levels than now wanted: freed two frame starts on, another made meanwhile
		 * (not a rewrite of the texture: vram_copy's test for animated ones left out). */
		if (pt->vram && pt->vskipNow != pt->vskip && vram_drop_later(pt)) pt->vtryFrame = 0, pt->vcopyFrame = 0;
		if (!pt->vram && !pt->rt && s_vramTex && s_ovl && s_in_frame) vram_try(pt);
		if (pt->vready && !pt->noVram) { /* the VRAM copy is queued ahead of this frame's draws */
			pt->vramUse = s_frameNo;
			pt->vtex = pt->tex;
			pt->vtex.data = pt->vram;
			if (pt->v8) pt->vtex.fmt = GPU_L8, pt->vtex.size = pt->tex.size << 1;
			if (pt->vskipNow) { /* its level vskipNow onward: the texture at that size */
				const int k = pt->vskipNow;
				pt->vtex.width = (u16)(pt->tex.width >> k);
				pt->vtex.height = (u16)(pt->tex.height >> k);
				pt->vtex.size = C3D_TexCalcLevelSize(pt->vtex.size, k);
				pt->vtex.maxLevel = pt->level0Only ? 0 : (u8)(pt->tex.maxLevel - k);
			} else if (pt->level0Only) {
				pt->vtex.maxLevel = 0;
			}
			tex = &pt->vtex;
		} else if (pt->level0Only) {
			pt->vtex = pt->tex;
			pt->vtex.maxLevel = 0;
			tex = &pt->vtex;
		}
		if (s_smallTexReady &&
		    (s_gpuTest == 8 || (s_gpuTest == 7 && (uintptr_t)tex->data - 0x1F000000u >= 0x600000u)))
			tex = &s_smallTex; /* GPU tests 7, 8: in place of a texture outside VRAM, or of any */
		if (u == 0 && st->proj0) { /* (s, t) divided by q (texcoord0w) per pixel */
			s_projTex = *tex;
			s_projTex.param = (s_projTex.param & ~GPU_TEXTURE_MODE(7)) | GPU_TEXTURE_MODE(GPU_TEX_PROJECTION);
			tex = &s_projTex;
		}
		if (s_boundValid[u] && s_boundGen[u] == s_texGen && memcmp(tex, &s_boundTex[u], sizeof *tex) == 0) continue;
		C3D_TexBind(u, tex);
		s_stat[ST_TEXBIND]++;
		s_boundTex[u] = *tex;
		s_boundGen[u] = s_texGen;
		s_boundValid[u] = 1;
	}
	if (!L || st->proj0 != L->proj0) C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bPj, st->proj0 != 0);
	/* Depth is the GameCube's own (-z/w); a decal drawn on the surface under it (the goop layer)
	 * is moved toward the camera by a few steps of the PICA's float24 depth, which is coarser near
	 * 1 than the GameCube's 24-bit fixed point and lets the two fight. */
	if (!L || st->depth_bias != L->depth_bias) C3D_DepthMap(true, -1.0f, st->depth_bias ? 1.0f / 16384.0f : 0.0f);
	/* Combiner stages: those that changed, then pass-through for stages the last state used and
	 * this one does not (the rest are pass-through already). */
	const int n = st->nstages < PICA_MAX_STAGES ? st->nstages : PICA_MAX_STAGES;
	const int ln = L ? (L->nstages < PICA_MAX_STAGES ? L->nstages : PICA_MAX_STAGES) : -1;
	if (n == 0) {
		if (ln != 0) {
			C3D_TexEnv* env = C3D_GetTexEnv(0);
			C3D_TexEnvInit(env);
			C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
			C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
			const int to = L ? (ln > 1 ? ln : 1) : PICA_MAX_STAGES;
			for (int i = 1; i < to; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
			C3D_TexEnvBufUpdate(C3D_Both, 0);
		}
	} else {
		/* (compared with the last state's as worked out then: its textures may be freed since) */
		static unsigned s_chansLast;
		const unsigned redA = unit_chans(st);
		const int redChanged = !L || redA != s_chansLast;
		s_chansLast = redA;
		for (int i = 0; i < n; i++)
			if (redChanged || i >= ln || memcmp(&st->stage[i], &L->stage[i], sizeof st->stage[i]) != 0) {
				set_stage(i, &st->stage[i], redA);
				s_stat[ST_STAGE]++;
			}
		const int to = L ? (ln > n ? ln : n) : PICA_MAX_STAGES;
		for (int i = n; i < to; i++) C3D_TexEnvInit(C3D_GetTexEnv(i));
		if (ln <= 0 || st->buf_rgb != L->buf_rgb || st->buf_alpha != L->buf_alpha) {
			C3D_TexEnvBufUpdate(C3D_RGB, st->buf_rgb);
			C3D_TexEnvBufUpdate(C3D_Alpha, st->buf_alpha);
		}
		if (ln <= 0 || st->buf_color != L->buf_color) C3D_TexEnvBufColor(st->buf_color);
	}
	if (!L || st->scissor != L->scissor || st->sc_x0 != L->sc_x0 || st->sc_y0 != L->sc_y0 || st->sc_x1 != L->sc_x1 ||
	    st->sc_y1 != L->sc_y1) {
		if (s_gpuTest == 1 || s_gpuTest == 4 || s_gpuTest == 5 || s_gpuTest == 6 || s_drawCut) {
			C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, 0, 8, 8);
		} else if (st->scissor && s_botOn) {
			/* The bottom screen's portrait pixels: GX x across its 320 rows from the last, GX y across
			 * its 240 columns from the last (the tilted projection, efb_proj_make). */
			const float kx = 320.0f / PICA_EFB_WIDTH, ky = 240.0f / PICA_EFB_HEIGHT;
			const float u0 = 240.0f - st->sc_y1 * ky, u1 = 240.0f - st->sc_y0 * ky;
			const float v0 = 320.0f - st->sc_x1 * kx, v1 = 320.0f - st->sc_x0 * kx;
			int su0 = u0 < 0.0f ? 0 : (int)(u0 + 1e-3f), sv0 = v0 < 0.0f ? 0 : (int)(v0 + 1e-3f);
			int su1 = u1 < 0.0f ? 0 : (int)ceilf(u1 - 1e-3f), sv1 = v1 < 0.0f ? 0 : (int)ceilf(v1 - 1e-3f);
			if (s_botClip) {
				if (su0 < s_botClipU0) su0 = s_botClipU0;
				if (sv0 < s_botClipV0) sv0 = s_botClipV0;
				if (su1 > s_botClipU1) su1 = s_botClipU1;
				if (sv1 > s_botClipV1) sv1 = s_botClipV1;
				if (su1 < su0) su1 = su0;
				if (sv1 < sv0) sv1 = sv0;
			}
			C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)su0, (u32)sv0, (u32)su1, (u32)sv1);
		} else if (s_botOn && s_botClip) {
			C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)s_botClipU0, (u32)s_botClipV0, (u32)s_botClipU1,
			               (u32)s_botClipV1);
		} else if (s_botOn) {
			C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
		} else if (st->scissor) {
			/* The EFB texture holds the EFB with its bottom row first (pica_efb_uv); scissor
			 * coordinates are its pixels. */
			/* A pixel is inside when its centre is, as the GPU fills a triangle: an edge between
			 * pixels (render_size 400x240: GX row 256 at row 137.14) then splits them as the
			 * rectangle's own quads do. Rounded out, the row past such an edge took a pass's draws
			 * that the copy's clear, a quad at the same edge, did not reach: Pinna Park's 256x256
			 * corner pass left that row's colour and depth, a blue line where the scene behind was
			 * farther. (Map passes, a texel a GX pixel, have their edges on pixel bounds anyway.) */
			const float kx = efb_kx(), ky = efb_ky(), top = efb_top();
			const float el = ceilf(st->sc_x0 * kx - 0.5f), er = ceilf(st->sc_x1 * kx - 0.5f);
			const float eb = ceilf(top - st->sc_y1 * ky - 0.5f), et = ceilf(top - st->sc_y0 * ky - 0.5f);
			const u32 l = el < 0.0f ? 0 : (u32)el, b = eb < 0.0f ? 0 : (u32)eb;
			const u32 r = er < (float)l ? l : (u32)er, t = et < (float)b ? b : (u32)et;
			C3D_SetScissor(GPU_SCISSOR_NORMAL, EFB_TEX_H - t, l, EFB_TEX_H - b, r); /* (sideways) */
		} else if (efb_vw() != EFB_TEX_W || efb_vh() != EFB_TEX_H) {
			/* Kept to the drawn part: the texels around it are read by filtering at its edges. */
			C3D_SetScissor(GPU_SCISSOR_NORMAL, EFB_TEX_H - efb_vh(), 0, EFB_TEX_H, efb_vw()); /* (sideways) */
		} else {
			C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
		}
	}
	if (!L || !effect_same(st, L)) {
		C3D_AlphaTest(st->alpha_test, (GPU_TESTFUNC)st->alpha_func, st->alpha_ref);
		C3D_CullFace((GPU_CULLMODE)st->cull);
		if (s_botOn) /* (no depth buffer there) */
			C3D_DepthTest(false, GPU_ALWAYS, (GPU_WRITEMASK)(st->write_mask & GPU_WRITE_COLOR));
		else
			C3D_DepthTest(st->depth_test, (GPU_TESTFUNC)depth_func_rev(st->depth_func),
			              (GPU_WRITEMASK)((st->write_mask & GPU_WRITE_COLOR) | (st->depth_write ? GPU_WRITE_DEPTH : 0)));
		/* The stencil byte (the EFB is D24S8, cleared with the depth): marks a pass leaves for a later
		 * one (decomp patch 3ds-0086, the Shine's shadow seen from outside). A mark or unmark is
		 * written where the draw passes the depth test; the last pass draws where nothing is marked
		 * and clears the marks it finds, so the byte is 0 again after it. */
		switch (s_botOn ? PICA_STENCIL_OFF : st->stencil) {
		case PICA_STENCIL_MARK:
		case PICA_STENCIL_UNMARK:
			C3D_StencilTest(true, GPU_ALWAYS, st->stencil == PICA_STENCIL_MARK ? 1 : 0, 0xFF, 0xFF);
			C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
			break;
		case PICA_STENCIL_UNMARKED:
			C3D_StencilTest(true, GPU_NOTEQUAL, 1, 0xFF, 0xFF);
			C3D_StencilOp(GPU_STENCIL_ZERO, GPU_STENCIL_KEEP, GPU_STENCIL_KEEP);
			break;
		default: C3D_StencilTest(false, GPU_ALWAYS, 0, 0xFF, 0); break;
		}
		if (s_botOn && s_hudLayer) {
			/* Into the HUD's layer: its alpha the coverage the screen gets (premultiplied: over the map,
			 * colour + map * (1 - alpha)). Alpha is written whatever the game asks; a blended draw adds
			 * its own over what is there, an opaque one covers. */
			C3D_DepthTest(false, GPU_ALWAYS, (GPU_WRITEMASK)((st->write_mask & GPU_WRITE_COLOR) | GPU_WRITE_ALPHA));
			if (st->blend) {
				C3D_AlphaBlend((GPU_BLENDEQUATION)st->blend_eq, GPU_BLEND_ADD, (GPU_BLENDFACTOR)st->blend_src,
				               (GPU_BLENDFACTOR)st->blend_dst, GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA);
				C3D_BlendingColor(st->blend_color);
			} else {
				C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_CONSTANT_ALPHA, GPU_ZERO);
				C3D_BlendingColor(0xFF000000);
			}
		} else if (st->blend) {
			C3D_AlphaBlend((GPU_BLENDEQUATION)st->blend_eq, (GPU_BLENDEQUATION)st->blend_aeq, (GPU_BLENDFACTOR)st->blend_src,
			               (GPU_BLENDFACTOR)st->blend_dst, (GPU_BLENDFACTOR)st->blend_asrc, (GPU_BLENDFACTOR)st->blend_adst);
			C3D_BlendingColor(st->blend_color);
		} else
			C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	}
	s_last = *st;
	s_last_valid = 1;
}

void pica_draw_triangles(const PicaVtx* verts, const uint16_t* idx, uint32_t nidx, const PicaState* st)
{
	const uint32_t same = s_sameOff ? 0 : pica_draw_same;
	pica_draw_same = 0;
	if (!s_in_frame || nidx == 0 || test_skips(SKIP_CPU)) return;
	apply_state(st, same);
	cpu_mode();
	set_buffer(verts, sizeof(PicaVtx), 5, 0x43210);
	s_frameDraws++;
	s_stat[ST_DRAW]++;
	s_fx[FX_CPU]++;
	C3D_DrawElements(GPU_TRIANGLES, (int)nidx, C3D_UNSIGNED_SHORT, idx);
	second_pass(GPU_TRIANGLES, (int)nidx, idx, st);
	gpu_check("CPU-path draw", NULL, nidx, st);
	maybe_split();
}

void pica_clear(uint32_t rgba, uint32_t depth24)
{
	s_clear_rgba = rgba;
	s_clear_depth = 0xFFFFFF - (depth24 & 0xFFFFFF);
	if (s_in_frame) {
		efb_clear();
		draw_on(game_rt());
		s_last_valid = 0;
		gpu_check("EFB clear", NULL, 0, NULL);
	} else {
		s_clear_pending = 1;
	}
}

void pica_clear_rect(float x, float y, float w, float h, uint32_t rgba, uint32_t depth24)
{
	if (!pica_init()) return;
	if (!s_in_frame) frame_begin();
	if (test_skips(SKIP_RECT)) return;
	s_fx[FX_RECT]++;
	s_fx[FX_RECT_PX] += (uint32_t)(w * h * ((float)s_efb->frameBuf.width / PICA_EFB_WIDTH) *
	                               ((float)s_efb->frameBuf.height / PICA_EFB_HEIGHT));
	PicaVtx* v;
	uint16_t* idx;
	uint32_t keep = s_dropped;
	int ok = pica_alloc(4, 6, &v, &idx);
	s_dropped = keep; /* not a game draw */
	if (!ok) return;
	const float z = (float)(depth24 & 0xFFFFFF) / 16777215.0f - 1.0f; /* (depth - 1) w, w = 1 */
	const float cx[4] = {x, x + w, x + w, x}, cy[4] = {y, y, y + h, y + h};
	for (int i = 0; i < 4; i++) {
		memset(&v[i], 0, sizeof v[i]);
		v[i].x = cx[i];
		v[i].y = cy[i];
		v[i].z = z;
		v[i].w = 1.0f;
	}
	static const uint16_t q[6] = {0, 1, 2, 0, 2, 3};
	memcpy(idx, q, sizeof q);
	C3D_TexEnv* env = C3D_GetTexEnv(0);
	C3D_TexEnvInit(env);
	C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, 0, 0);
	C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
	/* 0xRRGGBBAA -> the constant's 0xAABBGGRR */
	C3D_TexEnvColor(env, (rgba >> 24) | ((rgba >> 8) & 0xFF00) | ((rgba << 8) & 0xFF0000) | (rgba << 24));
	passthrough_from(1);
	if (s_botOn && s_botClip) /* (the bottom screen's HUD redrawn in part: pica_bottom_pass) */
		C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)s_botClipU0, (u32)s_botClipV0, (u32)s_botClipU1, (u32)s_botClipV1);
	else
		C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
	C3D_CullFace(GPU_CULL_NONE);
	C3D_AlphaTest(false, GPU_ALWAYS, 0);
	if (s_botOn) /* (no depth buffer there) */
		C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
	else
		C3D_DepthTest(true, GPU_ALWAYS, GPU_WRITE_ALL);
	C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	cpu_mode();
	set_buffer(v, sizeof(PicaVtx), 5, 0x43210);
	C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, idx);
	s_last_valid = 0;
	gpu_check("EFB rectangle clear", NULL, 6, NULL);
}

/* The GPU reads the rings from memory: write back what the CPU wrote since the last time. */
static void flush_rings(void)
{
	if (s_vused > s_vflushed) cache_flush(s_vring[s_half] + s_vflushed, s_vused - s_vflushed);
	if (s_iused > s_iflushed) cache_flush(s_iring[s_half] + s_iflushed, s_iused - s_iflushed);
	s_vflushed = s_vused;
	s_iflushed = s_iused;
}

void pica_efb_map_pass(float right, float bottom)
{
	/* Texel for texel where the texture has room, else as fine as it has. */
	const float kx = right > 0.0f ? fminf(1.0f, EFB_TEX_W / right) : 0.0f;
	const float ky = bottom > 0.0f ? fminf(1.0f, EFB_TEX_H / bottom) : 0.0f;
	if (kx > 0.0f && ky > 0.0f && right * kx > (float)(EFB_TEX_W - s_spareRows)) efb_spare_take();
	if (kx == s_mapKx && ky == s_mapKy) return;
	s_mapKx = kx > 0.0f && ky > 0.0f ? kx : 0.0f;
	s_mapKy = kx > 0.0f && ky > 0.0f ? ky : 0.0f;
	efb_proj_make();
	if (!s_ready) return;
	set_cpu_proj(&s_projEfb); /* the CPU path's projection uniform again */
	s_last_valid = 0;        /* the scissor again */
	if (s_in_frame) draw_on(game_rt());
}

/* A rectangle of the bottom screen's picture in its tiles: GX pixels (the 640x448 over the portrait
 * 240x320, as efb_proj_make's tilted projection lays them) to whole 8x8 tiles, 30 to a tile row. */
static int bottom_tiles(int slot, int* tu0, int* tv0, int* tu1, int* tv1)
{
	const int16_t* r = s_botRect[slot & 15];
	*tu0 = (240 - r[3] * 240 / 448) >> 3;
	*tu1 = (240 - r[1] * 240 / 448 + 7) >> 3;
	*tv0 = (320 - r[2] / 2) >> 3;
	*tv1 = (320 - r[0] / 2 + 7) >> 3;
	if (*tu0 < 0) *tu0 = 0;
	if (*tv0 < 0) *tv0 = 0;
	if (*tu1 > 30) *tu1 = 30;
	if (*tv1 > 40) *tv1 = 40;
	if (*tu1 < *tu0) *tu1 = *tu0;
	if (*tv1 < *tv0) *tv1 = *tv0;
	return *tu1 > *tu0 && *tv1 > *tv0 && (uint32_t)(*tu1 - *tu0) * (uint32_t)(*tv1 - *tv0) * 128u <= BOT_CACHE_BYTES;
}

int pica_bottom_lost(void)
{
	const int lost = s_botLost;
	if (lost) s_botLost = 0;
	return lost;
}

int pica_bottom_apart(int slotA, int slotB)
{
	int a[4], b[4];
	bottom_tiles(slotA, &a[0], &a[1], &a[2], &a[3]);
	bottom_tiles(slotB, &b[0], &b[1], &b[2], &b[3]);
	return a[2] <= b[0] || b[2] <= a[0] || a[3] <= b[1] || b[3] <= a[1];
}

int pica_bottom_rect(int slot, int x0, int y0, int x1, int y1)
{
	int16_t* r = s_botRect[slot & 15];
	r[0] = (int16_t)x0, r[1] = (int16_t)y0, r[2] = (int16_t)x1, r[3] = (int16_t)y1;
	int tu0, tv0, tu1, tv1;
	return s_botCache && bottom_tiles(slot, &tu0, &tv0, &tu1, &tv1);
}

/* The rectangle copied between the picture and the cache (save: into the cache), by the GPU in its
 * place in the frame: the draws queued so far go into the frame's queue first, as at its end. */
static void bottom_copy(int slot, int save)
{
	int tu0, tv0, tu1, tv1;
	if (!s_botCache || !bottom_tiles(slot, &tu0, &tv0, &tu1, &tv1)) return;
	if (s_ovl) {
		u32* buf;
		u32 size;
		if (C3Di_SplitFrame(&buf, &size)) GX_ProcessCommandList(buf, size * 4, GX_CMDLIST_FLUSH);
	} else {
		flush_rings();
		C3D_FrameSplit(GX_CMDLIST_FLUSH);
	}
	/* (the tile rows in memory run the other way from the scissor's rows: the last first) */
	/* (the layer: 32 tiles a row, 40 rows; its tiles as big, RGBA4 being 16 bits as RGB565) */
	const uint32_t rowTiles = s_hudLayer ? 32u : 30u, rows = 40u;
	const uint32_t width = (uint32_t)(tu1 - tu0) * 128u, gap = rowTiles * 128u - width;
	const uint32_t size = width * (uint32_t)(tv1 - tv0);
	uint8_t* pic = (uint8_t*)(s_hudLayer ? s_hudRT : s_bot)->frameBuf.colorBuf + ((rows - (uint32_t)tv1) * rowTiles + (uint32_t)tu0) * 128u;
	if (save)
		GX_TextureCopy((u32*)pic, GX_BUFFER_DIM(width >> 4, gap >> 4), (u32*)s_botCache,
		               GX_BUFFER_DIM(width >> 4, 0), size, 8);
	else
		GX_TextureCopy((u32*)s_botCache, GX_BUFFER_DIM(width >> 4, 0), (u32*)pic,
		               GX_BUFFER_DIM(width >> 4, gap >> 4), size, 8);
	draw_on(game_rt()); /* (the target again after the split) */
}

/* The HUD on the bottom screen (gx3ds_backend.cpp, settings.txt hud_screen), by mode:
 *  0: the draws that follow go back to the EFB;
 *  1: they go to the bottom screen's picture, cleared at its first draw of a frame;
 *  2: they go there over what it already shows (the HUD redrawn only where it changed);
 *  3: nothing drawn there this frame, and what it shows is kept (no clear, no transfer);
 *  4: the clip below ended;
 *  0x40 | slot, 0x80 | slot: the rectangle s_botRect[slot] saved to the cache, or put back from it;
 *  0xC0 | slot: the draws that follow kept inside s_botRect[slot] (whole tiles).
 * A frame that draws none there and keeps nothing clears it once (pica_present). */
void pica_bottom_pass(int mode)
{
	if (!pica_init()) return;
	if (mode && !s_bot) return;
	if ((mode & 0xC0) == 0xC0) {
		int tu0, tv0, tu1, tv1;
		bottom_tiles(mode & 15, &tu0, &tv0, &tu1, &tv1);
		s_botClip = 1;
		s_botClipU0 = tu0 * 8, s_botClipV0 = tv0 * 8, s_botClipU1 = tu1 * 8, s_botClipV1 = tv1 * 8;
		/* Cleared here, whole tiles (past the rectangle on every side, the clip bounding it), so
		 * that the game's own GX state is left as its draws expect. */
		if (s_botOn) {
			const int16_t* r = s_botRect[mode & 15];
			pica_clear_rect((float)(r[0] - 32), (float)(r[1] - 32), (float)(r[2] - r[0] + 64),
			                (float)(r[3] - r[1] + 64), s_hudLayer ? 0u : 0x000000FFu, 0);
		}
		s_last_valid = 0; /* (the scissor again) */
		return;
	}
	if (mode == 4) {
		s_botClip = 0;
		s_last_valid = 0;
		return;
	}
	if (mode & 0xC0) {
		if (s_botOn) bottom_copy(mode & 15, (mode & 0x40) != 0);
		return;
	}
	if (mode == 3) {
		s_botDrawn = 1;
		return;
	}
	const int on = mode != 0;
	if (on) s_botTouched = 1;
	if (on == s_botOn) return;
	if (!s_in_frame) frame_begin();
	s_botOn = on;
	efb_proj_make();
	set_cpu_proj(&s_projEfb);
	s_last_valid = 0;
	const int under = on && !s_botDrawn && mode == 1 && s_botUnder && !s_hudLayer;
	if (on && !s_botDrawn) {
		if (mode == 1) C3D_RenderTargetClear(s_hudLayer ? s_hudRT : s_bot, C3D_CLEAR_COLOR, 0, 0); /* (black in RGB565; the layer: see-through) */
		s_botDrawn = 1;
	}
	draw_on(game_rt());
	if (under) s_botUnder(), s_botPaint();
}

/* The map's draws on the bottom screen's picture (pica_set_bottom_under): n triangles' corners in its
 * pixels as the player sees it (320x240 from the top left), each corner's texture coordinates, the
 * texels times rgba (0xRRGGBBAA); t NULL: rgba alone. Blended over what is there by its alpha. */
static void bottom_tris(C3D_Tex* t, const float* xy, const float* uv, int n, uint32_t rgba, int premul);
void pica_bottom_tris(void* tex, const float* xy, const float* uv, int n, uint32_t rgba)
{
	bottom_tris((C3D_Tex*)tex, xy, uv, n, rgba, 0);
}
static void bottom_tris2(C3D_Tex* t, C3D_Tex* t1, const float* xy, const float* uv, const float* uv1, int n, uint32_t rgba, int premul);
static void bottom_tris(C3D_Tex* t, const float* xy, const float* uv, int n, uint32_t rgba, int premul)
{
	bottom_tris2(t, NULL, xy, uv, NULL, n, rgba, premul);
}
/* The map's goop (pica_bottom_tris2): t's colour times rgba's, where t1's red (a one-byte map, as an EFB
 * copy keeps it whatever its PICA format) reaches threshold at rgba's alpha, else nothing; t1 at its own
 * coordinates. Threshold below 0 (the water): t1's red a plain mask, times t's alpha and rgba's. */
static uint8_t s_bot2Threshold, s_bot2Soft, s_bot2Chan;
void pica_bottom_map_chan(int chan) { s_bot2Chan = (uint8_t)(chan & 3); }
/* tex1's map as an alpha operand: its own channel (goop_pack shares a texture between maps of a size) */
static GPU_TEVOP_A bot2_map_op(void)
{
	static const GPU_TEVOP_A op[4] = {GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_G, GPU_TEVOP_A_SRC_B, GPU_TEVOP_A_SRC_ALPHA};
	return op[s_bot2Chan];
}
void pica_bottom_tris2(void* tex, void* tex1, const float* xy, const float* uv, const float* uv1, int n, uint32_t rgba, int threshold)
{
	s_bot2Soft = threshold < 0; /* (no threshold: tex1 as a plain mask, times tex's alpha) */
	s_bot2Threshold = (uint8_t)(threshold < 0 ? 0 : threshold > 255 ? 255 : threshold);
	bottom_tris2((C3D_Tex*)tex, (C3D_Tex*)tex1, xy, uv, uv1, n, rgba, 0);
}
int pica_tex_map_chan(PicaTex* t)
{
	return t && t->chan1 ? t->chan1 - 1 : 0;
}
void* pica_tex_c3d(PicaTex* t)
{
	return !t ? NULL : t->vram && t->vready ? &t->vtex : &t->tex;
}
/* The map always samples its mask linear: a game draw that bound the same texture (a native goop map,
 * bound by the goop pass on a GPU frame) leaves its own filter on it, and nearest made the outline blocky. */
static C3D_Tex* bot2_map_linear(C3D_Tex* t1)
{
	static C3D_Tex m;
	m = *t1;
	C3D_TexSetFilter(&m, GPU_LINEAR, GPU_LINEAR);
	return &m;
}
static void bottom_tris2(C3D_Tex* t, C3D_Tex* t1, const float* xy, const float* uv, const float* uv1, int n, uint32_t rgba, int premul)
{
	if (!s_botOn || n <= 0) return;
	PicaVtx* v;
	uint16_t* idx;
	uint32_t keep = s_dropped;
	int ok = pica_alloc(n * 3, n * 3, &v, &idx);
	s_dropped = keep; /* not a game draw */
	if (!ok) return;
	/* (the HUD's GX pixels, 640x448 over the screen's 320x240) */
	const float kx = 640.0f / 320.0f, ky = 448.0f / 240.0f;
	for (int i = 0; i < n * 3; i++) {
		memset(&v[i], 0, sizeof v[i]);
		v[i].x = xy[i * 2] * kx;
		v[i].y = xy[i * 2 + 1] * ky;
		v[i].z = -1.0f;
		v[i].w = 1.0f;
		if (uv) v[i].tc[0][0] = uv[i * 2], v[i].tc[0][1] = uv[i * 2 + 1];
		if (uv1) v[i].tc[1][0] = uv1[i * 2], v[i].tc[1][1] = uv1[i * 2 + 1];
		v[i].rgba[0] = v[i].rgba[1] = v[i].rgba[2] = v[i].rgba[3] = 255;
		idx[i] = (uint16_t)i;
	}
	C3D_TexEnv* env = C3D_GetTexEnv(0);
	C3D_TexEnvInit(env);
	C3D_TexEnvColor(env, (rgba >> 24) | ((rgba >> 8) & 0xFF00) | ((rgba << 8) & 0xFF0000) | (rgba << 24));
	int stages = 1;
	if (t && t1 && s_bot2Soft) {
		/* soft: t's colour times rgba's, alpha t's alpha x t1's red x rgba's */
		C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_CONSTANT, 0);
		C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
		C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_TEXTURE1, 0);
		C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_SRC_ALPHA, bot2_map_op(), 0);
		C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
		C3D_TexEnv* e1 = C3D_GetTexEnv(1);
		C3D_TexEnvInit(e1);
		C3D_TexEnvColor(e1, (rgba >> 24) | ((rgba >> 8) & 0xFF00) | ((rgba << 8) & 0xFF0000) | (rgba << 24));
		C3D_TexEnvSrc(e1, C3D_RGB, GPU_PREVIOUS, 0, 0);
		C3D_TexEnvFunc(e1, C3D_RGB, GPU_REPLACE);
		C3D_TexEnvSrc(e1, C3D_Alpha, GPU_PREVIOUS, GPU_CONSTANT, 0);
		C3D_TexEnvFunc(e1, C3D_Alpha, GPU_MODULATE);
		static C3D_Tex rep;
		rep = *t;
		C3D_TexSetWrap(&rep, GPU_REPEAT, GPU_REPEAT);
		C3D_TexBind(0, &rep);
		C3D_TexBind(1, bot2_map_linear(t1));
		stages = 2;
	} else if (t && t1) {
		/* a hard edge: (red - threshold) x 4 x 4 (full 16 steps past it), then times the alpha asked */
		C3D_TexEnvColor(env, 0x00FFFFFFu | ((uint32_t)s_bot2Threshold << 24));
		C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_CONSTANT, 0);
		C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
		C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE1, GPU_CONSTANT, 0);
		C3D_TexEnvOpAlpha(env, bot2_map_op(), GPU_TEVOP_A_SRC_ALPHA, 0);
		C3D_TexEnvFunc(env, C3D_Alpha, GPU_SUBTRACT);
		C3D_TexEnvScale(env, C3D_Alpha, GPU_TEVSCALE_4);
		C3D_TexEnv* e1 = C3D_GetTexEnv(1);
		C3D_TexEnvInit(e1);
		C3D_TexEnvSrc(e1, C3D_Both, GPU_PREVIOUS, 0, 0);
		C3D_TexEnvFunc(e1, C3D_Both, GPU_REPLACE);
		C3D_TexEnvScale(e1, C3D_Alpha, GPU_TEVSCALE_4);
		C3D_TexEnv* e2 = C3D_GetTexEnv(2);
		C3D_TexEnvInit(e2);
		C3D_TexEnvColor(e2, (rgba >> 24) | ((rgba >> 8) & 0xFF00) | ((rgba << 8) & 0xFF0000) | (rgba << 24));
		C3D_TexEnvSrc(e2, C3D_Both, GPU_PREVIOUS, GPU_CONSTANT, 0);
		C3D_TexEnvFunc(e2, C3D_Both, GPU_MODULATE);
		stages = 3;
		/* the surface repeats across the map (its coordinates past 1): a copy of its settings wraps,
		 * the renderer's own as the world's draws set them */
		static C3D_Tex rep;
		rep = *t;
		C3D_TexSetWrap(&rep, GPU_REPEAT, GPU_REPEAT);
		C3D_TexBind(0, &rep);
		C3D_TexBind(1, bot2_map_linear(t1));
	} else if (t) {
		C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_CONSTANT, 0);
		C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
		C3D_TexBind(0, t);
	} else {
		C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, 0, 0);
		C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
	}
	passthrough_from(stages);
	C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
	C3D_CullFace(GPU_CULL_NONE);
	C3D_AlphaTest(false, GPU_ALWAYS, 0);
	C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
	C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, premul ? GPU_ONE : GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA, GPU_ZERO, GPU_ONE);
	cpu_mode();
	set_buffer(v, sizeof(PicaVtx), 5, 0x43210);
	C3D_DrawElements(GPU_TRIANGLES, n * 3, C3D_UNSIGNED_SHORT, idx);
	s_last_valid = 0;
	s_bot2Chan = 0;
}

void pica_efb_uv(float x, float y, float* s, float* t)
{
	/* u across the picture, v up from its bottom row; stored sideways (EFB_TEX_H) */
	const float u = x * efb_kx(), v = efb_top() - y * efb_ky();
	*s = (EFB_TEX_H - v) * (1.0f / EFB_TEX_H);
	*t = u * (1.0f / EFB_TEX_W);
}

/* An EFB-copy texture's memory in the copies' region: a gap there, else textures lent it that no
 * frame the GPU may still be drawing reads give it back now (the least worth first). */
static void* copy_arena_alloc(uint32_t bytes, PicaTex* t)
{
	if (!s_copyRegion || s_npent + 1 >= POOL_MAX) return NULL;
	const uint32_t size = pool_round(bytes);
	void* p = NULL;
	/* Small copies from the region's top, large ones (a goop map's 256 or 512 KB) from its bottom
	 * (#154): a new stage's first small copies are made while the stage before's still hold their
	 * places (freed two frame starts on), and placed first-fit they were left scattered over the
	 * region once those went, its largest gap 444 KB, so Pianta Village's goop map on a second
	 * visit got no 512 KB and a smaller texture. */
	int gi = -1;
	uint32_t gat = 0;
	for (int i = 0; i <= s_npent; i++) {
		uint32_t at = i ? pool_end(i - 1) : 0, lim = i < s_npent ? s_pent[i].off : s_poolSize;
		if (at >= s_copyHi) break;
		if (lim > s_copyHi) lim = s_copyHi;
		if (at < s_copyLo) at = s_copyLo;
		if (lim <= at || lim - at < size) continue;
		gi = i;
		gat = size < COPY_SMALL ? lim - size : at;
		if (size >= COPY_SMALL) break; /* large: the lowest gap; small: the highest */
	}
	if (gi >= 0) p = pool_put(gi, gat, size, t, 1);
	if (!p) p = pool_copy_take(bytes, t, s_copyLo, s_copyHi);
	if (!p) return NULL;
	t->copyPool = 1;
	t->copyRegion = 1;
	s_copyBytes += size;
	if (s_copyBytes > s_copyBytesPeak) s_copyBytesPeak = s_copyBytes;
	return p;
}

/* A new stage (GX3DS_NewStage): the textures lent the copies' region give it back (freed two frame
 * starts on), so the stage's copies find it whole; lent again only once they are made. */
void pica_vram_new_stage(void)
{
	s_lendBackReq = 1;
	s_spareLend = s_spareKept = 0; /* (lent again SPARE_WAIT frames on: efb_spare_frame) */
	s_spareFrom = s_frameNo + SPARE_WAIT;
}
/* At a frame start: lent once the stage has gone SPARE_WAIT frames without needing them. */
static void efb_spare_frame(void)
{
	if (!s_spareLend && !s_spareKept && s_spareBytes && (int32_t)(s_frameNo - s_spareFrom) >= 0) s_spareLend = 1;
}
/* A map pass draws on the EFB's spare rows: the vertex segments there go, now (see s_spareAt). */
static void efb_spare_take(void)
{
	s_spareKept = 1;
	if (!s_spareLend) return;
	s_spareLend = 0;
	s_spareTakes++;
	for (int i = 0; i < VM_SEGS; i++)
		if (s_vs[i].pg >= 0 && efb_spare_has(s_vs[i].vram)) vm_seg_drop(i);
	fprintf(stderr, "[pica] the EFB's spare rows taken back for a map pass (%lu KB of vertex copies there)\n",
	        (unsigned long)(s_spareUsed >> 10));
}
static void copy_region_take_back(void)
{
	s_lendBackFrame = s_frameNo;
	for (int i = 0; i < s_npent && s_pent[i].off < s_copyHi; i++) {
		if (s_pent[i].off < s_copyLo) continue;
		if (s_pent[i].copy == 2) { /* resident vertices lent it too */
			if (vm_drop_at(s_pent[i].off)) s_vmGaveCopies++;
			continue;
		}
		PicaTex* v = s_pent[i].t;
		if (!v || s_pent[i].copy) continue;
		if (!vram_drop_later(v)) return; /* (its list full: the rest next frame) */
		v->vtryFrame = s_frameNo;
		s_vramMoved++;
	}
	s_lendBackReq = 0;
}
/* KB of the copies' region holding textures. */
uint32_t pica_copy_region_lent_kb(void)
{
	uint32_t b = 0;
	for (int i = 0; i < s_npent && s_pent[i].off < s_copyHi; i++)
		if (((s_pent[i].t && !s_pent[i].copy) || s_pent[i].copy == 2) && s_pent[i].off >= s_copyLo) b += s_pent[i].size;
	return b >> 10;
}

static void copy_tex_mem_free(PicaTex* t)
{
	if (t->copyRegion) {
		s_copyBytes -= pool_round(t->bytes);
		t->copyRegion = 0;
	}
	if (t->tex.data && t->copyLinear) {
		LIN_LOCK();
		linearFree(t->tex.data);
		LIN_UNLOCK();
		t->copyLinear = 0;
	} else if (t->tex.data && t->copyPool) {
		pool_free(t->tex.data);
		t->copyPool = 0;
	} else if (t->tex.data) {
		vramFree(t->tex.data);
	}
	t->tex.data = NULL;
}

/* The nearest power of two to v (by ratio), 8 to max. */
static uint32_t near_pow2(float v, uint32_t max)
{
	uint32_t p = 8;
	while (p < max && v > (float)p * 1.41421356f) p <<= 1;
	return p;
}

void pica_copy_tex_layout(float x, float y, float w, float h, int half, int exact, float yscale, uint16_t* tw,
                          uint16_t* th, float win[4])
{
	const float kx = efb_kx(), ky = efb_ky() / yscale;
	if (exact) {
		/* The rectangle's EFB texels as they are, in a window of the EFB texture of power-of-two
		 * sides: drawn back into the EFB and copied again, it comes back unchanged. */
		int tx0 = (int)(x * kx), ty0 = (int)(y * ky);
		int tx1 = (int)ceilf((x + w) * kx), ty1 = (int)ceilf((y + h) * ky);
		tx1 = tx1 > efb_vw() ? efb_vw() : tx1;
		ty1 = ty1 > efb_vh() ? efb_vh() : ty1;
		uint32_t pw = 8, ph = 8;
		while ((int)pw < tx1 - tx0 && pw < EFB_TEX_W) pw <<= 1;
		while ((int)ph < ty1 - ty0 && ph < EFB_TEX_H) ph <<= 1;
		if (tx0 + (int)pw > EFB_TEX_W) tx0 = EFB_TEX_W - (int)pw;
		if (ty0 + (int)ph > EFB_TEX_H) ty0 = EFB_TEX_H - (int)ph;
		*tw = (uint16_t)pw;
		*th = (uint16_t)ph;
		win[0] = tx0 / kx;
		win[1] = ty0 / ky;
		win[2] = pw / kx;
		win[3] = ph / ky;
		return;
	}
	/* The rectangle stretched over the texture: at the EFB texture's resolution, or the GX copy's
	 * own size when smaller. */
	const float ew = w * kx, eh = h * ky;
	const float gw = half ? w * 0.5f : w, gh = half ? h * 0.5f : h;
	*tw = (uint16_t)near_pow2(ew < gw ? ew : gw, EFB_TEX_W);
	*th = (uint16_t)near_pow2(eh < gh ? eh : gh, EFB_TEX_H);
	win[0] = x;
	win[1] = y;
	win[2] = w;
	win[3] = h;
}

int pica_copy_tex_fits(const PicaTex* t, uint32_t tw, uint32_t th, int rgb565)
{
	return t && t->tex.width == tw && t->tex.height == th && (t->tex.fmt == GPU_RGB565) == (rgb565 != 0);
}
int pica_copy_tex_at_least(const PicaTex* t, uint32_t tw, uint32_t th, int rgb565)
{
	return t && t->tex.width >= tw && t->tex.height >= th && (t->tex.fmt == GPU_RGB565) == (rgb565 != 0);
}

static PicaTex* copy_tex_create(uint32_t tw, uint32_t th, int rgb565, int makeRoom);
PicaTex* pica_copy_tex_create(uint32_t tw, uint32_t th, int rgb565) { return copy_tex_create(tw, th, rgb565, 1); }
PicaTex* pica_copy_tex_try(uint32_t tw, uint32_t th, int rgb565) { return copy_tex_create(tw, th, rgb565, 0); }

/* goop_pack (on by default). A one-byte map's copy (the goop's R8) is drawn into an RGBA8 texture
 * with its value in all four channels, three bytes of every four the same: maps of one size share a
 * texture instead, a channel each, copied in through a colour write mask, sampled through combiner
 * operands that read their channel (unit_chans) and read back from it. Exact: each map keeps a
 * texture of its own size, so wrapping and filtering at its edges are as before, and the channel
 * holds the value every channel held. Ricco Harbor's two 512x256 maps take 512 KB of VRAM instead
 * of 1 MB, Bianco Hills' two 256x256 ones 256 KB instead of 512. */
static int s_goopPack = 1;
void pica_set_goop_pack(int on) { s_goopPack = on; }
#define MAX_PACKS 16
static PicaTex* s_packs[MAX_PACKS]; /* shared textures with a channel free or taken */
static uint32_t s_packViews, s_packShared;
PicaTex* pica_copy_tex_create_map(uint32_t tw, uint32_t th)
{
	if (!s_goopPack) return copy_tex_create(tw, th, 0, 1);
	PicaTex* b = NULL;
	int slot = -1;
	for (int i = 0; i < MAX_PACKS; i++) {
		PicaTex* p = s_packs[i];
		if (!p) {
			if (slot < 0) slot = i;
			continue;
		}
		if (!b && p->tex.width == tw && p->tex.height == th && p->packUsed != 0xF) b = p;
	}
	if (!b) {
		if (slot < 0) return copy_tex_create(tw, th, 0, 1);
		b = copy_tex_create(tw, th, 0, 1);
		if (!b) return NULL;
		s_packs[slot] = b;
		s_packShared++;
	}
	PicaTex* v = (PicaTex*)calloc(1, sizeof *v);
	if (!v) return NULL;
	int c = 0;
	while (b->packUsed & (1u << c)) c++;
	b->packUsed |= (uint8_t)(1u << c);
	v->tex = b->tex;
	v->rt = b->rt;
	v->bytes = b->bytes;
	v->fmt = b->fmt;
	v->copyLinear = b->copyLinear;
	v->copyPool = b->copyPool;
	v->copyRegion = b->copyRegion;
	v->pack = b;
	v->chan1 = (uint8_t)(c + 1);
	s_packViews++;
	return v;
}
/* (release_dead, two frame starts after the map was freed: no frame still draws with it) */
static void pack_release(PicaTex* v)
{
	PicaTex* b = v->pack;
	b->packUsed &= (uint8_t)~(1u << (v->chan1 - 1));
	s_packViews--;
	if (b->packUsed) return;
	for (int i = 0; i < MAX_PACKS; i++)
		if (s_packs[i] == b) s_packs[i] = NULL;
	s_packShared--;
	pica_tex_free(b);
}
void pica_goop_pack_stats(uint32_t* maps, uint32_t* textures)
{
	*maps = s_packViews;
	*textures = s_packShared;
}
static PicaTex* copy_tex_create(uint32_t tw, uint32_t th, int rgb565, int makeRoom)
{
	if (!pica_init()) return NULL;
	PicaTex* t = (PicaTex*)calloc(1, sizeof *t);
	if (!t) return NULL;
	const GPU_TEXCOLOR fmt = rgb565 ? GPU_RGB565 : GPU_RGBA8;
	const uint32_t bytes = tw * th * (rgb565 ? 2u : 4u);
	void* mem = copy_arena_alloc(bytes, t);
	if (!mem) mem = vramAlloc(bytes);
	if (!mem && (mem = pool_copy_alloc(bytes, t))) t->copyPool = 1;
	if (!mem) {
		/* No VRAM left (the arena full, the scene's textures in use). Not linear FCRAM: citro3d makes
		 * render targets in VRAM only (C3D_RenderTargetCreateFromTex returns none for other memory),
		 * so that fallback lost the copy every time, and draws sampling it read the destination's
		 * memory, which the GPU never wrote: on a console whatever the heap held there (Sirena Beach's
		 * Phantamanta tinted the screen by its alpha copy: noise in the manta's colour). The caller
		 * tries a smaller texture. Textures make room for it two frames on, and keep it clear.
		 * Logged once per size. */
		/* The copies' region back from the textures lent it, for this copy or the next. */
		s_copyQuietFrame = s_frameNo;
		if (pica_copy_region_lent_kb()) s_lendBackReq = 1;
		if (makeRoom) {
			if (bytes > s_copyShort) s_copyShort = bytes;
			s_copyShortFrame = s_frameNo;
			vram_make_room_later(bytes);
		}
		static uint32_t s_said[8];
		const uint32_t key = tw << 16 | th << 1 | (rgb565 ? 1u : 0u);
		int k = 0;
		while (k < 8 && s_said[k] && s_said[k] != key) k++;
		if (k < 8 && !s_said[k]) {
			s_said[k] = key;
			fprintf(stderr, "[pica] no VRAM for a %lux%lu EFB-copy texture (%lu KB free, arena %lu of %lu KB used)\n",
			        (unsigned long)tw, (unsigned long)th, (unsigned long)(vramSpaceFree() >> 10),
			        (unsigned long)(s_copyBytes >> 10), (unsigned long)(s_copyRegion >> 10));
		}
		free(t);
		return NULL;
	}
	/* A 2D texture's mode and filters as the EFB texture's, at mem. */
	t->tex = s_efbTex;
	t->tex.data = mem;
	t->tex.fmt = fmt;
	t->tex.size = bytes;
	t->tex.width = (u16)tw;
	t->tex.height = (u16)th;
	t->tex.lodParam = 0;
	t->rt = C3D_RenderTargetCreateFromTex(&t->tex, GPU_TEXFACE_2D, 0, -1);
	if (!t->rt) {
		copy_tex_mem_free(t);
		free(t);
		return NULL;
	}
	t->bytes = bytes;
	s_copyTexCount++;
	s_copyMadeSince = 1;
	s_copyQuietFrame = s_frameNo;
	return t;
}

void pica_copy_arena(uint32_t* usedKB, uint32_t* peakKB, uint32_t* totalKB)
{
	*usedKB = s_copyBytes >> 10;
	*peakKB = s_copyBytesPeak >> 10;
	*totalKB = s_copyRegion >> 10;
}

/* Draws the rectangle (x, y, w, h) of the EFB texture (EFB pixels) over the whole of the bound
 * target, as the present pass (the whole EFB) and EFB copies (their source rectangle) do.
 * alpha_one: alpha 1 instead of the EFB's (formats without alpha). */
static void draw_efb_quad_ch(int alpha_one, C3D_Tex* src, int chan, float x, float y, float w, float h);
static unsigned s_quadMask = GPU_WRITE_COLOR; /* the channels draw_efb_quad_ch writes (a packed map's: its own) */
static void draw_efb_quad(int alpha_one, C3D_Tex* src)
{
	draw_efb_quad_ch(alpha_one, src, -1, 0.0f, 0.0f, PICA_EFB_WIDTH, PICA_EFB_HEIGHT);
}

/* chan: -1 the texels as they are; 0-3 that channel (r, g, b, a) in all four, as GX reads a
 * one-channel copy (R8 or I8 as I8: intensity and alpha); 5 red in rgb and alpha kept (RA4,
 * RA8 as IA4, IA8). */
static void draw_efb_quad_ch(int alpha_one, C3D_Tex* src, int chan, float x, float y, float w, float h)
{
	PicaVtx* v;
	uint16_t* idx;
	uint32_t keep = s_dropped;
	int ok = pica_alloc(4, 6, &v, &idx);
	s_dropped = keep; /* not a game draw */
	if (!ok) return;
	static const float corners[4][2] = {{0, 0}, {PICA_EFB_WIDTH, 0}, {PICA_EFB_WIDTH, PICA_EFB_HEIGHT},
	                                    {0, PICA_EFB_HEIGHT}};
	for (int i = 0; i < 4; i++) {
		v[i].x = corners[i][0];
		v[i].y = corners[i][1];
		v[i].z = 0.0f;
		v[i].w = 1.0f;
		memset(v[i].tc, 0, sizeof v[i].tc);
		pica_efb_uv(x + corners[i][0] * (w / PICA_EFB_WIDTH), y + corners[i][1] * (h / PICA_EFB_HEIGHT), &v[i].tc[0][0],
		            &v[i].tc[0][1]);
		if (src != &s_efbTex && src != &s_efbDepthTex) { /* (a copy shown in its place, s_view: upright) */
			const float ts = v[i].tc[0][0];
			v[i].tc[0][0] = v[i].tc[0][1];
			v[i].tc[0][1] = 1.0f - ts;
		}
		v[i].rgba[0] = v[i].rgba[1] = v[i].rgba[2] = v[i].rgba[3] = 255;
		if (s_presentDither) { /* the pattern once every 8 of the top screen's pixels */
			v[i].tc[1][0] = corners[i][0] * (400.0f / 8.0f / PICA_EFB_WIDTH);
			v[i].tc[1][1] = corners[i][1] * (240.0f / 8.0f / PICA_EFB_HEIGHT);
		}
	}
	static const uint16_t q[6] = {0, 1, 2, 0, 2, 3};
	memcpy(idx, q, sizeof q);

	C3D_TexEnv* env = C3D_GetTexEnv(0);
	C3D_TexEnvInit(env);
	C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, 0, 0);
	C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
	if (alpha_one) {
		C3D_TexEnvColor(env, 0xFFFFFFFF);
		C3D_TexEnvSrc(env, C3D_Alpha, GPU_CONSTANT, 0, 0);
	} else {
		C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, 0, 0);
	}
	C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
	if (chan >= 0 && chan <= 3) {
		static const int rgbOp[4] = {GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_G, GPU_TEVOP_RGB_SRC_B, GPU_TEVOP_RGB_SRC_ALPHA};
		static const int aOp[4] = {GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_G, GPU_TEVOP_A_SRC_B, GPU_TEVOP_A_SRC_ALPHA};
		if (chan == 3 && alpha_one) { /* alpha of an EFB without one: 1 */
			C3D_TexEnvSrc(env, C3D_Both, GPU_CONSTANT, 0, 0);
		} else {
			C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
			C3D_TexEnvOpRgb(env, (GPU_TEVOP_RGB)rgbOp[chan], 0, 0);
			C3D_TexEnvOpAlpha(env, (GPU_TEVOP_A)aOp[chan], 0, 0);
		}
	} else if (chan == 5) {
		C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_R, 0, 0);
	} else if (src == &s_efbDepthTex) { /* stored 1 - depth: each byte complemented back */
		C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_ONE_MINUS_SRC_COLOR, 0, 0);
		C3D_TexEnvOpAlpha(env, GPU_TEVOP_A_ONE_MINUS_SRC_ALPHA, 0, 0);
	}
	if (s_presentDither) { /* (pica_present, screen_bits = 16) the pattern added, centred on 0.5 */
		C3D_TexEnv* e1 = C3D_GetTexEnv(1);
		C3D_TexEnvInit(e1);
		C3D_TexEnvSrc(e1, C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, 0);
		C3D_TexEnvFunc(e1, C3D_RGB, GPU_ADD_SIGNED);
		C3D_TexEnvSrc(e1, C3D_Alpha, GPU_PREVIOUS, 0, 0);
		C3D_TexEnvFunc(e1, C3D_Alpha, GPU_REPLACE);
		passthrough_from(2);
		C3D_TexBind(1, &s_ditherTex);
	} else {
		passthrough_from(1);
	}
	C3D_TexBind(0, src);
	C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
	C3D_CullFace(GPU_CULL_NONE);
	C3D_AlphaTest(false, GPU_ALWAYS, 0);
	C3D_DepthTest(false, GPU_ALWAYS, (GPU_WRITEMASK)s_quadMask);
	C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	/* The quad over the whole target, whatever the game draws' mapping (a map pass's differs; the
	 * present's own, onto the top screen, stays). */
	const C3D_Mtx* proj = s_cpuProj;
	if (proj == &s_projEfb) set_cpu_proj(&s_projQuad);
	cpu_mode();
	set_buffer(v, sizeof(PicaVtx), 5, 0x43210);
	C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, idx);
	set_cpu_proj(proj);
	s_last_valid = 0;
}

void pica_efb_copy_to_ch(PicaTex* dst, int alpha_one, int chan, const float win[4], float yscale)
{
	if (!dst || !dst->rt || !pica_init()) return;
	const float x = win[0], y = win[1], w = win[2], h = win[3];
	dst->wx = x;
	dst->wy = y;
	dst->ww = w;
	dst->wh = h;
	if (!s_in_frame) frame_begin();
	if (test_skips(SKIP_COPY)) return;
	s_fx[FX_COPY]++;
	s_fx[FX_COPY_PX] += (uint32_t)dst->rt->frameBuf.width * dst->rt->frameBuf.height;
	/* A draw pass, not a texture copy: it stays in the frame's command list (no CPU wait) and
	 * can fix alpha, as the GameCube's copy does for EFB formats without alpha. */
	draw_on(dst->rt);
	if (dst->chan1) s_quadMask = 1u << (dst->chan1 - 1); /* GPU_WRITE_RED << channel */
	draw_efb_quad_ch(alpha_one, &s_efbTex, chan, x, y / yscale, w, h / yscale);
	s_quadMask = GPU_WRITE_COLOR;
	draw_on(game_rt());
	{
		char what[96];
		snprintf(what, sizeof what, "EFB copy into texture %p (%ux%u, fmt %d)", (void*)dst, dst->tex.width,
		         dst->tex.height, (int)dst->tex.fmt);
		gpu_check(what, NULL, 6, NULL);
	}
	s_copies++;
	if (s_nFrameCopies < MAX_VIEW_COPIES) s_frameCopies[s_nFrameCopies++] = dst;
}

void pica_efb_depth_copy_to(PicaTex* dst, const float win[4], float yscale)
{
	if (!dst || !dst->rt || !pica_init()) return;
	const float x = win[0], y = win[1], w = win[2], h = win[3];
	dst->wx = x;
	dst->wy = y;
	dst->ww = w;
	dst->wh = h;
	if (!s_in_frame) frame_begin();
	if (test_skips(SKIP_COPY)) return;
	s_fx[FX_COPY]++;
	s_fx[FX_COPY_PX] += (uint32_t)dst->rt->frameBuf.width * dst->rt->frameBuf.height;
	draw_on(dst->rt);
	draw_efb_quad_ch(0, &s_efbDepthTex, -1, x, y / yscale, w, h / yscale);
	draw_on(game_rt());
	s_copies++;
	if (s_nFrameCopies < MAX_VIEW_COPIES) s_frameCopies[s_nFrameCopies++] = dst;
}

static int s_presentHide;
void pica_present_hide(int on) { s_presentHide = on != 0; }

/* With the HUD's layer: the bottom screen made each frame, the map and the layer over it (the layer
 * only if the HUD was drawn or kept this frame). The layer's texel for the screen's pixel (x, y) is
 * where the HUD's tilted projection put it: (240 - y, 320 - x), in its 240x320 corner. */
static void hud_composite(void)
{
	s_botOn = 1;
	efb_proj_make();
	set_cpu_proj(&s_projEfb);
	s_last_valid = 0;
	draw_on(s_bot);
	C3D_RenderTargetClear(s_bot, C3D_CLEAR_COLOR, 0, 0);
	if (s_botPaint) s_botPaint();
	if (s_botDrawn) {
		const float xy[12] = {0, 0, 320, 0, 320, 240, 0, 0, 320, 240, 0, 240};
		float uv[12];
		for (int i = 0; i < 6; i++) uv[i * 2] = (240.0f - xy[i * 2 + 1]) / 256.0f, uv[i * 2 + 1] = (320.0f - xy[i * 2]) / 512.0f;
		bottom_tris(&s_hudTex, xy, uv, 2, 0xFFFFFFFFu, 1);
	}
	s_botOn = 0;
	efb_proj_make();
	set_cpu_proj(&s_projEfb);
	s_last_valid = 0;
}

/* The bottom screen at a frame's end. */
static void present_bottom(void)
{
	if (s_botOn) pica_bottom_pass(0); /* (a HUD pass the frame ended in) */
	if (s_hudLayer) {
		const int mapChanged = s_botUnder ? s_botUnder() : 0;
		const int changed = mapChanged || s_botTouched || s_botDrawn != s_botComposedLayer || s_botComposeForce;
		s_botTouched = 0;
		if (!s_botSkip || changed) {
			hud_composite();
			s_botComposedLayer = s_botDrawn, s_botComposeForce = 0, s_botComposed++;
		} else {
			s_botSkipped++;
		}
		if (s_botSkip && s_botComposed + s_botSkipped >= 150) {
			fprintf(stderr, "[pica] bottom screen: %lu of %lu frames unchanged, not drawn or handed over\n",
			        (unsigned long)s_botSkipped, (unsigned long)(s_botComposed + s_botSkipped));
			s_botComposed = s_botSkipped = 0;
		}
		if (!s_botDrawn && s_botShown) s_botLost = 1; /* (the HUD drawn whole when it comes back) */
		s_botShown = s_botDrawn;
		s_botDrawn = 0;
		return;
	}
	/* A frame that drew nothing on the bottom screen after one that did: cleared, once (the movies,
	 * the title: no HUD left behind). */
	if (s_bot && !s_botDrawn && s_botShown) {
		C3D_RenderTargetClear(s_bot, C3D_CLEAR_COLOR, 0, 0); /* (black in RGB565) */
		s_bot->used = true;
		s_botLost = 1;
	}
	s_botShown = s_botDrawn;
	s_botDrawn = 0;
}

/* Stereo: the left eye's picture on the top screen; the frame stays open, the right eye drawn next
 * into the same EFB (cleared by the caller) and put on the right-eye target by pica_present. */
void pica_present_left(void)
{
	if (!pica_init() || !pica_stereo_ready()) return;
	if (!s_in_frame) frame_begin();
	present_bottom();
	if (s_aspect43 && !s_presentHide) C3D_RenderTargetClear(s_top, C3D_CLEAR_COLOR, 0, 0);
	draw_on(s_top);
	set_cpu_proj(&s_projTop);
	if (!s_presentHide && !test_skips(SKIP_PRESENT)) draw_efb_quad(1, &s_efbTex);
	/* The draws so far into the frame's queue now: the EFB's clear for the right eye (pica_clear,
	 * next) is a GPU fill queued at once, and ran before them, blanking the left eye's picture. */
	flush_rings(); /* (their vertices, before the GPU reads them) */
	if (s_ovl) {
		u32* buf;
		u32 size;
		if (C3Di_SplitFrame(&buf, &size)) GX_ProcessCommandList(buf, size * 4, GX_CMDLIST_FLUSH);
	} else {
		C3D_FrameSplit(GX_CMDLIST_FLUSH);
	}
	if (s_topShared) {
		/* The left eye's picture to its buffer now: queued after the draws above, it runs before
		 * the right eye's present pass draws over s_top (the GPU takes its queue in order). */
		if (!test_skips(SKIP_XFER))
			GX_DisplayTransfer((u32*)s_top->frameBuf.colorBuf, GX_BUFFER_DIM(240, 400), (u32*)s_scrBuf[0],
			                   GX_BUFFER_DIM(240, 400), DISPLAY_TRANSFER_FLAGS);
		s_leftSent = 1;
	}
	/* The right eye's CPU-path draws (particles, a copy's clearing rectangle) back on the EFB's
	 * projection: left on the top screen's (rotated), they landed turned and out of place. */
	set_cpu_proj(&s_projEfb);
	s_last_valid = 0;
	s_eyeR = 1;
}

void pica_present(void)
{
	if (!pica_init()) return;
	if (!s_in_frame) frame_begin();

	s_endTimed = 1;
	s_endT = svcGetSystemTick();
	if (!s_eyeR) present_bottom(); /* (the right eye's draws leave the bottom screen out) */
	/* The EFB texture as one quad over the whole top screen (4:3: its middle, the sides cleared). A
	 * hidden frame (pica_present_hide: a stage's warm-up) leaves the top screen's picture as it was. */
	C3D_RenderTarget* const top = s_eyeR && s_topR ? s_topR : s_top;
	s_eyeR = 0;
	if (s_aspect43 && !s_presentHide) C3D_RenderTargetClear(top, C3D_CLEAR_COLOR, 0, 0); /* (black in RGB8: 0x000000FF is blue) */
	draw_on(top);
	set_cpu_proj(&s_projTop);
	C3D_Tex* show = &s_efbTex;
	if (s_view > 0 && s_view <= s_nLastFrameCopies) show = &s_lastFrameCopies[s_view - 1]->tex;
	s_presentDither = s_scr16 && s_ditherOk && s_dither;
	if (!s_presentHide && !test_skips(SKIP_PRESENT)) draw_efb_quad(1, show);
	s_presentDither = 0;
	end_mark(PICA_END_PASS);
	/* No ring flush: the frame's end writes back the whole linear heap (ovl_frame_end, and
	 * C3D_FrameEnd(0) without overlap), rings included. Flushed again here by range, the ring's
	 * 0.5-1 MB took 3-4 ms; the whole heap takes about 1 (Delfino Airstrip, 17 Oct). */
	s_vflushed = s_vused;
	s_iflushed = s_iused;
	end_mark(PICA_END_RINGS);
	memcpy(s_lastFrameCopies, s_frameCopies, sizeof s_frameCopies);
	s_nLastFrameCopies = s_nFrameCopies;
	s_nFrameCopies = 0;
	{
		const uint32_t used = cmd_words_used();
		if (used > s_cmdPeakWords) s_cmdPeakWords = used;
	}
	s_where = "waiting for the GPU to finish the frame's earlier parts";
	drain_parts();
	end_mark(PICA_END_PARTS);
	s_where = "C3D_FrameEnd (submitting the frame)";
	frame_end();
	if (!s_ovl) end_mark(PICA_END_SUBMIT);
	s_endTimed = 0;
	s_where = "between frames (game code)";
	s_frameDraws = 0;
	s_checkFramesInc();
	s_in_frame = 0;
	s_last_valid = 0;
	s_clear_pending = 1; /* the GameCube clears the EFB as it copies it out */
}

/* EFB copy readback. The CPU reads some copies back (the goop map: TPollutionLayer reads its
 * R8 copy to tell where the floor is polluted), but copies live in VRAM snapshots. A copy asked
 * for here is fetched into linear memory by a GPU transfer queued after its frame's draws
 * (overlapped frames only), and once that frame has finished, converted to the GX tiled layout
 * of a one-byte format (8x4 texel tiles) and written to the copy's destination: two frames
 * late. Several copies to one destination in a frame: the last one is written. */
typedef struct {
	PicaTex* tex;
	uint8_t* dest;
	uint16_t dw, dh, tilesPerRow;
	uint8_t chan; /* 0-3: r, g, b, a; 4: luminance; 6: depth (Z24X8); 7: depth left raw */
	uint16_t tw, th; /* the copy texture's size (RGBA8) */
	float x, y, w, h; /* the source rectangle, EFB pixels */
	float wx, wy, ww, wh; /* the texture's EFB window (its latest copy's) */
	uint8_t* buf;
	/* The part of the texture fetched into buf (readback_region): 8x8 tiles from column tc0 and row
	 * tr0, ncols across and nrows down, buf's tile rows ncols * 256 bytes apart. */
	uint16_t tc0, tr0, ncols, nrows;
	volatile uint32_t* done; /* set to doneVal once written (pica_efb_readback_flag), else NULL */
	uint32_t doneVal;
	uint32_t tag; /* pica_efb_readback_tag, 0: none */
	/* Packed (readback_pack_draw): the texels drawn four to a pixel into pack, an RGBA8 target, its
	 * pixel X on row Y holding texels pu0 + 4X .. pu0 + 4X + 3 of memory row pv0 + Y, first in
	 * memory first; fetched instead of the copy texture, a quarter of the bytes. */
	PicaTex* pack;
	uint16_t pu0, pv0;
	/* By tile (readback_tiles_draw): mask, one pixel a tile of pack, non-zero where pack differs
	 * from its slot's last pack; fetched into mbuf. Converted by tile only if that last pack is the
	 * one the destination last took in whole (seq follows it). */
	PicaTex* mask;
	uint8_t* mbuf;
	int8_t slot;
	uint32_t seq;
	uint8_t full; /* converted whole: the destination's memory was written since its last readback */
	/* (pica_efb_readback_rect) The part of the copy's source rectangle, in GX EFB pixels, the frame's
	 * map pass may have changed: the draws after the map's own last copy drawn back (rok), else unknown. */
	uint8_t rok, nrect;
	int16_t rlo, rhi; /* the draw-back changes the texels above rlo and below rhi */
	float rr[16][4];
	/* (pica_efb_readback_native) Written in the PICA's own L8 layout (8x8 tiles, Morton order, rows
	 * from the bottom) into dest, an npw x nph texture the GPU samples as it is (#283), not GX's. */
	uint16_t npw, nph;
} Readback;
/* Readbacks a frame: one per goop map copied (and a peek or a Z copy). Noki Bay's first episode
 * copies ten maps a frame, its two floors last; with room for eight those were never read back, so
 * the goop drew cleaned (from the copies) while the game, reading memory, still found it there:
 * Mario slipped and the goop still spawned enemies. */
#define MAX_READBACK 32
#define RB_MAX_W 1024 /* GX copies are at most 1024 wide */
/* Asked for this frame, queued with the frame the GPU runs, arrived (to convert) */
static Readback s_rbCur[MAX_READBACK], s_rbRun[MAX_READBACK], s_rbArrived[MAX_READBACK];
static int s_nrbCur, s_nrbRun, s_nrbArrived;
static uint32_t s_rbDone, s_rbSkipped, s_rbFull_said;
/* A readback's buffer (#228): when linear memory is full the texture pack's read-ahead gives way
 * first (as for textures, tex_init); a readback still without one is dropped, and said. */
static uint32_t s_rbDropped, s_rbDroppedSaid;
static uint8_t* rb_buf_alloc(uint32_t size)
{
	LIN_LOCK();
	uint8_t* p = (uint8_t*)linearAlloc(size);
	LIN_UNLOCK();
	if (!p && s_linRelief && s_linRelief(size)) {
		LIN_LOCK();
		p = (uint8_t*)linearAlloc(size);
		LIN_UNLOCK();
	}
	if (p) return p;
	s_rbDropped++;
	if (s_rbDroppedSaid < 8) {
		s_rbDroppedSaid++;
		fprintf(stderr, "[pica] readback dropped: no linear memory for %lu bytes (%lu dropped so far)\n", (unsigned long)size,
		        (unsigned long)s_rbDropped);
	}
	return NULL;
}
static void rb_buf_free(uint8_t* p)
{
	LIN_LOCK();
	linearFree(p);
	LIN_UNLOCK();
}

/* Readback packing (#79). The convert's cost on a New 3DS follows the bytes fetched, not the order
 * they are read in (a convert reading the tiles in order was no faster): Pianta Village's
 * 512x512 goop map fetched 512 KB of RGBA8 for one byte a texel, 7.2 ms of the render thread a
 * frame. So the GPU first draws the map's channel four texels to a pixel into a quarter-width
 * target, which is fetched instead. In the target's 8x8 tiles two neighbouring pixels are 8
 * bytes in a row: one row of a GX tile, copied whole. Only readbacks that take the texture's
 * columns one for one (the goop maps' exact copies); the others are fetched as they are. */
static int rb_u(const Readback* r, int x);
static int rb_v(const Readback* r, int y);
static int s_rbPack = 1;
void pica_set_readback_pack(int on) { s_rbPack = on != 0; }
/* readback_tiles (#79, on by default). A goop map changes every frame in some stages (Pianta
 * Village's enemies add goop, Delfino Plaza's statue goop is pasted again each frame), but only a
 * little of it: 0.1-1.7% of its 32-byte tiles in Azahar logs. The CPU's share of a readback (the
 * cache invalidate and the convert of the packed texels, Pianta's 5.1 ms a frame on a console)
 * follows the bytes it reads. So the GPU also compares each pack with the map's last one and
 * shrinks the difference to one pixel a pack tile (readback_tiles_draw), the render thread reads
 * that mask first and converts only the tiles it flags: the others already hold the same texels in
 * the game's memory. Exact: the comparison is texel for texel, and a tile is left only when the
 * last pack was converted into memory in whole or by its own flags, with nothing written there
 * since (pica_efb_readback_full). */
static int s_rbTiles = 1;
void pica_set_readback_tiles(int on) { s_rbTiles = on != 0; }
static int s_rbSlot = -1; /* rb_pack_target's slot */
static int s_rbRectCheck; /* (testing, pica_set_readback_rect_check) */
/* The next readback's changed rectangle (gx3ds_backend.cpp, at a map pass's copy): with it a map is
 * converted only in the pack tiles the rectangle reaches, and the GPU's comparison (readback_tiles_draw)
 * is left out. ok 0: not known. */
#define RB_RECTS 16
static int s_rbRectNextOk, s_rbRectNextN, s_rbRectNextLo, s_rbRectNextHi;
static float s_rbRectNext[RB_RECTS][4];
void pica_efb_readback_rect(int ok, const float* rects, int n, int lo, int hi)
{
	s_rbRectNextOk = ok;
	if (n > RB_RECTS) n = RB_RECTS;
	s_rbRectNextN = ok ? n : 0;
	if (ok && n) memcpy(s_rbRectNext, rects, sizeof(float) * 4 * (size_t)n);
	s_rbRectNextLo = lo, s_rbRectNextHi = hi;
}
/* Only maps 512 texels wide or more (a pack 128 pixels wide): there the convert is what costs
 * (Pianta Village's 512x512 map, 2.5 ms a frame on a console). On a 256x256 map the comparison's
 * GPU passes and target switches cost about as much as they save, and Delfino Plaza is limited by
 * its GPU: by tile, it took 0.4 ms a frame longer (console A/B, two runs). */
#define RB_TILES_MIN_PW 128
/* A new stage's frame (pica_readback_stage_sweep): the second pack targets, masks and scratch are
 * made only 2 s on, once the stage's textures have taken their VRAM (made with its first frames,
 * they kept 272 KB of Pianta Village's textures in FCRAM). */
static uint32_t s_rbStageFrame;
static uint32_t s_rbTilesDone, s_rbTilesAll, s_rbTileReads, s_rbWholeReads;
#define RB_PACKS 16
static struct {
	const void* dest;
	PicaTex* t;
	uint32_t used; /* s_frameNo */
	/* By tile (#79): the pack before t (other), drawn as seq - 1; t is drawn as seq; the
	 * destination holds pack applied (its seq) in whole; mask is t's difference from other. */
	PicaTex* other;
	PicaTex* mask;
	uint32_t seq, otherSeq, applied;
	/* (pica_efb_readback_rect) The pack tiles holding a texel the map's draw-back changes (above
	 * actLo, below actHi) in the memory as of pack actSeq: a bit a tile, 128 to a row. */
	uint32_t actSeq;
	int16_t actLo, actHi;
	uint32_t act[128][4];
} s_rbPacks[RB_PACKS];
static void rb_slot_free(int i)
{
	pica_tex_free(s_rbPacks[i].t);
	if (s_rbPacks[i].other) pica_tex_free(s_rbPacks[i].other);
	if (s_rbPacks[i].mask) pica_tex_free(s_rbPacks[i].mask);
	s_rbPacks[i].t = s_rbPacks[i].other = s_rbPacks[i].mask = NULL;
	s_rbPacks[i].seq = s_rbPacks[i].otherSeq = s_rbPacks[i].applied = 0;
}
static uint32_t pow2_at_least(uint32_t n)
{
	uint32_t p = 8;
	while (p < n) p <<= 1;
	return p;
}
/* A pack target of pw x ph for dest: its own from earlier frames, or a new one (the one unused
 * longest given up, or one unused for a few seconds: another stage's maps). */
static PicaTex* rb_pack_target(const void* dest, uint32_t pw, uint32_t ph)
{
	int slot = -1;
	for (int i = 0; i < RB_PACKS; i++)
		if (s_rbPacks[i].t && s_rbPacks[i].used + 300 < s_frameNo) {
			rb_slot_free(i);
			s_rbPacks[i].dest = NULL;
		}
	for (int i = 0; i < RB_PACKS && slot < 0; i++)
		if (s_rbPacks[i].dest == dest) slot = i;
	if (slot >= 0 && s_rbPacks[slot].t &&
	    (s_rbPacks[slot].t->tex.width != pw || s_rbPacks[slot].t->tex.height != ph))
		rb_slot_free(slot);
	if (slot < 0) {
		for (int i = 0; i < RB_PACKS && slot < 0; i++)
			if (!s_rbPacks[i].t) slot = i;
		if (slot < 0) {
			slot = 0;
			for (int i = 1; i < RB_PACKS; i++)
				if (s_rbPacks[i].used < s_rbPacks[slot].used) slot = i;
			if (s_rbPacks[slot].used == s_frameNo) return NULL; /* all in use this frame */
			rb_slot_free(slot);
		}
	}
	/* By tile: this pack drawn into the target not drawn last, so the last one stays to compare
	 * with. Without room for a second target, one as before. */
	if (s_rbTiles && s_rbPacks[slot].t && s_rbPacks[slot].dest == dest && pw >= (s_rbRectCheck ? 32u : RB_TILES_MIN_PW) && ph >= 64 &&
	    s_frameNo > s_rbStageFrame + 120) {
		if (!s_rbPacks[slot].other) s_rbPacks[slot].other = copy_tex_create(pw, ph, 0, 0);
		if (s_rbPacks[slot].other) {
			PicaTex* const last = s_rbPacks[slot].t;
			s_rbPacks[slot].t = s_rbPacks[slot].other;
			s_rbPacks[slot].other = last;
			s_rbPacks[slot].otherSeq = s_rbPacks[slot].seq;
		}
	}
	if (!s_rbPacks[slot].t) {
		s_rbPacks[slot].t = copy_tex_create(pw, ph, 0, 0);
		if (!s_rbPacks[slot].t) {
			s_rbPacks[slot].dest = NULL; /* (copy_tex_create logs it, once a size) */
			return NULL;
		}
	}
	if (s_rbPacks[slot].dest != dest) {
		s_rbPacks[slot].seq = s_rbPacks[slot].otherSeq = s_rbPacks[slot].applied = 0;
		if (s_rbPacks[slot].other) {
			pica_tex_free(s_rbPacks[slot].other);
			s_rbPacks[slot].other = NULL;
		}
	}
	s_rbPacks[slot].dest = dest;
	s_rbPacks[slot].used = s_frameNo;
	s_rbPacks[slot].seq++;
	s_rbSlot = slot;
	return s_rbPacks[slot].t;
}
/* Draws a readback's texels into its pack target, if it takes the texture's columns one for one.
 * Four quads over the target, one per byte of a pixel (write masks: RGBA8 is stored A, B, G, R,
 * so texel k goes to alpha, blue, green, red), each sampling the map's channel nearest at the
 * texel centres: pixel X of pass k reads column pu0 + 4X + k, row Y reads memory row pv0 + Y (the
 * PICA stores row t = 1 first: memory row v is at t = 1 - (v + 0.5) / th). */
/* Scratch targets for readback_tiles_draw, shared by size: each is drawn and read within one map's
 * passes, which the GPU runs in order. Given back when unused for a few seconds. */
#define RB_SCRATCH 8
static struct { PicaTex* t; uint32_t used; } s_rbScratch[RB_SCRATCH];
static PicaTex* rb_scratch(uint32_t w, uint32_t h)
{
	int free_ = -1;
	for (int i = 0; i < RB_SCRATCH; i++) {
		PicaTex* t = s_rbScratch[i].t;
		if (t && s_rbScratch[i].used + 300 < s_frameNo) {
			pica_tex_free(t);
			s_rbScratch[i].t = t = NULL;
		}
		if (t && t->tex.width == w && t->tex.height == h) {
			s_rbScratch[i].used = s_frameNo;
			return t;
		}
		if (!t && free_ < 0) free_ = i;
	}
	if (free_ < 0) return NULL;
	s_rbScratch[free_].t = copy_tex_create(w, h, 0, 0);
	s_rbScratch[free_].used = s_frameNo;
	return s_rbScratch[free_].t;
}
/* A new stage (gx3ds_backend.cpp, stageSweep): the pack targets, masks and scratch targets not used
 * in this frame (the stages before's), freed now instead of after 300 frames: the new stage loads its textures and
 * copies first (Pianta Village's 512x256 map's copy found no VRAM when Bianco Hills' were kept). */
void pica_readback_stage_sweep(void)
{
	s_rbStageFrame = s_frameNo;
	for (int i = 0; i < RB_PACKS; i++)
		if (s_rbPacks[i].t && s_rbPacks[i].used != s_frameNo) {
			rb_slot_free(i);
			s_rbPacks[i].dest = NULL;
		}
	for (int i = 0; i < RB_SCRATCH; i++)
		if (s_rbScratch[i].t && s_rbScratch[i].used != s_frameNo) {
			pica_tex_free(s_rbScratch[i].t);
			s_rbScratch[i].t = NULL;
		}
}
/* One quad over the whole of dst, units 0 and 1 sampling the whole of a and b (memory row 0 at
 * t = 1, as readback_pack_draw). op 0: a - b, op 1: b - a added to dst (the two make |a - b| a
 * channel), each scaled 64 times so any difference is at least 64; op 2: a filtered, each pixel
 * the mean of a 2x2 block, scaled 4 times so a block with one non-zero texel stays non-zero. */
static int rb_quad(PicaTex* dst, C3D_Tex* a, C3D_Tex* b, int op, float dy0, float dy1, float sr0, float sr1)
{
	PicaVtx* v;
	uint16_t* idx;
	const uint32_t keep = s_dropped;
	const int ok = pica_alloc(4, 6, &v, &idx);
	s_dropped = keep; /* not a game draw */
	if (!ok) return 0;
	/* dst rows dy0..dy1 and source rows sr0..sr1, as fractions of each one's height */
	const float ya = dy0 * PICA_EFB_HEIGHT, yb = dy1 * PICA_EFB_HEIGHT;
	const float corners[4][2] = {{0, ya}, {PICA_EFB_WIDTH, ya}, {PICA_EFB_WIDTH, yb}, {0, yb}};
	for (int i = 0; i < 4; i++) {
		v[i].x = corners[i][0];
		v[i].y = corners[i][1];
		v[i].z = 0.0f;
		v[i].w = 1.0f;
		memset(v[i].tc, 0, sizeof v[i].tc);
		v[i].tc[0][0] = v[i].tc[1][0] = i == 1 || i == 2 ? 1.0f : 0.0f;
		v[i].tc[0][1] = v[i].tc[1][1] = i >= 2 ? 1.0f - sr1 : 1.0f - sr0;
		v[i].rgba[0] = v[i].rgba[1] = v[i].rgba[2] = v[i].rgba[3] = 255;
	}
	static const uint16_t q[6] = {0, 1, 2, 0, 2, 3};
	memcpy(idx, q, sizeof q);
	draw_on(dst->rt);
	const u32 pa = a->param, pb = b ? b->param : 0;
	C3D_TexSetFilter(a, op == 2 ? GPU_LINEAR : GPU_NEAREST, op == 2 ? GPU_LINEAR : GPU_NEAREST);
	C3D_TexSetWrap(a, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	C3D_TexBind(0, a);
	if (b) {
		C3D_TexSetFilter(b, GPU_NEAREST, GPU_NEAREST);
		C3D_TexSetWrap(b, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
		C3D_TexBind(1, b);
	}
	C3D_TexEnv* env = C3D_GetTexEnv(0);
	C3D_TexEnvInit(env);
	int next = 1;
	if (op == 2) {
		C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
		C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
		C3D_TexEnvScale(env, C3D_Both, GPU_TEVSCALE_4);
	} else {
		C3D_TexEnvSrc(env, C3D_Both, op == 0 ? GPU_TEXTURE0 : GPU_TEXTURE1, op == 0 ? GPU_TEXTURE1 : GPU_TEXTURE0, 0);
		C3D_TexEnvFunc(env, C3D_Both, GPU_SUBTRACT);
		C3D_TexEnvScale(env, C3D_Both, GPU_TEVSCALE_4);
		for (; next < 3; next++) {
			C3D_TexEnv* e = C3D_GetTexEnv(next);
			C3D_TexEnvInit(e);
			C3D_TexEnvSrc(e, C3D_Both, GPU_PREVIOUS, 0, 0);
			C3D_TexEnvFunc(e, C3D_Both, GPU_REPLACE);
			C3D_TexEnvScale(e, C3D_Both, GPU_TEVSCALE_4);
		}
	}
	passthrough_from(next);
	C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
	C3D_CullFace(GPU_CULL_NONE);
	C3D_AlphaTest(false, GPU_ALWAYS, 0);
	C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
	if (op == 1) C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ONE, GPU_ONE, GPU_ONE);
	else C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	set_cpu_proj(&s_projQuad);
	cpu_mode();
	set_buffer(v, sizeof(PicaVtx), 5, 0x43210);
	C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, idx);
	a->param = pa;
	if (b) b->param = pb;
	return 1;
}
/* readback_tiles: the pack just drawn (slot's t) against the one before it (other), shrunk to one
 * pixel a pack tile into the slot's mask (pw / 8 x ph / 8), in strips of 64 rows so the scratch
 * targets stay small (Pianta Village's 128x512 pack: 32 KB, not 256): |t - other| (scratch d),
 * then three 2x2 means (scratch, scratch, the strip's 8 rows of the mask). */
#define RB_STRIP 64
static PicaTex* readback_tiles_draw(int slot)
{
	PicaTex* t = s_rbPacks[slot].t;
	PicaTex* o = s_rbPacks[slot].other;
	if (!s_rbTiles || !t || !o || !s_rbPacks[slot].otherSeq || s_rbPacks[slot].otherSeq + 1 != s_rbPacks[slot].seq)
		return NULL;
	const uint32_t pw = t->tex.width, ph = t->tex.height;
	if (!s_rbPacks[slot].mask) s_rbPacks[slot].mask = copy_tex_create(pw / 8, ph / 8, 0, 0);
	PicaTex* m = s_rbPacks[slot].mask;
	PicaTex* d = rb_scratch(pw, RB_STRIP);
	PicaTex* h1 = rb_scratch(pw / 2, RB_STRIP / 2);
	PicaTex* h2 = rb_scratch(pw / 4, RB_STRIP / 4);
	if (!m || !d || !h1 || !h2) return NULL;
	const C3D_Mtx* proj = s_cpuProj;
	int ok = 1;
	for (uint32_t y = 0; y < ph && ok; y += RB_STRIP) {
		const float r0 = (float)y / ph, r1 = (float)(y + RB_STRIP) / ph;
		ok = rb_quad(d, &t->tex, &o->tex, 0, 0, 1, r0, r1) && rb_quad(d, &t->tex, &o->tex, 1, 0, 1, r0, r1) &&
		     rb_quad(h1, &d->tex, NULL, 2, 0, 1, 0, 1) && rb_quad(h2, &h1->tex, NULL, 2, 0, 1, 0, 1) &&
		     rb_quad(m, &h2->tex, NULL, 2, r0, r1, 0, 1);
	}
	set_cpu_proj(proj);
	s_last_valid = 0;
	draw_on(game_rt());
	gpu_check("readback tiles", NULL, 6, NULL);
	return ok ? m : NULL;
}

static void readback_pack_draw(Readback* r)
{
	r->pack = NULL;
	r->mask = NULL;
	r->slot = -1;
	r->seq = 0;
	if (!s_rbPack || r->chan > 3 || r->dw % 8 || r->dw > RB_MAX_W || !s_in_frame || test_skips(SKIP_COPY)) return;
	const int u0 = rb_u(r, 0);
	for (int x = 1; x < r->dw; x++)
		if (rb_u(r, x) != u0 + x) return;
	const int va = rb_v(r, 0), vb = rb_v(r, r->dh - 1);
	const int v0 = va < vb ? va : vb, rows = (va < vb ? vb - va : va - vb) + 1;
	const uint32_t pw = pow2_at_least((uint32_t)r->dw / 4), ph = pow2_at_least((uint32_t)rows);
	if (ph > 1024) return;
	s_rbSlot = -1;
	PicaTex* pk = rb_pack_target(r->dest, pw, ph);
	if (!pk) return;
	r->pack = pk;
	r->slot = (int8_t)s_rbSlot;
	r->seq = s_rbSlot >= 0 ? s_rbPacks[s_rbSlot].seq : 0;
	r->pu0 = (uint16_t)u0;
	r->pv0 = (uint16_t)v0;

	C3D_Tex* src = &r->tex->tex;
	const u32 param = src->param;
	C3D_TexSetFilter(src, GPU_NEAREST, GPU_NEAREST);
	C3D_TexSetWrap(src, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	draw_on(pk->rt);
	static const int rgbOp[4] = {GPU_TEVOP_RGB_SRC_R, GPU_TEVOP_RGB_SRC_G, GPU_TEVOP_RGB_SRC_B, GPU_TEVOP_RGB_SRC_ALPHA};
	static const int aOp[4] = {GPU_TEVOP_A_SRC_R, GPU_TEVOP_A_SRC_G, GPU_TEVOP_A_SRC_B, GPU_TEVOP_A_SRC_ALPHA};
	static const unsigned mask[4] = {GPU_WRITE_ALPHA, GPU_WRITE_BLUE, GPU_WRITE_GREEN, GPU_WRITE_RED};
	const C3D_Mtx* proj = s_cpuProj;
	const float tw = src->width, th = src->height;
	for (int k = 0; k < 4; k++) {
		PicaVtx* v;
		uint16_t* idx;
		const uint32_t keep = s_dropped;
		const int ok = pica_alloc(4, 6, &v, &idx);
		s_dropped = keep; /* not a game draw */
		if (!ok) break;
		/* The quad's corners are pixel edges: column X's centre X + 0.5 samples u0 + 4X + k + 0.5. */
		const float s0 = ((float)u0 + k - 1.5f) / tw, s1 = ((float)u0 + k - 1.5f + 4.0f * pw) / tw;
		const float t0 = 1.0f - (float)v0 / th, t1 = 1.0f - ((float)v0 + ph) / th;
		static const float corners[4][2] = {{0, 0}, {PICA_EFB_WIDTH, 0}, {PICA_EFB_WIDTH, PICA_EFB_HEIGHT},
		                                    {0, PICA_EFB_HEIGHT}};
		for (int i = 0; i < 4; i++) {
			v[i].x = corners[i][0];
			v[i].y = corners[i][1];
			v[i].z = 0.0f;
			v[i].w = 1.0f;
			memset(v[i].tc, 0, sizeof v[i].tc);
			v[i].tc[0][0] = i == 1 || i == 2 ? s1 : s0;
			v[i].tc[0][1] = i >= 2 ? t1 : t0;
			v[i].rgba[0] = v[i].rgba[1] = v[i].rgba[2] = v[i].rgba[3] = 255;
		}
		static const uint16_t q[6] = {0, 1, 2, 0, 2, 3};
		memcpy(idx, q, sizeof q);
		C3D_TexEnv* env = C3D_GetTexEnv(0);
		C3D_TexEnvInit(env);
		C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, 0, 0);
		C3D_TexEnvOpRgb(env, (GPU_TEVOP_RGB)rgbOp[r->chan], 0, 0);
		C3D_TexEnvOpAlpha(env, (GPU_TEVOP_A)aOp[r->chan], 0, 0);
		C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
		passthrough_from(1);
		C3D_TexBind(0, src);
		C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
		C3D_CullFace(GPU_CULL_NONE);
		C3D_AlphaTest(false, GPU_ALWAYS, 0);
		C3D_DepthTest(false, GPU_ALWAYS, (GPU_WRITEMASK)mask[k]);
		C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
		set_cpu_proj(&s_projQuad);
		cpu_mode();
		set_buffer(v, sizeof(PicaVtx), 5, 0x43210);
		C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, idx);
	}
	set_cpu_proj(proj);
	src->param = param;
	s_last_valid = 0;
	draw_on(game_rt());
	gpu_check("readback pack", NULL, 6, NULL);
	if (r->slot >= 0 && (!r->rok || s_rbRectCheck)) r->mask = readback_tiles_draw(r->slot);
}

static uint16_t s_rbNativeW, s_rbNativeH; /* pica_efb_readback_native, for the next readback */
void pica_efb_readback_native(int pw, int ph)
{
	s_rbNativeW = (uint16_t)pw, s_rbNativeH = (uint16_t)ph;
}
void pica_efb_readback(PicaTex* t, void* dest, int dw, int dh, int tilesPerRow, int chan, float x, float y, float w,
                       float h)
{
	const uint16_t npw = s_rbNativeW, nph = s_rbNativeH;
	s_rbNativeW = s_rbNativeH = 0;
	if (!t || !dest || dw <= 0 || dh <= 0 || w <= 0 || h <= 0 || t->tex.fmt != GPU_RGBA8 || t->ww <= 0 || t->wh <= 0)
		return;
	if (!s_ovl) {
		if (!s_rbSkipped++) fprintf(stderr, "[pica] EFB copy readback needs overlapped frames: skipped\n");
		return;
	}
	Readback* r = NULL;
	for (int i = 0; i < s_nrbCur; i++)
		if (s_rbCur[i].dest == dest) r = &s_rbCur[i];
	if (!r) {
		if (s_nrbCur == MAX_READBACK) {
			if (!s_rbFull_said++) fprintf(stderr, "[pica] more than %d EFB copy readbacks in a frame: the rest skipped\n", MAX_READBACK);
			return;
		}
		r = &s_rbCur[s_nrbCur++];
	}
	r->tex = t;
	r->dest = (uint8_t*)dest;
	r->dw = (uint16_t)dw;
	r->dh = (uint16_t)dh;
	r->tilesPerRow = (uint16_t)tilesPerRow;
	/* A packed map's value is in its channel only (every channel held it, so luminance too). */
	r->chan = (uint8_t)(t->chan1 && chan <= 4 ? t->chan1 - 1 : chan);
	r->tw = t->tex.width;
	r->th = t->tex.height;
	r->x = x;
	r->y = y;
	r->w = w;
	r->h = h;
	r->wx = t->wx;
	r->wy = t->wy;
	r->ww = t->ww;
	r->wh = t->wh;
	r->buf = NULL;
	r->done = NULL;
	r->doneVal = 0;
	r->tag = 0;
	r->mbuf = NULL;
	r->full = 0;
	r->rok = (uint8_t)s_rbRectNextOk;
	r->nrect = (uint8_t)s_rbRectNextN;
	r->rlo = (int16_t)s_rbRectNextLo, r->rhi = (int16_t)s_rbRectNextHi;
	if (r->nrect) memcpy(r->rr, s_rbRectNext, sizeof(float) * 4 * r->nrect);
	s_rbRectNextOk = 0;
	r->npw = npw, r->nph = nph;
	if (npw) { /* (fetched whole and converted straight: no pack, no tiles) */
		r->pack = NULL, r->mask = NULL, r->slot = -1, r->seq = 0, r->rok = 0;
		return;
	}
	readback_pack_draw(r);
}
/* The destination's memory was written since its last readback (the stage set it up again): this
 * one converted whole. */
void pica_efb_readback_full(const void* dest)
{
	for (int i = 0; i < s_nrbCur; i++)
		if (s_rbCur[i].dest == (const uint8_t*)dest) s_rbCur[i].full = 1;
}

/* What each map's readbacks wrote, as a hash: a goop map drawn from its own last copy with the
 * same draws as the frame before, and copied out the same as the frame before, is the same every
 * frame those draws stay the same (gx3ds_backend.cpp, mapSame). */
#define RB_SAME_MAX 32
typedef struct {
	const uint8_t* dest;
	uint64_t hash;
	uint32_t tag;
	int same;
} RbSame;
static RbSame s_rbSame[RB_SAME_MAX];
static int s_nrbSame;
/* Each readback destination's change number: moved once a readback has been written into it, for
 * what the GX thread works out from that memory and keeps while it stays (the goop counters). The
 * memory changes otherwise only when the game sets it up, at a stage's start. */
/* Each also keeps a count of its memory's byte values (hist), kept up to date as readbacks change
 * bytes (rb_put8): the goop counters take it rather than counting a map again whenever a few of
 * its texels changed (Pianta Village's 512x512 map: ~2.4 ms of the GX thread a frame, every frame,
 * as its enemies goop the ground). Counted from the memory itself when first read back, after a
 * new stage (the game sets the maps up then) and every RB_HIST_RECOUNT readbacks (anything the
 * game wrote into it itself is then counted). hseq is odd while it changes. */
#define RB_GEN_MAX 32
#define RB_HIST_RECOUNT 120
static struct {
	const uint8_t* dest;
	uint32_t bytes;
	volatile uint32_t gen;
	volatile uint32_t hseq;
	uint32_t hstage, hreads;
	uint8_t hvalid;
	uint32_t hist[256];
} s_rbGen[RB_GEN_MAX];
static uint32_t s_rbGenNext = 1, s_rbGenSlot;
static volatile uint32_t s_rbHistStage = 1;
static uint32_t* s_rbHist; /* the histogram the readback being converted keeps up to date, or NULL */
static uint32_t s_rbHistScans;
void pica_readback_new_stage(void) { s_rbHistStage++; }
static int rb_slot(const uint8_t* dest, uint32_t bytes)
{
	for (int i = 0; i < RB_GEN_MAX; i++)
		if (s_rbGen[i].dest == dest && s_rbGen[i].bytes == bytes) return i;
	const int i = (int)(s_rbGenSlot++ % RB_GEN_MAX);
	s_rbGen[i].hseq++;
	s_rbGen[i].gen = 0;
	__dmb();
	s_rbGen[i].dest = dest;
	s_rbGen[i].bytes = bytes;
	s_rbGen[i].hvalid = 0;
	__dmb();
	s_rbGen[i].hseq++;
	return i;
}
static void rb_written(const uint8_t* dest, uint32_t bytes)
{
	__dmb(); /* its texels before its number */
	const int i = rb_slot(dest, bytes);
	s_rbGen[i].gen = s_rbGenNext++;
}
int pica_readback_hist(const void* p, uint32_t bytes, uint32_t gen, uint32_t out[256])
{
	for (int i = 0; i < RB_GEN_MAX; i++) {
		if (s_rbGen[i].dest != (const uint8_t*)p || s_rbGen[i].bytes != bytes) continue;
		const uint32_t s1 = s_rbGen[i].hseq;
		__dmb();
		if ((s1 & 1) || !s_rbGen[i].hvalid || s_rbGen[i].hstage != s_rbHistStage || s_rbGen[i].gen != gen ||
		    s_rbGen[i].dest != (const uint8_t*)p)
			return 0;
		memcpy(out, s_rbGen[i].hist, sizeof s_rbGen[i].hist);
		__dmb();
		if (s_rbGen[i].hseq != s1) return 0;
		uint32_t sum = 0;
		for (int v = 0; v < 256; v++) sum += out[v];
		return sum == bytes;
	}
	return 0;
}
/* The newest number of a readback written into any part of [p, p + bytes) (they only grow). */
uint32_t pica_readback_gen(const void* p, uint32_t bytes)
{
	const uint8_t* lo = (const uint8_t*)p;
	uint32_t g = 0;
	for (int i = 0; i < RB_GEN_MAX; i++) {
		const uint32_t gi = s_rbGen[i].gen;
		__dmb();
		const uint8_t* d = s_rbGen[i].dest;
		if (d && d < lo + bytes && lo < d + s_rbGen[i].bytes && gi > g) g = gi;
	}
	return g;
}

void pica_efb_readback_tag(const void* dest, uint32_t tag)
{
	for (int i = 0; i < s_nrbCur; i++)
		if (s_rbCur[i].dest == (const uint8_t*)dest) s_rbCur[i].tag = tag;
}
int pica_efb_readback_same(const void* dest, uint32_t* tag)
{
	for (int i = 0; i < s_nrbSame; i++)
		if (s_rbSame[i].dest == (const uint8_t*)dest) {
			*tag = s_rbSame[i].tag;
			return s_rbSame[i].same;
		}
	return 0;
}
/* As rb_same_note, with the answer known from the tile mask: no tile flagged, the same as the last. */
static void rb_same_known(const Readback* r, int same)
{
	static uint64_t s_unique = 0x9E3779B97F4A7C15ull;
	RbSame* e = NULL;
	for (int i = 0; i < s_nrbSame && !e; i++)
		if (s_rbSame[i].dest == r->dest) e = &s_rbSame[i];
	if (!e) {
		if (s_nrbSame >= RB_SAME_MAX) return;
		e = &s_rbSame[s_nrbSame++];
		e->dest = r->dest;
		e->tag = 0;
		e->same = 0;
		same = 0;
	}
	e->same = same && e->tag && e->tag + 1 == r->tag;
	if (!same) e->hash = s_unique++; /* a later hashed readback never matches it */
	e->tag = r->tag;
}
static void rb_same_note(const Readback* r, uint32_t bytes)
{
	/* 64-bit FNV-1a over words (the bytes are whole 32-byte tiles) */
	uint64_t h = 14695981039346656037ull;
	const uint32_t* w = (const uint32_t*)r->dest;
	for (uint32_t k = 0; k < bytes / 4; k++) h = (h ^ w[k]) * 1099511628211ull;
	RbSame* e = NULL;
	for (int i = 0; i < s_nrbSame && !e; i++)
		if (s_rbSame[i].dest == r->dest) e = &s_rbSame[i];
	if (!e) {
		if (s_nrbSame < RB_SAME_MAX) e = &s_rbSame[s_nrbSame++];
		else { /* the oldest tag gives way */
			e = &s_rbSame[0];
			for (int i = 1; i < s_nrbSame; i++)
				if (s_rbSame[i].tag < e->tag) e = &s_rbSame[i];
		}
		e->dest = r->dest;
		e->tag = 0;
		e->same = 0;
		e->hash = ~h;
	}
	e->same = e->tag && e->tag + 1 == r->tag && e->hash == h;
	e->hash = h;
	e->tag = r->tag;
}
void pica_efb_readback_flag(PicaTex* t, void* dest, int dw, int dh, int tilesPerRow, int chan, float x, float y,
                            float w, float h, volatile uint32_t* done, uint32_t doneVal)
{
	const int n = s_nrbCur;
	pica_efb_readback(t, dest, dw, dh, tilesPerRow, chan, x, y, w, h);
	for (int i = 0; i < s_nrbCur; i++)
		if (s_rbCur[i].dest == (uint8_t*)dest && (i >= n || s_rbCur[i].tex == t)) {
			s_rbCur[i].done = done;
			s_rbCur[i].doneVal = doneVal;
		}
}

/* The source texel column (row) the readback samples for destination column x (row y): the
 * same arithmetic as readback_rows and readback_rows_z24. */
static int rb_u(const Readback* r, int x)
{
	const int u = (int)((r->x + (x + 0.5f) * (r->w / r->dw) - r->wx) * (r->tw / r->ww));
	return u < 0 ? 0 : u > r->tw - 1 ? r->tw - 1 : u;
}
static int rb_v(const Readback* r, int y)
{
	const int v = (int)((r->y + (y + 0.5f) * (r->h / r->dh) - r->wy) * (r->th / r->wh));
	return v < 0 ? 0 : v > r->th - 1 ? r->th - 1 : v;
}
/* Only the tiles the readback samples are fetched: an exact copy's texture is a power of two
 * around its EFB rectangle, which with a reduced render size is a part of it (Bianco Hills' goop
 * map, 256x256 at 400x240: about 160x137 of the 256x256 texture's texels), and the fetch's
 * size is what the GPU transfers, the render thread invalidates and the convert reads from. The
 * sampled columns and rows are monotonic in x and y, so the ends bound them. */
/* What a raw depth readback's destination starts with: the copy's layout, so the game thread can
 * decode the few points it wants (pica_rb_raw_z24) instead of the render thread converting every
 * texel (Sirena Beach's sun check: a 128x112 depth window a frame, for a handful of peeks). The
 * magic's first byte is never 0xFF, which a converted Z24X8 buffer always starts with. */
#define RB_RAW_MAGIC 0x5A574152u /* "RAWZ" */
typedef struct {
	uint32_t magic;
	uint16_t dw, dh, tw, th, tc0, tr0, ncols, pad;
	float x, y, w, h, wx, wy, ww, wh;
} RbRawHdr;
static int s_rbFull; /* the whole texture fetched, as before (pica_set_readback_full: profiling) */
void pica_set_readback_full(int on) { s_rbFull = on; }
static void readback_region(Readback* r)
{
	r->tc0 = 0;
	r->tr0 = 0;
	r->ncols = (uint16_t)(r->tw / 8);
	r->nrows = (uint16_t)(r->th / 8);
	if (r->chan == 6 || (s_rbFull && r->chan != 7)) return; /* a depth copy: the whole texture */
	const int u0 = rb_u(r, 0), u1 = rb_u(r, (r->dw < RB_MAX_W ? r->dw : RB_MAX_W) - 1);
	const int v0 = rb_v(r, 0), v1 = rb_v(r, r->dh - 1);
	const int c0 = (u0 < u1 ? u0 : u1) >> 3, c1 = (u0 < u1 ? u1 : u0) >> 3;
	const int r0 = (v0 < v1 ? v0 : v1) >> 3, r1 = (v0 < v1 ? v1 : v0) >> 3;
	r->tc0 = (uint16_t)c0;
	r->tr0 = (uint16_t)r0;
	r->ncols = (uint16_t)(c1 - c0 + 1);
	r->nrows = (uint16_t)(r1 - r0 + 1);
	/* Left raw: only if the part fits the destination (its size / 64 is in tilesPerRow), with
	 * the header pica_rb_raw_z24 reads. Else converted as a depth copy, the whole texture. */
	if (r->chan == 7 && sizeof(RbRawHdr) + (uint32_t)r->ncols * 256 * r->nrows > (uint32_t)r->tilesPerRow * 64) {
		r->chan = 6;
		r->tilesPerRow = (uint16_t)((r->dw + 3) / 4);
		readback_region(r);
	}
}

static void readback_queue(void)
{
	/* A GPU test (pixels cut to 8x8, the GX writes muted, ...): the copies hold nothing real, so
	 * they must not reach the game's memory (the goop map would lose its goop; its copies are left
	 * out too: pica_gpu_test_seen). */
	if (s_gpuTest) {
		s_nrbCur = s_nrbRun = 0;
		return;
	}
	for (int i = 0; i < s_nrbCur; i++) {
		Readback* r = &s_rbCur[i];
		const uint8_t* tex = (const uint8_t*)r->tex->tex.data;
		uint32_t texRow = (uint32_t)r->tw * 32;
		if (r->pack && !r->pack->dead) {
			/* The pack target's tiles the destination reads: from the first, dw / 4 pixels across. */
			tex = (const uint8_t*)r->pack->tex.data;
			texRow = (uint32_t)r->pack->tex.width * 32;
			const int va = rb_v(r, 0), vb = rb_v(r, r->dh - 1);
			const int rows = (va < vb ? vb - va : va - vb) + 1;
			r->tc0 = r->tr0 = 0;
			r->ncols = (uint16_t)((r->dw / 4 + 7) / 8);
			r->nrows = (uint16_t)((rows + 7) / 8);
		} else {
			r->pack = NULL;
			readback_region(r);
		}
		const uint32_t width = (uint32_t)r->ncols * 256;
		const uint32_t size = width * r->nrows;
		r->buf = rb_buf_alloc(size);
		if (!r->buf) continue;
		/* Without the whole-heap flush, lines the CPU left dirty here could be written back over
		 * what the GPU copies in. */
		if (!s_heapFlush) cache_invalidate(r->buf, size);
		/* The tile rows' sampled columns, each row's rest skipped (the transfer's dimensions count
		 * 16 bytes: a row's width, then the gap after it). */
		const uint8_t* src = tex + r->tr0 * texRow + r->tc0 * 256u;
		GX_TextureCopy((u32*)src, GX_BUFFER_DIM(width >> 4, (texRow - width) >> 4), (u32*)r->buf,
		               GX_BUFFER_DIM(width >> 4, 0), size, 8);
		r->mbuf = NULL;
		if (r->pack && r->mask && !r->mask->dead && !r->full) {
			const uint32_t mb = r->mask->tex.size;
			LIN_LOCK();
			r->mbuf = (uint8_t*)linearAlloc(mb);
			LIN_UNLOCK();
			if (r->mbuf) {
				if (!s_heapFlush) cache_invalidate(r->mbuf, mb);
				GX_TextureCopy((u32*)r->mask->tex.data, GX_BUFFER_DIM(mb >> 4, 0), (u32*)r->mbuf,
				               GX_BUFFER_DIM(mb >> 4, 0), mb, 8);
			}
		}
	}
	memcpy(s_rbRun, s_rbCur, sizeof(Readback) * (size_t)s_nrbCur);
	s_nrbRun = s_nrbCur;
	s_nrbCur = 0;
}

/* A one-byte GX texture (8x4 tiles) as a PGM image, for looking at what the readback writes.
 * Off unless asked for (pica_set_readback_dumps): each file cost about a second of SD writes. */
static int s_rbDumps, s_rbDumpAll;
void pica_set_readback_dumps(int on) { s_rbDumps = on; }
/* Each map's next readback written as goop-<its address>.pgm (autorun.txt goop_dump_at). */
void pica_request_goop_dumps(void) { s_rbDumpAll = 1; }
static void rb_dump(const char* tag, const Readback* r)
{
	if (!s_rbDumps && !s_rbDumpAll) return;
	char path[64];
	snprintf(path, sizeof path, "sdmc:/sms/goop-%s.pgm", tag);
	FILE* f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P5 %u %u 255\n", r->dw, r->dh);
	for (int y = 0; y < r->dh; y++)
		for (int x = 0; x < r->dw; x++)
			fputc(r->dest[((uint32_t)(y >> 2) * r->tilesPerRow + (x >> 3)) * 32 + (y & 3) * 8 + (x & 7)], f);
	fclose(f);
	fprintf(stderr, "[pica] goop map written to %s\n", path);
}

/* Each destination column's byte within a row of the copy texture's 8x8 tiles (readback_rows). */
static uint32_t s_rbCol[RB_MAX_W];

/* A packed readback (readback_pack_draw) into the game's memory: destination row y's eight texels
 * from column 8g are pack pixels 2g and 2g + 1 of its row, 8 bytes in a row in the target's tiles. */
/* Whether a readback changed its destination's bytes: each converter stores through rb_put8, which
 * notes a difference from what was there. A readback that wrote the same bytes back (a goop map
 * the game drew again as it was, a tile readback with no tile flagged) leaves the destination's
 * change number as it was, so what the GX thread worked out from that memory stays (the goop
 * counters' histograms: Pianta Village's 512x512 map was counted again every frame). */
static uint64_t s_rbDiff;
static inline void rb_put8(uint8_t* d, const void* src)
{
	uint64_t a, b;
	memcpy(&a, src, 8);
	memcpy(&b, d, 8);
	const uint64_t x = a ^ b;
	s_rbDiff |= x;
	if (x && s_rbHist)
		for (int k = 0; k < 64; k += 8)
			if ((uint8_t)(x >> k)) {
				s_rbHist[(uint8_t)(b >> k)]--;
				s_rbHist[(uint8_t)(a >> k)]++;
			}
	memcpy(d, &a, 8);
}
static inline void rb_put1(uint8_t* d, uint8_t v)
{
	const uint8_t old = *d;
	s_rbDiff |= (uint8_t)(old ^ v);
	if (old != v && s_rbHist) {
		s_rbHist[old]--;
		s_rbHist[v]++;
	}
	*d = v;
}

static void readback_rows_packed(const Readback* r)
{
	const uint32_t tileRow = (uint32_t)r->tilesPerRow * 32, rowBytes = (uint32_t)r->ncols * 256;
	const int groups = r->dw / 8;
	uint32_t col[RB_MAX_W / 8];
	for (int g = 0; g < groups; g++) {
		const uint32_t px = (uint32_t)g * 2, xx = px & 7;
		col[g] = (px >> 3) * 256 + ((xx & 2) << 1 | (xx & 4) << 2) * 4;
	}
	for (int y = 0; y < r->dh; y++) {
		const uint32_t Y = (uint32_t)(rb_v(r, y) - r->pv0), yy = Y & 7;
		const uint8_t* prow = r->buf + (Y >> 3) * rowBytes + ((yy & 1) << 1 | (yy & 2) << 2 | (yy & 4) << 3) * 4;
		uint8_t* drow = r->dest + (uint32_t)(y >> 2) * tileRow + (uint32_t)(y & 3) * 8;
		for (int g = 0; g < groups; g++) rb_put8(drow + g * 32, prow + col[g]);
	}
}

/* readback_tiles: a packed readback converted only where its mask flags the pack tile (8x8 pack
 * pixels: 32 texels across, 8 rows). Returns the tiles flagged, or -1 when it can't be used (the
 * destination doesn't hold the slot's last pack) or more than half the tiles changed: then
 * converted whole. */
void pica_set_readback_rect_check(int on) { s_rbRectCheck = on != 0; }
static uint32_t s_rbRectMiss, s_rbRectTiles, s_rbRectReads, s_rbRectChecked, s_rbMaskTiles;
/* Sets slot sl's bits (act) from the destination's memory: the tiles holding a texel above r->rlo and
 * below r->rhi, the ones the map's draw-back changes with nothing drawn there. only: just those
 * tiles (the ones just converted), else all, the bits then taken as of the memory's pack. */
static void rb_active_scan(const Readback* r, int sl, uint8_t (*only)[128])
{
	const uint32_t nc = r->ncols, nr = r->nrows, tileRow = (uint32_t)r->tilesPerRow * 32;
	const int groups = r->dw / 8;
	const uint32_t lo = (uint32_t)(r->rlo + 1), span = (uint32_t)(r->rhi - r->rlo - 1);
	uint32_t (*act)[4] = s_rbPacks[sl].act;
	if (!only) memset(act, 0, sizeof s_rbPacks[sl].act);
	else
		for (uint32_t ty = 0; ty < nr; ty++)
			for (uint32_t tx = 0; tx < nc; tx++)
				if (only[ty][tx]) act[ty][tx >> 5] &= ~(1u << (tx & 31));
	for (int y = 0; y < r->dh; y++) {
		const uint32_t ty = (uint32_t)(rb_v(r, y) - r->pv0) >> 3;
		if (ty >= nr) continue;
		const uint8_t* drow = r->dest + (uint32_t)(y >> 2) * tileRow + (uint32_t)(y & 3) * 8;
		for (uint32_t tx = 0; tx < nc; tx++) {
			if (only ? !only[ty][tx] : (act[ty][tx >> 5] >> (tx & 31) & 1)) continue;
			for (int g = (int)tx * 4; g < (int)tx * 4 + 4 && g < groups; g++) {
				const uint8_t* b = drow + g * 32;
				int hit = 0;
				for (int k = 0; k < 8; k++) hit |= (uint32_t)b[k] - lo < span;
				if (hit) {
					act[ty][tx >> 5] |= 1u << (tx & 31);
					break;
				}
			}
		}
	}
	if (!only) {
		s_rbPacks[sl].actSeq = s_rbPacks[sl].applied;
		s_rbPacks[sl].actLo = r->rlo, s_rbPacks[sl].actHi = r->rhi;
	}
}
static int readback_rows_tiles(const Readback* r)
{
	if (r->slot < 0 || r->full || (!r->mbuf && !r->rok)) return -1;
	const int sl = r->slot;
	if (s_rbPacks[sl].dest != r->dest || !s_rbPacks[sl].applied || s_rbPacks[sl].applied + 1 != r->seq) return -1;
	const PicaTex* m = s_rbPacks[sl].mask;
	const int useMask = r->mbuf && m && m == r->mask;
	if (!useMask && !r->rok) return -1;
	const uint32_t nc = r->ncols, nr = r->nrows;
	if (nc > 128 || nr > 128) return -1;
	if (useMask && (nc > m->tex.width || nr > m->tex.height)) return -1;
	static uint8_t flag[128][128];
	static uint8_t rowAny[128];
	static uint8_t rflag[128][128];
	int n = 0;
	if (r->rok) {
		/* The rectangles' pack tiles: tile (tx, ty) holds the map's columns 32tx .. 32tx + 31 (its
		 * groups 4tx .. 4tx + 3) on the rows whose pack row Y has Y >> 3 == ty. */
		memset(rflag, 0, sizeof rflag);
		const float sx = r->dw / r->w, sy = r->dh / r->h;
		for (int k = 0; k < r->nrect; k++) {
			const float* q = r->rr[k];
			int dx0 = (int)floorf((q[0] - r->x) * sx), dx1 = (int)ceilf((q[2] - r->x) * sx);
			int dy0 = (int)floorf((q[1] - r->y) * sy), dy1 = (int)ceilf((q[3] - r->y) * sy);
			if (dx0 < 0) dx0 = 0;
			if (dy0 < 0) dy0 = 0;
			if (dx1 > r->dw) dx1 = r->dw;
			if (dy1 > r->dh) dy1 = r->dh;
			if (dx1 <= dx0 || dy1 <= dy0) continue;
			const uint32_t tx0 = (uint32_t)dx0 / 32, tx1 = (uint32_t)(dx1 - 1) / 32;
			for (int y = dy0; y < dy1; y++) {
				const uint32_t ty = (uint32_t)(rb_v(r, y) - r->pv0) >> 3;
				if (ty >= nr) continue;
				for (uint32_t tx = tx0; tx <= tx1 && tx < nc; tx++) rflag[ty][tx] = 1;
			}
		}
		/* and the tiles the draw-back changes by itself (fading goop): known from the memory, which
		 * holds the pack before this one */
		if (r->rhi > r->rlo + 1) {
			if (s_rbPacks[sl].actSeq != s_rbPacks[sl].applied || s_rbPacks[sl].actLo != r->rlo || s_rbPacks[sl].actHi != r->rhi)
				rb_active_scan(r, sl, NULL);
			for (uint32_t ty = 0; ty < nr; ty++)
				for (uint32_t tx = 0; tx < nc; tx++)
					if (s_rbPacks[sl].act[ty][tx >> 5] >> (tx & 31) & 1) rflag[ty][tx] = 1;
		}
	}
	if (!useMask) {
		for (uint32_t ty = 0; ty < nr; ty++) {
			rowAny[ty] = 0;
			for (uint32_t tx = 0; tx < nc; tx++) {
				flag[ty][tx] = rflag[ty][tx];
				rowAny[ty] |= rflag[ty][tx];
				n += rflag[ty][tx];
			}
		}
		s_rbRectReads++;
		s_rbRectTiles += (uint32_t)n;
		goto flagged;
	}
	const uint32_t mw = m->tex.width, mb = m->tex.size;
	cache_invalidate(r->mbuf, mb);
	for (uint32_t ty = 0; ty < nr; ty++) {
		rowAny[ty] = 0;
		const uint32_t yy = ty & 7, yb = (yy & 1) << 1 | (yy & 2) << 2 | (yy & 4) << 3;
		for (uint32_t tx = 0; tx < nc; tx++) {
			const uint32_t xx = tx & 7, xb = (xx & 1) | (xx & 2) << 1 | (xx & 4) << 2;
			const uint8_t* px = r->mbuf + ((ty >> 3) * (mw >> 3) + (tx >> 3)) * 256 + (xb | yb) * 4;
			const uint8_t f = (px[0] | px[1] | px[2] | px[3]) != 0;
			flag[ty][tx] = f;
			rowAny[ty] |= f;
			n += f;
			if (r->rok) { /* (readback_rect_check) a changed tile the rectangle missed */
				s_rbMaskTiles += f;
				if (f && !rflag[ty][tx]) {
					s_rbRectMiss++;
				}
			}
		}
	}
	if (r->rok) s_rbRectChecked++;
flagged:
	/* Most of the map changed (a boss splitting into goop-making enemies): converted whole, in
	 * one pass over the rows, instead of tile by tile. */
	if ((uint32_t)n * 2 > nc * nr) return -1;
	const uint32_t rowBytes = nc * 256;
	/* Only the flagged tiles' cache lines dropped, unless there are many: a call a tile row, from its
	 * first flagged tile to its last (each call is a kernel call; one a tile cost more than the
	 * bytes it spared). */
	if ((uint32_t)n * 8 > nc * nr) cache_invalidate(r->buf, rowBytes * nr);
	else
		for (uint32_t ty = 0; ty < nr; ty++) {
			if (!rowAny[ty]) continue;
			uint32_t a = 0, b = nc - 1;
			while (!flag[ty][a]) a++;
			while (!flag[ty][b]) b--;
			cache_invalidate(r->buf + ty * rowBytes + a * 256, (b - a + 1) * 256);
		}
	if (!n) {
		if (r->rok) s_rbPacks[sl].actSeq = r->seq; /* (memory unchanged: the bits still hold) */
		return 0;
	}
	const uint32_t tileRow = (uint32_t)r->tilesPerRow * 32;
	const int groups = r->dw / 8;
	for (int y = 0; y < r->dh; y++) {
		const uint32_t Y = (uint32_t)(rb_v(r, y) - r->pv0), ty = Y >> 3, yy = Y & 7;
		if (ty >= nr || !rowAny[ty]) continue;
		const uint8_t* prow = r->buf + ty * rowBytes + ((yy & 1) << 1 | (yy & 2) << 2 | (yy & 4) << 3) * 4;
		uint8_t* drow = r->dest + (uint32_t)(y >> 2) * tileRow + (uint32_t)(y & 3) * 8;
		for (uint32_t tx = 0; tx < nc; tx++) {
			if (!flag[ty][tx]) continue;
			/* groups 4tx .. 4tx + 3: pack pixels 8tx .. 8tx + 7 */
			for (int g = (int)tx * 4; g < (int)tx * 4 + 4 && g < groups; g++) {
				const uint32_t px = (uint32_t)g * 2, xx = px & 7;
				rb_put8(drow + g * 32, prow + tx * 256 + ((xx & 2) << 1 | (xx & 4) << 2) * 4);
			}
		}
	}
	if (r->rok && r->rhi > r->rlo + 1 && s_rbPacks[sl].actSeq == s_rbPacks[sl].applied && s_rbPacks[sl].actLo == r->rlo &&
	    s_rbPacks[sl].actHi == r->rhi) {
		rb_active_scan(r, sl, flag);
		s_rbPacks[sl].actSeq = r->seq;
	}
	return n;
}

/* Writes a readback's texels into the game's memory, in GX's one-byte tiled layout (8x4 texels
 * a 32-byte tile). The texture holds its EFB window with the top row at t = 1, which the PICA
 * stores first (pica_tex_upload writes the image's bottom row first): memory row v is EFB row
 * wy + v * wh / th. The column mapping is the same on every row, so each column's byte in a tile
 * row is worked out once (s_rbCol) and a texel costs a table read, a byte read and a share of a
 * 32-bit store; rows that sample the source row of the row above copy it. Per texel float math
 * took 34 ms a frame for Delfino Airstrip's 512x512 goop map. */
static void readback_rows(const Readback* r)
{
	static const int byteOf[4] = {3, 2, 1, 0}; /* RGBA8 texels are stored A, B, G, R */
	const int lum = r->chan > 3;
	const int dw = r->dw < RB_MAX_W ? r->dw : RB_MAX_W, dh = r->dh, tw = r->tw, th = r->th;
	const uint32_t rowBytes = (uint32_t)r->ncols * 256, tileRow = (uint32_t)r->tilesPerRow * 32;
	const uint32_t chanByte = lum ? 0 : (uint32_t)byteOf[r->chan];
	const float sx = r->w / r->dw, sy = r->h / r->dh;
	const float ku = tw / r->ww, kv = th / r->wh;
	for (int x = 0; x < dw; x++) {
		int u = (int)((r->x + (x + 0.5f) * sx - r->wx) * ku);
		u = u < 0 ? 0 : u > tw - 1 ? tw - 1 : u;
		const int ux = u & 7;
		s_rbCol[x] = ((uint32_t)((u >> 3) - r->tc0) * 64 + (uint32_t)((ux & 1) | (ux & 2) << 1 | (ux & 4) << 2)) * 4 + chanByte;
	}
	int lastV = -1;
	const uint8_t* lastRow = NULL;
	for (int y = 0; y < dh; y++) {
		int v = (int)((r->y + (y + 0.5f) * sy - r->wy) * kv);
		v = v < 0 ? 0 : v > th - 1 ? th - 1 : v;
		uint8_t* drow = r->dest + (uint32_t)(y >> 2) * tileRow + (uint32_t)(y & 3) * 8;
		int x = 0;
		if (v == lastV) {
			for (; x + 8 <= dw; x += 8) rb_put8(drow + (x >> 3) * 32, lastRow + (x >> 3) * 32);
			for (; x < dw; x++) rb_put1(drow + (x >> 3) * 32 + (x & 7), lastRow[(x >> 3) * 32 + (x & 7)]);
			continue;
		}
		const int vy = v & 7;
		const uint8_t* trow = r->buf + (uint32_t)((v >> 3) - r->tr0) * rowBytes + (uint32_t)((vy & 1) << 1 | (vy & 2) << 2 | (vy & 4) << 3) * 4;
		if (lum) {
			for (; x < dw; x++) {
				const uint8_t* px = trow + s_rbCol[x];
				rb_put1(drow + (x >> 3) * 32 + (x & 7), (uint8_t)((px[3] * 77 + px[2] * 150 + px[1] * 29) >> 8));
			}
		} else {
			for (; x + 8 <= dw; x += 8) {
				const uint32_t* c = s_rbCol + x;
				const uint32_t lo = trow[c[0]] | (uint32_t)trow[c[1]] << 8 | (uint32_t)trow[c[2]] << 16 | (uint32_t)trow[c[3]] << 24;
				const uint32_t hi = trow[c[4]] | (uint32_t)trow[c[5]] << 8 | (uint32_t)trow[c[6]] << 16 | (uint32_t)trow[c[7]] << 24;
				const uint64_t v = lo | (uint64_t)hi << 32; /* little-endian: texel x first */
				rb_put8(drow + (x >> 3) * 32, &v);
			}
			for (; x < dw; x++) rb_put1(drow + (x >> 3) * 32 + (x & 7), trow[s_rbCol[x]]);
		}
		lastV = v;
		lastRow = drow;
	}
}

/* A readback into a native map (pica_efb_readback_native): the copy's texels written where the PICA
 * samples them, texel (x, y) at tile ((nph-1-y)/8, x/8), Morton order inside the tile. */
static void readback_rows_native(const Readback* r)
{
	static const int byteOf[4] = {3, 2, 1, 0};
	const int lum = r->chan > 3;
	const int dw = r->dw < r->npw ? r->dw : r->npw, dh = r->dh < r->nph ? r->dh : r->nph, tw = r->tw, th = r->th;
	const uint32_t rowBytes = (uint32_t)r->ncols * 256, tilesX = r->npw >> 3;
	const uint32_t chanByte = lum ? 0 : (uint32_t)byteOf[r->chan];
	const float sx = r->w / r->dw, sy = r->h / r->dh;
	const float ku = tw / r->ww, kv = th / r->wh;
	for (int x = 0; x < dw && x < RB_MAX_W; x++) {
		int u = (int)((r->x + (x + 0.5f) * sx - r->wx) * ku);
		u = u < 0 ? 0 : u > tw - 1 ? tw - 1 : u;
		const int ux = u & 7;
		s_rbCol[x] = ((uint32_t)((u >> 3) - r->tc0) * 64 + (uint32_t)((ux & 1) | (ux & 2) << 1 | (ux & 4) << 2)) * 4 + chanByte;
	}
	for (int y = 0; y < dh; y++) {
		int v = (int)((r->y + (y + 0.5f) * sy - r->wy) * kv);
		v = v < 0 ? 0 : v > th - 1 ? th - 1 : v;
		const int vy = v & 7;
		const uint8_t* trow = r->buf + (uint32_t)((v >> 3) - r->tr0) * rowBytes + (uint32_t)((vy & 1) << 1 | (vy & 2) << 2 | (vy & 4) << 3) * 4;
		const uint32_t ry = (uint32_t)(r->nph - 1 - y), ty = ry & 7;
		uint8_t* drow = r->dest + (ry >> 3) * tilesX * 64 + ((ty & 1) << 1 | (ty & 2) << 2 | (ty & 4) << 3);
		for (int x = 0; x < dw && x < RB_MAX_W; x++) {
			const uint8_t* px = trow + s_rbCol[x];
			const uint8_t val = lum ? (uint8_t)((px[3] * 77 + px[2] * 150 + px[1] * 29) >> 8) : *px;
			drow[(uint32_t)(x >> 3) * 64 + ((x & 1) | (x & 2) << 1 | (x & 4) << 2)] = val;
		}
	}
}

/* A depth copy's readback (chan 6) as GX's Z24X8: 4x4 texel tiles of 64 bytes, the first 32 the
 * texels' X and depth's high byte, the next 32 its middle and low bytes. The copy texture's texels
 * hold the depth buffer's bytes as they were (low, middle, high, stencil). */
static void readback_rows_z24(const Readback* r)
{
	const int dw = r->dw, dh = r->dh, tw = r->tw, th = r->th;
	const uint32_t rowBytes = (uint32_t)tw * 8 * 4, tileRow = (uint32_t)r->tilesPerRow * 64;
	const float sx = r->w / r->dw, sy = r->h / r->dh;
	const float ku = tw / r->ww, kv = th / r->wh;
	/* Each column's texel offset, worked out once rather than on every row: the float maths and
	 * conversion per pixel cost Sirena Beach ~2.7 ms a frame for its sun's 128x112 depth window. */
	const int cw = dw < RB_MAX_W ? dw : RB_MAX_W;
	for (int x = 0; x < cw; x++) {
		int u = (int)((r->x + (x + 0.5f) * sx - r->wx) * ku);
		u = u < 0 ? 0 : u > tw - 1 ? tw - 1 : u;
		const int ux = u & 7;
		s_rbCol[x] = ((uint32_t)(u >> 3) * 64 + (uint32_t)((ux & 1) | (ux & 2) << 1 | (ux & 4) << 2)) * 4;
	}
	for (int y = 0; y < dh; y++) {
		int v = (int)((r->y + (y + 0.5f) * sy - r->wy) * kv);
		v = v < 0 ? 0 : v > th - 1 ? th - 1 : v;
		const int vy = v & 7;
		const uint8_t* trow = r->buf + (uint32_t)(v >> 3) * rowBytes + (uint32_t)((vy & 1) << 1 | (vy & 2) << 2 | (vy & 4) << 3) * 4;
		uint8_t* drow = r->dest + (uint32_t)(y >> 2) * tileRow + (uint32_t)(y & 3) * 8;
		for (int x = 0; x < cw; x++) {
			const uint8_t* px = trow + s_rbCol[x];
			uint8_t* d = drow + (x >> 2) * 64 + (x & 3) * 2;
			d[0] = 0xFF;
			d[1] = px[2];
			d[32] = px[1];
			d[33] = px[0];
		}
	}
}

/* The queue that ran the last frame has finished: its copies are in their buffers. */
static void readback_arrived(void)
{
	memcpy(s_rbArrived, s_rbRun, sizeof(Readback) * (size_t)s_nrbRun);
	s_nrbArrived = s_nrbRun;
	s_nrbRun = 0;
}

static void readback_finish(void)
{
	for (int i = 0; i < s_nrbArrived; i++) {
		Readback* r = &s_rbArrived[i];
		if (!r->buf) {
			if (r->mbuf) {
				LIN_LOCK();
				linearFree(r->mbuf);
				LIN_UNLOCK();
				r->mbuf = NULL;
			}
			continue;
		}
		end_mark(PICA_END_RB_CONVERT);
		if (r->npw) { /* a native map (#283): the GPU samples dest itself */
			if (r->mbuf) {
				LIN_LOCK();
				linearFree(r->mbuf);
				LIN_UNLOCK();
				r->mbuf = NULL;
			}
			cache_invalidate(r->buf, (uint32_t)r->ncols * 256 * r->nrows);
			readback_rows_native(r);
			cache_flush(r->dest, (uint32_t)r->npw * r->nph);
			s_texGen++; /* (the texture cache emptied at the next bind) */
			if (r->done) {
				__dmb();
				*r->done = r->doneVal;
			}
			rb_buf_free(r->buf);
			r->buf = NULL;
			s_rbDone++;
			continue;
		}
		int tiles = -1;
		s_rbDiff = 0;
		/* Its destination's histogram, counted again here when it has to be (rb_slot). */
		int hs = -1;
		if (r->chan < 6 && !r->done) {
			const uint32_t hb = (uint32_t)((r->dh + 3) / 4) * r->tilesPerRow * 32;
			hs = rb_slot(r->dest, hb);
			s_rbGen[hs].hseq++;
			__dmb();
			if (!s_rbGen[hs].hvalid || s_rbGen[hs].hstage != s_rbHistStage || ++s_rbGen[hs].hreads >= RB_HIST_RECOUNT) {
				uint32_t* h = s_rbGen[hs].hist;
				memset(h, 0, sizeof s_rbGen[hs].hist);
				for (uint32_t k = 0; k < hb; k++) h[r->dest[k]]++;
				s_rbGen[hs].hvalid = 1;
				s_rbGen[hs].hstage = s_rbHistStage;
				s_rbGen[hs].hreads = 0;
				s_rbHistScans++;
			}
			s_rbHist = s_rbGen[hs].hist;
		}
		if (r->pack && r->chan < 6) tiles = readback_rows_tiles(r);
		if (r->mbuf) {
			LIN_LOCK();
			linearFree(r->mbuf);
			LIN_UNLOCK();
			r->mbuf = NULL;
		}
		if (tiles < 0) cache_invalidate(r->buf, (uint32_t)r->ncols * 256 * r->nrows);
		end_mark(PICA_END_RB_INVAL);
		if (r->chan == 6) {  /* a depth copy */
			readback_rows_z24(r);
			goto published;
		}
		if (r->chan == 7) {
			RbRawHdr h = {RB_RAW_MAGIC, r->dw, r->dh, r->tw, r->th, r->tc0, r->tr0, r->ncols, 0,
			              r->x, r->y, r->w, r->h, r->wx, r->wy, r->ww, r->wh};
			memcpy(r->dest + sizeof h, r->buf, (uint32_t)r->ncols * 256 * r->nrows);
			memcpy(r->dest, &h, sizeof h);
		published:
			if (r->done) {
				__dmb();
				*r->done = r->doneVal;
			}
			rb_buf_free(r->buf);
			r->buf = NULL;
			s_rbDone++;
			continue;
		}
		const uint32_t bytes = (uint32_t)((r->dh + 3) / 4) * r->tilesPerRow * 32;
		uint32_t before = 0, after = 0, maxv = 0;
		const int logIt = s_rbDone % 150 == 0 && !r->done; /* (not the GX peeks' small windows) */
		if (logIt)
			for (uint32_t k = 0; k < bytes; k++) before += r->dest[k] > 100;
		if (s_rbDone == 0 && !r->pack) rb_dump("cpu", r);
		if (tiles >= 0) {
			s_rbTileReads++;
			s_rbTilesDone += (uint32_t)tiles;
			s_rbTilesAll += (uint32_t)r->ncols * r->nrows;
		} else if (r->pack) {
			readback_rows_packed(r);
			s_rbWholeReads++;
		} else {
			readback_rows(r);
		}
		/* The destination now holds this pack (by tile: its flags brought it from the last one). */
		for (int k = 0; k < RB_PACKS; k++)
			if (s_rbPacks[k].dest == r->dest) s_rbPacks[k].applied = r->pack && r->slot == k ? r->seq : 0;
		if (s_rbDiff) rb_written(r->dest, (uint32_t)((r->dh + 3) / 4) * r->tilesPerRow * 32);
		if (hs >= 0) {
			s_rbHist = NULL;
			__dmb();
			s_rbGen[hs].hseq++;
		}
		if (r->tag) {
			if (tiles >= 0) rb_same_known(r, tiles == 0);
			else rb_same_note(r, bytes);
		}
		if (s_rbDumpAll) {
			char tag[16];
			snprintf(tag, sizeof tag, "%08lx", (unsigned long)(uintptr_t)r->dest);
			rb_dump(tag, r);
		} else if (s_rbDumps && (s_rbDone == 0 || s_rbDone == 1 || s_rbDone == 30 || s_rbDone == 300)) {
			char tag[16];
			snprintf(tag, sizeof tag, "gpu%u", (unsigned)s_rbDone);
			rb_dump(tag, r);
		}
		if (logIt) {
			for (uint32_t k = 0; k < bytes; k++) {
				after += r->dest[k] > 100;
				if (r->dest[k] > maxv) maxv = r->dest[k];
			}
			fprintf(stderr, "[pica] readback %u: %p %ux%u chan %u, texels over 100: %lu before, %lu after (max %lu)\n",
			        (unsigned)s_rbDone, (void*)r->dest, r->dw, r->dh, r->chan, (unsigned long)before,
			        (unsigned long)after, (unsigned long)maxv);
		}
		if (r->done) {
			__dmb();
			*r->done = r->doneVal;
		}
		rb_buf_free(r->buf);
		r->buf = NULL;
		s_rbDone++;
	}
	if (s_nrbArrived) s_rbDumpAll = 0;
	s_nrbArrived = 0;
	if (s_rbTileReads + s_rbWholeReads >= (s_rbRectCheck ? 300u : 1800u)) {
		fprintf(stderr, "[pica] goop readbacks by the draws' rectangle: %lu (%lu tiles converted)%s", (unsigned long)s_rbRectReads,
		        (unsigned long)s_rbRectTiles, s_rbRectCheck ? "" : "\n");
		if (s_rbRectCheck)
			fprintf(stderr, "; checked against the GPU's comparison in %lu: %lu changed tiles, %lu outside the rectangle\n",
			        (unsigned long)s_rbRectChecked, (unsigned long)s_rbMaskTiles, (unsigned long)s_rbRectMiss);
		s_rbRectReads = s_rbRectTiles = s_rbRectChecked = s_rbMaskTiles = 0;
		fprintf(stderr, "[pica] goop readbacks: %lu by tile (%lu of %lu tiles converted, %.2f%%), %lu whole | %lu dropped "
		        "so far (no linear memory)\n",
		        (unsigned long)s_rbTileReads, (unsigned long)s_rbTilesDone, (unsigned long)s_rbTilesAll,
		        s_rbTilesAll ? 100.0 * s_rbTilesDone / s_rbTilesAll : 0.0, (unsigned long)s_rbWholeReads,
		        (unsigned long)s_rbDropped);
		s_rbTileReads = s_rbWholeReads = s_rbTilesDone = s_rbTilesAll = 0;
	}
}

void pica_efb_readback_raw_z(PicaTex* t, void* dest, uint32_t cap, int dw, int dh, float x, float y, float w, float h,
                             volatile uint32_t* done, uint32_t doneVal)
{
	pica_efb_readback_flag(t, dest, dw, dh, (int)(cap / 64 > 0xFFFF ? 0xFFFF : cap / 64), 7, x, y, w, h, done, doneVal);
}

uint32_t pica_rb_raw_z24(const void* dest, int x, int y)
{
	const uint8_t* b = (const uint8_t*)dest;
	RbRawHdr h;
	memcpy(&h, b, sizeof h);
	if (h.magic != RB_RAW_MAGIC) return 0xFFFFFFFFu; /* converted (it didn't fit): the caller reads Z24X8 */
	/* The same sampling as readback_rows_z24 (rb_u, rb_v), at one point */
	int u = (int)((h.x + (x + 0.5f) * (h.w / h.dw) - h.wx) * (h.tw / h.ww));
	int v = (int)((h.y + (y + 0.5f) * (h.h / h.dh) - h.wy) * (h.th / h.wh));
	u = u < 0 ? 0 : u > h.tw - 1 ? h.tw - 1 : u;
	v = v < 0 ? 0 : v > h.th - 1 ? h.th - 1 : v;
	const int ux = u & 7, vy = v & 7;
	const uint8_t* px = b + sizeof h + (uint32_t)((v >> 3) - h.tr0) * h.ncols * 256u +
	                    ((uint32_t)((u >> 3) - h.tc0) * 64 + (uint32_t)((ux & 1) | (ux & 2) << 1 | (ux & 4) << 2) +
	                     (uint32_t)((vy & 1) << 1 | (vy & 2) << 2 | (vy & 4) << 3)) * 4;
	return (uint32_t)px[2] << 16 | (uint32_t)px[1] << 8 | px[0];
}

uint32_t pica_readbacks(void) { return s_rbDone; }

uint32_t pica_copies(void) { return s_copies; }

int pica_cycle_view(void)
{
	s_view = s_view >= s_nLastFrameCopies ? 0 : s_view + 1;
	return s_view;
}

int pica_view(void) { return s_view; }
int pica_view_count(void) { return s_nLastFrameCopies; }

uint32_t pica_dropped(void) { return s_dropped; }

void pica_drop_reasons(uint32_t* ring, uint32_t* cmdbuf)
{
	*ring = s_dropRing;
	*cmdbuf = s_dropCmd;
}

uint32_t pica_cmd_peak(void)
{
	const uint32_t p = s_cmdPeakWords * 4u;
	s_cmdPeakWords = 0;
	return p;
}

uint32_t pica_cmd_capacity(void) { return CMDBUF_BYTES; }

uint32_t pica_linear_free(void)
{
	LIN_LOCK();
	const uint32_t n = (uint32_t)linearSpaceFree();
	LIN_UNLOCK();
	return n;
}

/* ---- the GX back end's render thread ------------------------------------------------------ */
static LightEvent s_evt[4];

int pica_thread_start(void (*fn)(void*), void* arg)
{
	LightEvent_Init(&s_evt[0], RESET_ONESHOT);
	LightEvent_Init(&s_evt[1], RESET_ONESHOT);
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	if (prio > 0x19) prio--; /* just above the thread that starts it (the game thread) */
	/* Core 2: the New 3DS's second application core, otherwise idle. Then core 1 (the system
	 * core), with up to 80% of its time given to the application. */
	if (threadCreate(fn, arg, 256u << 10, prio, 2, true)) return 2;
	if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(80)) && threadCreate(fn, arg, 256u << 10, prio, 1, true)) return 1;
	return -1;
}
/* The GX back end's GX thread: on core 1 (the system core, up to 80% of its time for the
 * application), just above the thread that starts it; events 2 and 3. Returns 1, or -1. */
int pica_gx_core = 1; /* autorun.txt gx_thread_core (profiling in Azahar): another core for it */
int pica_gx_thread_start(void (*fn)(void*), void* arg)
{
	LightEvent_Init(&s_evt[2], RESET_ONESHOT);
	LightEvent_Init(&s_evt[3], RESET_ONESHOT);
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	if (prio > 0x19) prio--;
	if (pica_gx_core != 1 && threadCreate(fn, arg, 256u << 10, prio, pica_gx_core, true)) return 1;
	/* (As a .cia the exheader's MaxCpu decides whether the application gets core 1: with 0x9E the
	 * call failed on a console, and the GX thread ran on the game thread. Its result is logged.) */
	const Result r = APT_SetAppCpuTimeLimit(80);
	if (R_SUCCEEDED(r) && threadCreate(fn, arg, 256u << 10, prio, 1, true)) return 1;
	fprintf(stderr, "[pica] core 1: %s (APT_SetAppCpuTimeLimit(80) = 0x%08lx)\n",
	        R_SUCCEEDED(r) ? "no thread could be made there" : "the application got no time there", (unsigned long)r);
	return -1;
}
void pica_event_wait(int i) { LightEvent_Wait(&s_evt[i]); }
void pica_event_signal(int i) { LightEvent_Signal(&s_evt[i]); }
/* A thread polling for another core's work, between checks: an address arbitration nobody waits
 * on. It does nothing on hardware but a kernel call; in Azahar, which runs the cores in turn, a
 * slice at a time, it ends the caller's slice there, so the other cores' work shows up at once
 * instead of at the slice's end (the game thread polled up to ~2 ms for the GX thread's frame). */
void pica_poll_pause(void)
{
	static s32 nobody;
	syncArbitrateAddress(&nobody, ARBITRATION_SIGNAL, 1);
}

/* ---- hardware self-test ------------------------------------------------------------------ */
/* Runs the pieces of a game frame one frame at a time and logs each: a piece the GPU never
 * finishes leaves the next frame unable to start, which is reported (with a timeout) instead of
 * hanging the way the game's first frame did on a New 3DS. */
static int selftest_wait(const char* after)
{
	u64 t0 = osGetTime();
	while (!frame_begin_ex(C3D_FRAME_NONBLOCK)) {
		if (osGetTime() - t0 > 3000) {
			fprintf(stderr, "[gputest] %s: the GPU never finished (HUNG)\n", after);
			s_where = "GPU self-test: hung";
			return 0;
		}
		svcSleepThread(1000000);
	}
	fprintf(stderr, "[gputest] %s: ok (%lu ms)\n", after, (unsigned long)(osGetTime() - t0));
	fflush(stderr);
	return 1;
}

static void selftest_end(void)
{
	flush_rings();
	frame_end();
	s_in_frame = 0;
	s_last_valid = 0;
}

/* A vertex-colour quad (blue) with every gx_pass GX-mode input in the buffer: position, normal,
 * colour, three texture coordinates, matrix index (stride 56). Sets the uniforms prog declares:
 * identity matrices, no texture coordinates, colour = vertex colour. gx: the `cpu` bool is false. */
static void selftest_quad56(shaderProgram_s* prog, int gx)
{
	void* vb;
	uint16_t* ib;
	if (!pica_alloc_raw(4 * 56, 6, &vb, &ib)) {
		fprintf(stderr, "[gputest] no ring space\n");
		return;
	}
	const float cx[4] = {320, 576, 576, 320}, cy[4] = {224, 224, 352, 352};
	for (int i = 0; i < 4; i++) {
		uint8_t* v = (uint8_t*)vb + i * 56;
		memset(v, 0, 56);
		float* f = (float*)v;
		f[0] = cx[i];
		f[1] = cy[i];
		f[5] = 1.0f; /* normal z */
		v[26] = 255; /* colour: blue, alpha 255 */
		v[27] = 255;
		/* texture coordinates (28..51) and the matrix index (52, float) stay 0 */
	}
	static const uint16_t q[6] = {0, 1, 2, 0, 2, 3};
	memcpy(ib, q, sizeof q);
	PicaState st;
	memset(&st, 0, sizeof st);
	st.write_mask = 0x0F;
	st.depth_func = GPU_ALWAYS;
	st.alpha_func = GPU_ALWAYS;
	st.cull = GPU_CULL_NONE;
	st.blend_eq = st.blend_aeq = GPU_BLEND_ADD;
	st.blend_src = st.blend_asrc = GPU_ONE;
	st.blend_dst = st.blend_adst = GPU_ZERO;
	s_last_valid = 0;
	apply_state(&st, 0);
	C3D_AttrInfo* ai = C3D_GetAttrInfo();
	AttrInfo_Init(ai);
	AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);
	AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 3);
	AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);
	AttrInfo_AddLoader(ai, 3, GPU_FLOAT, 2);
	AttrInfo_AddLoader(ai, 4, GPU_FLOAT, 2);
	AttrInfo_AddLoader(ai, 5, GPU_FLOAT, 2);
	AttrInfo_AddLoader(ai, 6, GPU_FLOAT, 1);
	C3D_FixedAttribSet(AttrInfo_AddFixed(ai, REG_IND_OFF), 0.0f, 0.0f, 0.0f, 0.0f); /* no offsets */
	s_mode = MODE_NONE; /* the attribute setup is the test's own */
	s_gxLayoutValid = 0;
	s_gxMatricesLoaded = 0;
	s_fIsCpu = 0;
	shaderInstance_s* vs = prog->vertexShader;
	if (gx) C3D_BoolUnifSet(GPU_VERTEX_SHADER, shaderInstanceGetUniformLocation(vs, "cpu"), false);
	PicaGxUniforms u;
	memset(&u, 0, sizeof u);
	static const float ident[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
	pica_gx_projection(ident, &u);
	int l;
	if ((l = shaderInstanceGetUniformLocation(vs, "F")) >= 0)
		for (int r = 0; r < 4; r++) C3D_FVUnifSet(GPU_VERTEX_SHADER, l + r, u.F[r][0], u.F[r][1], u.F[r][2], u.F[r][3]);
	static const char* const rowsNames[2] = {"P", "N"};
	for (int k = 0; k < 2; k++)
		if ((l = shaderInstanceGetUniformLocation(vs, rowsNames[k])) >= 0)
			for (int r = 0; r < PICA_GX_MTX_ROWS; r++) {
				const int c = r % 3;
				C3D_FVUnifSet(GPU_VERTEX_SHADER, l + r, c == 0, c == 1, c == 2, 0.0f);
			}
	static const char* const zeroNames[2] = {"T", "W"};
	for (int k = 0; k < 2; k++)
		if ((l = shaderInstanceGetUniformLocation(vs, zeroNames[k])) >= 0)
			for (int r = 0; r < 6; r++) C3D_FVUnifSet(GPU_VERTEX_SHADER, l + r, 0, 0, 0, 0);
	if ((l = shaderInstanceGetUniformLocation(vs, "CS")) >= 0) C3D_FVUnifSet(GPU_VERTEX_SHADER, l, 1, 1, 1, 1);
	if ((l = shaderInstanceGetUniformLocation(vs, "CM")) >= 0) C3D_FVUnifSet(GPU_VERTEX_SHADER, l, 0, 0, 0, 0);
	if ((l = shaderInstanceGetUniformLocation(vs, "AMB")) >= 0) C3D_FVUnifSet(GPU_VERTEX_SHADER, l, 1, 1, 1, 1);
	set_buffer(vb, 56, 7, 0x6543210);
	C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, ib);
}

int pica_selftest(void)
{
	if (!pica_init()) return 0;
	fprintf(stderr, "[gputest] start\n");
	if (!selftest_wait("start")) return 0;
	/* 1: clear the EFB target (memory fill), nothing drawn */
	selftest_end();
	if (!selftest_wait("1 EFB clear")) return 0;
	/* 2: a constant-colour quad on the CPU vertex path */
	pica_clear_rect(64.0f, 64.0f, 256.0f, 128.0f, 0xFF0000FF, 0);
	selftest_end();
	if (!selftest_wait("2 CPU-path quad")) return 0;
	/* 3a: gx_pass's GX mode with every input read from the vertex buffer (no fixed attributes) */
	selftest_quad56(&s_prog, 1);
	selftest_end();
	if (!selftest_wait("3a gx_pass shader (GX mode), all inputs from the buffer")) return 0;
	/* 3b: a vertex-colour quad on the GPU transform path, laid out as the game's first draw
	 * (position f32x3, colour u8x4: stride 16), identity matrices */
	{
		void* vb;
		uint16_t* ib;
		if (pica_alloc_raw(4 * 16, 6, &vb, &ib)) {
			const float cx[4] = {320, 576, 576, 320}, cy[4] = {64, 64, 192, 192};
			for (int i = 0; i < 4; i++) {
				float* f = (float*)((uint8_t*)vb + i * 16);
				f[0] = cx[i];
				f[1] = cy[i];
				f[2] = 0.0f;
				uint8_t* c = (uint8_t*)vb + i * 16 + 12;
				c[0] = 0;
				c[1] = 255;
				c[2] = 0;
				c[3] = 255;
			}
			static const uint16_t q[6] = {0, 1, 2, 0, 2, 3};
			memcpy(ib, q, sizeof q);
			PicaGxLayout L;
			memset(&L, 0, sizeof L);
			L.stride = 16;
			L.off_nrm = L.off_mtx = -1;
			L.off_tex[0] = L.off_tex[1] = L.off_tex[2] = -1;
			L.off_clr = 12;
			L.fixed_idx = 0;
			PicaGxUniforms u;
			memset(&u, 0, sizeof u);
			static const float ident[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
			pica_gx_projection(ident, &u);
			for (int i = 0; i < 4; i++) u.CS[i] = 1.0f;
			float rows[PICA_GX_MTX_ROWS][4];
			memset(rows, 0, sizeof rows);
			for (int r = 0; r < PICA_GX_MTX_ROWS; r++) rows[r][r % 3] = 1.0f;
			PicaState st;
			memset(&st, 0, sizeof st);
			st.write_mask = 0x0F;
			st.depth_func = GPU_ALWAYS;
			st.alpha_func = GPU_ALWAYS;
			st.cull = GPU_CULL_NONE;
			st.blend_eq = st.blend_aeq = GPU_BLEND_ADD;
			st.blend_src = st.blend_asrc = GPU_ONE;
			st.blend_dst = st.blend_adst = GPU_ZERO;
			pica_draw_gx(vb, 4, &L, ib, 6, &u, (1u << PICA_GX_MTX_ROWS) - 1, (const float(*)[4])rows, (const float(*)[4])rows, &st);
		} else {
			fprintf(stderr, "[gputest] 3: no ring space\n");
		}
	}
	selftest_end();
	if (!selftest_wait("3b GPU-transform quad with fixed inputs (as the game)")) return 0;
	/* 4: the present: the EFB texture drawn onto the top screen, then the display transfer */
	pica_present();
	if (!selftest_wait("4 present (EFB onto the top screen)")) return 0;
	selftest_end();
	if (!selftest_wait("5 empty frame")) return 0;
	selftest_end();
	fprintf(stderr, "[gputest] all steps finished\n");
	return 1;
}

/* ---- vertex benchmark ([vbench]) ------------------------------------------------------------- */
/* What a vertex costs the GPU on this console, apart from pixels: one grid mesh of tiny triangles
 * (half-pixel spacing, so almost nothing is filled) drawn with gx_pass in GX mode under several
 * setups, each in a frame of its own, timed by citro3d (C3D_GetDrawingTime). Each line gives the
 * frame's GPU ms and ns per index; the setups differ from the first in one thing each. */
enum { VB_GRID = 128, VB_VERTS = VB_GRID * VB_GRID, VB_IDX = (VB_GRID - 1) * (VB_GRID - 1) * 6 };
enum { VB_UNIQUE_TRIS = 10922 };
/* room for the S lines' strips: a strip each band row, two indices a quad column plus two to join */
enum { VB_STRIP = 49152 };
static GPU_Primitive_t s_vbPrim = GPU_TRIANGLES; /* the primitive vb_run draws */

struct VbField { int reg, fmt, count, bytes; };
static C3D_Tex s_vbTex[2];  /* setup G3's two textures */

/* Attribute loaders for fields in memory order (no gaps), the rest of the GX registers fixed. */
static int vb_attribs(const struct VbField* f, int nf, u64* perm)
{
	C3D_AttrInfo* ai = C3D_GetAttrInfo();
	AttrInfo_Init(ai);
	u64 p = 0;
	int used = 0;
	for (int i = 0; i < nf; i++) {
		if (f[i].reg < 0) { /* padding: 4-16 bytes skipped */
			p |= (u64)(0xB + f[i].bytes / 4) << (4 * i);
			continue;
		}
		int a = AttrInfo_AddLoader(ai, f[i].reg, (GPU_FORMATS)f[i].fmt, f[i].count);
		if (a < 0) return 0;
		p |= (u64)a << (4 * i);
		used |= 1 << f[i].reg;
	}
	for (int r = 0; r < NUM_GX_REGS; r++)
		if (!(used & (1 << r))) {
			int a = AttrInfo_AddFixed(ai, r);
			if (a < 0) return 0;
			C3D_FixedAttribSet(a, 0.0f, 0.0f, r == REG_NRM ? 1.0f : 0.0f, r == REG_NRM ? 0.0f : 1.0f);
		}
	const int a = AttrInfo_AddFixed(ai, REG_IND_OFF); /* no offsets */
	if (a < 0) return 0;
	C3D_FixedAttribSet(a, 0.0f, 0.0f, 0.0f, 0.0f);
	*perm = p;
	return nf;
}

/* The uniforms for the mesh: positions in EFB pixels times `pscale`, light along +z, texture unit 0
 * from its own coordinate. */
static void vb_uniforms(float pscale, int lit, int tex)
{
	PicaGxUniforms u;
	memset(&u, 0, sizeof u);
	static const float ident[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
	pica_gx_projection(ident, &u);
	for (int r = 0; r < 4; r++) C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uF + r, u.F[r][0], u.F[r][1], u.F[r][2], u.F[r][3]);
	if (s_uEV >= 0) C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uEV, 0.0f, 0.0f, 0.0f, 0.0f);
	for (int r = 0; r < PICA_GX_MTX_ROWS; r++) {
		const int c = r % 3;
		C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uP + r, (c == 0) * pscale, (c == 1) * pscale, (c == 2) * pscale, 0.0f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uN + r, c == 0, c == 1, c == 2, 0.0f);
	}
	for (int r = 0; r < 6; r++) {
		C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uT + r, tex && r == 0 ? 1.0f / 1024 : 0, tex && r == 1 ? 1.0f / 1024 : 0, 0, 0);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uW + r, 0, 0, 0, 0);
	}
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uCS, 1, 1, 1, 1);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uCM, 0, 0, 0, 0);
	/* lit: GX lighting with one light far along +z, as the old fixed shade (0.35 + 0.65 N.L) */
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uAMB, 0.35f, 0.35f, 0.35f, 1.0f);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLP, 0, 0, 1e6f, 1.0f);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLC, 0.65f, 0.65f, 0.65f, 0.0f);
	C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uLF, 0, 1, 0, 0);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bCpu, false);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bPj, false);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bLit, lit != 0);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bL[0], lit != 0);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bL[1], false);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bA[0], false);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bA[1], false);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bS[0], false);
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bS[1], false);
	for (int k = 0; k < 3; k++) {
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bTu[k], tex && k == 0);
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, s_bTd[k], tex && k == 0);
	}
}

/* Waits for the frame just ended; its GPU ms, or -1 when it never finished. */
static double vb_wait(void)
{
	const double before = s_gpuMsSum;
	u64 t0 = osGetTime();
	while (!frame_begin_ex(C3D_FRAME_NONBLOCK)) {
		if (osGetTime() - t0 > 3000) return -1.0;
		svcSleepThread(500000);
	}
	return s_gpuMsSum - before;
}

/* One setup: `reps` passes over the index list, each in draws of `per_draw` indices (0: one draw
 * a pass); `touch` changes a uniform before every draw, as the game's draws do. */
static void vb_run(const char* name, const void* verts, int stride, const struct VbField* f, int nf,
                   const uint16_t* idx, int nidx, int reps, int per_draw, int touch, float pscale, int lit, int tex,
                   GPU_CULLMODE cull)
{
	u64 perm;
	if (!vb_attribs(f, nf, &perm)) {
		fprintf(stderr, "[vbench] %-44s attribute setup failed\n", name);
		return;
	}
	PicaState st;
	memset(&st, 0, sizeof st);
	st.write_mask = 0x0F;
	st.depth_func = GPU_ALWAYS;
	st.alpha_func = GPU_ALWAYS;
	st.cull = cull;
	st.blend_eq = st.blend_aeq = GPU_BLEND_ADD;
	st.blend_src = st.blend_asrc = GPU_ONE;
	st.blend_dst = st.blend_adst = GPU_ZERO;
	s_last_valid = 0;
	apply_state(&st, 0);
	vb_uniforms(pscale, lit, tex);
	s_bufValid = 0;
	set_buffer(verts, stride, nf, perm);
	const int chunk = per_draw > 0 ? per_draw : nidx;
	int draws = 0;
	for (int r = 0; r < reps; r++)
		for (int at = 0; at < nidx; at += chunk) {
			if (!cmd_room()) break;
			if (touch == 1) C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uCM, 0, 0, 0, (float)(draws & 1) * (1.0f / 512));
			if (touch == 2) /* a matrix's rows, as each object's draw loads PNMTX0 */
				for (int r = 0; r < 3; r++) {
					const float k = 1.0f + (float)(draws & 1) * (1.0f / 4096);
					C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uP + r, (r == 0) * k * pscale, (r == 1) * k * pscale,
					              (r == 2) * k * pscale, 0.0f);
					C3D_FVUnifSet(GPU_VERTEX_SHADER, s_uN + r, r == 0, r == 1, r == 2, 0.0f);
				}
			if (touch == 3 && s_vbTex[0].data) { /* a texture bound and the combiner set, as a material change */
				C3D_TexBind(0, &s_vbTex[draws & 1]);
				C3D_TexEnv* env = C3D_GetTexEnv(0);
				C3D_TexEnvInit(env);
				if (draws & 1) {
					C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
					C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
				} else {
					C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
					C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
				}
			}
			const int n = nidx - at < chunk ? nidx - at : chunk;
			C3D_DrawElements(s_vbPrim, n, C3D_UNSIGNED_SHORT, idx + at);
			draws++;
		}
	selftest_end();
	const double ms = vb_wait();
	const double n = (double)nidx * reps;
	if (ms < 0)
		fprintf(stderr, "[vbench] %-44s the GPU never finished\n", name);
	else
		fprintf(stderr, "[vbench] %-44s %6.2f ms  %5.0f ns/index  (%d draws, %.0fK indices, stride %d)\n", name, ms,
		        ms * 1e6 / n, draws, n / 1000.0, stride);
	fflush(stderr);
}

/* I1: the bring-up shader (position and colour in, the same out) over 16-byte vertices (f32
 * position, u8 colour), its projection uniform the EFB projection: what fewer outputs save. */
static void vb_run_min(const char* name, const void* verts, const uint16_t* idx, int nidx, int reps)
{
	DVLB_s* dvlb = DVLB_ParseFile((u32*)vshader_shbin, vshader_shbin_size);
	if (!dvlb) return;
	shaderProgram_s prog;
	shaderProgramInit(&prog);
	shaderProgramSetVsh(&prog, &dvlb->DVLE[0]);
	C3D_BindProgram(&prog);
	C3D_AttrInfo* ai = C3D_GetAttrInfo();
	AttrInfo_Init(ai);
	AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);
	AttrInfo_AddLoader(ai, 1, GPU_UNSIGNED_BYTE, 4);
	PicaGxUniforms u;
	memset(&u, 0, sizeof u);
	static const float ident[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
	pica_gx_projection(ident, &u);
	const int l = shaderInstanceGetUniformLocation(prog.vertexShader, "projection");
	for (int r = 0; r < 4 && l >= 0; r++) C3D_FVUnifSet(GPU_VERTEX_SHADER, l + r, u.F[r][0], u.F[r][1], u.F[r][2], u.F[r][3]);
	PicaState st;
	memset(&st, 0, sizeof st);
	st.write_mask = 0x0F;
	st.depth_func = GPU_ALWAYS;
	st.alpha_func = GPU_ALWAYS;
	st.cull = GPU_CULL_NONE;
	st.blend_eq = st.blend_aeq = GPU_BLEND_ADD;
	st.blend_src = st.blend_asrc = GPU_ONE;
	st.blend_dst = st.blend_adst = GPU_ZERO;
	s_last_valid = 0;
	apply_state(&st, 0);
	s_bufValid = 0;
	set_buffer(verts, 16, 2, 0x10);
	for (int r = 0; r < reps; r++) C3D_DrawElements(GPU_TRIANGLES, nidx, C3D_UNSIGNED_SHORT, idx);
	selftest_end();
	const double ms = vb_wait();
	fprintf(stderr, "[vbench] %-44s %6.2f ms  %5.0f ns/index  (%d draws, %.0fK indices, stride 16)\n", name, ms,
	        ms * 1e6 / ((double)nidx * reps), reps, nidx * reps / 1000.0);
	fflush(stderr);
	C3D_BindProgram(&s_prog);
	shaderProgramFree(&prog);
	DVLB_Free(dvlb);
	s_mode = MODE_NONE;
	s_gxLayoutValid = 0;
	s_gxMatricesLoaded = 0;
	s_fIsCpu = 0;
}

/* VRAM for the benchmark from the texture pool (it holds nearly all of VRAM from pica_init on, so
 * vramAlloc finds none): bank 0 from the pool's start, bank 1 from the copies' region on (VRAM's
 * second bank, 0x1F300000 up). Nothing else is in the pool before the game starts. */
static void* vb_vram(uint32_t bytes, int bank1)
{
	return pool_first_fit(bytes, NULL, 0, 0, bank1 ? s_copyLo : 0);
}
static int vb_bank(const void* p) { return p && (uintptr_t)p >= 0x1F300000u; }

/* Other cores copying memory while the GPU draws, as the game's threads do (their FCRAM traffic is
 * what the GPU's vertex fetch competes with in play). */
static volatile int s_vbBusyStop;
static volatile uint32_t s_vbBusyMB[2];
static void vb_busy(void* arg)
{
	const int k = (int)(intptr_t)arg;
	enum { N = 1u << 20 };
	uint8_t* a = (uint8_t*)malloc(N);
	uint8_t* b = (uint8_t*)malloc(N);
	if (a && b) {
		memset(a, k, N);
		while (!s_vbBusyStop) {
			memcpy(b, a, N);
			memcpy(a, b, N);
			s_vbBusyMB[k] += 2;
		}
	}
	free(a);
	free(b);
}
static Thread s_vbBusyT[2];
static int vb_busy_start(void)
{
	s_vbBusyStop = 0;
	s_vbBusyMB[0] = s_vbBusyMB[1] = 0;
	int n = 0;
	s_vbBusyT[0] = threadCreate(vb_busy, (void*)0, 16u << 10, 0x30, 2, false);
	if (s_vbBusyT[0]) n++;
	if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(80)))
		s_vbBusyT[1] = threadCreate(vb_busy, (void*)1, 16u << 10, 0x30, 1, false);
	if (s_vbBusyT[1]) n++;
	return n;
}
static void vb_busy_stop(double secs)
{
	s_vbBusyStop = 1;
	for (int k = 0; k < 2; k++)
		if (s_vbBusyT[k]) {
			threadJoin(s_vbBusyT[k], U64_MAX);
			threadFree(s_vbBusyT[k]);
			s_vbBusyT[k] = NULL;
		}
	fprintf(stderr, "[vbench] the other cores copied %lu + %lu MB (%.0f MB/s in all)\n", (unsigned long)s_vbBusyMB[0],
	        (unsigned long)s_vbBusyMB[1], secs > 0 ? (s_vbBusyMB[0] + s_vbBusyMB[1]) / secs : 0.0);
}

void pica_vertex_bench(void)
{
	if (!pica_init() || s_ovl) return;
	/* game-like vertices: f32 position, normal, three f32 coordinates, u8 colour and index (56) */
	struct V56 { float pos[3], nrm[3]; uint8_t clr[4]; float t0[2], t1[2], t2[2]; uint8_t mtx[4]; };
	/* compact: s16 position (x8, w unused), s8 normal, u8 colour, s16 coordinate, u8 index (24) */
	struct V24 { int16_t pos[4]; int8_t nrm[4]; uint8_t clr[4]; int16_t t0[2]; uint8_t mtx[4]; };
	static const struct VbField f56[] = {{REG_POS, GPU_FLOAT, 3, 12}, {REG_NRM, GPU_FLOAT, 3, 12},
	                                     {REG_CLR, GPU_UNSIGNED_BYTE, 4, 4}, {REG_TA, GPU_FLOAT, 2, 8},
	                                     {REG_TB, GPU_FLOAT, 2, 8}, {REG_TC, GPU_FLOAT, 2, 8},
	                                     {REG_IDX, GPU_UNSIGNED_BYTE, 4, 4}};
	static const struct VbField f24[] = {{REG_POS, GPU_SHORT, 4, 8}, {REG_NRM, GPU_BYTE, 4, 4},
	                                     {REG_CLR, GPU_UNSIGNED_BYTE, 4, 4}, {REG_TA, GPU_SHORT, 2, 4},
	                                     {REG_IDX, GPU_UNSIGNED_BYTE, 4, 4}};
	/* the game's packed resident layout: f32 position, s8 normal, u8 colour, s16 coordinate (24) */
	struct V24m { float pos[3]; int8_t nrm[4]; uint8_t clr[4]; int16_t t0[2]; };
	/* the game's usual decoded layout without matrix indices: f32 position, normal, colour, one coordinate (36) */
	struct V36 { float pos[3], nrm[3]; uint8_t clr[4]; float t0[2]; };
	/* position and colour only (16): I1, I2 */
	struct V16 { float pos[3]; uint8_t clr[4]; };
	static const struct VbField f16[] = {{REG_POS, GPU_FLOAT, 3, 12}, {REG_CLR, GPU_UNSIGNED_BYTE, 4, 4}};
	static const struct VbField f24m[] = {{REG_POS, GPU_FLOAT, 3, 12}, {REG_NRM, GPU_BYTE, 4, 4},
	                                      {REG_CLR, GPU_UNSIGNED_BYTE, 4, 4}, {REG_TA, GPU_SHORT, 2, 4}};
	static const struct VbField f36[] = {{REG_POS, GPU_FLOAT, 3, 12}, {REG_NRM, GPU_FLOAT, 3, 12},
	                                     {REG_CLR, GPU_UNSIGNED_BYTE, 4, 4}, {REG_TA, GPU_FLOAT, 2, 8}};
	_Static_assert(sizeof(struct V56) == 56 && sizeof(struct V24) == 24 && sizeof(struct V24m) == 24 &&
	               sizeof(struct V36) == 36, "vbench vertex sizes");
	const size_t uniqueVerts = VB_UNIQUE_TRIS * 3;
	struct V56* lin56 = (struct V56*)linearAlloc(VB_VERTS * sizeof(struct V56));
	struct V24* lin24 = (struct V24*)linearAlloc(VB_VERTS * sizeof(struct V24));
	struct V56* vram56 = (struct V56*)vb_vram(VB_VERTS * sizeof(struct V56), 0);
	struct V24* vram24 = (struct V24*)vb_vram(VB_VERTS * sizeof(struct V24), 0);
	/* D3's layout and the indices in each bank (optional: the lines that need one are skipped) */
	struct V36* vram36a = (struct V36*)vb_vram(VB_VERTS * sizeof(struct V36), 0);
	uint16_t* vidxa = (uint16_t*)vb_vram(VB_IDX * 2, 0);
	struct V36* vram36b = (struct V36*)vb_vram(VB_VERTS * sizeof(struct V36), 1);
	uint16_t* vidxb = (uint16_t*)vb_vram(VB_IDX * 2, 1);
	struct V56* uniq56 = (struct V56*)linearAlloc(uniqueVerts * sizeof(struct V56));
	struct V24m* lin24m = (struct V24m*)linearAlloc(VB_VERTS * sizeof(struct V24m));
	struct V36* lin36 = (struct V36*)linearAlloc(VB_VERTS * sizeof(struct V36));
	struct V16* lin16 = (struct V16*)linearAlloc(VB_VERTS * sizeof(struct V16));
	uint16_t* idx = (uint16_t*)linearAlloc(VB_IDX * 2);
	uint16_t* seq = (uint16_t*)linearAlloc(uniqueVerts * 2);
	uint16_t* idxw = (uint16_t*)linearAlloc(VB_IDX * 2);
	uint16_t* strip = (uint16_t*)linearAlloc(VB_STRIP * 2);
	uint8_t* linL = (uint8_t*)linearAlloc(VB_VERTS * 64);
	if (!lin56 || !lin24 || !vram56 || !vram24 || !uniq56 || !lin24m || !lin36 || !lin16 || !idx || !seq || !idxw ||
	    !strip || !linL) {
		fprintf(stderr, "[vbench] not enough memory; skipped\n");
		goto out;
	}
	fprintf(stderr, "[vbench] start: %d-vertex grid, %d indices a pass, triangles about 1/8 pixel\n", VB_VERTS, VB_IDX);
	fflush(stderr);
	for (int y = 0; y < VB_GRID; y++)
		for (int x = 0; x < VB_GRID; x++) {
			const float px = 288.0f + x * 0.5f, py = 160.0f + y * 0.5f;
			struct V56* a = &lin56[y * VB_GRID + x];
			memset(a, 0, sizeof *a);
			a->pos[0] = px;
			a->pos[1] = py;
			a->nrm[2] = 1.0f;
			a->clr[0] = (uint8_t)(x * 2);
			a->clr[1] = (uint8_t)(y * 2);
			a->clr[2] = a->clr[3] = 255;
			a->t0[0] = (float)x;
			a->t0[1] = (float)y;
			struct V24* b = &lin24[y * VB_GRID + x];
			memset(b, 0, sizeof *b);
			b->pos[0] = (int16_t)(px * 8);
			b->pos[1] = (int16_t)(py * 8);
			b->nrm[2] = 127;
			memcpy(b->clr, a->clr, 4);
			b->t0[0] = (int16_t)x;
			b->t0[1] = (int16_t)y;
			struct V24m* c = &lin24m[y * VB_GRID + x];
			memcpy(c->pos, a->pos, 12);
			c->nrm[0] = c->nrm[1] = c->nrm[3] = 0;
			c->nrm[2] = 64;
			memcpy(c->clr, a->clr, 4);
			c->t0[0] = (int16_t)x;
			c->t0[1] = (int16_t)y;
			struct V36* d = &lin36[y * VB_GRID + x];
			memcpy(d->pos, a->pos, 12);
			memcpy(d->nrm, a->nrm, 12);
			memcpy(d->clr, a->clr, 4);
			memcpy(d->t0, a->t0, 8);
			memcpy(lin16[y * VB_GRID + x].pos, a->pos, 12);
			memcpy(lin16[y * VB_GRID + x].clr, a->clr, 4);
		}
	{
		int n = 0;
		for (int y = 0; y + 1 < VB_GRID; y++)
			for (int x = 0; x + 1 < VB_GRID; x++) {
				const uint16_t i0 = (uint16_t)(y * VB_GRID + x), i1 = i0 + 1, i2 = i0 + VB_GRID, i3 = i2 + 1;
				idx[n++] = i0, idx[n++] = i2, idx[n++] = i1;
				idx[n++] = i1, idx[n++] = i2, idx[n++] = i3;
			}
		/* the same triangles with no vertex shared (the first VB_UNIQUE_TRIS of them) */
		for (size_t i = 0; i < uniqueVerts; i++) {
			uniq56[i] = lin56[idx[i]];
			seq[i] = (uint16_t)i;
		}
	}
	GSPGPU_FlushDataCache(lin56, VB_VERTS * sizeof(struct V56));
	GSPGPU_FlushDataCache(lin24, VB_VERTS * sizeof(struct V24));
	GSPGPU_FlushDataCache(uniq56, uniqueVerts * sizeof(struct V56));
	GSPGPU_FlushDataCache(lin24m, VB_VERTS * sizeof(struct V24m));
	GSPGPU_FlushDataCache(lin36, VB_VERTS * sizeof(struct V36));
	GSPGPU_FlushDataCache(lin16, VB_VERTS * sizeof(struct V16));
	GSPGPU_FlushDataCache(idx, VB_IDX * 2);
	GSPGPU_FlushDataCache(seq, uniqueVerts * 2);
	s_mode = MODE_NONE;
	s_gxLayoutValid = 0;
	s_gxMatricesLoaded = 0;
	s_fIsCpu = 0;
	if (!selftest_wait("vbench setup")) goto out;
	/* VRAM copies by the GPU (the CPU cannot write VRAM: a memcpy there was a data abort). They are
	 * queued in this frame, ahead of its draw list, and are done before setup C reads them. */
	GX_TextureCopy((u32*)lin56, 0, (u32*)vram56, 0, VB_VERTS * sizeof(struct V56), 8);
	GX_TextureCopy((u32*)lin24, 0, (u32*)vram24, 0, VB_VERTS * sizeof(struct V24), 8);
	fprintf(stderr, "[vbench] VRAM: 56B at %p, D3 at %p (bank %d) and %p (bank %d), indices at %p and %p\n",
	        (void*)vram56, (void*)vram36a, vb_bank(vram36a), (void*)vram36b, vb_bank(vram36b), (void*)vidxa, (void*)vidxb);
	if (vram36a) GX_TextureCopy((u32*)lin36, 0, (u32*)vram36a, 0, VB_VERTS * sizeof(struct V36), 8);
	if (vidxa) GX_TextureCopy((u32*)idx, 0, (u32*)vidxa, 0, (VB_IDX * 2 + 15) & ~15, 8);
	if (vram36b) GX_TextureCopy((u32*)lin36, 0, (u32*)vram36b, 0, VB_VERTS * sizeof(struct V36), 8);
	if (vidxb) GX_TextureCopy((u32*)idx, 0, (u32*)vidxb, 0, (VB_IDX * 2 + 15) & ~15, 8);
	const int R = 3;
	/* V: where the vertices and indices are (FCRAM, VRAM bank 0 or 1), D3's 36-byte layout and A's,
	 * then the same with the other cores copying memory meanwhile, as in play. */
	for (int busy = 0; busy < 2; busy++) {
		const int nb = busy ? vb_busy_start() : 0;
		const u64 t0 = osGetTime();
		const char* sfx = busy ? ", CPU busy" : "";
		char name[80];
#define VB_V(label, v, st, f, nf, ix)                                                                       \
	do {                                                                                                    \
		if ((v) && (ix)) {                                                                                  \
			snprintf(name, sizeof name, "%s%s", label, sfx);                                               \
			vb_run(name, v, st, f, nf, ix, VB_IDX, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);                     \
		}                                                                                                   \
	} while (0)
		if (busy) fprintf(stderr, "[vbench] %d other cores copying memory\n", nb);
		VB_V("V1 D3 36B: vertices FCRAM, indices FCRAM", lin36, 36, f36, 4, idx);
		VB_V("V2 D3: vertices VRAM0, indices FCRAM", vram36a, 36, f36, 4, idx);
		VB_V("V3 D3: vertices FCRAM, indices VRAM0", lin36, 36, f36, 4, vidxa);
		VB_V("V4 D3: vertices VRAM0, indices VRAM0", vram36a, 36, f36, 4, vidxa);
		VB_V("V5 D3: vertices VRAM1, indices VRAM1", vram36b, 36, f36, 4, vidxb);
		VB_V("V6 A 56B: vertices FCRAM, indices FCRAM", lin56, 56, f56, 7, idx);
		VB_V("V7 A: vertices VRAM0, indices VRAM0", vram56, 56, f56, 7, vidxa);
		VB_V("V1' again (repeatability)", lin36, 36, f36, 4, idx);
#undef VB_V
		if (busy) vb_busy_stop((osGetTime() - t0) / 1000.0);
	}
	vb_run("A  f32 56B, FCRAM, lit + tex0 (as the game)", lin56, 56, f56, 7, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);
	vb_run("A' again (repeatability)", lin56, 56, f56, 7, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);
	vb_run("B  shortest shader (no light, no tex)", lin56, 56, f56, 7, idx, VB_IDX, R, 0, 0, 1.0f, 0, 0, GPU_CULL_NONE);
	vb_run("C  vertices in VRAM", vram56, 56, f56, 7, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);
	vb_run("D  s16/s8 24B, FCRAM", lin24, 24, f24, 5, idx, VB_IDX, R, 0, 0, 1.0f / 8, 1, 1, GPU_CULL_NONE);
	vb_run("E  s16/s8 24B, VRAM", vram24, 24, f24, 5, idx, VB_IDX, R, 0, 0, 1.0f / 8, 1, 1, GPU_CULL_NONE);
	vb_run("D2 f32 pos + s8/s16 24B, FCRAM (game packed)", lin24m, 24, f24m, 4, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1,
	       GPU_CULL_NONE);
	vb_run("D3 f32 36B, FCRAM (game decoded)", lin36, 36, f36, 4, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);
	vb_run("D3s as D3, shortest shader (no light, no tex)", lin36, 36, f36, 4, idx, VB_IDX, R, 0, 0, 1.0f, 0, 0,
	       GPU_CULL_NONE);
	vb_run("D3l as D3, light only", lin36, 36, f36, 4, idx, VB_IDX, R, 0, 0, 1.0f, 1, 0, GPU_CULL_NONE);
	vb_run("D3t as D3, tex0 only", lin36, 36, f36, 4, idx, VB_IDX, R, 0, 0, 1.0f, 0, 1, GPU_CULL_NONE);
	vb_run("D4 as D2, draws of 252, uniform set each", lin24m, 24, f24m, 4, idx, VB_IDX, R, 252, 1, 1.0f, 1, 1,
	       GPU_CULL_NONE);
	vb_run("D5 as D3, draws of 252, uniform set each", lin36, 36, f36, 4, idx, VB_IDX, R, 252, 1, 1.0f, 1, 1,
	       GPU_CULL_NONE);
	vb_run("I2 f32 pos + colour 16B, game shader (6 outputs)", lin16, 16, f16, 2, idx, VB_IDX, R, 0, 0, 1.0f, 0, 0,
	       GPU_CULL_NONE);
	vb_run_min("I1 the same, a 2-output shader", lin16, idx, VB_IDX, R);
	vb_run("F  no vertex shared (no reuse)", uniq56, 56, f56, 7, seq, (int)uniqueVerts, R * 3, 0, 0, 1.0f, 1, 1,
	       GPU_CULL_NONE);
	vb_run("G  draws of 252 indices, uniform set each", lin56, 56, f56, 7, idx, VB_IDX, R, 252, 1, 1.0f, 1, 1,
	       GPU_CULL_NONE);
	vb_run("G2 as G, a matrix's 6 rows set each", lin56, 56, f56, 7, idx, VB_IDX, R, 252, 2, 1.0f, 1, 1, GPU_CULL_NONE);
	if (C3D_TexInit(&s_vbTex[0], 64, 64, GPU_RGBA8) && C3D_TexInit(&s_vbTex[1], 64, 64, GPU_RGBA8)) {
		memset(s_vbTex[0].data, 0x80, s_vbTex[0].size);
		memset(s_vbTex[1].data, 0xC0, s_vbTex[1].size);
		GSPGPU_FlushDataCache(s_vbTex[0].data, s_vbTex[0].size);
		GSPGPU_FlushDataCache(s_vbTex[1].data, s_vbTex[1].size);
		vb_run("G3 as G, a texture bound + combiner set each", lin56, 56, f56, 7, idx, VB_IDX, R, 252, 3, 1.0f, 1, 1,
		       GPU_CULL_NONE);
		C3D_TexDelete(&s_vbTex[0]);
		C3D_TexDelete(&s_vbTex[1]);
		memset(s_vbTex, 0, sizeof s_vbTex);
		passthrough_from(0);
	}
	vb_run("H  every triangle culled (back faces)", lin56, 56, f56, 7, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1,
	       GPU_CULL_BACK_CCW);
	vb_run("H' every triangle culled (front faces)", lin56, 56, f56, 7, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1,
	       GPU_CULL_FRONT_CCW);
	/* W: D3's triangles in vertical bands of w quads, each band top to bottom: a vertex's second use
	 * (by the next row of quads) comes 6w indices after its first, so the bands at which the cost
	 * drops give the size of the GPU's post-transform vertex cache (rows the full width, as D3:
	 * each vertex shaded about twice; narrow enough bands: about once). */
	vb_run("D3 again (rows the full width)", lin36, 36, f36, 4, idx, VB_IDX, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);
	{
		static const int widths[] = {2, 3, 4, 6, 8, 12, 16, 32};
		for (size_t k = 0; k < sizeof widths / sizeof widths[0]; k++) {
			const int w = widths[k];
			int n = 0;
			for (int x0 = 0; x0 + 1 < VB_GRID; x0 += w)
				for (int y = 0; y + 1 < VB_GRID; y++)
					for (int x = x0; x < x0 + w && x + 1 < VB_GRID; x++) {
						const uint16_t i0 = (uint16_t)(y * VB_GRID + x), i1 = i0 + 1, i2 = i0 + VB_GRID, i3 = i2 + 1;
						idxw[n++] = i0, idxw[n++] = i2, idxw[n++] = i1;
						idxw[n++] = i1, idxw[n++] = i2, idxw[n++] = i3;
					}
			GSPGPU_FlushDataCache(idxw, VB_IDX * 2);
			char name[64];
			snprintf(name, sizeof name, "W%-2d D3 in bands %d quads wide", w, w);
			vb_run(name, lin36, 36, f36, 4, idxw, n, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);
		}
	}
	/* S: D3's triangles as triangle strips (one index a triangle instead of three), compare the ms
	 * with D3's: S1 one strip a row, all joined into one draw; S8/S16 strips across bands of 8 and
	 * 16 quads (as W8/W16), joined the same way. */
	{
		static const int widths[] = {VB_GRID - 1, 8, 16};
		for (size_t k = 0; k < sizeof widths / sizeof widths[0]; k++) {
			const int w = widths[k];
			int n = 0;
			for (int x0 = 0; x0 + 1 < VB_GRID; x0 += w)
				for (int y = 0; y + 1 < VB_GRID; y++) {
					const int x1 = x0 + w < VB_GRID - 1 ? x0 + w : VB_GRID - 1;
					if (n + 2 * (x1 - x0 + 1) + 2 > VB_STRIP) break;
					if (n) { /* join: the last index again, then this strip's first */
						strip[n] = strip[n - 1];
						n++;
						strip[n++] = (uint16_t)(y * VB_GRID + x0);
					}
					for (int x = x0; x <= x1; x++) {
						strip[n++] = (uint16_t)(y * VB_GRID + x);
						strip[n++] = (uint16_t)((y + 1) * VB_GRID + x);
					}
				}
			GSPGPU_FlushDataCache(strip, (size_t)n * 2);
			char name[64];
			if (k == 0) snprintf(name, sizeof name, "S1 D3 as strips, one a row (one draw)");
			else snprintf(name, sizeof name, "S%-2d D3 as strips across bands of %d", w, w);
			s_vbPrim = GPU_TRIANGLE_STRIP;
			vb_run(name, lin36, 36, f36, 4, strip, n, R, 0, 0, 1.0f, 1, 1, GPU_CULL_NONE);
			s_vbPrim = GPU_TRIANGLES;
		}
	}
	/* L: what each part of a layout costs, from D3's 36 bytes (f32 position and normal, u8 colour,
	 * f32 coordinate) to A's 56 and the game's: the matrix-index block the game stores (12 bytes, 4
	 * read and 8 skipped by a padding entry), more coordinates, and A padded to 64 bytes. */
	{
		enum { P_POS, P_NRM, P_CLR, P_T0, P_T1, P_T2, P_IDX, P_PAD4, P_PAD8 };
		static const struct VbField part[] = {{REG_POS, GPU_FLOAT, 3, 12}, {REG_NRM, GPU_FLOAT, 3, 12},
		                                      {REG_CLR, GPU_UNSIGNED_BYTE, 4, 4}, {REG_TA, GPU_FLOAT, 2, 8},
		                                      {REG_TB, GPU_FLOAT, 2, 8}, {REG_TC, GPU_FLOAT, 2, 8},
		                                      {REG_IDX, GPU_UNSIGNED_BYTE, 4, 4}, {-1, 0, 0, 4}, {-1, 0, 0, 8}};
		static const struct { const char* name; int n, parts[9]; } lay[] = {
		    {"L1 D3 + matrix index (40B)", 5, {P_POS, P_NRM, P_CLR, P_T0, P_IDX}},
		    {"L2 D3 + the game's matrix block (48B, 8 skipped)", 6, {P_POS, P_NRM, P_CLR, P_T0, P_IDX, P_PAD8}},
		    {"L3 D3 + 4 bytes skipped (40B)", 5, {P_POS, P_NRM, P_CLR, P_T0, P_PAD4}},
		    {"L4 D3 + coordinate 1 (44B)", 5, {P_POS, P_NRM, P_CLR, P_T0, P_T1}},
		    {"L5 D3 + coordinates 1, 2 (52B)", 6, {P_POS, P_NRM, P_CLR, P_T0, P_T1, P_T2}},
		    {"L6 A (56B, as line A)", 7, {P_POS, P_NRM, P_CLR, P_T0, P_T1, P_T2, P_IDX}},
		    {"L7 A + 8 bytes skipped (64B)", 8, {P_POS, P_NRM, P_CLR, P_T0, P_T1, P_T2, P_IDX, P_PAD8}},
		    {"L8 position, colour, coordinate (24B, unlit)", 3, {P_POS, P_CLR, P_T0}},
		    {"L9 position, normal (24B)", 2, {P_POS, P_NRM}},
		};
		for (size_t k = 0; k < sizeof lay / sizeof lay[0]; k++) {
			struct VbField f[9];
			int stride = 0;
			for (int j = 0; j < lay[k].n; j++) {
				f[j] = part[lay[k].parts[j]];
				stride += f[j].bytes;
			}
			for (int v = 0; v < VB_VERTS; v++) {
				const struct V56* a = &lin56[v];
				uint8_t* o = linL + (size_t)v * stride;
				for (int j = 0; j < lay[k].n; j++) {
					const void* src = NULL;
					switch (lay[k].parts[j]) {
					case P_POS: src = a->pos; break;
					case P_NRM: src = a->nrm; break;
					case P_CLR: src = a->clr; break;
					case P_T0: src = a->t0; break;
					case P_T1: src = a->t1; break;
					case P_T2: src = a->t2; break;
					case P_IDX: src = a->mtx; break;
					}
					if (src) memcpy(o, src, (size_t)f[j].bytes);
					else memset(o, 0, (size_t)f[j].bytes);
					o += f[j].bytes;
				}
			}
			GSPGPU_FlushDataCache(linL, (size_t)VB_VERTS * stride);
			const int lit = lay[k].parts[1] == P_NRM;
			vb_run(lay[k].name, linL, stride, f, lay[k].n, idx, VB_IDX, R, 0, 0, 1.0f, lit, lay[k].n > 2, GPU_CULL_NONE);
		}
	}
	fprintf(stderr, "[vbench] done\n");
out:
	if (lin56) linearFree(lin56);
	if (lin24) linearFree(lin24);
	if (vram56) pool_free(vram56);
	if (vram24) pool_free(vram24);
	if (vram36a) pool_free(vram36a);
	if (vidxa) pool_free(vidxa);
	if (vram36b) pool_free(vram36b);
	if (vidxb) pool_free(vidxb);
	if (uniq56) linearFree(uniq56);
	if (lin24m) linearFree(lin24m);
	if (lin36) linearFree(lin36);
	if (lin16) linearFree(lin16);
	if (idx) linearFree(idx);
	if (seq) linearFree(seq);
	if (idxw) linearFree(idxw);
	if (strip) linearFree(strip);
	if (linL) linearFree(linL);
	/* the GPU state, buffer and uniforms here were the benchmark's own */
	s_mode = MODE_NONE;
	s_gxLayoutValid = 0;
	s_gxMatricesLoaded = 0;
	s_fIsCpu = 0;
	s_bufValid = 0;
	s_last_valid = 0;
	if (s_in_frame) selftest_end(); /* an empty frame: the last timed one has finished */
}

/* ---- per-draw GPU check (pica_set_gpu_check) -------------------------------------------------- */
/* Each draw is submitted on its own and waited for (2 s timeout), so a draw the GPU never finishes
 * is named in the log with its vertex layout, textures and combiner stages. Very slow; diagnosis
 * only. */
void pica_set_gpu_check(int on) { s_check = on; }

static void describe_state(const PicaState* st)
{
	fprintf(stderr, "[gpucheck]   state: depth test %u func %u write %u, blend %u eq %u src %u dst %u / a eq %u src %u dst %u, "
	        "mask %02x, cull %u, scissor %u (%u,%u)-(%u,%u), alpha test %u func %u ref %u, stages %u, buf %02x/%02x %08lx\n",
	        st->depth_test, st->depth_func, st->depth_write, st->blend, st->blend_eq, st->blend_src, st->blend_dst,
	        st->blend_aeq, st->blend_asrc, st->blend_adst, st->write_mask, st->cull, st->scissor, st->sc_x0, st->sc_y0,
	        st->sc_x1, st->sc_y1, st->alpha_test, st->alpha_func, st->alpha_ref, st->nstages, st->buf_rgb, st->buf_alpha,
	        (unsigned long)st->buf_color);
	for (int u = 0; u < PICA_MAX_TEX; u++) {
		const PicaTex* t = st->tex[u];
		if (!t) continue;
		fprintf(stderr, "[gpucheck]   texture %d: %ux%u fmt %d data %p (phys %08lx) %s, wrap %u/%u, %s/%s\n", u,
		        t->tex.width, t->tex.height, (int)t->tex.fmt, t->tex.data,
		        (unsigned long)osConvertVirtToPhys(t->tex.data), t->rt ? "EFB copy" : "uploaded", st->wrap_s[u],
		        st->wrap_t[u], st->linear[u] & 1 ? "linear" : "nearest", st->linear[u] & 2 ? "linear" : "nearest");
	}
	for (int i = 0; i < st->nstages && i < PICA_MAX_STAGES; i++) {
		const PicaTevStage* g = &st->stage[i];
		fprintf(stderr, "[gpucheck]   stage %d: src %03x/%03x op %03x/%03x fn %u/%u scale %u/%u const %08lx\n", i,
		        g->src_rgb, g->src_alpha, g->op_rgb, g->op_alpha, g->func_rgb, g->func_alpha, g->scale_rgb,
		        g->scale_alpha, (unsigned long)g->color);
	}
}

static void gpu_check(const char* kind, const PicaGxLayout* L, uint32_t nidx, const PicaState* st)
{
	if (!s_check || !s_in_frame) return;
	s_checkDraws++;
	flush_rings();
	frame_end();
	s_in_frame = 0;
	s_last_valid = 0;
	u64 t0 = osGetTime();
	while (!frame_begin_ex(C3D_FRAME_NONBLOCK)) {
		if (osGetTime() - t0 > 2000) {
			fprintf(stderr, "[gpucheck] HUNG on draw %u of frame %u (%lu checked): %s, %lu indices\n",
			        (unsigned)s_frameDraws, (unsigned)s_checkFrames, (unsigned long)s_checkDraws, kind, (unsigned long)nidx);
			if (L)
				fprintf(stderr, "[gpucheck]   layout: stride %u, normal %d, colour %d, tex %d %d %d, matrix %d (fixed %d)\n",
				        L->stride, L->off_nrm, L->off_clr, L->off_tex[0], L->off_tex[1], L->off_tex[2], L->off_mtx,
				        L->fixed_idx);
			if (st) describe_state(st);
			fflush(stderr);
			s_where = "GPU check: a draw hung the GPU (see log)";
			s_check = 0;
			for (;;) svcSleepThread(1000000000LL); /* the GPU is gone; keep the log as it is */
		}
		svcSleepThread(200000);
	}
}

/* Most vertex-ring bytes one frame used since the last call (one ring half's capacity:
 * pica_ring_capacity). */
uint32_t pica_ring_peak(void)
{
	s_ringPeak = s_ringPeakNow;
	s_ringPeakNow = 0;
	return s_ringPeak;
}
uint32_t pica_ring_capacity(void) { return VTX_RING_BYTES; }

int pica_kernel_threads(void)
{
	Handle rl;
	ResourceLimitType what = RESLIMIT_THREAD;
	s64 cur = -1;
	if (R_FAILED(svcGetResourceLimit(&rl, CUR_PROCESS_HANDLE)))
		return -1;
	svcGetResourceLimitCurrentValues(&cur, rl, &what, 1);
	svcCloseHandle(rl);
	return (int)cur;
}

/* ---- the HOME Menu ------------------------------------------------------------------------------
 * While the HOME Menu is up it has the GPU, and the application's GPU work waits for its return.
 * The render thread drew on all the same, supplying each missing completion after 500 ms, and an
 * app closed from the HOME Menu then never ended (the next app's screen stayed black: its last
 * calls into the GPU service had no GPU to finish them). So on suspend (the APT hook, on the main
 * thread, before citro3d's and GSP's) the thread that draws stops at its next frame start, once
 * the GPU has finished what it was given, and waits in the kernel until the app is back. Closed
 * instead, it stays there, and the quit parks it. Back from the HOME Menu, every setting is sent
 * again: the HOME Menu used the GPU in between. The rest of the app waits too (sms3ds_suspended,
 * pad_3ds.h): with only the drawing stopped, the game ran on behind the HOME Menu and it lagged. */
static LightEvent s_resumed;
static volatile int s_paused;
static void pica_apt_hook(APT_HookType hook, void* param)
{
	(void)param;
	if (hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP) {
		static int s_evtReady;
		if (!s_evtReady) LightEvent_Init(&s_resumed, RESET_STICKY), s_evtReady = 1;
		LightEvent_Clear(&s_resumed);
		s_paused = 0;
		__dmb();
		s_suspendReq = 1;
		sms3ds_set_suspended(1); /* the game, the retrace timer and the status screen wait too */
		/* up to 300 ms for it to stop (a frame start comes within one frame) */
		for (int i = 0; i < 60 && !s_paused; i++) svcSleepThread(5000000LL);
		fprintf(stderr, "[pica] suspended: the drawing %s\n", s_paused ? "stopped between frames" : "did not stop within 300 ms");
	} else if (hook == APTHOOK_ONRESTORE || hook == APTHOOK_ONWAKEUP) {
		if (!s_suspendReq) return;
		s_suspendReq = 0;
		__dmb();
		LightEvent_Signal(&s_resumed);
		sms3ds_set_suspended(0);
	}
	/* APTHOOK_ONEXIT: left as it is (the quit follows) */
}
static void suspend_pause(void)
{
	u32 id = 0;
	svcGetThreadId(&id, CUR_THREAD_HANDLE);
	if (id == s_initThread) return; /* the main thread runs the hook: it cannot wait for itself */
	/* what the GPU was given first, while it is still the app's (at most 200 ms) */
	for (int i = 0; i < 1000; i++) {
		if (s_ovl ? !s_ovRunning || gxCmdQueueWait(s_ovRunning, 0) : !s_queue || gxCmdQueueWait(s_queue, 0)) break;
		svcSleepThread(200000);
	}
	s_paused = 1;
	while (s_suspendReq) {
		LightEvent_WaitTimeout(&s_resumed, 100000000LL);
		park_if_stopping(); /* closed from the HOME Menu */
	}
	s_paused = 0;
	/* the HOME Menu's settings in the GPU now: ours all sent again */
	s_last_valid = 0;
	s_gxLayoutValid = 0;
	s_bufValid = 0;
	s_mode = MODE_NONE;
	s_texGen++;
	memset(s_boundValid, 0, sizeof s_boundValid);
	fprintf(stderr, "[pica] resumed: drawing again, every setting sent again\n");
}

