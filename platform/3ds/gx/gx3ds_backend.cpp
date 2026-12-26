// 3DS back end for the sms_gx front half (gx_api.cpp, gx_fifo.cpp, gx_vert.cpp, gx_trace.cpp).
//
// The front half turns every GX/GD call, write-gather-pipe byte and display list into register
// writes (g, the BP/CP/XF file) and decodes each primitive's vertices into a packed batch. It
// reaches the renderer only through the functions defined here (see gx_internal.h). This file
// is written for the PICA200:
//   * drawBatch() transforms each batch on the CPU as sms-pc-port's vertex shader does
//     (position matrix from XF memory, GX projection, GX viewport) into EFB pixels and hands
//     the triangles to platform/3ds/pica (citro3d);
//   * the rasterised colour is the channel's material or vertex colour, shaded by the normal
//     when lighting is on; depth test and blending follow the BP registers;
//   * GX textures are decoded and cached, and the TEV stages are translated into PICA texture
//     combiner stages (translateTev);
//   * display copies present the frame.
// Interface is sms-pc-port's (MIT), the implementation is independent.
#include "gx_internal.h"
#include "../pica/pica_draw.h"
#include "gx3ds_tevsym.h"
#include "slab_alloc.h"
#include <float.h>
#include <malloc.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <unordered_map>
#include <vector>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <sys/stat.h>  // mkdir (etc1_textures' SD card cache)
#include "../texprep/texconv.h"
#include "../texprep/texprep.h"  // etc1_textures: the encodes' names, and the encoder

namespace gx {

// ---- globals the front half expects from its renderer -------------------------------------
uint32_t g_displayFrames = 0;
double g_presentWaited = 0, g_presentDrain = 0, g_flushSeconds = 0;
bool g_gxStats = false;

// Counters, readable from the 3DS side (platform/3ds/gx/gx3ds_backend.h).
struct Stats {
	uint32_t frames, batches, vertices, triangles, lines, points, copies;
};
static Stats s_stats;
static Stats s_frame;  // the frame in progress

// ---- the batch --------------------------------------------------------------------------
// The game thread (the GX front half) builds each batch here; flushBatch hands it to the renderer
// as a draw record (render thread, below), which draws it from its own copy (r_verts, r_idx).
static bool s_ready;
// Small mipmapped textures uploaded with their mip levels (the texture cache; GX3DS_SetMips,
// settings.txt mipmaps).
static int s_mips = 2;  // 0 level 0 only, 1 small ones (3+ levels, at most 256x256), 2 all
extern "C" void GX3DS_SetMips(int mode) { s_mips = mode; }
static bool s_etc1On;  // settings.txt etc1_textures (textureForMap, etcWorker below)
extern "C" void GX3DS_SetEtc1(int on) { s_etc1On = on != 0; }
// etc1_min_quality: encodes under this (hundredths of a dB against the disc's colours) stay decoded.
static uint32_t s_etcFloor = 0, s_etcKept;
extern "C" void GX3DS_SetEtc1MinQuality(int db) { s_etcFloor = db < 0 ? 0 : uint32_t(db) * 100; }
// The ETC1 worker's queues (etcWorker: s_etcIn, then s_etcOut) and whether it runs: 1, or -1 when
// none could start (no encodes then); 0 not asked yet. Encodes swapped in, and the KB before and after.
static std::atomic<uint32_t> s_etcInHead{0}, s_etcInTail{0}, s_etcOutHead{0}, s_etcOutTail{0};
static int s_etcWorker;
static uint32_t s_etcSwaps, s_etcSwapKB[2];
static bool s_etc1Now;  // autorun.txt etc1_now: encodes made at upload, on the render thread (to fill the SD card's)
extern "C" void GX3DS_SetEtc1Now(int on) { s_etc1Now = on != 0; }
static uint32_t s_pictures;  // 2D pictures drawn from the pack at their drawn size (#137)
static uint32_t s_etcLoads, s_etcMisses, s_etcDirectLoads;  // encodes read from the SD card, and uploads that found none
static uint64_t s_etcLoadTicks;
static int s_tex16;    // settings.txt texture_16bit (smallTexFormat): 0 off, 1 CMPR only, 2 on
extern "C" void GX3DS_SetTex16(int mode) { s_tex16 = mode; }
// settings.txt texture_rgb5a3 (lossy, docs/LOSSY.md): RGB5A3 textures that mix opaque and
// translucent texels in RGBA4 (16 bits) instead of RGBA8 (32). Their translucent texels are 4 bits
// a channel in RGB5A3, exact in RGBA4; only the opaque ones lose their lowest bit (5 -> 4). The
// HUD's have been so since hud_texture_format. In the 2026-12-14 count (Azahar, nine stages) they
// were the only textures kept in 32 or 24 bits: 2-443 KB a stage.
static bool s_rgb5a3Rgba4 = true;
extern "C" void GX3DS_SetRgb5a3(int rgba4) { s_rgb5a3Rgba4 = rgba4 != 0; }
static bool s_tex4 = true;  // settings.txt texture_4bit (smallTexFormat): L4 for 4-bit grey (I4 too)
extern "C" void GX3DS_SetTex4(int on) { s_tex4 = on != 0; }
// settings.txt pack_textures (#169; plainLoad): 0 off, 1 on, 2 check; counted for [perf].
static int s_plainMode = 1;
static bool s_plainSettings = true;
static uint32_t s_plainLoads, s_plainSame, s_plainDiffer, s_plainMissing;
static uint32_t s_stubDraws, s_stubMissing, s_stubIndirect;  // #278: draws of stripped textures, and those the pack could not serve
static std::mutex s_pfLock;  // the read-ahead textures (GX3DS_PackPrefetch) and these counts
static uint32_t s_pfHits, s_pfMisses, s_pfFiles, s_pfReads;
static uint32_t s_pfRelief, s_pfReliefKB;  // pfRelief: times the read-ahead gave way to a texture, KB freed
static uint64_t s_pfBytes, s_pfTicks;
static void pfAgeLocked();
static size_t pfHeldLocked();
static uint64_t s_plainTicks;
static bool s_tevSymOn = true;  // settings.txt tev_compiler (tevSymImprove)
extern "C" void GX3DS_SetTevCompiler(int on) { s_tevSymOn = on != 0; }
static uint64_t s_arenaDrawVerts, s_arenaUploadBytes; // resident vertices drawn, stored (display-list arena)
// [perf]: the TEV cache's hits, misses and clears, and drawTriangles' TEV time by part: the
// registers read (readTev), the state, key and lookup, the translation (misses), the rest.
static uint64_t s_tevHits, s_tevMisses, s_tevClears, s_tevPartTicks[4];
static uint32_t s_tevSymChecks, s_tevSymCompiles, s_tevSymUsed;  // tevSymImprove: checks, compiles, compiled setups drawn
// Pixel metrics (pixMetricCount): counting since a clear (GX thread), its pixels passed and
// triangles; the value a draw-sync callback reads (game thread, streamTokenPoll).
static bool s_pmActive, s_pmInToken;
// The goop counters' saved results (pixMetricCount): kept while the map's memory takes no readback
// (pica_readback_gen) and the stage stays (a new stage's maps are set up where the last one's were).
static std::atomic<uint32_t> s_pmStage{0};
static uint32_t s_pmHistReused, s_pmRasterReused, s_pmHistKept;
static uint32_t s_pmCount, s_pmTris, s_pmTokenValue;
static uint32_t s_tevEntries;
// Vertex reuse in the resident runs drawn (runReuse): what the GPU's post-transform vertex cache
// could save with duplicate vertices merged. Indices, vertices stored, then the run stats.
enum { RS_TRIS, RS_STRIP, RS_DISTINCT, RS_C8, RS_C16, RS_C32, RS_D8, RS_D16, RS_D32, RS_T16, RS_S16, kRunStat };
static uint64_t s_reuse[2 + kRunStat], s_reuse0[2 + kRunStat];
// Render thread: changes to anything a draw's TEV setup, textures and PICA state are worked out from
// (s_rsGen: BP, XF and konst registers, TLUTs, texture images, the copy destination, EFB copies;
// not XF memory, the matrices), the draws that came with none since the last draw, and the draws
// that took the last draw's setup (drawTriangles), for the [perf] lines.
static uint32_t s_rsGen, s_rsGenLastDraw, s_drawsSameState, s_drawsCounted, s_drawsFast;
// The draw state's generation (pica_draw_same, pica_draw.h): changed whenever drawTriangles works
// the PICA state out afresh for a change (not for a draw_state_check rebuild of an unchanged one,
// which the check compares) or a CPU-path draw changes its projection flag; so a draw with the same
// number gives pica_draw the same state and layout as the last, and its compares are skipped.
static uint32_t s_stGen = 1;
// settings.txt draw_state_check (GX3DS_SetDrawStateCheck): the draws that could take the last draw's
// setup work it out, compared with it (checked, differing).
static bool s_fpCheck;
static uint32_t s_fpChecked, s_fpDiffer;
// Resident runs store each distinct vertex once (arenaUpload; GX3DS_SetMergeDuplicates), and those
// drawn where order makes no difference have their triangles reordered for the GPU's vertex cache
// (GX3DS_SetReorder). Reordered runs drawn, and those of them drawn where order matters, for [perf].
static bool s_mergeDup = true, s_reorder = true;
static uint64_t s_reordDraws, s_reordUnsafe;
// Runs stored, by indices, by what decided their order (orderWhy): reordered, then kept for
// blending or a logic op, no depth test, no depth update, a compare that does not order.
static uint64_t s_reordWhy[5];
// Vertices drawn per frame by vertex format (VtxFmtBits): which layouts the GPU fetches.
static uint64_t s_fmtVerts[1u << 13], s_fmtVerts0[1u << 13];
static uint64_t s_perfArenaDraw0, s_perfArenaUp0;
// Vertices copied into batches instead: display-list runs not resident (appendDecoded) and decoded
// draws (uncached lists, direct GXBegin/End); of the runs, those that found no room or were too
// big for 16-bit indices (arenaUpload).
static uint64_t s_copyRunVerts, s_copyDirectVerts, s_aNoRoomVerts, s_aTooBigVerts, s_perfCopy0[4];
// The batch's packed vertices (layout: vtxFmtLayout(s_bfmt)). The front half decodes them straight
// into the render queue, where the batch's draw record will be (render thread, below): flushBatch
// writes the record's header in front of them and its indices after them, and nothing is copied.
// A batch that outgrows the queue's room moves to the heap (and is copied into its record).
static uint8_t* rcOpenBatch(size_t* cap);   // the queue room for a batch's vertices
static void rcBatchRoom(size_t bytes);      // waits until the batch may use that many bytes of it
static uint32_t s_batchToHeap;
class BatchBuf {
public:
	uint8_t* data() { return p_; }
	uint8_t* end() { return p_ + n_; }
	size_t size() const { return n_; }
	bool inRing() const { return ring_; }
	void resize(size_t sz) {
		ensure(sz);
		n_ = sz;
	}
	void insert(uint8_t*, const uint8_t* b, const uint8_t* e) {
		const size_t k = size_t(e - b), at = n_;
		ensure(at + k);
		memcpy(p_ + at, b, k);
		n_ = at + k;
	}
	void moveToHeap() {
		if (ring_) toHeap(n_);
	}
	void clear() {
		n_ = 0;
		open_ = ring_ = false;
	}
	// The heap copy given back (between frames, no batch open): one big batch at a stage's start
	// grows it to MBs (Sand Bird, 2 MB), and kept for the session it sat in the heap's middle once
	// the stage's other blocks around it were freed (#222). Returns the bytes freed.
	size_t releaseHeap() {
		if (open_) return 0;
		const size_t b = heap_.capacity();
		std::vector<uint8_t>().swap(heap_);
		return b;
	}

private:
	void open() {
		p_ = rcOpenBatch(&cap_);
		ring_ = p_ != nullptr;
		room_ = 0;
		if (!ring_) {
			p_ = heap_.data();
			cap_ = heap_.size();
		}
		open_ = true;
	}
	void toHeap(size_t need) {
		if (ring_) s_batchToHeap++;
		if (heap_.size() < need) heap_.resize(need + need / 2 + 4096);
		if (ring_ && n_) memcpy(heap_.data(), p_, n_);
		ring_ = false;
		p_ = heap_.data();
		cap_ = heap_.size();
	}
	void ensure(size_t sz) {
		if (!open_) open();
		if (sz > cap_) {
			toHeap(sz);
		} else if (ring_ && sz > room_) {
			room_ = sz + (16u << 10);
			if (room_ > cap_) room_ = cap_;
			rcBatchRoom(room_);
		}
	}
	uint8_t* p_ = nullptr;
	size_t n_ = 0, cap_ = 0, room_ = 0;
	bool ring_ = false, open_ = false;
	std::vector<uint8_t> heap_;
};
static BatchBuf s_vdata;
// An allocator whose resize leaves new elements unwritten: the batch's indices are always written
// right after they are made room for (appendDecoded copies 42,000 a frame for Bowser's bath alone).
template <class T> struct NoInitAlloc : std::allocator<T> {
	template <class U> struct rebind {
		using other = NoInitAlloc<U>;
	};
	NoInitAlloc() = default;
	template <class U> NoInitAlloc(const NoInitAlloc<U>&) {}
	template <class U> void construct(U* p) { ::new (static_cast<void*>(p)) U; }
	template <class U, class... A> void construct(U* p, A&&... a) { ::new (static_cast<void*>(p)) U(std::forward<A>(a)...); }
};
static std::vector<uint32_t, NoInitAlloc<uint32_t>> s_idx;  // indices into s_vdata
static uint32_t s_bcount;              // vertices in the batch
static uint32_t s_bstride;
static uint32_t s_bfmt;
static PrimClass s_bclass = PRIM_TRIS;

// A resident batch's indices: its runs' 16-bit indices where the arena stored them (GPU-readable,
// relative to the page), runs stored one after another making one span. Nothing is copied per frame.
// Off-screen culling within a run (chunkCull): a box per kChunk indices of a block, the stored
// order's, made when runs are stored. Runs start at multiples of 6 indices (each is padded to one),
// so a chunk's edges are triangles' edges; a chunk holding the end of one run and the start of the
// next has a box holding both, still a box of each.
static const uint32_t kChunk = 96;
struct IdxSpan {
	const uint16_t* idx;
	uint32_t n;
	const float* box;  // its block's chunk boxes (chunkCull), null: none
	uint32_t at;       // idx's place in its block (indices)
};
static std::vector<IdxSpan> s_bSpans;
static uint32_t s_bSpanIdx;        // indices in s_bSpans
// The box of s_bSpans' runs' own vertices (min x y z, max x y z; empty: min above max): chunkCull
// tests it before the chunks.
static float s_bBox[6] = {FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX};
static inline void bBoxReset() {
	for (int k = 0; k < 3; k++) s_bBox[k] = FLT_MAX, s_bBox[3 + k] = -FLT_MAX;
}
static inline bool batchHasVertices() { return !s_idx.empty() || !s_bSpans.empty(); }
static uint8_t* s_bArena;          // the resident page the batch draws from (display-list arena below), or null
static uint32_t s_bmin, s_bmax;    // its vertices there: [s_bmin, s_bmax)
// A resident batch whose vertices carry matrix indices: the matrices its runs use (arenaRunMtx), as
// its page window may also hold other runs' vertices, which it does not draw.
static uint8_t s_bPnMax;           // highest position matrix index
static uint8_t s_bTexMtx[8];       // each coordinate's texture matrix index, 0xFF where it varies

// The render side: its copy of the register file (bp, kreg, xfReg, xfMem, texImage, copyDest and
// tlutMem are kept; the rest is not used), and the batch being drawn.
static State rs;
// Stereoscopic 3D (#87; renderDrain): the eye this frame is drawn for (-1: drawn once, 0 the left,
// 1 the right) and its sideways shift at infinity (EFB pixels); kEyeConverge: the view distance
// drawn at the screen's depth.
static int s_eye = -1;
// Stereo's eye shift: for the passes that reach the screen, their scissor most of its width. A pass
// drawn for a texture (Mario's shadow: scissored to 256x256 in the EFB's corner, copied) is the same
// for both eyes, or its picture moves between them and is left in the corner of the right eye's.
static bool s_onBottom;  // in a pass for the bottom screen (its HUD): never shifted
static inline bool stereoView(float) {
	if (s_onBottom) return false;
	const uint32_t tl = rs.bp[BP_SCISSOR_TL], br = rs.bp[BP_SCISSOR_BR];
	return int((br >> 12) & 0x7FF) - int((tl >> 12) & 0x7FF) >= 480;
}
static uint32_t s_stereoScreenSkips;
static uint32_t s_stereoUncleared;  // frames drawn once: they began on the last frame's picture
static bool s_frameCleared = true;  // the last display copy cleared the EFB, to these:
static uint32_t s_frameClearRgba, s_frameClearZ = 0xFFFFFF;  // draws reading a copy of the screen left out in 3D (#87)
static float s_eyeShift;
static const float kEyeConverge = 600.0f;
static const uint8_t* r_verts;     // r_count vertices of r_stride bytes, layout r_layout
static const uint16_t* r_idx;      // r_nidx indices (null while r_spans holds them)
static const IdxSpan* r_spans;     // a resident batch: r_nspans spans of indices relative to its page,
static const float* r_bbox;  // with r_spans: the batch's runs' box (DrawRec.bbox)
static uint32_t r_nspans, r_bmin;  // r_verts the page's first vertex; its vertices from r_bmin are drawn
static uint64_t s_spanBatches, s_spansDrawn, s_spanCopies;  // render side: resident batches, their spans, those copied
static bool s_chunkCull = true;             // chunkCull, below
// settings.txt tiny_draws (chunkCull; lossy, docs/LOSSY.md): a resident draw with one matrix whose
// chunks left on screen fit in a box this many drawn pixels from its middle to its side (2: about 4
// pixels across) is left out, saving the ~16 us each draw costs a New 3DS. Pinna Park skipped ~144
// draws a frame at 2 (Azahar). Animated (skinned) meshes are not this one's: their boxes do not
// follow their bones (tiny_skinned, below). 0: none.
static float s_tinyPx = 2.f;
// settings.txt tiny_skinned (skinnedHidden): the same for resident meshes whose vertices carry their
// own matrices (animated characters), with a cutoff of its own; 0: none. Those wholly off screen are
// left out whatever it is (exact), as chunkCull does for the others.
static float s_tinySkinPx = 1.f;
extern "C" void GX3DS_SetTinySkinned(float px) { s_tinySkinPx = px; }
static double s_skinOut[2], s_skinOutIdx[2];  // a perf window's skinned draws left out: [0] off screen, [1] tiny
static uint64_t s_skinTicks;
static size_t skinGeoCount();  // (below)
extern "C" void pica_render_scale(float* kx, float* ky);
extern "C" void GX3DS_SetTinyDraws(float px) { s_tinyPx = px; }
static double s_tinyN[3], s_tinyIdx[3];  // a perf window's draws left out: [0] all, [1] in a viewport under 64 pixels wide, [2] ortho
static uint64_t s_ccIdx[2], s_ccBatches[2];
static uint64_t s_ccWhole;  // batches chunkCull kept whole by their runs' box
// Off (circle pad up at launch): every resident batch's indices are copied into the ring rebased to
// its first vertex, as before they were stored (the GPU took ~8 ms more a frame drawing them in
// place on Delfino Plaza; to compare).
static bool s_idxInPlace = true;
extern "C" void GX3DS_SetResidentIndicesInPlace(int on) { s_idxInPlace = on != 0; }
static uint32_t r_count, r_nidx, r_stride, r_fmt;
static PrimClass r_class = PRIM_TRIS;
static VtxFmtLayout r_layout;
static const uint8_t* r_arena;     // non-null: r_verts is in a resident page (drawn where it is)
static bool r_amtx;                // a resident batch with matrix indices: its runs' matrices follow
static uint8_t r_pnMax, r_texMtx[8];
static uint32_t s_rFrames;         // display copies the render side has done
static std::atomic<uint32_t> s_rDone{0};  // the same, for other threads

// ---- profiler -------------------------------------------------------------------------------
// Per-frame time of each renderer phase, in ARM11 system ticks (268,111,856 Hz), averaged over
// kPerfFrames frames for the status screen and logged as [perf] lines. "other" is the rest of the
// frame: game logic, the GX front half (command parsing, vertex decoding) and waiting.
extern "C" void SMS3DS_TimelineEvent(int who, int what);  // prof_3ds.cpp: the frame timeline (autorun.txt timeline)
extern "C" unsigned SMS3DS_RankStats[2];  // prof_3ds.cpp: decomp patch 3ds-0031's check (checked, differing)
extern "C" int GXPC_FastListCheck;  // gx_fifo.cpp: state lists' register words checked (with draw_state_check)
extern "C" uint32_t GXPC_FastListStats[2];  // ... lists checked, differing
extern "C" volatile int GXPC_GxIdle;  // gx_fifo.cpp: the game thread hands over partial chunks while set
// The GX thread's zone (gx_internal.h, GX_ZONES builds), sampled by a thread on core 2 every 100 us
// (prof_3ds.cpp, autorun.txt gx_zones): the samples by zone, for the [perf] lines.
extern "C" {
volatile uint8_t GXPC_Zone;
// The render thread's zone (pica_draw.h's PicaRenderZone), sampled with the GX thread's (#147).
volatile uint8_t GX3DS_RZone;
extern const int GX3DS_RZoneCount = RZ_COUNT;
volatile uint32_t GX3DS_RZoneHist[RZ_COUNT];
#if GX_ZONES
// A zone for a scope: the one it was in comes back at the scope's end (the innermost counts).
struct RZoneScope {
	uint8_t prev;
	explicit RZoneScope(uint8_t z) : prev(GX3DS_RZone) { GX3DS_RZone = z; }
	~RZoneScope() { GX3DS_RZone = prev; }
};
#define RZONE(z) RZoneScope rzone_(z)
#else
#define RZONE(z) ((void)0)
#endif
volatile uint32_t GX3DS_ZoneHist[gx::GZ_COUNT];
extern const int GX3DS_ZoneCount = gx::GZ_COUNT;
int GX3DS_ZoneSampling;  // prof_3ds.cpp: the sampler runs
}  // prof_3ds.cpp: decomp patch 3ds-0031's check (checked, differing)
extern "C" uint64_t svcGetSystemTick(void);
// The "other" breakdown: GX command parsing and display-list calls (gx_fifo.cpp, patch 0006; it
// includes our draw work done inside them), the emulated OS's idle time (no game thread runnable:
// waiting for the retrace), and beside them the main thread's bottom-screen status redraw, which
// shares the game thread's core (source_game/main.cpp adds to GX3DS_MainBusyTicks).
extern "C" uint64_t GXPC_CmdTicks;
extern "C" double port_idle_seconds(void);
extern "C" volatile uint64_t GX3DS_MainBusyTicks;
volatile uint64_t GX3DS_MainBusyTicks;
// Every thread's time in fopen, fread, fwrite and fclose, and the bytes (main.cpp's --wrap, for
// long_frame_ms).
extern "C" volatile uint64_t SMS3DS_IoTicks, SMS3DS_IoBytes;
static uint64_t s_perfCmd0, s_perfMain0;
static double s_perfIdle0;
// PERF_BATCH: flushBatch's own work (the draw-time setup the phases above do not cover); PERF_APPEND:
// copying a cached display list's vertices and indices into the batch (appendDecoded).
enum PerfPhase {
	PERF_TEX, PERF_TEV, PERF_XFORM, PERF_SUBMIT, PERF_COPY, PERF_PRESENT, PERF_DECODE, PERF_BATCH, PERF_APPEND,
	PERF_QSTATE, PERF_QVERT, PERF_QIDX,  // flushBatch's queueing (render thread): registers, vertices, indices
	PERF_COUNT
};
// Vertices the game thread has put into batches (profile runs count them per object).
extern "C" uint32_t GX3DS_GameVerts;
uint32_t GX3DS_GameVerts;
// Profile runs (prof_3ds.cpp): while SMS3DS_ProfCutActive, the vertices of the object
// SMS3DS_ProfCutNow names are drawn with their pixels cut, in batches of their own.
extern "C" volatile int SMS3DS_ProfCutActive;
extern "C" int SMS3DS_ProfCutNow(void);
extern "C" void SMS3DS_ProfGxVerts(uint32_t n);  // profile runs: vertices credited to the draws' object
extern "C" int SMS3DS_ProfOn;
extern "C" volatile int SMS3DS_SampWaiting;  // profile runs' sampler: the game thread waiting here
static uint8_t s_bcut;  // the open batch's vertices have their pixels cut
// Running total of every phase, for the front half's display-list timers (patch 0007) to leave out.
extern "C" uint64_t GX3DS_OursTicks;
uint64_t GX3DS_OursTicks;
// The GX thread's waits, for the stream's next chunk and for the render thread: what the profile
// runs' GX-time credit leaves out (sms-pc-port patch 0034, native J3D stage 0).
extern "C" uint64_t GX3DS_GxWaitTicks;
uint64_t GX3DS_GxWaitTicks;
extern "C" uint64_t GXPC_DlTicks[4];
extern "C" uint64_t GXPC_DlFineTicks[8];  // patch 0032: list calls split finer, in profile runs
extern "C" uint32_t GXPC_DlFineCount[8];
extern "C" uint32_t GXPC_DlCalls, GXPC_DlHits, GXPC_DlVerts, GXPC_DlRecords, GXPC_DlNew, GXPC_DlUncached;
extern "C" uint32_t GXPC_J3DStats[16];  // native J3D (patch 0035, gx_fifo.cpp)
extern "C" uint32_t GXPC_J3DPkgStats[4];  // its compiled shapes (patch 0037): drawn from, made, not compilable, kept
extern "C" uint32_t GXPC_GuardStats[8];   // fixed-number guards firing (#101, gx_fifo.cpp)
extern "C" uint32_t GXPC_RecheckCaught[2];  // #249: list / compiled-shape rechecks that caught a change (gx_fifo.cpp)
static uint32_t s_texRecheckCaught;         // #249: texture rechecks that caught a change (texGet)
static uint32_t s_texEvicts;              // textures evicted for the budget (evictTextures, #101)
extern "C" uint64_t GXPC_J3DTicks[8], GXPC_J3DHashed;
static uint32_t s_j3dSigs, s_j3dSigBad;  // verify mode (renderJ3DSig): native draws checked, differences
extern "C" uint64_t GXPC_DlHashed;
// Hashing by where the bytes are (patch 0021, and the texture cache below): outside the write stamps'
// window (64 MiB from MEM1's base) the caches cannot trust stamps and hash on every check.
extern "C" uint64_t GXPC_DlHashedOutside;
extern "C" uintptr_t GXPC_DlOutLo, GXPC_DlOutHi;
static uint64_t s_texHashed, s_texHashedOut, s_tlutHashed;
static uintptr_t s_texOutLo = ~uintptr_t(0), s_texOutHi;
extern "C" uint32_t GXPC_CullRuns, GXPC_CullVerts;  // patch 0014
extern "C" int GXPC_CullOff;
extern "C" float GXPC_CullFar;  // patch 0051: the profiler's far-geometry ceiling
extern "C" uint32_t GXPC_CullFarRuns, GXPC_CullFarVerts;
static uint32_t s_perfCullRuns0, s_perfCullVerts0;
extern "C" size_t GXPC_DlCacheBytes(void);
extern "C" uint32_t GXPC_DlRefillStats[6];  // gx_fifo.cpp (sms-port patch 0061)
extern "C" uint32_t GXPC_J3DPkgBytes(void);  // sms-port patch 0053: the compiled shapes' memory
extern "C" __attribute__((weak)) void SMS3DS_HeapMapWalk(uint32_t frame, const char* why);  // HEAPMAP=1 builds
extern "C" __attribute__((weak)) int SMS3DS_MemReserveSpent(void);  // main.cpp: the heap's reserve given back
extern "C" __attribute__((weak)) void SMS3DS_MemReserveRestore(void);
extern "C" uint32_t GXPC_DlEntryCount(void);
extern "C" int GXPC_DlCacheClearNow(void);  // gx_fifo.cpp (sms-port patch 0052)
extern "C" uint32_t GXPC_DlFail[7];  // patch 0009: why cached lists could not be reused
static uint32_t s_perfDlFail0[7];
extern "C" uint32_t GXPC_CmdCount[7];  // patch 0010: commands parsed, by kind
static uint32_t s_perfCmdCount0[7];
extern "C" void GXPC_SetStream(uint8_t* (*swap)(uint8_t*, uint32_t, uint32_t*), void (*token)(uint16_t));  // patch 0017
extern "C" uint32_t GXPC_StreamParse(const uint8_t* p, uint32_t n, uint32_t* need);
extern "C" void GXPC_StreamFlush(void);
extern "C" void GXPC_StreamOp(uint8_t op, const void* args, uint32_t n);  // gx_fifo.cpp
extern "C" void port_irq_kick(void);                 // the emulated OS (port_os.h): an interrupt source has work
extern "C" void port_irq_add_source(void (*fn)(void));
extern void (*drawSyncCallback)(uint16_t);  // gx_fifo.cpp
extern "C" uint8_t* port_mem1_base;  // port_runtime.cpp: the emulated MEM1
extern "C" uint32_t port_mem1_size;
extern "C" uint32_t GXPC_DrawSyncCalls;          // patch 0011
extern "C" uint64_t GXPC_DrawSyncTicks;
extern "C" unsigned long long port_os_switches(void);
static uint32_t s_perfDsCalls0;
static uint64_t s_perfDsTicks0;
static unsigned long long s_perfSwitches0;
static uint64_t s_perfWait0;
extern "C" int port_os_live_hosts(void);  // patch 0012
extern "C" int port_os_stack_report(char* out, int n);  // patch 0029
extern "C" uint32_t GXPC_StateBlockCalls[3];  // patch 0031: written as blocks, checked against the calls, calls
extern "C" unsigned long __ctru_heap_size; // libctru: the process heap's size
static uint64_t s_perfDl0[4], s_perfDlHashed0;
static uint32_t s_perfDlCalls0, s_perfDlHits0, s_perfDlVerts0, s_perfDlRecords0, s_perfDlNew0, s_perfDlUncached0;
static uint64_t s_perfAcc[PERF_COUNT], s_perfFrameStart, s_perfWindowStart;
static uint32_t s_perfFrames, s_perfBatches, s_perfVerts;
static float s_perfAvgMs[PERF_COUNT + 2];  // phases, then frame and other
static float s_perfAvgBatches, s_perfAvgVerts;
static const uint32_t kPerfFrames = 60;
static uint64_t s_decodeT0;  // primitiveBegin -> primitiveEnd: the GX front half decoding vertices
static const double kTicksPerMs = 268111.856;
// The game thread's phases go to s_gAcc and reach s_perfAcc with the display copy's record; with
// the render thread, its phases are not the game thread's (GX3DS_OursTicks).
static thread_local bool t_render;
static uint64_t s_gAcc[PERF_COUNT];
static inline void perfAdd(PerfPhase ph, uint64_t ticks) {
	if (t_render) {
		s_perfAcc[ph] += ticks;
		return;
	}
	s_gAcc[ph] += ticks;
	GX3DS_OursTicks += ticks;
}
// The [perf] breakdown by phase (tex, tev, xform, submit, decode, batch, append, the queueing)
// reads the system tick several times a draw, thousands of times a frame: 261 ns each on a New
// 3DS, 1.3 us in Azahar. Off unless settings.txt says perf_timers = on (GX3DS_SetPerfTimers); the
// frame, the threads' busy and idle time and the waits are always timed.
static bool s_perfTimers;
// #292: the goop's frame on the game thread (decomp patch 0096): ticks and layers, running totals
// written by the game thread alone.
extern "C" {
volatile uint32_t SMS3DS_GoopTicks, SMS3DS_GoopCpuLayers, SMS3DS_GoopGpuLayers;
extern volatile uint32_t SMS3DS_GoopWorkTicks, SMS3DS_GoopWaitTicks;  // goopjob_3ds.cpp
uint64_t SMS3DS_SystemTick(void) { return svcGetSystemTick(); }
}
static inline uint64_t perfTick() { return s_perfTimers ? svcGetSystemTick() : 0; }
struct PerfScope {
	PerfPhase ph;
	uint64_t t0;
	explicit PerfScope(PerfPhase p) : ph(p), t0(perfTick()) {}
	~PerfScope() {
		if (s_perfTimers) perfAdd(ph, svcGetSystemTick() - t0);
	}
};
// A phase without the phases nested in it.
struct PerfScopeExcl {
	PerfPhase ph;
	uint64_t t0, o0;
	explicit PerfScopeExcl(PerfPhase p) : ph(p), t0(perfTick()), o0(GX3DS_OursTicks) {}
	~PerfScopeExcl() {
		if (s_perfTimers) perfAdd(ph, (svcGetSystemTick() - t0) - (GX3DS_OursTicks - o0));
	}
};

// Why batches fell back to the CPU path: batches and vertices per reason over the profiler window,
// logged with the [perf] lines.
enum GpuFallback {
	FB_TRACE, FB_NOCLIP, FB_SIZE, FB_PNMTX, FB_TWOCOLOURS, FB_TEXGEN_TYPE, FB_TEXGEN_PROJ, FB_TEXGEN_SRC,
	FB_TEXMTX_VARIES, FB_POST_NORMALISE, FB_POST_PROJ, FB_LAYOUT, FB_LIGHTS, FB_INDIRECT, FB_COUNT
};
static const char* const kFallbackName[FB_COUNT] = {
	"trace", "clip-off", "size", "pos-matrix>27", "two-colours", "texgen-type", "texgen-proj", "texgen-src",
	"texmtx-varies", "post-normalise", "post-proj", "layout", "lights", "indirect"};
static uint32_t s_fbBatches[FB_COUNT], s_fbVerts[FB_COUNT];
// With perf_timers on: the CPU path's time per reason (its transform to its submit), and the
// vertices indirect draws' splitting added; s_lastFb is the reason of the batch being drawn.
static uint64_t s_fbTicks[FB_COUNT];
static uint32_t s_fbSplitVerts;
static int s_lastFb = -1;

static bool gpuFail(GpuFallback why, uint32_t n) {
	s_lastFb = why;
	s_fbBatches[why]++;
	s_fbVerts[why] += n;
	return false;
}

static size_t arenaPageCount();
static void texReduceLog(double frames);  // texture_reduce = auto's [perf] line (below)
static size_t arenaBytes();
static uint32_t arenaResets();
static uint32_t arenaFullCount();
static void arenaFrameEnd(bool force = false);
static int debugColorMode();  // SELECT's mode: 0 material, 1 debug colours, 2 opaque
static void mapPassStats(uint32_t* passes, uint32_t* missed, uint32_t* skipped);  // (map passes, below)
static void mapPassDraw();  // a draw starts or ends a map pass (below)
static uint32_t s_mapSameN, s_mapSameSkips;  // map copies left out as the same as the last (mapSame, below)
static bool renderThreaded();    // the render thread runs (else records are drawn as they are queued)
static uint64_t gameWaitTicks(); // the profiler window's game-thread wait for the render thread
static void renderThreadPerf(double frames);

static uint64_t s_perfEnd0[PICA_END_COUNT];
// Streamed GX (the GX thread, below): its numbers for the profiler window.
static bool streamOn();
static void streamPerf(uint64_t& gameWait, double perMs, bool print);

static void texInventory(double frames);  // [perf]: textures drawn from outside VRAM (below)
static void perfHostMemory();  // [perf]: the host side's caches on the heap (below)
static void longFrameCheck(uint64_t now);  // settings.txt long_frame_ms (#83), below
static void perfFrameEnd() {
	const uint64_t now = svcGetSystemTick();
	longFrameCheck(now);
	if (!s_perfWindowStart) {
		s_perfWindowStart = now;
		pica_end_ticks(s_perfEnd0);
		s_perfCmd0 = GXPC_CmdTicks;
		s_perfMain0 = GX3DS_MainBusyTicks;
		s_perfIdle0 = port_idle_seconds();
		memset(s_perfAcc, 0, sizeof s_perfAcc);
		s_perfFrames = s_perfBatches = s_perfVerts = 0;
		return;
	}
	if (++s_perfFrames < kPerfFrames) return;
	const double frames = s_perfFrames, total = double(now - s_perfWindowStart);
	// ours: the renderer's time on the game thread (with the render thread, the front-half phases
	// and waiting for the render thread; with the GX thread as well, only waiting for that).
	double front = 0;
	for (int i = 0; i < PERF_COUNT; i++) {
		s_perfAvgMs[i] = float(double(s_perfAcc[i]) / frames / kTicksPerMs);
		if (!renderThreaded() || i == PERF_DECODE || i == PERF_BATCH || i == PERF_APPEND || i >= PERF_QSTATE) front += s_perfAcc[i];
	}
	front += double(gameWaitTicks());
	uint64_t streamGameWait = 0;
	streamPerf(streamGameWait, 0, false);
	const double ours = streamOn() ? double(streamGameWait) : front;
	s_perfAvgMs[PERF_COUNT] = float(total / frames / kTicksPerMs);
	s_perfAvgMs[PERF_COUNT + 1] = float((total - ours) / frames / kTicksPerMs);
	s_perfAvgBatches = float(s_perfBatches / frames);
	s_perfAvgVerts = float(s_perfVerts / frames);
	const double waitMs = double(pica_wait_ticks() - s_perfWait0) / frames / kTicksPerMs;
	s_perfWait0 = pica_wait_ticks();
	static double s_gpuMs0;
	static uint32_t s_splits0;
	const double splits = (pica_splits() - s_splits0) / frames;
	s_splits0 = pica_splits();
	const double gpuMs = (pica_gpu_ms_sum() - s_gpuMs0) / frames;
	s_gpuMs0 = pica_gpu_ms_sum();
	fprintf(stderr, "[perf]   gpu wait (%s): %.1f ms/frame, counted in the renderer's own time | GPU drawing "
	        "%.1f ms/frame after the last part | %.1f parts sent mid-frame, %lu lost completions so far | test: %s, "
	        "colours %s\n", pica_overlap() ? "frame end, frames overlapped" : "C3D_FrameBegin", waitMs, gpuMs, splits, (unsigned long)pica_lost_completions(), pica_gpu_test() == 1 ? "pixels cut to 8x8" : pica_gpu_test() == 2 ? "positions collapsed" : pica_gpu_test() == 3 ? "no draws" : "off",
	        debugColorMode() == 1 ? "debug (no textures)" : debugColorMode() == 2 ? "opaque (no blending)" : "material");
	fprintf(stderr,
	        "[perf] frame %.1f ms (%.1f fps) | tex %.2f tev %.2f xform %.2f submit %.2f copy %.2f present %.2f | "
	        "decode %.1f batch %.2f append %.2f other %.1f | %.0f batches %.0f verts/frame%s\n",
	        s_perfAvgMs[PERF_COUNT], 1000.0 / s_perfAvgMs[PERF_COUNT], s_perfAvgMs[PERF_TEX], s_perfAvgMs[PERF_TEV],
	        s_perfAvgMs[PERF_XFORM], s_perfAvgMs[PERF_SUBMIT], s_perfAvgMs[PERF_COPY], s_perfAvgMs[PERF_PRESENT],
	        s_perfAvgMs[PERF_DECODE], s_perfAvgMs[PERF_BATCH], s_perfAvgMs[PERF_APPEND], s_perfAvgMs[PERF_COUNT + 1],
	        s_perfAvgBatches, s_perfAvgVerts, s_perfTimers ? "" : " | phases not timed (perf_timers off)");
	{
		// present split up: pica_present's frame end
		uint64_t end[PICA_END_COUNT];
		double ms[PICA_END_COUNT];
		pica_end_ticks(end);
		for (int i = 0; i < PICA_END_COUNT; i++) {
			ms[i] = double(end[i] - s_perfEnd0[i]) / frames / kTicksPerMs;
			s_perfEnd0[i] = end[i];
		}
		fprintf(stderr,
		        "[perf]   present: pass %.2f, ring flush %.2f, parts wait %.2f, submit %.2f, heap flush %.2f, gpu wait "
		        "%.2f, readback invalidate %.2f convert %.2f fetch %.2f, run %.2f ms/frame\n",
		        ms[PICA_END_PASS], ms[PICA_END_RINGS], ms[PICA_END_PARTS], ms[PICA_END_SUBMIT], ms[PICA_END_HEAP_FLUSH],
		        ms[PICA_END_WAIT], ms[PICA_END_RB_INVAL], ms[PICA_END_RB_CONVERT], ms[PICA_END_RB_FETCH],
		        ms[PICA_END_RUN]);
	}
	{
		// The TEV cache (drawTriangles): hits, misses and clears, and its time by part.
		static uint64_t h0, m0, c0, p0[4];
		const double hits = double(s_tevHits - h0) / frames, misses = double(s_tevMisses - m0) / frames;
		double part[4];
		for (int i = 0; i < 4; i++) {
			part[i] = double(s_tevPartTicks[i] - p0[i]) / frames / kTicksPerMs;
			p0[i] = s_tevPartTicks[i];
		}
		static uint32_t sd0, dc0, df0;
		fprintf(stderr, "[perf]   TEV cache per frame: %.0f hits, %.0f misses, %.1f clears (%u entries) | its time: read %.2f, "
		        "state+key+lookup %.2f, translate (misses) %.2f, rest %.2f ms | draws with nothing changed since the last "
		        "draw: %.0f of %.0f, %.0f of them with its TEV setup and state as they were\n", hits, misses,
		        double(s_tevClears - c0) / frames, unsigned(s_tevEntries), part[0], part[1], part[2], part[3],
		        double(s_drawsSameState - sd0) / frames, double(s_drawsCounted - dc0) / frames,
		        double(s_drawsFast - df0) / frames);
		if (s_fpCheck) {
			fprintf(stderr, "[perf]   draw state check: %lu draws so far worked out where the last draw's setup would have "
			        "been taken, %lu differing\n", (unsigned long)s_fpChecked, (unsigned long)s_fpDiffer);
			fprintf(stderr, "[perf]   scene sound ranking check: %u distances so far reused and worked out again, %u "
			        "differing\n", SMS3DS_RankStats[0], SMS3DS_RankStats[1]);
			fprintf(stderr, "[perf]   state lists' register words check: %u lists so far replayed both ways, %u differing\n",
			        (unsigned)GXPC_FastListStats[0], (unsigned)GXPC_FastListStats[1]);
		}
		static uint32_t sc0, sp0, su0;
		if (s_tevSymChecks != sc0 || s_tevSymCompiles != sp0)
			fprintf(stderr, "[perf]   TEV compiler: %u setups checked, %u compiled, %u compiled ones drawn (per %.0f frames)\n",
			        s_tevSymChecks - sc0, s_tevSymCompiles - sp0, s_tevSymUsed - su0, frames);
		sc0 = s_tevSymChecks;
		sp0 = s_tevSymCompiles;
		su0 = s_tevSymUsed;
		sd0 = s_drawsSameState;
		dc0 = s_drawsCounted;
		df0 = s_drawsFast;
		h0 = s_tevHits;
		m0 = s_tevMisses;
		c0 = s_tevClears;
	}
	char fb[512];
	int at = 0;
	for (int i = 0; i < FB_COUNT && at < int(sizeof fb) - 64; i++)
		if (s_fbBatches[i])
			at += snprintf(fb + at, sizeof fb - at, s_perfTimers ? " %s %.1f/%.0fv %.2fms" : " %s %.1f/%.0fv", kFallbackName[i],
			               s_fbBatches[i] / frames, s_fbVerts[i] / frames, double(s_fbTicks[i]) / frames / kTicksPerMs);
	if (s_fbSplitVerts) at += snprintf(fb + at, sizeof fb - at, " (indirect split +%.0fv)", s_fbSplitVerts / frames);
	if (at) fprintf(stderr, "[perf]   cpu fallbacks per frame (batches/verts):%s\n", fb);
	{
		// other = idle + GX commands outside our phases + status screen + the game itself
		const double perMs = 1.0 / frames / kTicksPerMs;
		const double cmd = double(GXPC_CmdTicks - s_perfCmd0), mainBusy = double(GX3DS_MainBusyTicks - s_perfMain0);
		const double idleMs = (port_idle_seconds() - s_perfIdle0) * 1000.0 / frames;
		const double cmdOnly = cmd > front ? (cmd - front) * perMs : 0.0;
		const double otherMs = s_perfAvgMs[PERF_COUNT + 1], mainMs = mainBusy * perMs;
		// Wall-clock times on a shared core: the status screen's redraw can preempt the game thread
		// inside any of the others, so it is reported beside them, not subtracted.
		if (streamOn()) {
			fprintf(stderr,
			        "[perf]   other %.1f = idle %.1f + game %.1f ms/frame (game thread; its GX calls only write "
			        "commands; status screen redraw, main thread: %.1f)\n",
			        otherMs, idleMs, otherMs - idleMs, mainMs);
			streamPerf(streamGameWait, perMs, true);
		} else {
			fprintf(stderr,
			        "[perf]   other %.1f = idle %.1f + gx commands %.1f + game %.1f ms/frame (gx commands incl. our draw "
			        "work: %.1f; status screen redraw, main thread: %.1f)\n",
			        otherMs, idleMs, cmdOnly, otherMs - idleMs - cmdOnly, cmd * perMs, mainMs);
		}
		{  // #292: the goop's frame on the game thread (decomp patch 0096), counted in its time above
			static uint32_t g0, c0, p0, k0, t0;
			const uint32_t g = SMS3DS_GoopTicks, c = SMS3DS_GoopCpuLayers, p = SMS3DS_GoopGpuLayers;
			const uint32_t k = SMS3DS_GoopWorkTicks, t = SMS3DS_GoopWaitTicks;  // (goopjob_3ds.cpp)
			if (c != c0 || p != p0)
				fprintf(stderr, "[perf]   goop on the game thread: %.2f ms/frame (%.2f of it waiting for the goop worker), "
				        "the worker %.2f | layers a frame on the CPU %.2f, by the GPU pass %.2f\n",
				        double(g - g0) * perMs, double(t - t0) * perMs, double(k - k0) * perMs, double(c - c0) / frames, double(p - p0) / frames);
			g0 = g, c0 = c, p0 = p, k0 = k, t0 = t;
		}
		// gx commands = display lists (validate a cached one, replay it, record one, run one uncached)
		// + everything else the parser runs (the game's direct GX commands)
		double dl[4], dlSum = 0;
		for (int i = 0; i < 4; i++) {
			dl[i] = double(GXPC_DlTicks[i] - s_perfDl0[i]) * perMs;
			dlSum += dl[i];
			s_perfDl0[i] = GXPC_DlTicks[i];
		}
		fprintf(stderr,
		        "[perf]   gx commands %.1f = display lists: validate %.1f + replay %.1f + record %.1f + uncached %.1f; "
		        "direct %.1f ms/frame\n",
		        cmdOnly, dl[0], dl[1], dl[2], dl[3], cmdOnly - dlSum);
		fprintf(stderr,
		        "[perf]   display lists per frame: %.0f calls, %.0f cached (%.0f verts), %.1f recorded (%.1f new), %.1f "
		        "uncached, %.0f KB hashed | cache %u entries, %u KB\n",
		        (GXPC_DlCalls - s_perfDlCalls0) / frames, (GXPC_DlHits - s_perfDlHits0) / frames,
		        (GXPC_DlVerts - s_perfDlVerts0) / frames, (GXPC_DlRecords - s_perfDlRecords0) / frames,
		        (GXPC_DlNew - s_perfDlNew0) / frames, (GXPC_DlUncached - s_perfDlUncached0) / frames,
		        double(GXPC_DlHashed - s_perfDlHashed0) / frames / 1024.0, unsigned(GXPC_DlEntryCount()),
		        unsigned(GXPC_DlCacheBytes() >> 10));
		{
			static uint64_t ft0[8];
			static uint32_t fc0[8];
			double ft[8], fc[8], any = 0;
			for (int i = 0; i < 8; i++) {
				ft[i] = double(GXPC_DlFineTicks[i] - ft0[i]) * perMs;
				fc[i] = double(GXPC_DlFineCount[i] - fc0[i]) / frames;
				ft0[i] = GXPC_DlFineTicks[i];
				fc0[i] = GXPC_DlFineCount[i];
				any += ft[i];
			}
			if (any > 0)
				fprintf(stderr,
				        "[perf]   display-list calls, finer (ms/frame): lookup %.2f | validate: compare %.2f (%.1f arrays a call), "
				        "write stamps %.2f, hash %.2f (%.1f hashed) | replay: state-only %.2f (%.0f lists, %.0f commands; %.0f lists "
				        "as register words), draw lists: off-screen test %.2f (%.0f lists, %.0f runs, %.0f off-screen), appends "
				        "%.2f\n",
				        ft[0], ft[1], fc[2] + fc[0] > 0 ? fc[5] / (fc[2] + fc[0]) : 0.0, ft[2], ft[3], fc[6], ft[4], fc[0], fc[1],
				        fc[7], ft[5], fc[2], fc[3], fc[4], ft[6]);
		}
		{
			// Native J3D (patch 0035): ops drawn natively and replayed as calls, by reason.
			static uint32_t j0[16];
			double j[16], any = 0;
			for (int i = 0; i < 16; i++) {
				j[i] = (GXPC_J3DStats[i] - j0[i]) / frames;
				j0[i] = GXPC_J3DStats[i];
				any += j[i];
			}
			if (any > 0)
				fprintf(stderr,
				        "[perf]   native J3D per frame: materials %.1f native (%.1f changing nothing), %.1f replayed | shapes %.1f "
				        "native, %.1f replayed (no entry %.1f, state %.1f, data %.1f, not resident %.1f, vertex format %.1f) | "
				        "matrix updates %.1f, runs culled %.1f, hand-overs %.1f | checks %.1f, differences %.1f | render side "
				        "verified %.1f, differences so far %lu\n",
				        j[0], j[14], j[1], j[2], j[3], j[4], j[5], j[6], j[7], j[8], j[13], j[12], j[9], j[10], j[11], j[15],
				        (unsigned long)s_j3dSigBad);
			static uint32_t p0[3];
			double pk[3];
			for (int i = 0; i < 3; i++) {
				pk[i] = (GXPC_J3DPkgStats[i] - p0[i]) / frames;
				p0[i] = GXPC_J3DPkgStats[i];
			}
			if (any > 0)
				fprintf(stderr,
				        "[perf]   native J3D compiled shapes per frame: %.1f shapes drawn from them, %.1f made, %.1f not "
				        "compilable; %lu kept\n",
				        pk[0], pk[1], pk[2], (unsigned long)GXPC_J3DPkgStats[3]);
			{  // #101: how often each fixed-number guard fires
				static uint32_t g0[9];
				double gd[9];
				for (int i = 0; i < 9; i++) {
					const uint32_t v = i < 8 ? GXPC_GuardStats[i] : s_texEvicts;
					gd[i] = (v - g0[i]) / frames;
					g0[i] = v;
				}
				fprintf(stderr,
				        "[perf]   guards per frame: list back-offs begun %.2f, calls run uncached by them %.1f | compiled "
				        "shapes banned %.2f, draws refused by a ban %.1f | all compiled shapes dropped (a list of theirs "
				        "recorded again) %.2f | hash-always flags set %.2f | list cache full %.2f | byte order changed "
				        "%.2f | textures evicted %.2f\n",
				        gd[0], gd[1], gd[2], gd[3], gd[4], gd[5], gd[6], gd[7], gd[8]);
				fprintf(stderr,
				        "[perf]   rechecks that found a change no write stamp reported, so far (#249): textures %lu, "
				        "display lists %lu, compiled shapes %lu\n",
				        (unsigned long)s_texRecheckCaught, (unsigned long)GXPC_RecheckCaught[0],
				        (unsigned long)GXPC_RecheckCaught[1]);
			}
			static uint64_t t0[8], h0;
			double t[8], tall = 0;
			for (int i = 0; i < 8; i++) {
				t[i] = double(GXPC_J3DTicks[i] - t0[i]) * perMs;
				t0[i] = GXPC_J3DTicks[i];
				tall += t[i];
			}
			const double kb = double(GXPC_J3DHashed - h0) / frames / 1024.0;
			h0 = GXPC_J3DHashed;
			if (tall > 0)  // profile runs
				fprintf(stderr,
				        "[perf]   native J3D's GX time (ms/frame, profile runs): materials: lookup %.2f, flush and record %.2f | "
				        "shapes: lookup %.2f, state compared %.2f, data checked %.2f (%.0f KB hashed), matrices %.2f, runs %.2f "
				        "| hand-overs %.2f | %.1f us a material, %.1f us a shape\n",
				        t[0], t[1], t[2], t[3], t[4], kb, t[5], t[6], t[7], j[0] > 0 ? (t[0] + t[1]) * 1000.0 / j[0] : 0.0,
				        j[2] > 0 ? (t[2] + t[3] + t[4] + t[5] + t[6]) * 1000.0 / j[2] : 0.0);
		}
		{
			static uint64_t do0, th0, to0, tl0;
			const uintptr_t base = uintptr_t(physToPtr(32)) - 32;
			fprintf(stderr,
			        "[perf]   hashing per frame: display lists %.0f KB outside the write-stamp window (%08lx-%08lx; the "
			        "window is %08lx-%08lx) | textures %.0f KB, %.0f KB of it outside (%08lx-%08lx), TLUTs %.0f KB\n",
			        double(GXPC_DlHashedOutside - do0) / frames / 1024.0,
			        (unsigned long)(GXPC_DlOutHi ? GXPC_DlOutLo : 0), (unsigned long)GXPC_DlOutHi, (unsigned long)base,
			        (unsigned long)(base + (64u << 20)), double(s_texHashed - th0) / frames / 1024.0,
			        double(s_texHashedOut - to0) / frames / 1024.0, (unsigned long)(s_texOutHi ? s_texOutLo : 0),
			        (unsigned long)s_texOutHi, double(s_tlutHashed - tl0) / frames / 1024.0);
			do0 = GXPC_DlHashedOutside;
			th0 = s_texHashed;
			to0 = s_texHashedOut;
			tl0 = s_tlutHashed;
		}
		{
			static uint32_t far0[2];
			static uint64_t cc0[4], whole0;
			const uint64_t cc[4] = {s_ccIdx[0], s_ccIdx[1], s_ccBatches[0], s_ccBatches[1]};
			fprintf(stderr, "[perf]   off-screen culling: %.1f display-list draws (%.0f verts) skipped per frame%s | farther than "
			        "%.0f: %.1f (%.0f verts) | within batches%s: %.0f of %.0f indices left out, %.1f of %.1f batches whole, %.1f kept whole by their box\n",
			        (GXPC_CullRuns - s_perfCullRuns0) / frames, (GXPC_CullVerts - s_perfCullVerts0) / frames,
			        GXPC_CullOff ? " (off: L held at launch)" : "", double(GXPC_CullFar), (GXPC_CullFarRuns - far0[0]) / frames,
			        (GXPC_CullFarVerts - far0[1]) / frames, s_chunkCull ? "" : " (off: chunk_cull)", (cc[1] - cc0[1]) / frames,
			        (cc[0] - cc0[0]) / frames, (cc[3] - cc0[3]) / frames, (cc[2] - cc0[2]) / frames, (s_ccWhole - whole0) / frames);
			whole0 = s_ccWhole;
			far0[0] = GXPC_CullFarRuns;
			far0[1] = GXPC_CullFarVerts;
			memcpy(cc0, cc, sizeof cc);
			fprintf(stderr, "[perf]   skinned draws left out: %.1f off screen (%.0f indices), %.1f smaller than %.2f px (tiny_skinned%s, %.0f) a frame | %u meshes measured, %.2f ms a frame\n",
			        s_skinOut[0] / frames, s_skinOutIdx[0] / frames, s_skinOut[1] / frames, double(s_tinySkinPx),
			        s_tinySkinPx > 0.f ? ", lossy" : "", s_skinOutIdx[1] / frames, unsigned(skinGeoCount()), double(s_skinTicks) / frames / kTicksPerMs);
			memset(s_skinOut, 0, sizeof s_skinOut), memset(s_skinOutIdx, 0, sizeof s_skinOutIdx);
			s_skinTicks = 0;
			if (s_tinyPx > 0.f) {
				fprintf(stderr, "[perf]   tiny draws left out (tiny_draws = %.2f px, lossy): %.1f a frame (%.0f indices) | of them in a viewport under 64 px wide %.1f (%.0f), orthographic %.1f (%.0f)\n",
				        double(s_tinyPx), s_tinyN[0] / frames, s_tinyIdx[0] / frames, s_tinyN[1] / frames, s_tinyIdx[1] / frames,
				        s_tinyN[2] / frames, s_tinyIdx[2] / frames);
				memset(s_tinyN, 0, sizeof s_tinyN), memset(s_tinyIdx, 0, sizeof s_tinyIdx);
			}
		}
		static const char* const kFail[7] = {"not-valid", "size", "vcd", "vat", "mtx", "array", "changed"};
		char fl[160];
		int fat = 0;
		for (int i = 0; i < 7; i++) {
			const uint32_t n = GXPC_DlFail[i] - s_perfDlFail0[i];
			s_perfDlFail0[i] = GXPC_DlFail[i];
			if (n) fat += snprintf(fl + fat, sizeof fl - fat, " %s %.1f", kFail[i], n / frames);
		}
		if (fat) fprintf(stderr, "[perf]   display lists not reusable per frame:%s\n", fl);
		double cc[7];
		for (int i = 0; i < 7; i++) {
			cc[i] = (GXPC_CmdCount[i] - s_perfCmdCount0[i]) / frames;
			s_perfCmdCount0[i] = GXPC_CmdCount[i];
		}
		fprintf(stderr,
		        "[perf]   commands parsed per frame: %.0f primitives (%.0f in uncached lists), %.0f XF writes, %.0f "
		        "indexed XF loads, %.0f BP, %.0f CP, %.0f nested list calls\n",
		        cc[0], cc[1], cc[2], cc[3], cc[4], cc[5], cc[6]);
		fprintf(stderr, "[perf]   draw-sync callbacks: %.1f per frame, %.1f ms inside (wall clock) | emulated thread "
		        "switches: %.1f per frame | %d host threads, %d kernel threads | heap %lu KB in use, arena %lu of %lu KB\n",
		        (GXPC_DrawSyncCalls - s_perfDsCalls0) / frames, double(GXPC_DrawSyncTicks - s_perfDsTicks0) * perMs,
		        double(port_os_switches() - s_perfSwitches0) / frames, port_os_live_hosts(), pica_kernel_threads(),
		        (unsigned long)mallinfo().uordblks >> 10, (unsigned long)mallinfo().arena >> 10, __ctru_heap_size >> 10);
		perfHostMemory();
		s_perfDsCalls0 = GXPC_DrawSyncCalls;
		s_perfDsTicks0 = GXPC_DrawSyncTicks;
		s_perfSwitches0 = port_os_switches();
		{
			char st[1024];
			if (port_os_stack_report(st, sizeof st))
				fprintf(stderr, "[perf]   emulated threads' stacks, most used of the host stack in KB (!: into its last "
				        "2 KB, or past it):%s\n", st);
		}
		uint32_t ringPeak = pica_ring_peak();
		uint32_t dropRing, dropCmd;
		pica_drop_reasons(&dropRing, &dropCmd);
		fprintf(stderr, "[perf]   vertex ring: peak %u KB of %u KB per frame | GPU commands: peak %u KB of %u KB | "
		        "%lu draws dropped so far (ring full %lu, command buffer full %lu) | linear free %u KB\n",
		        unsigned(ringPeak >> 10), unsigned(pica_ring_capacity() >> 10), unsigned(pica_cmd_peak() >> 10),
		        unsigned(pica_cmd_capacity() >> 10), (unsigned long)pica_dropped(),
		        (unsigned long)dropRing, (unsigned long)dropCmd, unsigned(pica_linear_free() >> 10));
		{
			static uint32_t st0[6];
			uint32_t st[6];
			pica_state_stats(st);
			fprintf(stderr, "[perf]   GPU state sent per frame: %.0f draws, %.0f texture binds, %.0f combiner stages, %.0f "
			        "matrix rows, %.0f other uniform vectors, %.0f bool uniforms\n", (st[5] - st0[5]) / frames,
			        (st[0] - st0[0]) / frames, (st[1] - st0[1]) / frames, (st[2] - st0[2]) / frames,
			        (st[3] - st0[3]) / frames, (st[4] - st0[4]) / frames);
			memcpy(st0, st, sizeof st0);
		}
		{
			static uint32_t fx0[7];
			uint32_t fx[7];
			pica_fixed_stats(fx);
			double d[7];
			for (int i = 0; i < 7; i++) d[i] = (fx[i] - fx0[i]) / frames;
			fprintf(stderr, "[perf]   GPU work besides GX-mode draws per frame: %.1f CPU-path draws | %.1f EFB copies "
			        "(%.0f K pixels) | %.1f copies' rectangle clears (%.0f K pixels) | %.1f EFB fills | %.1f render-target "
			        "switches\n", d[0], d[1], d[2] / 1000, d[3], d[4] / 1000, d[5], d[6]);
			memcpy(fx0, fx, sizeof fx0);
		}
		{
			uint32_t vKB, vN, lKB, lN, vFree, aUsed, aPeak, aSize;
			pica_tex_stats(&vKB, &vN, &lKB, &lN, &vFree);
			pica_copy_arena(&aUsed, &aPeak, &aSize);
			fprintf(stderr, "[perf]   textures: %u with a VRAM copy (%u KB), %u in FCRAM only (%u KB) | VRAM free %u KB | "
			        "%lu copies into VRAM, %lu evicted (%lu for textures drawn more, %lu moved for room), %lu animated kept in FCRAM so far | EFB copies %u KB of %u (peak %u), "
			        "%u KB of it lent to textures, %lu KB of texture VRAM given to them so far\n",
			        unsigned(vN), unsigned(vKB), unsigned(lN), unsigned(lKB), unsigned(vFree), (unsigned long)pica_vram_copies(),
			        (unsigned long)(pica_vram_evicted() + pica_vram_displaced()), (unsigned long)pica_vram_displaced(),
			        (unsigned long)pica_vram_moved(),
			        (unsigned long)pica_vram_animated(), unsigned(aUsed), unsigned(aSize),
			        unsigned(aPeak), unsigned(pica_copy_region_lent_kb()), (unsigned long)(pica_vram_given_to_copies() >> 10));
			uint32_t l4N, l4KB, l4Exp;
			pica_l4_vram_stats(&l4N, &l4KB, &l4Exp);
			if (l4N || l4Exp)
				fprintf(stderr, "[perf]   4-bit grey textures with an 8-bit VRAM copy: %u (%u KB), %u KB expanded into such copies so far\n",
				        unsigned(l4N), unsigned(l4KB), unsigned(l4Exp));
			texReduceLog(frames);
			uint32_t pkMaps, pkTex;
			pica_goop_pack_stats(&pkMaps, &pkTex);
			if (pkMaps) fprintf(stderr, "[perf]   maps' copies packed: %u maps in %u textures (goop_pack)\n", unsigned(pkMaps), unsigned(pkTex));
			uint32_t mapN, mapMiss, mapSkip;
			mapPassStats(&mapN, &mapMiss, &mapSkip);
			if (mapN || mapMiss || mapSkip)
				fprintf(stderr, "[perf]   map passes texel for texel: %lu so far, %lu ended before their copy, %lu unforeseen "
				        "map copies left out, %lu copies left out as the same as the last (%u maps)\n", (unsigned long)mapN,
				        (unsigned long)mapMiss, (unsigned long)mapSkip, (unsigned long)s_mapSameSkips, unsigned(s_mapSameN));
			if (s_etc1On) {
				uint32_t eEnc;
				float eMs, eDb;
				pica_etc1_stats(&eEnc, &eMs, &eDb);
				fprintf(stderr, "[perf]   ETC1 textures (etc1_textures, lossy): %u swapped in so far (%u KB as uploaded, %u KB as ETC1) | "
				        "%u read from the SD card (%u with no decode first, etc1_direct) in %.0f ms, %u kept decoded (under etc1_min_quality %u dB), %u not there | %u encoded in %.0f ms%s, %.1f dB against the decoded texels | %u waiting%s\n",
				        unsigned(s_etcSwaps), unsigned(s_etcSwapKB[0]), unsigned(s_etcSwapKB[1]), unsigned(s_etcLoads), unsigned(s_etcDirectLoads),
				        double(s_etcLoadTicks) / kTicksPerMs, unsigned(s_etcKept), unsigned(s_etcFloor / 100), unsigned(s_etcMisses), unsigned(eEnc), double(eMs),
				        s_etc1Now ? " at upload (etc1_now)" : " on the worker", double(eDb),
				        unsigned(s_etcInHead.load() - s_etcInTail.load()), s_etcWorker < 0 ? " (no worker: none encoded)" : "");
			}
			if (s_plainMode)
				fprintf(stderr, "[perf]   textures from the pack (pack_textures %s): %u so far in %.0f ms, %u not there | checked: %u the same, %u different | stripped (#278): %u draws, %u with no pack copy, %u indirect textures read from it\n",
				        !s_plainSettings ? "on, but settings differ: none" : s_plainMode == 2 ? "check" : "on", unsigned(s_plainLoads),
				        double(s_plainTicks) / kTicksPerMs, unsigned(s_plainMissing), unsigned(s_plainSame), unsigned(s_plainDiffer), unsigned(s_stubDraws), unsigned(s_stubMissing), unsigned(s_stubIndirect));
			{
				std::lock_guard<std::mutex> l(s_pfLock);
				pfAgeLocked();
				const size_t held = pfHeldLocked();
				uint32_t texFailed, texRelieved;
				pica_tex_linear_stats(&texFailed, &texRelieved);
				if (s_pfFiles || s_pfHits || s_pfMisses)
					fprintf(stderr, "[perf]   textures read ahead (#169): %u disc files, %u KB in %u reads, %.0f ms so far | %u taken from them, %u read singly while some were held | %u KB held now | gave way to textures %u times (%u KB) | textures without linear memory: %u made after that, %u not made\n",
					        unsigned(s_pfFiles), unsigned(s_pfBytes >> 10), unsigned(s_pfReads), double(s_pfTicks) / kTicksPerMs,
					        unsigned(s_pfHits), unsigned(s_pfMisses), unsigned(held >> 10), unsigned(s_pfRelief), unsigned(s_pfReliefKB),
					        texRelieved, texFailed);
			}
			texInventory(frames);
		}
		renderThreadPerf(frames);
		static uint64_t sb0, sd0, sc0;
		{
			uint32_t kb, segs, pm, copies, gaveTex, gaveCopies, swaps;
			pica_vertex_vram_stats(&kb, &segs, &pm, &copies, &gaveTex, &gaveCopies, &swaps);
			uint32_t spareKB, spareUsed, spareTakes;
			pica_efb_spare_stats(&spareKB, &spareUsed, &spareTakes);
			fprintf(stderr, "[perf]   resident vertices in VRAM: %u segments (%u KB), %u.%u%% of the bytes resident draws read | "
			        "%u copies made, given up so far: %u for textures, %u for EFB copies, %u for vertices read more | "
			        "EFB spare rows: %u KB lent, %u KB of it used, taken back %u times\n",
			        unsigned(segs), unsigned(kb), unsigned(pm / 10), unsigned(pm % 10), unsigned(copies), unsigned(gaveTex),
			        unsigned(gaveCopies), unsigned(swaps), unsigned(spareKB), unsigned(spareUsed), unsigned(spareTakes));
		}
		fprintf(stderr, "[perf]   resident vertices: %.0f drawn from %u pages (%u KB with their indices) per frame, %.0f KB "
		        "stored per frame | %lu resets, %lu times full%s | resident batches %.0f/frame in %.0f index spans, %.0f "
		        "copied into the ring (more than one span)\n", double(s_arenaDrawVerts - s_perfArenaDraw0) / frames,
		        unsigned(arenaPageCount()), unsigned(arenaBytes() >> 10),
		        double(s_arenaUploadBytes - s_perfArenaUp0) / frames / 1024.0, (unsigned long)arenaResets(),
		        (unsigned long)arenaFullCount(), arenaEnabled() ? "" : " (off: Up held at launch)",
		        (s_spanBatches - sb0) / frames, (s_spansDrawn - sd0) / frames, (s_spanCopies - sc0) / frames);
		sb0 = s_spanBatches;
		sd0 = s_spansDrawn;
		sc0 = s_spanCopies;
		{
			double r[2 + kRunStat];
			for (int j = 0; j < 2 + kRunStat; j++) {
				r[j] = double(s_reuse[j] - s_reuse0[j]) / frames;
				s_reuse0[j] = s_reuse[j];
			}
			fprintf(stderr, "[perf]   vertex reuse in resident runs per frame: %.0f indices, %.0f triangles (%.0f%% continuing "
			        "a strip), %.0f vertices stored%s, %.0f distinct | vertices shaded with a FIFO cache of 8/16/32: as "
			        "recorded %.0f/%.0f/%.0f, duplicates merged %.0f/%.0f/%.0f, merged and reordered (cache 16) %.0f\n",
			        r[0], r[2 + RS_TRIS], r[2 + RS_TRIS] > 0 ? 100.0 * r[2 + RS_STRIP] / r[2 + RS_TRIS] : 0.0, r[1],
			        s_mergeDup ? " (duplicates merged)" : " (duplicates kept: circle pad right at launch)",
			        r[2 + RS_DISTINCT], r[2 + RS_C8], r[2 + RS_C16], r[2 + RS_C32], r[2 + RS_D8], r[2 + RS_D16],
			        r[2 + RS_D32], r[2 + RS_T16]);
			const double why = double(s_reordWhy[0] + s_reordWhy[1] + s_reordWhy[2] + s_reordWhy[3] + s_reordWhy[4]);
			fprintf(stderr, "[perf]   as stored (cache 16): %.0f vertices shaded per frame | runs stored so far, by indices: "
			        "reordered %.0f%%, kept for blending/logic op %.0f%%, no depth test %.0f%%, no depth update %.0f%%, "
			        "compare not ordering %.0f%%\n", r[2 + RS_S16], why > 0 ? 100.0 * s_reordWhy[0] / why : 0.0,
			        why > 0 ? 100.0 * s_reordWhy[1] / why : 0.0, why > 0 ? 100.0 * s_reordWhy[2] / why : 0.0,
			        why > 0 ? 100.0 * s_reordWhy[3] / why : 0.0, why > 0 ? 100.0 * s_reordWhy[4] / why : 0.0);
			static uint64_t rd0, ru0;
			fprintf(stderr, "[perf]   reordered runs drawn per frame: %.1f, %.1f of them where order matters (blending, no "
			        "depth test or update, compare equal/always)%s\n", double(s_reordDraws - rd0) / frames,
			        double(s_reordUnsafe - ru0) / frames,
			        !s_mergeDup || !s_reorder ? " | reordering off (A or circle pad right held at launch)" : "");
			rd0 = s_reordDraws;
			ru0 = s_reordUnsafe;
		}
		{
			// The vertex formats drawn, most vertices first.
			uint32_t top[8];
			double tv[8];
			int nt = 0;
			double all = 0;
			for (uint32_t f = 0; f < (1u << 13); f++) {
				const double v = double(s_fmtVerts[f] - s_fmtVerts0[f]) / frames;
				s_fmtVerts0[f] = s_fmtVerts[f];
				if (v <= 0) continue;
				all += v;
				int at;
				if (nt < 8) at = nt++;
				else if (v > tv[7]) at = 7;
				else continue;
				while (at > 0 && tv[at - 1] < v) {
					top[at] = top[at - 1];
					tv[at] = tv[at - 1];
					at--;
				}
				top[at] = f;
				tv[at] = v;
			}
			char line[640];
			int o = 0;
			for (int i = 0; i < nt; i++) {
				const uint32_t f = top[i];
				char d[64];
				int k = snprintf(d, sizeof d, "%s%s%s", (f & VF_NRM) ? ((f & VF_NBT) ? "nbt " : "nrm ") : "",
				                 (f & VF_CLR0) ? "c0 " : "", (f & (VF_CLR0 << 1)) ? "c1 " : "");
				for (int t = 0; t < 8; t++)
					if (f & (VF_TEX0 << t)) k += snprintf(d + k, sizeof d - k, "t%d ", t);
				if (f & VF_MTX) k += snprintf(d + k, sizeof d - k, "mtx ");
				o += snprintf(line + o, sizeof line - o, "%s pos %s(%uB) %.0f", i ? " |" : "", d,
				              unsigned(vtxFmtLayout(f).stride), tv[i]);
			}
			fprintf(stderr, "[perf]   vertices drawn by format per frame (%.0f in all): %s\n", all, line);
		}
		{
			const uint64_t c[4] = {s_copyRunVerts, s_copyDirectVerts, s_aNoRoomVerts, s_aTooBigVerts};
			double d[4];
			for (int i = 0; i < 4; i++) {
				d[i] = double(c[i] - s_perfCopy0[i]) / frames;
				s_perfCopy0[i] = c[i];
			}
			fprintf(stderr, "[perf]   copied into batches instead: %.0f verts/frame of display-list runs (no room %.0f, "
			        "over 65535 %.0f, the rest lines and points), %.0f decoded (uncached lists, direct draws) | "
			        "linear free %u KB\n", d[0], d[2], d[3], d[1], unsigned(pica_linear_free() >> 10));
		}
		{  // lists whose arrays alone change, decoded again from them (gx_fifo.cpp, sms-port patch 0061)
			static uint32_t r0[6];
			const uint32_t* r = GXPC_DlRefillStats;
			fprintf(stderr, "[perf]   lists refilled from their arrays: %.1f/frame, %.0f verts/frame decoded for them, "
			        "%.1f attributes/frame decoded again, %.1f left (arrays unwritten)",
			        double(r[0] - r0[0]) / frames, double(r[1] - r0[1]) / frames, double(r[4] - r0[4]) / frames,
			        double(r[5] - r0[5]) / frames);
			if (r[2] != r0[2])
				fprintf(stderr, " | (CHECK) %lu verts compared with a full decode, %lu differed",
				        (unsigned long)(r[2] - r0[2]), (unsigned long)(r[3] - r0[3]));
			fprintf(stderr, "\n");
			memcpy(r0, r, sizeof r0);
		}
		s_perfArenaDraw0 = s_arenaDrawVerts;
		s_perfArenaUp0 = s_arenaUploadBytes;
		s_perfDlCalls0 = GXPC_DlCalls;
		s_perfDlHits0 = GXPC_DlHits;
		s_perfDlVerts0 = GXPC_DlVerts;
		s_perfDlRecords0 = GXPC_DlRecords;
		s_perfDlNew0 = GXPC_DlNew;
		s_perfDlUncached0 = GXPC_DlUncached;
		s_perfDlHashed0 = GXPC_DlHashed;
		s_perfCullRuns0 = GXPC_CullRuns;
		s_perfCullVerts0 = GXPC_CullVerts;
		s_perfCmd0 = GXPC_CmdTicks;
		s_perfMain0 = GX3DS_MainBusyTicks;
		s_perfIdle0 = port_idle_seconds();
	}
	memset(s_fbBatches, 0, sizeof s_fbBatches);
	memset(s_fbVerts, 0, sizeof s_fbVerts);
	memset(s_fbTicks, 0, sizeof s_fbTicks);
	s_fbSplitVerts = 0;
	s_perfWindowStart = now;
	memset(s_perfAcc, 0, sizeof s_perfAcc);
	s_perfFrames = s_perfBatches = s_perfVerts = 0;
}

// ---- stage 1 renderer: CPU transform + flat colour ---------------------------------------
static inline float xff(int r) {
	float f;
	memcpy(&f, &rs.xfReg[r], 4);
	return f;
}

// Map passes (pica_efb_map_pass). Each frame the game draws a goop map into the EFB (filled, its
// last copy drawn back, the frame's stamps), copies it as one byte a texel and the CPU reads it
// back: at render_size's scale (400x240: a 256x256 map on 160x137 texels) the map was kept coarser
// than the game's, so the goop was blockier, and where Mario stands in it and what the counters
// count went by that grain. Such a pass is drawn texel for texel at the EFB texture's top instead
// (512x256: Pianta Village's 512x512 map gets every column and half its rows).
// Which draws make one is known only at its copy: a draw whose scissor is the rectangle of the
// one-byte copy at the same place in the last frame's copies starts one, and that copy ends it.
// Anything else first (another scissor, another copy, a peek, the frame's end) ends it too, its
// draws left at the texture's top: one frame wrong, counted in s_mapMiss.
struct MapCopySeen {
	int x, y, w, h;
	bool exact;
};
static const uint32_t kMapCopies = 24;
static MapCopySeen s_mapPrev[kMapCopies], s_mapCur[kMapCopies];
static uint32_t s_mapPrevN, s_mapCurN;
static bool s_mapOn;
static int s_mapX0, s_mapY0, s_mapX1, s_mapY1;
static uint32_t s_mapPasses, s_mapMiss, s_mapSkipped;
static bool s_mapPassesOn = true;  // settings.txt map_passes (GX3DS_SetMapPasses)
extern "C" void GX3DS_SetMapPasses(int on) { s_mapPassesOn = on != 0; }
static void mapPassStats(uint32_t* passes, uint32_t* missed, uint32_t* skipped) {
	*passes = s_mapPasses;
	*missed = s_mapMiss;
	*skipped = s_mapSkipped;
}
static void mapPassEnd(bool miss) {
	if (!s_mapOn) return;
	s_mapOn = false;
	pica_efb_map_pass(0.f, 0.f);
	if (miss) s_mapMiss++;
}
// GX rows per EFB row: 1, except in a pass whose viewport reaches past the EFB's last row, which
// is drawn squeezed into the EFB's rows (the goop maps, 512 rows tall in Pianta Village and on
// Delfino Airstrip, drawn in a 512x512 viewport and copied back texel for texel: the GameCube's
// EFB has 528 rows). Its scissor, copy and clear rectangles are squeezed the same way. A map pass
// has its own scale (pica_efb_map_pass). Only when the scissor reaches past the EFB too: the
// screen wipes (hx_wiper.c) set a 640x480 viewport with the scissor at the EFB's 448 rows, and
// their last 32 rows fall off the bottom as on the console (squeezed, they left the bottom 18
// rows of the screen uncovered).
static float efbRowScale() {
	if (s_mapOn) return 1.0f;
	const int scissorBottom = int(rs.bp[BP_SCISSOR_BR] & 0x7FF) - 342 + 1;
	if (scissorBottom <= PICA_EFB_HEIGHT + 2) return 1.0f;
	const float bottom = xff(XFR_VIEWPORT + 4) - 342.0f + fabsf(xff(XFR_VIEWPORT + 1));
	return bottom > PICA_EFB_HEIGHT + 2.0f ? bottom / float(PICA_EFB_HEIGHT) : 1.0f;
}
// XF memory's normal matrices: 3x3 each, matrix k's rows at 0x400 + 9 k (GXLoadNrmMtxImm's 0x400 + 3 id).
// (sms-pc-port's renderer copies them to word 256 of its own block, gx_render.cpp; XF memory itself
// has nothing there: until 2026-10-23 every lit draw here read zero normals.)
static constexpr uint32_t kXfNrm = 0x400;
static inline const float* xfMtx(uint32_t word) {  // XF memory as floats
	return reinterpret_cast<const float*>(&rs.xfMem[word]);
}

// GX compare functions (NEVER, LESS, EQUAL, LEQUAL, GREATER, NEQUAL, GEQUAL, ALWAYS) as GPU_TESTFUNC.
static const uint8_t kTestFunc[8] = {0, 4, 2, 5, 6, 3, 7, 1};
// GX blend factors as GPU_BLENDFACTOR; the colour slots differ between source and destination.
static const uint8_t kBlendSrc[8] = {0, 1, 4, 5, 6, 7, 8, 9};  // ZERO ONE DSTCLR INVDSTCLR SRCA INVSRCA DSTA INVDSTA
static const uint8_t kBlendDst[8] = {0, 1, 2, 3, 6, 7, 8, 9};  // ZERO ONE SRCCLR INVSRCCLR SRCA INVSRCA DSTA INVDSTA

// Depth (BP 0x40), blending and write masks (0x41, and 0x42's constant destination alpha), as
// sms-pc-port's renderer maps them (gx_render.cpp). Logic ops are not mapped (drawn unblended).
// BP 0x6F, a register GX leaves unused: the 3DS's stencil use for the draws after it
// (PICA_STENCIL_*; GXPC_StencilMode, sms-port patch 0074).
static const uint32_t BP_3DS_STENCIL = 0x6F;
static void currentPicaState(PicaState& st) {
	enum { EQ_ADD = 0, EQ_REVSUB = 2, F_ZERO = 0, F_ONE = 1, F_DSTA = 8, F_INVDSTA = 9, F_CONSTA = 12 };
	const uint32_t z = rs.bp[BP_ZMODE], c = rs.bp[BP_CMODE0], c1 = rs.bp[BP_CMODE1];
	st.stencil = uint8_t(rs.bp[BP_3DS_STENCIL] & 3);
	st.depth_test = z & 1;
	st.depth_func = kTestFunc[(z >> 1) & 7];
	st.depth_write = (z & 1) && ((z >> 4) & 1);
	// Culling (BP 0x00 bits 14-15, hardware encoding: 1 back, 2 front, 3 all). GX front faces are
	// clockwise on screen: clockwise in the PICA's y-up clip space, where its front is
	// counter-clockwise.
	const uint32_t cull = (rs.bp[BP_GENMODE] >> 14) & 3;
	st.cull = cull == 1 ? 1 /* GPU_CULL_FRONT_CCW */ : cull == 2 ? 2 /* GPU_CULL_BACK_CCW */ : 0;
	const bool hasAlpha = (rs.bp[BP_PE_CONTROL] & 7) == 1;  // GX_PF_RGBA6_Z24
	const bool colorUpd = (c >> 3) & 1, alphaUpd = ((c >> 4) & 1) && hasAlpha;
	const bool dstAlpha = (c1 >> 8) & 1;  // the EFB alpha written is a constant
	st.write_mask = uint8_t((colorUpd ? 7 : 0) | (alphaUpd || (dstAlpha && hasAlpha) ? 8 : 0));
	// Without EFB alpha, destination alpha reads as 1.
	auto noDstAlpha = [&](uint8_t f) -> uint8_t {
		if (hasAlpha) return f;
		return f == F_DSTA ? F_ONE : f == F_INVDSTA ? F_ZERO : f;
	};
	// Scissor (BP 0x20/0x21: coordinates + 342), off when it covers the EFB.
	{
		const uint32_t tl = rs.bp[BP_SCISSOR_TL], br = rs.bp[BP_SCISSOR_BR];
		const float rows = efbRowScale();
		int top = int(float(int(tl & 0x7FF) - 342) / rows), left = int((tl >> 12) & 0x7FF) - 342;
		int bottom = int(ceilf(float(int(br & 0x7FF) - 342 + 1) / rows)), right = int((br >> 12) & 0x7FF) - 342 + 1;
		auto clampi = [](int v, int hi) { return v < 0 ? 0 : v > hi ? hi : v; };
		// (a map pass may reach past the EFB: 512 rows, texel for texel)
		const int hiX = s_mapOn ? 1024 : PICA_EFB_WIDTH, hiY = s_mapOn ? 1024 : PICA_EFB_HEIGHT;
		left = clampi(left, hiX), right = clampi(right, hiX);
		top = clampi(top, hiY), bottom = clampi(bottom, hiY);
		if (right < left) right = left;
		if (bottom < top) bottom = top;
		st.scissor = !(left == 0 && top == 0 && right == PICA_EFB_WIDTH && bottom >= PICA_EFB_HEIGHT);
		if (st.scissor) {
			st.sc_x0 = uint16_t(left);
			st.sc_y0 = uint16_t(top);
			st.sc_x1 = uint16_t(right);
			st.sc_y1 = uint16_t(bottom);
		}
	}
	const uint8_t aSrc = dstAlpha ? F_CONSTA : F_ONE, aDst = F_ZERO;
	st.blend_color = uint32_t(c1 & 0xFF) << 24;
	st.blend = 0;
	if (c & 1) {
		st.blend = 1;
		if ((c >> 11) & 1) {  // subtract: dst - src
			st.blend_eq = EQ_REVSUB;
			st.blend_src = st.blend_dst = F_ONE;
			st.blend_aeq = dstAlpha ? EQ_ADD : EQ_REVSUB;
			st.blend_asrc = dstAlpha ? aSrc : F_ONE;
			st.blend_adst = dstAlpha ? aDst : F_ONE;
		} else {
			st.blend_eq = st.blend_aeq = EQ_ADD;
			st.blend_src = noDstAlpha(kBlendSrc[(c >> 8) & 7]);
			st.blend_dst = noDstAlpha(kBlendDst[(c >> 5) & 7]);
			st.blend_asrc = dstAlpha ? aSrc : st.blend_src;
			st.blend_adst = dstAlpha ? aDst : st.blend_dst;
		}
	} else if (dstAlpha) {  // colour as is, alpha the constant
		st.blend = 1;
		st.blend_eq = st.blend_aeq = EQ_ADD;
		st.blend_src = F_ONE;
		st.blend_dst = F_ZERO;
		st.blend_asrc = aSrc;
		st.blend_adst = aDst;
	}
}

static inline uint8_t clamp255(float v) { return v <= 0.f ? 0 : v >= 255.f ? 255 : uint8_t(v + 0.5f); }

// Debug colours (GX3DS_SetDebugColors, SELECT on the 3DS side): each draw gets a colour from a
// hash of what it draws (format, size, first vertex, matrix), so the same model keeps its
// colour from frame to frame, and every surface is shaded by its view-space normal. Alpha and
// blending are left alone so fades stay transparent.
static volatile bool s_debugColors;
// Opaque mode (GX3DS_SetDebugColors 2): blending and the alpha test off, to tell what a draw's
// colour is from how it is blended (s_opaque 1); 3: the alpha test alone off (s_opaque 2).
static volatile int s_opaque;
static int debugColorMode() { return s_debugColors ? 1 : s_opaque ? s_opaque + 1 : 0; }

// One-frame trace (GX3DS_TraceNextFrame, L on the 3DS side): every draw, copy and clear of the
// next frame, in order, to the log.
static volatile bool s_traceArm;
static bool s_tracing;
// A traced frame goes to its own file (sdmc:/sms/trace-N.txt), with the TEV dump of every setup it
// draws; otherwise (no SD card) to the log.
static FILE* s_traceFile;
static unsigned s_traceNo;
static std::vector<unsigned> s_traceDumped;  // TEV dumps written to the current trace file
// autorun.txt trace_rect = x0,y0,x1,y1 (EFB pixels): a traced frame's triangles that reach into that
// rectangle, vertex by vertex (where on screen, and the model-space position and matrix it came from).
static float s_traceRect[4];
static bool s_traceRectOn;
static uint32_t s_traceTexDumps;  // textures of those draws written (sdmc:/sms/trace-tex-<draw>.pam), this trace
extern "C" void GX3DS_SetTraceRect(float x0, float y0, float x1, float y1) {
	s_traceRect[0] = x0, s_traceRect[1] = y0, s_traceRect[2] = x1, s_traceRect[3] = y1;
	s_traceRectOn = true;
}
static inline FILE* tf() { return s_traceFile ? s_traceFile : stderr; }
// GX3DS_SetVerboseLog: the once-per-kind [tevdump], [tev] and [copy] lines. Off by default: on a
// New 3DS each new TEV setup's dump cost several ms of SD writes on the game thread.
static bool s_verbose;
static unsigned s_traceDraw;
static unsigned s_skipTev, s_skipTevTo;  // draws of these renderer-log TEV setups (#N) left out (GX3DS_SetSkipTev; 0: none)
// Draws before and after the frame's first EFB-to-texture copy, and the copies (status screen).
static bool s_afterTexCopy;
static uint32_t s_drawsBeforeCopy, s_drawsAfterCopy, s_texCopies;
static uint32_t s_lastBefore, s_lastAfter, s_lastCopies;

static void debugColor(uint32_t pm, const uint8_t* v0, uint32_t stride, uint32_t nidx, uint8_t out[3]) {
	uint32_t h = 2166136261u;
	auto mix = [&](uint32_t x) { h = (h ^ x) * 16777619u; };
	mix(r_fmt);
	mix(nidx);
	mix(pm);
	for (uint32_t i = 0; i < stride && i < 16; i++) mix(v0[i]);
	// A bright colour: one channel high, one low, one from the hash.
	static const uint8_t kOrder[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
	const uint8_t* o = kOrder[(h >> 8) % 6];
	out[o[0]] = 255;
	out[o[1]] = uint8_t(40 + (h >> 16) % 80);
	out[o[2]] = uint8_t(h >> 24);
}

// ---- stage 2: textures ---------------------------------------------------------------------
// GX textures are decoded to RGBA8 (gx3ds_texdecode.cpp), resampled to a power of two from 8
// to kMaxTexSide, and kept in a cache keyed like sms-pc-port's (address, format, size, TLUT).
// The data is hashed once per frame to catch changes. Textures that are EFB copies are not
// supported yet: draws sampling them are skipped.
void decodeTexture(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* tlut, uint32_t tlutFmt,
                   uint8_t* out);

// As the GameCube, up to the PICA's own 1024 a side. Kept to 256, every larger texture lost three
// rows or columns in four: the roofs' 128x1024 atlas lost its regions' transparent margins, and the
// alpha test cut a see-through line along every roof ridge and edge where geometry met one (issue #1:
// the rooftop seams). The movies' frames, converted every frame, stay at kMaxThpSide.
static const uint32_t kMaxTexSide = 1024, kMaxThpSide = 256;
static const uint32_t kTexBudget = 8u << 20;

struct TexKey {
	const uint8_t* ptr;
	uint32_t fmt, w, h, tlutAddr, tlutFmt;
	bool operator==(const TexKey& o) const {
		return ptr == o.ptr && fmt == o.fmt && w == o.w && h == o.h && tlutAddr == o.tlutAddr && tlutFmt == o.tlutFmt;
	}
};
struct TexKeyHash {
	size_t operator()(const TexKey& k) const {
		return size_t(uintptr_t(k.ptr)) ^ (k.fmt << 28) ^ (k.w << 16) ^ k.h ^ (k.tlutAddr << 8);
	}
};
struct TexEntry {
	PicaTex* tex = nullptr;
	uint32_t slot = 0;  // #291: a stripped texture's pack slot (s_slots), 0 for the rest
	// tex's average RGBA and lowest alpha, set where it is uploaded (hasAvg false: not known). Here, not
	// in maps keyed by the texture: two map lookups a textured draw, and the maps were never pruned, so
	// a new texture at a freed one's address took its values.
	uint32_t avg = 0;
	uint8_t minA = 0;
	bool hasAvg = false;
	uint64_t dataHash = 0, tlutHash = 0;
	uint32_t checkedFrame = ~0u, usedFrame = 0;
	uint32_t hashedFrame = 0, hashedClock = 0;  // when the data was last hashed (write-stamp clock)
	int levels = 1;                              // mip levels uploaded
	uint32_t draws = 0, draws0 = 0;              // draws that sampled it, so far and at the last report
	uint32_t uploadFrame = 0;                    // when it was last uploaded
	uint32_t serial = 0;                         // which upload it holds (s_texSerial), for etcApply
	bool half = false;                           // at half size (s_hudHalf, or s_texReduce 2)
	uint8_t top = 0;                             // levels left out at the top (s_texReduce)
	uint8_t reduce = 0, maxReduce = 0;           // halvings applied (s_texReduce; auto: its VRAM copy's), and the most it can take
	uint8_t extra = 0;                           // levels made for its smaller VRAM copies (auto)
	int8_t movie = -1;                           // made as a movie plane: movie_upload's mode then; -1 not one
	// Changed at its last upload: hashed again at its next use whatever the write stamps say, until a hash
	// finds it unchanged. The render thread runs behind the game's, so it can take a copy while the game
	// is still writing the data: a Shine respawn in Delfino Plaza reloads the stage's archive in place,
	// and 135 textures were copied half-written (two all black, the Plaza's statue among them on a
	// console) and kept so until kRecheckFrames had passed (#179).
	bool settle = false;
	// texture_reduce = auto: whether it may be kept smaller (a large 3D one without levels, or one
	// with levels whose level 0 is not blank), and for each step k (half, quarter) the last frames a
	// draw showed it closer than kReduceClose and kReduceNear times 2^k texels a pixel (densityNote);
	// gw x gh its GX size.
	bool reducible = false;
	uint32_t closeFrame[2] = {0, 0}, nearFrame[2] = {0, 0}, gw = 0, gh = 0;
};
// The HUD's and menus' pictures (2D draws: orthographic, without mip levels) are made for 640x480
// and shown at about half that: kept at half size, box-filtered, they take a quarter of the memory
// and look smoother than the GPU's own sampling of the full ones, which skips texels (settings.txt
// hud_textures). Not the fonts' sheets (JUTResFont reports them, decomp patch 3ds-0037): they pack
// their glyphs edge to edge, and halved, neighbouring glyphs ran into each other. In RGBA4 where
// they would take RGBA8 (hud_texture_format): their 32 bits a texel were mostly RGB5A3's mix of
// opaque and translucent texels, which no 16-bit format holds exactly; no difference seen.
static bool s_hudHalf = true, s_hudRgba4 = true;
// settings.txt texture_reduce, to free VRAM (auto by default, set by main.cpp; lossy, docs/LOSSY.md). auto (3): each texture
// that may be (TexEntry::reducible) is kept smaller only while every draw of it shows it at
// kReduceNear texels a pixel or more for kReduceWait frames, at full size again the frame after a
// draw shows it under kReduceClose (densityNote): at 2 texels a pixel the GPU skips every other
// texel of the full one, so the half one shows the same detail. A quarter likewise at twice those
// (4 texels a pixel), back to half under it. Otherwise: mips leaves out a
// mipmapped texture's level 0. At 400x240 the GPU picks a level about one finer than the GameCube's
// 640x448 would only where a texture is magnified, so every pixel whose level was 1 or more is the
// same; only close-up surfaces lose detail. all also keeps 3D textures without mip levels, 64 texels
// a side or more, at half size (box-filtered); not fonts, nor data rewritten in the last second.
static int s_texReduce = 0;  // 0 off, 1 mips, 2 all, 3 auto
static uint32_t s_reduceToSmaller, s_reduceToLarger, s_reduceFresh;  // auto: switches and fresh textures (texReduceLog)
static const float kReduceClose = 2.0f, kReduceNear = 2.4f;
static const uint32_t kReduceWait = 60;
// Changes of size a frame. A change is a new VRAM copy of other levels (pica_tex_set_vram_skip; the
// texture's own levels hold every size, made at its upload): once each was a decode and upload of
// its own, ~50 ms in Azahar for a large one, and a camera sweeping a stage (Bianco Hills' intro)
// made dozens at once, a hitch. Getting larger draws from FCRAM at full size at once, its copy
// following; the counts still spread the copies. New meshes measured a frame likewise (the rest
// count as close until their turn).
static const uint32_t kReduceSmallerPerFrame = 2, kReduceLargerPerFrame = 8, kDensNewPerFrame = 2;
static uint32_t s_reduceFrame, s_reduceSmaller, s_reduceLarger;
// auto acts only once a texture of the stage found no VRAM room: until then every texture fits at full
// size, so a smaller copy saves nothing and its switches only show (the title's file select). Once it
// acts it stays on for the stage, and shrinks nothing for kReduceWait frames, as no draw was measured
// before. The stage clear turns it off again.
static uint32_t s_reduceNoRoomBase, s_reduceOnFrame;
static bool s_reduceOn;
static bool reduceActive() {
	if (!s_reduceOn && pica_vram_no_room() != s_reduceNoRoomBase) s_reduceOn = true, s_reduceOnFrame = s_rFrames;
	return s_reduceOn;
}
// Each draw is measured every kDensEvery frames only, the draws of a frame taking turns so each
// frame does as much: a texture shown close is at full size again within as many frames (under a
// second). A draw's turn comes from what it draws (its textures and counts, and which of the
// frame's draws of those it is), not its place in the frame (#226): when the draws before it
// changed in number (an animation, a particle, Mario asleep), the same draw moved to another
// place, could miss its turn for good and the texture went smaller while shown close, then back. Every 4 frames cost the render thread 0.7-1.3 ms a frame; every 20,
// 0.2-0.4 ms, about as many textures kept smaller (console, Pinna/Ricco/Bianco, 2026-12-19).
static const uint32_t kDensEvery = 20;
// The cache entry of each map's texture for the draw being set up (textureForMap; null for EFB
// copies and the rest), for densityNote.
static TexEntry* s_mapEntry[8];
extern "C" void GX3DS_SetTextureReduce(int mode) { s_texReduce = mode; }
extern "C" void GX3DS_SetHudTextures(int half, int rgba4) { s_hudHalf = half != 0, s_hudRgba4 = rgba4 != 0; }
// Game thread when a font loads, render thread at uploads: each range is written before it counts.
static const uint32_t kFontSheetsMax = 32;
static uintptr_t s_fontSheet[kFontSheetsMax][2];
static std::atomic<uint32_t> s_fontSheets{0};
extern "C" void GX3DS_FontSheets(const void* block, unsigned long bytes) {
	const uintptr_t a = uintptr_t(block), e = a + bytes;
	const uint32_t n = s_fontSheets.load(std::memory_order_relaxed);
	for (uint32_t i = 0; i < n; i++)
		if (s_fontSheet[i][0] == a && s_fontSheet[i][1] == e) return;
	// (more fonts than places: the oldest place is taken again; a font no longer loaded then has none)
	const uint32_t i = n < kFontSheetsMax ? n : (a >> 5) % kFontSheetsMax;
	s_fontSheet[i][0] = a, s_fontSheet[i][1] = e;
	if (n < kFontSheetsMax) s_fontSheets.store(n + 1, std::memory_order_release);
	fprintf(stderr, "[gx3ds] font sheets at %p (%lu KB) kept at full size (hud_textures)\n", block, bytes >> 10);
}
static bool fontSheet(const void* p) {
	const uint32_t n = s_fontSheets.load(std::memory_order_acquire);
	for (uint32_t i = 0; i < n; i++)
		if (uintptr_t(p) >= s_fontSheet[i][0] && uintptr_t(p) < s_fontSheet[i][1]) return true;
	return false;
}
static std::unordered_map<TexKey, TexEntry, TexKeyHash> s_texCache;
// #291: a stripped texture's cache entry by its stub's slot, so its binds go straight to it: no goop
// map, copy or cache lookup, no hashing. (A 256-entry cache in front of s_texCache's lookup, about
// 2 us a bind on a console, went with it: only textures the game makes still go through the map.)
// One slot is one texture in the pack, so the same disc texture in several archives (Mario's goop
// dummy, in 19 of them) is one entry and one 3DS texture.
// Its key in s_texCache has the slot in place of an address (slotTag): no texture is at those.
// Sized when the pack's index is read; an entry erased from s_texCache leaves its slot (slotForget).
struct SlotRef {
	TexEntry* e;
	TexKey key;
};
static std::vector<SlotRef> s_slots;
static inline const uint8_t* slotTag(uint32_t slot) { return reinterpret_cast<const uint8_t*>(uintptr_t(slot) << 5 | 1); }
static inline void slotForget(const TexEntry& e) {
	if (e.slot && e.slot < s_slots.size() && s_slots[e.slot].e == &e) s_slots[e.slot].e = nullptr;
}
static uint32_t s_texBytes;
static std::vector<uint8_t> s_decodeBuf, s_scaleBuf, s_chainBuf[2];  // (s_chainBuf: texture_reduce = auto's levels)
static uint32_t s_texUploads, s_copyTexDraws, s_texSerial;

// settings.txt etc1_textures (lossy, docs/LOSSY.md): the game's compressed textures (CMPR, 4 bits a
// texel, decoded to RGB565 or RGBA5551 here: 16) kept as ETC1, 4 bits a texel, or ETC1A4 with alpha,
// 8: a quarter or half of the memory, and of the bytes the GPU reads, at a second lossy step. In the
// 2026-12-13 census they held 1.2-2.4 MB of each stage's 1.7-3.5 MB of texture VRAM. An encode takes
// ~20 ms of a New 3DS (once on the render thread: every stage began with seconds of 60-100 ms
// frames, issue #1), so it runs on a worker (core 2, lowest priority: the render thread's idle time)
// from the upload's level 0, with texture_reduce's smaller levels made there by the same 2x2
// averages; the texture is drawn as uploaded (from FCRAM) until etcApply swaps the encode in.
// Only textures without the game's own levels (theirs go below ETC1's 8x8 tiles) and not
// rewritten lately (each upload would be an encode).
struct EtcJob {
	TexKey key;
	uint32_t pw, ph, serial;
	uint64_t dataHash;  // the upload's: its result counts only while the entry holds that upload
	uint8_t levels;     // the levels the texture takes (level 0 and texture_reduce's below it)
	bool alpha;         // ETC1A4
	uint8_t* cmpr;      // its CMPR data, level 0 (malloc'd by the render thread, freed by the worker)
	uint8_t* out;       // the encode, every level texprep makes, one after another (null: none)
	uint64_t err, ticks;
};
static const uint32_t kEtcJobs = 128;
static EtcJob s_etcIn[kEtcJobs], s_etcOut[kEtcJobs];  // render thread -> worker -> render thread

static inline uint32_t etcLevelBytes(uint32_t w, uint32_t h, bool alpha) { return w * h / (alpha ? 1 : 2); }
static uint32_t etcJobBytes(const EtcJob& j) {
	uint32_t total = 0;
	for (int l = 0; l < j.levels; l++) total += etcLevelBytes(j.pw >> l, j.ph >> l, j.alpha);
	return total;
}
// The encodes kept on the SD card (sdmc:/sms/etc1/), made ahead from the disc image (texprep: the
// first-run pass, or the PC tool) or by the worker: read back at any later upload of the same data.
// Named by the data hash, size and alpha; each holds every level texprep makes, the first j.levels read.
#define kEtcDir "sdmc:/sms/etc1"
// The pack (texprep.h): its index read once, the file kept open, so a texture's encode is one seek
// and read instead of an SD card open (25-35 ms each). Render thread only.
static FILE* s_etcPack;
static std::vector<TexprepPackEntry> s_etcPackIndex;
static bool s_etcPackTried;
static std::vector<TexprepPackGroup> s_packGroups;  // the disc files' textures (texprep.h), by name
static std::vector<uint64_t> s_packGroupHashes;
static std::vector<uint64_t> s_packAmbiguous;  // sorted: level 0s whose levelled entries are named by texprepLevelsKey
static bool packAmbiguous(uint64_t h) { return std::binary_search(s_packAmbiguous.begin(), s_packAmbiguous.end(), h); }
static std::mutex s_packOpenLock;  // (the game thread's prefetch requests open it too)
static void etcPackOpenLocked();
static void etcPackOpen() {
	std::lock_guard<std::mutex> g(s_packOpenLock);
	if (!s_etcPackTried) etcPackOpenLocked();
}
static void etcPackOpenLocked() {
	s_etcPackTried = true;
	FILE* f = fopen(kEtcDir "/" TEXPREP_PACK_NAME, "rb");
	if (!f) return;
	// Unbuffered: each read is one seek and one read straight into the caller's buffer. Buffered,
	// a seek cost 3-11 ms on a New 3DS (2026-12-14: 17.5 ms a texture against 11.4, the reads
	// themselves the same; about 4-6 ms a read and 2.5-2.8 MB/s either way).
	setvbuf(f, nullptr, _IONBF, 0);
	TexprepPackHeader hd;
	if (fread(&hd, sizeof hd, 1, f) == 1 && memcmp(hd.magic, "ETCP", 4) == 0 && hd.version == TEXPREP_PACK_VERSION &&
	    hd.count < 65536 && fseek(f, long(hd.indexOffset), SEEK_SET) == 0) {
		s_etcPackIndex.resize(hd.count);
		s_slots.assign(size_t(hd.count) + 1, SlotRef{});  // (#291)
		if (fread(s_etcPackIndex.data(), sizeof(TexprepPackEntry), hd.count, f) == hd.count) {
			s_etcPack = f;
			uint32_t ng = 0;
			if (fread(&ng, sizeof ng, 1, f) == 1 && ng < 65536) {
				s_packGroups.resize(ng);
				if (fread(s_packGroups.data(), sizeof(TexprepPackGroup), ng, f) != ng) ng = 0;
				uint32_t nh = 0;
				for (uint32_t i = 0; i < ng; i++) nh = std::max(nh, s_packGroups[i].first + s_packGroups[i].count);
				s_packGroupHashes.resize(nh);
				if (ng && fread(s_packGroupHashes.data(), sizeof(uint64_t), nh, f) != nh) ng = 0;
				if (!ng) s_packGroups.clear(), s_packGroupHashes.clear();
				uint32_t na = 0;
				if (ng && fread(&na, sizeof na, 1, f) == 1 && na < 4096) {
					s_packAmbiguous.resize(na);
					if (fread(s_packAmbiguous.data(), sizeof(uint64_t), na, f) != na) s_packAmbiguous.clear();
					std::sort(s_packAmbiguous.begin(), s_packAmbiguous.end());
				}
			}
			fprintf(stderr, "[3ds] texture pack: %u entries, %u disc files' groups\n", unsigned(hd.count), unsigned(s_packGroups.size()));
			return;
		}
	}
	s_etcPackIndex.clear();
	fclose(f);
	fprintf(stderr, "[3ds] ETC1 pack " kEtcDir "/" TEXPREP_PACK_NAME " unreadable: not used\n");
}
// #169: a disc file's textures read from the pack while the game loads it (GX3DS_PackPrefetch, as
// the game opens the file), in a few large reads on a thread of their own, instead of one read each
// at their first draws (about 11 ms each on a New 3DS, most in a stage's first second of play).
// Each texture's bytes held apart in linear memory, and kept once taken (the same texture is often
// asked for again: data shared by several of the game's textures, or one made again; freed as
// taken, Bianco Hills read 64 a second time from the SD card), but those taken are the first freed
// when the sets pass kPrefetchBudget or linear memory falls under kPrefetchLow. Not in the game's heap (8 MB of blocks there filled
// and split it: out of memory loading Pianta Village after six stages); never below
// kPrefetchFloor of linear memory left free; a set's remaining textures kept until the sets read
// after it pass kPrefetchBudget, until kPrefetchIdle frames after the last taken from it (a
// stage's are taken in its first seconds of play), or kPrefetchOld frames old.
struct PrefetchItem {
	uint32_t off, bytes;
	uint8_t* data;  // null once freed
	bool taken;
};
struct PrefetchSet {
	uint64_t name;
	size_t bytes, taken;              // held now, and of them taken already
	std::vector<PrefetchItem> items;  // by offset
	uint32_t madeFrame, usedFrame;    // (s_rFrames)
	uint32_t hits;
	bool shared;  // kPfShared's: drawn from all through a stage (the HUD's, late)
};
static const size_t kPrefetchBudget = 6u << 20, kPrefetchFloor = 8u << 20, kPrefetchLow = 4u << 20;
static const uint32_t kPrefetchOld = 900, kPrefetchIdle = 150;
static const uint32_t kPrefetchGap = 16u << 10;   // (a gap this small read through: cheaper than another read)
static const uint32_t kPrefetchRange = 512u << 10;  // (the most read at once, into one reused buffer)
// A texture taken this small is kept while its set is: one many models share (each model's copy is
// a texture of its own to the game) is asked for again and again, and each read costs ~11 ms.
static const uint32_t kPrefetchSmall = 4u << 10;
// The archives every stage loads (re-queued before each other archive, so they stay held).
static const char* const kPfShared[] = {"game_6.szs", "mario.szs", "common.szs"};
static std::condition_variable s_pfWake;
static std::vector<PrefetchSet*> s_pfSets;  // oldest first
static std::vector<std::pair<uint64_t, std::string>> s_pfQueue;
static bool s_pfStarted;
static bool pfHas(uint64_t name) {
	for (PrefetchSet* s : s_pfSets)
		if (s->name == name) return true;
	for (auto& q : s_pfQueue)
		if (q.first == name) return true;
	return false;
}
static void pfFreeSet(PrefetchSet* s) {
	for (PrefetchItem& it : s->items)
		if (it.data) pica_linear_free_block(it.data);
	delete s;
}
// The taken textures' bytes freed, oldest sets first, until held is at most keep (s_pfLock held).
static size_t pfFreeTakenLocked(size_t held, size_t keep) {
	for (PrefetchSet* s : s_pfSets) {
		if (held <= keep) break;
		for (PrefetchItem& it : s->items)
			if (it.taken && it.data && it.bytes > kPrefetchSmall) {
				pica_linear_free_block(it.data);
				it.data = nullptr;
				s->bytes -= it.bytes, s->taken -= it.bytes, held -= it.bytes;
			}
	}
	return held;
}
static size_t pfHeldLocked() {
	size_t n = 0;
	for (PrefetchSet* s : s_pfSets) n += s->bytes;
	return n;
}
static void pfLoad(uint64_t name, const std::string& path, FILE* f, std::vector<uint8_t>& buf) {
	const TexprepPackGroup* g = nullptr;
	for (const TexprepPackGroup& x : s_packGroups)
		if (x.name == name) g = &x;
	if (!g) return;
	const uint64_t t0 = svcGetSystemTick();
	std::vector<std::pair<uint32_t, uint32_t>> want;  // (offset, bytes) of every entry with its hashes
	for (uint32_t i = 0; i < g->count; i++) {
		const uint64_t h = s_packGroupHashes[g->first + i];
		const TexprepPackEntry key{h, 0, 0, 0, 0, 0, 0, 0};
		for (auto it = std::lower_bound(s_etcPackIndex.begin(), s_etcPackIndex.end(), key, texprepEntryLess);
		     it != s_etcPackIndex.end() && it->hash == h; ++it)
			want.emplace_back(it->offset, it->bytes);
	}
	std::sort(want.begin(), want.end());
	want.erase(std::unique(want.begin(), want.end()), want.end());
	bool shared = false;
	for (const char* sh : kPfShared) shared |= texprepNameHash(sh) == name;
	PrefetchSet* set = new PrefetchSet{name, 0, 0, {}, s_rFrames, s_rFrames, 0, shared};
	uint32_t reads = 0;
	size_t got = 0;
	const char* cut = "";
	for (size_t i = 0; i < want.size() && !*cut;) {
		const uint32_t from = want[i].first;
		uint32_t to = from + want[i].second;
		size_t j = i + 1;
		while (j < want.size() && want[j].first <= to + kPrefetchGap && want[j].first + want[j].second - from <= kPrefetchRange)
			to = std::max(to, want[j].first + want[j].second), j++;
		buf.resize(std::max<size_t>(buf.size(), to - from));
		if (fseek(f, long(from), SEEK_SET) != 0 || fread(buf.data(), 1, to - from, f) != to - from) break;
		reads++;
		for (size_t k = i; k < j; k++) {
			if (pica_linear_free() < kPrefetchFloor + want[k].second) {  // (left to the textures)
				cut = " (cut short: linear memory)";
				break;
			}
			uint8_t* d = static_cast<uint8_t*>(pica_linear_alloc(want[k].second));
			if (!d) {
				cut = " (cut short: linear memory)";
				break;
			}
			memcpy(d, buf.data() + (want[k].first - from), want[k].second);
			set->items.push_back(PrefetchItem{want[k].first, want[k].second, d, false});
			set->bytes += want[k].second;
			got++;
		}
		i = j;
	}
	const uint64_t ticks = svcGetSystemTick() - t0;
	std::lock_guard<std::mutex> l(s_pfLock);
	s_pfSets.push_back(set);
	size_t total = pfFreeTakenLocked(pfHeldLocked(), kPrefetchBudget);
	while (total > kPrefetchBudget) {  // the oldest out, the shared archives' last (the HUD draws from them late)
		size_t i = 0;
		while (i + 1 < s_pfSets.size() && s_pfSets[i]->shared) i++;
		if (i + 1 >= s_pfSets.size()) i = 0;
		if (s_pfSets[i] == set || s_pfSets.size() < 2) break;
		total -= s_pfSets[i]->bytes;
		pfFreeSet(s_pfSets[i]);
		s_pfSets.erase(s_pfSets.begin() + i);
	}
	s_pfFiles++, s_pfReads += reads, s_pfBytes += set->bytes, s_pfTicks += ticks;
	fprintf(stderr, "[pack] %s: %u of %u textures' entries read ahead, %u KB in %u reads, %.0f ms%s\n", path.c_str(), unsigned(got),
	        unsigned(want.size()), unsigned(set->bytes >> 10), unsigned(reads), double(ticks) / kTicksPerMs, cut);
}
static void pfThread() {
	FILE* f = fopen(kEtcDir "/" TEXPREP_PACK_NAME, "rb");
	if (!f) return;
	setvbuf(f, nullptr, _IONBF, 0);
	std::vector<uint8_t> buf;
	buf.reserve(kPrefetchRange);
	for (;;) {
		std::pair<uint64_t, std::string> job;
		{
			std::unique_lock<std::mutex> l(s_pfLock);
			s_pfWake.wait(l, [] { return !s_pfQueue.empty(); });
			job = s_pfQueue.front();
		}
		pfLoad(job.first, job.second, f, buf);
		std::lock_guard<std::mutex> l(s_pfLock);
		s_pfQueue.erase(s_pfQueue.begin());
	}
}
// pica's call when a texture finds no linear memory (#228): the read-ahead gives way, taken bytes
// first, then whole sets oldest first, until the texture and a margin fit. Textures that miss here
// are read from the SD card when asked for. Not if the lock is held (this thread inside packRead).
static size_t pfRelief(size_t want) {
	std::unique_lock<std::mutex> l(s_pfLock, std::try_to_lock);
	if (!l.owns_lock() || s_pfSets.empty()) return 0;
	const size_t goal = want + (512u << 10), before = pfHeldLocked();
	size_t held = pfFreeTakenLocked(before, 0);
	// whole sets, oldest first, the shared ones (game_6: the HUD, mario, common) last: they were read at
	// boot, so they are the oldest, but the next stage needs them again (Noki Bay's landing read the HUD's
	// textures one at a time after a stage load gave its set away, #250)
	for (int shared = 0; shared < 2; shared++)
		for (size_t i = 0; i < s_pfSets.size() && pica_linear_free() < goal;) {
			PrefetchSet* s = s_pfSets[i];
			if (s->shared != bool(shared)) {
				i++;
				continue;
			}
			held -= s->bytes;
			pfFreeSet(s);
			s_pfSets.erase(s_pfSets.begin() + long(i));
		}
	s_pfRelief++;
	s_pfReliefKB += uint32_t((before - held) >> 10);
	return before - held;
}
// Archives the game opens once, at boot, whose textures are made again after every stage change
// (the textures go with the stage): read ahead again with each archive opened after them. In
// Delfino Plaza 45 of 57 textures still read singly were theirs (game_6: the HUD and menus).
static void pfQueueLocked(uint64_t name, const char* path) {
	bool known = false;
	for (const TexprepPackGroup& x : s_packGroups) known |= x.name == name;
	if (known && !pfHas(name)) s_pfQueue.emplace_back(name, path);
}
// The game opens a disc file (main.cpp's DVD wraps): its textures read ahead, if the pack has them.
extern "C" void GX3DS_PackPrefetch(const char* path) {
	if (!path || (!s_plainMode && !s_etc1On)) return;
	etcPackOpen();
	if (!s_etcPack || s_packGroups.empty()) return;
	const uint64_t name = texprepNameHash(path);
	bool known = false;
	for (const TexprepPackGroup& x : s_packGroups) known |= x.name == name;
	if (!known) return;
	std::lock_guard<std::mutex> l(s_pfLock);
	if (pfHas(name)) return;
	const size_t before = s_pfQueue.size();
	bool shared = false;
	for (const char* sh : kPfShared) shared |= texprepNameHash(sh) == name;
	if (!shared)  // (first, so the archive opened is the newest set, the last the budget frees)
		for (const char* sh : kPfShared) pfQueueLocked(texprepNameHash(sh), sh);
	s_pfQueue.emplace_back(name, path);
	if (s_pfQueue.size() == before) return;
	if (!s_pfStarted) {
		s_pfStarted = true;
		pica_set_linear_relief(pfRelief);
		std::thread(pfThread).detach();
	}
	s_pfWake.notify_one();
}
// Sets no longer wanted freed (s_pfLock held; render thread), and taken textures' bytes when
// linear memory runs low.
static void pfAgeLocked() {
	if (!s_pfSets.empty() && pica_linear_free() < kPrefetchLow) pfFreeTakenLocked(pfHeldLocked(), 0);
	for (size_t i = 0; i < s_pfSets.size();) {
		PrefetchSet* s = s_pfSets[i];
		if (s->bytes == 0 ||
		    (!s->shared && (s_rFrames - s->madeFrame > kPrefetchOld || (s->hits && s_rFrames - s->usedFrame > kPrefetchIdle)))) {
			pfFreeSet(s);
			s_pfSets.erase(s_pfSets.begin() + i);
		} else {
			i++;
		}
	}
}
// n bytes of the pack at e's offset into dst: from what was read ahead (and freed there), else
// from the SD card.
// n bytes of e's blob from byte skip (an ETC1 entry's encode starts after its TexprepPlainHead).
static bool packRead(const TexprepPackEntry& e, void* dst, uint32_t n, uint32_t skip = 0) {
	{
		std::lock_guard<std::mutex> l(s_pfLock);
		pfAgeLocked();
		for (PrefetchSet* s : s_pfSets) {
			auto it = std::lower_bound(s->items.begin(), s->items.end(), e.offset,
			                           [](const PrefetchItem& x, uint32_t o) { return x.off < o; });
			if (it == s->items.end() || it->off != e.offset || !it->data || skip + n > it->bytes) continue;
			memcpy(dst, it->data + skip, n);
			if (!it->taken) it->taken = true, s->taken += it->bytes;
			s->usedFrame = s_rFrames;
			s->hits++;
			s_pfHits++;
			return true;
		}
		if (!s_pfSets.empty() || !s_pfQueue.empty()) s_pfMisses++;
	}
	return fseek(s_etcPack, long(e.offset + skip), SEEK_SET) == 0 && fread(dst, 1, n, s_etcPack) == n;
}
// The encode of j, or null; *low: the pack has it, but under etc1_min_quality (keep it decoded).
static uint8_t* etcLoad(const EtcJob& j, bool* low) {
	*low = false;
	if (!s_etcPackTried) etcPackOpen();
	const uint32_t n = etcJobBytes(j);
	if (s_etcPack) {
		const TexprepPackEntry key{j.dataHash, uint16_t(j.pw), uint16_t(j.ph), uint8_t(j.alpha), 0, 0, 0, 0};
		auto it = std::lower_bound(s_etcPackIndex.begin(), s_etcPackIndex.end(), key, texprepEntryLess);
		if (it != s_etcPackIndex.end() && !texprepEntryLess(key, *it) && sizeof(TexprepPlainHead) + n <= it->bytes) {
			if (it->quality < s_etcFloor) {
				*low = true;
				return nullptr;
			}
			uint8_t* b = static_cast<uint8_t*>(malloc(n));
			if (b && !packRead(*it, b, n, sizeof(TexprepPlainHead))) free(b), b = nullptr;
			return b;
		}
	}
	// Else one the game encoded itself (etcSave), its own file.
	char path[96];
	texprepPath(path, sizeof path, kEtcDir, j.dataHash, j.pw, j.ph, j.alpha);
	FILE* f = fopen(path, "rb");
	if (!f) return nullptr;
	uint8_t* b = static_cast<uint8_t*>(malloc(n));
	if (b && fread(b, 1, n, f) != n) free(b), b = nullptr;
	fclose(f);
	return b;
}
// A 2D picture the pack holds at the size it is drawn at (TEXPREP_PICTURE, #137): its RGBA8, rows
// from the top, malloc'd, and its size; null if none.
static uint8_t* pictureLoad(uint64_t hash, uint32_t* w, uint32_t* h) {
	if (!s_etcPackTried) etcPackOpen();
	if (!s_etcPack) return nullptr;
	const TexprepPackEntry key{hash, 0, 0, 0, 0, 0, 0, 0};
	for (auto it = std::lower_bound(s_etcPackIndex.begin(), s_etcPackIndex.end(), key, texprepEntryLess);
	     it != s_etcPackIndex.end() && it->hash == hash; ++it) {
		if (it->alpha != TEXPREP_PICTURE || it->bytes != uint32_t(it->pw) * it->ph * 4) continue;
		uint8_t* b = static_cast<uint8_t*>(malloc(it->bytes));
		if (b && !packRead(*it, b, it->bytes)) free(b), b = nullptr;
		*w = it->pw, *h = it->ph;
		return b;
	}
	return nullptr;
}
// settings.txt pack_textures (#169): a texture the pack holds in its final form (TEXPREP_PLAIN,
// texconv.h: the same bytes textureForMap would make, made ahead by the texture pass) taken from it
// instead of decoded and converted here: on (1), off (0), or check (2): made here as always, and
// compared byte for byte with the pack's, for testing. Only under the settings the pack is made
// with (TexconvOptions' defaults; main.cpp says when they differ).
extern "C" void GX3DS_SetPackTextures(int mode) { s_plainMode = mode; }
static bool s_etcDirect = true;  // settings.txt etc1_direct (#278): the ETC1 pack's copy without a decode first
extern "C" void GX3DS_SetEtcDirect(int on) { s_etcDirect = on != 0; }
// #278, arena strip: a stage archive's texture whose pixels the pack holds has them replaced, at the
// archive's load (strip_3ds.cpp), by this stub (32 bytes, the pixels' alignment): the pack's hash of
// them. Its draws take the pack's copy by that hash; nothing reads, hashes or rechecks the pixels.
struct TexStub {
	uint32_t magic[2];  // kStubMagic, then its complement
	uint64_t hash;      // the pack's key: the level 0 pixels' hash (hashBytes, as dh below)
	// levels: the mip levels in bits 0-7, kStubBlank set when level 0 was all zero (its levels are
	// what shows), and in bits 8-27 its slot (#291): 1 + the position of its entry in the pack's
	// index (GX3DS_PackServes), 0 when it has none (a goop layer's map nothing reads).
	uint32_t fmt, w, h, levels;
};
static const uint32_t kStubMagic = 0x53334453;  // "S3DS"
static const uint32_t kStubBlank = 0x80000000;
static const uint32_t kStubSlotShift = 8, kStubSlotMask = 0xFFFFF;
static_assert(sizeof(TexStub) == 32, "a stub fills the pixels' 32-byte alignment");
static inline const TexStub* texStub(const uint8_t* p) {
	const TexStub* t = reinterpret_cast<const TexStub*>(p);
	return p && t->magic[0] == kStubMagic && t->magic[1] == ~kStubMagic ? t : nullptr;
}
// #291: a stub's slot (0: none, or past the pack's index), and the texture cache's key for the
// texture at p: by its slot when it has one, else by its address. Every lookup of s_texCache by a
// texture's address goes through it (the stage map's goop surface, the draw trace).
static inline uint32_t stubSlot(const TexStub* t) {
	const uint32_t slot = t ? (t->levels >> kStubSlotShift) & kStubSlotMask : 0;
	return slot < s_slots.size() ? slot : 0;
}
static inline TexKey texKeyAt(const uint8_t* p, uint32_t fmt, uint32_t w, uint32_t h, uint32_t tlutAddr = 0, uint32_t tlutFmt = 0) {
	const uint32_t slot = stubSlot(texStub(p));
	return TexKey{slot ? slotTag(slot) : p, fmt, w, h, tlutAddr, tlutFmt};
}

// #290: a GPU-only copy destination (the screen texture, the mirror camera's, Phantamanta's shadow):
// the game keeps only this marker where the copy's texels would be (decomp patch 3ds-0091). Nothing
// on the CPU reads them, and this renderer draws the copy's own texture, so the buffer is never
// decoded: before the first copy its draws sample zero, as the game's zeroed buffer did (white, the
// renderer's no-texture, showed the bath drops' green over Bowser's stage when falling off it).
static const uint32_t kCopyDestMagic = 0x53334344;  // "S3CD"
static inline bool texCopyDest(const uint8_t* p) {
	const uint32_t* m = reinterpret_cast<const uint32_t*>(p);
	return p && m[0] == kCopyDestMagic && m[1] == ~kCopyDestMagic;
}
extern "C" void GX3DS_MarkCopyDest(void* pixels) {
	uint32_t* m = static_cast<uint32_t*>(pixels);
	m[0] = kCopyDestMagic, m[1] = ~kCopyDestMagic;
	for (int i = 2; i < 8; i++) m[i] = 0;
}

// Whether the texture settings are the ones the pack is made with (main.cpp, after setting them all).
extern "C" int GX3DS_PackSettingsMatch() {
	const TexconvOptions o;
	s_plainSettings = s_tex16 == o.tex16 && s_tex4 == o.tex4 && s_rgb5a3Rgba4 == o.rgb5a3Rgba4 && s_hudHalf == o.hudHalf &&
	                  s_hudRgba4 == o.hudRgba4 && s_mips == o.mips && s_texReduce == o.reduce;
	return s_plainSettings;
}
struct PlainWant {
	uint64_t hash;
	uint8_t kind, levels, extra;
	bool half;
	uint32_t pw, ph;
};
// The pack's entry for want: its head and texels (malloc'd, *bytes long), or null.
static uint8_t* plainLoad(const PlainWant& want, const TexprepPackEntry** entry) {
	if (!s_etcPackTried) etcPackOpen();
	if (!s_etcPack) return nullptr;
	const TexprepPackEntry key{want.hash, 0, 0, 0, 0, 0, 0, 0};
	for (auto it = std::lower_bound(s_etcPackIndex.begin(), s_etcPackIndex.end(), key, texprepEntryLess);
	     it != s_etcPackIndex.end() && it->hash == want.hash; ++it) {
		// A 2D form over 256 a side (or with levels) is never made as a picture, so the BTI's 2D entry
		// is texel for texel the flat one asked for here (the talk box's 292x58 mask).
		const bool sameForm = it->alpha == want.kind ||
		                      (want.kind == TEXPREP_PLAIN_FLAT && it->alpha == TEXPREP_PLAIN_2D &&
		                       (want.pw > 256 || want.ph > 256 || want.levels > 1));
		if (!sameForm || it->pw != want.pw || it->ph != want.ph || it->levels != want.levels ||
		    ((it->quality >> 8) & 15) != want.extra || bool((it->quality >> 12) & 1) != want.half || it->bytes < sizeof(TexprepPlainHead))
			continue;
		uint8_t* b = static_cast<uint8_t*>(malloc(it->bytes));
		if (b && !packRead(*it, b, it->bytes)) free(b), b = nullptr;
		*entry = &*it;
		return b;
	}
	return nullptr;
}
static void etcSave(const EtcJob& j, uint32_t bytes) {
	static bool made;
	if (!made) mkdir(kEtcDir, 0777), made = true;
	char path[96], tmp[100];
	texprepPath(path, sizeof path, kEtcDir, j.dataHash, j.pw, j.ph, j.alpha);
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE* f = fopen(tmp, "wb");
	if (!f) return;
	bool ok = fwrite(j.out, 1, bytes, f) == bytes;
	ok = fclose(f) == 0 && ok;
	if (ok) rename(tmp, path);  // (whole or not at all: a quit mid-write leaves only the .tmp)
	else remove(tmp);
}
// The encode of j's CMPR data (texprepEncode, as the disc's are made): j.out, null: no memory; j.cmpr
// freed. j.alpha follows the encode's own look at the texels.
static void etcEncode(EtcJob& j) {
	uint32_t bytes = 0, pw, ph;
	bool alpha = j.alpha;
	const uint64_t t0 = svcGetSystemTick();
	j.out = nullptr;
	j.err = 0;
	static const Etc1Effort kFast = ETC1_EFFORT_FAST;  // (in play, on the worker: the cheap one)
	if (texprepEncode(j.cmpr, j.key.w, j.key.h, &j.out, &bytes, &alpha, &pw, &ph, &j.err, &kFast)) {
		j.alpha = alpha;
		// (One under etc1_min_quality is dropped, not kept: such misses are few, and a later run
		// with a lower floor makes it again.)
		if (pw == j.pw && ph == j.ph && texprepQuality(j.err, pw, ph) >= s_etcFloor) etcSave(j, bytes);
		else free(j.out), j.out = nullptr;
	}
	j.ticks = svcGetSystemTick() - t0;
	free(j.cmpr);
	j.cmpr = nullptr;
}

static void etcWorker(void*) {
	for (;;) {
		const uint32_t t = s_etcInTail.load(std::memory_order_relaxed);
		if (t == s_etcInHead.load(std::memory_order_acquire)) {
			pica_worker_wait();
			continue;
		}
		EtcJob j = s_etcIn[t % kEtcJobs];
		s_etcInTail.store(t + 1, std::memory_order_release);
		etcEncode(j);
		const uint32_t o = s_etcOutHead.load(std::memory_order_relaxed);
		if (o - s_etcOutTail.load(std::memory_order_acquire) < kEtcJobs) {
			s_etcOut[o % kEtcJobs] = j;
			s_etcOutHead.store(o + 1, std::memory_order_release);
		} else {
			free(j.out);
		}
	}
}
// Whether an encode can be queued (the worker started the first time it is asked).
static bool etcRoom() {
	if (!s_etcWorker) s_etcWorker = pica_worker_start(etcWorker) ? 1 : -1;
	return s_etcWorker > 0 && s_etcInHead.load(std::memory_order_relaxed) - s_etcInTail.load(std::memory_order_acquire) < kEtcJobs;
}


// The worker's encodes into the texture cache (before a draw looks its textures up): each entry
// still holding the upload it was made from gets its ETC1 texture, with the same levels and the
// same VRAM size wanted (texture_reduce), the uploaded one freed.
static void etcSwapIn(TexEntry& e, const EtcJob& j) {
	{
		{
			const int fmt = j.alpha ? PICA_TF_ETC1A4 : PICA_TF_ETC1;
			PicaTex* t = j.levels > 1 ? pica_tex_create_mip(j.pw, j.ph, j.levels, 0.f, fmt) : pica_tex_create_fmt(j.pw, j.ph, fmt);
			if (t) {
				const uint8_t* src = j.out;
				for (int l = 0; l < j.levels; l++) {
					pica_tex_upload_level_raw(t, l, src);
					src += etcLevelBytes(j.pw >> l, j.ph >> l, j.alpha);
				}
				if (e.extra) pica_tex_level0_only(t);
				if (s_texReduce == 3) pica_tex_set_vram_skip(t, e.reduce);
				if (j.ticks) pica_etc1_note(j.pw, j.ph, j.alpha, j.err, j.ticks);  // (encodes only, not card reads)
				s_etcSwaps++;
				s_etcSwapKB[0] += pica_tex_bytes(e.tex) >> 10;
				s_etcSwapKB[1] += pica_tex_bytes(t) >> 10;
				s_texBytes -= pica_tex_bytes(e.tex);
				pica_tex_free(e.tex);
				e.tex = t;
				s_texBytes += pica_tex_bytes(t);
			}
		}
	}
}
static void etcApply() {
	const uint32_t head = s_etcOutHead.load(std::memory_order_acquire);
	for (uint32_t i = s_etcOutTail.load(std::memory_order_relaxed); i != head; i++) {
		EtcJob& j = s_etcOut[i % kEtcJobs];
		auto it = s_texCache.find(j.key);
		if (j.out && it != s_texCache.end() && it->second.tex && it->second.serial == j.serial && it->second.dataHash == j.dataHash)
			etcSwapIn(it->second, j);
		free(j.out);
		s_etcOutTail.store(i + 1, std::memory_order_release);
	}
}

// EFB copies: each destination address the game copies the EFB to gets a texture holding a
// window of the EFB around the source rectangle of its latest copy (platform/3ds/pica,
// pica_copy_tex_layout), replaced when a copy needs another size or format. A draw sampling
// that address maps its texture coordinates through the rectangle into the window (copyMap).
struct EfbCopy {
	const void* dest;
	PicaTex* tex;
	float x, y, w, h;  // source rectangle in EFB pixels
	float win[4];      // the texture's EFB window (x, y, w, h), its top row at t = 1
	uint32_t usedFrame;
	uint32_t clock;  // writeClock() at the latest copy: CPU writes to dest after it make the snapshot stale
	uint32_t fmt;    // copy texture format (1, 7-10: one byte a texel, a map such as the goop's)
	bool reduced;    // at half its size: no VRAM was left for its own (see the copy below)
	uint32_t triedFrame;  // when a coarser texture than its own last tried for its own size
	uint32_t copiedFrame;  // the render frame of its latest copy
};
static std::vector<EfbCopy> s_efbCopies;
// A new stage (GX3DS_NewStage): kept, the stages left behind's copies held the copy arena, so after a
// few stages a console's new stage found it full and its own copies got half-size textures (blurry
// water and haze; Plaza after four stages: 16 copies, 778 KB, against 2 and 422 fresh), and their
// textures held VRAM and the texture cache. Stages share next to nothing but the HUD and Mario, so
// the copies and cached textures not drawn in the frame the GX thread found the new stage at go
// when the render thread has drawn it (made again when next copied or drawn), and kStageLateFrames
// on, those not drawn since (that frame may have been the stage before's last).
static std::atomic<uint32_t> s_stageFrame{0};  // the GX thread's frame count at the new stage (0: none)
static uint32_t s_stageLate;                    // the render frame of the second sweep (0: none)
static uint32_t s_stageLateFrom;                // and the frame its things must have been drawn since
static const uint32_t kStageLateFrames = 60;
// Bianco Hills copies to 7 destinations a frame (5 goop maps, a 256x256 RGB5A3 copy, the screen
// texture), Noki Bay to 11 (8 goop maps of 32x32 to 256x256): with fewer kept, some were replaced
// every frame, and a goop map whose copy texture goes is drawn from its memory, two frames behind
// (its last frame's cleaning lost: the goop never went). The copy arena (pica_draw.c) holds them.
static const size_t kMaxEfbCopies = 16;
static const uintptr_t kStampPage = 4096;  // the write stamps' granule (sms-pc-port's gx_fifo.cpp, kStampShift)

// Logs each distinct kind of EFB copy once (destination, rectangle, format, flags).
static void logCopyKind(const EfbCopy* c, uint32_t ctrl, uint32_t pix) {
	if (!s_verbose) return;
	static std::vector<uint64_t> seen;
	const uint32_t fmt = ((ctrl >> 3) & 1) << 3 | ((ctrl >> 4) & 7);
	uint64_t key = (uint64_t(uintptr_t(c->dest)) << 32) ^ (uint64_t(ctrl) << 8) ^ pix ^
	               (uint64_t(uint32_t(c->w)) << 20) ^ (uint64_t(uint32_t(c->h)) << 40);
	for (uint64_t k : seen)
		if (k == key) return;
	if (seen.size() < 64) seen.push_back(key);
	fprintf(stderr,
	        "[copy] dest %p rect %d,%d %dx%d fmt %u intensity %d half %d clear %d (AR %04x GB %04x) efb-pixfmt %u%s\n",
	        c->dest, int(c->x), int(c->y), int(c->w), int(c->h), fmt, ((ctrl >> 15) & 3) == 3, (ctrl >> 9) & 1,
	        (ctrl >> 11) & 1, rs.bp[BP_CLEAR_AR] & 0xFFFF, rs.bp[BP_CLEAR_GB] & 0xFFFF, pix,
	        pix == 3 ? (fmt == 6 ? " (Z copy: from the depth buffer, read back)" : " (Z copy: not supported, colour copied)") : "");
}

// GX coordinates (s, t) of a copy to its texture's: (s * as + bs, t * at + bt).
static inline void copyMap(const EfbCopy* c, float& as, float& bs, float& at, float& bt) {
	as = c->w / c->win[2];
	bs = (c->x - c->win[0]) / c->win[2];
	at = -c->h / c->win[3];
	bt = 1.f - (c->y - c->win[1]) / c->win[3];
}

// A profiler ceiling (profile_steps = trades): the texture copies of colour formats left out, with
// their clears (the mirror's and the screen texture's in Delfino Plaza); one-byte maps still copied.
static volatile int s_skipColourCopies;
// A profiler step (profile_steps = lighting): 1 the shader's lights drawn without attenuation, 2 no
// lighting in the shader (each lit draw's factor flat, as without normals).
static volatile int s_lightMode;

// A bit per destination, from its address: most textures a draw looks up are not copies, and the
// list (tens of copies, each a large struct) was scanned for every one of them.
static uint64_t s_efbMask;
static bool s_efbMaskOk;  // false: the list changed since s_efbMask was made
static inline uint64_t efbBit(const void* p) {
	const uintptr_t a = uintptr_t(p);
	return 1ull << ((a >> 5 ^ a >> 11 ^ a >> 17) & 63);
}
static EfbCopy* findEfbCopy(const void* p) {
	if (!s_efbMaskOk) {
		s_efbMask = 0;
		for (const EfbCopy& c : s_efbCopies) s_efbMask |= efbBit(c.dest);
		s_efbMaskOk = true;
	}
	if (!(s_efbMask & efbBit(p))) return nullptr;
	for (EfbCopy& c : s_efbCopies)
		if (c.dest == p) return &c;
	return nullptr;
}

// Native goop maps (#283). Each goop layer's map is one buffer: an I8 texture in linear FCRAM in the
// PICA's own layout (8x8 tiles, Morton order, rows from the bottom), which the game reads and writes
// (patch 3ds-0089: TPollutionPos::mapIndex) and the GPU samples as it is: no VRAM copy, no upload, no
// conversion. Draws binding the map's GX address (gc, the ResTIMG's pixels, which nothing reads now)
// sample it; a frame whose pass copied the map (model stamps) samples that copy until the copy is read
// back into the buffer. Made at a stage's set-up (the game thread), looked up on the render and GX
// threads: slots are filled once and only reused after a new stage, when unsampled for a second.
struct GoopNative {
	std::atomic<const void*> gc;  // the map's GX address (null: free slot)
	uint8_t* data;
	PicaTex* tex;
	uint32_t w, h;
	std::atomic<uint32_t> written;  // GX3DS_GoopMapWritten's count (game thread)
	uint32_t seen;                  // and the count the render thread last flushed at
	std::atomic<uint32_t> lastUse;  // the render frame it was last sampled in
	uint32_t stage;                 // s_gnStage when made
};
static const int kGoopNative = 16;
static GoopNative s_gn[kGoopNative];
static std::atomic<uint32_t> s_gnStage{0};  // moved by GX3DS_NewStage
static GoopNative* goopNativeFor(const void* p) {
	if (!p) return nullptr;
	for (GoopNative& n : s_gn)
		if (n.gc.load(std::memory_order_acquire) == p) return &n;
	return nullptr;
}
static GoopNative* goopNativeByData(const void* p) {
	if (!p) return nullptr;
	for (GoopNative& n : s_gn)
		if (n.gc.load(std::memory_order_acquire) && n.data == p) return &n;
	return nullptr;
}
// The game thread, as a goop layer is set up (TPollutionLayer::initTex): the map's buffer, w x h
// bytes, zeroed, or null (no linear memory: the game keeps its own map, drawn as before).
extern "C" void SMS3DS_GoopJobWait(void);  // goopjob_3ds.cpp (#292)
extern "C" uint8_t* GX3DS_GoopMap(const void* gc, uint32_t w, uint32_t h) {
	SMS3DS_GoopJobWait();  // (#292: no goop work on a map made again or freed under it)
	if (w < 8 || h < 8 || (w & (w - 1)) || (h & (h - 1)) || w > 1024 || h > 1024) return nullptr;
	static std::mutex s_lock;
	std::lock_guard<std::mutex> hold(s_lock);
	const uint32_t stage = s_gnStage.load(), now = s_rFrames;
	GoopNative* slot = goopNativeFor(gc);
	if (slot && (slot->w != w || slot->h != h)) {  // (another layer at that address: made again)
		slot->gc.store(nullptr, std::memory_order_release);
		pica_tex_free(slot->tex);
		slot->tex = nullptr, slot->data = nullptr;
		slot = nullptr;
	}
	if (!slot) {
		for (GoopNative& n : s_gn) {  // a free slot, else one a stage before unsampled for a second
			if (!n.gc.load()) {
				slot = &n;
				break;
			}
			if (n.stage != stage && now - n.lastUse.load() > 60 && !slot) slot = &n;
		}
		if (slot && slot->gc.load()) {
			slot->gc.store(nullptr, std::memory_order_release);
			pica_tex_free(slot->tex);
			slot->tex = nullptr, slot->data = nullptr;
		}
		if (slot) {
			PicaTex* t = pica_tex_create_fmt(w, h, PICA_TF_I8);
			if (t) {
				pica_tex_no_vram(t);
				slot->tex = t, slot->data = static_cast<uint8_t*>(pica_tex_data(t));
				slot->w = w, slot->h = h, slot->seen = 0, slot->written.store(1);
				slot->lastUse.store(now), slot->stage = stage;
				slot->gc.store(gc, std::memory_order_release);
			}
		}
	}
	uint8_t* d = slot && slot->gc.load() ? slot->data : nullptr;
	if (d) memset(d, 0, size_t(w) * h), slot->stage = stage, slot->written.fetch_add(1);
	if (!d) fprintf(stderr, "[goop] no native map for %p (%ux%u): the game's own kept\n", gc, unsigned(w), unsigned(h));
	return d;
}
// The copy destination a goop layer done on the CPU copies to instead of its map (MarDirectorInitECT.cpp):
// its copy keeps its place among the frame's copies, the order map passes are told by, and does nothing.
alignas(32) static uint8_t s_goopSkip[32];
extern "C" void* GX3DS_GoopCopySkip(void) { return s_goopSkip; }
// The game thread, between freeing the stage it leaves and loading the next (GX3DS_StageClear): every
// native map let go, so an address one had serves no other texture of the next stage as that map. Freed
// once the GPU is past them (pica_tex_free).
static void goopNativeStageClear() {
	SMS3DS_GoopJobWait();
	for (GoopNative& n : s_gn) {
		if (!n.gc.load()) continue;
		n.gc.store(nullptr, std::memory_order_release);
		pica_tex_free(n.tex);
		n.tex = nullptr, n.data = nullptr;
	}
}
// The game thread, after writing a native map: the render thread flushes it before it is next sampled.
extern "C" void GX3DS_GoopMapWritten(const uint8_t* data) {
	if (GoopNative* n = goopNativeByData(data)) n->written.fetch_add(1, std::memory_order_release);
}
// The render thread: a native map ready to sample (its CPU writes flushed).
static PicaTex* goopNativeServe(GoopNative* n) {
	const uint32_t w = n->written.load(std::memory_order_acquire);
	if (w != n->seen) {
		n->seen = w;
		pica_tex_written(n->tex);
	}
	n->lastUse.store(s_rFrames, std::memory_order_relaxed);
	return n->tex;
}

// The stage map's goop (mapview_3ds.cpp, on the render thread as it paints the bottom screen): the goop
// map's copy texture, where the copy lies in it (s = st[1] + st[0] u, t = st[3] + st[2] v across the map,
// v = 0 its first row), and the goop's surface texture (GX format, size) as this renderer holds them,
// both as the stage's draws left them, and the frame the map was last copied in. 0 while either is not
// there (not copied or not drawn yet).
extern "C" int GX3DS_MapGoopTex(const void* map, const void* surf, uint32_t sfmt, uint32_t sw, uint32_t sh,
                                void** surfTex, void** mapTex, float* st, uint32_t* copied, int* chan) {
	if (GoopNative* n = goopNativeByData(map)) {  // (#283: the map itself, as any texture: s = u, t = v)
		auto it = s_texCache.find(texKeyAt(static_cast<const uint8_t*>(surf), sfmt, sw, sh));
		if (it == s_texCache.end() || !it->second.tex) return 0;
		st[0] = 1, st[1] = 0, st[2] = 1, st[3] = 0;
		*mapTex = pica_tex_c3d(goopNativeServe(n)), *surfTex = pica_tex_c3d(it->second.tex);
		*copied = n->written.load(std::memory_order_relaxed), *chan = 0;
		it->second.usedFrame = s_rFrames;
		return *mapTex && *surfTex ? 1 : 0;
	}
	EfbCopy* c = findEfbCopy(map);
	if (!c || !c->tex) return 0;
	auto it = s_texCache.find(texKeyAt(static_cast<const uint8_t*>(surf), sfmt, sw, sh));
	if (it == s_texCache.end() || !it->second.tex) return 0;
	copyMap(c, st[0], st[1], st[2], st[3]);
	*mapTex = pica_tex_c3d(c->tex), *surfTex = pica_tex_c3d(it->second.tex), *copied = c->copiedFrame;
	*chan = pica_tex_map_chan(c->tex);  // (goop_pack: two maps of a size share a texture, a channel each)
	c->usedFrame = s_rFrames, it->second.usedFrame = s_rFrames;  // (kept while the map shows them)
	return *mapTex && *surfTex ? 1 : 0;
}

// A line about a copy destination, once per destination (a few of them).
static void logCopyOnce(const void* d, const char* what, unsigned tw, unsigned th) {
	static const void* s_said[16];
	int i = 0;
	while (i < 16 && s_said[i] && s_said[i] != d) i++;
	if (i == 16 || s_said[i]) return;
	s_said[i] = d;
	fprintf(stderr, "[copy] dest %p (a %ux%u copy texture): %s\n", d, tw, th, what);
}

// A copy with no texture at all: its destination zeroed once (draws read the memory there), so
// what they sample is nothing rather than whatever the heap held, as on Azahar, whose memory starts
// zeroed. The GX size of the copy's format, so nothing past the destination is touched.
static void lostCopy(const void* d, uint32_t cfmt, bool half, float rw, float rh, unsigned tw, unsigned th) {
	static const void* s_zeroed[16];
	int i = 0;
	while (i < 16 && s_zeroed[i] && s_zeroed[i] != d) i++;
	if (i == 16 || s_zeroed[i]) return;
	s_zeroed[i] = d;
	static const uint8_t kTexFmt[13] = {0, 1, 2, 3, 4, 5, 6, 1, 1, 1, 1, 3, 3};  // copy format -> GX texture format
	const uint32_t dw = uint32_t(half ? rw / 2 : rw), dh = uint32_t(half ? rh / 2 : rh);
	const uint32_t bytes = cfmt < 13 ? texLevelBytes(kTexFmt[cfmt], dw, dh) : 0;
	if (bytes) {
		memset(const_cast<void*>(d), 0, bytes);
		memoryWritten(d, bytes);
	}
	fprintf(stderr, "[copy] dest %p: no VRAM for a %ux%u copy texture, nor half that: lost, its %lu bytes zeroed once\n", d, tw,
	        th, (unsigned long)bytes);
}

static inline uint32_t pow2Side(uint32_t v, uint32_t most = kMaxTexSide) {
	uint32_t p = 8;
	while (p < v && p < most) p <<= 1;
	return p;
}

static bool movieHolds(const PicaTex* t);
static void evictTextures() {
	while (s_texBytes > kTexBudget) {
		auto victim = s_texCache.end();
		for (auto it = s_texCache.begin(); it != s_texCache.end(); ++it)
			if (it->second.usedFrame != s_rFrames && !movieHolds(it->second.tex) &&
			    (victim == s_texCache.end() || it->second.usedFrame < victim->second.usedFrame))
				victim = it;
		if (victim == s_texCache.end()) return;  // everything is in use this frame
		s_texBytes -= pica_tex_bytes(victim->second.tex);
		pica_tex_free(victim->second.tex);
		slotForget(victim->second);
		s_texCache.erase(victim);
		s_texEvicts++;
	}
}

// A new stage (s_stageFrame): the copies and cached textures not drawn (copies: nor copied) since
// render frame `from` freed (pica_tex_free: once no frame the GPU may still draw reads them).
static void stageSweep(uint32_t from, const char* when) {
	uint32_t nc = 0, kc = 0, nt = 0, kt = 0;
	for (size_t i = 0; i < s_efbCopies.size();) {
		const EfbCopy& e = s_efbCopies[i];
		if (e.usedFrame < from && e.copiedFrame < from) {
			kc += pica_tex_bytes(e.tex) >> 10;
			nc++;
			pica_tex_free(e.tex);
			s_efbMaskOk = false, s_efbCopies.erase(s_efbCopies.begin() + i);
		} else {
			i++;
		}
	}
	for (auto it = s_texCache.begin(); it != s_texCache.end();) {
		if (it->second.usedFrame < from && !movieHolds(it->second.tex)) {
			const uint32_t b = pica_tex_bytes(it->second.tex);
			s_texBytes -= b;
			kt += b >> 10;
			nt++;
			pica_tex_free(it->second.tex);
			slotForget(it->second);
			it = s_texCache.erase(it);
		} else {
			++it;
		}
	}
	pica_readback_stage_sweep();
	fprintf(stderr, "[gx] new stage, %s: %u copy textures (%u KB) and %u cached textures (%u KB) of the stages before freed, "
	        "%u and %u kept\n", when, nc, kc, nt, kt, unsigned(s_efbCopies.size()), unsigned(s_texCache.size()));
}

// GX I8 (8x4 tiles of 8-bit intensity) straight into a PICA I8 texture of pw x ph (nearest
// resample), one pass, no RGBA step: the PICA's tiles are 8x8 in Morton order with rows from the
// image's bottom (as pica_tex_upload stores them). GX samples I8 as (I, I, I, I).
static inline uint32_t morton8(uint32_t x, uint32_t y) {
	return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}

// Movie planes (THP's Y, U and V, I8, rewritten every frame), named by the decoder
// (thp_3ds.cpp) so their upload can differ: movie_upload 0 (stretch) resamples them, nearest, up
// to the next power of two (640x448 to 1024x512: 786 KB written a frame for 430 KB of planes);
// 1 (pad) copies them at their own size into that texture's corner, the draw scaling its
// coordinates to match (pica_tex_set_uv_scale): exact, and only the planes' bytes written; 2
// (half) resamples them down to the power of two below (512x256 and 256x128): the fewest bytes,
// rows and columns left out.
static std::atomic<const void*> s_moviePlanes[12];
static std::atomic<uint32_t> s_moviePlaneNext;
// 3 (direct): as pad for a plane's first frame; its texture is then handed to the decoder, whose
// pixel writer fills it in the GPU's own layout (decomp patch 0010, THP3DS_SetPicaOut), and the
// render side only flushes it and refreshes its VRAM copy (movieServe): no upload at all. Planes
// whose memory a draw reads on the CPU (thpRgbTexture: Delfino Plaza's gates) stay with pad.
static int s_movieUpload = 3;
extern "C" void GX3DS_SetMovieUpload(int mode) { s_movieUpload = mode >= 0 && mode <= 3 ? mode : 3; }
// movie_decode = half (lossy, with direct): the decoder makes each plane at half its size (a block's
// 4x4 lowest frequencies), about the size the movies are drawn at on the top screen; their textures
// are made at that size, from every other texel of the plane at its first frame.
static int s_movieHalf = 1;
extern "C" void GX3DS_SetMovieDecode(int half) { s_movieHalf = half != 0; }
// Each plane has two textures, drawn in turn: the decoder writes the one not being drawn, so it waits
// only for the render side to finish the last frame that drew that one, not the frame being recorded.
struct MovieDirect {
	const void* plane;  // the game's plane (null: a free slot)
	PicaTex* tex;       // its texture from the texture cache (null: only gx set)
	PicaTex* alt;       // the second texture, the registry's own
	uint8_t* data[2];
	uint32_t w, h, pw, ph;
	uint32_t gen, seen;  // frames the decoder wrote / the render side flushed
	uint32_t freeAt[2];  // the render side's frame count by which each texture's last draw is done
	uint8_t cur;         // the texture drawn (0: tex, 1: alt)
	bool gx;             // its memory is read on the CPU: the decoder writes the game's plane
};
static MovieDirect s_md[12];
struct MovieRetired {
	PicaTex* tex;
	uint32_t at;  // freed once the render side has done this many frames
};
static MovieRetired s_mdRetired[12];
extern "C" {  // libctru (3ds/synchronization.h; LightLock is newlib's _LOCK_T): sleeps while held, where a
              // spin would starve the decoder, which shares core 2 with the render thread
void LightLock_Lock(int32_t* lock);
void LightLock_Unlock(int32_t* lock);
}
static int32_t s_mdLock = 1;  // (what LightLock_Init stores: unlocked)

// #278, the arena census: how each texture's 3DS copy was made, by the GameCube data's address. The
// census sorts the archives' textures by it (from the pack only: their GameCube pixels could go).
enum : uint16_t {
	TP_PACK = 1,       // from the pack (pack_textures), never from the GameCube pixels
	TP_ETC = 2,        // decoded, then swapped for the ETC1 pack's copy
	TP_BYTES = 4,      // decoded from the GameCube pixels; why, in the bits below
	TP_GOOP = 8,       // drawn in a goop map pass
	TP_PAL = 16,       // a palette format (the pack holds none)
	TP_MOVIE = 32,     // a movie frame
	TP_WRITTEN = 64,   // rewritten lately (the write stamps, or uploaded in the last 60 frames)
	TP_MISS = 128,     // the pack could have held it but did not
	TP_CMPR3D = 256,   // CMPR drawn in 3D (left to the ETC1 pack)
	TP_OTHER = 512,    // any other reason (pack off, I8 direct, a level skipped, the font)
};
struct TexPathRec {
	uint32_t bytes;
	uint16_t flags;
};
static std::unordered_map<const void*, TexPathRec> s_texPath;
static int32_t s_texPathLock = 1;
static void texPathNote(const void* p, uint32_t bytes, uint16_t f) {
	LightLock_Lock(&s_texPathLock);
	TexPathRec& r = s_texPath[p];
	if (bytes > r.bytes) r.bytes = bytes;
	r.flags |= f;
	LightLock_Unlock(&s_texPathLock);
}
extern "C" void GX3DS_TexPathReset(void) {
	LightLock_Lock(&s_texPathLock);
	s_texPath.clear();
	LightLock_Unlock(&s_texPathLock);
}
extern "C" void GX3DS_TexPathEach(void (*cb)(const void* p, uint32_t bytes, uint32_t flags, void* ctx), void* ctx) {
	LightLock_Lock(&s_texPathLock);
	for (const auto& kv : s_texPath) cb(kv.first, kv.second.bytes, kv.second.flags, ctx);
	LightLock_Unlock(&s_texPathLock);
}

static MovieDirect* mdFind(const void* plane) {
	for (MovieDirect& m : s_md)
		if (m.plane == plane) return &m;
	return nullptr;
}
static MovieDirect* mdSlot(const void* plane) {
	if (MovieDirect* m = mdFind(plane)) return m;
	for (MovieDirect& m : s_md)
		if (!m.plane) return &(m = MovieDirect{plane});
	return nullptr;
}
struct MdLock {
	MdLock() { LightLock_Lock(&s_mdLock); }
	~MdLock() { LightLock_Unlock(&s_mdLock); }
};
extern "C" uint32_t GX3DS_FrameRecording(void);
static void movieRetire(PicaTex* t, uint32_t at) {  // (s_mdLock held)
	if (!t) return;
	for (MovieRetired& r : s_mdRetired)
		if (!r.tex) {
			r = {t, at};
			return;
		}
	for (MovieRetired& r : s_mdRetired) r.at = std::max(r.at, at);  // (full: kept until all can go)
}
// Render side, each frame: second textures whose last draw is done are freed.
static void movieFreeRetired() {
	MdLock l;
	for (MovieRetired& r : s_mdRetired)
		if (r.tex && int32_t(s_rFrames - r.at) >= 0) {
			s_texBytes -= pica_tex_bytes(r.tex);
			pica_tex_free(r.tex);
			r.tex = nullptr;
		}
}
// Render side: a plane's texture after a pad upload, for the decoder from its next frame; its second
// texture starts as a copy of it.
static void movieRegister(const void* plane, PicaTex* t, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph) {
	MdLock l;
	MovieDirect* m = mdSlot(plane);
	if (!m || m->gx) return;
	if (m->alt && (m->pw != pw || m->ph != ph)) movieRetire(m->alt, s_rFrames + 2), m->alt = nullptr;
	if (!m->alt) {
		m->alt = pica_tex_create_fmt(pw, ph, PICA_TF_I8);
		if (m->alt) s_texBytes += pica_tex_bytes(m->alt);
		m->freeAt[1] = 0;
	}
	if (!m->alt) {
		m->tex = nullptr;
		return;
	}
	float us = 0.f, ut = 0.f;
	pica_tex_uv_scale(t, &us, &ut);
	pica_tex_set_uv_scale(m->alt, us, ut);
	m->tex = t, m->w = w, m->h = h, m->pw = pw, m->ph = ph;
	m->data[0] = static_cast<uint8_t*>(pica_tex_data(t));
	m->data[1] = static_cast<uint8_t*>(pica_tex_data(m->alt));
	// Level 0 only: t may carry texture_reduce's smaller levels after it, which alt has no room for
	// (a warp gate's movie: 31% more, written past alt over the textures after it: #158).
	memcpy(m->data[1], m->data[0], pica_tex_bytes(m->alt));
	pica_tex_written(m->alt);
	m->gen = m->seen = 0;
	m->cur = 0;
}
// Render side: the texture to draw when the decoder fills t's plane itself (null otherwise); a frame
// it wrote since is flushed here.
static PicaTex* movieServe(const void* plane, PicaTex* t) {
	bool fresh;
	PicaTex* use;
	{
		MdLock l;
		MovieDirect* m = mdFind(plane);
		if (!m || m->gx || m->tex != t) return nullptr;
		fresh = m->gen != m->seen;
		m->seen = m->gen;
		use = m->cur ? m->alt : m->tex;
		m->freeAt[m->cur] = s_rFrames + 1;
	}
	if (fresh) pica_tex_written(use);
	return use;
}
static bool movieHolds(const PicaTex* t) {
	MdLock l;
	for (const MovieDirect& m : s_md)
		if (m.plane && m.tex == t) return true;
	return false;
}
static void movieWantGx(const void* plane) {
	MdLock l;
	if (MovieDirect* m = mdSlot(plane)) m->gx = true, m->tex = nullptr;
}
// Decoder side (thp_3ds.cpp): the three planes' textures, when all three are the decoder's to fill.
// Decoder side: the textures to write (those not being drawn), and in *freeAt the render side's frame
// count by which their last draw is done.
extern "C" int GX3DS_MovieDirect(void* const planes[3], void* data[3], uint32_t pw[3], uint32_t ph[3], int* half,
                                 uint32_t* freeAt) {
	if (s_movieUpload != 3) return 0;
	*half = s_movieHalf;
	MdLock l;
	uint32_t at = 0;
	for (int i = 0; i < 3; i++) {
		const MovieDirect* m = mdFind(planes[i]);
		if (!m || m->gx || !m->tex) return 0;
		const int w = m->cur ^ 1;
		data[i] = m->data[w], pw[i] = m->pw, ph[i] = m->ph;
		if (i == 0 || int32_t(m->freeAt[w] - at) > 0) at = m->freeAt[w];
	}
	*freeAt = at;
	return 1;
}
// Decoder side, the frame written: the row and column past the image repeat its last (bilinear
// filtering at the edge reads them), and the render side flushes it at its next draw.
extern "C" void GX3DS_MovieDirectWritten(void* const planes[3]) {
	MdLock l;
	for (int i = 0; i < 3; i++) {
		MovieDirect* m = mdFind(planes[i]);
		if (!m || !m->tex) continue;
		uint8_t* const d = m->data[m->cur ^ 1];
		auto at = [m, d](uint32_t x, uint32_t y) -> uint8_t& {  // image (x, y)
			const uint32_t ry = m->ph - 1 - y;
			return d[((ry >> 3) * (m->pw >> 3) + (x >> 3)) * 64 + morton8(x & 7, ry & 7)];
		};
		if (m->w < m->pw)
			for (uint32_t y = 0; y < m->h; y++) at(m->w, y) = at(m->w - 1, y);
		if (m->h < m->ph)
			for (uint32_t x = 0; x < std::min(m->w + 1, m->pw); x++) at(x, m->h) = at(std::min(x, m->w - 1), m->h - 1);
		m->cur ^= 1;
		m->gen++;
	}
}
// Decoder side: a frame written to the game's planes after all (no helper core): uploaded again.
extern "C" void GX3DS_MovieDirectDrop(void* const planes[3]) {
	MdLock l;
	for (int i = 0; i < 3; i++)
		if (MovieDirect* m = mdFind(planes[i])) m->tex = nullptr, m->cur = 0;
}
extern "C" void GX3DS_NoteMoviePlanes(const void* y, const void* u, const void* v) {
	for (const void* p : {y, u, v}) {
		bool known = false;
		for (auto& m : s_moviePlanes) known = known || m.load(std::memory_order_relaxed) == p;
		if (!known) s_moviePlanes[s_moviePlaneNext.fetch_add(1) % 12].store(p, std::memory_order_relaxed);
	}
}
extern "C" void GX3DS_ForgetMoviePlanes(void) {  // the player frees them: their memory may become anything
	for (auto& m : s_moviePlanes) m.store(nullptr, std::memory_order_relaxed);
	MdLock l;
	for (MovieDirect& m : s_md) {
		movieRetire(m.alt, GX3DS_FrameRecording() + 1);  // (drawn up to the frame being recorded)
		m = MovieDirect{};
	}
}
static bool moviePlane(const void* p) {
	for (auto& m : s_moviePlanes)
		if (m.load(std::memory_order_relaxed) == p) return true;
	return false;
}
static inline uint32_t pow2Below(uint32_t v) {
	uint32_t p = 8;
	while (p * 2 <= v && p < kMaxTexSide) p <<= 1;
	return p;
}

static void i8ToL8(const uint8_t* src, uint32_t w, uint32_t h, uint8_t* dst, uint32_t pw, uint32_t ph, bool pad,
                   int shift = 0);
static void uploadI8(const uint8_t* src, uint32_t w, uint32_t h, PicaTex* t, uint32_t pw, uint32_t ph, bool pad = false,
                     int shift = 0) {
	uint8_t* dst = static_cast<uint8_t*>(pica_tex_data(t));
	if (!dst) return;
	i8ToL8(src, w, h, dst, pw, ph, pad, shift);
	pica_tex_set_uv_scale(t, pad ? float(w >> shift) / pw : 0.f, pad ? float(h >> shift) / ph : 0.f);
	pica_tex_written(t);
}
// An I8 texture as PICA_TF_I8 (I in L8; the combiner reads its alpha from red) in the PICA's
// layout, resampled (nearest) to pw x ph.
// pad: the image at its own size from the corner where image row 0 is (as a full one's), with one
// more row and column repeating its last, which bilinear filtering at its edge reads; shift 1: at
// half its size, every other texel (movie_decode = half's first frame).
static void i8ToL8(const uint8_t* src, uint32_t w, uint32_t h, uint8_t* dst, uint32_t pw, uint32_t ph, bool pad,
                   int shift) {
	const uint32_t tileCols = (w + 7) / 8;
	const uint32_t iw = pad ? w >> shift : w, ih = pad ? h >> shift : h;  // the image's size in the texture
	const uint32_t cw = pad ? std::min(pw, iw + 1) : pw, ch = pad ? std::min(ph, ih + 1) : ph;  // columns, rows written
	static std::vector<uint32_t> colSrc, colDst;  // per output column: source offset within a tile row, destination
	colSrc.resize(cw);
	colDst.resize(cw);
	for (uint32_t x = 0; x < cw; x++) {
		const uint32_t sx = pad ? std::min(x, iw - 1) << shift : x * w / pw;
		colSrc[x] = (sx >> 3) * 32 + (sx & 7);
		colDst[x] = (x >> 3) * 64;
	}
	for (uint32_t ry = ph - ch; ry < ph; ry++) {
		const uint32_t iy = ph - 1 - ry;  // stored row ry holds image row ph - 1 - ry
		const uint32_t sy = pad ? std::min(iy, ih - 1) << shift : iy * h / ph;
		const uint8_t* srow = src + size_t(sy >> 2) * tileCols * 32 + (sy & 3) * 8;
		uint8_t* drow = dst + size_t(ry >> 3) * (pw >> 3) * 64;
		const uint32_t my = ry & 7;
		for (uint32_t x = 0; x < cw; x++) drow[colDst[x] + morton8(x & 7, my)] = srow[colSrc[x]];
	}
}

// The smallest PICA texel format that holds decoded RGBA8 texels as they are (I8 when grey with
// alpha the same, L8 and LA8 when grey, 565 when opaque, 5551 when alpha is only 0 or 255), or
// with no loss beyond the GX data's own precision (RGBA4 for RGB5A3 data with translucent texels, whose colour is 4 bits there).
// RGBA8 when nothing smaller fits.
// The smallest PICA format that holds every texel of the RGBA8 decode exactly: the GPU widens 4-,
// 5- and 6-bit channels by repeating their bits (as GX does), so a texel fits a narrower format when
// each channel is such a widened value (RGB565 and RGB5A3 decodes fit 16 bits; CMPR's blends and
// RGBA8 mostly do not). Opaque ones that fit no 16-bit format take RGB8 (24 bits). With
// texture_16bit (s_tex16) on, as the port drew them before: colour in 16 bits whatever it holds
// (RGB565 opaque, RGBA5551 with alpha 0 or 255, RGBA4 for RGB5A3 and its palettes), with banding;
// with cmpr (the default) only CMPR textures so: their blended colours (a third and two thirds of
// the way between each block's two RGB565 ones) are off by at most 4 of 255, and exact they took
// 2.4 MB more in Delfino Plaza (Azahar), 7.8 -> 5.4 MB of linear memory free.
static int smallTexFormat(const uint8_t* px, size_t n, uint32_t fmt, uint32_t tlutFmt) {
	const bool in16 = s_tex16 == 2 || (s_tex16 == 1 && fmt == 14);
	bool grey = true, opaque = true, alpha1 = true, fit565 = !in16, fit5551 = !in16, fit4 = !in16, intensity = true, grey4 = true;
	auto w5 = [](uint8_t v) { return uint8_t((v & 0xF8) | v >> 5) == v; };
	for (size_t i = 0; i < n; i++, px += 4) {
		const uint8_t r = px[0], g = px[1], b = px[2], a = px[3];
		if (a != 255) {
			opaque = false;
			if (a != 0) alpha1 = false;
		}
		if (r != g || g != b) grey = false;
		if (a != r) intensity = false;
		if (grey4 && (r % 17 || a % 17)) grey4 = false;
		if (fit5551 || fit565) {
			const bool rb = w5(r) && w5(b);
			fit565 = fit565 && rb && uint8_t((g & 0xFC) | g >> 6) == g;
			fit5551 = fit5551 && rb && w5(g);
		}
		fit4 = fit4 && r % 17 == 0 && g % 17 == 0 && b % 17 == 0 && a % 17 == 0;
		if (!grey && !opaque && !alpha1 && !fit4) break;
	}
	// Grey in 4-bit steps (as GX's I4 and IA4 decode): L4 when opaque, intensity (alpha the same as
	// grey: I4) as L4 with alpha read from red (pica_draw.c's set_stage), with its own alpha LA4.
	// L4 (and I4 with it) only with texture_4bit on: their VRAM copies are L8 (pica_draw.c's
	// vram_try: a New 3DS's GPU breaks down reading L4 from VRAM), FCRAM keeps 4 bits. Otherwise L8
	// and I8 (alpha from red), LA8.
	if (grey && grey4 && s_tex4 && (opaque || intensity)) return opaque ? PICA_TF_L4 : PICA_TF_I4;
	if (grey && intensity && !opaque) return PICA_TF_I8;
	if (grey && grey4 && !opaque) return PICA_TF_LA4;
	if (grey) return opaque ? PICA_TF_L8 : PICA_TF_LA8;
	if (in16) {
		if (opaque) return PICA_TF_RGB565;
		if (alpha1) return PICA_TF_RGBA5551;
		const bool ci = fmt == 8 || fmt == 9 || fmt == 10;
		if (fmt == 5 || (ci && tlutFmt == 2)) return PICA_TF_RGBA4;
		return PICA_TF_RGBA8;
	}
	if (opaque) return fit565 ? PICA_TF_RGB565 : fit5551 ? PICA_TF_RGBA5551 : fit4 ? PICA_TF_RGBA4 : PICA_TF_RGB8;
	if (alpha1 && fit5551) return PICA_TF_RGBA5551;
	if (fit4) return PICA_TF_RGBA4;
	if (s_rgb5a3Rgba4 && (fmt == 5 || ((fmt == 8 || fmt == 9 || fmt == 10) && tlutFmt == 2))) return PICA_TF_RGBA4;  // (texture_rgb5a3)
	return PICA_TF_RGBA8;
}

// [perf]: the textures drawn in the window that are not in VRAM, by texel format and mip levels,
// and the ones drawn most (draws a frame, with their size): which ones a VRAM copy would help.
// Render thread (perfFrameEnd).
static void texInventory(double frames) {
	static const char* const kFmt[] = {"RGBA8", "RGB565", "RGBA5551", "RGBA4", "LA8", "L8", "ETC1", "ETC1A4", "RGB8", "LA4", "L4", "I8", "I4"};
	const int kFmts = int(sizeof kFmt / sizeof kFmt[0]);  // (PICA_TF_*: the ETC1 two overran a table of six, crash dump 48)
	struct Row {
		uint32_t w, h, kb, gxFmt;
		int fmt, levels, where;
		double draws;
	};
	std::vector<Row> rows;
	double kb[13][2] = {}, n[13][2] = {}, kept = 0, keptKB = 0, read = 0;
	static_assert(sizeof kb / sizeof kb[0] == sizeof kFmt / sizeof kFmt[0], "a row per PICA_TF_* format");
	for (auto& kv : s_texCache) {
		TexEntry& e = kv.second;
		const uint32_t d = e.draws - e.draws0;
		e.draws0 = e.draws;
		if (!e.tex || !d) continue;
		const int where = pica_tex_where(e.tex);
		if (where == 1) continue;
		const int f = pica_tex_format(e.tex);
		if (f < 0 || f >= kFmts) continue;
		const uint32_t k = pica_tex_bytes(e.tex) >> 10;
		if (where == 2) {
			kept++;
			keptKB += k;
		}
		kb[f][e.levels > 1] += k;
		n[f][e.levels > 1]++;
		read += d / frames * k;
		rows.push_back(Row{kv.first.w, kv.first.h, k, kv.first.fmt, f, e.levels, where, d / frames});
	}
	char line[600];
	int at = 0;
	for (int f = 0; f < kFmts; f++)
		for (int m = 0; m < 2; m++)
			if (n[f][m])
				at += snprintf(line + at, sizeof line - at, "%s %s%s %.0f (%.0f KB)", at ? "," : "", kFmt[f],
				               m ? " mipmapped" : "", n[f][m], kb[f][m]);
	fprintf(stderr, "[perf]   textures drawn from outside VRAM:%s | %.0f of them (%.0f KB) kept out (rewritten often) | "
	        "draws x size %.0f KB a frame\n", at ? line : " none", kept, keptKB, read);
	std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.draws * a.kb > b.draws * b.kb; });
	at = 0;
	for (size_t i = 0; i < rows.size() && i < 14; i++)
		at += snprintf(line + at, sizeof line - at, "%s %ux%u GX%u->%s%s %u KB %.1f/frame%s", i ? " |" : "", unsigned(rows[i].w),
		               unsigned(rows[i].h), unsigned(rows[i].gxFmt), kFmt[rows[i].fmt],
		               rows[i].levels > 1 ? " mip" : "", unsigned(rows[i].kb), rows[i].draws, rows[i].where == 2 ? " kept" : "");
	if (at) fprintf(stderr, "[perf]   outside VRAM, most drawn (draws a frame x size):%s\n", line);
}

// #278, for the arena strip: a texture's pack key, and whether the pack holds what its draws would ask
// for, as far as can be told before a draw (as a model's texture: CMPR as ETC1 at its power-of-2 size
// without the game's levels, else the final form at that size). Only once the pack is open: false
// before (nothing stripped then).
extern "C" uint64_t GX3DS_TexHash(const void* p, uint32_t fmt, uint32_t w, uint32_t h, uint32_t mips) {
	const uint8_t* b = static_cast<const uint8_t*>(p);
	const uint32_t l0 = texLevelBytes(fmt, w, h);
	const uint64_t dh = hashBytes(b, l0);
	if (mips <= 1 || !packAmbiguous(dh)) return dh;
	uint32_t lb = 0;
	for (uint32_t l = 1; l < mips; l++) lb += texLevelBytes(fmt, w >> l, h >> l);
	return texprepLevelsKey(dh, hashBytes(b + l0, lb));
}
// An indirect texture's disc bytes in the pack (TEXPREP_RAW), or null.
static const TexprepPackEntry* packRawEntry(uint64_t hash, uint32_t w, uint32_t h, uint32_t fmt) {
	if (!s_etcPackTried) etcPackOpen();
	if (!s_etcPack) return nullptr;
	const TexprepPackEntry k{hash, uint16_t(w), uint16_t(h), uint8_t(TEXPREP_RAW), 0, 0, 0, 0};
	auto it = std::lower_bound(s_etcPackIndex.begin(), s_etcPackIndex.end(), k, texprepEntryLess);
	return it != s_etcPackIndex.end() && !texprepEntryLess(k, *it) && it->quality == fmt && it->bytes == texLevelBytes(fmt, w, h) ? &*it : nullptr;
}
// #283: a stripped texture's disc bytes (TEXPREP_RAW), for the goop's CPU frame (texprepGoopCpu's
// textures): a malloc'd copy, *bytes its size; null for pixels not a stub or a pack without them.
// Read through a handle of its own: the game thread's, not the renderer's (packRead's seek and read
// on the shared one are not locked against each other).
extern "C" uint8_t* GX3DS_StubRawCopy(const void* pixels, uint32_t* bytes) {
	const TexStub* stub = texStub(static_cast<const uint8_t*>(pixels));
	if (!stub) return nullptr;
	if (!s_etcPackTried) etcPackOpen();
	const TexprepPackEntry* pe = packRawEntry(stub->hash, stub->w, stub->h, stub->fmt);
	if (!pe) return nullptr;
	static FILE* s_f;
	if (!s_f && !(s_f = fopen(kEtcDir "/" TEXPREP_PACK_NAME, "rb"))) return nullptr;
	uint8_t* b = static_cast<uint8_t*>(malloc(pe->bytes));
	if (!b || fseek(s_f, long(pe->offset), SEEK_SET) != 0 || fread(b, 1, pe->bytes, s_f) != pe->bytes) {
		free(b);
		return nullptr;
	}
	if (bytes) *bytes = pe->bytes;
	return b;
}
// For the strip: whether an indirect texture's disc bytes are in the pack (as GX3DS_PackServes, pack_textures = on only).
extern "C" int GX3DS_PackHasRaw(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h) {
	if (!s_etcPackTried || !s_etcPack || s_plainMode != 1 || !s_plainSettings || s_texReduce != 3) return 0;
	return packRawEntry(hash, w, h, fmt) != nullptr;
}
extern "C" int GX3DS_PackServes(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h, uint32_t mips) {
	// (pack_textures = on only: in check mode the renderer makes every texture from the archive's bytes)
	if (!s_etcPackTried || !s_etcPack || s_plainMode != 1 || !s_plainSettings || s_texReduce != 3) return 0;
	const uint16_t pw = uint16_t(pow2Side(w)), ph = uint16_t(pow2Side(h));
	const TexprepPackEntry key{hash, 0, 0, 0, 0, 0, 0, 0};
	for (auto it = std::lower_bound(s_etcPackIndex.begin(), s_etcPackIndex.end(), key, texprepEntryLess);
	     it != s_etcPackIndex.end() && it->hash == hash; ++it) {
		if (it->pw != pw || it->ph != ph) continue;
		if (fmt == 14 ? (mips <= 1 && s_etc1On && s_etcDirect && it->alpha <= 1 && it->quality >= s_etcFloor) : it->alpha == TEXPREP_PLAIN)
			return 1 + int(it - s_etcPackIndex.begin());  // its slot (#291)
	}
	return 0;
}
// pack_textures = check: the pack's entry against the upload just made, byte for byte.
static void plainCheck(const PlainWant& plain, const TexEntry& e, uint32_t w, uint32_t h, uint32_t fmt, bool persp3d, uint64_t dh) {
		const TexprepPackEntry* pe = nullptr;
		uint8_t* blob = plainLoad(plain, &pe);
		if (!blob) {
			s_plainMissing++;
		} else {
			TexprepPlainHead hd;
			memcpy(&hd, blob, sizeof hd);
			bool same = (pe->quality & 0xFF) == pica_tex_format(e.tex) && hd.avg == e.avg && hd.minA == e.minA;
			const uint8_t* q = blob + sizeof hd;
			uint32_t at = 0, n = 0;
			for (int l = 0; l < plain.levels && same; l++) {
				const void* d = pica_tex_level_data(e.tex, l, &n);
				if (!d || q + n > blob + pe->bytes || memcmp(d, q, n) != 0) {
					same = false;
					for (uint32_t i = 0; d && i < n && q + i < blob + pe->bytes; i++)
						if (static_cast<const uint8_t*>(d)[i] != q[i]) {
							at = i;
							break;
						}
				}
				q += n;
			}
			if (same) {
				s_plainSame++;
			} else if (s_plainDiffer++ < 40) {
				fprintf(stderr, "[pack] %ux%u GX%u %s texture %016llx differs from the pack's: format %d/%d, avg %08lx/%08lx, levels %d, first byte %lu\n",
				        unsigned(w), unsigned(h), unsigned(fmt), persp3d ? "3D" : "2D", (unsigned long long)dh, pica_tex_format(e.tex),
				        int(pe->quality & 0xFF), (unsigned long)e.avg, (unsigned long)hd.avg, int(plain.levels), (unsigned long)at);
			}
			free(blob);
		}
}
// The PICA texture for GX texture map `map`, or null (no data, out of memory). *copy is set
// when the map is an EFB copy.
static PicaTex* textureForMap(int map, const EfbCopy** copy) {
	s_mapEntry[map & 7] = nullptr;
	const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map)], tlutReg = rs.bp[bpTexReg(BP_TX_TLUT, map)];
	uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1;
	const uint32_t fmt = (img0 >> 20) & 15;
	const uint8_t* ptr = rs.texImage[map];
	if (!ptr) return nullptr;
	*copy = nullptr;
	// #291: a stripped texture with a slot, other than I8, is neither a goop map nor a copy's
	// destination (those are the port's own buffers and markers): straight to its entry, below. A goop
	// map (I8) the pack holds has a stub and a slot too, its disc state (Pianta Village's, all goop):
	// the layer's own buffer is still what it draws.
	const TexStub* const stub = texStub(ptr);  // (#278: its pixels stripped, the pack's copy by its hash)
	const uint32_t slot = stubSlot(stub);
	const bool direct = slot && fmt != 1;
	GoopNative* gn = direct ? nullptr : goopNativeFor(ptr);
	// (only a texture that is that map: I8 of its size; another one at an address a map had is not it)
	if (gn && (fmt != 1 || w != gn->w || h != gn->h)) gn = nullptr;
	if (GoopNative* n = gn) {  // #283: the map's own buffer, unless this frame's copy is newer
		EfbCopy* c = findEfbCopy(ptr);
		if (!c || c->copiedFrame != s_rFrames) return goopNativeServe(n);
		c->usedFrame = s_rFrames;
		s_copyTexDraws++;
		*copy = c;
		return c->tex;
	}
	const bool copyDest = !direct && texCopyDest(ptr);
	if (EfbCopy* c = direct ? nullptr : findEfbCopy(ptr)) {
		// The CPU rewrote the destination since the copy (a new stage loaded its own data there,
		// as the goop map of the next level): the memory, not the old snapshot. Write stamps are
		// per 4 KiB page (sms-pc-port's gx_fifo.cpp), so only pages the texture covers whole count
		// (all of its pages when it covers none): its first and last pages hold other heap data
		// too, whose cache flushes dropped the snapshot for memory the GPU never wrote (a 256x256
		// copy in Bianco Hills, every frame: its draws read the destination's zeroed memory).
		const uint32_t fmt0 = (img0 >> 20) & 15;
		const uintptr_t a = uintptr_t(ptr), e = a + texLevelBytes(fmt0, w, h);
		const uintptr_t ia = (a + kStampPage - 1) & ~uintptr_t(kStampPage - 1), ie = e & ~uintptr_t(kStampPage - 1);
		const bool stamped = trustWriteStamps() && unwrittenSince(ptr, 0, 0) && !unwrittenSince(ptr, e - a, c->clock);
		const bool inner = stamped && (ie <= ia || !unwrittenSince(reinterpret_cast<const void*>(ia), ie - ia, c->clock));
		if (stamped && !inner && s_verbose) {  // once per destination
			static const void* s_said[8];
			int i = 0;
			while (i < 8 && s_said[i] && s_said[i] != ptr) i++;
			if (i < 8 && !s_said[i]) {
				s_said[i] = ptr;
				fprintf(stderr, "[copy] dest %p: CPU writes to its edge pages only (other data): copy kept\n", ptr);
			}
		}
		if (inner && !copyDest) {  // (a copy-only destination's memory is never the texture)
			if (s_tracing)
				fprintf(tf(), "[trace]   copy to %p (fmt %u) dropped: its memory was written after the copy (copy clock %lu, now %lu)\n",
				        ptr, unsigned(c->fmt), (unsigned long)c->clock, (unsigned long)writeClock());
			pica_tex_free(c->tex);
			s_efbMaskOk = false, s_efbCopies.erase(s_efbCopies.begin() + (c - s_efbCopies.data()));
			s_rsGen++;
		} else {
			c->usedFrame = s_rFrames;
			s_copyTexDraws++;
			*copy = c;
			return c->tex;
		}
	}
	if (copyDest) {  // not copied yet: all zero, as the cleared memory it stands for (no texture draws white)
		static PicaTex* s_zero;
		if (!s_zero && (s_zero = pica_tex_create(8, 8))) {
			static const uint8_t z[8 * 8 * 4] = {};
			pica_tex_upload(s_zero, z);
		}
		return s_zero;
	}
	// Mip levels: a mipmapped texture (min filter with mipmaps, max LOD of 1 or more) up to the
	// PICA's 8x8, the levels the GPU may pick, as the GameCube draws it (s_mips 2, settings.txt
	// mipmaps = all). Without them a tiled texture seen far off at level 0 thrashes the GPU's texture
	// cache (Delfino Plaza's wave.bti, 128x256 I4 with 5 levels: ~11 ms of GPU a frame with the sea
	// in view) and shimmers, and some levels are not averages of level 0 (the file select sea's
	// sparkle, 256x256 I4: level 0 two-thirds 0, the smaller levels about 100 everywhere, so without
	// them its plane draws white to the horizon; translateSeaWrap). Once mip textures were RGBA8 and
	// only the small ones fitted (s_mips 1: 3 levels or more, at most 256x256); now in the smallest
	// format that holds them, all of them cost Delfino Plaza, Bianco Hills, Noki Bay and
	// Gelato Beach at most 4 KB of linear memory and no frame time in Azahar. Level 0 blank (the sea's
	// distant waves in sea.bmd, seen only through the smaller levels): always with its levels.
	const uint32_t mode0 = rs.bp[bpTexReg(BP_TX_MODE0, map)], mode1 = rs.bp[bpTexReg(BP_TX_MODE1, map)];
	int mipLevels = 1;
	if (((mode0 >> 5) & 3) != 0 && fmt != 1 && fmt <= 6 && (w & (w - 1)) == 0 && (h & (h - 1)) == 0) {
		const int maxLod = int(((mode1 >> 8) & 0xFF) >> 4);
		while (mipLevels <= maxLod && (w >> mipLevels) >= 8 && (h >> mipLevels) >= 8) mipLevels++;
	}
	const bool ci = fmt == 8 || fmt == 9 || fmt == 10;
	const TexKey key = texKeyAt(ptr, fmt, w, h, ci ? (tlutReg & 0x3FF) : 0, ci ? ((tlutReg >> 10) & 3) : 0);
	const uint8_t* tlut = ci ? rs.tlutMem + ((tlutReg & 0x3FF) << 9) : nullptr;
	uint32_t tlutBytes = fmt == 8 ? 32 : fmt == 9 ? 512 : 0x8000;
	if (tlut && ((tlutReg & 0x3FF) << 9) + tlutBytes > TMEM_TLUT_SIZE) tlutBytes = TMEM_TLUT_SIZE - ((tlutReg & 0x3FF) << 9);

	TexEntry* ep;
	if (slot) {
		SlotRef& sr = s_slots[slot];
		if (!sr.e || !(sr.key == key)) sr = SlotRef{&s_texCache[key], key}, sr.e->slot = slot;
		ep = sr.e;
	} else {
		ep = &s_texCache[key];  // (the rest: textures the game makes, a few binds a frame)
	}
	TexEntry& e = *ep;
	e.usedFrame = s_rFrames;
	e.draws++;
	s_mapEntry[map & 7] = &e;
	if (e.tex && s_movieUpload == 3 && fmt == 1 && moviePlane(ptr))
		if (PicaTex* mt = movieServe(ptr, e.tex)) return mt;
	if (!e.tex) {
		e.nearFrame[0] = e.nearFrame[1] = s_rFrames;  // full size until its draws have been seen
		if (e.reducible) s_reduceFresh++;
	}
	// Down a step at once when a draw showed it closer than its step allows; up one when every draw
	// has shown it far enough for the next for kReduceWait frames (and as long since its last upload).
	int wantLevel = 0;
	if (s_texReduce == 3 && e.reducible) {
		int lv = e.reduce;
		if (!reduceActive()) lv = 0;  // (a texture kept from a stage where it acted)
		else while (lv > 0 && s_rFrames - e.closeFrame[lv - 1] <= kDensEvery) lv--;
		// (Straight to the smallest its draws allow: each step is a VRAM copy.)
		if (s_reduceOn && lv == e.reduce && s_rFrames - e.uploadFrame > kReduceWait && s_rFrames - s_reduceOnFrame > kReduceWait)
			while (lv < e.maxReduce && s_rFrames - e.nearFrame[lv] > kReduceWait) lv++;
		if (e.tex && lv != e.reduce) {
			if (s_reduceFrame != s_rFrames) s_reduceFrame = s_rFrames, s_reduceSmaller = s_reduceLarger = 0;
			uint32_t& used = lv > e.reduce ? s_reduceSmaller : s_reduceLarger;
			if (used < (lv > e.reduce ? kReduceSmallerPerFrame : kReduceLargerPerFrame)) used++;
			else lv = e.reduce;  // its turn comes later
		}
		wantLevel = lv;
		if (e.tex && lv != e.reduce) {
			(lv > e.reduce ? s_reduceToSmaller : s_reduceToLarger)++;
			pica_tex_set_vram_skip(e.tex, lv);
			e.reduce = uint8_t(lv);
		}
	}
	// One kept at half size as a 2D picture and now drawn in a map pass: made again at full size (below).
	const bool reduceChange = e.tex && e.half && s_mapOn;
	if (e.tex && e.checkedFrame == s_rFrames && !reduceChange) return e.tex;
	const uint32_t bytes = texLevelBytes(fmt, w, h);
	if (stub && e.tex && e.dataHash == stub->hash && !reduceChange) {
		e.checkedFrame = s_rFrames;
		return e.tex;
	}
	// As sms-pc-port's cache: when no write stamp (GXPC_InvalidateRange below) touched the data
	// since it was last hashed, trust it, but still hash every kRecheckFrames frames for writes
	// nothing reported. TLUTs live in TMEM, rewritten by register loads: always hashed (small).
	const uint64_t th = tlut ? hashBytes(tlut, tlutBytes) : 0;
	if (tlut) s_tlutHashed += tlutBytes;
	e.checkedFrame = s_rFrames;
	const bool stamps = trustWriteStamps();
	if (e.tex && !e.settle && th == e.tlutHash && stamps && s_rFrames - e.hashedFrame < kRecheckFrames &&
	    unwrittenSince(ptr, bytes, e.hashedClock) && !reduceChange)
		return e.tex;
	// Data the write stamps say the game rewrote (streamed textures, such as THP movie frames every
	// frame) is uploaded without hashing it first: it has almost always changed. Memory outside the
	// stamped range (unwrittenSince(p, 0, 0) false) is always hashed, and so is data not uploaded in
	// the last 60 frames (a one-off rewrite, such as a stage's archive loaded again: its hash tells
	// settle's next check whether the data has changed since).
	const bool rewritten = !stub && e.tex && stamps && th == e.tlutHash && unwrittenSince(ptr, 0, 0) &&
	                       !unwrittenSince(ptr, bytes, e.hashedClock) && s_rFrames - e.uploadFrame < 60;
	// #249: hashed only because its periodic recheck came due (the write stamps said unchanged)
	const bool recheckOnly = !stub && e.tex && !e.settle && stamps && th == e.tlutHash && unwrittenSince(ptr, 0, 0) &&
	                         unwrittenSince(ptr, bytes, e.hashedClock) && !reduceChange;
	e.hashedClock = writeClock();
	e.hashedFrame = s_rFrames;
	const uint64_t dh = stub ? stub->hash : rewritten ? 0 : hashBytes(ptr, bytes);
	if (stub) s_stubDraws++;
	if (!rewritten && !stub) {
		s_texHashed += bytes;
		if (!unwrittenSince(ptr, 0, 0)) {
			s_texHashedOut += bytes;
			if (uintptr_t(ptr) < s_texOutLo) s_texOutLo = uintptr_t(ptr);
			if (uintptr_t(ptr) + bytes > s_texOutHi) s_texOutHi = uintptr_t(ptr) + bytes;
		}
	}
	if (!rewritten && e.tex && dh == e.dataHash && th == e.tlutHash && !reduceChange) {
		e.settle = false;
		return e.tex;
	}
	if (recheckOnly && dh != e.dataHash && s_texRecheckCaught++ < 20)  // #249: a write the stamps missed
		fprintf(stderr, "[recheck] texture at %p (%ux%u, format %u, %lu bytes) changed with no write stamp, frame %lu\n",
		        ptr, unsigned(w), unsigned(h), unsigned(fmt), (unsigned long)bytes, (unsigned long)s_rFrames);
	e.settle = e.tex != nullptr;

	uint32_t pw = pow2Side(w), ph = pow2Side(h);
	const int movie = fmt == 1 && moviePlane(ptr) ? s_movieUpload : -1;  // (movie_upload)
	if (movie == 2) pw = pow2Below(w), ph = pow2Below(h);
	const int movieShift = movie == 3 && s_movieHalf ? 1 : 0;  // (movie_decode = half)
	if (movieShift) pw = pow2Side(w >> 1), ph = pow2Side(h >> 1);
	// (hud_textures) Not data rewritten lately nor larger than 256 a side: the movies' frames (THP,
	// three planes rewritten every frame, the largest 640 wide) were box-filtered on every upload,
	// and the intro movie ran at 80 ms a frame instead of 34. Nor a goop map drawn back in its map
	// pass (2D too, without levels): halved, each 2x2 of its texels came back from the copy as their
	// average, and the goop's edges went blocky and ragged (Noki Bay: 3716 of the 256x128 map's
	// texels changed at its first readback, a few hundred more at each one after).
	const bool picture2d = (rs.xfReg[XFR_PROJ + 6] & 1) && mipLevels == 1 && w <= 256 && h <= 256 &&
	                       !(e.tex && s_rFrames - e.uploadFrame < 60) && !fontSheet(ptr) && !s_mapOn;
	// I8: decoded straight into an I8 texture (I, alpha read from red); a 2D picture to halve is
	// decoded as the rest, for the box filter.
	const bool persp3d = !(rs.xfReg[XFR_PROJ + 6] & 1);
	const bool recentUpload = !stub && e.tex && s_rFrames - e.uploadFrame < 60;  // (rewritten often: a streamed texture's frames)
	const bool bigFlat = persp3d && mipLevels == 1 && w >= 64 && h >= 64 && !fontSheet(ptr);
	// Halvings of a large one without levels: as many as wanted while it stays 8 texels a side or more.
	int shrink = bigFlat && s_texReduce == 2 ? !recentUpload : 0;
	while (shrink > 0 && ((pow2Side(w) >> shrink) < 8 || (pow2Side(h) >> shrink) < 8)) shrink--;
	const bool half3d = shrink > 0;
	const bool i8Direct = fmt == 1 && (movie >= 0 || (!(picture2d && s_hudHalf) && !half3d && !(s_texReduce == 3 && bigFlat)));
	int levels = 1, top = 0;
	if (mipLevels > 1) {
		bool blank = stub ? (stub->levels & kStubBlank) != 0 : true;  // (a stripped one's: as its stub says)
		for (uint32_t i = 0; !stub && i < bytes && blank; i++) blank = ptr[i] == 0;
		if (blank || s_mips == 2 || (s_mips == 1 && mipLevels >= 3 && w * h <= 256u * 256u)) levels = mipLevels;
		// Level 0 blank (the sea's distant waves): its levels are what shows, kept whole.
		if (levels > 1 && !blank) top = s_texReduce == 1 || s_texReduce == 2 ? 1 : 0;
		top = std::min(top, levels - 1);
		e.reducible = levels > 1 && !blank;
		e.maxReduce = uint8_t(std::min(2, levels - 1));
	} else {
		e.reducible = bigFlat;
		int mr = 0;
		while (mr < 2 && (pow2Side(w) >> (mr + 1)) >= 8 && (pow2Side(h) >> (mr + 1)) >= 8) mr++;
		e.maxReduce = uint8_t(mr);
	}
	e.gw = w, e.gh = h;
	// texture_reduce = auto: a large one without levels gets e.maxReduce of them (2x2 averages, made
	// here once), drawn whole with level 0 alone, the rest for its smaller VRAM copies.
	// #137: a 2D picture larger than 256 a side (the title's logo) that the pack holds at the size it
	// is drawn at on the 400x240 top screen: that picture in the corner of a power-of-two texture,
	// its coordinates scaled to it, one texel to a pixel. The game's own would be stretched to a
	// power of 2 (nearest) and shrunk again on the screen, roughly. Only at the render size it was
	// made for.
	if (!rewritten && !persp3d && mipLevels == 1 && fmt != 14 && (w > 256 || h > 256) && movie < 0 && !tlut) {
		float kx, ky;
		pica_render_scale(&kx, &ky);
		uint32_t sw = 0, sh = 0;
		uint8_t* pic = fabsf(kx - 400.f / 640.f) < 0.01f && fabsf(ky - 240.f / 448.f) < 0.01f ? pictureLoad(dh, &sw, &sh) : nullptr;
		if (pic) {
			const uint32_t tw = pow2Side(sw), th2 = pow2Side(sh);
			std::vector<uint8_t> buf(size_t(tw) * th2 * 4);
			for (uint32_t y = 0; y < th2; y++)  // the picture, its last row and column repeated round it (bilinear edges)
				for (uint32_t x = 0; x < tw; x++)
					memcpy(&buf[(size_t(y) * tw + x) * 4], pic + (size_t(std::min(y, sh - 1)) * sw + std::min(x, sw - 1)) * 4, 4);
			free(pic);
			if (e.tex) {
				s_texBytes -= pica_tex_bytes(e.tex);
				pica_tex_free(e.tex);
			}
			e.tex = pica_tex_create_fmt(tw, th2, PICA_TF_RGBA8);
			e.hasAvg = false;
			if (!e.tex) {
				slotForget(e), s_texCache.erase(key);
				return nullptr;
			}
			pica_tex_upload(e.tex, buf.data());
			pica_tex_set_uv_scale(e.tex, float(sw) / tw, float(sh) / th2);
			e.levels = 1, e.half = false, e.top = 0, e.extra = 0, e.movie = -1, e.reduce = 0, e.reducible = false;
			e.dataHash = dh, e.tlutHash = th, e.uploadFrame = s_rFrames, e.serial = ++s_texSerial;
			s_texBytes += pica_tex_bytes(e.tex);
			s_texUploads++;
			s_pictures++;
			texPathNote(ptr, bytes, TP_PACK);
			fprintf(stderr, "[gx3ds] a %ux%u 2D picture drawn from the pack at its drawn size, %ux%u (#137)\n", w, h, sw, sh);
			evictTextures();
			return e.tex;
		}
	}
	const int extra = s_texReduce == 3 && bigFlat ? e.maxReduce : 0;
	// The pack's name for it: level 0's hash, or for a texture on the pack's ambiguous list drawn with
	// its levels, that and its levels' hash (texprepLevelsKey). A stub carries its key already.
	uint64_t packKey = dh;
	if (!stub && levels > 1 && packAmbiguous(dh)) {
		uint32_t lb = 0;
		for (int l = 1; l < levels; l++) lb += texLevelBytes(fmt, w >> l, h >> l);
		packKey = texprepLevelsKey(dh, hashBytes(ptr + bytes, lb));
	}
	// pack_textures: what the pack would hold for this texture (texconvMake's path, step for step).
	PlainWant plain{};
	const bool plainCan = s_plainMode && s_plainSettings && !rewritten && movie < 0 && !tlut && top == 0 && (!s_mapOn || stub) &&
	                      !recentUpload && !(fmt == 14 && persp3d) && !(picture2d && fontSheet(ptr) && !stub) && s_texReduce == 3;
	if (plainCan) {
		// A stripped picture kept at full size (a font's sheets, the file select's settings panel's
		// SAVE, #290): where the pack's 2D form is the halved one (texconv: 256 or less), the full-size
		// form it holds for the same BTI to draw on a model.
		const bool halved2d = s_hudHalf && pw >= 16 && ph >= 16 && pw <= 256 && ph <= 256;
		const bool fullPic = !persp3d && stub && fontSheet(ptr) && halved2d;  // (the panel's own quads draw flat)
		const bool wantHalf = picture2d && s_hudHalf && pw >= 16 && ph >= 16 && !fullPic;
		plain = PlainWant{packKey, uint8_t(persp3d || fullPic ? TEXPREP_PLAIN : picture2d ? TEXPREP_PLAIN_2D : TEXPREP_PLAIN_FLAT), uint8_t(levels > 1 ? levels : 1 + extra),
		                  uint8_t(levels > 1 ? 0 : extra), wantHalf, wantHalf ? pw >> 1 : pw, wantHalf ? ph >> 1 : ph};
	}
	if (plainCan && s_plainMode == 1) {
		const uint64_t t0 = svcGetSystemTick();
		const TexprepPackEntry* pe = nullptr;
		uint8_t* blob = plainLoad(plain, &pe);
		if (!blob) {
			s_plainMissing++;
		} else {
			const int ptf = pe->quality & 0xFF;
			TexprepPlainHead hd;
			memcpy(&hd, blob, sizeof hd);
			if (e.tex) {
				s_texBytes -= pica_tex_bytes(e.tex);
				pica_tex_free(e.tex);
			}
			e.tex = plain.levels > 1 ? pica_tex_create_mip(plain.pw, plain.ph, plain.levels, 0.f, ptf) : pica_tex_create_fmt(plain.pw, plain.ph, ptf);
			e.hasAvg = false;
			if (!e.tex) {
				free(blob);
				slotForget(e), s_texCache.erase(key);
				return nullptr;
			}
			const uint8_t* q = blob + sizeof hd;
			const uint8_t* const end = blob + pe->bytes;
			for (int l = 0; l < plain.levels; l++) {
				uint32_t n = 0;
				pica_tex_level_data(e.tex, l, &n);
				if (q + n > end) break;
				pica_tex_upload_level_raw(e.tex, l, q);
				q += n;
			}
			free(blob);
			if (extra) pica_tex_level0_only(e.tex);
			pica_tex_set_vram_skip(e.tex, e.reduce);
			e.avg = hd.avg, e.minA = hd.minA, e.hasAvg = true;
			e.levels = levels, e.half = plain.half, e.top = 0, e.extra = uint8_t(extra), e.movie = -1;
			e.dataHash = dh, e.tlutHash = th, e.uploadFrame = s_rFrames, e.serial = ++s_texSerial;
			s_texBytes += pica_tex_bytes(e.tex);
			s_texUploads++;
			s_plainLoads++;
			s_plainTicks += svcGetSystemTick() - t0;
			texPathNote(ptr, bytes, TP_PACK);
			evictTextures();
			return e.tex;
		}
	}
	// etc1_direct (#278): a 3D CMPR texture the ETC1 pack holds (as the etc1_textures path below would
	// swap in), taken from it at once, without decoding the GameCube pixels first: the decode was only
	// thrown away, and it picked ETC1 or ETC1A4, which the pack's entry says (its alpha). The texels'
	// average and lowest alpha come from the entry's head, as texprep measured them on the decode.
	if (s_etcDirect && s_etc1On && fmt == 14 && levels == 1 && top == 0 && !picture2d && !recentUpload && !rewritten && !s_mapOn &&
	    !(half3d && pw >= 16 && ph >= 16) && pw >= 8 && ph >= 8) {
		if (!s_etcPackTried) etcPackOpen();
		const TexprepPackEntry* pe = nullptr;
		for (uint8_t a = 0; a < 2 && s_etcPack && !pe; a++) {
			const TexprepPackEntry k{dh, uint16_t(pw), uint16_t(ph), a, 0, 0, 0, 0};
			auto it = std::lower_bound(s_etcPackIndex.begin(), s_etcPackIndex.end(), k, texprepEntryLess);
			if (it != s_etcPackIndex.end() && !texprepEntryLess(k, *it)) pe = &*it;
		}
		EtcJob j{key, pw, ph, 0, dh, uint8_t(1 + extra), pe && pe->alpha, nullptr, nullptr, 0, 0};
		const uint32_t n = etcJobBytes(j);
		const uint32_t hn = uint32_t(sizeof(TexprepPlainHead));
		if (pe && pe->quality >= s_etcFloor && hn + n <= pe->bytes) {
			const uint64_t t0 = svcGetSystemTick();
			uint8_t* hb = static_cast<uint8_t*>(malloc(hn + n));
			if (hb && !packRead(*pe, hb, hn + n)) free(hb), hb = nullptr;
			TexprepPlainHead hd{};
			if (hb) memcpy(&hd, hb, hn);
			uint8_t* b = hb ? hb + hn : nullptr;
			const int pf = j.alpha ? PICA_TF_ETC1A4 : PICA_TF_ETC1;
			PicaTex* t = b ? (j.levels > 1 ? pica_tex_create_mip(pw, ph, j.levels, 0.f, pf) : pica_tex_create_fmt(pw, ph, pf)) : nullptr;
			if (t) {
				const uint8_t* q = b;
				for (int l = 0; l < j.levels; l++) {
					pica_tex_upload_level_raw(t, l, q);
					q += etcLevelBytes(pw >> l, ph >> l, j.alpha);
				}
				if (e.tex) {
					s_texBytes -= pica_tex_bytes(e.tex);
					pica_tex_free(e.tex);
				}
				e.tex = t;
				e.levels = levels, e.half = false, e.top = 0, e.extra = uint8_t(extra), e.movie = -1;
				if (extra) pica_tex_level0_only(t);
				if (s_texReduce == 3) pica_tex_set_vram_skip(t, e.reduce);
				e.avg = hd.avg, e.minA = hd.minA, e.hasAvg = true;
				e.dataHash = dh, e.tlutHash = th, e.uploadFrame = s_rFrames, e.serial = ++s_texSerial;
				s_texBytes += pica_tex_bytes(t);
				s_texUploads++;
				s_etcLoads++, s_etcDirectLoads++;
				s_etcLoadTicks += svcGetSystemTick() - t0;
				texPathNote(ptr, bytes, TP_PACK | TP_ETC);
				free(hb);
				evictTextures();
				return e.tex;
			}
			free(hb);
		}
	}
	// Decoded first (every level of a mipmapped one, one after another in s_decodeBuf), to pick the
	// texel format from what they hold: the smallest that holds every texel as the RGBA8 decode
	// (smallTexFormat), for the mip levels as for a single one.
	if (stub) {  // the pack had no copy for this draw: never the stub's bytes as pixels
		if (s_stubMissing++ < 30)
			fprintf(stderr, "[strip] no pack copy for a stripped %ux%u GX%u texture %016llx (%s%s, %d levels), drawn blank\n", unsigned(w),
			        unsigned(h), unsigned(fmt), (unsigned long long)stub->hash, persp3d ? "3D" : "2D", s_mapOn ? ", goop pass" : "", mipLevels);
		texPathNote(ptr, bytes, uint16_t(TP_BYTES | TP_MISS));
		return nullptr;
	}
	{
		uint16_t why = s_mapOn ? TP_GOOP : tlut ? TP_PAL : movie >= 0 ? TP_MOVIE : (rewritten || recentUpload) ? TP_WRITTEN
		             : plainCan ? TP_MISS : (fmt == 14 && persp3d) ? TP_CMPR3D : TP_OTHER;
		texPathNote(ptr, bytes, uint16_t(TP_BYTES | why));
	}
	const uint8_t* src = nullptr;
	int tf = PICA_TF_RGBA8;
	size_t levelOff[16] = {0};
	if (!i8Direct) {
		size_t total = 0;
		for (int l = 0; l < levels; l++) {
			levelOff[l] = total;
			total += size_t(w >> l) * (h >> l) * 4;
		}
		s_decodeBuf.resize(total);
		const uint8_t* lp = ptr;
		for (int l = 0; l < levels; l++) {
			if (l) lp += texLevelBytes(fmt, w >> (l - 1), h >> (l - 1));
			decodeTexture(lp, fmt, w >> l, h >> l, tlut, key.tlutFmt, s_decodeBuf.data() + levelOff[l]);
		}
		src = s_decodeBuf.data();
		tf = smallTexFormat(src, total / 4, fmt, key.tlutFmt);
	} else {
		tf = PICA_TF_I8;
	}
	const bool half = ((picture2d && s_hudHalf) || half3d) && !i8Direct && pw >= 16 && ph >= 16;
	if (half) pw >>= half3d ? shrink : 1, ph >>= half3d ? shrink : 1;
	const int applied = half && half3d ? shrink : top;  // the halvings this upload makes
	pw >>= top, ph >>= top;  // (a mipmapped texture's sides are powers of 2: its level 1 is half of them)
	if (picture2d && s_hudRgba4 && tf == PICA_TF_RGBA8) tf = PICA_TF_RGBA4;
	if (e.tex && (e.levels != levels || pica_tex_format(e.tex) != tf || e.half != half || e.top != top || e.extra != extra ||
	              e.movie != movie ||
	              (s_texReduce != 3 && e.reduce != applied))) {
		s_texBytes -= pica_tex_bytes(e.tex);
		pica_tex_free(e.tex);
		e.tex = nullptr;
	}
	if (!e.tex) {
		e.levels = levels;
		e.half = half;
		e.top = uint8_t(top);
		e.extra = uint8_t(extra);
		e.movie = int8_t(movie);
		if (s_texReduce != 3) e.reduce = uint8_t(applied);
		e.tex = levels - top + extra > 1 ? pica_tex_create_mip(pw, ph, levels - top + extra, 0.f, tf)
		                                 : pica_tex_create_fmt(pw, ph, tf);
		e.hasAvg = false;
		if (e.tex && extra) pica_tex_level0_only(e.tex);
		if (e.tex && s_texReduce == 3) pica_tex_set_vram_skip(e.tex, e.reduce);
		if (!e.tex) {
			slotForget(e), s_texCache.erase(key);
			return nullptr;
		}
		s_texBytes += pica_tex_bytes(e.tex);
	}
	if (i8Direct) {
		uploadI8(ptr, w, h, e.tex, pw, ph, movie == 1 || movie == 3, movieShift);
		if (movie == 3) movieRegister(ptr, e.tex, w >> movieShift, h >> movieShift, pw, ph);
		uint64_t sum = 0;  // average intensity (texel order does not matter for it); a movie's from every 16th
		uint8_t lo = 255;
		const uint32_t step = movie >= 0 ? 16 : 1, n = (w * h + step - 1) / step;
		for (uint32_t i = 0; i < w * h; i += step) {
			sum += ptr[i];
			lo = ptr[i] < lo ? ptr[i] : lo;
		}
		const uint32_t avg = uint32_t(sum / n);
		e.avg = avg * 0x01010101u, e.minA = lo, e.hasAvg = true;
		e.dataHash = dh;
		e.tlutHash = th;
		e.uploadFrame = s_rFrames;
		s_texUploads++;
		if (plainCan && s_plainMode == 2) plainCheck(plain, e, w, h, fmt, persp3d, dh);
		evictTextures();
		return e.tex;
	}
	if (half) {
		// Box filter down, but the outermost rows and columns as the picture's own: frames stretch
		// them along their sides (J2DWindow draws each edge from its corner's last column, at
		// u = 1.0), and averaged with the next ones, the corners' dots drew lines (the file select's
		// boxes).
		s_scaleBuf.resize(size_t(pw) * ph * 4);
		for (uint32_t y = 0; y < ph; y++) {
			uint32_t y0 = y * h / ph, y1 = std::max(y0 + 1, (y + 1) * h / ph);
			if (y == 0 && !half3d) y1 = 1;
			if (y == ph - 1 && !half3d) y0 = h - 1, y1 = h;
			for (uint32_t x = 0; x < pw; x++) {
				uint32_t x0 = x * w / pw, x1 = std::max(x0 + 1, (x + 1) * w / pw);
				if (x == 0 && !half3d) x1 = 1;
				if (x == pw - 1 && !half3d) x0 = w - 1, x1 = w;
				uint32_t sum[4] = {0, 0, 0, 0}, n = 0;
				for (uint32_t yy = y0; yy < y1; yy++)
					for (uint32_t xx = x0; xx < x1; xx++, n++)
						for (int c = 0; c < 4; c++) sum[c] += s_decodeBuf[(size_t(yy) * w + xx) * 4 + c];
				for (int c = 0; c < 4; c++) s_scaleBuf[(size_t(y) * pw + x) * 4 + c] = uint8_t((sum[c] + n / 2) / n);
			}
		}
		src = s_scaleBuf.data();
	} else if (top) {
		src = s_decodeBuf.data() + levelOff[top];
	} else if (pw != w || ph != h) {  // nearest resample to the power-of-two size
		s_scaleBuf.resize(size_t(pw) * ph * 4);
		for (uint32_t y = 0; y < ph; y++) {
			const uint8_t* row = s_decodeBuf.data() + size_t(y * h / ph) * w * 4;
			uint8_t* o = s_scaleBuf.data() + size_t(y) * pw * 4;
			for (uint32_t x = 0; x < pw; x++) memcpy(o + x * 4, row + (x * w / pw) * 4, 4);
		}
		src = s_scaleBuf.data();
	}
	{  // average colour: the trace's, and the stand-in when the TEV fallback reads a texture as one
		uint64_t sum[4] = {0, 0, 0, 0};
		uint8_t lo = 255;
		const size_t px = size_t(pw) * ph;
		for (size_t i = 0; i < px; i++) {
			for (int c = 0; c < 4; c++) sum[c] += src[i * 4 + c];
			lo = src[i * 4 + 3] < lo ? src[i * 4 + 3] : lo;
		}
		e.minA = lo;
		e.avg = uint32_t(sum[0] / px) << 24 | uint32_t(sum[1] / px) << 16 | uint32_t(sum[2] / px) << 8 | uint32_t(sum[3] / px);
		e.hasAvg = true;
	}
	if (levels - top > 1) {
		pica_tex_upload_level(e.tex, 0, src);
		for (int l = 1; l + top < levels; l++) pica_tex_upload_level(e.tex, l, s_decodeBuf.data() + levelOff[l + top]);
	} else if (extra) {
		pica_tex_upload_level(e.tex, 0, src);
		const uint8_t* lv = src;
		for (int l = 1; l <= extra; l++) {  // each level the 2x2 averages of the one before
			const uint32_t lw = pw >> l, lh = ph >> l, sw = pw >> (l - 1);
			std::vector<uint8_t>& out = s_chainBuf[(l - 1) & 1];
			out.resize(size_t(lw) * lh * 4);
			for (uint32_t y = 0; y < lh; y++) {
				const uint8_t* r0 = lv + size_t(2 * y) * sw * 4;
				const uint8_t* r1 = r0 + size_t(sw) * 4;
				uint8_t* o = out.data() + size_t(y) * lw * 4;
				for (uint32_t x = 0; x < lw; x++, r0 += 8, r1 += 8, o += 4)
					for (int c = 0; c < 4; c++) o[c] = uint8_t((r0[c] + r0[4 + c] + r1[c] + r1[4 + c] + 2) >> 2);
			}
			pica_tex_upload_level(e.tex, l, out.data());
			lv = out.data();
		}
	} else {
		pica_tex_upload(e.tex, src);
	}
	e.dataHash = dh;
	e.tlutHash = th;
	e.uploadFrame = s_rFrames;
	e.serial = ++s_texSerial;
	s_texUploads++;
	if (plainCan && s_plainMode == 2) plainCheck(plain, e, w, h, fmt, persp3d, dh);  // pack_textures = check
	// etc1_textures: a CMPR texture without the game's levels, not a 2D picture nor rewritten lately,
	// to the worker (its level 0 as uploaded, and how many levels below it).
	// Its encode from the SD card when one was kept, swapped in at once; else made on the worker
	// (or here with etc1_now, to fill the card: slow frames), the texture drawn as uploaded meanwhile.
	if (s_etc1On && fmt == 14 && levels == 1 && !half && !picture2d && !recentUpload && !s_mapOn && pw >= 8 && ph >= 8) {
		const bool alpha = !(tf == PICA_TF_RGB565 || tf == PICA_TF_RGB8 || tf == PICA_TF_L8 || tf == PICA_TF_L4);
		EtcJob j{key, pw, ph, e.serial, dh, uint8_t(1 + extra), alpha, nullptr, nullptr, 0, 0};
		const uint32_t cbytes = texLevelBytes(14, w, h);
		const uint64_t t0 = svcGetSystemTick();
		bool low;
		j.out = etcLoad(j, &low);
		if (low) {
			s_etcKept++;
		} else if (j.out) {
			s_etcLoads++;
			s_etcLoadTicks += svcGetSystemTick() - t0;
			etcSwapIn(e, j);
			texPathNote(ptr, bytes, TP_ETC);
			free(j.out);
		} else if (s_etc1Now || etcRoom()) {
			s_etcMisses++;
			if ((j.cmpr = static_cast<uint8_t*>(malloc(cbytes)))) {
				memcpy(j.cmpr, ptr, cbytes);
				if (s_etc1Now) {
					etcEncode(j);
					if (j.out) etcSwapIn(e, j);
					free(j.out);
				} else {
					const uint32_t q = s_etcInHead.load(std::memory_order_relaxed);
					s_etcIn[q % kEtcJobs] = j;
					s_etcInHead.store(q + 1, std::memory_order_release);
					pica_worker_signal();
				}
			}
		}
	}
	evictTextures();
	return e.tex;
}

// For the draw trace: whether map's texture still holds what the game's data makes of it (its
// level 0 as the GPU reads it, against a fresh conversion), whether that data changed since it
// was uploaded (the cache missed a write), and where the texture lives.
static void traceTexCheck(FILE* out, int u, int map, PicaTex* t) {
	const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map)], tlutReg = rs.bp[bpTexReg(BP_TX_TLUT, map)];
	const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
	const uint8_t* ptr = rs.texImage[map];
	if (!t || !ptr) return;
	static std::vector<PicaTex*> s_checked;  // each texture once per traced frame
	static uint32_t s_checkedFrame = ~0u;
	if (s_checkedFrame != s_rFrames) {
		s_checked.clear();
		s_checkedFrame = s_rFrames;
	}
	if (std::find(s_checked.begin(), s_checked.end(), t) != s_checked.end()) return;
	s_checked.push_back(t);
	const bool ci = fmt == 8 || fmt == 9 || fmt == 10;
	const TexKey key = texKeyAt(ptr, fmt, w, h, ci ? (tlutReg & 0x3FF) : 0, ci ? ((tlutReg >> 10) & 3) : 0);
	const uint8_t* tlut = ci ? rs.tlutMem + ((tlutReg & 0x3FF) << 9) : nullptr;
	auto it = s_texCache.find(key);
	const char* data = "not in the cache";
	if (it != s_texCache.end() && it->second.tex == t)
		data = it->second.dataHash == 0                          ? "data not hashed at upload"
		       : hashBytes(ptr, texLevelBytes(fmt, w, h)) == it->second.dataHash ? "data unchanged since upload"
		                                                                         : "DATA CHANGED since upload";
	const uint32_t pw = pow2Side(w), ph = pow2Side(h);
	static std::vector<uint8_t> rgba, scaled;
	static std::vector<uint8_t> i8;
	uint32_t diff, bytes, first;
	if (fmt == 1 && pica_tex_format(t) == PICA_TF_I8) {
		i8.assign(size_t(pw) * ph, 0);
		float us, ut;
		i8ToL8(ptr, w, h, i8.data(), pw, ph, pica_tex_uv_scale(t, &us, &ut) != 0);
		diff = pica_tex_check(t, nullptr, i8.data(), &bytes, &first);
	} else {
		rgba.resize(size_t(w) * h * 4);
		decodeTexture(ptr, fmt, w, h, tlut, key.tlutFmt, rgba.data());
		const uint8_t* src = rgba.data();
		if (pw != w || ph != h) {
			scaled.resize(size_t(pw) * ph * 4);
			for (uint32_t y = 0; y < ph; y++)
				for (uint32_t x = 0; x < pw; x++)
					memcpy(&scaled[(size_t(y) * pw + x) * 4], &rgba[(size_t(y * h / ph) * w + x * w / pw) * 4], 4);
			src = scaled.data();
		}
		diff = pica_tex_check(t, src, nullptr, &bytes, &first);
	}
	const int where = pica_tex_where(t);
	fprintf(out, "[trace]   unit %d: texture %s at %08lx%s, %s, level 0 %s", u,
	        where == 1 ? "drawn from its VRAM copy" : where == 2 ? "kept in FCRAM" : "in FCRAM",
	        (unsigned long)pica_tex_phys(t, where == 1), where == 1 ? " (VRAM)" : "", data,
	        diff ? "DIFFERS" : bytes ? "matches the data" : "not checked");
	if (diff) fprintf(out, ": %lu of %lu bytes, first at +%lx", (unsigned long)diff, (unsigned long)bytes, (unsigned long)first);
	fprintf(out, " (PICA format %d, %lu bytes)\n", pica_tex_format(t), (unsigned long)pica_tex_bytes(t));
}

// For the draw trace: the average colour (and smallest alpha) of map's texture as the game's data
// decodes now.
static uint8_t s_traceMinA;
static uint32_t s_traceMax;  // the highest value of each channel (rgba), for ranges a stage's scale may wrap
static uint32_t traceTexAvg(int map) {
	s_traceMinA = 0;
	s_traceMax = 0;
	const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map)], tlutReg = rs.bp[bpTexReg(BP_TX_TLUT, map)];
	const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
	const uint8_t* ptr = rs.texImage[map];
	if (!ptr || findEfbCopy(ptr) || texCopyDest(ptr)) return 0;
	const bool ci = fmt == 8 || fmt == 9 || fmt == 10;
	const uint8_t* tlut = ci ? rs.tlutMem + ((tlutReg & 0x3FF) << 9) : nullptr;
	static std::vector<uint8_t> buf;
	buf.resize(size_t(w) * h * 4);
	decodeTexture(ptr, fmt, w, h, tlut, (tlutReg >> 10) & 3, buf.data());
	uint64_t sum[4] = {0, 0, 0, 0};
	uint8_t minA = 255, hi[4] = {0, 0, 0, 0};
	const size_t px = size_t(w) * h;
	for (size_t i = 0; i < px; i++) {
		for (int c = 0; c < 4; c++) sum[c] += buf[i * 4 + c], hi[c] = std::max(hi[c], buf[i * 4 + c]);
		minA = std::min(minA, buf[i * 4 + 3]);
	}
	s_traceMinA = minA;
	s_traceMax = uint32_t(hi[0]) << 24 | uint32_t(hi[1]) << 16 | uint32_t(hi[2]) << 8 | hi[3];
	return uint32_t(sum[0] / px) << 24 | uint32_t(sum[1] / px) << 16 | uint32_t(sum[2] / px) << 8 | uint32_t(sum[3] / px);
}

// ---- stage 3: TEV -> PICA texture combiners ------------------------------------------------
// The GX TEV state is read from BP registers as sms-pc-port's shader generator reads it
// (gx_shader.cpp: buildKey/genFS) and translated into PICA combiner stages. Each GX stage
// computes, per channel (colour, alpha), r = d +/- lerp(a, b, c) + bias, times a scale, into
// one of four registers (PREV, C0-C2); the PICA has six stages that see the previous stage's
// output, a combiner buffer (one stage delayed), one constant colour per stage, the vertex
// colour and three textures. The translation tracks where each GX register's channel lives:
//   * a constant known now (the BP_TEV_REG value it starts with, or a stage whose inputs are
//     all constant, folded on the CPU);
//   * PREVIOUS, the output of the last PICA stage;
//   * the combiner buffer, where a live value is saved before a stage overwrites PREVIOUS.
// Each GX stage channel becomes one to three PICA operations (REPLACE / MODULATE / ADD /
// ADD_SIGNED / SUBTRACT / INTERPOLATE / MULTIPLY_ADD, and the stage scale); with several,
// each one's result is kept in PREVIOUS for the next, and a GX stage takes that many PICA
// stages. A setup that cannot be expressed falls back to the stage-2 rule (first texture x
// vertex colour) and is logged once.
enum { CH_RGB = 0, CH_A = 1 };
enum : uint8_t { SRC_PRIMARY = 0x00, SRC_TEX0 = 0x03, SRC_BUFFER = 0x0D, SRC_CONSTANT = 0x0E, SRC_PREVIOUS = 0x0F };
enum : uint8_t {
	FN_REPLACE = 0, FN_MODULATE = 1, FN_ADD = 2, FN_ADD_SIGNED = 3, FN_INTERPOLATE = 4, FN_SUBTRACT = 5,
	FN_MULTIPLY_ADD = 8
};

// A combiner input for one channel: a constant (rgb, or v[0] for alpha) or a PICA source with
// the component it reads (0-3: r, g, b, a replicated; 4: the colour as is, rgb only). mid: the
// result of the channel's first operation (PREVIOUS in its second).
struct TevSrc {
	bool k;
	int16_t v[3];
	uint8_t src, comp;
	bool inv;  // 1 - x
	bool mid;
};
static TevSrc tsConst(int r, int g, int b) {
	return TevSrc{true, {int16_t(r), int16_t(g), int16_t(b)}, 0, 0, false, false};
}
static TevSrc tsConst1(int a) { return tsConst(a, a, a); }
static TevSrc tsSrc(uint8_t src, uint8_t comp) { return TevSrc{false, {0, 0, 0}, src, comp, false, false}; }
static bool tsSame(const TevSrc& a, const TevSrc& b, int nc) {
	if (a.k != b.k || a.inv != b.inv || a.mid != b.mid) return false;
	if (a.k) {
		for (int i = 0; i < nc; i++)
			if (a.v[i] != b.v[i]) return false;
		return true;
	}
	return a.src == b.src && a.comp == b.comp;
}
static bool tsAll(const TevSrc& s, int nc, int v) {
	if (!s.k) return false;
	for (int i = 0; i < nc; i++)
		if (s.v[i] != v) return false;
	return true;
}

struct TevOp {
	uint8_t func, n, scale;
	TevSrc s[3];
};
// What one channel of a GX stage becomes: folded to a constant, or one to three PICA operations.
static const int kMaxOps = 3;
struct ChanPlan {
	bool folded;
	int16_t fv[3];
	int nops;
	TevOp op[kMaxOps];
	const char* fail;
	bool softScale;    // scale 1/2, drawn at 1
	bool softCompare;  // compare drawn as a steep ramp
};

static inline int tevLerp(int a, int b, int c) {
	int c2 = c + (c >> 7);
	return (a * (256 - c2) + b * c2 + 128) >> 8;
}

// GX stage arithmetic on constants (as genFS computes it).
static int tevFold(int a, int b, int c, int d, uint32_t bias, uint32_t sub, uint32_t scale, uint32_t clampv) {
	int r = sub ? d - tevLerp(a & 255, b & 255, c & 255) : d + tevLerp(a & 255, b & 255, c & 255);
	r += bias == 1 ? 128 : bias == 2 ? -128 : 0;
	if (scale == 1) r *= 2;
	else if (scale == 2) r *= 4;
	else if (scale == 3) r >>= 1;
	if (clampv) return r < 0 ? 0 : r > 255 ? 255 : r;
	return r < -1024 ? -1024 : r > 1023 ? 1023 : r;
}

// GX compare stage on constants: d + (a OP b ? c : 0), per genFS. mode: scale << 1 | op. The
// GR8/GR16/GR24 forms compare the colour inputs' r(, g, b); for the alpha channel those are not
// known here (nc == 1): -1.
static int tevCompareFold(const int16_t* a, const int16_t* b, int c, int d, int i, int nc, uint32_t mode,
                          uint32_t clampv) {
	bool cond;
	if (mode >= 6) {
		cond = mode == 6 ? a[i] > b[i] : a[i] == b[i];
	} else {
		if (nc == 1) return -1;
		int x = a[0] & 255, y = b[0] & 255;
		if (mode >= 2) x |= (a[1] & 255) << 8, y |= (b[1] & 255) << 8;
		if (mode >= 4) x |= (a[2] & 255) << 16, y |= (b[2] & 255) << 16;
		cond = (mode & 1) ? x == y : x > y;
	}
	int r = d + (cond ? c : 0);
	if (clampv) return r < 0 ? 0 : r > 255 ? 255 : r;
	return r < -1024 ? -1024 : r > 1023 ? 1023 : r;
}

// Scale 1/2 as an operation of its own (else drawn at 1); off for a retry when the stages run out.
static bool s_tevHalfExact = true;

static ChanPlan planChannel(TevSrc A, TevSrc B, TevSrc C, TevSrc D, int nc, uint32_t bias, uint32_t sub,
                            uint32_t scale, uint32_t clampv) {
	ChanPlan p;
	memset(&p, 0, sizeof p);
	for (TevSrc* s : {&A, &B, &C})
		if (s->k)
			for (int i = 0; i < 3; i++) s->v[i] &= 255;
	auto op = [&](uint8_t fn, std::initializer_list<TevSrc> srcs) {
		TevOp& o = p.op[p.nops++];
		o.func = fn;
		o.n = 0;
		for (const TevSrc& s : srcs) o.s[o.n++] = s;
	};
	auto failed = [&](const char* why) {
		p.fail = why;
		return p;
	};
	if (bias == 3) {  // compare: d + (a OP b ? c : 0), no scale
		const uint32_t mode = scale << 1 | sub;
		if (A.k && B.k && C.k && D.k) {
			p.folded = true;
			for (int i = 0; i < nc; i++) {
				const int r = tevCompareFold(A.v, B.v, C.v[i], D.v[i], i, nc, mode, clampv);
				if (r < 0 && nc == 1) return failed("alpha compare of colour inputs");
				p.fv[i] = int16_t(r);
			}
			return p;
		}
		// Never true (0 > x), or adding nothing: d.
		if ((!sub && tsAll(A, nc, 0)) || tsAll(C, nc, 0)) {
			if (D.k) {
				p.folded = true;
				for (int i = 0; i < nc; i++)
					p.fv[i] = int16_t(clampv ? (D.v[i] < 0 ? 0 : D.v[i] > 255 ? 255 : D.v[i]) : D.v[i]);
			} else {
				op(FN_REPLACE, {D});
			}
			return p;
		}
		// a > b ? 1 : 0 as a steep ramp, clamp(32 * (a - b)): the GR8-GR24 forms compare red
		// (the inputs are usually replicated), RGB8/A8 each component.
		if (!sub) {
			TevSrc a = A, b = B;
			for (TevSrc* x : {&a, &b}) {
				if (mode >= 6) continue;
				if (nc == 1) return failed("alpha compare of colour inputs");
				if (x->k) x->v[1] = x->v[2] = x->v[0];
				else if (x->comp == 4) x->comp = 0;
			}
			TevSrc mid = tsSrc(SRC_PREVIOUS, uint8_t(nc == 3 ? 4 : 3));
			mid.mid = true;
			op(FN_SUBTRACT, {a, b});
			p.op[0].scale = 2;
			op(FN_ADD, {mid, mid});
			p.op[1].scale = 2;
			p.softCompare = true;
			// d + c * ramp
			const bool c1 = tsAll(C, nc, 255), d0 = tsAll(D, nc, 0);
			if (c1 && !d0) op(FN_ADD, {mid, D});
			else if (!c1 && d0) op(FN_MODULATE, {mid, C});
			else if (!c1) op(FN_MULTIPLY_ADD, {mid, C, D});
			return p;
		}
		return failed("compare stage");
	}
	// Inputs the lerp ignores.
	if (tsAll(C, nc, 0)) B = tsConst1(0);
	else if (tsAll(C, nc, 255)) A = tsConst1(0);
	if (A.k && B.k && C.k && D.k) {
		p.folded = true;
		for (int i = 0; i < nc; i++) p.fv[i] = int16_t(tevFold(A.v[i], B.v[i], C.v[i], D.v[i], bias, sub, scale, clampv));
		return p;
	}
	const uint8_t outScale = scale == 1 ? 1 : scale == 2 ? 2 : 0;
	p.softScale = scale == 3;

	// lerp(a, b, c) as: nothing, X, X * Y, or a real interpolation.
	enum { LZ, LX, LXY, LERP } lf;
	TevSrc X{}, Y{};
	if (tsAll(C, nc, 0)) { lf = tsAll(A, nc, 0) ? LZ : LX; X = A; }
	else if (tsAll(C, nc, 255)) { lf = tsAll(B, nc, 0) ? LZ : LX; X = B; }
	else if (tsAll(A, nc, 0) && tsAll(B, nc, 0)) lf = LZ;
	else if (tsAll(A, nc, 0)) { lf = LXY; X = B; Y = C; }
	else if (tsAll(B, nc, 0)) { lf = LXY; X = A; Y = C; Y.inv = !Y.inv; }
	else if (tsSame(A, B, nc)) { lf = LX; X = A; }
	else lf = LERP;
	auto kval = [](const TevSrc& s, int i) { return s.inv ? 255 - s.v[i] : s.v[i]; };

	// A constant added to d +/- lerp, per component: the bias, and parts of the lerp below.
	int off[3];
	for (int i = 0; i < 3; i++) off[i] = i < nc ? (bias == 1 ? 128 : bias == 2 ? -128 : 0) : 0;
	if (D.k && lf == LERP && A.k && B.k) {
		// d +/- lerp(a, b, c) with constant a, b, d: lerp(d +/- a, d +/- b, c), when both fit.
		TevSrc A2 = A, B2 = B;
		bool fits = true;
		for (int i = 0; i < nc; i++) {
			const int dv = D.v[i] + off[i];
			const int a = sub ? dv - A.v[i] : dv + A.v[i], b = sub ? dv - B.v[i] : dv + B.v[i];
			fits &= a >= 0 && a <= 255 && b >= 0 && b <= 255;
			A2.v[i] = int16_t(a);
			B2.v[i] = int16_t(b);
		}
		if (fits) {
			A = A2;
			B = B2;
			D = tsConst1(0);
			memset(off, 0, sizeof off);
			sub = 0;
		}
	}
	if (lf == LERP && C.k && (A.k || B.k)) {
		// A constant c and one constant end: x * y plus a constant.
		for (int i = 0; i < nc; i++) {
			const int k = B.k ? tevLerp(0, B.v[i], C.v[i]) : tevLerp(A.v[i], 0, C.v[i]);
			off[i] += sub ? -k : k;
		}
		if (B.k) {
			X = A;
			Y = C;
			Y.inv = true;
		} else {
			X = B;
			Y = C;
		}
		lf = LXY;
	}
	if (lf == LXY && X.k && Y.k) {  // a constant product
		TevSrc K = tsConst1(0);
		for (int i = 0; i < nc; i++) K.v[i] = int16_t(tevLerp(0, kval(X, i), kval(Y, i)));
		lf = LX;
		X = K;
	}
	if (lf == LXY) {  // a product with 1: the other factor
		auto one = [&](const TevSrc& s) {
			if (!s.k) return false;
			for (int i = 0; i < nc; i++)
				if (kval(s, i) != 255) return false;
			return true;
		};
		if (one(X)) {
			lf = LX;
			X = Y;
		} else if (one(Y)) {
			lf = LX;
		}
	}
	if (lf == LX && X.k && !D.k) {  // a constant lerp joins the constant
		for (int i = 0; i < nc; i++) off[i] += sub ? -X.v[i] : X.v[i];
		lf = LZ;
	}

	TevSrc mid = tsSrc(SRC_PREVIOUS, uint8_t(nc == 3 ? 4 : 3));
	mid.mid = true;
	// The lerp alone, as one operation (for LXY and LERP).
	auto lerpOp = [&] {
		if (lf == LXY) op(FN_MODULATE, {X, Y});
		else op(FN_INTERPOLATE, {B, A, C});
	};
	auto fold0 = [&] {
		p.folded = true;
		memset(p.fv, 0, sizeof p.fv);
	};
	auto finish = [&]() -> ChanPlan {
		if (p.nops) p.op[p.nops - 1].scale = outScale;
		if (p.softScale && s_tevHalfExact && p.nops && p.nops < kMaxOps) {  // scale 1/2: x * 1/2
			op(FN_MODULATE, {mid, tsConst1(128)});
			p.softScale = false;
		}
		// Constants under 1 - x are folded.
		for (int k = 0; k < p.nops; k++)
			for (int j = 0; j < p.op[k].n; j++) {
				TevSrc& s = p.op[k].s[j];
				if (s.k && s.inv) {
					for (int i = 0; i < 3; i++) s.v[i] = int16_t(255 - s.v[i]);
					s.inv = false;
				}
			}
		return p;
	};

	if (D.k && !sub && lf != LZ) {  // lerp + k, k of mixed sign within +/-1/2: lerp + (k + 1/2) - 1/2
		bool neg = false, pos = false, fits = true;
		TevSrc K = tsConst1(0);
		for (int i = 0; i < nc; i++) {
			const int v = D.v[i] + off[i];
			neg |= v < 0;
			pos |= v > 0;
			fits &= v >= -128 && v <= 127;
			K.v[i] = int16_t(v + 128);
		}
		if (neg && pos && fits) {
			if (lf == LX) op(FN_ADD_SIGNED, {X, K});
			else {
				lerpOp();
				op(FN_ADD_SIGNED, {mid, K});
			}
			return finish();
		}
		if (neg && pos) {  // past +/-1/2: the positive part added, then the negative part taken off
			TevSrc KP = tsConst1(0), KN = tsConst1(0);
			for (int i = 0; i < nc; i++) {
				const int v = D.v[i] + off[i];
				KP.v[i] = int16_t(v > 0 ? (v > 255 ? 255 : v) : 0);
				KN.v[i] = int16_t(v < 0 ? (v < -255 ? 255 : -v) : 0);
			}
			if (lf == LX) op(FN_ADD, {X, KP});
			else {
				lerpOp();
				op(FN_ADD, {mid, KP});
			}
			op(FN_SUBTRACT, {mid, KN});
			return finish();
		}
	}
	if (D.k) {  // the constant joins a constant d
		bool neg = false, pos = false, over = false;
		for (int i = 0; i < nc; i++) {
			int v = D.v[i] + off[i];
			D.v[i] = int16_t(v > 255 ? 255 : v);
			if (v < 0) neg = true;
			if (v > 0) pos = true;
			if (v > 255) over = true;
			off[i] = 0;
		}
		if (over && sub) return failed("constant d over 1 minus x");
		if (neg) {  // lerp - k
			if (pos || sub) return failed("constant d of mixed sign");
			TevSrc K = D;
			for (int i = 0; i < nc; i++) K.v[i] = int16_t(-K.v[i]);
			if (lf == LZ) fold0();
			else if (lf == LX) op(FN_SUBTRACT, {X, K});
			else {
				lerpOp();
				op(FN_SUBTRACT, {mid, K});
			}
			return finish();
		}
	}
	if (!sub && lf == LERP && A.k && B.k && !D.k && !D.mid && D.src == SRC_PREVIOUS) {
		// d + lerp(ka, kb, c) + k with d in PREVIOUS: d + ka * (1 - c), + kb * c, + k; d is read
		// first (before an operation overwrites it), one constant per operation.
		bool kp = false, kn = false;
		for (int i = 0; i < nc; i++) kp |= off[i] > 0, kn |= off[i] < 0;
		if (!(kp && kn)) {
			TevSrc ci = C;
			ci.inv = !ci.inv;
			op(FN_MULTIPLY_ADD, {ci, A, D});
			op(FN_MULTIPLY_ADD, {C, B, mid});
			if (kp || kn) {
				TevSrc K = tsConst1(0);
				for (int i = 0; i < nc; i++) K.v[i] = int16_t(off[i] < 0 ? -off[i] : off[i]);
				op(kp ? FN_ADD : FN_SUBTRACT, {mid, K});
			}
			return finish();
		}
	}
	const bool dz = tsAll(D, nc, 0);
	bool offPos = false, offNeg = false, offHalf = true;
	for (int i = 0; i < nc; i++) {
		offPos |= off[i] > 0;
		offNeg |= off[i] < 0;
		offHalf &= off[i] == off[0];
	}
	if (offPos || offNeg) {  // a varying d and a constant
		if (lf == LZ && offPos && offNeg) {  // d + k, k of mixed sign: d + (k + 1/2) - 1/2
			TevSrc K = tsConst1(0);
			for (int i = 0; i < nc; i++) {
				const int v = off[i] + 128;
				if (v < 0 || v > 255) return failed("constant of mixed sign with a varying d");
				K.v[i] = int16_t(v);
			}
			op(FN_ADD_SIGNED, {D, K});
			return finish();
		}
		if (offPos && offNeg) return failed("constant of mixed sign with a varying d");
		offHalf &= off[0] == 128 || off[0] == -128;
		TevSrc K = tsConst1(0);
		for (int i = 0; i < nc; i++) K.v[i] = int16_t(off[i] < 0 ? -off[i] : off[i]);
		const uint8_t addK = offPos ? FN_ADD : FN_SUBTRACT;
		if (lf == LZ) {
			op(addK, {D, K});
		} else if (offHalf && !sub && offNeg) {  // d + lerp - 1/2
			if (lf == LX) op(FN_ADD_SIGNED, {X, D});
			else {
				lerpOp();
				op(FN_ADD_SIGNED, {mid, D});
			}
		} else if (offHalf && sub && offPos) {  // d - lerp + 1/2 ~ d + (1 - lerp) - 1/2
			if (lf == LX) {
				TevSrc nx = X;
				nx.inv = !nx.inv;
				op(FN_ADD_SIGNED, {D, nx});
			} else {
				lerpOp();
				TevSrc nm = mid;
				nm.inv = true;
				op(FN_ADD_SIGNED, {D, nm});
			}
		} else if (!sub && lf == LXY) {  // d + x * y, then the constant
			op(FN_MULTIPLY_ADD, {X, Y, D});
			op(addK, {mid, K});
		} else if (lf == LX) {  // d +/- x, then the constant
			op(sub ? FN_SUBTRACT : FN_ADD, sub ? std::initializer_list<TevSrc>{D, X} : std::initializer_list<TevSrc>{X, D});
			op(addK, {mid, K});
		} else {
			return failed("bias with a varying d");
		}
		return finish();
	}
	if (!sub) {
		switch (lf) {
		case LZ: if (dz) fold0(); else op(FN_REPLACE, {D}); break;
		case LX: if (dz) op(FN_REPLACE, {X}); else op(FN_ADD, {X, D}); break;
		case LXY: if (dz) op(FN_MODULATE, {X, Y}); else op(FN_MULTIPLY_ADD, {X, Y, D}); break;
		case LERP:
			op(FN_INTERPOLATE, {B, A, C});
			if (!dz) op(FN_ADD, {mid, D});
			break;
		}
	} else {
		switch (lf) {
		case LZ: if (dz) fold0(); else op(FN_REPLACE, {D}); break;
		case LX: if (dz) fold0(); else op(FN_SUBTRACT, {D, X}); break;
		case LXY:
		case LERP:
			if (dz) {
				fold0();
				break;
			}
			lerpOp();
			op(FN_SUBTRACT, {D, mid});
			break;
		}
	}
	return finish();
}

// Logs each distinct unsupported TEV pattern once.
static void tevLogOnce(const char* why, uint32_t stage, uint32_t nStages, uint32_t ce, uint32_t ae) {
	if (!s_verbose) return;
	static std::vector<uint64_t> seen;
	uint64_t key = (uint64_t(uintptr_t(why)) << 32) ^ (uint64_t(ce) << 8) ^ (uint64_t(ae) << 24) ^ stage;
	for (uint64_t k : seen)
		if (k == key) return;
	if (seen.size() >= 256) return;
	seen.push_back(key);
	fprintf(stderr, "[tev] %s: stage %u of %u, colour env %06x, alpha env %06x\n", why, stage, nStages, ce, ae);
}

// The GX TEV state of the draw, decoded. Textures are (map, coordinate) pairs; PICA texture
// units are given to the pairs the translation samples (unitPair).
static const int kMaxPairs = 8;
struct TevSetup {
	uint32_t numStages;
	uint32_t colorEnv[16], alphaEnv[16], order[16], ksel[16], swap[4];
	int stagePair[16];  // texture pair each stage samples (-1: none)
	uint8_t srcStage[16];  // the GX stage each came from (its indirect command, BP 0x10 + it): thpPrefixToTexture renumbers them
	int nPairs;
	int pairMap[kMaxPairs], pairCoord[kMaxPairs];
	int rasRgbChan, rasAChan;  // colour channels the vertex colour's rgb and alpha carry (0, 1)
	bool rgbVarying[2], aVarying[2];  // channel colour / alpha differs per vertex (vertex colour or lighting)
	int16_t rasConst[2][4];  // otherwise: its colour (material register)
	bool chanSpec[2];        // channel colour is specular lighting (attenuation function spec)
	int16_t pairConst[kMaxPairs][4];  // a pair read as a constant (pairWhite): its rgba (white, or its average)
	uint32_t pairTexels[kMaxPairs];   // texture size of each pair (0: none or an EFB copy)
	uint8_t pairFmt[kMaxPairs];       // its GX texture format
	uint8_t pairMinA[kMaxPairs];      // its lowest texel alpha (0: none, or not known)
	int nUnits;              // set by the translation
	int unitPair[PICA_MAX_TEX];
	int16_t symErrOld, symErrNew;  // tevSymImprove's checks (-1: none): the translation's error, the compiled one's
	bool symUsed;                  // the compiled one drawn
	bool movieGate;                // thpPrefixToTexture: a movie with stages after it (Delfino Plaza's warp gates)
};

static void readTev(TevSetup& t) {
	memset(&t, 0, sizeof t);
	t.symErrOld = t.symErrNew = -1;
	t.numStages = ((rs.bp[BP_GENMODE] >> 10) & 15) + 1;
	for (int p = 0; p < kMaxPairs; p++)
		for (int i = 0; i < 4; i++) t.pairConst[p][i] = 255;
	for (uint32_t s = 0; s < t.numStages; s++) {
		t.srcStage[s] = uint8_t(s);
		t.colorEnv[s] = rs.bp[BP_TEV_COLOR_ENV + 2 * s] & 0xFFFFFF;
		t.alphaEnv[s] = rs.bp[BP_TEV_COLOR_ENV + 2 * s + 1] & 0xFFFFFF;
		t.order[s] = (rs.bp[BP_TREF + (s >> 1)] >> ((s & 1) * 12)) & 0x3FF;
		const uint32_t ks = rs.bp[BP_TEV_KSEL + (s >> 1)];
		t.ksel[s] = (s & 1) ? ((ks >> 14) & 0x3FF) : ((ks >> 4) & 0x3FF);
	}
	for (int i = 0; i < 4; i++)
		t.swap[i] = (rs.bp[BP_TEV_KSEL + 2 * i] & 15) | (rs.bp[BP_TEV_KSEL + 2 * i + 1] & 15) << 4;
	// Colour channels: per-vertex, or one material colour for the draw.
	for (int c = 0; c < 2; c++) {
		const uint32_t cctrl = rs.xfReg[XFR_COLOR0CTRL + c], actrl = rs.xfReg[XFR_ALPHA0CTRL + c], mat = rs.xfReg[XFR_MAT0 + c];
		const bool hasClr = (r_fmt & (VF_CLR0 << c)) != 0, hasNrm = (r_fmt & VF_NRM) != 0;
		t.rgbVarying[c] = ((cctrl & 1) && hasClr) || (((cctrl >> 1) & 1) && hasNrm);
		t.aVarying[c] = ((actrl & 1) && hasClr) || (((actrl >> 1) & 1) && hasNrm);
		t.chanSpec[c] = ((cctrl >> 1) & 1) && hasNrm && ((cctrl >> 9) & 3) == 1;
		t.rasConst[c][0] = int16_t(mat >> 24);
		t.rasConst[c][1] = int16_t((mat >> 16) & 0xFF);
		t.rasConst[c][2] = int16_t((mat >> 8) & 0xFF);
		t.rasConst[c][3] = int16_t(mat & 0xFF);
	}
	bool needRgb[2] = {false, false}, needA[2] = {false, false};
	for (uint32_t s = 0; s < t.numStages; s++) {
		const uint32_t ord = t.order[s], map = ord & 7, coord = (ord >> 3) & 7, chan = (ord >> 7) & 7;
		t.stagePair[s] = -1;
		if ((ord >> 6) & 1) {
			int p = 0;
			while (p < t.nPairs && (t.pairMap[p] != int(map) || t.pairCoord[p] != int(coord))) p++;
			if (p == t.nPairs && p == kMaxPairs) {
				p = -1;  // more pairs than tracked: the stage reads white
			} else if (p == t.nPairs) {
				t.pairMap[p] = int(map);
				t.pairCoord[p] = int(coord);
				t.nPairs++;
			}
			t.stagePair[s] = p;
		}
		// Which parts (rgb, alpha) of which channel the stage reads, through its swap table.
		if (chan <= 1) {
			const uint32_t ce = t.colorEnv[s], ae = t.alphaEnv[s], sw = t.swap[ae & 3];
			auto part = [&](uint32_t comp) { (comp == 3 ? needA : needRgb)[chan] = true; };
			for (int i = 0; i < 4; i++) {
				uint32_t c = (ce >> (4 * i)) & 15, a = (ae >> (4 + 3 * i)) & 7;
				if (c == 10)
					for (int k = 0; k < 3; k++) part((sw >> (2 * k)) & 3);
				if (c == 11 || a == 5) part((sw >> 6) & 3);
			}
		}
	}
	// The vertex colour carries the rgb of a channel whose rgb is read (one that varies per vertex
	// first), and the alpha of one whose alpha is read.
	auto pick = [](const bool need[2], const bool varying[2]) {
		for (int c = 0; c < 2; c++)
			if (need[c] && varying[c]) return c;
		return need[1] && !need[0] ? 1 : 0;
	};
	t.rasRgbChan = pick(needRgb, t.rgbVarying);
	t.rasAChan = pick(needA, t.aVarying);
}

// GX registers PREV, C0-C2 by channel: where the value lives.
enum : uint8_t { LOC_CONST, LOC_PREV, LOC_BUF, LOC_LOST };
struct TevLoc {
	uint8_t kind;
	int16_t v[3];  // LOC_CONST: rgb, or v[0] for alpha
};

static inline int sext11(uint32_t v) { return int(v << 21) >> 21; }
// TEV register r (0 PREV, 1-3 C0-C2) component comp (0-2: r, g, b; 3: a), as signed 11 bits.
static inline int tevRegComp(int r, int comp) {
	const uint32_t ra = rs.bp[BP_TEV_REG + 2 * r], bg = rs.bp[BP_TEV_REG + 2 * r + 1];
	return sext11(comp == 0 ? ra & 0x7FF : comp == 1 ? (bg >> 12) & 0x7FF : comp == 2 ? bg & 0x7FF : (ra >> 12) & 0x7FF);
}

static inline uint8_t clampByte(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

// The channel (CH_RGB, CH_A) of PREVIOUS / the buffer a source reads.
static inline int srcChannel(const TevSrc& s) { return s.comp == 3 ? CH_A : CH_RGB; }

// A texture pair as a combiner source until it gets a texture unit.
enum : uint8_t { SRC_PAIR = 0x10 };

// Translates the TEV setup into st's combiner stages and gives texture units to the pairs it
// samples (t.nUnits, t.unitPair). pairWhite[p]: pair p has no texture (reads as white).
// Returns false (and logs) when the setup cannot be expressed.
static bool translateTev(TevSetup& t, const bool pairWhite[kMaxPairs], PicaState& st) {
	const uint32_t N = t.numStages;
	t.nUnits = 0;
	int unitOfPair[kMaxPairs];
	for (int i = 0; i < kMaxPairs; i++) unitOfPair[i] = -1;
	// Copies (a register moved unchanged into another) are propagated: later stages read the
	// original while it holds, so the copy is often dead (and dropped below).
	uint32_t CE[16], AE[16];
	{
		int al[2][4] = {{0, 1, 2, 3}, {0, 1, 2, 3}};  // per channel: the register each one equals
		for (uint32_t s = 0; s < N; s++) {
			uint32_t ce = t.colorEnv[s], ae = t.alphaEnv[s];
			for (int i = 0; i < 4; i++) {
				const uint32_t c = (ce >> (4 * i)) & 15, a = (ae >> (4 + 3 * i)) & 7;
				if (c < 8) ce = (ce & ~(15u << (4 * i))) | uint32_t(al[c & 1][c >> 1] * 2 + (c & 1)) << (4 * i);
				if (a < 4) ae = (ae & ~(7u << (4 + 3 * i))) | uint32_t(al[CH_A][a]) << (4 + 3 * i);
			}
			CE[s] = ce;
			AE[s] = ae;
			// A copy: no lerp, no bias or scale, d a register's colour / alpha.
			const bool cCopy = ((ce >> 4) & 0xFFF) == 0xFFF && (ce & 15) < 8 && !(ce & 1) && ((ce >> 16) & 3) == 0 &&
			                   ((ce >> 20) & 3) == 0;
			const bool aCopy = ((ae >> 7) & 0x1FF) == 0x1FF && ((ae >> 4) & 7) < 4 && ((ae >> 16) & 3) == 0 &&
			                   ((ae >> 20) & 3) == 0;
			const int dst[2] = {int((ce >> 22) & 3), int((ae >> 22) & 3)};
			const int from[2] = {cCopy ? int((ce & 15) >> 1) : dst[0], aCopy ? int((ae >> 4) & 7) : dst[1]};
			for (int ch = 0; ch < 2; ch++) {
				for (int x = 0; x < 4; x++)
					if (al[ch][x] == dst[ch]) al[ch][x] = x;
				al[ch][dst[ch]] = from[ch];
			}
		}
	}
	// Liveness: bit 2 * reg + channel, live after each stage.
	uint8_t liveAfter[16];
	{
		uint8_t live = uint8_t(1u << (2 * ((CE[N - 1] >> 22) & 3) + CH_RGB) |
		                       1u << (2 * ((AE[N - 1] >> 22) & 3) + CH_A));
		for (int s = int(N) - 1; s >= 0; s--) {
			liveAfter[s] = live;
			const uint32_t ce = CE[s], ae = AE[s];
			live &= uint8_t(~(1u << (2 * ((ce >> 22) & 3) + CH_RGB)));
			live &= uint8_t(~(1u << (2 * ((ae >> 22) & 3) + CH_A)));
			for (int i = 0; i < 4; i++) {
				uint32_t c = (ce >> (4 * i)) & 15, a = (ae >> (4 + 3 * i)) & 7;
				if (c < 8) live |= uint8_t(1u << (2 * (c >> 1) + (c & 1)));
				if (a < 4) live |= uint8_t(1u << (2 * a + CH_A));
			}
		}
	}
	// Values read whole later: bit 2 * reg + channel, after each stage, read as some stage's d
	// before being overwritten. Inputs a, b, c take a value's low 8 bits, as does the output.
	uint8_t dReadAfter[16];
	{
		uint8_t rd = 0;
		for (int s = int(N) - 1; s >= 0; s--) {
			dReadAfter[s] = rd;
			const uint32_t ce = CE[s], ae = AE[s], dc = ce & 15, da = (ae >> 4) & 7;
			rd &= uint8_t(~(1u << (2 * ((ce >> 22) & 3) + CH_RGB)));
			rd &= uint8_t(~(1u << (2 * ((ae >> 22) & 3) + CH_A)));
			if (dc < 8) rd |= uint8_t(1u << (2 * (dc >> 1) + (dc & 1)));
			if (da < 4) rd |= uint8_t(1u << (2 * da + CH_A));
		}
	}

	TevLoc loc[4][2];
	for (int r = 0; r < 4; r++) {
		const uint32_t ra = rs.bp[BP_TEV_REG + 2 * r], bg = rs.bp[BP_TEV_REG + 2 * r + 1];
		loc[r][CH_RGB] = TevLoc{LOC_CONST, {int16_t(sext11(ra & 0x7FF)), int16_t(sext11((bg >> 12) & 0x7FF)),
		                                    int16_t(sext11(bg & 0x7FF))}};
		loc[r][CH_A] = TevLoc{LOC_CONST, {int16_t(sext11((ra >> 12) & 0x7FF)), 0, 0}};
	}
	int prevOcc[2] = {-1, -1}, bufOcc[2] = {-1, -1};
	// The buffer's initial colour as a constant: set, its value, and whether a value was saved
	// over it.
	bool bufColorSet[2] = {false, false}, bufTouched[2] = {false, false};
	TevSrc bufColor[2];
	int n = 0;  // PICA stages emitted
	int curTex = -1;  // texture pair `tex` holds (-1: white), as genFS keeps it between stages
	static const int k8[8] = {255, 223, 191, 159, 127, 95, 63, 31};
	static const int nc[2] = {3, 1};

	for (uint32_t s = 0; s < N; s++) {
		const uint32_t ce = CE[s], ae = AE[s], ord = t.order[s];
		const uint32_t chan = (ord >> 7) & 7;
		const uint32_t rasSwap = t.swap[ae & 3], texSwap = t.swap[(ae >> 2) & 3];
		if (t.stagePair[s] >= 0) curTex = t.stagePair[s];
		const char* softFail = nullptr;

		// konst
		const uint32_t kc = t.ksel[s] & 31, ka = (t.ksel[s] >> 5) & 31;
		auto kreg = [](uint32_t i, int comp) {  // comp 0-3: r, g, b, a
			const uint32_t ra = rs.kreg[2 * i], bg = rs.kreg[2 * i + 1];
			return int(comp == 0 ? ra & 0xFF : comp == 1 ? (bg >> 12) & 0xFF : comp == 2 ? bg & 0xFF : (ra >> 12) & 0xFF);
		};
		TevSrc konstC, konstA;
		if (kc < 8) konstC = tsConst1(k8[kc]);
		else if (kc >= 12 && kc < 16) konstC = tsConst(kreg(kc - 12, 0), kreg(kc - 12, 1), kreg(kc - 12, 2));
		else if (kc >= 16) konstC = tsConst1(kreg(kc & 3, int((kc - 16) >> 2)));
		else konstC = tsConst1(255);
		if (ka < 8) konstA = tsConst1(k8[ka]);
		else if (ka >= 16) konstA = tsConst1(kreg(ka & 3, int((ka - 16) >> 2)));
		else konstA = tsConst1(255);

		// A texture or vertex colour input through a swap table. comp: 4 colour, 3 alpha.
		auto swapped = [&](uint8_t src, uint32_t swap, int comp) -> TevSrc {
			const int sr = swap & 3, sg = (swap >> 2) & 3, sb = (swap >> 4) & 3, sa = (swap >> 6) & 3;
			if (comp == 3) return tsSrc(src, uint8_t(sa));
			if (sr == 0 && sg == 1 && sb == 2) return tsSrc(src, 4);
			if (sr == sg && sg == sb) return tsSrc(src, uint8_t(sr));
			softFail = "swap table permutes colour";
			return tsSrc(src, 4);
		};
		auto texIn = [&](int comp) -> TevSrc {
			if (curTex < 0) return tsConst1(255);
			if (pairWhite[curTex]) {  // read as a constant, through the swap table
				const int16_t* k = t.pairConst[curTex];
				if (comp == 3) return tsConst1(k[(texSwap >> 6) & 3]);
				return tsConst(k[texSwap & 3], k[(texSwap >> 2) & 3], k[(texSwap >> 4) & 3]);
			}
			return swapped(uint8_t(SRC_PAIR + curTex), texSwap, comp);
		};
		auto rasIn = [&](int comp) -> TevSrc {
			if (chan > 1) {
				if (chan != 7) softFail = "bump alpha (indirect) colour";
				return tsConst1(0);
			}
			// The components read; each comes from the vertex colour (when it carries that part of
			// this channel) or is constant for the draw.
			const int sr = rasSwap & 3, sg = (rasSwap >> 2) & 3, sb = (rasSwap >> 4) & 3, sa = (rasSwap >> 6) & 3;
			const int* cs = comp == 3 ? &sa : nullptr;
			const int rgbc[3] = {sr, sg, sb};
			bool fromVtx = false, isConst = true;
			for (int k = 0; k < (comp == 3 ? 1 : 3); k++) {
				const int c = cs ? *cs : rgbc[k];
				const bool alphaPart = c == 3;
				const bool carried = alphaPart ? int(chan) == t.rasAChan : int(chan) == t.rasRgbChan;
				const bool varying = alphaPart ? t.aVarying[chan] : t.rgbVarying[chan];
				if (carried) fromVtx = true;
				if (carried || varying) isConst = false;
			}
			if (isConst) {
				const int16_t* c = t.rasConst[chan];
				return comp == 3 ? tsConst1(c[sa]) : tsConst(c[sr], c[sg], c[sb]);
			}
			// A specular channel the vertex colour does not carry: black, as it is away from
			// highlights (the other channel's colour would light the model up).
			if (!fromVtx && comp != 3 && t.chanSpec[chan]) return tsConst1(0);
			if (!fromVtx) softFail = "stages read both colour channels";
			return swapped(SRC_PRIMARY, rasSwap, comp);
		};
		bool lost = false;
		// Register reg's channel ch, read as comp (4: colour, 3: alpha replicated).
		auto regIn = [&](int reg, int ch, int comp) -> TevSrc {
			const TevLoc& l = loc[reg][ch];
			switch (l.kind) {
			case LOC_CONST: return ch == CH_A ? tsConst1(l.v[0]) : tsConst(l.v[0], l.v[1], l.v[2]);
			case LOC_PREV: return tsSrc(SRC_PREVIOUS, uint8_t(comp));
			case LOC_BUF: return tsSrc(SRC_BUFFER, uint8_t(comp));
			default: lost = true; return tsConst1(0);
			}
		};
		auto colorIn = [&](uint32_t c) -> TevSrc {
			if (c < 8) return regIn(int(c >> 1), (c & 1) ? CH_A : CH_RGB, (c & 1) ? 3 : 4);
			switch (c) {
			case 8: return texIn(4);
			case 9: return texIn(3);
			case 10: return rasIn(4);
			case 11: return rasIn(3);
			case 12: return tsConst1(255);
			case 13: return tsConst1(128);
			case 14: return konstC;
			default: return tsConst1(0);
			}
		};
		auto alphaIn = [&](uint32_t a) -> TevSrc {
			if (a < 4) return regIn(int(a), CH_A, 3);
			switch (a) {
			case 4: return texIn(3);
			case 5: return rasIn(3);
			case 6: return konstA;
			default: return tsConst1(0);
			}
		};

		// (255 + lerp) * 2, unclamped, read only through its low 8 bits: on the console 510 + 2 lerp
		// wraps to 2 lerp - 2, which water surfaces rely on (the file select's sea and Bianco Hills'
		// river compute their alpha as (1 + a) * 2 for 2a). PICA stages clamp it to 1, which washes
		// the water out white; drawn as 2 lerp (exact for lerp 1-128). The same at scale 1, 255 +
		// lerp wrapping to lerp - 1, is how FLUDD's tank gets its half alpha (drawn as lerp, for
		// lerp 1-255; opaque before). d: the stage's d input.
		auto rasIs255 = [&](int comp) {  // the vertex colour input is 255 for the whole draw
			if (chan > 1) return false;
			const int sw[4] = {int(rasSwap & 3), int((rasSwap >> 2) & 3), int((rasSwap >> 4) & 3), int((rasSwap >> 6) & 3)};
			for (int k = comp == 3 ? 3 : 0; k < (comp == 3 ? 4 : 3); k++) {
				const int c = sw[k];
				if ((c == 3 ? t.aVarying[chan] : t.rgbVarying[chan]) || t.rasConst[chan][c] != 255) return false;
			}
			return true;
		};
		auto wrapD = [&](uint32_t env, int ch, TevSrc d) {
			const uint32_t dArg = ch == CH_A ? (env >> 4) & 7 : env & 15;
			const uint32_t mode = env >> 16 & 0x3F;  // bias, subtract, clamp, scale: only 0 and scale 2
			if ((mode != 0x10 && mode != 0) || (dReadAfter[s] >> (2 * ((env >> 22) & 3) + ch) & 1)) return d;
			if (mode == 0) {  // a lerp that is always 0 leaves 255 unwrapped (a plain pass of d)
				const int n = ch == CH_A ? 1 : 3;
				const TevSrc a = ch == CH_A ? alphaIn((env >> 13) & 7) : colorIn((env >> 12) & 15);
				const TevSrc b = ch == CH_A ? alphaIn((env >> 10) & 7) : colorIn((env >> 8) & 15);
				const TevSrc c = ch == CH_A ? alphaIn((env >> 7) & 7) : colorIn((env >> 4) & 15);
				if ((tsAll(a, n, 0) && (tsAll(b, n, 0) || tsAll(c, n, 0))) || (tsAll(b, n, 0) && tsAll(c, n, 255)))
					return d;
			}
			const bool is255 = tsAll(d, ch == CH_A ? 1 : 3, 255) ||
			                   (ch == CH_A ? dArg == 5 && rasIs255(3) : (dArg == 10 && rasIs255(4)) || (dArg == 11 && rasIs255(3)));
			if (!is255) return d;
			tevLogOnce(mode ? "(255 + x) * 2 wraps: drawn as 2x" : "255 + x wraps: drawn as x", s, N, ce, ae);
			return tsConst1(0);
		};

		// A channel whose result nothing reads is not computed.
		const bool dead[2] = {!(liveAfter[s] >> (2 * ((ce >> 22) & 3) + CH_RGB) & 1),
		                      !(liveAfter[s] >> (2 * ((ae >> 22) & 3) + CH_A) & 1)};
		ChanPlan plan[2];
		memset(plan, 0, sizeof plan);
		if (!dead[CH_RGB])
			plan[CH_RGB] = planChannel(colorIn((ce >> 12) & 15), colorIn((ce >> 8) & 15), colorIn((ce >> 4) & 15),
		                           wrapD(ce, CH_RGB, colorIn(ce & 15)), 3, (ce >> 16) & 3, (ce >> 18) & 1, (ce >> 20) & 3,
		                           (ce >> 19) & 1);
		if (!dead[CH_A] && ((ae >> 16) & 3) == 3 && ((ae >> 20) & 3) < 3) {
			// An alpha compare in the R8 / GR16 / BGR24 modes compares the colour inputs a and b
			// (here by their red): as the A8 mode on those.
			TevSrc ca = colorIn((ce >> 12) & 15), cb = colorIn((ce >> 8) & 15);
			for (TevSrc* x : {&ca, &cb})
				if (!x->k && x->comp == 4) x->comp = 0;
			plan[CH_A] = planChannel(ca, cb, alphaIn((ae >> 7) & 7), alphaIn((ae >> 4) & 7), 1, 3, (ae >> 18) & 1, 3,
			                         (ae >> 19) & 1);
		} else if (!dead[CH_A]) {
			plan[CH_A] = planChannel(alphaIn((ae >> 13) & 7), alphaIn((ae >> 10) & 7), alphaIn((ae >> 7) & 7),
			                         wrapD(ae, CH_A, alphaIn((ae >> 4) & 7)), 1, (ae >> 16) & 3, (ae >> 18) & 1,
			                         (ae >> 20) & 3, (ae >> 19) & 1);
		}
		if (lost) {
			tevLogOnce("register value lost (no room in the combiner buffer)", s, N, ce, ae);
			return false;
		}
		for (int ch = 0; ch < 2; ch++) {
			if (plan[ch].fail) {
				tevLogOnce(plan[ch].fail, s, N, ce, ae);
				return false;
			}
			if (plan[ch].softScale) tevLogOnce("scale 1/2 (drawn at 1)", s, N, ce, ae);
			if (plan[ch].softCompare) tevLogOnce("compare drawn as a ramp", s, N, ce, ae);
		}
		if (softFail) tevLogOnce(softFail, s, N, ce, ae);

		// An operation with two different constants reads one from the combiner buffer's initial
		// colour while the buffer holds it (from PICA stage 1, until a value is saved there), or
		// else loads one into PREVIOUS first: a one-op channel becomes two.
		bool noSave[2] = {false, false};
		for (int ch = 0; ch < 2; ch++) {
			ChanPlan& p = plan[ch];
			for (int k = 0; k < p.nops; k++) {
				TevSrc ks[3];
				int nk = 0;
				for (int j = 0; j < p.op[k].n; j++) {
					if (!p.op[k].s[j].k) continue;
					bool dup = false;
					for (int i = 0; i < nk; i++) dup |= tsSame(ks[i], p.op[k].s[j], nc[ch]);
					if (!dup) ks[nk++] = p.op[k].s[j];
				}
				if (nk < 2) continue;
				// Not while this stage needs the buffer to keep the register in PREVIOUS.
				const int dch = int(ch == CH_RGB ? (ce >> 22) & 3 : (ae >> 22) & 3), po = prevOcc[ch];
				const bool needSave = po >= 0 && dch != po && (liveAfter[s] >> (2 * po + ch) & 1);
				if (nk == 2 && n >= 1 && !bufTouched[ch] && !needSave &&
				    (!bufColorSet[ch] || tsSame(bufColor[ch], ks[0], nc[ch]))) {
					TevSrc b = tsSrc(SRC_BUFFER, uint8_t(ch == CH_RGB ? 4 : 3));
					for (int j = 0; j < p.op[k].n; j++)
						if (p.op[k].s[j].k && tsSame(p.op[k].s[j], ks[0], nc[ch])) p.op[k].s[j] = b;
					bufColor[ch] = ks[0];
					bufColorSet[ch] = true;
					noSave[ch] = true;
					continue;
				}
				if (nk > 2 || k != 0 || p.nops >= kMaxOps) {
					tevLogOnce("too many constants in one stage", s, N, ce, ae);
					return false;
				}
				TevSrc mid = tsSrc(SRC_PREVIOUS, uint8_t(ch == CH_RGB ? 4 : 3));
				mid.mid = true;
				TevOp main = p.op[0];
				for (int j = 0; j < main.n; j++)
					if (main.s[j].k && tsSame(main.s[j], ks[0], nc[ch])) main.s[j] = mid;
				for (int i = p.nops; i > 1; i--) p.op[i] = p.op[i - 1];
				p.op[0] = TevOp{FN_REPLACE, 1, 0, {ks[0]}};
				p.op[1] = main;
				p.nops++;
				break;
			}
		}

		const int dest[2] = {int((ce >> 22) & 3), int((ae >> 22) & 3)};
		// A register copied onto itself (it is in PREVIOUS already) needs no PICA stage, nor does
		// a copy of the register in PREVIOUS that is not read afterwards (PREVIOUS is renamed).
		bool noop[2] = {false, false}, rename[2] = {false, false};
		for (int ch = 0; ch < 2; ch++) {
			const ChanPlan& p = plan[ch];
			const TevSrc& x = p.op[0].s[0];
			const bool copy = !p.folded && p.nops == 1 && p.op[0].func == FN_REPLACE && p.op[0].scale == 0 && !x.k &&
			                  !x.mid && !x.inv && x.src == SRC_PREVIOUS && x.comp == (ch == CH_RGB ? 4 : 3) && prevOcc[ch] >= 0;
			rename[ch] = copy && prevOcc[ch] != dest[ch] && !(liveAfter[s] >> (2 * prevOcc[ch] + ch) & 1);
			noop[ch] = dead[ch] || (copy && prevOcc[ch] == dest[ch]) || rename[ch];
			if (noop[ch]) plan[ch].nops = 0;
		}
		const bool computes[2] = {!plan[CH_RGB].folded && !noop[CH_RGB], !plan[CH_A].folded && !noop[CH_A]};
		// The PICA stages this GX stage takes: the channels' operations end together, the
		// shorter one passing PREVIOUS through first.
		int nst = 0;
		for (int ch = 0; ch < 2; ch++)
			if (computes[ch] && plan[ch].nops > nst) nst = plan[ch].nops;
		if (nst == 0 && (computes[0] || computes[1])) nst = 1;
		const int first[2] = {nst - plan[CH_RGB].nops, nst - plan[CH_A].nops};  // stage of each channel's first op
		// An alpha-only stage (one operation on constants, the vertex colour or textures) goes
		// into the last PICA stage's alpha when that one passes alpha through and nothing needs
		// the alpha it passed.
		bool mergeA = false;
		if (nst == 1 && !computes[CH_RGB] && computes[CH_A] && plan[CH_A].nops == 1 && n >= 1 &&
		    !((st.buf_alpha >> (n - 1)) & 1)) {
			const PicaTevStage& q = st.stage[n - 1];
			const TevOp& o = plan[CH_A].op[0];
			bool srcOk = true, usesK = false, rgbK = false;
			for (int j = 0; j < o.n; j++) {
				const TevSrc& x = o.s[j];
				if (x.k) usesK = true;
				else if (x.mid || x.src == SRC_PREVIOUS || x.src == SRC_BUFFER) srcOk = false;
			}
			for (int j = 0; j < 3; j++) rgbK |= ((q.src_rgb >> (4 * j)) & 15) == SRC_CONSTANT;
			const int po = prevOcc[CH_A];
			const bool keepNone = po < 0 || po == dest[CH_A] || !((liveAfter[s] >> (2 * po + CH_A)) & 1);
			mergeA = srcOk && keepNone && !(usesK && rgbK) && q.src_alpha == SRC_PREVIOUS && q.op_alpha == 0 &&
			         q.func_alpha == FN_REPLACE && q.scale_alpha == 0;
		}
		const int stagesNeeded = mergeA ? 0 : nst;
		if (n + stagesNeeded > PICA_MAX_STAGES) {
			tevLogOnce("more than 6 combiner stages", s, N, ce, ae);
			return false;
		}

		// Values in PREVIOUS that this stage overwrites but later stages read go to the buffer:
		// the stage that produced them (n - 1) updates it, and it shows from stage n + 1 on.
		bool saved[2] = {false, false};
		const int prevBefore[2] = {prevOcc[0], prevOcc[1]};
		for (int ch = 0; ch < 2; ch++) {
			if (!computes[ch]) continue;
			const int r = prevOcc[ch];
			if (r < 0) continue;
			if (dest[ch] != r && (liveAfter[s] >> (2 * r + ch) & 1)) {
				const int b = bufOcc[ch];
				const bool bufFree = b < 0 || b == dest[ch] || !(liveAfter[s] >> (2 * b + ch) & 1);
				if (n < 1 || n - 1 > 3 || !bufFree || noSave[ch]) {
					tevLogOnce("no room to keep a register value", s, N, ce, ae);
					return false;
				}
				if (b >= 0) loc[b][ch].kind = LOC_LOST;
				if (ch == CH_RGB) st.buf_rgb |= uint8_t(1u << (n - 1));
				else st.buf_alpha |= uint8_t(1u << (n - 1));
				loc[r][ch].kind = LOC_BUF;
				bufOcc[ch] = r;
				saved[ch] = true;
				bufTouched[ch] = true;
			} else {
				loc[r][ch].kind = LOC_LOST;
			}
			prevOcc[ch] = -1;
		}
		// With several PICA stages, the later ones' inputs must still be what this GX stage read:
		// the buffer only of a channel not saved to now. PREVIOUS read there, of a channel an
		// earlier one overwrites, is read from the buffer instead: saved there by the stage
		// before (n - 1), it shows from stage n + 1 on.
		if (nst > 1) {
			bool bufRead[2] = {false, false};  // the buffer's present value, read by a later operation
			for (int ch = 0; ch < 2; ch++)
				for (int k = 0; k < plan[ch].nops; k++) {
					if (first[ch] + k < 1) continue;
					const TevOp& o = plan[ch].op[k];
					for (int j = 0; j < o.n; j++)
						if (!o.s[j].k && !o.s[j].mid && o.s[j].src == SRC_BUFFER) bufRead[srcChannel(o.s[j])] = true;
				}
			for (int ch = 0; ch < 2; ch++)
				for (int k = 0; k < plan[ch].nops; k++) {
					const int w = first[ch] + k;
					if (w < 1) continue;
					TevOp& o = plan[ch].op[k];
					for (int j = 0; j < o.n; j++) {
						TevSrc& x = o.s[j];
						if (x.k || x.mid) continue;
						const int xc = srcChannel(x);
						if (x.src == SRC_BUFFER && saved[xc]) {
							tevLogOnce("value overwritten between two combiner stages", s, N, ce, ae);
							return false;
						}
						if (x.src != SRC_PREVIOUS || !plan[xc].nops || first[xc] >= w) continue;
						const int r = prevBefore[xc];
						if (!saved[xc]) {
							const int b = bufOcc[xc];
							const bool bufFree = b < 0 || b == r || b == dest[xc] || !(liveAfter[s] >> (2 * b + xc) & 1);
							if (r < 0 || n < 1 || n - 1 > 3 || !bufFree || bufRead[xc] || noSave[xc]) {
								tevLogOnce("value overwritten between two combiner stages", s, N, ce, ae);
								return false;
							}
							if (b >= 0 && b != r) loc[b][xc].kind = LOC_LOST;
							if (xc == CH_RGB) st.buf_rgb |= uint8_t(1u << (n - 1));
							else st.buf_alpha |= uint8_t(1u << (n - 1));
							if (loc[r][xc].kind == LOC_PREV || loc[r][xc].kind == LOC_LOST) loc[r][xc].kind = LOC_BUF;
							bufOcc[xc] = r;
							saved[xc] = true;
							bufTouched[xc] = true;
						}
						x.src = SRC_BUFFER;
					}
				}
		}

		auto opRgb = [](const TevSrc& x) -> uint32_t {
			static const uint8_t k[5] = {0x4, 0x8, 0xC, 0x2, 0x0};
			return (x.k ? 0u : k[x.comp]) | (x.inv ? 1u : 0u);
		};
		auto opA = [](const TevSrc& x) -> uint32_t {
			static const uint8_t k[4] = {0x2, 0x4, 0x6, 0x0};
			return (x.k ? 0u : k[x.comp > 3 ? 3 : x.comp]) | (x.inv ? 1u : 0u);
		};
		// Emits the PICA stage(s).
		for (int w = 0; w < nst; w++) {
			PicaTevStage& ps = mergeA ? st.stage[n - 1] : st.stage[n++];
			const PicaTevStage kept = ps;
			if (!mergeA) memset(&ps, 0, sizeof ps);
			int16_t kv[4] = {0, 0, 0, 0};
			for (int ch = 0; ch < 2; ch++) {
				const ChanPlan& p = plan[ch];
				const TevOp* o = nullptr;
				if (computes[ch] && w >= first[ch]) o = &p.op[w - first[ch]];
				uint32_t srcs = SRC_PREVIOUS, ops = 0;
				uint8_t func = FN_REPLACE, scl = 0;
				if (o) {
					srcs = 0;
					for (int j = 0; j < 3; j++) {
						const TevSrc& x = j < o->n ? o->s[j] : o->s[0];
						uint32_t src = x.k ? SRC_CONSTANT : x.src;
						if (src >= SRC_PAIR) {  // a texture: its unit, given on first use
							const int pr = int(src - SRC_PAIR);
							if (unitOfPair[pr] < 0) {
								if (t.nUnits == PICA_MAX_TEX) {
									tevLogOnce("more than 3 textures sampled", s, N, ce, ae);
									return false;
								}
								unitOfPair[pr] = t.nUnits;
								t.unitPair[t.nUnits++] = pr;
							}
							src = SRC_TEX0 + uint32_t(unitOfPair[pr]);
						}
						srcs |= src << (4 * j);
						ops |= (ch == CH_RGB ? opRgb(x) : opA(x)) << (4 * j);
						if (x.k) {
							if (ch == CH_RGB) memcpy(kv, x.v, sizeof x.v);
							else kv[3] = x.v[0];
						}
					}
					func = o->func;
					scl = o->scale;
				}
				if (ch == CH_RGB) {
					ps.src_rgb = uint16_t(srcs);
					ps.op_rgb = uint16_t(ops);
					ps.func_rgb = func;
					ps.scale_rgb = scl;
				} else {
					ps.src_alpha = uint16_t(srcs);
					ps.op_alpha = uint16_t(ops);
					ps.func_alpha = func;
					ps.scale_alpha = scl;
				}
			}
			ps.color = uint32_t(clampByte(kv[0])) | uint32_t(clampByte(kv[1])) << 8 |
			           uint32_t(clampByte(kv[2])) << 16 | uint32_t(clampByte(kv[3])) << 24;
			if (mergeA) {  // the colour half stays as it was
				ps.src_rgb = kept.src_rgb;
				ps.op_rgb = kept.op_rgb;
				ps.func_rgb = kept.func_rgb;
				ps.scale_rgb = kept.scale_rgb;
				ps.color = (kept.color & 0x00FFFFFFu) | (ps.color & 0xFF000000u);
			}
		}
		// Where the stage's results live now.
		for (int ch = 0; ch < 2; ch++) {
			const int r = dest[ch];
			if (rename[ch]) {
				loc[prevOcc[ch]][ch].kind = LOC_LOST;
				if (bufOcc[ch] == r) bufOcc[ch] = -1;
				loc[r][ch].kind = LOC_PREV;
				prevOcc[ch] = r;
			}
			if (noop[ch]) continue;
			if (bufOcc[ch] == r) bufOcc[ch] = -1;
			if (computes[ch]) {
				loc[r][ch].kind = LOC_PREV;
				prevOcc[ch] = r;
			} else {
				if (prevOcc[ch] == r) prevOcc[ch] = -1;
				loc[r][ch] = TevLoc{LOC_CONST, {plan[ch].fv[0], plan[ch].fv[1], plan[ch].fv[2]}};
			}
		}
	}

	// The output: the last stage's colour and alpha registers, moved into PREVIOUS if needed.
	const int outReg[2] = {int((CE[N - 1] >> 22) & 3), int((AE[N - 1] >> 22) & 3)};
	// A constant output goes into the last stage when that stage passes its channel through.
	if (n > 0) {
		PicaTevStage& last = st.stage[n - 1];
		for (int ch = 0; ch < 2; ch++) {
			const TevLoc& l = loc[outReg[ch]][ch];
			if (prevOcc[ch] == outReg[ch] || l.kind != LOC_CONST) continue;
			uint16_t& src = ch == CH_RGB ? last.src_rgb : last.src_alpha;
			const uint16_t opv = ch == CH_RGB ? last.op_rgb : last.op_alpha;
			const uint8_t fn = ch == CH_RGB ? last.func_rgb : last.func_alpha, sc = ch == CH_RGB ? last.scale_rgb : last.scale_alpha;
			// A computed alpha there is not read after the last stage: the constant replaces it,
			// unless the stage's colour reads its constant's alpha.
			bool rgbReadsKA = false;
			for (int j = 0; j < 3; j++)
				rgbReadsKA |= ((last.src_rgb >> (4 * j)) & 15) == SRC_CONSTANT && ((last.op_rgb >> (4 * j)) & 14) == 2;
			const bool passes = src == SRC_PREVIOUS && opv == 0 && fn == FN_REPLACE && sc == 0;
			if (!passes && (ch != CH_A || rgbReadsKA)) continue;
			if (!passes) {
				last.op_alpha = 0;
				last.func_alpha = FN_REPLACE;
				last.scale_alpha = 0;
			}
			src = SRC_CONSTANT;
			if (ch == CH_RGB)
				last.color = (last.color & 0xFF000000u) | uint32_t(clampByte(l.v[0])) | uint32_t(clampByte(l.v[1])) << 8 |
				             uint32_t(clampByte(l.v[2])) << 16;
			else
				last.color = (last.color & 0x00FFFFFFu) | uint32_t(clampByte(l.v[0])) << 24;
			prevOcc[ch] = outReg[ch];
		}
	}
	if (n == 0 || prevOcc[CH_RGB] != outReg[CH_RGB] || prevOcc[CH_A] != outReg[CH_A]) {
		if (n == PICA_MAX_STAGES) {
			tevLogOnce("more than 6 combiner stages", N - 1, N, CE[N - 1], AE[N - 1]);
			return false;
		}
		PicaTevStage& ps = st.stage[n++];
		memset(&ps, 0, sizeof ps);
		int16_t kv[4] = {0, 0, 0, 0};
		for (int ch = 0; ch < 2; ch++) {
			const TevLoc& l = loc[outReg[ch]][ch];
			uint8_t src = SRC_PREVIOUS;
			if (l.kind == LOC_LOST) {
				tevLogOnce("output value lost", N - 1, N, CE[N - 1], AE[N - 1]);
				return false;
			}
			if (l.kind == LOC_BUF) src = SRC_BUFFER;
			if (l.kind == LOC_CONST) {
				src = SRC_CONSTANT;
				if (ch == CH_RGB) memcpy(kv, l.v, sizeof l.v);
				else kv[3] = l.v[0];
			}
			if (ch == CH_RGB) ps.src_rgb = src;
			else ps.src_alpha = src;
		}
		ps.color = uint32_t(clampByte(kv[0])) | uint32_t(clampByte(kv[1])) << 8 | uint32_t(clampByte(kv[2])) << 16 |
		           uint32_t(clampByte(kv[3])) << 24;
	}
	if (bufColorSet[CH_RGB])
		st.buf_color |= uint32_t(clampByte(bufColor[CH_RGB].v[0])) | uint32_t(clampByte(bufColor[CH_RGB].v[1])) << 8 |
		                uint32_t(clampByte(bufColor[CH_RGB].v[2])) << 16;
	if (bufColorSet[CH_A]) st.buf_color |= uint32_t(clampByte(bufColor[CH_A].v[0])) << 24;
	st.nstages = uint8_t(n);
	return true;
}

static void resetTev(PicaState& st, TevSetup& t) {
	memset(st.stage, 0, sizeof st.stage);
	st.buf_rgb = st.buf_alpha = 0;
	st.buf_color = 0;
	st.nstages = 0;
	t.nUnits = 0;
}

static int konstScalar(uint32_t kc);

// foldConstantStep's answer per TEV setup: whether the step folds and translates, the colour stages
// after it (the only part of the setup it changes) and the textures it leaves unread. Keyed by a
// hash of the setup as readTev and the texture lookups left it (pairMinA included), the white pairs,
// and the konst and TEV registers the trial translation reads. Two ways a set, the newer first: the
// Plaza has about 45 candidate draws a frame, and a 64-slot table lost about 10 of them every frame.
struct FoldMemo {
	uint64_t key;  // 0: empty
	bool fold;
	uint32_t colorEnv[16];
	bool unread[kMaxPairs];
};
static constexpr uint32_t kFoldMemoSets = 128;
static FoldMemo s_foldMemo[kFoldMemoSets][2];

// Whether foldConstantStep (below) can fold anything: a mask's compare step whose konst and the
// mask's lowest alpha make it the same everywhere (foldConstantStep's own first checks). Asked before
// its memo's key is hashed: while the goop is partly on (most frames in a goop stage) no step is
// constant, and the key (the whole TevSetup hashed, ~700 bytes, each translation) went unused:
// 37 of 465 a frame now get that far in Delfino Plaza.
static bool foldMayApply(const TevSetup& t) {
	for (uint32_t s0 = 0; s0 < t.numStages; s0++) {
		const uint32_t ce = t.colorEnv[s0];
		const int pm = t.stagePair[s0];
		if (((ce >> 16) & 3) != 3 || (ce >> 18) & 1 || pm < 0 || (ce & 0xFFFF) != 0x9ECF) continue;
		if (t.swap[(t.alphaEnv[s0] >> 2) & 3] != 0xE4) continue;
		const int k = konstScalar(t.ksel[s0] & 31);
		if (k >= 255 || (k >= 0 && t.pairMinA[pm] > k)) return true;
	}
	return false;
}

// A mask's step that is the same everywhere, folded: a stage compares a texture's alpha with a
// konst (REG = TA > K ? 1 : 0), which with K 255 is 0 everywhere and with K below the texture's
// lowest alpha 1. The stage becomes that constant, and pairs left unread are marked in unread:
// the mask itself, and a texture every stage weights by the side that is then 0 (lerp(tex, x, REG)
// with REG 1, lerp(x, tex, REG) with REG 0), its alpha, if read, replaced by the next stage's.
// Mario's goop and the Piantas' (Bianco Hills): four textures, two of them unread while the goop
// is all on or all off. False (t unchanged) when there is no such step.
static bool foldConstantStep(TevSetup& t, bool unread[kMaxPairs]) {
	for (uint32_t s0 = 0; s0 < t.numStages; s0++) {
		const uint32_t ce = t.colorEnv[s0];
		const int pm = t.stagePair[s0];
		if (((ce >> 16) & 3) != 3 || (ce >> 18) & 1 || pm < 0) continue;  // compare, greater than
		if ((ce & 0xFFFF) != 0x9ECF) continue;                             // texa > konst ? one : zero
		if (t.swap[(t.alphaEnv[s0] >> 2) & 3] != 0xE4) continue;          // texa: the texture's own alpha
		const int k = konstScalar(t.ksel[s0] & 31);
		if (k < 0) continue;
		const int v = k >= 255 ? 0 : t.pairMinA[pm] > k ? 1 : -1;
		if (v < 0) continue;
		const uint32_t reg = (ce >> 22) & 3, regIn = reg ? 2 * reg : 0;
		t.colorEnv[s0] = reg << 22 | 0x08FFF0 | (v ? 0xC : 0xF);  // REG = one or zero
		bool any = false;
		for (int p = 0; p < t.nPairs; p++) {
			bool seen = false, ok = true, regLive = false;
			for (uint32_t s = 0; s < t.numStages && ok; s++) {
				const uint32_t c = t.colorEnv[s], a = t.alphaEnv[s];
				if (t.stagePair[s] == p) {
					seen = true;
					const uint32_t ia = (c >> 12) & 15, ib = (c >> 8) & 15, ic = (c >> 4) & 15, id = c & 15;
					const bool texA = ia == 8 || ia == 9, texB = ib == 8 || ib == 9;
					if (id == 8 || id == 9 || ic == 8 || ic == 9 || ((c >> 16) & 3) == 3) ok = false;
					else if (texA || texB) ok = regLive && ic == regIn && !(texA && texB) && (texA ? v == 1 : v == 0);
					const uint32_t aa = (a >> 13) & 7, ab = (a >> 10) & 7, ac = (a >> 7) & 7, ad = (a >> 4) & 7;
					if (ok && (aa == 4 || ab == 4 || ac == 4 || ad == 4)) {  // its alpha: overwritten next
						const uint32_t dst = (a >> 22) & 3;
						if (s + 1 >= t.numStages) {
							ok = false;
						} else {
							const uint32_t c2 = t.colorEnv[s + 1], a2 = t.alphaEnv[s + 1];
							bool readsDst = ((a2 >> 22) & 3) != dst;
							for (int i = 0; i < 4; i++) {
								readsDst |= ((a2 >> (4 + 3 * i)) & 7) == dst;
								readsDst |= ((c2 >> (4 * i)) & 15) == 2 * dst + 1;
							}
							if (readsDst) ok = false;
						}
					}
				}
				if (((c >> 22) & 3) == reg) regLive = s == s0;  // the step's register, from s0 until written over
			}
			unread[p] = seen && ok;
			any |= unread[p];
		}
		if (any) return true;
		t.colorEnv[s0] = ce;
	}
	return false;
}

// translateTev, and when the setup cannot be expressed, approximations of it, in order: scale
// 1/2 drawn at 1; past three textures, one of them read as white; the first k stages in full
// and the rest passing the colour through (keeping their alpha, then not), for the largest k.
static bool translateTevFallback(TevSetup& tev, const bool pwhite[kMaxPairs], PicaState& st) {
	if (translateTev(tev, pwhite, st)) return true;
	const TevSetup full = tev;
	bool ok = false;
	s_tevHalfExact = false;
	resetTev(st, tev);
	if (translateTev(tev, pwhite, st)) {
		tevLogOnce("scale 1/2 drawn at 1 (stages)", 0, full.numStages, full.colorEnv[0], full.alphaEnv[0]);
		ok = true;
	}
	bool white[kMaxPairs];
	memcpy(white, pwhite, sizeof white);
	int nTex = 0;
	for (int p = 0; p < full.nPairs; p++) nTex += !pwhite[p];
	// Past three textures, one read as its average colour (pairConst): small ones first (lighting
	// ramps, up to 32x32), then trailing stages dropped, then any texture (an EFB copy last).
	int order[kMaxPairs], nOrder = 0;
	for (int p = 0; p < full.nPairs; p++)
		if (!pwhite[p]) order[nOrder++] = p;
	std::sort(order, order + nOrder, [&](int a, int b) {
		const uint32_t sa = full.pairTexels[a] ? full.pairTexels[a] : ~0u, sb = full.pairTexels[b] ? full.pairTexels[b] : ~0u;
		return sa != sb ? sa < sb : a > b;
	});
	// Selectors: pairs a compare reads, or a lerp's factor between two inputs. Averaged, they
	// would pick one side everywhere (often the dark one); they read as white instead.
	bool selector[kMaxPairs] = {};
	for (uint32_t s = 0; s < full.numStages; s++) {
		const int pr = full.stagePair[s];
		if (pr < 0) continue;
		const uint32_t ce = full.colorEnv[s], ae = full.alphaEnv[s];
		const uint32_t ca = (ce >> 12) & 15, cb = (ce >> 8) & 15, cc = (ce >> 4) & 15;
		const uint32_t aa = (ae >> 13) & 7, ab = (ae >> 10) & 7, ac = (ae >> 7) & 7;
		if (((ce >> 16) & 3) == 3 && (ca == 8 || ca == 9 || cb == 8 || cb == 9)) selector[pr] = true;
		if (((ae >> 16) & 3) == 3 && (aa == 4 || ab == 4)) selector[pr] = true;
		if ((cc == 8 || cc == 9) && ca != 15 && cb != 15 && ca != cb) selector[pr] = true;
		if (ac == 4 && aa != 7 && ab != 7 && aa != ab) selector[pr] = true;
	}
	// small: intensity textures (ramps, detail) up to 32x32, not selectors; else any texture.
	auto averaged = [&](bool small) {
		for (int i = 0; i < nOrder && !ok && nTex > PICA_MAX_TEX; i++) {
			const int p = order[i];
			const bool intensity = full.pairFmt[p] <= 3;
			if (small && !(intensity && !selector[p] && full.pairTexels[p] && full.pairTexels[p] <= 1024)) continue;
			white[p] = true;
			tev = full;
			if (selector[p])
				for (int c = 0; c < 4; c++) tev.pairConst[p][c] = 255;
			resetTev(st, tev);
			if ((ok = translateTev(tev, white, st)))
				tevLogOnce(selector[p] ? "drawn with a texture read as white" : "drawn with a texture read as its average",
				           uint32_t(p), full.numStages, full.colorEnv[0], full.alphaEnv[0]);
			else
				white[p] = false;
		}
	};
	averaged(true);
	// The first k stages in full, the rest passing a register through. Which register: one
	// holding colour from a colour texture (not an intensity ramp or mask) as the first k stages
	// leave it, the material's output register first, then the latest written; else the output
	// register, else the one the k-th stage writes.
	const uint32_t outC = (full.colorEnv[full.numStages - 1] >> 22) & 3, outA = (full.alphaEnv[full.numStages - 1] >> 22) & 3;
	for (int k = int(full.numStages) - 1; k >= 1 && !ok; k--) {
		bool coloured[4] = {false, false, false, false};
		int lastWrite[4] = {-1, -1, -1, -1};
		for (int s = 0; s < k; s++) {
			const uint32_t ce = full.colorEnv[s];
			const int pr = full.stagePair[s];
			bool c = false;
			for (int in = 0; in < 4; in++) {
				const uint32_t v = (ce >> (4 * in)) & 15;
				if (v < 8) c |= coloured[v >> 1];
				else if (v == 8 && pr >= 0 && !white[pr] && full.pairFmt[pr] > 3) c = true;
			}
			const int d = int((ce >> 22) & 3);
			coloured[d] = c;
			lastWrite[d] = s;
		}
		uint32_t cand[6];
		int nc = 0;
		if (coloured[outC]) cand[nc++] = outC;
		for (int n = 0; n < 4; n++) {  // the other coloured registers, latest written first
			int best = -1;
			for (int r = 0; r < 4; r++) {
				bool used = false;
				for (int q = 0; q < nc; q++) used |= cand[q] == uint32_t(r);
				if (!used && coloured[r] && (best < 0 || lastWrite[r] > lastWrite[best])) best = r;
			}
			if (best >= 0) cand[nc++] = uint32_t(best);
		}
		if (!nc) {
			cand[nc++] = outC;
			const uint32_t lc = (full.colorEnv[k - 1] >> 22) & 3;
			if (lc != outC) cand[nc++] = lc;
		}
		for (int ci = 0; ci < nc && !ok; ci++) {
			for (int keepAlpha = 1; keepAlpha >= 0 && !ok; keepAlpha--) {
				tev = full;
				const uint32_t keepC = cand[ci], keepA = keepAlpha ? outA : (full.alphaEnv[k - 1] >> 22) & 3;
				for (uint32_t s = uint32_t(k); s < full.numStages; s++) {
					tev.colorEnv[s] = 0x08FFF0 | 2 * keepC;
					if (!keepAlpha) tev.alphaEnv[s] = 0x08FF80 | keepA << 4;
				}
				resetTev(st, tev);
				if ((ok = translateTev(tev, white, st)))
					tevLogOnce(keepAlpha ? "drawn with the colour of its first stages" : "drawn with its first stages only",
					           uint32_t(k), full.numStages, full.colorEnv[0], full.alphaEnv[0]);
			}
		}
	}
	averaged(false);
	s_tevHalfExact = true;
	if (ok) {
		memcpy(tev.colorEnv, full.colorEnv, sizeof tev.colorEnv);  // as the game set them, for the dump
		memcpy(tev.alphaEnv, full.alphaEnv, sizeof tev.alphaEnv);
	}
	return ok;
}

// The setup checked against GX's arithmetic (gx3ds_tevsym.cpp, tevSymError) and, when the
// translation is off by more than kTevSymAccept, compiled through its algebra (tevSymCompile);
// the more accurate one is drawn. The decision is kept per setup with its constants left out
// (tevStructKey) but for which registers are past 0-255: later setups that differ only there
// (colours animated every frame) reuse the translation without a check, or compile with the
// variant chosen, without the search.
static const int kTevSymAccept = 24, kTevSymMargin = 8;  // thousandths (as tevSymError)
static SlabMap<uint64_t, int8_t> s_tevSymChoice;  // structure -> variant (-1: the translation)

static uint64_t tevStructKey(const TevSetup& t, const bool pwhite[kMaxPairs]) {
	uint64_t h = 1469598103934665603ull;
	auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
	mix(t.numStages);
	for (uint32_t s = 0; s < t.numStages; s++) {
		mix(t.colorEnv[s]);
		mix(t.alphaEnv[s]);
		mix(t.order[s]);
		mix(t.ksel[s]);
	}
	for (int i = 0; i < 4; i++) mix(t.swap[i]);
	uint32_t flags = 0;
	for (int p = 0; p < t.nPairs; p++) flags |= uint32_t(pwhite[p]) << p;
	for (int c = 0; c < 2; c++)
		flags |= uint32_t(t.rgbVarying[c] | t.aVarying[c] << 1 | t.chanSpec[c] << 2) << (8 + 4 * c);
	// Which TEV registers hold a component outside 0-255 (GX's signed 11 bits): the translation clamps
	// its operations at 0 and 1 where GX does not, so it can be exact for a structure's in-range
	// colours and off for over-range ones (#193: a Pianta's skin, C0 = 350 360 340, took the choice
	// other Piantas' in-range colours made on an earlier stage, and came out neon).
	uint32_t over = 0;
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++) {
			const int v = tevRegComp(r, c);
			over |= uint32_t(v < 0 || v > 255) << r;
		}
	mix(flags | uint32_t(t.nPairs) << 16 | uint32_t(t.rasRgbChan) << 20 | uint32_t(t.rasAChan) << 22 | over << 24);
	return h;
}

static void tevSymImprove(TevSetup& tev, const bool pwhite[kMaxPairs], PicaState& st, bool& translated) {
	tev.symErrOld = tev.symErrNew = -1;
	tev.symUsed = false;
	if (tev.numStages < 2 || tev.nPairs > kTevSymPairs) return;
	TevSymIn in;
	memset(&in, 0, sizeof in);
	in.numStages = int(tev.numStages);
	for (uint32_t s = 0; s < tev.numStages; s++) {
		in.ce[s] = tev.colorEnv[s];
		in.ae[s] = tev.alphaEnv[s];
		in.order[s] = tev.order[s];
		in.ksel[s] = tev.ksel[s];
		in.stagePair[s] = tev.stagePair[s];
	}
	for (int i = 0; i < 4; i++) in.swap[i] = uint8_t(tev.swap[i]);
	for (int r = 0; r < 4; r++) {
		const uint32_t ra = rs.bp[BP_TEV_REG + 2 * r], bg = rs.bp[BP_TEV_REG + 2 * r + 1];
		in.reg[r][0] = int16_t(sext11(ra & 0x7FF));
		in.reg[r][1] = int16_t(sext11((bg >> 12) & 0x7FF));
		in.reg[r][2] = int16_t(sext11(bg & 0x7FF));
		in.reg[r][3] = int16_t(sext11((ra >> 12) & 0x7FF));
		const uint32_t ka = rs.kreg[2 * r], kb = rs.kreg[2 * r + 1];
		in.konst[r][0] = uint8_t(ka & 0xFF);
		in.konst[r][1] = uint8_t((kb >> 12) & 0xFF);
		in.konst[r][2] = uint8_t(kb & 0xFF);
		in.konst[r][3] = uint8_t((ka >> 12) & 0xFF);
	}
	in.nPairs = tev.nPairs;
	for (int p = 0; p < tev.nPairs; p++) {
		in.pairConst[p] = pwhite[p];
		for (int c = 0; c < 4; c++) in.pairValue[p][c] = tev.pairConst[p][c];
	}
	in.rasRgbChan = tev.rasRgbChan;
	in.rasAChan = tev.rasAChan;
	for (int c = 0; c < 2; c++) {
		in.rgbVarying[c] = tev.rgbVarying[c];
		in.aVarying[c] = tev.aVarying[c];
		in.chanSpec[c] = tev.chanSpec[c];
		for (int k = 0; k < 4; k++) in.rasConst[c][k] = tev.rasConst[c][k];
	}
	TevSymOut out;
	auto adopt = [&] {
		memcpy(st.stage, out.stage, sizeof st.stage);
		st.nstages = uint8_t(out.nstages);
		st.buf_rgb = out.buf_rgb;
		st.buf_alpha = out.buf_alpha;
		st.buf_color = out.buf_color;
		tev.nUnits = out.nUnits;
		for (int u = 0; u < PICA_MAX_TEX; u++) tev.unitPair[u] = u < out.nUnits ? out.unitPair[u] : 0;
		translated = true;
		tev.symUsed = true;
		s_tevSymUsed++;
	};
	// A setup holding a register past 0-255 is never drawn translated on another draw's word: the
	// translation clamps where GX does not, and a check can pass for one draw's colours and fail for
	// the next ones' (#238: a Boo almost faded out passed with the clamp, and every Boo of its
	// structure, the pink ones' 600 270 220 included, was then drawn clamped, washed out).
	bool over = false;
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++) over |= in.reg[r][c] < 0 || in.reg[r][c] > 255;
	const uint64_t key = tevStructKey(tev, pwhite);
	auto it = s_tevSymChoice.find(key);
	const int known = it != s_tevSymChoice.end() ? it->second : -2;  // -2: none yet
	if (known == -1 && !over) return;
	if (known >= 0 && tevSymCompileChoice(in, known, out)) {
		adopt();
		return;
	}
	// A translation found good enough for a setup the structure's choice does not settle (registers
	// past 0-255, or a variant that does not fit these colours) is kept for these exact registers.
	uint64_t keyExact = key;
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++)
			keyExact = (keyExact ^ (uint64_t(uint16_t(in.reg[r][c])) << 8 | in.konst[r][c])) * 1099511628211ull;
	if ((over || known >= 0) && s_tevSymChoice.find(keyExact) != s_tevSymChoice.end()) return;
	TevSymOut old;
	memset(&old, 0, sizeof old);
	memcpy(old.stage, st.stage, sizeof old.stage);
	old.nstages = st.nstages;
	old.buf_rgb = st.buf_rgb;
	old.buf_alpha = st.buf_alpha;
	old.buf_color = st.buf_color;
	old.nUnits = tev.nUnits;
	for (int u = 0; u < PICA_MAX_TEX; u++) old.unitPair[u] = tev.unitPair[u];
	const int eOld = translated ? tevSymError(in, old) : 1 << 14;
	s_tevSymChecks++;
	tev.symErrOld = int16_t(eOld);
	int choice = -1;
	if (eOld > kTevSymAccept) {
		int eNew;
		s_tevSymCompiles++;
		if (tevSymCompile(in, out, &eNew, &choice) && eNew + kTevSymMargin < eOld) {
			tev.symErrNew = int16_t(eNew);
			adopt();
		} else {
			choice = -1;
		}
	}
	// Kept for the structure: a compile's variant, or the translation for an in-range setup with no
	// variant chosen yet; any other translation for these exact registers only.
	if (s_tevSymChoice.size() >= 4096) s_tevSymChoice.clear();
	s_tevSymChoice[choice < 0 && (over || known >= 0) ? keyExact : key] = int8_t(choice);
}

// THP movies (THPPlayer's THPGXYuv2RgbSetup) convert Y, U, V textures to RGB through signed,
// unclamped TEV intermediates, which PICA stages (clamped to 0..1) cannot hold. Per component,
// the setup computes out = y + off + cu * u + cv * v (off, cu, cv from C0 and konst 0-1; green
// through the alpha channel); here d = off + cu * u + cv * v is built as 0.5 + d / 2 from two
// interpolations whose endpoints stay in range, and applied as two halves with ADD_SIGNED
// (same-sign steps, so the clamp in between is harmless).
static bool isThpSetup(const TevSetup& t) {
	return t.numStages == 4 && (t.colorEnv[0] & 0xFFFF) == 0xF8E2 && (t.colorEnv[1] & 0xFFFF) == 0xF8E0 &&
	       (t.colorEnv[2] & 0xFFFF) == 0xF8C0 && (t.colorEnv[3] & 0xFFFF) == 0x10EF && t.stagePair[0] >= 0 &&
	       t.stagePair[1] >= 0 && t.stagePair[2] >= 0 && t.stagePair[0] != t.stagePair[1] &&
	       t.stagePair[1] != t.stagePair[2] && t.stagePair[0] != t.stagePair[2];
}

static void translateThp(TevSetup& t, PicaState& st) {
	// Units 0-2: U, V, Y (the textures of stages 0-2).
	t.nUnits = 3;
	for (int u = 0; u < 3; u++) t.unitPair[u] = t.stagePair[u];
	auto kc = [](uint32_t i, int comp) {  // konst i, comp 0-3: r, g, b, a (0..1)
		const uint32_t ra = rs.kreg[2 * i], bg = rs.kreg[2 * i + 1];
		return float(comp == 0 ? ra & 0xFF : comp == 1 ? (bg >> 12) & 0xFF : comp == 2 ? bg & 0xFF : (ra >> 12) & 0xFF) /
		       255.f;
	};
	const uint32_t ra = rs.bp[BP_TEV_REG + 2], bg = rs.bp[BP_TEV_REG + 3];  // C0
	const float c0r = sext11(ra & 0x7FF) / 255.f, c0b = sext11(bg & 0x7FF) / 255.f, a0 = sext11((ra >> 12) & 0x7FF) / 255.f;
	const float off[3] = {2 * c0r, a0, 2 * c0b};
	const float cu[3] = {2 * kc(0, 0), -kc(0, 3), 2 * kc(0, 2)};
	const float cv[3] = {2 * kc(1, 0), -kc(1, 3), 2 * kc(1, 2)};
	uint8_t duLo[3], duHi[3], evLo[3], evHi[3];
	auto byte = [](float x) { return clampByte(int(x * 255.f + 0.5f)); };
	for (int i = 0; i < 3; i++) {
		const float beta = off[i] / 2 + 0.25f * cu[i];
		duLo[i] = byte(0.5f - 0.25f * cu[i]);
		duHi[i] = byte(0.5f + 0.25f * cu[i]);
		evLo[i] = byte(0.5f + beta);
		evHi[i] = byte(0.5f + beta + 0.5f * cv[i]);
	}
	auto rgb = [](const uint8_t c[3]) { return uint32_t(c[0]) | uint32_t(c[1]) << 8 | uint32_t(c[2]) << 16; };
	const uint8_t texU = SRC_TEX0, texV = SRC_TEX0 + 1, texY = SRC_TEX0 + 2;
	auto stage = [&](int i, uint8_t func, uint8_t s0, uint8_t s1, uint8_t s2, uint32_t color) {
		PicaTevStage& ps = st.stage[i];
		memset(&ps, 0, sizeof ps);
		ps.src_rgb = uint16_t(s0 | s1 << 4 | s2 << 8);
		ps.func_rgb = func;
		ps.src_alpha = SRC_CONSTANT;  // the setup's alpha is 0
		ps.func_alpha = FN_REPLACE;
		ps.color = color;
	};
	// 0-1: E = interpolate(evLo, evHi, v), kept in the buffer (from stage 3).
	stage(0, FN_REPLACE, SRC_CONSTANT, 0, 0, rgb(evLo));
	stage(1, FN_INTERPOLATE, SRC_CONSTANT, SRC_PREVIOUS, texV, rgb(evHi));
	// 2: D_u = interpolate(duLo, duHi, u), duLo from the buffer's initial colour.
	stage(2, FN_INTERPOLATE, SRC_CONSTANT, SRC_BUFFER, texU, rgb(duHi));
	// 3: 0.5 + d / 2 = D_u + E - 0.5, kept in the buffer (from stage 5).
	stage(3, FN_ADD_SIGNED, SRC_PREVIOUS, SRC_BUFFER, 0, 0);
	// 4-5: y + d / 2, then + d / 2.
	stage(4, FN_ADD_SIGNED, texY, SRC_PREVIOUS, 0, 0);
	stage(5, FN_ADD_SIGNED, SRC_PREVIOUS, SRC_BUFFER, 0, 0);
	st.nstages = 6;
	st.buf_rgb = uint8_t(1u << 1 | 1u << 3);
	st.buf_alpha = 0;
	st.buf_color = rgb(duLo);
}

// A movie on a surface: THP's four conversion stages (as isThpSetup) followed by the material's
// own stages (Delfino Plaza's warp gates, TModelGate: the movie inside the gate's shape, from a
// frame texture and a mask; 7 stages and 5 textures). The conversion alone takes all six PICA
// stages and all three textures, so the fallback dropped the stages after it, and with them the
// mask's alpha that the gate's alpha compare reads: the gates were invisible. Here the frame is
// converted to RGB on the CPU (thpRgbTexture) and the four stages become one that samples it,
// placed where the material first reads or writes PREV (the gate's frame and mask stages first,
// so that its last stage finds the movie in PREV and the two in the buffer).
static bool isThpPrefix(const TevSetup& t) {
	if (t.numStages <= 4) return false;
	TevSetup h = t;
	h.numStages = 4;
	if (!isThpSetup(h)) return false;
	for (int s = 0; s < 4; s++)  // the conversion writes PREV only, through swap table 0
		if (((t.colorEnv[s] >> 22) & 3) || ((t.alphaEnv[s] >> 22) & 3) || (t.alphaEnv[s] & 15)) return false;
	if (((t.alphaEnv[3] >> 4) & 0xFFF) != 0xFFF) return false;  // ... and alpha 0
	for (uint32_t s = 4; s < t.numStages; s++)
		for (int k = 0; k < 3; k++)
			if (t.stagePair[s] >= 0 && t.stagePair[s] == t.stagePair[k]) return false;
	return true;
}

// The frame of the planes isThpPrefix's stages read, as an RGB texture the size of the Y plane:
// out = y + off + cu * u + cv * v per component (as translateThp), clamped. Converted when the
// planes or the constants change, once a frame at most; the last few frames' textures are kept
// (the player's three texture sets take turns). A small movie's frame (Delfino Plaza's gates) comes
// converted on the decoder's side (thp_3ds.cpp) when the constants fit Y2R's formula: then it
// is only copied in, at its own size in the texture's corner.
struct ThpRgb {
	const uint8_t* y;
	uint64_t hash;
	uint32_t frame, pw, ph;
	uint32_t gen;  // the decoder's picture copied in (RgbVer::id), 0: converted here
	PicaTex* tex;
};
static ThpRgb s_thpRgb[4];
static std::vector<uint8_t> s_thpPlane[3], s_thpOut;

// The decoder's RGB pictures by Y plane (s_mdLock). The player frees a plane set once the game has
// drawn it for the last time, while the render side draws those frames up to a frame later; with the
// decoder no longer waiting for it, a set's next picture can come before the render side has drawn
// the last (the gates' frames jumping ahead and back on a New 3DS). So each picture keeps the first
// game frame that may draw it, and a set keeps its pictures until the render side is past them: it
// draws the newest its frame may show. That frame is set on the game's core, in the game's own order
// (GX3DS_MovieRgbShow): the game draws only the set on display, never a freed one, so its draws of the
// old picture all came before the set was freed and those of the new one come after the decode
// thread has it back, both there. (The retrace that switches sets comes from a timer, anywhere in a
// frame; the GX thread's count of frames can be most of one behind the game's.)
struct RgbVer {
	const uint16_t* buf;
	uint32_t from, w, h, ver, id;
	bool shown;  // from set (until then no frame draws it)
};
struct MovieRgb {
	const void* y;
	RgbVer v[4];  // oldest first
	uint32_t n, used;
};
static MovieRgb s_mrgb[4];
static uint32_t s_mrgbUse, s_mrgbId;
static uint16_t* s_mrgbBuf[16];  // the decoder's buffers
static uint32_t s_mrgbBytes[16];
static uint16_t s_mrgbCoef[8];  // Y2R-form coefficients of the last gate material seen
static uint32_t s_mrgbVer;      // their version, 0: none (or not in Y2R's form)
static MovieRgb* mrgbFind(const void* y) {
	for (MovieRgb& m : s_mrgb)
		if (m.y && m.y == y) return &m;
	return nullptr;
}
static void mrgbPrune(MovieRgb& m) {  // pictures every frame still to be drawn is past
	const uint32_t r = s_rDone.load() + 1;
	while (m.n >= 2 && m.v[1].shown && int32_t(r - m.v[1].from) >= 0) {
		memmove(&m.v[0], &m.v[1], (m.n - 1) * sizeof m.v[0]);
		m.n--;
	}
}
extern "C" uint32_t GX3DS_MovieRgbCoeffs(uint16_t c[8]) {
	MdLock l;
	memcpy(c, s_mrgbCoef, sizeof s_mrgbCoef);
	return s_mrgbVer;
}
// Decoder side: a buffer no picture still to be drawn uses (null: none).
extern "C" uint16_t* GX3DS_MovieRgbBuffer(uint32_t bytes) {
	MdLock l;
	for (MovieRgb& m : s_mrgb) mrgbPrune(m);
	for (int i = 0; i < 16; i++) {
		bool held = false;
		for (const MovieRgb& m : s_mrgb)
			for (uint32_t k = 0; k < m.n; k++) held = held || m.v[k].buf == s_mrgbBuf[i];
		if (held) continue;
		if (s_mrgbBuf[i] && s_mrgbBytes[i] >= bytes) return s_mrgbBuf[i];
		free(s_mrgbBuf[i]);
		s_mrgbBuf[i] = static_cast<uint16_t*>(malloc(bytes));
		s_mrgbBytes[i] = s_mrgbBuf[i] ? bytes : 0;
		return s_mrgbBuf[i];
	}
	return nullptr;
}
// Decoder side: buf holds y's set's new picture, handed back to the player now.
extern "C" void GX3DS_MovieRgbPublish(const void* y, const uint16_t* buf, uint32_t w, uint32_t h, uint32_t ver) {
	MdLock l;
	MovieRgb* m = mrgbFind(y);
	if (!m) {
		m = &s_mrgb[0];
		for (MovieRgb& c : s_mrgb)
			if (!c.y || c.used < m->used) m = &c;
		*m = MovieRgb{};
		m->y = y;
	}
	m->used = ++s_mrgbUse;
	mrgbPrune(*m);
	if (m->n == 4) memmove(&m->v[0], &m->v[1], 3 * sizeof m->v[0]), m->n--;
	m->v[m->n++] = RgbVer{buf, 0, w, h, ver, ++s_mrgbId, false};
}
uint32_t gameFrameRecording();
// Game's core, the decode thread having y's set back: its new picture is drawn from the next frame
// the game records (this one's draws of the set, if any, were before it was freed).
extern "C" void GX3DS_MovieRgbShow(const void* y) {
	const uint32_t from = gameFrameRecording() + 1;
	MdLock l;
	if (MovieRgb* m = mrgbFind(y))
		for (uint32_t k = 0; k < m->n; k++)
			if (!m->v[k].shown) m->v[k].from = from, m->v[k].shown = true;
}
extern "C" void GX3DS_MovieRgbForget(void) {
	MdLock l;
	for (MovieRgb& m : s_mrgb) m = MovieRgb{};
}
// The conversion's constants as Y2R coefficients (2.8 fixed-point factors per unit of Y, U and V;
// 11.5 offsets; R = trunc(Y + r_V V + 0.75 + r_offset), as libctru's y2r.h): false when they do not
// fit its form (R without U, B without V, G with both subtracted).
static bool y2rCoeffs(const float off[3], const float cu[3], const float cv[3], uint16_t c[8]) {
	auto fac = [](float f, uint16_t& o) {
		const long v = lroundf(f * 256.f);
		o = uint16_t(v);
		return v >= 0 && v < 1024;
	};
	auto offs = [](float f, uint16_t& o) {  // (+0.5 - 0.75: rounded where Y2R truncates after its 0.75)
		const long v = lroundf((f * 255.f - 0.25f) * 32.f);
		o = uint16_t(int16_t(v));
		return v > -32768 && v < 32768;
	};
	if (fabsf(cu[0]) > 1e-4f || fabsf(cv[2]) > 1e-4f) return false;
	c[0] = 256;
	return fac(cv[0], c[1]) && fac(-cv[1], c[2]) && fac(-cu[1], c[3]) && fac(cu[2], c[4]) && offs(off[0], c[5]) &&
	       offs(off[1], c[6]) && offs(off[2], c[7]);
}
static PicaTex* thpRgbTexture(const TevSetup& t) {
	const int map[3] = {t.pairMap[t.stagePair[0]], t.pairMap[t.stagePair[1]], t.pairMap[t.stagePair[2]]};  // U, V, Y
	const uint8_t* src[3];
	uint32_t w[3], h[3];
	for (int i = 0; i < 3; i++) {
		const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map[i])];
		src[i] = rs.texImage[map[i]];
		w[i] = (img0 & 0x3FF) + 1;
		h[i] = ((img0 >> 10) & 0x3FF) + 1;
		if (!src[i] || ((img0 >> 20) & 15) != 1) return nullptr;  // I8 planes
		if (moviePlane(src[i])) movieWantGx(src[i]);  // (read here on the CPU: the decoder writes the game's plane)
	}
	const uint32_t ra = rs.bp[BP_TEV_REG + 2], bg = rs.bp[BP_TEV_REG + 3];  // C0
	const uint32_t konst[4] = {rs.kreg[0], rs.kreg[1], rs.kreg[2], rs.kreg[3]};
	ThpRgb* e = nullptr;
	for (ThpRgb& c : s_thpRgb)
		if (c.tex && c.y == src[2]) e = &c;
	if (e && e->frame == s_rFrames) return e->tex;
	auto kc = [&](uint32_t i, int comp) {  // konst i, comp 0-3: r, g, b, a (0..1)
		const uint32_t kra = konst[2 * i], kbg = konst[2 * i + 1];
		return float(comp == 0 ? kra & 0xFF : comp == 1 ? (kbg >> 12) & 0xFF : comp == 2 ? kbg & 0xFF : (kra >> 12) & 0xFF) /
		       255.f;
	};
	const float c0r = sext11(ra & 0x7FF) / 255.f, c0b = sext11(bg & 0x7FF) / 255.f, a0 = sext11((ra >> 12) & 0x7FF) / 255.f;
	const float off[3] = {2 * c0r, a0, 2 * c0b};
	const float cu[3] = {2 * kc(0, 0), -kc(0, 3), 2 * kc(0, 2)};
	const float cv[3] = {2 * kc(1, 0), -kc(1, 3), 2 * kc(1, 2)};
	const uint32_t pw = pow2Side(w[2], kMaxThpSide), ph = pow2Side(h[2], kMaxThpSide);
	auto entry = [&]() -> ThpRgb* {  // e, or the least recently used, with a pw x ph texture
		if (!e) {
			e = &s_thpRgb[0];
			for (ThpRgb& c : s_thpRgb)
				if (!c.tex || c.frame < e->frame) e = &c;
		}
		if (e->tex && (e->pw != pw || e->ph != ph)) {
			s_texBytes -= pica_tex_bytes(e->tex);
			pica_tex_free(e->tex);
			e->tex = nullptr;
		}
		if (!e->tex) {
			e->tex = pica_tex_create_fmt(pw, ph, PICA_TF_RGB565);
			if (!e->tex) return nullptr;
			s_texBytes += pica_tex_bytes(e->tex);
		}
		e->y = src[2];
		e->frame = s_rFrames;
		e->pw = pw;
		e->ph = ph;
		return e;
	};
	{
		MdLock l;
		uint16_t c[8];
		if (!y2rCoeffs(off, cu, cv, c)) {
			s_mrgbVer = 0;
		} else if (!s_mrgbVer || memcmp(c, s_mrgbCoef, sizeof c) != 0) {
			memcpy(s_mrgbCoef, c, sizeof c);
			static uint32_t ver;
			s_mrgbVer = ++ver;
		}
		const MovieRgb* mr = mrgbFind(src[2]);
		const RgbVer* m = nullptr;  // the newest picture this frame may show
		if (mr)
			for (uint32_t k = 0; k < mr->n; k++)
				if (mr->v[k].shown && int32_t(s_rFrames + 1 - mr->v[k].from) >= 0) m = &mr->v[k];
		if (m && m->ver == s_mrgbVer && m->w == w[2] && m->h == h[2] && m->w <= pw && m->h <= ph) {
			if (e && e->gen == m->id && e->pw == pw && e->ph == ph) {
				e->frame = s_rFrames;
				return e->tex;
			}
			if (!entry()) return nullptr;
			// The decoder's blocks have rows from the bottom: the image's last row
			// first, at the texture's row ph - h from the bottom, so image row 0 is the top one, where a
			// full texture has it.
			uint16_t* d = static_cast<uint16_t*>(pica_tex_data(e->tex));
			if (!d) return nullptr;
			const uint32_t iw = m->w, ih = m->h;
			if (iw == pw) {
				memcpy(d + size_t(ph - ih) * pw, m->buf, size_t(iw) * ih * 2);
			} else {  // (block rows of iw / 8 blocks into rows of pw / 8)
				for (uint32_t by = 0; by < ih / 8; by++)
					memcpy(d + (size_t((ph - ih) / 8 + by) * (pw / 8)) * 64, m->buf + size_t(by) * (iw / 8) * 64,
					       size_t(iw / 8) * 128);
			}
			auto at = [&](uint32_t x, uint32_t y) -> uint16_t& {  // image (x, y)
				const uint32_t ry = ph - 1 - y;
				return d[((ry >> 3) * (pw >> 3) + (x >> 3)) * 64 + morton8(x & 7, ry & 7)];
			};
			// The row and column past the image repeat its last (bilinear filtering at the edge reads them).
			if (iw < pw)
				for (uint32_t y = 0; y < ih; y++) at(iw, y) = at(iw - 1, y);
			if (ih < ph)
				for (uint32_t x = 0; x < std::min(iw + 1, pw); x++) at(x, ih) = at(std::min(x, iw - 1), ih - 1);
			pica_tex_set_uv_scale(e->tex, iw == pw && ih == ph ? 0.f : float(iw) / pw, iw == pw && ih == ph ? 0.f : float(ih) / ph);
			pica_tex_written(e->tex);
			e->gen = m->id;
			e->hash = 0;
			s_texUploads++;
			return e->tex;
		}
	}
	uint64_t hash = hashBytes(konst, sizeof konst) ^ (uint64_t(ra) << 32 | bg);
	for (int i = 0; i < 3; i++) hash = hash * 0x100000001B3ull ^ hashBytes(src[i], texLevelBytes(1, w[i], h[i]));
	if (e && !e->gen && e->hash == hash && e->pw == pw && e->ph == ph) {
		e->frame = s_rFrames;
		return e->tex;
	}
	if (!entry()) return nullptr;
	e->hash = hash;
	e->gen = 0;
	for (int i = 0; i < 3; i++) {
		s_thpPlane[i].resize(size_t(w[i]) * h[i] * 4);
		decodeTexture(src[i], 1, w[i], h[i], nullptr, 0, s_thpPlane[i].data());
	}
	// Per component, the u and v terms by texel value (with the offset and rounding in the u
	// table), in 1/255 units: out = y + tu[u] + tv[v].
	int16_t tu[3][256], tv[3][256];
	for (int c = 0; c < 3; c++)
		for (int i = 0; i < 256; i++) {
			tu[c][i] = int16_t(lroundf((off[c] + cu[c] * (i / 255.f)) * 255.f));
			tv[c][i] = int16_t(lroundf(cv[c] * (i / 255.f) * 255.f));
		}
	s_thpOut.resize(size_t(pw) * ph * 4);
	uint32_t lastSy = ~0u;
	for (uint32_t y = 0; y < ph; y++) {
		uint8_t* row = &s_thpOut[size_t(y) * pw * 4];
		const uint32_t sy = y * h[2] / ph;
		if (sy == lastSy) {  // the power-of-two height repeats a row
			memcpy(row, row - pw * 4, pw * 4);
			continue;
		}
		lastSy = sy;
		const uint8_t* yr = &s_thpPlane[2][size_t(sy) * w[2] * 4];
		const uint8_t* ur = &s_thpPlane[0][size_t(sy * h[0] / h[2]) * w[0] * 4];
		const uint8_t* vr = &s_thpPlane[1][size_t(sy * h[1] / h[2]) * w[1] * 4];
		for (uint32_t x = 0; x < pw; x++) {
			const uint32_t sx = x * w[2] / pw;
			const int Y = yr[sx * 4], U = ur[(sx * w[0] / w[2]) * 4], V = vr[(sx * w[1] / w[2]) * 4];
			uint8_t* o = row + x * 4;
			for (int c = 0; c < 3; c++) o[c] = clampByte(Y + tu[c][U] + tv[c][V]);
			o[3] = 255;
		}
	}
	pica_tex_set_uv_scale(e->tex, 0.f, 0.f);  // (stretched to fill it)
	pica_tex_upload(e->tex, s_thpOut.data());
	s_texUploads++;
	return e->tex;
}

// isThpPrefix's stages with the conversion as one stage sampling the RGB frame through the Y
// plane's pair (its texture made the frame by the caller).
static void thpPrefixToTexture(TevSetup& t) {
	const TevSetup o = t;
	uint32_t at = 4;  // the first stage that reads or writes PREV
	for (; at < o.numStages; at++) {
		const uint32_t ce = o.colorEnv[at], ae = o.alphaEnv[at];
		bool prev = ((ce >> 22) & 3) == 0 || ((ae >> 22) & 3) == 0;
		for (int i = 0; i < 4; i++) prev |= ((ce >> (4 * i)) & 15) <= 1 || ((ae >> (4 + 3 * i)) & 7) == 0;
		if (prev) break;
	}
	uint32_t n = 0;
	auto put = [&](uint32_t s) {
		t.colorEnv[n] = o.colorEnv[s];
		t.alphaEnv[n] = o.alphaEnv[s];
		t.order[n] = o.order[s];
		t.ksel[n] = o.ksel[s];
		t.stagePair[n] = o.stagePair[s];
		t.srcStage[n] = o.srcStage[s];
		n++;
	};
	for (uint32_t s = 4; s < at; s++) put(s);
	t.colorEnv[n] = 0x88FFF;  // PREV.rgb = TEXC, clamped
	t.alphaEnv[n] = 0x8FFF0;  // PREV.a = 0
	t.order[n] = (o.order[2] & 0x3F) | 1u << 6 | 7u << 7;  // the Y plane's map and coordinate, no colour channel
	t.ksel[n] = o.ksel[2];
	t.stagePair[n] = o.stagePair[2];
	t.srcStage[n] = o.srcStage[2];
	n++;
	for (uint32_t s = at; s < o.numStages; s++) put(s);
	t.numStages = n;
	t.movieGate = true;
	t.pairFmt[o.stagePair[2]] = 6;  // a colour texture now (RGBA8 for the fallback's choices)
}

// The goop stamp (TPollutionCounterLayer::drawTexStamp, initGXforStamp): a texel of the stamp's
// shape counts where the height map lies strictly between two registers,
//   0: A_k = h > A_x ? 1 : 0   1: P.a = A_y > h ? A_k : 0   2: P = (stamp rgb or 1, stamp a * P.a)
// with h the height map's alpha. The generic translation runs out of stages and draws each
// compare as a 32x ramp, which leaves a stamp at one or two height steps nearly transparent
// (spraying cleans nothing). Here both compares run side by side, h - A_x in the colour half and
// A_y - h in the alpha half, each a full 256x ramp (one step saturates).
static bool isStampSetup(const TevSetup& t) {
	if (t.numStages != 3 || t.stagePair[0] < 0 || t.stagePair[0] != t.stagePair[1] || t.stagePair[2] < 0 ||
	    t.stagePair[2] == t.stagePair[0] || (t.swap[0] & 0xFF) != 0xE4)
		return false;
	auto f = [](uint32_t e, int lo, int n) { return (e >> lo) & ((1u << n) - 1); };
	const uint32_t a0 = t.alphaEnv[0], a1 = t.alphaEnv[1], a2 = t.alphaEnv[2], c2 = t.colorEnv[2];
	for (int s = 0; s < 3; s++)
		if (f(t.alphaEnv[s], 0, 4) != 0) return false;  // swap table 0 for both
	// 0: d 0, a TEXA, b A_x, c KONST (1), A8 greater, into A_k.
	const uint32_t k = f(a0, 22, 2), x = f(a0, 10, 3);
	if (f(a0, 4, 3) != 7 || f(a0, 13, 3) != 4 || x < 1 || x > 3 || f(a0, 7, 3) != 6 || f(t.ksel[0], 5, 5) != 0 ||
	    f(a0, 16, 2) != 3 || (f(a0, 20, 2) << 1 | f(a0, 18, 1)) != 6 || k == 0)
		return false;
	// 1: d 0, a A_y, b TEXA, c A_k, A8 greater, into PREV.
	const uint32_t y = f(a1, 13, 3);
	if (f(a1, 4, 3) != 7 || f(a1, 10, 3) != 4 || y < 1 || y > 3 || y == k || f(a1, 7, 3) != k || f(a1, 16, 2) != 3 ||
	    (f(a1, 20, 2) << 1 | f(a1, 18, 1)) != 6 || f(a1, 22, 2) != 0)
		return false;
	// 2: alpha TEXA * APREV, colour TEXC or ONE, into PREV.
	const bool mul = (f(a2, 10, 3) == 4 && f(a2, 7, 3) == 0) || (f(a2, 10, 3) == 0 && f(a2, 7, 3) == 4);
	if (f(a2, 4, 3) != 7 || f(a2, 13, 3) != 7 || !mul || f(a2, 16, 3) != 0 || f(a2, 20, 2) != 0 || f(a2, 22, 2) != 0)
		return false;
	const uint32_t ca = f(c2, 12, 4);
	return (c2 & 0xFFF) == 0xFFF && (ca == 8 || ca == 12) && f(c2, 16, 3) == 0 && f(c2, 20, 2) == 0 &&
	       f(c2, 22, 2) == 0;
}

static void translateStamp(TevSetup& t, PicaState& st) {
	// Units 0, 1: the height map, the stamp.
	t.nUnits = 2;
	t.unitPair[0] = t.stagePair[0];
	t.unitPair[1] = t.stagePair[2];
	auto regA = [](uint32_t r) { return clampByte(sext11((rs.bp[BP_TEV_REG + 2 * r] >> 12) & 0x7FF)); };
	const uint32_t ax = regA((t.alphaEnv[0] >> 10) & 7), ay = regA((t.alphaEnv[1] >> 13) & 7);
	const bool white = ((t.colorEnv[2] >> 12) & 15) == 12;
	const uint8_t hmap = SRC_TEX0, stamp = SRC_TEX0 + 1;
	enum : uint16_t { OPC_ALPHA = 2, OPA_RED = 2 };
	auto stage = [&](int i) -> PicaTevStage& {
		PicaTevStage& ps = st.stage[i];
		memset(&ps, 0, sizeof ps);
		return ps;
	};
	// 0: (h - A_x) * 4 in rgb, (A_y - h) * 4 in alpha.
	PicaTevStage& s0 = stage(0);
	s0.src_rgb = uint16_t(hmap | SRC_CONSTANT << 4);
	s0.op_rgb = OPC_ALPHA;
	s0.func_rgb = FN_SUBTRACT;
	s0.scale_rgb = 2;
	s0.src_alpha = uint16_t(SRC_CONSTANT | hmap << 4);
	s0.func_alpha = FN_SUBTRACT;
	s0.scale_alpha = 2;
	s0.color = ax | ax << 8 | ax << 16 | ay << 24;
	// 1-2: doubled and scaled by 4, twice: 256x, one height step saturates.
	for (int i = 1; i <= 2; i++) {
		PicaTevStage& s = stage(i);
		s.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
		s.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
		s.func_rgb = s.func_alpha = FN_ADD;
		s.scale_rgb = s.scale_alpha = 2;
	}
	// 3: the stamp's colour; both conditions.
	PicaTevStage& s3 = stage(3);
	s3.src_rgb = white ? SRC_CONSTANT : stamp;
	s3.color = white ? 0xFFFFFFu : 0;
	s3.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s3.op_alpha = uint16_t(OPA_RED);
	s3.func_alpha = FN_MODULATE;
	// 4: times the stamp's alpha.
	PicaTevStage& s4 = stage(4);
	s4.src_rgb = SRC_PREVIOUS;
	s4.src_alpha = uint16_t(SRC_PREVIOUS | stamp << 4);
	s4.func_alpha = FN_MODULATE;
	st.nstages = 5;
	st.buf_rgb = st.buf_alpha = 0;
	st.buf_color = 0;
}

// The file select's sea (a plane in its stage's model, over the sea's own colour): alpha
// ((RASA + T1A * T0A) * 2), unclamped, then times RASA, with RASA 255. GX keeps the 510 + Lx of
// stage 1 (Lx = 2 T0A T1A, the lerp at scale 2) in an 11-bit register and stage 2 reads it as c
// through its low 8 bits (as Dolphin's TEV, verified against it): W = Lx - 2, or 254 + Lx for Lx
// 0-1. The sparkle texture is mostly 0, so the plane is white where it is 0 at level 0 (near the
// shore, in streaks) and clear where its smaller levels average it above 0 (out to the horizon).
// PICA stages clamp, so the general translation draws it white everywhere (or as 2 Lx, clear
// everywhere); here the wrap is a step built from saturating stages:
//   Lx; m = [Lx >= 2] from 256 (Lx - 1); W = m ? Lx - 2 : Lx + 254; alpha = W * RASA.
// Colour: (RASC + C1 * C0) * 2, clamped (C0 from stage 0), exact.
static bool isSeaWrapSetup(const TevSetup& t) {
	auto low = [](uint32_t env) { return env & 0xFFFFF0; };  // the swap selects left out
	if (t.numStages != 3 || t.colorEnv[0] != 0x08FFF2 || low(t.alphaEnv[0]) != 0x08FFC0 || t.colorEnv[1] != 0x18F40A ||
	    low(t.alphaEnv[1]) != 0x10F050 || (t.colorEnv[2] & 0xFFFFFF) != 0x00FFF0 || low(t.alphaEnv[2]) != 0x00F470)
		return false;
	if (t.stagePair[0] < 0 || t.stagePair[1] < 0) return false;
	// The rasterized colour: channel 0 in stages 1-2, unswizzled, its alpha the material's 255.
	for (int s = 1; s <= 2; s++)
		if (((t.order[s] >> 7) & 7) != 0 || t.swap[t.alphaEnv[s] & 3] != 0xE4) return false;
	return !t.aVarying[0] && t.rasConst[0][3] == 255;
}

static void translateSeaWrap(TevSetup& t, PicaState& st) {
	const bool one = t.stagePair[0] == t.stagePair[1];
	t.nUnits = one ? 1 : 2;
	t.unitPair[0] = t.stagePair[0];
	t.unitPair[1] = t.stagePair[1];
	const uint8_t tex0 = SRC_TEX0, tex1 = one ? SRC_TEX0 : SRC_TEX0 + 1;
	enum : uint16_t { OPC_ALPHA = 2, OPA_RED = 2 };
	// C1 * C0 at stage 1's scale 2, as GX rounds it (C0 clamped by stage 0, C1 read as 8 bits).
	auto reg = [](int r, int comp) {  // comp 0-2: r, g, b
		const uint32_t ra = rs.bp[BP_TEV_REG + 2 * r], bg = rs.bp[BP_TEV_REG + 2 * r + 1];
		return sext11(comp == 0 ? ra & 0x7FF : comp == 1 ? (bg >> 12) & 0x7FF : bg & 0x7FF);
	};
	uint32_t k = 0;
	for (int c = 0; c < 3; c++) {
		const int c0 = clampByte(reg(1, c)), c1 = reg(2, c) & 255;
		k |= uint32_t(clampByte((c1 * (c0 + (c0 >> 7)) * 2 + 128) >> 8)) << (8 * c);
	}
	auto stage = [&](int i) -> PicaTevStage& {
		PicaTevStage& ps = st.stage[i];
		memset(&ps, 0, sizeof ps);
		return ps;
	};
	// 0: Lx = 2 T0A T1A in both halves (the alpha kept in the buffer for stage 2).
	PicaTevStage& s0 = stage(0);
	s0.src_rgb = uint16_t(tex0 | tex1 << 4);
	s0.op_rgb = uint16_t(OPC_ALPHA | OPC_ALPHA << 4);
	s0.src_alpha = uint16_t(tex0 | tex1 << 4);
	s0.func_rgb = s0.func_alpha = FN_MODULATE;
	s0.scale_rgb = s0.scale_alpha = 1;
	// 1: (Lx - 1) * 4; Lx + 254 (kept in the buffer for stage 4).
	PicaTevStage& s1 = stage(1);
	s1.src_rgb = uint16_t(SRC_PREVIOUS | SRC_CONSTANT << 4);
	s1.func_rgb = FN_SUBTRACT;
	s1.scale_rgb = 2;
	s1.src_alpha = uint16_t(SRC_PREVIOUS | SRC_CONSTANT << 4);
	s1.func_alpha = FN_ADD;
	s1.color = 0x010101u | 254u << 24;
	// 2: (Lx - 1) * 32; Lx - 2 (Lx from the buffer).
	PicaTevStage& s2 = stage(2);
	s2.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s2.func_rgb = FN_ADD;
	s2.scale_rgb = 2;
	s2.src_alpha = uint16_t(SRC_BUFFER | SRC_CONSTANT << 4);
	s2.func_alpha = FN_SUBTRACT;
	s2.color = 2u << 24;
	// 3: m = (Lx - 1) * 256, saturated: 0 for Lx 0-1, 1 from 2.
	PicaTevStage& s3 = stage(3);
	s3.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s3.func_rgb = FN_ADD;
	s3.scale_rgb = 2;
	s3.src_alpha = SRC_PREVIOUS;
	s3.func_alpha = FN_REPLACE;
	// 4: W = m ? Lx - 2 : Lx + 254; colour RASC * 2.
	PicaTevStage& s4 = stage(4);
	s4.src_alpha = uint16_t(SRC_PREVIOUS | SRC_BUFFER << 4 | SRC_PREVIOUS << 8);
	s4.op_alpha = uint16_t(OPA_RED << 8);
	s4.func_alpha = FN_INTERPOLATE;
	s4.src_rgb = uint16_t(SRC_PRIMARY | SRC_PRIMARY << 4);
	s4.func_rgb = FN_ADD;
	// 5: alpha W * RASA; colour + C1 * C0.
	PicaTevStage& s5 = stage(5);
	s5.src_rgb = uint16_t(SRC_PREVIOUS | SRC_CONSTANT << 4);
	s5.func_rgb = FN_ADD;
	s5.color = k;
	s5.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PRIMARY << 4);
	s5.func_alpha = FN_MODULATE;
	st.nstages = 6;
	st.buf_rgb = 0;
	st.buf_alpha = uint8_t(1u << 0 | 1u << 1);
	st.buf_color = 0;
}

// The goop on the ground (the map M, I8, at texel for texel, and the goop's colour texture T):
// stage 0 M + (A0 > M ? C0 : 0), compare R8_GT, unclamped; stage 1 that times T; on some stages
// (Bianco Hills) a stage 2 times the lit colour; alpha (M + 128) / 2, tested >= 128, so the goop is
// where M >= 128 and its rim where M is under A0 (160). GX reads a, b and c through their low
// 8 bits (as Dolphin's TEV): Noki Bay's C0 (207, 216, 260) is added as (207, 216, 4), and stage 1
// reads the rim's M + C0, 335-420, wrapped: (M - 49, M - 40, M + 4), about 0.4 T, a dark edge.
// PICA stages clamp, so the general translation drew it at T or brighter, a bright line round
// every patch. Here, exact for M >= 128 (all that passes the test): each channel of C0 that wraps
// there (C0 >= 128 after the mask) subtracted as 256 - C0, the rest added; the compare a step from
// saturating stages, 256 (A0 - M):
//   R = M + Cadd - Csub; s = [M < A0]; colour = (s ? R : M) T (times the lit colour); alpha M.
static bool isGoopRimSetup(const TevSetup& t) {
	auto low = [](uint32_t env) { return env & 0xFFFFF0; };  // the swap selects left out
	if ((t.numStages != 2 && t.numStages != 3) || (t.colorEnv[0] & 0xFFFFFF) != 0x033928 ||
	    low(t.alphaEnv[0]) != 0x00FFC0 || (t.colorEnv[1] & 0xFFFFFF) != 0x00F08F || low(t.alphaEnv[1]) != 0x31FF80)
		return false;
	if (t.stagePair[0] < 0 || t.stagePair[1] < 0 || t.stagePair[0] == t.stagePair[1]) return false;
	for (int s = 0; s < 2; s++)
		if (t.swap[(t.alphaEnv[s] >> 2) & 3] != 0xE4) return false;  // the textures unswizzled
	// Stage 2: CPREV times RASC (colour channel 0, unswizzled), clamped, alpha as it is; no texture.
	if (t.numStages == 3 && ((t.colorEnv[2] & 0xFFFFFF) != 0x08FA0F || low(t.alphaEnv[2]) != 0x00FF80 ||
	                         ((t.order[2] >> 7) & 7) != 0 || t.swap[t.alphaEnv[2] & 3] != 0xE4))
		return false;
	return true;
}

static void translateGoopRim(TevSetup& t, PicaState& st) {
	const bool lit = t.numStages == 3;
	t.nUnits = 2;
	t.unitPair[0] = t.stagePair[0];
	t.unitPair[1] = t.stagePair[1];
	enum : uint16_t { OPC_ALPHA = 2 };
	const uint32_t ra = rs.bp[BP_TEV_REG + 2], bg = rs.bp[BP_TEV_REG + 3];  // C0 (and A0)
	const int c0[3] = {int(ra & 0xFF), int((bg >> 12) & 0xFF), int(bg & 0xFF)};  // as GX reads c: 8 bits
	const int a0 = int((ra >> 12) & 0xFF);
	uint32_t add = 0, sub = 0;
	for (int c = 0; c < 3; c++) {
		// (Wraps for every M from 128 at C0 >= 128, for none under 97; between, for part: taken as
		// wrapping from 112.)
		if (c0[c] >= 112) sub |= uint32_t(256 - c0[c]) << (8 * c);
		else add |= uint32_t(c0[c]) << (8 * c);
	}
	auto stage = [&](int i) -> PicaTevStage& {
		PicaTevStage& ps = st.stage[i];
		memset(&ps, 0, sizeof ps);
		return ps;
	};
	const uint8_t tex0 = SRC_TEX0, tex1 = SRC_TEX0 + 1;
	// 0: M + Cadd; (A0 - M) * 4.
	PicaTevStage& s0 = stage(0);
	s0.src_rgb = uint16_t(tex0 | SRC_CONSTANT << 4);
	s0.func_rgb = FN_ADD;
	s0.src_alpha = uint16_t(SRC_CONSTANT | tex0 << 4);
	s0.func_alpha = FN_SUBTRACT;
	s0.scale_alpha = 2;
	s0.color = add | uint32_t(a0) << 24;
	// 1: R = that - Csub; (A0 - M) * 32.
	PicaTevStage& s1 = stage(1);
	s1.src_rgb = uint16_t(SRC_PREVIOUS | SRC_CONSTANT << 4);
	s1.func_rgb = FN_SUBTRACT;
	s1.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s1.func_alpha = FN_ADD;
	s1.scale_alpha = 2;
	s1.color = sub;
	// 2: R kept; s = (A0 - M) * 256, saturated: 1 for M under A0, 0 from it.
	PicaTevStage& s2 = stage(2);
	s2.src_rgb = SRC_PREVIOUS;
	s2.func_rgb = FN_REPLACE;
	s2.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s2.func_alpha = FN_ADD;
	s2.scale_alpha = 2;
	// 3: s ? R : M; alpha M.
	PicaTevStage& s3 = stage(3);
	s3.src_rgb = uint16_t(SRC_PREVIOUS | tex0 << 4 | SRC_PREVIOUS << 8);
	s3.op_rgb = uint16_t(OPC_ALPHA << 8);
	s3.func_rgb = FN_INTERPOLATE;
	s3.src_alpha = tex0;
	s3.func_alpha = FN_REPLACE;
	// 4: times T; 5: times the lit colour.
	PicaTevStage& s4 = stage(4);
	s4.src_rgb = uint16_t(SRC_PREVIOUS | tex1 << 4);
	s4.func_rgb = FN_MODULATE;
	s4.src_alpha = SRC_PREVIOUS;
	s4.func_alpha = FN_REPLACE;
	if (lit) {
		PicaTevStage& s5 = stage(5);
		s5.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PRIMARY << 4);
		s5.func_rgb = FN_MODULATE;
		s5.src_alpha = SRC_PREVIOUS;
		s5.func_alpha = FN_REPLACE;
	}
	st.nstages = lit ? 6 : 5;
	st.buf_rgb = st.buf_alpha = 0;
	st.buf_color = 0;
}

// Bianco Hills' ground sparkle (two scrolling I4 textures over the paths, added to the screen at
// source alpha): GX wraps it twice, colour C = (8 T1 ((2 T0) & 255)) & 255 (stage 2 unclamped,
// the output masked to 8 bits, as Dolphin's TEV) and alpha A = RASA ((255 + T1 T0 RASA) & 255).
// PICA stages clamp, so the general translation adds C and A at 255: the paths came out white.
// Wraps of a product cannot be built from PICA's stages; this draws C A as
// clamp(T0 + T1 - 1) RASA^3 at alpha 1: within about 10/255 of GX's on the stage's own texture
// (texels 51-136, where GX adds a faint flicker of at most 30), and about 20 on brighter ones
// (where GX's glints are, T0 >= 136 and T1 high).
static bool isGroundGlintSetup(const TevSetup& t, const PicaState& st) {
	auto low = [](uint32_t env) { return env & 0xFFFFF0; };  // the swap selects left out
	if (t.numStages != 3 || t.colorEnv[0] != 0x10FFF8 || low(t.alphaEnv[0]) != 0x00F2F0 || t.colorEnv[1] != 0x20F80F ||
	    low(t.alphaEnv[1]) != 0x00F010 || t.colorEnv[2] != 0x10FFF0 || low(t.alphaEnv[2]) != 0x08F470)
		return false;
	if (t.stagePair[0] < 0 || t.stagePair[1] < 0) return false;
	// Added at source alpha (GX blend src alpha, dst one), so only the product C A shows.
	if (!st.blend || st.blend_eq != 0 || st.blend_src != 6 || st.blend_dst != 1) return false;
	// The rasterized alpha: channel 0's, unswizzled (stages 0 and 2); textures unswizzled.
	for (int s : {0, 2})
		if (((t.order[s] >> 7) & 7) != 0 || t.swap[t.alphaEnv[s] & 3] != 0xE4) return false;
	for (int s : {0, 1})
		if (t.swap[(t.alphaEnv[s] >> 2) & 3] != 0xE4) return false;
	return (rs.bp[BP_TEV_REG + 2] >> 12 & 0x7FF) == 255;  // A0, the 255 that stage 1 wraps
}

static void translateGroundGlint(TevSetup& t, PicaState& st) {
	tevLogOnce("ground sparkle: GX's 8-bit wraps approximated", 0, t.numStages, t.colorEnv[0], t.alphaEnv[0]);
	t.nUnits = 2;
	t.unitPair[0] = t.stagePair[0];
	t.unitPair[1] = t.stagePair[1];
	enum : uint16_t { OPC_ONE_MINUS = 1, OPC_ALPHA = 2 };
	auto stage = [&](int i) -> PicaTevStage& {
		PicaTevStage& ps = st.stage[i];
		memset(&ps, 0, sizeof ps);
		ps.src_alpha = SRC_PREVIOUS;
		ps.func_alpha = FN_REPLACE;
		return ps;
	};
	// 0: (1 - T0) + (1 - T1), saturated; alpha 1.
	PicaTevStage& s0 = stage(0);
	s0.src_rgb = uint16_t(SRC_TEX0 | (SRC_TEX0 + 1) << 4);
	s0.op_rgb = uint16_t(OPC_ONE_MINUS | OPC_ONE_MINUS << 4);
	s0.func_rgb = FN_ADD;
	s0.src_alpha = SRC_CONSTANT;
	s0.color = 0xFFu << 24;
	// 1-3: clamp(T0 + T1 - 1) RASA^3.
	for (int i = 1; i <= 3; i++) {
		PicaTevStage& si = stage(i);
		si.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PRIMARY << 4);
		si.op_rgb = uint16_t((i == 1 ? OPC_ONE_MINUS : 0) | OPC_ALPHA << 4);
		si.func_rgb = FN_MODULATE;
	}
	st.nstages = 4;
	st.buf_rgb = st.buf_alpha = 0;
	st.buf_color = 0;
}

// The coins' gold (no texture; channel 1 is their specular highlight, S): stage 0 makes
// (2 S + 128) 4 unclamped and stage 1 reads it as c through its low 8 bits (as Dolphin's TEV), so
// w = (8 S) & 255 below S 64 and 255 from there; the colour is S + lerp(C1, C0, w), clamped: for
// the yellow coins the dark gold C1 away from the highlight, two bands of the yellow C0 into it,
// then C0 + S (the blue coins likewise in blue). PICA
// stages clamp, so the general translation drew w as 255, solid yellow. Here w is built from
// saturating stages in the alpha lanes (the alpha is the channel's, kept for the last stage):
//   a = 8 S; b = 8 (S - 32); s = [S >= 32] from 256 (S - 31); w = a (1 - s) + b.
static bool isCoinSpecSetup(const TevSetup& t) {
	auto low = [](uint32_t env) { return env & 0xFFFFF0; };  // the swap selects left out
	if (t.numStages != 2 || t.colorEnv[0] != 0x21FAEA || low(t.alphaEnv[0]) != 0x08FFD0 || t.colorEnv[1] != 0x08420A ||
	    low(t.alphaEnv[1]) != 0x00FF80 || (t.ksel[0] & 31) != 0)
		return false;
	for (int s = 0; s < 2; s++)
		if (((t.order[s] >> 7) & 7) != 1 || t.swap[t.alphaEnv[s] & 3] != 0xE4) return false;
	if (t.rasRgbChan != 1 || !t.rgbVarying[1]) return false;
	for (int c = 0; c < 3; c++)  // C0 and C1, the lerp's ends, in 0-255 (C1 is read through its low 8 bits)
		if (tevRegComp(1, c) < 0 || tevRegComp(1, c) > 255 || tevRegComp(2, c) < 0 || tevRegComp(2, c) > 255)
			return false;
	return true;
}

static void translateCoinSpec(TevSetup& t, PicaState& st) {
	t.nUnits = 0;
	enum : uint16_t { OPC_ALPHA = 2, OPA_RED = 2, OPA_ONE_MINUS_RED = 3 };
	uint32_t c0 = 0, c1 = 0;
	for (int c = 0; c < 3; c++) {
		c0 |= uint32_t(tevRegComp(1, c)) << (8 * c);
		c1 |= uint32_t(tevRegComp(2, c)) << (8 * c);
	}
	// The alpha: stage 1's, the channel's (RASA), from the vertex colour or the material.
	const bool aVtx = t.rasAChan == 1 && t.aVarying[1];
	const uint32_t aConst = uint32_t(clampByte(t.rasConst[1][3]));
	auto stage = [&](int i) -> PicaTevStage& {
		PicaTevStage& ps = st.stage[i];
		memset(&ps, 0, sizeof ps);
		ps.src_rgb = ps.src_alpha = SRC_PREVIOUS;
		ps.func_rgb = ps.func_alpha = FN_REPLACE;
		return ps;
	};
	// 0: (S - 31) * 4; a = 8 S (kept in the buffer for stage 3).
	PicaTevStage& s0 = stage(0);
	s0.src_rgb = uint16_t(SRC_PRIMARY | SRC_CONSTANT << 4);
	s0.func_rgb = FN_SUBTRACT;
	s0.scale_rgb = 2;
	s0.src_alpha = uint16_t(SRC_PRIMARY | SRC_PRIMARY << 4);
	s0.op_alpha = uint16_t(OPA_RED | OPA_RED << 4);
	s0.func_alpha = FN_ADD;
	s0.scale_alpha = 2;
	s0.color = 0x1F1F1Fu;
	// 1: (S - 31) * 32; (S - 32) * 4.
	PicaTevStage& s1 = stage(1);
	s1.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s1.func_rgb = FN_ADD;
	s1.scale_rgb = 2;
	s1.src_alpha = uint16_t(SRC_PRIMARY | SRC_CONSTANT << 4);
	s1.op_alpha = uint16_t(OPA_RED);
	s1.func_alpha = FN_SUBTRACT;
	s1.scale_alpha = 2;
	s1.color = 32u << 24;
	// 2: s = (S - 31) * 256, saturated; b = (S - 32) * 8.
	PicaTevStage& s2 = stage(2);
	s2.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s2.func_rgb = FN_ADD;
	s2.scale_rgb = 2;
	s2.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s2.func_alpha = FN_ADD;
	// 3: w = a (1 - s) + b.
	PicaTevStage& s3 = stage(3);
	s3.src_alpha = uint16_t(SRC_BUFFER | SRC_PREVIOUS << 4 | SRC_PREVIOUS << 8);
	s3.op_alpha = uint16_t(OPA_ONE_MINUS_RED << 4);
	s3.func_alpha = FN_MULTIPLY_ADD;
	// 4: lerp(C1, C0, w), C1 the buffer's colour (its rgb never updated).
	PicaTevStage& s4 = stage(4);
	s4.src_rgb = uint16_t(SRC_CONSTANT | SRC_BUFFER << 4 | SRC_PREVIOUS << 8);
	s4.op_rgb = uint16_t(OPC_ALPHA << 8);
	s4.func_rgb = FN_INTERPOLATE;
	s4.color = c0;
	// 5: + S; the alpha RASA.
	PicaTevStage& s5 = stage(5);
	s5.src_rgb = uint16_t(SRC_PREVIOUS | SRC_PRIMARY << 4);
	s5.func_rgb = FN_ADD;
	s5.src_alpha = aVtx ? SRC_PRIMARY : SRC_CONSTANT;
	s5.color = aConst << 24;
	st.nstages = 6;
	st.buf_rgb = 0;
	st.buf_alpha = uint8_t(1u << 0);
	st.buf_color = c1;
}

// The characters' and FLUDD's material (Mario's, in every stage): four textures and both colour
// channels. As GX computes it:
//   step = [TM.a > K] (a GR16 compare of the mask with a konst), P = step ? TA : TB,
//   L = clamp(C0 + lerp(TD, RAS0, k3) - 128) (TD the shading ramp, a colour texgen's lookup),
//   out = clamp(P + lerp(L, SPEC, k4) - 128) (SPEC channel 1's specular).
// PICA has three texture units and one colour per vertex: one texture is read as its average
// (s_fourTexDrop: 0 the mask, 1 TA, 2 TB, 3 the ramp) and SPEC as 0 (the highlights left out).
// TB by default: on Mario TA is his colours and TB what the mask lets through below K (konst,
// set by the game: the goop on him, as it looks), so only goop patches lose their pattern; the
// mask's average scrambled his colours, TA's whitened him, and the ramp's lost the cel shading.
// The rest is exact: the step from saturating stages in the alpha lanes, L in the colour lanes,
// the dropped texture's average from the combiner buffer's colour (read before stage 4).
static int s_fourTexDrop = 2;
extern "C" void GX3DS_SetFourTexDrop(int which) { s_fourTexDrop = which >= 0 && which <= 3 ? which : 2; }

static int konstScalar(uint32_t kc) {  // a konst selector's value when it is one value for r, g, b (else -1)
	static const int k8[8] = {255, 223, 191, 159, 127, 95, 63, 31};
	if (kc < 8) return k8[kc];
	if (kc < 16) return -1;
	const uint32_t i = kc & 3, comp = (kc - 16) >> 2;  // r, g, b, a
	const uint32_t ra = rs.kreg[2 * i], bg = rs.kreg[2 * i + 1];
	return int(comp == 0 ? ra & 0xFF : comp == 1 ? (bg >> 12) & 0xFF : comp == 2 ? bg & 0xFF : (ra >> 12) & 0xFF);
}

// The material's alpha: 0, channel 1's (its alpha stages all zero but the last, RASA); 1, the
// ramp's alpha times two konsts (TD.a k3a in stage 3, times k4a in stage 4: a see-through part);
// -1 another.
static int fourTexAlpha(const TevSetup& t) {
	auto low = [](uint32_t env) { return env & 0xFFFFF0; };
	const uint32_t a0 = low(t.alphaEnv[0]), a1 = low(t.alphaEnv[1]), a2 = low(t.alphaEnv[2]), a3 = low(t.alphaEnv[3]),
	               a4 = low(t.alphaEnv[4]);
	if (a0 == 0x08FFF0 && a1 == 0x08FFF0 && a2 == 0x08FFF0 && a3 == 0x00FFF0 && a4 == 0x00FFD0) return 0;
	if (a0 == 0x08FFF0 && a1 == 0x08F370 && a2 == 0x08E370 && a3 == 0x00E370 && a4 == 0x00F870 &&
	    konstScalar((t.ksel[3] >> 5) & 31) >= 0 && konstScalar((t.ksel[4] >> 5) & 31) >= 0)
		return 1;
	return -1;
}

static bool isFourTexSetup(const TevSetup& t) {
	auto low = [](uint32_t env) { return env & 0xFFFFF0; };  // the swap selects left out
	if (t.numStages != 5 || t.colorEnv[0] != 0xDB9ECF || t.colorEnv[1] != 0x08F86F || t.colorEnv[2] != 0x088F60 ||
	    t.colorEnv[3] != 0x8A8AE2 || t.colorEnv[4] != 0x0A4AE0)
		return false;
	if (fourTexAlpha(t) < 0) return false;
	int pr[4];
	for (int s = 0; s < 4; s++) {
		pr[s] = t.stagePair[s];
		if (pr[s] < 0) return false;
		for (int k = 0; k < s; k++)
			if (pr[k] == pr[s]) return false;  // four different textures (else the general translation fits)
	}
	if (((t.order[3] >> 7) & 7) != 0 || ((t.order[4] >> 7) & 7) != 1 || t.rasRgbChan != 0) return false;
	for (int s = 0; s < 5; s++)
		if (t.swap[t.alphaEnv[s] & 3] != 0xE4 || t.swap[(t.alphaEnv[s] >> 2) & 3] != 0xE4) return false;
	return konstScalar(t.ksel[0] & 31) >= 0 && konstScalar(t.ksel[3] & 31) >= 0 && konstScalar(t.ksel[4] & 31) >= 0;
}

static void translateFourTex(TevSetup& t, PicaState& st) {
	tevLogOnce("four textures: one read as its average, the specular left out", 0, t.numStages, t.colorEnv[0],
	           t.alphaEnv[0]);
	enum : uint16_t { OPC_ALPHA = 2 };
	const int pr[4] = {t.stagePair[0], t.stagePair[1], t.stagePair[2], t.stagePair[3]};  // mask, TA, TB, ramp
	// K 255: the step is never set (no mask texel is above it), TA is not shown and reading it as
	// its average is exact (Bianco Hills' piranha plants, all TB). The see-through variant (the
	// plants) below 255, while being cleaned, drops the ramp instead: both textures stay, its goop
	// swirled and the plant showing through, which looked best there, and the ramp's average alpha
	// passes the alpha test as all its texels do. Mario's material keeps s_fourTexDrop (TB).
	const int drop = konstScalar(t.ksel[0] & 31) >= 255 ? 1 : fourTexAlpha(t) == 1 ? 3 : s_fourTexDrop;
	uint8_t src[4];
	t.nUnits = 0;
	uint32_t bufColor = 0;
	for (int i = 0; i < 4; i++) {
		if (i == drop) {
			src[i] = SRC_BUFFER;
			for (int c = 0; c < 4; c++) bufColor |= uint32_t(clampByte(t.pairConst[pr[i]][c])) << (8 * c);
		} else {
			src[i] = uint8_t(SRC_TEX0 + t.nUnits);
			t.unitPair[t.nUnits++] = pr[i];
		}
	}
	const int K = konstScalar(t.ksel[0] & 31), k3 = konstScalar(t.ksel[3] & 31), k4 = konstScalar(t.ksel[4] & 31);
	const uint32_t k3c = uint32_t(k3 + (k3 >> 7)) * 255 / 256;  // GX's lerp factor (c + c>>7) / 256, in PICA's / 255
	const uint32_t keep = uint32_t(256 - (k4 + (k4 >> 7))) * 255 / 256;  // lerp(L, 0, k4) = L (256 - k4') / 256
	uint32_t c0 = 0;
	for (int c = 0; c < 3; c++) c0 |= uint32_t(clampByte(tevRegComp(1, c))) << (8 * c);
	const bool aVtx = t.rasAChan == 1 && t.aVarying[1];
	const uint32_t aConst = uint32_t(clampByte(t.rasConst[1][3]));
	auto stage = [&](int i) -> PicaTevStage& {
		PicaTevStage& ps = st.stage[i];
		memset(&ps, 0, sizeof ps);
		ps.src_rgb = ps.src_alpha = SRC_PREVIOUS;
		ps.func_rgb = ps.func_alpha = FN_REPLACE;
		return ps;
	};
	// 0: lerp(TD, RAS0, k3); (TM.a - K) * 4.
	PicaTevStage& s0 = stage(0);
	s0.src_rgb = uint16_t(SRC_PRIMARY | src[3] << 4 | SRC_CONSTANT << 8);
	s0.func_rgb = FN_INTERPOLATE;
	s0.src_alpha = uint16_t(src[0] | SRC_CONSTANT << 4);
	s0.func_alpha = FN_SUBTRACT;
	s0.scale_alpha = 2;
	s0.color = k3c * 0x010101u | uint32_t(K) << 24;
	// 1: L = C0 + that - 1/2, clamped; * 8.
	PicaTevStage& s1 = stage(1);
	s1.src_rgb = uint16_t(SRC_PREVIOUS | SRC_CONSTANT << 4);
	s1.func_rgb = FN_ADD_SIGNED;
	s1.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s1.func_alpha = FN_ADD;
	s1.scale_alpha = 2;
	s1.color = c0;
	// 2: L (256 - k4') / 256 (kept in the buffer for stage 4); step = (TM.a - K) * 256, saturated.
	PicaTevStage& s2 = stage(2);
	s2.src_rgb = uint16_t(SRC_PREVIOUS | SRC_CONSTANT << 4);
	s2.func_rgb = FN_MODULATE;
	s2.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
	s2.func_alpha = FN_ADD;
	s2.scale_alpha = 2;
	s2.color = keep * 0x010101u;
	// 3: P = step ? TA : TB; (the alpha of a see-through part: TD.a k3a k4a).
	PicaTevStage& s3 = stage(3);
	s3.src_rgb = uint16_t(src[1] | src[2] << 4 | SRC_PREVIOUS << 8);
	s3.op_rgb = uint16_t(OPC_ALPHA << 8);
	s3.func_rgb = FN_INTERPOLATE;
	const bool rampAlpha = fourTexAlpha(t) == 1;
	if (rampAlpha) {
		auto kf = [](int k) { return k + (k >> 7); };  // GX's lerp factor, / 256
		const int ka = kf(konstScalar((t.ksel[3] >> 5) & 31)) * kf(konstScalar((t.ksel[4] >> 5) & 31)) * 255 / 65536;
		s3.src_alpha = uint16_t(src[3] | SRC_CONSTANT << 4);
		s3.func_alpha = FN_MODULATE;
		s3.color = uint32_t(ka) << 24;
	}
	// 4: P + that - 1/2, clamped; the alpha: channel 1's, or stage 3's.
	PicaTevStage& s4 = stage(4);
	s4.src_rgb = uint16_t(SRC_PREVIOUS | SRC_BUFFER << 4);
	s4.func_rgb = FN_ADD_SIGNED;
	s4.src_alpha = rampAlpha ? SRC_PREVIOUS : aVtx ? SRC_PRIMARY : SRC_CONSTANT;
	s4.color = aConst << 24;
	st.nstages = 5;
	st.buf_rgb = uint8_t(1u << 2);
	st.buf_alpha = 0;
	st.buf_color = bufColor;
}

// Logs each distinct TEV setup once (sdmc log), with its textures and translation, to find
// what the game draws with.
// Returns the setup's number in the dump (0: not numbered).
static unsigned tevDump(const TevSetup& t, const PicaState& st, bool ok, PicaTex* const ptex[kMaxPairs],
                        const EfbCopy* const pcopy[kMaxPairs], const char* extra) {
	static std::vector<uint64_t> seen;
	uint64_t h = 1469598103934665603ull;
	auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
	mix(t.numStages);
	for (uint32_t s = 0; s < t.numStages; s++) {
		mix(t.colorEnv[s]);
		mix(t.alphaEnv[s]);
		mix(t.order[s]);
		mix(t.ksel[s]);
	}
	for (int i = 0; i < 4; i++) mix(t.swap[i]);
	const uint32_t numInd = (rs.bp[BP_GENMODE] >> 16) & 7;
	mix(numInd);
	mix(ok);
	mix(st.nstages);
	for (int p = 0; p < t.nPairs; p++)
		mix((pcopy[p] ? 2 : ptex[p] ? 1 : 0) | (rs.bp[bpTexReg(BP_TX_IMAGE0, t.pairMap[p])] >> 20 & 15) << 2);
	unsigned id = 0;
	for (size_t i = 0; i < seen.size() && !id; i++)
		if (seen[i] == h) id = unsigned(i + 1);
	if (!id) {
		if (seen.size() >= 400) return 0;
		seen.push_back(h);
		id = unsigned(seen.size());
	} else if (!s_tracing) {
		return id;
	}
	if (s_tracing) {  // each setup once per trace file
		if (std::find(s_traceDumped.begin(), s_traceDumped.end(), id) != s_traceDumped.end()) return id;
		s_traceDumped.push_back(id);
	}
	FILE* const out = s_tracing ? tf() : stderr;
	fprintf(out, "[tevdump] #%u frame %u: %u stages, %u indirect, %s (%u PICA stages, buf %x/%x %08x)\n",
	        id, s_rFrames, t.numStages, numInd, ok ? "translated" : "FALLBACK", st.nstages,
	        st.buf_rgb, st.buf_alpha, (unsigned)st.buf_color);
	if (t.symErrOld >= 0)
		fprintf(out, "[tevdump]   check: translation off by %d/1000%s\n", t.symErrOld,
		        t.symUsed ? ", drawn compiled instead" : t.symErrOld > kTevSymAccept ? ", compiling did no better" : "");
	if (t.symUsed && t.symErrNew >= 0) fprintf(out, "[tevdump]   check: compiled off by %d/1000\n", t.symErrNew);
	if (t.symUsed && t.symErrOld < 0) fprintf(out, "[tevdump]   check: drawn compiled, as decided for the same stages with other constants\n");
	for (uint32_t s = 0; s < t.numStages; s++)
		fprintf(out, "[tevdump]   gx %u: ce %06x ae %06x order %03x ksel %03x\n", s, t.colorEnv[s], t.alphaEnv[s],
		        t.order[s], t.ksel[s]);
	for (int p = 0; p < t.nPairs; p++) {
		const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, t.pairMap[p])];
		int unit = -1;
		for (int u = 0; u < t.nUnits; u++)
			if (t.unitPair[u] == p) unit = u;
		fprintf(out, "[tevdump]   texture %d: map %d coord %d fmt %u %ux%u%s, unit %d\n", p, t.pairMap[p], t.pairCoord[p],
		        (img0 >> 20) & 15, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1,
		        pcopy[p] ? " EFB copy" : ptex[p] ? "" : " MISSING", unit);
	}
	// Indirect texturing (drawn per vertex, planIndirect): each stage's command, the indirect
	// stages' maps, coords and scales, the three matrices and the indirect textures.
	if (const uint32_t numInd = (rs.bp[BP_GENMODE] >> 16) & 7) {
		fprintf(out, "[tevdump]   indirect: %u stages, iref %06x ss %06x %06x, cmd", numInd, rs.bp[0x27] & 0xFFFFFF,
		        rs.bp[0x25] & 0xFFFFFF, rs.bp[0x26] & 0xFFFFFF);
		for (uint32_t s = 0; s < t.numStages; s++) fprintf(out, " %06x", rs.bp[0x10 + t.srcStage[s]] & 0xFFFFFF);
		fprintf(out, ", mtx");
		for (int m = 0; m < 9; m++) fprintf(out, " %06x", rs.bp[0x06 + m] & 0xFFFFFF);
		for (uint32_t i = 0; i < numInd; i++) {  // each indirect stage's texture
			const uint32_t map = (rs.bp[0x27] >> (6 * i)) & 7, img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, int(map))];
			fprintf(out, ", map %u fmt %u %ux%u mode %06x", map, (img0 >> 20) & 15, (img0 & 0x3FF) + 1,
			        ((img0 >> 10) & 0x3FF) + 1, rs.bp[bpTexReg(BP_TX_MODE0, int(map))] & 0xFFFFFF);
		}
		fprintf(out, "\n");
	}
	fprintf(out, "[tevdump]   regs");
	for (int r = 0; r < 4; r++)
		fprintf(out, " %06x:%06x", rs.bp[BP_TEV_REG + 2 * r] & 0xFFFFFF, rs.bp[BP_TEV_REG + 2 * r + 1] & 0xFFFFFF);
	fprintf(out, " konst");
	for (int r = 0; r < 4; r++) fprintf(out, " %06x:%06x", rs.kreg[2 * r] & 0xFFFFFF, rs.kreg[2 * r + 1] & 0xFFFFFF);
	fprintf(out, " swap %02x %02x %02x %02x ras rgb/a %02d (varying %d %d)\n", t.swap[0], t.swap[1], t.swap[2], t.swap[3],
	        t.rasRgbChan * 10 + t.rasAChan, t.rgbVarying[0] | t.aVarying[0] << 1, t.rgbVarying[1] | t.aVarying[1] << 1);
	fprintf(out, "[tevdump]   %s\n", extra);
	for (int i = 0; i < st.nstages; i++) {
		const PicaTevStage& p = st.stage[i];
		fprintf(out, "[tevdump]   pica %d: src %03x/%03x op %03x/%03x fn %u/%u scale %u/%u const %08x\n", i, p.src_rgb,
		        p.src_alpha, p.op_rgb, p.op_alpha, p.func_rgb, p.func_alpha, p.scale_rgb, p.scale_alpha,
		        (unsigned)p.color);
	}
	return id;
}

// GX alpha compare (BP 0xF3: ref0, ref1, comp0, comp1, op) as PICA tests. The pass set over the
// 256 alpha values is one range ([r,255], [0,r], one value or all but one) for one test, or two
// end ranges ([0,a] and [b,255], the sea's wave layers) for two passes (pica_draw.c).
enum { kNever = 0, kAlways = 1, kEqual = 2, kNotEqual = 3, kLequal = 5, kGequal = 7 };  // GPU_TESTFUNC

static bool gxCompare(uint32_t c, uint32_t a, uint32_t ref) {
	switch (c) {
	case 0: return false;
	case 1: return a < ref;
	case 2: return a == ref;
	case 3: return a <= ref;
	case 4: return a > ref;
	case 5: return a != ref;
	case 6: return a >= ref;
	default: return true;
	}
}

static void alphaTestCompute(PicaState& st, uint32_t r);
// The alpha test for BP 0xF3 (alphaTestCompute): a function of the register alone, so the results
// of the last few values are kept. Working it out tries all 256 alpha values, and it ran for every
// batch (~6 us each, a few ms a frame on the render thread in Delfino Plaza).
static void alphaTest(PicaState& st) {
	const uint32_t r = rs.bp[BP_ALPHACOMPARE] & 0xFFFFFF;
	struct Memo {
		uint32_t r;  // the register, bit 31 set once filled
		uint8_t test, func, ref, test2, func2, ref2;
	};
	static Memo memo[16];
	Memo& m = memo[(r ^ (r >> 7) ^ (r >> 15)) & 15];
	if (m.r == (r | 0x80000000u)) {
		st.alpha_test = m.test, st.alpha_func = m.func, st.alpha_ref = m.ref;
		st.alpha_test2 = m.test2, st.alpha_func2 = m.func2, st.alpha_ref2 = m.ref2;
		return;
	}
	alphaTestCompute(st, r);
	m = Memo{r | 0x80000000u, st.alpha_test, st.alpha_func, st.alpha_ref, st.alpha_test2, st.alpha_func2, st.alpha_ref2};
}
static void alphaTestCompute(PicaState& st, uint32_t r) {
	const uint32_t ref0 = r & 0xFF, ref1 = (r >> 8) & 0xFF, c0 = (r >> 16) & 7, c1 = (r >> 19) & 7, op = (r >> 22) & 3;
	bool pass[256];
	int n = 0;
	for (uint32_t a = 0; a < 256; a++) {
		const bool p0 = gxCompare(c0, a, ref0), p1 = gxCompare(c1, a, ref1);
		pass[a] = op == 0 ? p0 && p1 : op == 1 ? p0 || p1 : op == 2 ? p0 != p1 : p0 == p1;
		n += pass[a];
	}
	st.alpha_test2 = 0;
	if (n == 256) {
		st.alpha_test = 0;
		st.alpha_func = kAlways;
		st.alpha_ref = 0;
		return;
	}
	st.alpha_test = 1;
	if (n == 0) {
		st.alpha_func = kNever;
		st.alpha_ref = 0;
		return;
	}
	int lo = 0, hi = 255;  // pass[0..lo) and (hi..255] are the end runs
	while (lo < 256 && pass[lo]) lo++;
	while (hi >= 0 && pass[hi]) hi--;
	int mid = 0;  // passing values between the end runs
	for (int a = lo; a <= hi; a++) mid += pass[a];
	if (mid == 0 && lo == 0) {  // [hi+1, 255]
		st.alpha_func = kGequal;
		st.alpha_ref = uint8_t(hi + 1);
	} else if (mid == 0 && hi == 255) {  // [0, lo-1]
		st.alpha_func = kLequal;
		st.alpha_ref = uint8_t(lo - 1);
	} else if (mid == 0) {  // [0, lo-1] and [hi+1, 255]
		st.alpha_func = kLequal;
		st.alpha_ref = uint8_t(lo - 1);
		st.alpha_test2 = 1;
		st.alpha_func2 = kGequal;
		st.alpha_ref2 = uint8_t(hi + 1);
	} else if (n == 1) {
		int v = 0;
		while (!pass[v]) v++;
		st.alpha_func = kEqual;
		st.alpha_ref = uint8_t(v);
	} else if (n == 255) {
		st.alpha_func = kNotEqual;
		st.alpha_ref = uint8_t(lo);
	} else if (lo == 0 && hi == 255 && [&] {
		           int m0 = 0, m1 = 255;
		           while (!pass[m0]) m0++;
		           while (!pass[m1]) m1--;
		           return m1 - m0 + 1 == n;
	           }()) {
		// One middle range [m0, m1] (Gelato Beach's palm shadows: alpha < 50 XOR alpha < 255, so
		// [50, 254]): one PICA test cannot bound both ends, so the bound that misjudges fewer alpha
		// values (the first compare alone drew exactly the values that should fail: #117).
		int m0 = 0, m1 = 255;
		while (!pass[m0]) m0++;
		while (!pass[m1]) m1--;
		if (255 - m1 <= m0) {
			st.alpha_func = kGequal;
			st.alpha_ref = uint8_t(m0);
		} else {
			st.alpha_func = kLequal;
			st.alpha_ref = uint8_t(m1);
		}
	} else {  // several middle ranges: the first compare alone, as before
		st.alpha_test = c0 != 7;
		st.alpha_func = kTestFunc[c0];
		st.alpha_ref = uint8_t(ref0);
	}
}

// Colour channel c's lit red and green (0-1) at a vertex (view-space position vp, matrix pm), as
// the TEV would get them: the material (register or vertex colour) times GX's lighting.
static void gxLighting(uint32_t cctrl, uint32_t actrl, uint32_t amb, uint32_t aamb, const float* p, const float* n,
                       const uint8_t* ambVtx, const uint8_t* aambVtx, float out[4]);
static void chanLitRG(int c, const uint8_t* v, const VtxFmtLayout& L, uint32_t fmt, const float vp[3], uint32_t pm,
                      float out[2]) {
	const uint32_t cctrl = rs.xfReg[XFR_COLOR0CTRL + c], mat = rs.xfReg[XFR_MAT0 + c];
	const bool hasClr = (fmt & (VF_CLR0 << c)) != 0;
	const uint8_t matRGB[2] = {uint8_t(mat >> 24), uint8_t(mat >> 16)};
	const uint8_t* src = (cctrl & 1) && hasClr ? v + L.clr[c] : matRGB;
	float f[4] = {1.f, 1.f, 1.f, 1.f};
	if ((cctrl >> 1) & 1) {
		float vn[3];
		const float* np = nullptr;
		if (fmt & VF_NRM) {
			float nrm[3];
			memcpy(nrm, v + L.nrm, 12);
			const float* nm = xfMtx(kXfNrm + pm * 3);
			vn[0] = nm[0] * nrm[0] + nm[1] * nrm[1] + nm[2] * nrm[2];
			vn[1] = nm[3] * nrm[0] + nm[4] * nrm[1] + nm[5] * nrm[2];
			vn[2] = nm[6] * nrm[0] + nm[7] * nrm[1] + nm[8] * nrm[2];
			const float len = sqrtf(vn[0] * vn[0] + vn[1] * vn[1] + vn[2] * vn[2]);
			for (int k = 0; k < 3; k++) vn[k] = len > 0.f ? vn[k] / len : 0.f;
			np = vn;
		}
		gxLighting(cctrl, 0, rs.xfReg[XFR_AMB0 + c], 0, vp, np, hasClr ? v + L.clr[c] : nullptr, nullptr, f);
	}
	for (int k = 0; k < 2; k++) {
		const float x = src[k] * f[k] / 255.f;
		out[k] = x < 0.f ? 0.f : x > 1.f ? 1.f : x;
	}
}

// Texture coordinate `coord` of a vertex: texgen (XF 0x1040 + coord) with its texture matrix,
// and the dual-texture post matrix when enabled, as sms-pc-port's vertex shader computes it.
// q: a projective coordinate is left undivided, (s q, t q), and q stored there (1 for others).
// chanRG: colour channels 0 and 1's lit red and green (0-1), for colour texgens (null: none).
static void texCoord(int coord, const uint8_t* v, const VtxFmtLayout& L, uint32_t fmt, const uint8_t defTex[8],
                     float& u, float& w, float* q = nullptr, const float (*chanRG)[2] = nullptr) {
	const uint32_t tg = rs.xfReg[XFR_TEXGEN + coord];
	const uint32_t proj = (tg >> 1) & 1, form = (tg >> 2) & 1, type = (tg >> 4) & 7, row = (tg >> 7) & 31;
	float sv[4] = {0, 0, 1, 1};
	if (row == 0) {
		memcpy(sv, v, 12);
	} else if (row == 1 && (fmt & VF_NRM)) {
		memcpy(sv, v + L.nrm, 12);
	} else if (row >= 5 && row <= 12 && (fmt & (VF_TEX0 << (row - 5)))) {
		memcpy(sv, v + L.tex[row - 5], 8);
	}
	if (form == 0 && row < 5) sv[2] = 1.0f;  // AB11
	// Colour texgens (types 2 and 3: channel 0 or 1's lit colour, the cel-shading ramps' lookup):
	// (red, green), no texture matrix, as Dolphin's vertex shader makes them.
	if ((type == 2 || type == 3) && chanRG) {
		u = chanRG[type - 2][0];
		w = chanRG[type - 2][1];
		return;
	}
	if (type != 0) {  // emboss texgens: not supported, pass the source through
		u = sv[0];
		w = sv[1];
		return;
	}
	uint32_t tm = (fmt & VF_MTX) ? v[L.mtx + 1 + coord] : defTex[coord];
	const float* m = reinterpret_cast<const float*>(&rs.xfMem[tm * 4]);
	float t0 = m[0] * sv[0] + m[1] * sv[1] + m[2] * sv[2] + m[3] * sv[3];
	float t1 = m[4] * sv[0] + m[5] * sv[1] + m[6] * sv[2] + m[7] * sv[3];
	float t2 = proj ? m[8] * sv[0] + m[9] * sv[1] + m[10] * sv[2] + m[11] * sv[3] : 1.0f;
	if (rs.xfReg[XFR_DUALTEX] & 1) {
		const uint32_t post = rs.xfReg[XFR_POSTTEX + coord];
		if ((post >> 8) & 1) {
			float len = sqrtf(t0 * t0 + t1 * t1 + t2 * t2);
			if (len > 0.f) t0 /= len, t1 /= len, t2 /= len;
		}
		const float* p = reinterpret_cast<const float*>(&rs.xfMem[0x500 + (post & 63) * 4]);
		float a = p[0] * t0 + p[1] * t1 + p[2] * t2 + p[3];
		float b = p[4] * t0 + p[5] * t1 + p[6] * t2 + p[7];
		float c = p[8] * t0 + p[9] * t1 + p[10] * t2 + p[11];
		t0 = a, t1 = b, t2 = c;
	}
	if (q) {
		*q = t2;
	} else if (t2 != 0.f && t2 != 1.f) {
		t0 /= t2;
		t1 /= t2;
	}
	u = t0;
	w = t1;
}

// Clears the combiner stages a translation filled in.

// TEV translation cache. readTev/translateTev read only the registers hashed here (TEV envs,
// orders, konst selection and swap tables, colour registers and konst colours, channel controls
// and material colours), the vertex format, which texture pairs have a texture, and the PicaState
// built before them (blend, depth, alpha test, scissor). Draws repeat the same few setups every
// frame, so translating each setup once saves most of the per-draw TEV cost.
struct TevCacheEntry {
	TevSetup tev;
	PicaState st;
	bool translated;
	unsigned dumpId;
	uint32_t usedFrame;  // the render frame it was last found in (s_rFrames)
};
static SlabMap<uint64_t, TevCacheEntry> s_tevCache;
// The entries last found, in front of s_tevCache (its lookup cost 0.4-0.7 ms a frame on a console).
// An entry stays where it is until erased; erasing makes every slot stale (s_tevFrontGen).
struct TevFront {
	uint64_t key;
	TevCacheEntry* e;
	uint32_t gen;
};
static TevFront s_tevFront[256];
static uint32_t s_tevFrontGen = 1;

// [perf]: the host side's caches on the heap. After two hours of play a console ran out of heap at
// Noki Bay's Eely-Mouth (85 of 86 MB taken, 71 MB in use, the use some 18 MB up since boot): which
// of them grows. (Read on the render thread while the GX thread changes some: figures, not exact.)
static void perfHostMemory() {
	fprintf(stderr,
	        "[perf]   host memory: display-list cache %lu KB, compiled shapes %lu (%lu KB), TEV cache %u entries, "
	        "texture cache %u entries, texture decode buffers %u KB, EFB copies %u\n",
	        (unsigned long)(GXPC_DlCacheBytes() >> 10), (unsigned long)GXPC_J3DPkgStats[3], (unsigned long)(GXPC_J3DPkgBytes() >> 10),
	        unsigned(s_tevCache.size()), unsigned(s_texCache.size()),
	        unsigned((s_decodeBuf.capacity() + s_scaleBuf.capacity() + s_thpOut.capacity()) >> 10), unsigned(s_efbCopies.size()));
}
static const size_t kTevCacheMax = 1024;


static uint64_t tevCacheKey(const bool pwhite[kMaxPairs], int nPairs, bool debug, PicaTex* const ptex[kMaxPairs]) {
	// The TEV registers (BP 0xC0-0xE7: colour and alpha stages, then the TEV registers), konst
	// selections, orders and konst colours, hashed as blocks with the 32-bit hash; then the few
	// registers the draw's PICA state is worked out from (currentPicaState, alphaTest), raw, so a hit
	// takes the entry's state without working it out. (The key once hashed that state bytewise with a
	// 64-bit FNV step per word, about 115 dependent 64-bit multiplies: ~1 ms a frame on a console.)
	uint64_t h = hashBytes(&rs.bp[BP_TEV_COLOR_ENV], 40 * sizeof rs.bp[0]);
	h = hashBytes(&rs.bp[BP_TEV_KSEL], 8 * sizeof rs.bp[0], h);
	h = hashBytes(&rs.bp[BP_TREF], 8 * sizeof rs.bp[0], h);
	h = hashBytes(rs.kreg, sizeof rs.kreg, h);
	uint32_t white = 0;
	for (int p = 0; p < nPairs; p++) white |= uint32_t(pwhite[p]) << p;
	const float rows = efbRowScale();
	uint32_t rowBits;
	memcpy(&rowBits, &rows, 4);
	const uint32_t m[] = {rs.bp[BP_GENMODE], rs.bp[BP_ZMODE], rs.bp[BP_CMODE0], rs.bp[BP_CMODE1], rs.bp[BP_PE_CONTROL],
	                      rs.bp[BP_SCISSOR_TL], rs.bp[BP_SCISSOR_BR], rs.bp[BP_ALPHACOMPARE] & 0xFFFFFF, rowBits,
	                      rs.xfReg[XFR_COLOR0CTRL], rs.xfReg[XFR_COLOR0CTRL + 1], rs.xfReg[XFR_ALPHA0CTRL],
	                      rs.xfReg[XFR_ALPHA0CTRL + 1], rs.xfReg[XFR_MAT0], rs.xfReg[XFR_MAT0 + 1], r_fmt,
	                      white | uint32_t(nPairs) << 16 | uint32_t(debug) << 24 | uint32_t(s_mapOn) << 25,
	                      rs.bp[BP_3DS_STENCIL]};
	h = hashBytes(m, sizeof m, h);
	if (nPairs - __builtin_popcount(white) > PICA_MAX_TEX)  // one may be read as its average: per texture
		h = hashBytes(ptex, size_t(nPairs) * sizeof ptex[0], h);
	return h;
}

// ---- GPU vertex transform ---------------------------------------------------------------------
// The common case of drawTriangles' CPU loop, done by the vertex shader (shaders/gx_pass.v.pica,
// GX mode): the batch's packed vertices go to the GPU as they are, with XF position/normal
// matrix rows 0-29 as uniforms indexed per vertex, the GX projection and viewport composed into
// one matrix, and each texture unit's texgen, texture matrix, post matrix and EFB-copy rectangle
// composed into two rows. Batches it cannot express exactly (projected texture coordinates, a
// texture matrix index that varies per vertex, clipping off, ...) stay on the CPU path.
// XF memory changed since drawGpu last copied the matrix rows: position rows (s_posDirty, bit r
// for rows 0-29, 4 words each from word 0) and normal rows (s_nrmDirty, 3 words each from word 0x400).
// Only those rows are copied and their uniforms compared again: one matrix load used to recopy and
// recompare all 30 rows of both at the next draw.
static bool s_xfDirty = true;
static uint32_t s_posDirty = 0x3FFFFFFFu, s_nrmDirty = 0x3FFFFFFFu;
static inline uint32_t rowBits(uint32_t r0, uint32_t r1) {  // rows r0..r1 (r1 < 30)
	return ((2u << r1) - 1) & ~((1u << r0) - 1);
}
static inline void xfMemChanged(uint32_t w0, uint32_t w1) {  // words w0..w1
	if (w0 < 4 * PICA_GX_MTX_ROWS) s_posDirty |= rowBits(w0 >> 2, std::min<uint32_t>(w1, 4 * PICA_GX_MTX_ROWS - 1) >> 2);
	if (w1 >= kXfNrm && w0 < kXfNrm + 3 * PICA_GX_MTX_ROWS)
		s_nrmDirty |= rowBits((std::max<uint32_t>(w0, kXfNrm) - kXfNrm) / 3,
		                      (std::min<uint32_t>(w1, kXfNrm + 3 * PICA_GX_MTX_ROWS - 1) - kXfNrm) / 3);
	s_xfDirty = true;
}
static bool s_gpuTransform = true;  // GX3DS_SetGpuTransform: off draws everything on the CPU path
static float s_posRows[PICA_GX_MTX_ROWS][4], s_nrmRows[PICA_GX_MTX_ROWS][4];
static uint32_t s_gpuBatches, s_cpuBatches;


// GX's colour channels (XF COLORnCTRL, ALPHAnCTRL): the material (register, or the vertex colour:
// bit 0) and, with lighting on (bit 1), times clamp(ambient (register, or the vertex colour: bit 6)
// + each light in the mask (bits 2-5: lights 0-3, 11-14: 4-7): its colour x the diffuse term (bits
// 7-8: none 1, sign N.L, clamp max(N.L, 0)) x its attenuation (bits 9-10: 0 none and 2 directional
// 1, 1 specular, 3 spot)), with L from the vertex to the light, as Dolphin computes it. Light i's XF
// words (0x600 + 16 i): 3 colour, 4-6 angle attenuation, 7-9 distance attenuation, 10-12 position,
// 13-15 direction, in view space.
static inline uint32_t chanLights(uint32_t ctrl) { return ((ctrl >> 2) & 15) | ((ctrl >> 7) & 0xF0); }
static inline uint32_t chanDiffuse(uint32_t ctrl) { return (ctrl >> 7) & 3; }
static inline uint32_t chanAttn(uint32_t ctrl) { return (ctrl >> 9) & 3; }
struct GxLight {
	float col[4];
	float cosa[3], dista[3], pos[3], dir[3];
};
static void gxLight(int i, GxLight& l) {
	const uint32_t* w = &rs.xfMem[0x600 + 16 * i];
	for (int k = 0; k < 4; k++) l.col[k] = float((w[3] >> (24 - 8 * k)) & 0xFF) * (1.0f / 255.0f);
	memcpy(l.cosa, w + 4, 12);
	memcpy(l.dista, w + 7, 12);
	memcpy(l.pos, w + 10, 12);
	memcpy(l.dir, w + 13, 12);
}
// The lights as gxLighting reads them, decoded once a draw rather than at every vertex: the CPU
// path's lit draws (Shadow Mario's, Bowser's) read them per vertex, light and channel.
// gxLightsChanged marks them stale; the CPU path calls it before each draw, as the XF words
// change only between draws.
static GxLight s_lightC[8];
static uint8_t s_lightOk;  // bit i: s_lightC[i] holds light i
static inline void gxLightsChanged() { s_lightOk = 0; }
static inline const GxLight& gxLightCached(int i) {
	if (!((s_lightOk >> i) & 1)) {
		gxLight(i, s_lightC[i]);
		s_lightOk |= uint8_t(1u << i);
	}
	return s_lightC[i];
}
// A lit part (colour, or alpha) that comes out at 1 whatever the normals: its ambient full (255)
// and its lights only adding (diffuse none or clamp; attenuation numerators are clamped at 0, so
// distance coefficients not below 0). J3D materials light the alpha that way (ALPHA0CTRL 0x0706
// under an ambient alpha of 255) next to a colour in another diffuse mode, which the GX shader
// cannot draw together: those went to the CPU path (Delfino Plaza: 118 batches a frame).
// A spot light so far from the model (view-space origin o) that it gives under 1/1024 to any vertex
// within 1e5 of the origin (wider than any stage), by its distance attenuation 1 / (k0 + k1 d + k2 d^2):
// none. Delfino Plaza's light 1 sits at (2e5, 5e5, 2e5) in view space under 1 / (1 + 1e-6 d^2), some
// 3e-6 of its colour; the GX shader has no distance attenuation, so it sent 87 batches a frame to
// the CPU path.
static bool lightNegligible(uint32_t ctrl, const GxLight& l, const float o[3]) {
	if (chanAttn(ctrl) != 3 || l.dista[0] < 0.f || l.dista[1] < 0.f || l.dista[2] < 0.f) return false;
	const float dx = l.pos[0] - o[0], dy = l.pos[1] - o[1], dz = l.pos[2] - o[2];
	const float d = sqrtf(dx * dx + dy * dy + dz * dz) - 1e5f;
	if (!(d > 0.f)) return false;
	const float num = fabsf(l.cosa[0]) + fabsf(l.cosa[1]) + fabsf(l.cosa[2]);  // the angle term's most, cos in 0..1
	const float den = l.dista[0] + l.dista[1] * d + l.dista[2] * d * d;
	const float c = fmaxf(fmaxf(l.col[0], l.col[1]), fmaxf(l.col[2], l.col[3]));
	return den > 0.f && num * c < den * (1.f / 1024.f);
}
static bool chanSaturated(uint32_t ctrl, uint32_t amb, bool alpha) {
	if ((ctrl >> 6) & 1) return false;  // ambient from the vertex colour
	if (alpha ? (amb & 0xFF) != 0xFF : (amb >> 8) != 0xFFFFFF) return false;
	if (chanDiffuse(ctrl) == 1) return false;  // sign: N.L may be below 0
	for (uint32_t m = chanLights(ctrl); m; m &= m - 1) {
		GxLight l;
		gxLight(__builtin_ctz(m), l);
		if (l.dista[0] < 0.f || l.dista[1] < 0.f || l.dista[2] < 0.f) return false;
	}
	return true;
}
// One light's diffuse x attenuation at view-space point p with unit normal n (null: no normal,
// so only a light without a diffuse term reaches it).
static float gxLightTerm(uint32_t ctrl, const GxLight& l, const float* p, const float* n) {
	const uint32_t attnFn = chanAttn(ctrl), dfn = chanDiffuse(ctrl);
	float L[3], attn = 1.0f;
	if (attnFn == 1) {  // specular: the position holds a direction
		const float d = sqrtf(l.pos[0] * l.pos[0] + l.pos[1] * l.pos[1] + l.pos[2] * l.pos[2]);
		for (int k = 0; k < 3; k++) L[k] = d > 0.f ? l.pos[k] / d : 0.f;
		float c = 0.f;
		if (n && n[0] * L[0] + n[1] * L[1] + n[2] * L[2] >= 0.f) {
			c = n[0] * l.dir[0] + n[1] * l.dir[1] + n[2] * l.dir[2];
			c = c > 0.f ? c : 0.f;
		}
		float dd[3] = {l.dista[0], l.dista[1], l.dista[2]};
		if (dfn != 0) {  // (Dolphin: the distance coefficients as they are with diffuse none, else normalised)
			const float m = sqrtf(dd[0] * dd[0] + dd[1] * dd[1] + dd[2] * dd[2]);
			for (int k = 0; k < 3; k++) dd[k] = m > 0.f ? dd[k] / m : 0.f;
		}
		const float num = l.cosa[0] + l.cosa[1] * c + l.cosa[2] * c * c, den = dd[0] + dd[1] * c + dd[2] * c * c;
		attn = num > 0.f && den > 0.f ? num / den : 0.f;
	} else {
		for (int k = 0; k < 3; k++) L[k] = l.pos[k] - p[k];
		const float d2 = L[0] * L[0] + L[1] * L[1] + L[2] * L[2], d = sqrtf(d2);
		for (int k = 0; k < 3; k++) L[k] = d > 0.f ? L[k] / d : (n ? n[k] : 0.f);
		if (attnFn == 3) {  // spot
			float c = L[0] * l.dir[0] + L[1] * l.dir[1] + L[2] * l.dir[2];
			c = c > 0.f ? c : 0.f;
			const float num = l.cosa[0] + l.cosa[1] * c + l.cosa[2] * c * c, den = l.dista[0] + l.dista[1] * d + l.dista[2] * d2;
			attn = num > 0.f && den > 0.f ? num / den : 0.f;
		}
	}
	if (dfn == 0) return attn;
	if (!n) return 0.f;
	const float dot = n[0] * L[0] + n[1] * L[1] + n[2] * L[2];
	return attn * (dfn == 1 ? dot : (dot > 0.f ? dot : 0.f));
}
// A light whose attenuation is 1 everywhere (none, directional, or spot with angle (1 0 0) and
// distance (1 0 0) terms), or 0 everywhere (spot or specular with no angle term): the shader's.
static int gxLightFlat(uint32_t ctrl, const GxLight& l) {
	const uint32_t a = chanAttn(ctrl);
	if (a == 0 || a == 2) return 1;
	if (l.cosa[0] == 0.f && l.cosa[1] == 0.f && l.cosa[2] == 0.f) return 0;
	if (a == 3 && l.cosa[0] == 1.f && l.cosa[1] == 0.f && l.cosa[2] == 0.f && l.dista[0] == 1.f && l.dista[1] == 0.f &&
	    l.dista[2] == 0.f)
		return 1;
	return -1;
}
// The lighting factor of channel rgb ctrl cctrl and alpha ctrl actrl at view-space point p with unit
// normal n (null: none): what the material is multiplied by (1 where lighting is off). ambVtx: the
// vertex colour, for an ambient taken from it (null: white).
static void gxLighting(uint32_t cctrl, uint32_t actrl, uint32_t amb, uint32_t aamb, const float* p, const float* n,
                       const uint8_t* ambVtx, const uint8_t* aambVtx, float out[4]) {
	const uint32_t ctrls[2] = {cctrl, actrl};
	for (int part = 0; part < 2; part++) {
		const uint32_t ctrl = ctrls[part];
		const int c0 = part ? 3 : 0, c1 = part ? 4 : 3;
		if (!((ctrl >> 1) & 1)) {
			for (int c = c0; c < c1; c++) out[c] = 1.0f;
			continue;
		}
		const uint32_t a = part ? aamb : amb;
		const uint8_t* av = part ? aambVtx : ambVtx;
		for (int c = c0; c < c1; c++)
			out[c] = ((ctrl >> 6) & 1) ? (av ? av[c] * (1.0f / 255.0f) : 1.0f) : float((a >> (24 - 8 * c)) & 0xFF) * (1.0f / 255.0f);
		for (uint32_t m = chanLights(ctrl); m; m &= m - 1) {
			const GxLight& l = gxLightCached(__builtin_ctz(m));
			const float t = gxLightTerm(ctrl, l, p, n);
			for (int c = c0; c < c1; c++) out[c] += t * l.col[c];
		}
		for (int c = c0; c < c1; c++) out[c] = out[c] < 0.f ? 0.f : out[c] > 1.f ? 1.f : out[c];
	}
}

// The renderer log (GX3DS_SetVerboseLog): a lit channel's colours and lights, once per distinct set
// ([light] lines). A light's XF words (0x600 + 16 i): 3 colour, 4-6 angle attenuation, 7-9 distance
// attenuation, 10-12 position, 13-15 direction.
static void logLighting(int ch, int cha, bool hasNrm, bool hasClr, const VtxFmtLayout& L, uint32_t defPm) {
	static uint64_t seen[96];
	static int nSeen;
	const uint32_t cctrl = rs.xfReg[XFR_COLOR0CTRL + ch], actrl = rs.xfReg[XFR_ALPHA0CTRL + cha];
	const uint32_t mask = ((cctrl >> 2) & 15) | ((cctrl >> 7) & 0xF0);
	uint64_t key = (uint64_t(cctrl) << 32) ^ actrl ^ (uint64_t(rs.xfReg[XFR_MAT0 + ch]) << 7) ^ rs.xfReg[XFR_AMB0 + ch] * 31ull;
	for (int i = 0; i < 8; i++)
		if (mask & (1u << i)) key = key * 1099511628211ull ^ rs.xfMem[0x600 + 16 * i + 3];
	for (int i = 0; i < nSeen; i++)
		if (seen[i] == key) return;
	if (nSeen == 96) return;
	seen[nSeen++] = key;
	if (hasNrm && r_verts) {  // the first vertex: its normal, in view space, and N.L for the first light
		const uint8_t* v = r_verts + size_t(r_spans ? r_bmin : 0) * r_stride;
		const uint32_t pm = (r_fmt & VF_MTX) ? v[L.mtx] : defPm;
		float nr[3], p[3];
		memcpy(nr, v + L.nrm, 12);
		memcpy(p, v, 12);
		const float* nm = xfMtx(kXfNrm + pm * 3);
		const float* m = xfMtx(pm * 4);
		float vn[3], vp[3];
		for (int k = 0; k < 3; k++) {
			vn[k] = nm[3 * k] * nr[0] + nm[3 * k + 1] * nr[1] + nm[3 * k + 2] * nr[2];
			vp[k] = m[4 * k] * p[0] + m[4 * k + 1] * p[1] + m[4 * k + 2] * p[2] + m[4 * k + 3];
		}
		int l0 = 0;
		while (l0 < 8 && !(mask & (1u << l0))) l0++;
		float nl = 0.f;
		if (l0 < 8) {
			const float* lp = reinterpret_cast<const float*>(&rs.xfMem[0x600 + 16 * l0 + 10]);
			float d[3] = {lp[0] - vp[0], lp[1] - vp[1], lp[2] - vp[2]};
			const float dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]), nlen = sqrtf(vn[0] * vn[0] + vn[1] * vn[1] + vn[2] * vn[2]);
			if (dl > 0.f && nlen > 0.f) nl = (vn[0] * d[0] + vn[1] * d[1] + vn[2] * d[2]) / (dl * nlen);
		}
		fprintf(stderr, "[light] vertex 0: pm %u normal %.3g %.3g %.3g -> view %.3g %.3g %.3g, at %.4g %.4g %.4g, N.L %.3f\n", pm,
		        nr[0], nr[1], nr[2], vn[0], vn[1], vn[2], vp[0], vp[1], vp[2], nl);
		fprintf(stderr, "[light]   position rows %.3g %.3g %.3g / %.3g %.3g %.3g / %.3g %.3g %.3g, normal rows %.3g %.3g %.3g / %.3g %.3g %.3g / %.3g %.3g %.3g\n",
		        m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], nm[0], nm[1], nm[2], nm[3], nm[4], nm[5], nm[6], nm[7], nm[8]);
	}
	fprintf(stderr,
	        "[light] frame %u chan %d/%d ctrl %04x/%04x (mat from %s, amb from %s, diffuse %u, atten %s) mat %08x amb %08x "
	        "lights %02x%s%s\n",
	        s_rFrames, ch, cha, cctrl & 0x7FFF, actrl & 0x7FFF, (cctrl & 1) ? "vertex" : "reg", ((cctrl >> 6) & 1) ? "vertex" : "reg",
	        (cctrl >> 7) & 3, !((cctrl >> 9) & 1) ? "none" : ((cctrl >> 10) & 1) ? "spot" : "spec", rs.xfReg[XFR_MAT0 + ch],
	        rs.xfReg[XFR_AMB0 + ch], mask, hasNrm ? "" : " (no normals)", hasClr ? "" : " (no colours)");

	for (int i = 0; i < 8; i++) {
		if (!(mask & (1u << i))) continue;
		const uint32_t* w = &rs.xfMem[0x600 + 16 * i];
		float f[12];
		memcpy(f, w + 4, sizeof f);
		fprintf(stderr, "[light]   light %d colour %08x cos %.3g %.3g %.3g dist %.3g %.3g %.3g pos %.4g %.4g %.4g dir %.3g %.3g %.3g\n", i,
		        w[3], f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
	}
}

// Off-screen culling within a resident batch (render side): the chunks (kChunk indices) of its spans
// whose boxes lie wholly outside the clip volume (past one edge of the view, or behind the camera) are
// left out of its index list; the rest are drawn as one list, as several spans are. Exact: the GPU
// draws nothing outside the clip volume. The front half leaves out whole runs only, with a quarter of
// the view as a margin (gx_fifo.cpp's dlRunOffscreen), so a map piece with a corner on screen was drawn
// whole: 14-28% of the triangles drawn in Bianco Hills, Delfino Plaza and Pianta Village (Azahar) were
// in chunks of 32 triangles wholly off screen. Not batches with per-vertex matrices.
// Off: autorun.txt chunk_cull = off, or L held at launch (as gx_fifo.cpp's culling).
extern "C" void GX3DS_SetChunkCull(int on) { s_chunkCull = on != 0; }
extern "C" int GXPC_CullOff;  // gx_fifo.cpp (patch 0014): culling off
static std::vector<IdxSpan> r_vis;
// The indices of the batch left to draw; r_spans and r_nspans point at r_vis when some were left out.
static uint32_t chunkCull(uint32_t nidx, uint32_t pm) {
	if (!s_chunkCull || GXPC_CullOff || !r_spans || r_amtx || r_class != PRIM_TRIS) return nidx;
	// Clip-space x, y and w as rows over (x, y, z, 1) in model space (GX's projection: perspective
	// x = P0 vx + P1 vz, y = P2 vy + P3 vz, w = -vz; orthographic x = P0 vx + P1, y = P2 vy + P3, w = 1).
	float m[12], P[6];
	memcpy(m, &rs.xfMem[4 * pm], sizeof m);
	memcpy(P, &rs.xfReg[XFR_PROJ], sizeof P);
	const bool ortho = rs.xfReg[XFR_PROJ + 6] & 1;
	float X[4], Y[4], W[4];
	for (int k = 0; k < 4; k++) {
		if (!ortho) {
			X[k] = P[0] * m[k] + P[1] * m[8 + k];
			Y[k] = P[2] * m[4 + k] + P[3] * m[8 + k];
			W[k] = -m[8 + k];
		} else {
			X[k] = P[0] * m[k] + (k == 3 ? P[1] : 0.f);
			Y[k] = P[2] * m[4 + k] + (k == 3 ? P[3] : 0.f);
			W[k] = k == 3 ? 1.f : 0.f;
		}
	}
	// A point is off screen past an edge when one of these is negative: w + x, w - x, w + y, w - y, w.
	float E[5][4], A[5][3];
	for (int k = 0; k < 4; k++) {
		E[0][k] = W[k] + X[k];
		E[1][k] = W[k] - X[k];
		E[2][k] = W[k] + Y[k];
		E[3][k] = W[k] - Y[k];
		E[4][k] = W[k];
	}
	for (int e = 0; e < 5; e++)
		for (int k = 0; k < 3; k++) A[e][k] = fabsf(E[e][k]);
	// Never in an orthographic draw or a map pass (#190): those are the goop map's paint stamps, a
	// few map texels each but stretched over the ground once drawn, so their size here says nothing
	// about their size on screen (and an orthographic draw's size does not shrink with distance).
	const bool tiny = s_tinyPx > 0.f && !ortho && !s_mapOn;
	// The whole batch first: its runs' box inside every plane (by a margin, for rounding) keeps
	// every chunk, as each chunk's box holds some of its vertices. Without tiny_draws that is the
	// answer. With it, the chunks' box (ulo, uhi below) holds the runs' box: its nearest w no farther
	// and its sides no shorter, so a runs' box clearly behind the eye or at least s_tinyPx (by a margin)
	// gives the chunks' box the same answer: drawn. Anything else goes through the chunks.
	// The planes the chunks are tested against: only those the runs' box crosses. A plane the runs'
	// box is wholly inside leaves out no chunk, as each chunk's box holds some of the runs' vertices;
	// testing the chunks against all five cost 2-4 ms of the render thread a frame (New 3DS).
	int planes[5] = {0, 1, 2, 3, 4}, nplanes = 5;
	if (r_bbox && r_bbox[0] <= r_bbox[3]) {
		const float* b = r_bbox;
		const float cx = 0.5f * (b[0] + b[3]), cy = 0.5f * (b[1] + b[4]), cz = 0.5f * (b[2] + b[5]);
		const float ex = 0.5f * (b[3] - b[0]), ey = 0.5f * (b[4] - b[1]), ez = 0.5f * (b[5] - b[2]);
		bool inside = true;
		nplanes = 0;
		for (int e = 0; e < 5; e++) {
			const float d = E[e][0] * cx + E[e][1] * cy + E[e][2] * cz + E[e][3];
			const float r = A[e][0] * ex + A[e][1] * ey + A[e][2] * ez;
			if (d + r < 0.f) {
				// Every vertex of the runs past one plane: none of their triangles reaches the screen.
				s_ccIdx[0] += nidx;
				s_ccIdx[1] += nidx;
				s_ccBatches[0]++;
				s_ccBatches[1]++;
				return 0;
			}
			if (!(d - r > 1e-4f * (fabsf(d) + r))) inside = false, planes[nplanes++] = e;  // (not finite: tested)
		}
		bool keep = inside && !tiny;
		if (inside && tiny) {
			const float wNear = W[0] * cx + W[1] * cy + W[2] * cz + W[3] - (fabsf(W[0]) * ex + fabsf(W[1]) * ey + fabsf(W[2]) * ez);
			const float hx = fabsf(X[0]) * ex + fabsf(X[1]) * ey + fabsf(X[2]) * ez;
			const float hy = fabsf(Y[0]) * ex + fabsf(Y[1]) * ey + fabsf(Y[2]) * ez;
			if (wNear < -1.0f) {
				keep = true;
			} else if (wNear > 0.f) {
				float kx, ky;
				pica_render_scale(&kx, &ky);
				const float vw = fabsf(xff(XFR_VIEWPORT)), vh = fabsf(xff(XFR_VIEWPORT + 1)) / efbRowScale();
				const float px = std::max(hx * vw * kx, hy * vh * ky) / wNear;
				keep = px >= 1.01f * s_tinyPx;  // (not finite: false)
			}
		}
		if (keep) {
			s_ccIdx[0] += nidx;
			s_ccBatches[0]++;
			s_ccWhole++;
			return nidx;
		}
	}
	r_vis.clear();
	uint32_t vis = 0;
	float ulo[3] = {INFINITY, INFINITY, INFINITY}, uhi[3] = {-INFINITY, -INFINITY, -INFINITY};  // the chunks left (tiny_draws)
	for (uint32_t si = 0; si < r_nspans; si++) {
		const IdxSpan& sp = r_spans[si];
		for (uint32_t k = 0; k < sp.n;) {
			const uint32_t c = (sp.at + k) / kChunk;
			const uint32_t end = std::min(sp.n, (c + 1) * kChunk - sp.at);
			bool off = false;
			if (sp.box) {
				const float* b = sp.box + 6 * c;
				const float cx = 0.5f * (b[0] + b[3]), cy = 0.5f * (b[1] + b[4]), cz = 0.5f * (b[2] + b[5]);
				const float ex = 0.5f * (b[3] - b[0]), ey = 0.5f * (b[4] - b[1]), ez = 0.5f * (b[5] - b[2]);
				for (int pi = 0; pi < nplanes && !off; pi++) {
					// the box's largest value of the plane's expression: below 0, every point is past it
					const int e = planes[pi];
					const float d = E[e][0] * cx + E[e][1] * cy + E[e][2] * cz + E[e][3];
					const float r = A[e][0] * ex + A[e][1] * ey + A[e][2] * ez;
					off = d + r < 0.f;  // (not finite: false)
				}
			}
			if (!off) {
				if (tiny) {
					if (sp.box) {
						const float* b = sp.box + 6 * c;
						for (int a = 0; a < 3; a++) ulo[a] = std::min(ulo[a], b[a]), uhi[a] = std::max(uhi[a], b[3 + a]);
					} else {
						ulo[0] = -INFINITY;  // (no box: never tiny)
					}
				}
				if (!r_vis.empty() && r_vis.back().idx + r_vis.back().n == sp.idx + k) r_vis.back().n += end - k;
				else r_vis.push_back(IdxSpan{sp.idx + k, end - k, sp.box, sp.at + k});
				vis += end - k;
			}
			k = end;
		}
	}
	s_ccIdx[0] += nidx;
	s_ccIdx[1] += nidx - vis;
	s_ccBatches[0]++;
	s_ccBatches[1] += vis == 0;
	if (tiny && vis) {
		// The chunks left as one box: its half-size across and down over its nearest w, in drawn pixels.
		const float cx = 0.5f * (ulo[0] + uhi[0]), cy = 0.5f * (ulo[1] + uhi[1]), cz = 0.5f * (ulo[2] + uhi[2]);
		const float ex = 0.5f * (uhi[0] - ulo[0]), ey = 0.5f * (uhi[1] - ulo[1]), ez = 0.5f * (uhi[2] - ulo[2]);
		const float wNear = W[0] * cx + W[1] * cy + W[2] * cz + W[3] - (fabsf(W[0]) * ex + fabsf(W[1]) * ey + fabsf(W[2]) * ez);
		const float hx = fabsf(X[0]) * ex + fabsf(X[1]) * ey + fabsf(X[2]) * ez;
		const float hy = fabsf(Y[0]) * ex + fabsf(Y[1]) * ey + fabsf(Y[2]) * ez;
		if (wNear > 0.f && hx >= 0.f && hy >= 0.f) {  // (not finite: drawn)
			float kx, ky;
			pica_render_scale(&kx, &ky);
			const float vw = fabsf(xff(XFR_VIEWPORT)), vh = fabsf(xff(XFR_VIEWPORT + 1)) / efbRowScale();
			const float px = std::max(hx * vw * kx, hy * vh * ky) / wNear;
			if (px < s_tinyPx) {
				s_tinyN[0] += 1, s_tinyIdx[0] += vis;
				if (2.f * vw < 64.f) s_tinyN[1] += 1, s_tinyIdx[1] += vis;
				if (ortho) s_tinyN[2] += 1, s_tinyIdx[2] += vis;
				return 0;
			}
		}
	}
	if (vis == nidx) return nidx;
	r_spans = r_vis.data();
	r_nspans = uint32_t(r_vis.size());
	r_nidx = vis;
	return vis;
}
// What the GPU-path heat haze (drawHazeGpu) changes in a draw's texture coordinates: unit 0's
// lookup moved by a fixed offset (normalised coordinates of its texture, added after the divide),
// and unit 1's coordinate scaled (the indirect stage's RAS1_SS).
// With ind: unit 0's coordinate moved per vertex instead (drawIndGpu): offsets from ind's texture at
// each vertex's indirect coordinate, read at level of detail lod, sent as an attribute (v7).
struct IndUnit;
struct GpuUnitAdjust {
	float off0[2];
	float scale1[2];
	const IndUnit* ind;
	float lod;
};
static void indVertexOffsets(const IndUnit& d, float lod, const VtxFmtLayout& L, const uint8_t* v0, uint32_t from, uint32_t to,
                             const uint8_t defTex[8], const float copyScale[2], float* out);
static bool drawGpu(const VtxFmtLayout& L, uint32_t n, uint32_t nidx, const TevSetup& tev, bool debug,
                    PicaTex* const utex[PICA_MAX_TEX], const EfbCopy* const ucopy[PICA_MAX_TEX],
                    const int ucoord[PICA_MAX_TEX], PicaState& st, const GpuUnitAdjust* adj = nullptr) {
	PICA_RZONE(RZ_UNIFORMS);
	if (s_tracing) return gpuFail(FB_TRACE, n);
	if (rs.xfReg[0x05] != 0) return gpuFail(FB_NOCLIP, n);
	if (n == 0 || n > 0xFFFF) return gpuFail(FB_SIZE, n);
	const bool hasMtx = (r_fmt & VF_MTX) != 0, hasNrm = (r_fmt & VF_NRM) != 0;
	const uint32_t defPm = rs.xfReg[XFR_MATIDX_A] & 63;
	PICA_RZONE(RZ_U_CULL);
	nidx = chunkCull(nidx, defPm);
	PICA_RZONE(RZ_UNIFORMS);
	if (nidx == 0) return true;  // wholly off screen
	const uint32_t matA = rs.xfReg[XFR_MATIDX_A], matB = rs.xfReg[XFR_MATIDX_B];
	const uint8_t defTex[8] = {uint8_t((matA >> 6) & 63),  uint8_t((matA >> 12) & 63), uint8_t((matA >> 18) & 63),
	                           uint8_t((matA >> 24) & 63), uint8_t(matB & 63),         uint8_t((matB >> 6) & 63),
	                           uint8_t((matB >> 12) & 63), uint8_t((matB >> 18) & 63)};
	// Position matrix rows: the shader indexes rows idx..idx+2 of the 30 it holds.
	if (hasMtx && r_amtx) {
		if (r_pnMax > PICA_GX_MTX_ROWS - 3) return gpuFail(FB_PNMTX, n);
	} else if (hasMtx) {
		for (uint32_t i = 0; i < n; i++)
			if (r_verts[size_t(i) * r_stride + L.mtx] > PICA_GX_MTX_ROWS - 3) return gpuFail(FB_PNMTX, n);
	} else if (defPm > PICA_GX_MTX_ROWS - 3) {
		return gpuFail(FB_PNMTX, n);
	}

	// Colour channel, as the CPU loop: rgb of channel ch, alpha of channel cha.
	const int ch = debug ? 0 : tev.rasRgbChan, cha = debug ? 0 : tev.rasAChan;
	const uint32_t cctrl = rs.xfReg[XFR_COLOR0CTRL + ch], actrl = rs.xfReg[XFR_ALPHA0CTRL + cha],
	               mat = rs.xfReg[XFR_MAT0 + ch], amat = rs.xfReg[XFR_MAT0 + cha];
	const bool hasClr = (r_fmt & (VF_CLR0 << ch)) != 0, hasAClr = (r_fmt & (VF_CLR0 << cha)) != 0;
	const bool clrFromVtx = !debug && (cctrl & 1) && hasClr, alphaFromVtx = (actrl & 1) && hasAClr;
	if (clrFromVtx && alphaFromVtx && ch != cha) return gpuFail(FB_TWOCOLOURS, n);  // one colour attribute
	const int clrField = clrFromVtx ? ch : alphaFromVtx ? cha : -1;
	const uint32_t amb = rs.xfReg[XFR_AMB0 + ch], aamb = rs.xfReg[XFR_AMB0 + cha];
	const bool litC = ((cctrl >> 1) & 1) && !chanSaturated(cctrl, amb, false),
	           litA = ((actrl >> 1) & 1) && !chanSaturated(actrl, aamb, true);
	const bool lit = !debug && (litC || litA) && hasNrm && s_lightMode < 2;
	if (s_verbose && ((cctrl >> 1) & 1)) logLighting(ch, cha, hasNrm, hasClr, L, defPm);

	PICA_RZONE(RZ_U_TEXGEN);
	PicaGxUniforms u;
	memset(&u, 0, sizeof u);
	PicaGxLayout lay;
	memset(&lay, 0, sizeof lay);
	lay.stride = uint16_t(r_stride);
	lay.off_nrm = lay.off_clr = lay.off_mtx = -1;
	lay.off_tex[0] = lay.off_tex[1] = lay.off_tex[2] = -1;
	lay.fixed_idx = int16_t(defPm);
	if (hasMtx) lay.off_mtx = int16_t(L.mtx);
	if (clrField >= 0) lay.off_clr = int16_t(L.clr[clrField]);
	bool needNrm = lit;

	// Texture units: source selection and the composed rows.
	int slotAttr[3] = {-1, -1, -1};  // texture coordinate attribute (0-7) in source slots a, b, c
	bool pdvNo = false;              // a unit 1 or 2 that is not divided per vertex
	u.TQ1[3] = 1;                    // (divided by 1 when not projective)
	for (int un = 0; un < PICA_MAX_TEX; un++) {
		if (!utex[un]) continue;
		const int coord = ucoord[un];
		const uint32_t tg = rs.xfReg[XFR_TEXGEN + coord];
		const uint32_t proj = (tg >> 1) & 1, form = (tg >> 2) & 1, type = (tg >> 4) & 7, row = (tg >> 7) & 31;
		// A projective texgen (with gx_proj.v.pica, pica_gx_projective): unit 0's q goes out as
		// texcoord0w, divided per pixel; units 1 and 2's are divided per vertex, by one q row.
		const bool projQ = proj && type == 0;
		if (projQ && !pica_gx_projective()) return gpuFail(FB_TEXGEN_PROJ, n);
		// A colour texgen: the shader's lit colour (W[2u+1].y) is the channel's whose rgb it computes.
		if (type == 2 || type == 3) {
			if (int(type - 2) != ch) return gpuFail(FB_TEXGEN_TYPE, n);
			u.W[2 * un + 1][1] = 1;
		}

		float* w0 = u.W[2 * un];
		if (row == 0) {
			w0[0] = 1;
		} else if (row == 1 && hasNrm) {
			w0[1] = 1;
			needNrm = true;
		} else if (row >= 5 && row <= 12 && (r_fmt & (VF_TEX0 << (row - 5)))) {
			const int a = int(row - 5);
			int slot = 0;
			while (slot < 3 && slotAttr[slot] >= 0 && slotAttr[slot] != a) slot++;
			if (slot == 3) return gpuFail(FB_TEXGEN_SRC, n);
			slotAttr[slot] = a;
			if (slot < 2) w0[2 + slot] = 1;
			else u.W[2 * un + 1][0] = 1;
		} else if (type == 0) {
			return gpuFail(FB_TEXGEN_SRC, n);  // a constant through the texture matrix: not expressible here
		}
		// (Emboss texgens with any other source: the CPU path passes its default (0, 0) through, as
		// zero weights do here.)
		float R[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 1}};  // s, t, q
		if (type != 0) {
			// Emboss and colour texgens: the source's (s, t), with no texture or post matrix (texCoord;
			// a colour texgen's source is the channel's lit red and green).
			const float id[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
			memcpy(R, id, sizeof id);
			goto efbRect;
		}
		{
		// Texture matrix: the default index, or the per-vertex one when it is the same everywhere.
		uint32_t tm = defTex[coord];
		if (hasMtx && r_amtx) {
			tm = r_texMtx[coord];
			if (tm == 0xFF) return gpuFail(FB_TEXMTX_VARIES, n);
		} else if (hasMtx) {
			tm = r_verts[L.mtx + 1 + coord];
			for (uint32_t i = 1; i < n; i++)
				if (r_verts[size_t(i) * r_stride + L.mtx + 1 + coord] != tm) return gpuFail(FB_TEXMTX_VARIES, n);
		}
		const float* m = reinterpret_cast<const float*>(&rs.xfMem[tm * 4]);
		for (int r = 0; r < (projQ ? 3 : 2); r++) memcpy(R[r], m + 4 * r, 16);
		if (row >= 5 || form == 0)  // the source's third component is 1 (AB11; texture attributes)
			for (int r = 0; r < 3; r++) R[r][3] += R[r][2], R[r][2] = 0.f;
		// (t0, t1, t2) through the post matrix (t2 = 1 unless projective)
		if (rs.xfReg[XFR_DUALTEX] & 1) {
			const uint32_t post = rs.xfReg[XFR_POSTTEX + coord];
			if ((post >> 8) & 1) return gpuFail(FB_POST_NORMALISE, n);  // normalised before the post matrix
			const float* pm = reinterpret_cast<const float*>(&rs.xfMem[0x500 + (post & 63) * 4]);
			if (!projQ && (pm[8] != 0.f || pm[9] != 0.f)) return gpuFail(FB_POST_PROJ, n);  // varying third component: divided per vertex
			float Q[3][4];
			for (int r = 0; r < 3; r++)
				for (int k = 0; k < 4; k++)
					Q[r][k] = pm[4 * r] * R[0][k] + pm[4 * r + 1] * R[1][k] + pm[4 * r + 2] * R[2][k] + (k == 3 ? pm[4 * r + 3] : 0.f);
			if (!projQ) {  // a constant third component: divided here
				const float c = Q[2][3];
				if (c != 0.f && c != 1.f)
					for (int r = 0; r < 2; r++)
						for (int k = 0; k < 4; k++) Q[r][k] /= c;
				const float one[4] = {0, 0, 0, 1};
				memcpy(Q[2], one, sizeof one);
			}
			memcpy(R, Q, sizeof R);
		}
		}
	efbRect:
		if (adj && adj->ind) {
			// (unit 0's offsets: per vertex, below)
		} else if (adj && un == 0)  // s / q + o = (s + o q) / q
			for (int k = 0; k < 4; k++) R[0][k] += adj->off0[0] * R[2][k], R[1][k] += adj->off0[1] * R[2][k];
		else if (adj && un == 1)
			for (int k = 0; k < 4; k++) R[0][k] *= adj->scale1[0], R[1][k] *= adj->scale1[1];
		if (const EfbCopy* cp = ucopy[un]) {  // through the copy's source rectangle into its texture's window
			float as, bs, at, bt;
			copyMap(cp, as, bs, at, bt);
			// (s / q) * a + b = (s a + q b) / q
			for (int k = 0; k < 4; k++) {
				R[0][k] = R[0][k] * as + R[2][k] * bs;
				R[1][k] = R[1][k] * at + R[2][k] * bt;
			}
		}
		float us, ut;
		if (pica_tex_uv_scale(utex[un], &us, &ut))  // an image in the texture's corner (movie_upload pad)
			for (int k = 0; k < 4; k++) R[0][k] *= us, R[1][k] *= ut;
		memcpy(u.T[2 * un], R[0], 16);
		memcpy(u.T[2 * un + 1], R[1], 16);
		if (un == 0) memcpy(u.TQ, R[2], 16);
		if (un > 0) {  // units 1 and 2: projective ones divided per vertex, with one q row (TQ1, pdv)
			if (projQ) {
				bool same = true;
				if (u.pdv)
					for (int k = 0; k < 4; k++) same &= fabsf(R[2][k] - u.TQ1[k]) <= 1e-5f * (1.0f + fabsf(u.TQ1[k]));
				// all or none, one q row, and unit 0 projective (its flag turns the division on)
				if (pdvNo || !same || !st.proj0) return gpuFail(FB_TEXGEN_PROJ, n);
				memcpy(u.TQ1, R[2], 16);
				u.pdv = 1;
			} else {
				if (u.pdv) return gpuFail(FB_TEXGEN_PROJ, n);
				pdvNo = true;
			}
		}
		if (un == 0 && st.proj0 != projQ) {
			st.proj0 = projQ;
			if (++s_stGen == 0) s_stGen = 1;
		}
	}
	if (!utex[0] && st.proj0) {
		st.proj0 = false;
		if (++s_stGen == 0) s_stGen = 1;
	}
	for (int sl = 0; sl < 3; sl++)
		if (slotAttr[sl] >= 0) lay.off_tex[sl] = int16_t(L.tex[slotAttr[sl]]);
	if (needNrm && hasNrm) lay.off_nrm = int16_t(L.nrm);
	if (adj && adj->ind) lay.ind_off = 1;

	// Colour: vertex * CS + CM, shaded when lit.
	PICA_RZONE(RZ_U_LIGHT);
	uint8_t dbg[3] = {0, 0, 0};
	if (debug) debugColor(hasMtx ? r_verts[L.mtx] : defPm, r_verts, r_stride, nidx, dbg);
	const float k255 = 1.0f / 255.0f;
	const float rgbMat[3] = {debug ? dbg[0] * k255 : float((mat >> 24) & 0xFF) * k255,
	                         debug ? dbg[1] * k255 : float((mat >> 16) & 0xFF) * k255,
	                         debug ? dbg[2] * k255 : float((mat >> 8) & 0xFF) * k255};
	for (int c = 0; c < 3; c++) {
		u.CS[c] = clrFromVtx ? 1.f : 0.f;
		u.CM[c] = clrFromVtx ? 0.f : rgbMat[c];
	}
	u.CS[3] = alphaFromVtx ? 1.f : 0.f;
	u.CM[3] = alphaFromVtx ? 0.f : float(amat & 0xFF) * k255;
	// GX lighting (gxLighting): with normals, in the shader (up to two lights, no specular ones; else
	// the CPU path); without, the lights' diffuse terms are 0 and the factor is one for the draw.
	if (!debug && (((cctrl >> 1) & 1) || ((actrl >> 1) & 1))) {
		if (!lit) {
			float f[4];
			const float origin[3] = {0, 0, 0};
			gxLightsChanged();
			gxLighting(cctrl, actrl, amb, aamb, origin, nullptr, nullptr, nullptr, f);
			for (int c = 0; c < 4; c++) u.CS[c] *= f[c], u.CM[c] *= f[c];
		} else {  // (a part litC / litA leaves out comes out at 1: ambient 1, no lights)
			const uint32_t maskC = litC ? chanLights(cctrl) : 0, maskA = litA ? chanLights(actrl) : 0;
			// Why a lit draw goes to the CPU path, once per setup (renderer log).
			auto lightFail = [&](const char* why, int light) {
				if (s_verbose) {
					static uint64_t said[64];
					static int nSaid;
					const uint64_t key = uint64_t(cctrl) << 48 ^ uint64_t(actrl) << 32 ^ amb ^ uint64_t(aamb) << 7 ^ uintptr_t(why);
					bool seen = false;
					for (int i = 0; i < nSaid; i++) seen |= said[i] == key;
					if (!seen && nSaid < 64) {
						said[nSaid++] = key;
						GxLight l{};
						if (light >= 0) gxLight(light, l);
						fprintf(stderr, "[light] CPU path (%s): ctrl %04x/%04x amb %08x %08x, light %d cos %.3g %.3g %.3g dist %.3g %.3g %.3g pos %.4g %.4g %.4g\n",
						        why, cctrl & 0x7FFF, actrl & 0x7FFF, amb, aamb, light, l.cosa[0], l.cosa[1], l.cosa[2], l.dista[0], l.dista[1],
						        l.dista[2], l.pos[0], l.pos[1], l.pos[2]);
					}
				}
				return gpuFail(FB_LIGHTS, n);
			};
			if (((cctrl >> 6) & 1) && litC) return lightFail("ambient from the vertex colour", -1);
			if (((actrl >> 6) & 1) && litA) return lightFail("alpha ambient from the vertex colour", -1);
			for (int c = 0; c < 3; c++) u.AMB[c] = litC ? float((amb >> (24 - 8 * c)) & 0xFF) * k255 : 1.f;
			u.AMB[3] = litA ? float(aamb & 0xFF) * k255 : 1.f;
			int nl = 0;
			const uint8_t* v0 = r_verts + size_t(r_spans ? r_bmin : 0) * r_stride;
			const float* pmx = xfMtx((hasMtx ? v0[L.mtx] : defPm) * 4);
			const float org[3] = {pmx[3], pmx[7], pmx[11]};  // the model's origin in view space
			for (uint32_t m = maskC | maskA; m; m &= m - 1) {
				const int i = __builtin_ctz(m);
				GxLight l;
				gxLight(i, l);
				const bool inC = ((maskC >> i) & 1) && !lightNegligible(cctrl, l, org),
				           inA = ((maskA >> i) & 1) && !lightNegligible(actrl, l, org);
				if (!inC && !inA) continue;
				// One slot lights colour, alpha or both with one diffuse function and attenuation. A light the
				// two channels treat differently (Bowser: colour diffuse sign, alpha clamp) takes a slot for
				// each, colour's and alpha's: the shader adds each slot's terms to its own components only.
				const bool same = !(inC && inA) || (chanAttn(cctrl) == chanAttn(actrl) &&
				                                    gxLightFlat(cctrl, l) == gxLightFlat(actrl, l) &&
				                                    chanDiffuse(cctrl) == chanDiffuse(actrl));
				const char* why = nullptr;
				auto slot = [&](uint32_t ctrl, bool useC, bool useA) {
					const int flat = gxLightFlat(ctrl, l);  // 1: no attenuation, 0: no light, -1: attenuated
					if (flat == 0) return;  // (no light from it)
					const bool blackC = l.col[0] == 0.f && l.col[1] == 0.f && l.col[2] == 0.f;
					if ((!useC || blackC) && (!useA || l.col[3] == 0.f)) return;  // (adds nothing)
					if (nl == 2) { why = same ? "more than 2 lights" : "more than 2 lights (colour and alpha apart)"; return; }
					memcpy(u.LP[nl], l.pos, 12);
					for (int c = 0; c < 3; c++) u.LC[nl][c] = useC ? l.col[c] : 0.f;
					u.LC[nl][3] = useA ? l.col[3] : 0.f;
					const uint32_t dfn = chanDiffuse(ctrl);
					u.LF[nl][0] = dfn == 2 ? 0.f : -1e20f;
					u.LF[nl][1] = dfn == 0 ? 0.f : 1.f;
					u.LF[nl][2] = dfn == 0 ? 1.f : 0.f;
					if (flat < 0) {  // attenuated: a spot light, or a specular one (its term replaces the diffuse one)
						const bool spec = chanAttn(ctrl) == 1;
						if (spec && dfn != 0) { why = "specular with a diffuse term"; return; }  // (GXSetChanCtrl never sets it)
						u.attn |= uint8_t((spec ? 0x10u : 1u) << nl);
						memcpy(u.LA[nl], l.cosa, 12);
						memcpy(u.LK[nl], l.dista, 12);
						memcpy(u.LD[nl], l.dir, 12);
					}
					nl++;
				};
				if (same) slot(inC ? cctrl : actrl, inC, inA);
				else {
					slot(cctrl, true, false);
					if (!why) slot(actrl, false, true);
				}
				if (why) return lightFail(why, i);
			}
			u.lit = 1;
			u.lights = uint8_t(nl);
			if (s_lightMode == 1) u.attn = 0;
		}
	}

	// View space -> EFB pixels and GameCube depth (homogeneous), as the CPU loop computes them.
	PICA_RZONE(RZ_U_PROJ);
	// O depends only on these 13 XF words and the row scale: kept from the last draw while they hold
	// the same bits (most draws of a frame share one projection), so the same O, bit for bit.
	const bool ortho = rs.xfReg[XFR_PROJ + 6] & 1;
	const float rowScale = efbRowScale();
	const float vsx = xff(XFR_VIEWPORT);
	static uint32_t s_oKey[14];
	static bool s_oValid;
	static float O[4][4];
	uint32_t key[14];
	memcpy(key, &rs.xfReg[XFR_PROJ], 7 * 4);
	memcpy(key + 7, &rs.xfReg[XFR_VIEWPORT], 6 * 4);
	memcpy(key + 13, &rowScale, 4);
	uint32_t d = !s_oValid;  // (word by word: newlib's memcmp goes a byte at a time)
	for (int i = 0; i < 14; i++) d |= key[i] ^ s_oKey[i];
	if (d) {
		memcpy(s_oKey, key, sizeof key);
		s_oValid = true;
		const float p0 = xff(XFR_PROJ), p1 = xff(XFR_PROJ + 1), p2 = xff(XFR_PROJ + 2), p3 = xff(XFR_PROJ + 3),
		            p4 = xff(XFR_PROJ + 4), p5 = xff(XFR_PROJ + 5);
		const float vsy = xff(XFR_VIEWPORT + 1) / rowScale, vsz = xff(XFR_VIEWPORT + 2);
		const float vcx = xff(XFR_VIEWPORT + 3) - 342.0f, vcy = (xff(XFR_VIEWPORT + 4) - 342.0f) / rowScale,
		            vcz = xff(XFR_VIEWPORT + 5);
		float C[4][4];
		if (!ortho) {
			const float c[4][4] = {{p0, 0, p1, 0}, {0, p2, p3, 0}, {0, 0, p4, p5}, {0, 0, -1, 0}};
			memcpy(C, c, sizeof C);
		} else {
			const float c[4][4] = {{p0, 0, 0, p1}, {0, p2, 0, p3}, {0, 0, p4, p5}, {0, 0, 0, 1}};
			memcpy(C, c, sizeof C);
		}
		for (int k = 0; k < 4; k++) {
			O[0][k] = vsx * C[0][k] + vcx * C[3][k];
			O[1][k] = vsy * C[1][k] + vcy * C[3][k];
			// (GameCube depth - 1) w (pica_draw.c's depth), in double: the - 1 cancels most of it.
			O[2][k] = float((double(vsz) * C[2][k] + double(vcz) * C[3][k]) / 16777215.0 - C[3][k]);
			O[3][k] = C[3][k];
		}
	}
	// Stereo (#87): x + s (w - kEyeConverge), w = -z: no shift at kEyeConverge, s at infinity.
	// Stereo (#87): perspective draws on the screen, x + s max(w - kEyeConverge, 0) (the shader):
	// the far away up to s, nothing nearer than kEyeConverge out of the screen, where the 2D is.
	pica_gx_eye(s_eye >= 0 && !ortho && stereoView(vsx) ? s_eyeShift : 0.0f, kEyeConverge);
	pica_gx_projection(O, &u);

	// Matrix rows, refreshed where XF memory changed (renderState, renderXFWord).
	PICA_RZONE(RZ_U_ROWS);
	const uint32_t dirty = s_posDirty;
	if (s_xfDirty) {
		for (uint32_t m = s_posDirty; m; m &= m - 1) {
			const int r = __builtin_ctz(m);
			memcpy(s_posRows[r], &rs.xfMem[4 * r], 16);
		}
		for (uint32_t m = s_nrmDirty; m; m &= m - 1) {
			const int r = __builtin_ctz(m);
			memcpy(s_nrmRows[r], &rs.xfMem[kXfNrm + 3 * r], 12);
			s_nrmRows[r][3] = 0.f;
		}
		s_posDirty = s_nrmDirty = 0;
		s_xfDirty = false;
	}

	void* vb;
	uint16_t* ib;
	{
		PerfScope ps(PERF_XFORM);
		PICA_RZONE(RZ_XFORM);
		const bool inPlace = r_arena != nullptr;  // decoded into the ring and claimed: drawn where it is
		// A resident batch of one span draws its indices where they are stored; one of several
		// (its page's runs not stored one after another) copies them into the ring, as every draw
		// costs the GPU a pipeline drain and its vertex cache.
		const bool oneSpan = r_spans && r_nspans == 1 && s_idxInPlace;
		const bool rebase = r_spans && !s_idxInPlace;
		if (r_spans) {
			s_spanBatches++;
			s_spansDrawn += r_nspans;
			if (!oneSpan) s_spanCopies++;
		}
		if (!pica_alloc_raw(inPlace ? 0 : n * r_stride, oneSpan ? 0 : nidx, &vb, &ib)) return true;  // ring full: dropped
		if (inPlace) vb = const_cast<uint8_t*>(r_verts) + (rebase ? size_t(r_bmin) * r_stride : 0);
		else memcpy(vb, r_verts, size_t(n) * r_stride);
		if (inPlace) {  // the GPU reads the page's VRAM copy if it has one (the CPU above, the page)
			const uint8_t* at = static_cast<const uint8_t*>(
			    pica_vertex_vram(r_arena, arenaGeneration(), r_bmin * r_stride, r_count * r_stride));
			vb = const_cast<uint8_t*>(at) + (static_cast<uint8_t*>(vb) - r_arena);
		}
		if (oneSpan) {
			ib = const_cast<uint16_t*>(r_spans[0].idx);
		} else if (rebase) {
			uint16_t* o = ib;
			const uint16_t b = uint16_t(r_bmin);
			for (uint32_t i = 0; i < r_nspans; i++)
				for (uint32_t k = 0; k < r_spans[i].n; k++) *o++ = uint16_t(r_spans[i].idx[k] - b);
		} else if (r_spans) {
			uint16_t* o = ib;
			for (uint32_t i = 0; i < r_nspans; i++) {
				memcpy(o, r_spans[i].idx, size_t(r_spans[i].n) * 2);
				o += r_spans[i].n;
			}
		} else {
			memcpy(ib, r_idx, size_t(nidx) * 2);
		}
		if (adj && adj->ind) {
			// Two floats a vertex, numbered as vb's vertices: the batch's own, [from, to). The buffer
			// starts `from` entries before the first, inside the ring when the ring holds that much
			// before it (the GPU never reads there), else at vertex 0.
			const uint8_t* cpu0 = r_verts + (rebase ? size_t(r_bmin) * r_stride : 0);
			const uint32_t from = r_spans && !rebase ? r_bmin : 0, to = rebase ? n - r_bmin : n;
			uint32_t avail;
			const uint8_t* tail = static_cast<const uint8_t*>(pica_ring_tail(&avail));
			const uint8_t* start = static_cast<const uint8_t*>(pica_ring_start());
			const uint32_t first = tail && size_t(tail - start) >= size_t(from) * 8 ? from : 0;
			void* mem;
			uint16_t* noIdx;
			if (to <= from || !pica_alloc_raw((to - first) * 8, 0, &mem, &noIdx)) return true;  // ring full: dropped
			float* base = static_cast<float*>(mem) - size_t(first) * 2;
			float cs[2] = {1.f, 1.f};
			if (const EfbCopy* cp = ucopy[0]) {  // (the offsets are in the GX texture's terms: through the copy's window)
				float as, bs, at, bt;
				copyMap(cp, as, bs, at, bt);
				cs[0] = as, cs[1] = at;
			}
			indVertexOffsets(*adj->ind, adj->lod, L, cpu0, from, to, defTex, cs, base);
			pica_gx_ind_off = base;
		}
	}
	PerfScope ps(PERF_SUBMIT);
	PICA_RZONE(RZ_SUBMIT);
	pica_draw_same = adj && adj->ind ? 0 : s_stGen;  // (a layout of its own: compared afresh)
	if (!pica_draw_gx(vb, n, &lay, ib, nidx, &u, dirty, s_posRows, s_nrmRows, &st)) {
		if (dirty) {  // the rows' uniforms were not compared: again at the next draw
			s_posDirty |= dirty;
			s_xfDirty = true;
		}
		return gpuFail(FB_LAYOUT, n);
	}
	s_gpuBatches++;
	return true;
}

// The CPU path wants a resident batch as the others are: its indices in one list, from its window's
// first vertex (r_verts and r_count moved there).
static std::vector<uint16_t> r_flat;
static void flattenSpans() {
	r_flat.resize(r_nidx);
	uint16_t* o = r_flat.data();
	for (uint32_t s = 0; s < r_nspans; s++)
		for (uint32_t i = 0; i < r_spans[s].n; i++) *o++ = uint16_t(r_spans[s].idx[i] - r_bmin);
	r_idx = r_flat.data();
	r_verts += size_t(r_bmin) * r_stride;
	r_count -= r_bmin;
	r_spans = nullptr;
	r_nspans = 0;
	r_bmin = 0;
}

// Indirect texturing, per vertex. GX offsets a stage's texture coordinates per pixel by a
// texel of another texture through a 2x3 matrix (water, Shadow Mario's colours); the PICA has
// no dependent reads, so the offset is taken at each vertex (the CPU path) and interpolated:
// right where the indirect texture is smooth across a triangle, coarser where it is not.
// Each kind has its own setting (settings.txt indirect_shadow_mario, indirect_heat_haze,
// indirect_water); off, a kind is drawn without its offsets, on the GPU path.
enum IndKind { IND_SHADOW_MARIO, IND_HEAT_HAZE, IND_WATER, IND_KINDS };
static bool s_indOn[IND_KINDS] = {true, true, false};  // water: off until it is cheaper (the CPU path)
static bool s_smGpu = true;  // indirect_shadow_mario: on, his offsets per vertex on the GPU path (drawIndGpu); split: the CPU path's
static int s_hazeMode = 2;  // indirect_heat_haze: 0 off, 1 split (CPU path), 2 GPU (drawHazeGpu)
static int s_hazeSteps = 2;      // indirect_heat_haze_steps: steps through the noise (drawHazeGpu)
static float s_hazeWarp = 1.f;   // indirect_heat_haze_warp: the offsets' scale (1: the GameCube's)
static bool s_hazeSharp = false; // indirect_heat_haze_sharp: each step blended over its middle quarter
// Each kind's split: pieces of at least s_indPiece EFB pixels of the part on screen, and at most
// s_indCap vertices a frame added by it (settings.txt indirect_heat_haze_piece and _vertices,
// indirect_water_piece and _vertices; Shadow Mario's fixed). Water's follows screen size only (its
// indirect textures repeat many times across a surface), the others' also one indirect texel a piece.
static float s_indPiece[IND_KINDS] = {8.f, 8.f, 32.f};
static uint32_t s_indCap[IND_KINDS] = {24000, 6000, 4000}, s_indUsed[IND_KINDS], s_indFrame;
extern "C" void GX3DS_SetIndirect(int shadowMario, int heatHaze, int water) {
	s_indOn[IND_SHADOW_MARIO] = shadowMario != 0, s_indOn[IND_HEAT_HAZE] = heatHaze != 0, s_indOn[IND_WATER] = water != 0;
	s_hazeMode = heatHaze;
}
extern "C" void GX3DS_SetShadowMarioGpu(int on) { s_smGpu = on != 0; }
extern "C" void GX3DS_SetHaze(int steps, int warpPercent, int sharp) {
	s_hazeSharp = sharp != 0;
	s_hazeSteps = steps < 1 ? 1 : steps > 4 ? 4 : steps;
	s_hazeWarp = float(warpPercent < 0 ? 0 : warpPercent > 100 ? 100 : warpPercent) / 100.f;
}
extern "C" void GX3DS_SetIndirectSplit(int kind, int piecePx, int maxVertices) {
	if (kind < 0 || kind >= IND_KINDS) return;
	int p = 4;
	while (p < piecePx && p < 128) p *= 2;  // a power of 2, 4..128
	s_indPiece[kind] = float(p);
	s_indCap[kind] = uint32_t(maxVertices < 0 ? 0 : maxVertices);
}

struct IndUnit {
	bool on;
	int coord;             // the indirect stage's texture coordinate
	float scale[2];        // its 2^-n (RAS1_SS)
	const uint8_t* texels; // the indirect texture, decoded RGBA, its smaller levels after it (indTexels)
	uint32_t w, h;
	int levels;            // levels held: w x h, then halved each to 1 x 1
	// Each level's size and first texel, and its wrap masks (size - 1 when a power of 2, else -1:
	// wrapped by division, which the ARM11 does in software), worked out once a draw rather than at
	// each of the thousands of vertices a split draw adds.
	struct Level {
		const uint8_t* at;
		const float* off; // the level's offsets (indOffsets)
		const int32_t* offq; // the same in 1/4096 texels of the unit's texture
		int w, h, maskW, maskH;
	} lv[11];
	bool repeat[2];        // its wrap (else clamp)
	float m[2][3];         // texels of the unit's texture per step of (s, t, u)
	int bias[3];           // -128 on the components the command biases (8-bit offsets)
	float size[2];         // the unit's texture size, texels
	uint64_t hash;         // the indirect texture's (indTexels)
	int map;               // its texture map
};

// Levels of a w x h texture's chain (each halved, to 1 x 1), and where level k starts, in texels.
static int indLevels(uint32_t w, uint32_t h) {
	int n = 1;
	while (w > 1 || h > 1) w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1, n++;
	return n;
}
static size_t indLevelStart(uint32_t w, uint32_t h, int k, uint32_t& lw, uint32_t& lh) {
	size_t at = 0;
	lw = w, lh = h;
	for (int i = 0; i < k; i++) at += size_t(lw) * lh, lw = lw > 1 ? lw / 2 : 1, lh = lh > 1 ? lh / 2 : 1;
	return at;
}

// The indirect texture of map, decoded on the CPU, with its levels each averaged from the one
// before (2 x 2 texels): kept across frames.
static const uint8_t* indTexels(int map, uint32_t& w, uint32_t& h, bool repeat[2], uint64_t& hashOut) {
	const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map)], tlutReg = rs.bp[bpTexReg(BP_TX_TLUT, map)];
	const uint32_t mode = rs.bp[bpTexReg(BP_TX_MODE0, map)];
	w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1;
	const uint32_t fmt = (img0 >> 20) & 15;
	repeat[0] = (mode & 3) != 0, repeat[1] = ((mode >> 2) & 3) != 0;
	const uint8_t* ptr = rs.texImage[map];
	if (!ptr || findEfbCopy(ptr) || texCopyDest(ptr)) return nullptr;
	// A stripped one (arena_strip): its disc bytes from the pack's raw entry, read once (it cannot
	// change) and kept by its key: the decode cache below holds 16 and turns over as a frame's
	// indirect draws pass, and an SD card read costs ~11 ms on a New 3DS. (A stage's few, ~160 KB
	// for the whole disc; dropped all at once past 64.)
	const TexStub* stub = texStub(ptr);
	static std::unordered_map<uint64_t, std::vector<uint8_t>> s_raw;
	// Kept across frames (a stage's few indirect textures, drawn many times a frame); the data is
	// hashed again once a frame, decoded again only when it changed.
	struct Entry {
		const uint8_t* ptr;
		uint32_t frame, img0, tlut, used;
		uint64_t hash;
		std::vector<uint8_t> rgba;
	};
	static Entry cache[16];
	static uint32_t clock;
	const bool ci = fmt == 8 || fmt == 9 || fmt == 10;
	const uint8_t* tlut = ci ? rs.tlutMem + ((tlutReg & 0x3FF) << 9) : nullptr;
	Entry* e = nullptr;
	for (Entry& c : cache)
		if (c.ptr == ptr && c.img0 == img0 && c.tlut == tlutReg) e = &c;
	if (e && e->frame == s_rFrames) {
		e->used = ++clock;
		hashOut = e->hash;
		return e->rgba.data();
	}
	uint64_t hash = stub ? stub->hash : hashBytes(ptr, texLevelBytes(fmt, w, h));
	if (tlut) hash ^= hashBytes(tlut, fmt == 10 ? 2 * 16384 : fmt == 9 ? 2 * 256 : 2 * 16) * 31;
	hashOut = hash;
	if (e && e->hash == hash) {
		e->frame = s_rFrames, e->used = ++clock;
		return e->rgba.data();
	}
	if (stub) {
		auto it = s_raw.find(stub->hash);
		if (it == s_raw.end()) {
			const TexprepPackEntry* pe = packRawEntry(stub->hash, w, h, fmt);
			std::vector<uint8_t> raw(pe ? pe->bytes : 0);
			if (pe && packRead(*pe, raw.data(), pe->bytes)) {
				if (s_raw.size() >= 64) s_raw.clear();
				it = s_raw.emplace(stub->hash, std::move(raw)).first;
				s_stubIndirect++;
			}
		}
		if (it == s_raw.end()) {
			static uint64_t s_said[16];
			int i = 0;
			while (i < 16 && s_said[i] && s_said[i] != stub->hash) i++;
			if (i < 16 && !s_said[i]) {
				s_said[i] = stub->hash;
				fprintf(stderr, "[strip] a stripped %lux%lu GX%lu texture %016llx used as an indirect texture, no raw copy: drawn without its offsets\n",
				        (unsigned long)w, (unsigned long)h, (unsigned long)fmt, (unsigned long long)stub->hash);
			}
			return nullptr;
		}
		ptr = it->second.data();
	}
	if (!e) {  // the least recently used
		e = &cache[0];
		for (Entry& c : cache)
			if (c.used < e->used) e = &c;
	}
	uint32_t lw, lh;
	const int nl = indLevels(w, h);
	e->rgba.resize((indLevelStart(w, h, nl, lw, lh)) * 4);
	decodeTexture(ptr, fmt, w, h, tlut, (tlutReg >> 10) & 3, e->rgba.data());
	for (int k = 1; k < nl; k++) {
		uint32_t pw, ph;
		const uint8_t* src = e->rgba.data() + indLevelStart(w, h, k - 1, pw, ph) * 4;
		uint8_t* dst = e->rgba.data() + indLevelStart(w, h, k, lw, lh) * 4;
		for (uint32_t y = 0; y < lh; y++)
			for (uint32_t x = 0; x < lw; x++)
				for (int c = 0; c < 4; c++) {
					const uint32_t x0 = std::min(2 * x, pw - 1), x1 = std::min(2 * x + 1, pw - 1);
					const uint32_t y0 = std::min(2 * y, ph - 1), y1 = std::min(2 * y + 1, ph - 1);
					dst[(y * lw + x) * 4 + c] = uint8_t((src[(y0 * pw + x0) * 4 + c] + src[(y0 * pw + x1) * 4 + c] +
					                                     src[(y1 * pw + x0) * 4 + c] + src[(y1 * pw + x1) * 4 + c] + 2) / 4);
				}
	}
	e->ptr = ptr, e->frame = s_rFrames, e->img0 = img0, e->tlut = tlutReg, e->hash = hash, e->used = ++clock;
	return e->rgba.data();
}

// Shadow Mario's material: two stages, a halftone between two colours whose lookup the
// indirect stage moves (settings.txt indirect_shadow_mario).
static bool isShadowMarioSetup(const TevSetup& t) {
	return t.numStages == 2 && t.colorEnv[0] == 0x08248F && t.colorEnv[1] == 0x08608A;
}

// Each texel's offset, (s, t) in the unit's normalised coordinates, in every level of d's indirect
// texture: what indOffset's bilinear read weighs. The matrix, bias and divide are linear, so taking
// them once a texel rather than at every vertex (thousands a draw) gives the same offsets, rounded
// in another order. Kept across frames for the texture and matrix it was made from.
static const float* indOffsets(const IndUnit& d, const int32_t** q) {
	struct Entry {
		uint64_t hash;
		uint32_t w, h, used;
		float m[2][3], size[2];
		int bias[3];
		std::vector<float> off;
		std::vector<int32_t> offq;
	};
	static Entry cache[8];
	static uint32_t clock;
	for (Entry& e : cache)
		if (e.used && e.hash == d.hash && e.w == d.w && e.h == d.h && !memcmp(e.m, d.m, sizeof e.m) &&
		    !memcmp(e.size, d.size, sizeof e.size) && !memcmp(e.bias, d.bias, sizeof e.bias)) {
			e.used = ++clock;
			*q = e.offq.data();
			return e.off.data();
		}
	Entry* e = &cache[0];
	for (Entry& c : cache)
		if (c.used < e->used) e = &c;
	uint32_t lw, lh;
	const size_t texels = indLevelStart(d.w, d.h, d.levels, lw, lh);
	e->off.resize(texels * 2);
	e->offq.resize(texels * 2);
	for (size_t i = 0; i < texels; i++) {
		const uint8_t* px = d.texels + i * 4;
		const float c[3] = {float(px[3]) + float(d.bias[0]), float(px[2]) + float(d.bias[1]), float(px[1]) + float(d.bias[2])};  // a, b, g
		e->off[i * 2] = (d.m[0][0] * c[0] + d.m[0][1] * c[1] + d.m[0][2] * c[2]) / d.size[0];
		e->off[i * 2 + 1] = (d.m[1][0] * c[0] + d.m[1][1] * c[1] + d.m[1][2] * c[2]) / d.size[1];
		e->offq[i * 2] = int32_t(lrintf(e->off[i * 2] * d.size[0] * 4096.f));
		e->offq[i * 2 + 1] = int32_t(lrintf(e->off[i * 2 + 1] * d.size[1] * 4096.f));
	}
	*q = e->offq.data();
	e->hash = d.hash, e->w = d.w, e->h = d.h, e->used = ++clock;
	memcpy(e->m, d.m, sizeof e->m), memcpy(e->size, d.size, sizeof e->size), memcpy(e->bias, d.bias, sizeof e->bias);
	return e->off.data();
}

// Which units an indirect stage offsets, and how; false when none (or the setting leaves it out).
// The heat haze: one stage reading a copy of the screen, moved by the indirect stage.
static bool planIndirect(const TevSetup& tev, PicaTex* const utex[PICA_MAX_TEX], const EfbCopy* const ucopy[PICA_MAX_TEX],
                         IndUnit ind[PICA_MAX_TEX], IndKind& kind) {
	for (int u = 0; u < PICA_MAX_TEX; u++) ind[u].on = false;
	const uint32_t numInd = (rs.bp[BP_GENMODE] >> 16) & 7;
	if (!numInd) return false;
	kind = isShadowMarioSetup(tev) ? IND_SHADOW_MARIO : tev.numStages == 1 && ucopy[0] ? IND_HEAT_HAZE : IND_WATER;
	// The warp gates' wobble (#138) whatever indirect_water says: a square of 4 vertices, cheap on the
	// CPU path, where water's and the goop's many vertices are not.
	if (!s_indOn[kind] && !(kind == IND_WATER && tev.movieGate)) return false;
	bool any = false;
	for (uint32_t s = 0; s < tev.numStages; s++) {
		const uint32_t cmd = rs.bp[0x10 + tev.srcStage[s]];  // (#138: the gate's warp, on stages the movie's prefix moved)
		const uint32_t bt = cmd & 3, fmt = (cmd >> 2) & 3, bias = (cmd >> 4) & 7, mid = (cmd >> 9) & 15;
		const uint32_t sw = (cmd >> 13) & 7, tw = (cmd >> 16) & 7, fb = (cmd >> 20) & 1;
		if (mid == 0) continue;  // no offset (wraps of the coordinate alone: not drawn)
		const int pr = tev.stagePair[s];
		int u = -1;
		for (int k = 0; k < tev.nUnits && u < 0; k++)
			if (utex[k] && tev.unitPair[k] == pr) u = k;
		if (u < 0 || ind[u].on || bt >= numInd) continue;
		if (mid > 3 || fmt != 0 || sw || tw || fb) {  // dynamic matrices, 3-5 bit offsets, wraps, sums
			tevLogOnce("indirect texturing this draws without (dynamic matrix, small format, wrap or sum)", s,
			           tev.numStages, tev.colorEnv[0], tev.alphaEnv[0]);
			continue;
		}
		const uint32_t iref = rs.bp[0x27], ss = rs.bp[0x25 + (bt >> 1)];
		const int map = int((iref >> (6 * bt)) & 7);
		IndUnit& d = ind[u];
		d.map = map;
		d.coord = int((iref >> (6 * bt + 3)) & 7);
		d.scale[0] = 1.f / float(1u << ((ss >> (8 * (bt & 1))) & 15));
		d.scale[1] = 1.f / float(1u << ((ss >> (8 * (bt & 1) + 4)) & 15));
		d.texels = indTexels(map, d.w, d.h, d.repeat, d.hash);
		if (!d.texels) continue;
		d.levels = std::min(indLevels(d.w, d.h), int(sizeof d.lv / sizeof d.lv[0]));
		for (int k = 0; k < d.levels; k++) {
			uint32_t lw, lh;
			IndUnit::Level& l = d.lv[k];
			l.at = d.texels + indLevelStart(d.w, d.h, k, lw, lh) * 4;
			l.w = int(lw), l.h = int(lh);
			l.maskW = (lw & (lw - 1)) == 0 ? int(lw) - 1 : -1;
			l.maskH = (lh & (lh - 1)) == 0 ? int(lh) - 1 : -1;
		}
		if (s_tracing) {  // the indirect texture's channels: (s, t, u) come from (a, b, g)
			int lo[4] = {255, 255, 255, 255}, hi[4] = {0, 0, 0, 0};
			uint64_t sum[4] = {0, 0, 0, 0};
			for (size_t i = 0; i < size_t(d.w) * d.h; i++)
				for (int c = 0; c < 4; c++) {
					const int x = d.texels[i * 4 + c];
					lo[c] = std::min(lo[c], x), hi[c] = std::max(hi[c], x), sum[c] += uint64_t(x);
				}
			const double px = double(d.w) * d.h;
			fprintf(tf(), "[trace]   indirect map %d %ux%u: r %d..%d (%.0f) g %d..%d (%.0f) b %d..%d (%.0f) a %d..%d (%.0f)\n", map,
			        unsigned(d.w), unsigned(d.h), lo[0], hi[0], sum[0] / px, lo[1], hi[1], sum[1] / px, lo[2], hi[2],
			        sum[2] / px, lo[3], hi[3], sum[3] / px);
		}
		const uint32_t r0 = rs.bp[0x06 + 3 * (mid - 1)], r1 = rs.bp[0x07 + 3 * (mid - 1)], r2 = rs.bp[0x08 + 3 * (mid - 1)];
		const int scale = int(((r0 >> 22) & 3) | ((r1 >> 22) & 3) << 2 | ((r2 >> 22) & 3) << 4);
		// Shadow Mario's offsets at an eighth: GX's own size (±64 texels of his 8x8 screen texture, as
		// Dolphin computes it too) pushes most lookups out to its light rim, where the GameCube (by
		// Dolphin's screenshots) shows him mostly in the dark base colour. Measured, not derived: the
		// cause is still unknown; the eighth matched the screenshots' colour spread best of 1/2-1/8.
		const float k = ldexpf(1.f / 1024.f, scale - 17) * (kind == IND_SHADOW_MARIO ? 0.125f : 1.f);
		d.m[0][0] = sext11(r0 & 0x7FF) * k, d.m[1][0] = sext11((r0 >> 11) & 0x7FF) * k;
		d.m[0][1] = sext11(r1 & 0x7FF) * k, d.m[1][1] = sext11((r1 >> 11) & 0x7FF) * k;
		d.m[0][2] = sext11(r2 & 0x7FF) * k, d.m[1][2] = sext11((r2 >> 11) & 0x7FF) * k;
		for (int c = 0; c < 3; c++) d.bias[c] = (bias >> c) & 1 ? -128 : 0;
		const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, tev.pairMap[pr])];
		d.size[0] = float((img0 & 0x3FF) + 1), d.size[1] = float(((img0 >> 10) & 0x3FF) + 1);
		const int32_t* offq;
		const float* off = indOffsets(d, &offq);
		for (int k = 0; k < d.levels; k++) {
			d.lv[k].off = off + (d.lv[k].at - d.texels) / 4 * 2;
			d.lv[k].offq = offq + (d.lv[k].at - d.texels) / 4 * 2;
		}
		d.on = any = true;
	}
	return any;
}

// The offset, in the unit's normalised coordinates, at indirect coordinates (s, t), its texture read
// bilinear from the level nearest lod (indirect texels a pixel of the draw, as a power of 2, as the
// GameCube picks it): the GameCube reads it each pixel, filtered, from its levels, so far away its
// texels average out; read once a piece from the finest level, a piece took whichever texel it
// landed on, another each frame, and distant water (Noki Bay's) shimmered.
static void indOffset(const IndUnit& d, float s, float t, float& os, float& ot, float lod = 0.f) {
	const IndUnit::Level& l = d.lv[std::min(d.levels - 1, int(lod + 0.5f))];
	const float fx = s * d.scale[0] * float(l.w) - 0.5f, fy = t * d.scale[1] * float(l.h) - 0.5f;
	// floor without the library call (the VFPv2 has no rounding to minus infinity): the same for any
	// coordinate an int holds.
	int x0 = int(fx), y0 = int(fy);
	x0 -= float(x0) > fx, y0 -= float(y0) > fy;
	const float ax = fx - float(x0), ay = fy - float(y0);
	// The same texels as ((v % n) + n) % n: a power-of-2 mask is that remainder in two's complement.
	auto wrap = [](int v, int n, int mask, bool rep) {
		return !rep ? (v < 0 ? 0 : v >= n ? n - 1 : v) : mask >= 0 ? v & mask : ((v % n) + n) % n;
	};
	const int xs[2] = {wrap(x0, l.w, l.maskW, d.repeat[0]), wrap(x0 + 1, l.w, l.maskW, d.repeat[0])};
	const int ys[2] = {wrap(y0, l.h, l.maskH, d.repeat[1]), wrap(y0 + 1, l.h, l.maskH, d.repeat[1])};
	os = ot = 0.f;
	for (int j = 0; j < 2; j++)
		for (int i = 0; i < 2; i++) {
			const float wt = (i ? ax : 1.f - ax) * (j ? ay : 1.f - ay);
			const float* o = l.off + (size_t(ys[j]) * size_t(l.w) + size_t(xs[i])) * 2;
			os += wt * o[0], ot += wt * o[1];
		}
}

// indOffset in integers (on a New 3DS 0.4 ms a frame less than the float one in Bianco's heat haze,
// whose VFP waits out each step's result): (x, y) the point in the level's texels, 16.16 fixed point; the table read in 1/4096 texels of the unit's
// texture, its four texels weighed by 16-bit fractions, and the offset given in the same.
static inline void indOffsetFx(const IndUnit& d, const IndUnit::Level& l, int32_t x, int32_t y, int32_t& os, int32_t& ot) {
	int x0 = x >> 16, y0 = y >> 16;
	const int64_t fx = x & 0xFFFF, fy = y & 0xFFFF;
	auto wrap = [](int v, int n, int mask, bool rep) {
		return !rep ? (v < 0 ? 0 : v >= n ? n - 1 : v) : mask >= 0 ? v & mask : ((v % n) + n) % n;
	};
	const int xa = wrap(x0, l.w, l.maskW, d.repeat[0]), xb = wrap(x0 + 1, l.w, l.maskW, d.repeat[0]);
	const int ya = wrap(y0, l.h, l.maskH, d.repeat[1]), yb = wrap(y0 + 1, l.h, l.maskH, d.repeat[1]);
	const int32_t* r0 = l.offq + size_t(ya) * size_t(l.w) * 2;
	const int32_t* r1 = l.offq + size_t(yb) * size_t(l.w) * 2;
	for (int c = 0; c < 2; c++) {
		const int32_t a = r0[xa * 2 + c], b = r0[xb * 2 + c], e = r1[xa * 2 + c], f = r1[xb * 2 + c];
		const int32_t top = a + int32_t((int64_t(b - a) * fx) >> 16), bot = e + int32_t((int64_t(f - e) * fx) >> 16);
		const int32_t v = top + int32_t((int64_t(bot - top) * fy) >> 16);
		(c ? ot : os) = v;
	}
}

// Unit 0's offsets at vertices [from, to) of v0 (drawGpu, for drawIndGpu): each vertex's indirect
// coordinate (its texgen, as the CPU path's transform takes it), the offset read there at level lod
// (indOffset), in the unit's normalised coordinates times copyScale (a screen copy's window).
static void indVertexOffsets(const IndUnit& d, float lod, const VtxFmtLayout& L, const uint8_t* v0, uint32_t from, uint32_t to,
                             const uint8_t defTex[8], const float copyScale[2], float* out) {
	for (uint32_t i = from; i < to; i++) {
		float s, t, os, ot;
		texCoord(d.coord, v0 + size_t(i) * r_stride, L, r_fmt, defTex, s, t);
		indOffset(d, s, t, os, ot, lod);
		out[i * 2] = os * copyScale[0];
		out[i * 2 + 1] = ot * copyScale[1];
	}
}

// Shadow Mario's indirect stage on the GPU path (indirect_shadow_mario = on): the draw as any other,
// unit 0's coordinate moved at each vertex by the offset the CPU path's split would add there
// (indVertexOffsets, an attribute the shader adds). The CPU then reads only each vertex's indirect
// coordinate and four texels, where the CPU path also skinned, lit and transformed it and planned
// the split; the split's extra vertices (triangles over 8 pixels cut to one indirect texel a piece)
// are not made. One level of detail for the draw, from up to 16 of its vertices: indirect texels a
// pixel across their spread on screen.
static bool drawIndGpu(const VtxFmtLayout& L, uint32_t n, uint32_t nidx, const TevSetup& tev, PicaTex* const utex[PICA_MAX_TEX],
                       const EfbCopy* const ucopy[PICA_MAX_TEX], const int ucoord[PICA_MAX_TEX], PicaState& st,
                       const IndUnit ind[PICA_MAX_TEX]) {
	const IndUnit& d = ind[0];
	if (!d.on || ind[1].on || ind[2].on || !utex[0]) return false;
	const uint32_t tg = rs.xfReg[XFR_TEXGEN + d.coord];
	if (((tg >> 1) & 1) || ((tg >> 4) & 7) != 0) return false;  // (a projective or colour texgen: the CPU path)
	const uint32_t from = r_spans ? r_bmin : 0, to = n;
	if (to <= from) return false;
	const uint32_t matA = rs.xfReg[XFR_MATIDX_A], matB = rs.xfReg[XFR_MATIDX_B];
	const uint8_t defTex[8] = {uint8_t((matA >> 6) & 63),  uint8_t((matA >> 12) & 63), uint8_t((matA >> 18) & 63),
	                           uint8_t((matA >> 24) & 63), uint8_t(matB & 63),         uint8_t((matB >> 6) & 63),
	                           uint8_t((matB >> 12) & 63), uint8_t((matB >> 18) & 63)};
	const bool hasMtx = (r_fmt & VF_MTX) != 0;
	const uint32_t defPm = rs.xfReg[XFR_MATIDX_A] & 63;
	const float p0 = xff(XFR_PROJ), p1 = xff(XFR_PROJ + 1), p2 = xff(XFR_PROJ + 2), p3 = xff(XFR_PROJ + 3);
	const bool ortho = rs.xfReg[XFR_PROJ + 6] & 1;
	const float vsx = xff(XFR_VIEWPORT), vsy = xff(XFR_VIEWPORT + 1) / efbRowScale();
	float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, s0 = 1e30f, s1 = -1e30f, t0 = 1e30f, t1 = -1e30f;
	const uint32_t step = std::max<uint32_t>(1, (to - from) / 16);
	for (uint32_t i = from; i < to; i += step) {
		const uint8_t* v = r_verts + size_t(i) * r_stride;
		float pos[3];
		memcpy(pos, v, 12);
		const float* m = xfMtx((hasMtx ? v[L.mtx] : defPm) * 4);
		const float vx = m[0] * pos[0] + m[1] * pos[1] + m[2] * pos[2] + m[3];
		const float vy = m[4] * pos[0] + m[5] * pos[1] + m[6] * pos[2] + m[7];
		const float vz = m[8] * pos[0] + m[9] * pos[1] + m[10] * pos[2] + m[11];
		const float w = ortho ? 1.f : -vz;
		if (!(w > 0.f)) continue;
		const float x = vsx * (ortho ? p0 * vx + p1 : p0 * vx + p1 * vz) / w, y = vsy * (ortho ? p2 * vy + p3 : p2 * vy + p3 * vz) / w;
		float s, t;
		texCoord(d.coord, v, L, r_fmt, defTex, s, t);
		s *= d.scale[0] * float(d.w), t *= d.scale[1] * float(d.h);
		x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
		s0 = std::min(s0, s), s1 = std::max(s1, s), t0 = std::min(t0, t), t1 = std::max(t1, t);
	}
	float lod = 0.f;
	if (x1 >= x0) {
		const float px = sqrtf((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
		const float tx = sqrtf((s1 - s0) * (s1 - s0) + (t1 - t0) * (t1 - t0));
		lod = px > 0.f ? log2f(std::max(1.f, tx / px)) : float(d.levels);
	}
	GpuUnitAdjust adj{};
	adj.ind = &d;
	adj.lod = lod;
	return drawGpu(L, n, nidx, tev, false, utex, ucopy, ucoord, st, &adj);
}

// The heat haze on the GPU path (indirect_heat_haze = on; split: indSubdivide). GX moves the
// screen copy's lookup per pixel by an offset read from a noise texture, which the PICA cannot
// (no dependent reads). With grey noise (one value v a texel, so the offset O(v) = A + B v, along
// one line) the draw is made on the GPU at the offset of the noise's lowest value, then again at
// the ends of steps through its range, each blended over the passes before by how far v, read
// from the noise on unit 1 at each pixel, is through the step: S(p + O(v)) for the screen copy S,
// piecewise linear in v. Against the split, the offset follows the noise at every pixel rather than
// at vertices 8 px apart, and the draw adds no vertices or CPU transform: at Sirena Beach on a New
// 3DS, 1.1 ms a frame faster (CPU fallbacks 2.9 ms less, GPU 1.6 ms more for two steps).

// Whether an indirect texture is grey, and its lowest and highest value (level 0; the smaller
// levels average them, so stay within), cached by its hash.
static bool hazeNoise(const IndUnit& d, int& lo, int& hi) {
	struct Entry {
		uint64_t hash;
		uint32_t w, h;
		bool grey;
		int lo, hi;
	};
	static Entry cache[4];
	static uint32_t next;
	for (const Entry& c : cache)
		if (c.w && c.hash == d.hash && c.w == d.w && c.h == d.h) {
			lo = c.lo, hi = c.hi;
			return c.grey;
		}
	Entry& c = cache[next++ & 3];
	c.hash = d.hash, c.w = d.w, c.h = d.h, c.grey = true, c.lo = 255, c.hi = 0;
	for (size_t i = 0; i < size_t(d.w) * d.h; i++) {
		const uint8_t* px = d.texels + i * 4;
		if (px[0] != px[3] || px[1] != px[3] || px[2] != px[3]) {
			c.grey = false;
			break;
		}
		c.lo = std::min(c.lo, int(px[3])), c.hi = std::max(c.hi, int(px[3]));
	}
	lo = c.lo, hi = c.hi;
	return c.grey;
}

// The noise as an I8 texture (stored as L8, its alpha read from its grey), with its levels down to
// 8x8, made from the decoded indirect texels and cached by their hash. GX's I4 noise is drawn from
// FCRAM (L4 has no VRAM copy: vram_try); read from there by the step passes across most of the
// screen, it cost the GPU about 3.9 ms a frame at Sirena Beach on a New 3DS. L8 gets a VRAM copy.
static PicaTex* hazeNoiseTex(const IndUnit& d) {
	struct Entry {
		uint64_t hash;
		uint32_t w, h, used;
		PicaTex* tex;
	};
	static Entry cache[4];
	static uint32_t clock;
	for (Entry& e : cache)
		if (e.tex && e.hash == d.hash && e.w == d.w && e.h == d.h) {
			e.used = ++clock;
			return e.tex;
		}
	if ((d.w & (d.w - 1)) || (d.h & (d.h - 1)) || d.w < 8 || d.h < 8 || d.w > 1024 || d.h > 1024) return nullptr;
	int levels = 1;
	while (levels < d.levels && (d.w >> levels) >= 8 && (d.h >> levels) >= 8) levels++;
	PicaTex* t = pica_tex_create_mip(d.w, d.h, levels, 0.f, PICA_TF_I8);
	if (!t) return nullptr;
	for (int k = 0; k < levels; k++) pica_tex_upload_level(t, k, d.lv[k].at);
	Entry* e = &cache[0];
	for (Entry& c : cache)
		if (c.used < e->used) e = &c;
	pica_tex_free(e->tex);  // (deferred: the GPU may still read it)
	e->hash = d.hash, e->w = d.w, e->h = d.h, e->used = ++clock, e->tex = t;
	return t;
}

// False when the draw is not one this does (it then takes the split); st is the draw's state.
static bool drawHazeGpu(const VtxFmtLayout& L, uint32_t n, uint32_t nidx, const TevSetup& tev, PicaTex* const utex[PICA_MAX_TEX],
                        const EfbCopy* const ucopy[PICA_MAX_TEX], const int ucoord[PICA_MAX_TEX], PicaState& st,
                        const IndUnit ind[PICA_MAX_TEX]) {
	const IndUnit& d = ind[0];
	if (!d.on || ind[1].on || ind[2].on || !ucopy[0] || utex[1] || utex[2]) return false;
	// The later passes are blended over the first at source alpha: the draw's own blend must be that
	// (its alpha then times w) or none, and its alpha not tested.
	const bool blend = st.blend;
	if (blend && (st.blend_eq != 0 || st.blend_src != 6 || st.blend_dst != 7)) return false;  // add, srcalpha, 1 - srcalpha
	const int k = st.nstages;
	const int room = PICA_MAX_STAGES - k - (blend ? 1 : 0);  // stages left for w
	if (k < 1 || room < 2 || (blend && k - 1 > 3) || st.buf_rgb || st.buf_alpha) return false;
	if (st.alpha_test || st.alpha_test2) return false;
	if (st.depth_test && st.depth_func == 3) return false;  // (not equal: the later passes would fail it)
	// The noise's coordinate, divided per vertex on unit 1: not a projective one.
	const uint32_t tg = rs.xfReg[XFR_TEXGEN + d.coord];
	if (((tg >> 1) & 1) || ((tg >> 4) & 7) != 0) return false;
	int lo, hi;
	if (!hazeNoise(d, lo, hi)) return false;
	PicaTex* noise = hazeNoiseTex(d);
	if (!noise) return false;
	auto offAt = [&](float v, float o[2]) {  // as indOffsets
		for (int r = 0; r < 2; r++)
			o[r] = (d.m[r][0] * (v + float(d.bias[0])) + d.m[r][1] * (v + float(d.bias[1])) + d.m[r][2] * (v + float(d.bias[2]))) /
			       d.size[r] * s_hazeWarp;
	};
	// Steps: the noise's range cut in indirect_heat_haze_steps equal parts, fewer when a part would
	// be under 8 values of noise (w's gain, 255 / that, within the stages' scales). Each step pass
	// costs the GPU about 0.8 ms a frame at Sirena Beach on a New 3DS. Two lookups far apart blended
	// at w near 1/2 show a double image: the default 2 steps across Delfino Plaza's and Ricco Harbor's
	// 6.4 texels double sharp things a little (the Piantas, in still shots), which blends in well in
	// play. indirect_heat_haze_sharp blends each step over its middle quarter only, so edges stay
	// whole, as the GameCube's (which moves pixels, never blends); indirect_heat_haze_warp scales the
	// offsets (100: the GameCube's). Tried by eye in Azahar and on a New 3DS beside Dolphin
	// (2026-12-09): 4 sharp steps at 50 percent split the difference most cleanly between accuracy
	// and what felt right (the closest to the GameCube's crisp warp, the second best by eye; the
	// GameCube's full warp looked busy at this size), for about 1.6 ms of GPU time more than the
	// default 2: the setting to take when there is headroom.
	float o0[2], o1[2];
	offAt(float(lo), o0), offAt(float(hi), o1);
	const int maxSteps = std::min(4, (hi - lo) / (room >= 3 ? 8 : 16));
	const int steps = std::min(maxSteps, s_hazeSteps);
	GpuUnitAdjust adj{};
	adj.scale1[0] = d.scale[0], adj.scale1[1] = d.scale[1];
	if (steps < 1) {  // too little noise to step through: one pass, at the middle (under a texel from the rest)
		offAt(0.5f * float(lo + hi), adj.off0);
		return drawGpu(L, n, nidx, tev, false, utex, ucopy, ucoord, st, &adj);
	}
	adj.off0[0] = o0[0], adj.off0[1] = o0[1];
	if (!drawGpu(L, n, nidx, tev, false, utex, ucopy, ucoord, st, &adj)) return false;

	// Pass j: the lookup at the step's end v1, blended over the passes before at w = (v - v0) / (v1 - v0)
	// (0 under v0, 1 over v1: S(p + O(v)) piecewise linear in v), times the draw's alpha when it blends.
	// w from stages after the draw's own: (v - v0) s0, then times c s1 (and doubled, under 16 values).
	PicaState st2 = st;
	static const uint8_t kWrap[4] = {0, 2, 3, 2};
	const uint32_t mode0 = rs.bp[bpTexReg(BP_TX_MODE0, d.map)];
	const uint32_t minf = (mode0 >> 5) & 7;
	st2.tex[1] = noise;
	st2.wrap_s[1] = kWrap[mode0 & 3];
	st2.wrap_t[1] = kWrap[(mode0 >> 2) & 3];
	st2.linear[1] = uint8_t(((mode0 >> 4) & 1) | (minf & 4 ? 2 : 0) | ((minf & 3) == 2 ? 4 : 0));
	st2.lod_bias[1] = int16_t(int8_t((mode0 >> 9) & 0xFF) * 8);
	st2.blend = 1;
	st2.blend_eq = st2.blend_aeq = 0;
	st2.blend_src = 6, st2.blend_dst = 7;
	st2.blend_asrc = 0, st2.blend_adst = 1;  // the first pass's alpha kept
	st2.depth_write = 0;
	if (st2.depth_func == 4) st2.depth_func = 5;       // less: less or equal (the first pass's own depth)
	else if (st2.depth_func == 6) st2.depth_func = 7;  // greater: greater or equal
	if (blend) st2.buf_alpha = uint8_t(1u << (k - 1));  // the draw's alpha, kept from its last stage (read two on)
	PicaTex* utex2[PICA_MAX_TEX] = {utex[0], noise, nullptr};
	const EfbCopy* ucopy2[PICA_MAX_TEX] = {ucopy[0], nullptr, nullptr};
	const int ucoord2[PICA_MAX_TEX] = {ucoord[0], d.coord, 0};
	auto stage = [&](int i) -> PicaTevStage& {
		PicaTevStage& ps = st2.stage[i];
		memset(&ps, 0, sizeof ps);
		ps.src_rgb = SRC_PREVIOUS;
		ps.func_rgb = FN_REPLACE;
		return ps;
	};
	auto scaleCode = [](int f) { return uint8_t(f == 4 ? 2 : f == 2 ? 1 : 0); };
	for (int j = 1; j <= steps; j++) {
		int v0 = lo + (hi - lo) * (j - 1) / steps, v1 = lo + (hi - lo) * j / steps;
		offAt(float(v1), adj.off0);
		// Sharp: the blend over the step's middle quarter (as v moves through it, the two lookups mix
		// there only), no narrower than the gain allows.
		const int minRange = room >= 3 ? 8 : 16;
		int part = s_hazeSharp ? std::max(minRange, (v1 - v0) / 4) : v1 - v0;
		if (part < v1 - v0) {
			v0 += (v1 - v0 - part) / 2;
			v1 = v0 + part;
		}
		const int range = v1 - v0;
		const int s0 = range * 4 <= 255 ? 4 : range * 2 <= 255 ? 2 : 1;
		float g = 255.f / float(range * s0);  // the rest: c s1 (x 2)
		const bool dbl = g > 4.f;
		if (dbl) g *= 0.5f;
		const int s1 = g > 2.f ? 4 : g > 1.f ? 2 : 1;
		const uint32_t c = uint32_t(std::min(255.f, ceilf(g / float(s1) * 255.f)));
		int i = k;
		PicaTevStage& a = stage(i++);
		a.src_alpha = uint16_t((SRC_TEX0 + 1) | SRC_CONSTANT << 4);
		a.func_alpha = FN_SUBTRACT;
		a.scale_alpha = scaleCode(s0);
		a.color = uint32_t(v0) << 24;
		PicaTevStage& b = stage(i++);
		b.src_alpha = uint16_t(SRC_PREVIOUS | SRC_CONSTANT << 4);
		b.func_alpha = FN_MODULATE;
		b.scale_alpha = scaleCode(s1);
		b.color = c << 24;
		if (dbl) {
			PicaTevStage& e = stage(i++);
			e.src_alpha = uint16_t(SRC_PREVIOUS | SRC_PREVIOUS << 4);
			e.func_alpha = FN_ADD;
		}
		if (blend) {
			PicaTevStage& m = stage(i++);
			m.src_alpha = uint16_t(SRC_PREVIOUS | SRC_BUFFER << 4);
			m.func_alpha = FN_MODULATE;
		}
		st2.nstages = uint8_t(i);
		if (++s_stGen == 0) s_stGen = 1;
		drawGpu(L, n, nidx, tev, false, utex2, ucopy2, ucoord2, st2, &adj);
	}
	if (++s_stGen == 0) s_stGen = 1;
	if (s_verbose) {  // once per noise, matrix and texture size
		static uint64_t said[16];
		static int nSaid;
		uint64_t key = d.hash ^ (uint64_t(d.size[0]) << 20 ^ uint64_t(d.size[1]) << 40);
		for (int r = 0; r < 2; r++)
			for (int c = 0; c < 3; c++) key = key * 31 + uint64_t(int64_t(d.m[r][c] * 65536.f));
		bool seen = false;
		for (int i = 0; i < nSaid; i++) seen |= said[i] == key;
		if (!seen && nSaid < 16) {
			said[nSaid++] = key;
			fprintf(stderr, "[haze] GPU: noise %d..%d, offsets (%.3f %.3f)..(%.3f %.3f) texels of %gx%g, %d steps, draw %u verts\n", lo, hi,
			        o0[0] * d.size[0], o0[1] * d.size[1], o1[0] * d.size[0], o1[1] * d.size[1], d.size[0], d.size[1], steps, n);
		}
	}
	return true;
}

// Indirect draws subdivided: GX takes the offset per pixel, this per vertex, so each triangle is
// split L x L (L from its edges' length in indirect texels, one texel a piece, but no piece under
// the kind's piece size in EFB pixels of the part on screen (water: by screen size alone); at most
// 16, and fewer when the draw would pass its budget, the kind's vertices left for the frame), every
// attribute of
// the new vertices interpolated with the same weights before the divide (exact on the triangle's
// plane), and the offset added at every vertex. Writes the draw into the ring (or the trace's
// buffers when it is full) and points out and oidx there; false when it is not drawn.
static uint32_t s_indOutVtx, s_indOutIdx;
static const uint32_t kIndMaxVerts = 24000;
static bool indSubdivide(const IndUnit ind[PICA_MAX_TEX], IndKind kind, bool proj0, uint32_t n, uint32_t nidx, const float* crd,
                         PicaVtx*& out, uint16_t*& oidx, bool& submit) {
	const PicaVtx* in = out;
	const uint16_t* iidx = oidx;
	// Triangles reaching behind the camera or far off the screen clipped first (to a plane just in
	// front of the camera and to the screen, with a margin), in clip space, where every attribute
	// is linear, so what shows is unchanged. Left whole, one such triangle took its offsets from its
	// corners alone, behind the camera, and was never split: Noki Bay's water surface (a fan from
	// one vertex in front to others far behind) moved as one piece with its vertices and jumped.
	struct ClipV {
		PicaVtx v;
		float c[PICA_MAX_TEX * 2];
	};
	static std::vector<PicaVtx> s_clipVtx;
	static std::vector<float> s_clipCrd;
	static std::vector<uint16_t> s_clipIdx;
	{
		const float G = 64.f, W = float(PICA_EFB_WIDTH), H = float(PICA_EFB_HEIGHT), kNear = 1.f;
		auto dist = [&](const PicaVtx& v, int pl) {  // >= 0: inside plane pl
			switch (pl) {
				case 0: return v.w - kNear;
				case 1: return v.x + G * v.w;
				case 2: return (W + G) * v.w - v.x;
				case 3: return v.y + G * v.w;
				default: return (H + G) * v.w - v.y;
			}
		};
		// Tested per vertex where there are fewer vertices than indices (a vertex outside that no
		// index reaches only sends the draw through the clipping below, which then keeps every triangle
		// as it is): the same answer for the draws that matter, a third of the work or less.
		bool clip = false;
		if (n < nidx)
			for (uint32_t i = 0; i < n && !clip; i++)
				for (int pl = 0; pl < 5 && !clip; pl++) clip = dist(in[i], pl) < 0.f;
		else
			for (uint32_t i = 0; i < nidx && !clip; i++)
				if (iidx[i] < n)
					for (int pl = 0; pl < 5 && !clip; pl++) clip = dist(in[iidx[i]], pl) < 0.f;
		if (clip) {
			s_clipVtx.assign(in, in + n);
			s_clipCrd.assign(crd, crd + size_t(n) * PICA_MAX_TEX * 2);
			s_clipIdx.clear();
			auto lerpV = [&](const ClipV& a, const ClipV& b, float f) {
				ClipV o = a;
				o.v.x = a.v.x + f * (b.v.x - a.v.x), o.v.y = a.v.y + f * (b.v.y - a.v.y);
				o.v.z = a.v.z + f * (b.v.z - a.v.z), o.v.w = a.v.w + f * (b.v.w - a.v.w);
				for (int u = 0; u < PICA_MAX_TEX; u++)
					for (int k = 0; k < 2; k++) o.v.tc[u][k] = a.v.tc[u][k] + f * (b.v.tc[u][k] - a.v.tc[u][k]);
				for (int k = 0; k < 4; k++) o.v.rgba[k] = uint8_t(float(a.v.rgba[k]) + f * (float(b.v.rgba[k]) - float(a.v.rgba[k])) + 0.5f);
				for (int k = 0; k < PICA_MAX_TEX * 2; k++) o.c[k] = a.c[k] + f * (b.c[k] - a.c[k]);
				return o;
			};
			for (uint32_t t = 0; t + 2 < nidx; t += 3) {
				const uint16_t* tri = iidx + t;
				if (tri[0] >= n || tri[1] >= n || tri[2] >= n) continue;
				bool inside = true;
				for (int k = 0; k < 3 && inside; k++)
					for (int pl = 0; pl < 5 && inside; pl++) inside = dist(in[tri[k]], pl) >= 0.f;
				if (inside) {
					s_clipIdx.insert(s_clipIdx.end(), tri, tri + 3);
					continue;
				}
				ClipV poly[9], next[9];
				int np = 3;
				for (int k = 0; k < 3; k++) {
					poly[k].v = in[tri[k]];
					memcpy(poly[k].c, crd + size_t(tri[k]) * PICA_MAX_TEX * 2, sizeof poly[k].c);
				}
				for (int pl = 0; pl < 5 && np > 0; pl++) {  // Sutherland-Hodgman, one plane at a time
					int nn = 0;
					for (int k = 0; k < np; k++) {
						const ClipV& a = poly[k];
						const ClipV& b = poly[(k + 1) % np];
						const float da = dist(a.v, pl), db = dist(b.v, pl);
						if (da >= 0.f) next[nn++] = a;
						if ((da >= 0.f) != (db >= 0.f) && nn < 9) next[nn++] = lerpV(a, b, da / (da - db));
					}
					np = nn;
					for (int k = 0; k < np; k++) poly[k] = next[k];
				}
				if (np < 3) continue;
				const size_t base = s_clipVtx.size();
				if (base + size_t(np) > 0xFFFF) return false;
				for (int k = 0; k < np; k++) {
					s_clipVtx.push_back(poly[k].v);
					s_clipCrd.insert(s_clipCrd.end(), poly[k].c, poly[k].c + PICA_MAX_TEX * 2);
				}
				for (int k = 1; k + 1 < np; k++)  // a fan: the polygon is convex
					s_clipIdx.push_back(uint16_t(base)), s_clipIdx.push_back(uint16_t(base + k)), s_clipIdx.push_back(uint16_t(base + k + 1));
			}
			in = s_clipVtx.data();
			crd = s_clipCrd.data();
			iidx = s_clipIdx.data();
			n = uint32_t(s_clipVtx.size());
			nidx = uint32_t(s_clipIdx.size());
		}
	}
	const uint32_t ntri = nidx / 3;
	static std::vector<uint8_t> level;
	static std::vector<float> lods;  // each triangle's level of detail: indirect texels a pixel, as a power of 2
	level.resize(ntri);
	lods.resize(ntri);
	auto texPos = [&](uint32_t v, float& x, float& y) {  // the first offset unit's indirect texel position
		x = y = 0.f;
		for (int u = 0; u < PICA_MAX_TEX; u++)
			if (ind[u].on) {
				x = crd[(size_t(v) * PICA_MAX_TEX + u) * 2] * ind[u].scale[0] * float(ind[u].w);
				y = crd[(size_t(v) * PICA_MAX_TEX + u) * 2 + 1] * ind[u].scale[1] * float(ind[u].h);
				return;
			}
	};
	// Each vertex's place on screen (EFB pixels, clamped to it; which sides it is off) and in the
	// indirect texture, once a vertex rather than at each of the triangles that share it.
	struct VtxPlace {
		float sx, sy, tx, ty;
		uint8_t front, outL, outR, outT, outB;
	};
	static std::vector<VtxPlace> s_place;
	s_place.resize(n);
	for (uint32_t v = 0; v < n; v++) {
		VtxPlace& p = s_place[v];
		p.front = !(in[v].w <= 0.f);
		if (!p.front) continue;
		const float x = in[v].x / in[v].w, y = in[v].y / in[v].w;
		p.outL = x < 0.f, p.outR = x > float(PICA_EFB_WIDTH), p.outT = y < 0.f, p.outB = y > float(PICA_EFB_HEIGHT);
		p.sx = x < 0.f ? 0.f : x > float(PICA_EFB_WIDTH) ? float(PICA_EFB_WIDTH) : x;
		p.sy = y < 0.f ? 0.f : y > float(PICA_EFB_HEIGHT) ? float(PICA_EFB_HEIGHT) : y;
		texPos(v, p.tx, p.ty);
	}
	uint64_t total = 0;
	for (uint32_t t = 0; t < ntri; t++) {
		const uint16_t* tri = iidx + 3 * t;
		float tl = 0.f, pl = 0.f;
		// Its corners on screen, clamped to it: only the part that shows is split, and none of one wholly
		// off one side.
		bool front = tri[0] < n && tri[1] < n && tri[2] < n;
		const VtxPlace* c[3];
		if (front) {
			c[0] = &s_place[tri[0]], c[1] = &s_place[tri[1]], c[2] = &s_place[tri[2]];
			front = c[0]->front && c[1]->front && c[2]->front &&
			        c[0]->outL + c[1]->outL + c[2]->outL < 3 && c[0]->outR + c[1]->outR + c[2]->outR < 3 &&
			        c[0]->outT + c[1]->outT + c[2]->outT < 3 && c[0]->outB + c[1]->outB + c[2]->outB < 3;
		}
		if (front) {  // the longest edge in each: sqrtf keeps order, so one root of the largest square
			float t2 = 0.f, p2 = 0.f;
			for (int e = 0; e < 3; e++) {
				const VtxPlace &a = *c[e], &b = *c[(e + 1) % 3];
				t2 = std::max(t2, (a.tx - b.tx) * (a.tx - b.tx) + (a.ty - b.ty) * (a.ty - b.ty));
				p2 = std::max(p2, (a.sx - b.sx) * (a.sx - b.sx) + (a.sy - b.sy) * (a.sy - b.sy));
			}
			tl = sqrtf(t2), pl = sqrtf(p2);
		}
		lods[t] = front && pl > 0.f ? log2f(std::max(1.f, tl / pl)) : 0.f;
		const float byScreen = pl / s_indPiece[kind];
		int L = !front ? 1 : int(ceilf(kind == IND_WATER ? byScreen : std::min(tl, byScreen)));
		L = L < 1 ? 1 : L > 16 ? 16 : L;
		level[t] = uint8_t(L);
		total += uint64_t(L + 1) * (L + 2) / 2;
	}
	// Over budget (the draw's, and the water's for the frame): every level scaled down alike.
	if (s_indFrame != s_rFrames) {
		s_indFrame = s_rFrames;
		for (uint32_t& u : s_indUsed) u = 0;
	}
	const uint32_t left = s_indCap[kind] > s_indUsed[kind] ? s_indCap[kind] - s_indUsed[kind] : 0;
	const uint32_t budget = std::min(kIndMaxVerts, n + left);  // its own vertices always, and what the frame has left
	if (total > budget) {
		const float k = sqrtf(float(budget) / float(total));
		total = 0;
		for (uint32_t t = 0; t < ntri; t++) {
			int L = int(float(level[t]) * k);
			level[t] = uint8_t(L < 1 ? 1 : L);
			total += uint64_t(level[t] + 1) * (level[t] + 2) / 2;
		}
	}
	s_indUsed[kind] += total > n ? uint32_t(total) - n : 0;
	uint64_t totalIdx = 0;
	for (uint32_t t = 0; t < ntri; t++) totalIdx += 3ull * level[t] * level[t];
	if (total > 0xFFFF) return false;
	// Each triangle's lattice point (i, j) gets an output vertex: a new one, or the one a triangle before it
	// made at the same place, an original corner or a point of an edge both split alike (the same L). A
	// vertex is made, and its offset taken, once, by the first triangle to reach it, and neighbours take
	// the same offset where they meet. Made in one pass, straight into the ring's free tail (room taken for
	// every lattice point, then only what was made claimed): kept aside for a second pass to build, the
	// offsets and the lattice cost a New 3DS (memory, not arithmetic) about as much again as the work.
	static std::vector<int32_t> s_cornerAt;  // per input vertex: its output vertex, or -1
	struct EdgeSlot {
		uint32_t key, base;  // key: its ends' input vertices, lower first; base: its first inner point's vertex
		int L;
	};
	static std::vector<EdgeSlot> s_edges;
	static const int kEnds[3][2] = {{0, 1}, {0, 2}, {1, 2}};  // edges (i, 0), (0, j) and i + j = L, by corners
	s_cornerAt.assign(n, -1);
	size_t hsize = 64;
	while (hsize < size_t(ntri) * 4) hsize <<= 1;
	s_edges.assign(hsize, EdgeSlot{0xFFFFFFFFu, 0, 0});
	static std::vector<PicaVtx> s_traceSubVtx;
	static std::vector<uint16_t> s_traceSubIdx;
	PicaVtx* ov = nullptr;
	uint16_t* oi = nullptr;
	submit = pica_alloc(0, uint32_t(totalIdx), &ov, &oi);
	if (submit) {
		uint32_t avail = 0;
		ov = static_cast<PicaVtx*>(pica_ring_tail(&avail));
		submit = ov && avail >= total * sizeof(PicaVtx);
	}
	if (!submit) {
		if (!s_tracing) return false;
		s_traceSubVtx.resize(total);
		s_traceSubIdx.resize(totalIdx);
		ov = s_traceSubVtx.data();
		oi = s_traceSubIdx.data();
	}
	// The offset table's 1/4096 texels to the unit's normalised coordinates, once a draw.
	float kq[PICA_MAX_TEX][2];
	for (int u = 0; u < PICA_MAX_TEX; u++)
		for (int c = 0; c < 2; c++) kq[u][c] = ind[u].on ? 1.f / (4096.f * ind[u].size[c]) : 0.f;
	uint32_t nv = 0, ni = 0;
	for (uint32_t t = 0; t < ntri; t++) {
		const uint16_t* tri = iidx + 3 * t;
		const int L = level[t];
		uint32_t vi[3];
		for (int k = 0; k < 3; k++) vi[k] = tri[k] < n ? tri[k] : 0;
		// Each edge's inner points (L - 1), numbered from its lower-numbered end: an earlier triangle's when
		// it split the edge alike, else new.
		uint32_t eb[3] = {0, 0, 0};
		bool eNew[3] = {true, true, true}, eFwd[3];
		for (int e = 0; e < 3 && L > 1; e++) {
			const uint32_t va = vi[kEnds[e][0]], vb = vi[kEnds[e][1]];
			eFwd[e] = va < vb;
			eb[e] = nv;
			if (va != vb) {
				const uint32_t key = std::min(va, vb) << 16 | std::max(va, vb);
				size_t h = (key * 2654435761u) & (hsize - 1);
				while (s_edges[h].key != 0xFFFFFFFFu && s_edges[h].key != key) h = (h + 1) & (hsize - 1);
				if (s_edges[h].key == key && s_edges[h].L == L) {
					eb[e] = s_edges[h].base, eNew[e] = false;
					continue;
				}
				if (s_edges[h].key != key) s_edges[h] = EdgeSlot{key, nv, L};
			}
			nv += uint32_t(L - 1);
		}
		const IndUnit::Level* fl[PICA_MAX_TEX];
		int32_t fx0[PICA_MAX_TEX][2], fdi[PICA_MAX_TEX][2], fdj[PICA_MAX_TEX][2];
		bool fixed = true;
		for (int u = 0; u < PICA_MAX_TEX && fixed; u++) {
			if (!ind[u].on) continue;
			const IndUnit& d = ind[u];
			const IndUnit::Level& l = d.lv[std::min(d.levels - 1, int(lods[t] + 0.5f))];
			fl[u] = &l;
			for (int c = 0; c < 2; c++) {
				const float k = d.scale[c] * float(c ? l.h : l.w);
				float p[3];
				for (int q = 0; q < 3; q++) p[q] = crd[size_t(vi[q]) * PICA_MAX_TEX * 2 + u * 2 + c] * k - 0.5f;
				if (d.repeat[c]) {  // moved by whole repeats near 0, so that it fits 16.16
					const float sz = float(c ? l.h : l.w), sh = floorf(p[0] / sz) * sz;
					for (float& x : p) x -= sh;
				}
				bool ok = true;
				for (float x : p) ok = ok && fabsf(x) < 16384.f;
				if (!ok) {
					fixed = false;
					break;
				}
				const int32_t a = int32_t(p[0] * 65536.f), b = int32_t(p[1] * 65536.f), e = int32_t(p[2] * 65536.f);
				fx0[u][c] = a, fdi[u][c] = (b - a) / L, fdj[u][c] = (e - a) / L;
			}
		}
		// A triangle not split (L = 1: Shadow Mario far off, the far parts of water and haze): its corners
		// as they came, each with its offset taken once, by the same sums as the lattice below takes at
		// (0, 0), (1, 0) and (0, 1), without the lattice's interpolation set-up. Shadow Mario a few pixels
		// across at Pinna Park (~8 such draws a frame) cost 12.7 ms of the render thread on a New 3DS,
		// most of it, by Azahar's count, in this function rather than in their ~80 vertices each.
		if (L == 1) {
			uint16_t c3[3];
			for (int k = 0; k < 3; k++) {
				int32_t& at = s_cornerAt[vi[k]];
				if (at >= 0) {
					c3[k] = uint16_t(at);
					continue;
				}
				at = int32_t(nv);
				c3[k] = uint16_t(nv);
				PicaVtx& o = ov[nv++];
				o = in[vi[k]];
				const int i = k == 1, j = k == 2;
				for (int u = 0; u < PICA_MAX_TEX; u++) {
					if (!ind[u].on) continue;
					float os, ot;
					if (fixed) {
						int32_t qs, qt;
						indOffsetFx(ind[u], *fl[u], fx0[u][0] + i * fdi[u][0] + j * fdj[u][0], fx0[u][1] + i * fdi[u][1] + j * fdj[u][1], qs, qt);
						os = float(qs) * kq[u][0], ot = float(qt) * kq[u][1];
					} else {
						const float* C0 = crd + size_t(vi[0]) * PICA_MAX_TEX * 2;
						const float* C1 = crd + size_t(vi[1]) * PICA_MAX_TEX * 2;
						const float* C2 = crd + size_t(vi[2]) * PICA_MAX_TEX * 2;
						const float fi = float(i), fj = float(j);
						float c[2];
						for (int e = 0; e < 2; e++)
							c[e] = C0[u * 2 + e] + fi * ((C1[u * 2 + e] - C0[u * 2 + e]) / 1.f) + fj * ((C2[u * 2 + e] - C0[u * 2 + e]) / 1.f);
						indOffset(ind[u], c[0], c[1], os, ot, lods[t]);
					}
					const float q = u == 0 && proj0 ? o.tc[2][0] : 1.f;  // unit 0 projective: before the divide
					o.tc[u][0] += os * q;
					o.tc[u][1] += ot * q;
				}
			}
			oi[ni++] = c3[0], oi[ni++] = c3[1], oi[ni++] = c3[2];
			continue;
		}
		// The corners' attributes, and their steps for i and j (a lattice point: the first corner, plus i
		// and j steps), copied out first: read through pointers, each store to a new vertex (which might
		// alias them, as far as the compiler knows) had them read again.
		enum { kPos = 0, kTc = 4, kCol = kTc + PICA_MAX_TEX * 2, kAttr = kCol + 4 };
		float A[kAttr], Di[kAttr], Dj[kAttr];
		{
			float P[3][kAttr];
			for (int k = 0; k < 3; k++) {
				const PicaVtx& v = in[vi[k]];
				P[k][0] = v.x, P[k][1] = v.y, P[k][2] = v.z, P[k][3] = v.w;
				memcpy(&P[k][kTc], v.tc, sizeof v.tc);
				for (int c = 0; c < 4; c++) P[k][kCol + c] = float(v.rgba[c]);
			}
			const float invL = 1.f / float(L);
			for (int a = 0; a < kAttr; a++)
				A[a] = P[0][a], Di[a] = (P[1][a] - P[0][a]) * invL, Dj[a] = (P[2][a] - P[0][a]) * invL;
		}
		// Units whose coordinates are 0 at every corner (no texture: the transform's zeros) stay 0, and a
		// colour the corners share stays that colour: what interpolating them gave, without the work.
		bool live[PICA_MAX_TEX];
		for (int u = 0; u < PICA_MAX_TEX; u++) {
			live[u] = false;
			for (int k = 0; k < 3; k++) live[u] = live[u] || in[vi[k]].tc[u][0] != 0.f || in[vi[k]].tc[u][1] != 0.f;
		}
		const bool oneColour = !memcmp(in[vi[0]].rgba, in[vi[1]].rgba, 4) && !memcmp(in[vi[0]].rgba, in[vi[2]].rgba, 4);
		// The indirect coordinates likewise (the offsets' fallback, indOffset); and the offset units'
		// corners in their level's texels, 16.16, with their steps for i and j (indOffsetFx).
		float Ci[PICA_MAX_TEX * 2], Cj[PICA_MAX_TEX * 2];
		const float* C0 = crd + size_t(vi[0]) * PICA_MAX_TEX * 2;
		for (int a = 0; a < PICA_MAX_TEX * 2; a++) {
			Ci[a] = (crd[size_t(vi[1]) * PICA_MAX_TEX * 2 + a] - C0[a]) / float(L);
			Cj[a] = (crd[size_t(vi[2]) * PICA_MAX_TEX * 2 + a] - C0[a]) / float(L);
		}
		uint16_t lt[17 * 18 / 2];  // the triangle's lattice points' vertices, row by row
		for (int j = 0, k = 0; j <= L; j++) {
			float R[kAttr];  // row j's start
			for (int a = 0; a < kAttr; a++) R[a] = A[a] + float(j) * Dj[a];
			for (int i = 0; i + j <= L; i++, k++) {
				uint32_t v;
				bool mine = true;
				const int corner = j == 0 ? (i == 0 ? 0 : i == L ? 1 : -1) : (i == 0 && j == L ? 2 : -1);
				if (corner >= 0) {
					int32_t& c = s_cornerAt[vi[corner]];
					if (c >= 0) v = uint32_t(c), mine = false;
					else c = int32_t(v = nv++);
				} else if (j == 0 || i == 0 || i + j == L) {
					const int e = j == 0 ? 0 : i == 0 ? 1 : 2, m = e == 0 ? i : j;  // m: from the edge's first corner
					v = eb[e] + uint32_t((eFwd[e] ? m : L - m) - 1);
					mine = eNew[e];
				} else {
					v = nv++;
				}
				lt[k] = uint16_t(v);
				if (!mine) continue;
				PicaVtx& o = ov[v];
				const float fi = float(i);
				if (corner >= 0) {  // as it came, exactly
					o = in[vi[corner]];
				} else {
					o.x = R[0] + fi * Di[0], o.y = R[1] + fi * Di[1], o.z = R[2] + fi * Di[2], o.w = R[3] + fi * Di[3];
					for (int u = 0; u < PICA_MAX_TEX; u++) {
						if (!live[u]) {
							o.tc[u][0] = o.tc[u][1] = 0.f;
							continue;
						}
						for (int c = 0; c < 2; c++) o.tc[u][c] = R[kTc + u * 2 + c] + fi * Di[kTc + u * 2 + c];
					}
					if (oneColour) memcpy(o.rgba, in[vi[0]].rgba, 4);
					else
						for (int c = 0; c < 4; c++) o.rgba[c] = uint8_t(R[kCol + c] + fi * Di[kCol + c] + 0.5f);
				}
				for (int u = 0; u < PICA_MAX_TEX; u++) {
					if (!ind[u].on) continue;
					float os, ot;
					if (fixed) {
						int32_t qs, qt;
						indOffsetFx(ind[u], *fl[u], fx0[u][0] + i * fdi[u][0] + j * fdj[u][0], fx0[u][1] + i * fdi[u][1] + j * fdj[u][1], qs, qt);
						os = float(qs) * kq[u][0], ot = float(qt) * kq[u][1];
					} else {
						const float fj = float(j);
						indOffset(ind[u], C0[u * 2] + fi * Ci[u * 2] + fj * Cj[u * 2], C0[u * 2 + 1] + fi * Ci[u * 2 + 1] + fj * Cj[u * 2 + 1],
						          os, ot, lods[t]);
					}
					const float q = u == 0 && proj0 ? o.tc[2][0] : 1.f;  // unit 0 projective: before the divide
					o.tc[u][0] += os * q;
					o.tc[u][1] += ot * q;
				}
			}
		}
		auto at = [&](int i, int j) {  // row j holds L + 1 - j points: it starts after j (L + 1) - j (j - 1) / 2
			return lt[j * (L + 1) - j * (j - 1) / 2 + i];
		};
		for (int j = 0; j < L; j++)
			for (int i = 0; i + j < L; i++) {
				oi[ni++] = at(i, j), oi[ni++] = at(i + 1, j), oi[ni++] = at(i, j + 1);
				if (i + j < L - 1) oi[ni++] = at(i + 1, j), oi[ni++] = at(i + 1, j + 1), oi[ni++] = at(i, j + 1);
			}
	}
	if (submit) pica_ring_claim(ov, nv * uint32_t(sizeof(PicaVtx)));
	if (s_tracing) {  // the original vertices' indirect coordinates and offsets (texels of the unit's texture)
		for (int u = 0; u < PICA_MAX_TEX; u++) {
			if (!ind[u].on) continue;
			float s0 = 1e9f, s1 = -1e9f, t0 = 1e9f, t1 = -1e9f, sumAbs[2] = {0, 0};
			int small = 0;
			for (uint32_t v = 0; v < n; v++) {
				const float s = crd[(size_t(v) * PICA_MAX_TEX + u) * 2], t = crd[(size_t(v) * PICA_MAX_TEX + u) * 2 + 1];
				s0 = std::min(s0, s), s1 = std::max(s1, s), t0 = std::min(t0, t), t1 = std::max(t1, t);
				float os, ot;
				indOffset(ind[u], s, t, os, ot);
				os *= ind[u].size[0], ot *= ind[u].size[1];
				sumAbs[0] += fabsf(os), sumAbs[1] += fabsf(ot);
				small += fabsf(os) < 2.f && fabsf(ot) < 2.f;
			}
			{  // where the unit's own lookups land, in its texels: before and after the offset
				float b0[2] = {1e9f, 1e9f}, b1[2] = {-1e9f, -1e9f};
				int inBase = 0, inOff = 0;
				for (uint32_t v = 0; v < n; v++) {
					const float q = u == 0 && proj0 ? in[v].tc[2][0] : 1.f;
					const float bs = in[v].tc[u][0] / q * ind[u].size[0], bt = in[v].tc[u][1] / q * ind[u].size[1];
					float os, ot;
					indOffset(ind[u], crd[(size_t(v) * PICA_MAX_TEX + u) * 2], crd[(size_t(v) * PICA_MAX_TEX + u) * 2 + 1], os, ot);
					const float fs = bs + os * ind[u].size[0], ft = bt + ot * ind[u].size[1];
					b0[0] = std::min(b0[0], bs), b1[0] = std::max(b1[0], bs), b0[1] = std::min(b0[1], bt), b1[1] = std::max(b1[1], bt);
					inBase += bs >= 0 && bs < ind[u].size[0] && bt >= 0 && bt < ind[u].size[1];
					inOff += fs >= 0 && fs < ind[u].size[0] && ft >= 0 && ft < ind[u].size[1];
				}
				fprintf(tf(), "[trace]   unit %d lookups: base s %.1f..%.1f t %.1f..%.1f texels, inside %d of %u, with offset inside %d\n", u,
				        double(b0[0]), double(b1[0]), double(b0[1]), double(b1[1]), inBase, unsigned(n), inOff);
			}
			fprintf(tf(), "[trace]   indirect unit %d: coords s %.3f..%.3f t %.3f..%.3f, offsets mean |%.1f| |%.1f| texels, %d of %u under 2\n",
			        u, double(s0), double(s1), double(t0), double(t1), double(sumAbs[0] / float(n)),
			        double(sumAbs[1] / float(n)), small, unsigned(n));
		}
		int lo = 99, hi = 0;
		float tmax = 0.f;
		for (uint32_t t = 0; t < ntri; t++) lo = std::min(lo, int(level[t])), hi = std::max(hi, int(level[t]));
		for (uint32_t v = 0; v < n; v++) {
			float x, y;
			texPos(v, x, y);
			tmax = std::max(tmax, std::max(fabsf(x), fabsf(y)));
		}
		fprintf(tf(), "[trace]   indirect: %u triangles split %d..%d, %u vertices (from %u); indirect texels up to %.0f\n",
		        unsigned(ntri), lo, hi, unsigned(nv), unsigned(n), double(tmax));
	}
	out = ov;
	oidx = oi;
	s_indOutVtx = nv;
	s_indOutIdx = ni;
	return true;
}


// texture_reduce = auto: how close each draw shows its reducible textures, in texels of the full
// texture a drawn pixel. A resident mesh is cut once into up to 64 cells (a grid over its triangles,
// each matrix's apart), each with a bounding sphere and its texture coordinates per unit of its own
// space (area-weighted over its triangles, through the texture matrices of its first draw); each draw
// then takes, over the cells in view, the fewest texels a pixel at a cell's nearest point facing the
// camera (the most it can be magnified there). A single sphere for a whole stage held the camera
// and kept its ground at full size from afar. Draws it cannot judge (geometry decoded anew each
// frame, map passes) count as close: full size.
struct DensCell {
	uint8_t pm;
	float c[3], r;
	float dens[8];  // per texture coordinate: texture coordinate units per unit of the cell's space; -1 not yet
};
struct DensGeo {
	std::vector<DensCell> cells;
	std::vector<uint8_t> triCell;  // each triangle's cell
	uint32_t frame;
};
static SlabMap<uint64_t, DensGeo> s_densGeo;
// Its memory. Keyed by the arena's generation too (the resident vertices'), the meshes of a stage left
// behind were never found again, yet kept until 4096 of them: after four stages on a New 3DS (2013
// meshes) the heap ran out back in Delfino Plaza, and its caches were emptied over and over (lag).
// Emptied when the generation changes, and kept under kDensMaxBytes.
static size_t s_densBytes;
static uint64_t s_densGen;
static const size_t kDensMaxBytes = 1u << 20;
static size_t densGeoBytes(const DensGeo& g) { return g.cells.capacity() * sizeof(DensCell) + g.triCell.capacity() + 48; }
static uint32_t s_densDraws, s_densUnknown, s_densClose;  // draws of reducible textures (perf window)
static uint64_t s_densTicks;                               // densityNote's time (perf_timers)

template <typename F> static void forEachIndex(F f) {
	if (r_spans) {
		for (uint32_t s = 0; s < r_nspans; s++)
			for (uint32_t i = 0; i < r_spans[s].n; i++) f(r_spans[s].idx[i]);
	} else {
		for (uint32_t i = 0; i < r_nidx; i++) f(r_idx[i]);
	}
}

static void densCells(DensGeo& g, uint32_t defPm) {
	const bool hasMtx = (r_fmt & VF_MTX) != 0;
	const VtxFmtLayout& L = r_layout;
	auto pos = [&](uint16_t i, float p[3]) { memcpy(p, r_verts + size_t(i) * r_stride, 12); };
	auto pmOf = [&](uint16_t i) { return uint8_t(hasMtx ? r_verts[size_t(i) * r_stride + L.mtx] : defPm); };
	float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
	forEachIndex([&](uint16_t i) {
		float p[3];
		pos(i, p);
		for (int k = 0; k < 3; k++) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
	});
	// The grid: up to 64 cells, each side cut in proportion to the mesh's extent along it.
	const float ext[3] = {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
	const float big = std::max(ext[0], std::max(ext[1], ext[2]));
	int dim[3];
	for (int k = 0; k < 3; k++) dim[k] = big > 0.f ? std::max(1, int(4.f * ext[k] / big + 0.5f)) : 1;
	if (dim[0] * dim[1] * dim[2] < 16)  // a flat mesh: 8 along its two long sides
		for (int k = 0; k < 3; k++) dim[k] = big > 0.f ? std::max(1, int(8.f * ext[k] / big + 0.5f)) : 1;
	while (dim[0] * dim[1] * dim[2] > 64)
		for (int k = 0; k < 3; k++) dim[k] = std::max(1, dim[k] - 1);
	std::unordered_map<uint32_t, uint8_t> cellOf;  // (matrix, grid cell) -> cell
	struct Acc { float lo[3], hi[3]; };
	std::vector<Acc> acc;
	uint16_t tri[3];
	int k = 0;
	forEachIndex([&](uint16_t i) {
		tri[k++] = i;
		if (k < 3) return;
		k = 0;
		float p[3][3], cen[3] = {0, 0, 0};
		for (int j = 0; j < 3; j++) {
			pos(tri[j], p[j]);
			for (int a = 0; a < 3; a++) cen[a] += p[j][a] / 3.f;
		}
		uint32_t gidx = 0;
		for (int a = 0; a < 3; a++) {
			int c = ext[a] > 0.f ? int((cen[a] - lo[a]) / ext[a] * float(dim[a])) : 0;
			c = c < 0 ? 0 : c >= dim[a] ? dim[a] - 1 : c;
			gidx = gidx * 8 + uint32_t(c);
		}
		const uint8_t pm = pmOf(tri[0]);
		const uint32_t ck = uint32_t(pm) << 16 | gidx;
		auto f = cellOf.find(ck);
		uint8_t ci;
		if (f == cellOf.end()) {
			if (g.cells.size() >= 255) {  // (many matrices: the rest share the last cell)
				ci = 254;
			} else {
				ci = uint8_t(g.cells.size());
				cellOf.emplace(ck, ci);
				DensCell c;
				c.pm = pm;
				for (float& d : c.dens) d = -1.f;
				g.cells.push_back(c);
				acc.push_back(Acc{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}});
			}
		} else {
			ci = f->second;
		}
		g.triCell.push_back(ci);
		for (int j = 0; j < 3; j++)
			for (int a = 0; a < 3; a++) acc[ci].lo[a] = std::min(acc[ci].lo[a], p[j][a]), acc[ci].hi[a] = std::max(acc[ci].hi[a], p[j][a]);
	});
	for (size_t c = 0; c < g.cells.size(); c++) {
		float r2 = 0.f;
		for (int a = 0; a < 3; a++) {
			g.cells[c].c[a] = 0.5f * (acc[c].lo[a] + acc[c].hi[a]);
			r2 += 0.25f * (acc[c].hi[a] - acc[c].lo[a]) * (acc[c].hi[a] - acc[c].lo[a]);
		}
		g.cells[c].r = sqrtf(r2);
	}
}

// Texture coordinate units per unit of space, per cell, for one texture coordinate.
static void densCoord(DensGeo& g, int coord, const uint8_t defTex[8]) {
	std::vector<double> uvA(g.cells.size(), 0.0), posA(g.cells.size(), 0.0);
	const VtxFmtLayout& L = r_layout;
	uint16_t tri[3];
	int k = 0;
	size_t t = 0;
	forEachIndex([&](uint16_t i) {
		tri[k++] = i;
		if (k < 3) return;
		k = 0;
		const uint8_t ci = g.triCell[t++];
		float p[3][3], tc[3][2];
		for (int j = 0; j < 3; j++) {
			const uint8_t* v = r_verts + size_t(tri[j]) * r_stride;
			memcpy(p[j], v, 12);
			texCoord(coord, v, L, r_fmt, defTex, tc[j][0], tc[j][1]);
		}
		const float ax = p[1][0] - p[0][0], ay = p[1][1] - p[0][1], az = p[1][2] - p[0][2];
		const float bx = p[2][0] - p[0][0], by = p[2][1] - p[0][1], bz = p[2][2] - p[0][2];
		const float cx = ay * bz - az * by, cy = az * bx - ax * bz, cz = ax * by - ay * bx;
		posA[ci] += sqrt(double(cx) * cx + double(cy) * cy + double(cz) * cz);
		uvA[ci] += fabs(double(tc[1][0] - tc[0][0]) * (tc[2][1] - tc[0][1]) - double(tc[2][0] - tc[0][0]) * (tc[1][1] - tc[0][1]));
	});
	for (size_t c = 0; c < g.cells.size(); c++)
		g.cells[c].dens[coord] = posA[c] > 0.0 && uvA[c] > 0.0 ? float(sqrt(uvA[c] / posA[c])) : 0.f;
}

static void densityNote(const TevSetup& tev, PicaTex* const utex[PICA_MAX_TEX], const EfbCopy* const ucopy[PICA_MAX_TEX],
                        const int ucoord[PICA_MAX_TEX]) {
	TexEntry* ents[PICA_MAX_TEX] = {};
	bool any = false;
	for (int u = 0; u < tev.nUnits && u < PICA_MAX_TEX; u++) {
		if (!utex[u] || ucopy[u]) continue;
		TexEntry* e = s_mapEntry[tev.pairMap[tev.unitPair[u]] & 7];
		if (!e || !e->reducible || e->tex != utex[u] || e->closeFrame[0] == s_rFrames) continue;
		ents[u] = e;
		any = true;
	}
	if (!any) return;
	// What a draw showing the texture at `ratio` texels a pixel rules out (0: the camera reaches it).
	auto note = [&](int u, float ratio) {
		for (int k = 0; k < 2; k++) {
			const float step = float(1 << k);
			if (ratio < kReduceClose * step) ents[u]->closeFrame[k] = s_rFrames;
			if (ratio < kReduceNear * step) ents[u]->nearFrame[k] = s_rFrames;
		}
		s_densClose += ratio < kReduceClose;
	};
	s_densDraws++;
	const bool ortho = rs.xfReg[XFR_PROJ + 6] & 1;
	if (!r_arena || s_mapOn || ortho || !r_nidx) {
		s_densUnknown++;
		for (int u = 0; u < PICA_MAX_TEX; u++)
			if (ents[u]) note(u, 0.f);
		return;
	}
	const uint32_t matA = rs.xfReg[XFR_MATIDX_A], matB = rs.xfReg[XFR_MATIDX_B];
	const uint32_t defPm = matA & 63;
	uint64_t key[6] = {uint64_t(uintptr_t(r_verts)), r_bmin, arenaGeneration(),
	                   uint64_t(uintptr_t(r_spans ? (const void*)r_spans[0].idx : (const void*)r_idx)), uint64_t(r_nidx) << 32 | r_nspans,
	                   (r_fmt & VF_MTX) ? 0 : defPm};
	if (s_densGen != arenaGeneration()) {  // none of them can be found again
		SlabMap<uint64_t, DensGeo>().swap(s_densGeo);
		s_densBytes = 0;
		s_densGen = arenaGeneration();
	}
	const uint64_t h = hashBytes(key, sizeof key);
	auto it = s_densGeo.find(h);
	static uint32_t s_newFrame, s_newCount;
	if (s_newFrame != s_rFrames) s_newFrame = s_rFrames, s_newCount = 0;
	if (it == s_densGeo.end() && s_newCount >= kDensNewPerFrame) {  // measured at a later turn
		for (int u = 0; u < PICA_MAX_TEX; u++)
			if (ents[u]) note(u, 0.f);
		return;
	}
	if (it == s_densGeo.end()) {
		s_newCount++;
		// Over its memory: the meshes not drawn for 10 s go, else those not drawn for 1 s.
		for (uint32_t idle = 600; s_densBytes > kDensMaxBytes && idle >= 60; idle /= 10)
			for (auto j = s_densGeo.begin(); j != s_densGeo.end();)
				if (s_rFrames - j->second.frame > idle) {
					s_densBytes -= densGeoBytes(j->second);
					j = s_densGeo.erase(j);
				} else {
					++j;
				}
		it = s_densGeo.emplace(h, DensGeo()).first;
		densCells(it->second, defPm);
		it->second.triCell.shrink_to_fit();
		s_densBytes += densGeoBytes(it->second);
	}
	DensGeo& g = it->second;
	g.frame = s_rFrames;
	const uint8_t defTex[8] = {uint8_t((matA >> 6) & 63),  uint8_t((matA >> 12) & 63), uint8_t((matA >> 18) & 63),
	                           uint8_t((matA >> 24) & 63), uint8_t(matB & 63),         uint8_t((matB >> 6) & 63),
	                           uint8_t((matB >> 12) & 63), uint8_t((matB >> 18) & 63)};
	float kx, ky;
	pica_render_scale(&kx, &ky);
	// Drawn pixels per unit of the camera's space at depth 1, across and down: the larger. The view's
	// side planes (clip x = +-w, y = +-w), for leaving out the cells outside it.
	const float p0 = xff(XFR_PROJ), p1 = xff(XFR_PROJ + 1), p2 = xff(XFR_PROJ + 2), p3 = xff(XFR_PROJ + 3);
	const float px1 = std::max(fabsf(p0 * xff(XFR_VIEWPORT)) * kx, fabsf(p2 * xff(XFR_VIEWPORT + 1)) * ky);
	const float nxa = 1.f / sqrtf(p0 * p0 + (p1 + 1.f) * (p1 + 1.f)), nxb = 1.f / sqrtf(p0 * p0 + (1.f - p1) * (1.f - p1));
	const float nya = 1.f / sqrtf(p2 * p2 + (p3 + 1.f) * (p3 + 1.f)), nyb = 1.f / sqrtf(p2 * p2 + (1.f - p3) * (1.f - p3));
	for (int u = 0; u < PICA_MAX_TEX; u++) {
		if (!ents[u]) continue;
		const int coord = ucoord[u] & 7;
		const float texSide = sqrtf(float(ents[u]->gw) * float(ents[u]->gh));
		if (g.cells.empty() || g.cells[0].dens[coord] < 0.f) densCoord(g, coord, defTex);
		float best = 1e30f;  // the fewest texels a pixel per texel of the side, over the cells in view
		bool reach = false;
		uint32_t scPm = 0xFFFFFFFFu;
		float scLast = 0.f;
		for (const DensCell& c : g.cells) {
			const float* m = xfMtx(uint32_t(c.pm) * 4);
			const float vx = m[0] * c.c[0] + m[1] * c.c[1] + m[2] * c.c[2] + m[3];
			const float vy = m[4] * c.c[0] + m[5] * c.c[1] + m[6] * c.c[2] + m[7];
			const float vz = m[8] * c.c[0] + m[9] * c.c[1] + m[10] * c.c[2] + m[11];
			if (c.pm != scPm) {  // the matrix's largest stretch (cells of one matrix come together)
				scPm = c.pm;
				scLast = 0.f;
				for (int a = 0; a < 3; a++) scLast = std::max(scLast, m[a] * m[a] + m[4 + a] * m[4 + a] + m[8 + a] * m[8 + a]);
				scLast = sqrtf(scLast);
			}
			const float sc = scLast;
			const float r = c.r * sc;
			if (vz - r > 0.f) continue;  // behind the camera
			// Outside a side plane (clip x - w = p0 x + (p1 + 1) z, and so on; z is negative in front).
			if ((p0 * vx + (p1 + 1.f) * vz) * nxa > r || (-p0 * vx + (1.f - p1) * vz) * nxb > r) continue;
			if ((p2 * vy + (p3 + 1.f) * vz) * nya > r || (-p2 * vy + (1.f - p3) * vz) * nyb > r) continue;
			const float zNear = -vz - r;
			if (c.dens[coord] <= 0.f) continue;  // flat in the texture: any size shows the same
			if (zNear <= 1e-3f || sc <= 0.f) {
				reach = true;
				break;
			}
			best = std::min(best, c.dens[coord] / (px1 * sc / zNear));
		}
		best *= texSide;
		if (reach) {
			note(u, 0.f);
			continue;
		}
		note(u, best);
	}
}

static void texReduceLog(double frames) {
	if (s_texReduce != 3) return;
	fprintf(stderr, "[perf]   texture_reduce auto (%s), this window: %lu switched to smaller, %lu to larger, %lu reducible textures made (again) "
	        "at full size\n", s_reduceOn ? "acting: VRAM ran short this stage" : "idle: everything fit in VRAM so far",
	        (unsigned long)s_reduceToSmaller, (unsigned long)s_reduceToLarger, (unsigned long)s_reduceFresh);
	s_reduceToSmaller = s_reduceToLarger = s_reduceFresh = 0;
	uint32_t n = 0, nRed = 0, nQuarter = 0;
	for (const auto& kv : s_texCache) {
		const TexEntry& e = kv.second;
		if (!e.tex || !e.reducible || s_rFrames - e.usedFrame > 2) continue;
		n++;
		nRed += e.reduce > 0;
		nQuarter += e.reduce > 1;
	}
	fprintf(stderr, "[perf]   texture_reduce auto: %u of %u textures in use that may be smaller kept smaller (%u at a quarter) | "
	        "their draws %.1f a frame, %.1f shown close, %.1f not judged (decoded each frame, map passes), %u meshes measured "
	        "(%u KB), %.2f ms a frame\n",
	        unsigned(nRed), unsigned(n), unsigned(nQuarter), s_densDraws / frames, s_densClose / frames, s_densUnknown / frames, unsigned(s_densGeo.size()),
	        unsigned(s_densBytes >> 10),
	        double(s_densTicks) / frames / kTicksPerMs);
	s_densDraws = s_densClose = s_densUnknown = 0;
	s_densTicks = 0;
}

// A resident mesh whose vertices carry matrix indices (skinned: an animated character's), as boxes:
// one per matrix index its vertices use, around those vertices as stored. Moved by that matrix as it
// is when drawn, each box holds its vertices wherever the bones put them, so the mesh's place on
// screen is known without its boxes per chunk (chunkCull's, of the stored positions, which only one
// matrix moves as a whole). Measured once per mesh, kSkinNewPerFrame a frame.
struct SkinBox {
	uint8_t pm;
	float lo[3], hi[3];
};
struct SkinGeo {
	std::vector<SkinBox> boxes;  // empty: a position not finite, never left out
	uint32_t frame;
};
static SlabMap<uint64_t, SkinGeo> s_skinGeo;
static uint64_t s_skinGen;
static const uint32_t kSkinNewPerFrame = 8, kSkinMaxMeshes = 2048;
static size_t skinGeoCount() { return s_skinGeo.size(); }
static SkinGeo* skinGeoFor() {
	if (s_skinGen != arenaGeneration()) {  // none of them can be found again
		SlabMap<uint64_t, SkinGeo>().swap(s_skinGeo);
		s_skinGen = arenaGeneration();
	}
	const uint64_t key[5] = {uint64_t(uintptr_t(r_verts)), r_bmin, arenaGeneration(),
	                         uint64_t(uintptr_t(r_spans ? (const void*)r_spans[0].idx : (const void*)r_idx)), uint64_t(r_nidx) << 32 | r_nspans};
	const uint64_t h = hashBytes(key, sizeof key);
	auto it = s_skinGeo.find(h);
	if (it == s_skinGeo.end()) {
		static uint32_t s_newFrame, s_newCount;
		if (s_newFrame != s_rFrames) s_newFrame = s_rFrames, s_newCount = 0;
		if (s_newCount >= kSkinNewPerFrame) return nullptr;  // measured at a later turn
		s_newCount++;
		if (s_skinGeo.size() >= kSkinMaxMeshes)  // the meshes not drawn for 10 s go, else those for 1 s
			for (uint32_t idle = 600; s_skinGeo.size() >= kSkinMaxMeshes && idle >= 60; idle /= 10)
				for (auto j = s_skinGeo.begin(); j != s_skinGeo.end();)
					j = s_rFrames - j->second.frame > idle ? s_skinGeo.erase(j) : std::next(j);
		SkinGeo g;
		bool finite = true;
		const uint32_t mo = r_layout.mtx;
		forEachIndex([&](uint16_t i) {
			const uint8_t* v = r_verts + size_t(i) * r_stride;
			float q[3];
			memcpy(q, v, 12);
			SkinBox* b = nullptr;
			for (SkinBox& s : g.boxes)
				if (s.pm == v[mo]) {
					b = &s;
					break;
				}
			if (!b) {
				g.boxes.push_back(SkinBox{v[mo], {q[0], q[1], q[2]}, {q[0], q[1], q[2]}});
				b = &g.boxes.back();
			}
			for (int k = 0; k < 3; k++) {
				finite = finite && q[k] >= -FLT_MAX && q[k] <= FLT_MAX;
				b->lo[k] = std::min(b->lo[k], q[k]), b->hi[k] = std::max(b->hi[k], q[k]);
			}
		});
		if (!finite) g.boxes.clear();
		it = s_skinGeo.emplace(h, std::move(g)).first;
	}
	it->second.frame = s_rFrames;
	return &it->second;
}

// 0: drawn; 1: wholly off screen (every box past one edge or behind the camera); 2: smaller on screen
// than tiny_skinned.
static int skinnedHidden() {
	const SkinGeo* g = skinGeoFor();
	if (!g || g->boxes.empty()) return 0;
	const float p0 = xff(XFR_PROJ), p1 = xff(XFR_PROJ + 1), p2 = xff(XFR_PROJ + 2), p3 = xff(XFR_PROJ + 3);
	bool past[5] = {true, true, true, true, true};
	bool small = s_tinySkinPx > 0.f;
	float lo[2] = {INFINITY, INFINITY}, hi[2] = {-INFINITY, -INFINITY};
	float kx, ky;  // drawn pixels per unit of x / w and y / w, halved below
	pica_render_scale(&kx, &ky);
	const float pxX = fabsf(xff(XFR_VIEWPORT)) * kx, pxY = fabsf(xff(XFR_VIEWPORT + 1)) / efbRowScale() * ky;
	for (const SkinBox& b : g->boxes) {
		const float* m = xfMtx(uint32_t(b.pm) * 4);
		// Clip x, y, w as rows over the box's model space (GX's perspective: x = p0 vx + p1 vz,
		// y = p2 vy + p3 vz, w = -vz), then each one's centre and reach over the box.
		float X[4], Y[4], W[4];
		for (int k = 0; k < 4; k++) {
			X[k] = p0 * m[k] + p1 * m[8 + k];
			Y[k] = p2 * m[4 + k] + p3 * m[8 + k];
			W[k] = -m[8 + k];
		}
		const float c[3] = {0.5f * (b.lo[0] + b.hi[0]), 0.5f * (b.lo[1] + b.hi[1]), 0.5f * (b.lo[2] + b.hi[2])};
		const float e[3] = {0.5f * (b.hi[0] - b.lo[0]), 0.5f * (b.hi[1] - b.lo[1]), 0.5f * (b.hi[2] - b.lo[2])};
		auto at = [&](const float* R) { return R[0] * c[0] + R[1] * c[1] + R[2] * c[2] + R[3]; };
		auto reach = [&](const float* R) { return fabsf(R[0]) * e[0] + fabsf(R[1]) * e[1] + fabsf(R[2]) * e[2]; };
		const float x = at(X), y = at(Y), w = at(W), rx = reach(X), ry = reach(Y), rw = reach(W);
		// The box's largest w + x, w - x, w + y, w - y, w: below 0, all of it is past that plane.
		const float most[5] = {w + x + rw + rx, w - x + rw + rx, w + y + rw + ry, w - y + rw + ry, w + rw};
		bool anyPast = false;
		for (int k = 0; k < 5; k++) anyPast |= (past[k] = past[k] && most[k] < 0.f);
		if (small) {
			const float wn = w - rw, wf = w + rw;
			if (!(wn > 1e-3f)) {
				small = false;  // reaching the camera
			} else {
				// x / w over the box lies between these (x and w taken apart: wider, never narrower).
				const float xl = x - rx, xh = x + rx, yl = y - ry, yh = y + ry;
				lo[0] = std::min(lo[0], xl < 0.f ? xl / wn : xl / wf), hi[0] = std::max(hi[0], xh > 0.f ? xh / wn : xh / wf);
				lo[1] = std::min(lo[1], yl < 0.f ? yl / wn : yl / wf), hi[1] = std::max(hi[1], yh > 0.f ? yh / wn : yh / wf);
				small = std::max(0.5f * (hi[0] - lo[0]) * pxX, 0.5f * (hi[1] - lo[1]) * pxY) < s_tinySkinPx;
			}
		}
		// Drawn whatever the boxes left: too large to leave out, and no plane all of them are past.
		if (!small && !anyPast) return 0;
	}
	if (s_chunkCull && (past[0] || past[1] || past[2] || past[3] || past[4])) return 1;
	return small ? 2 : 0;  // (not finite: drawn)
}

static void drawTriangles() {
	if (s_etcOutHead.load(std::memory_order_relaxed) != s_etcOutTail.load(std::memory_order_relaxed)) etcApply();
	if (((rs.bp[BP_GENMODE] >> 14) & 3) == 3) return;  // every face culled
	// A skinned resident mesh off screen or too small to see (skinnedHidden), before any of its work;
	// under chunkCull's own conditions (clipping on, not the CPU path's tracing or debug colours, not
	// orthographic, not a map pass, culling not turned off).
	if (r_arena && (r_fmt & VF_MTX) && r_class == PRIM_TRIS && r_nidx && !s_debugColors && !s_tracing && !s_mapOn &&
	    !GXPC_CullOff && rs.xfReg[0x05] == 0 && !(rs.xfReg[XFR_PROJ + 6] & 1) && (s_chunkCull || s_tinySkinPx > 0.f)) {
		const uint64_t t0 = perfTick();
		PICA_RZONE(RZ_SKIN);
		const int h = skinnedHidden();
		PICA_RZONE(RZ_DRAW_SETUP);
		s_skinTicks += perfTick() - t0;
		if (h) {
			s_skinOut[h - 1] += 1;
			s_skinOutIdx[h - 1] += r_nidx;
			return;
		}
	}
	if (s_afterTexCopy) s_drawsAfterCopy++;
	else s_drawsBeforeCopy++;
	s_drawsCounted++;

	if (s_rsGen == s_rsGenLastDraw) s_drawsSameState++;
	s_rsGenLastDraw = s_rsGen;
	const VtxFmtLayout& L = r_layout;
	uint32_t n = r_count, nidx = uint32_t(r_nidx);

	s_perfBatches++;
	s_perfVerts += n - (r_spans ? r_bmin : 0);
	// The textures the TEV stages sample, per (map, coordinate) pair, and the combiner stages,
	// which give PICA texture units to the pairs they use (none in debug-colour mode).
	const bool debug = s_debugColors;
	PICA_RZONE(RZ_TEV);
	uint64_t perfTev0 = perfTick(), tevT1 = perfTev0;
	// A draw that comes with no change to anything worked out below (the BP, XF and konst registers,
	// the TLUTs, the texture images and the EFB copies: s_rsGen; the vertex format; the frame, as
	// the textures are checked once a frame; the colour modes) takes the last draw's TEV setup,
	// textures and PICA state as they were: in Delfino Plaza 42% of the draws (a material's shapes
	// after its first), each saving the TEV read, the texture lookups, the state and its key. They
	// are worked out in place (s_fp), so taking them copies nothing; the CPU path, which changes the
	// state for its own draw, leaves them invalid.
	struct FastState {
		bool valid, debug;
		int opaque;
		uint32_t gen, fmt, frame;
		TevSetup tev;
		const TevSetup* tp;  // the setup drawn with: a TEV cache entry's (in place), or tev
		PicaTex* ptex[kMaxPairs];
		const EfbCopy* pcopy[kMaxPairs];
		bool pwhite[kMaxPairs];
		PicaState st;
		bool translated;
		unsigned dumpId;
		PicaTex* utex[PICA_MAX_TEX];
		const EfbCopy* ucopy[PICA_MAX_TEX];
		int ucoord[PICA_MAX_TEX];
	};
	static FastState s_fp, s_fpOld;  // (s_fpOld: draw_state_check's copy)
	TevSetup& tev = s_fp.tev;
	PicaTex*(&ptex)[kMaxPairs] = s_fp.ptex;
	const EfbCopy*(&pcopy)[kMaxPairs] = s_fp.pcopy;
	bool(&pwhite)[kMaxPairs] = s_fp.pwhite;
	PicaState& st = s_fp.st;
	bool& translated = s_fp.translated;
	unsigned& dumpId = s_fp.dumpId;
	PicaTex*(&utex)[PICA_MAX_TEX] = s_fp.utex;
	const EfbCopy*(&ucopy)[PICA_MAX_TEX] = s_fp.ucopy;
	int(&ucoord)[PICA_MAX_TEX] = s_fp.ucoord;
	const bool same = s_fp.valid && s_fp.gen == s_rsGen && s_fp.fmt == r_fmt && s_fp.frame == s_rFrames &&
	                  s_fp.debug == debug && s_fp.opaque == s_opaque && !s_verbose && !s_tracing;
	if (same && !s_fpCheck) {
		s_drawsFast++;
	} else {
		if (same) {
			s_fpOld = s_fp;
			s_fpOld.tev = *s_fp.tp;  // its contents: an entry may be gone by the comparison
			s_fpOld.tp = &s_fpOld.tev;
		}
		else if (++s_stGen == 0) s_stGen = 1;
		memset(ptex, 0, sizeof ptex);
		memset(pcopy, 0, sizeof pcopy);
		translated = true;
		dumpId = 0;
		memset(utex, 0, sizeof utex);
		memset(ucopy, 0, sizeof ucopy);
		memset(ucoord, 0, sizeof ucoord);
		readTev(tev);
		{
			const uint64_t t = perfTick() - perfTev0;
			perfAdd(PERF_TEV, t);
			s_tevPartTicks[0] += t;
		}
		for (int p = 0; p < kMaxPairs; p++) pwhite[p] = true;
		if (!debug) {
			PerfScope ps(PERF_TEX);
			RZONE(RZ_TEX);
			for (int p = 0; p < tev.nPairs; p++) {
				ptex[p] = textureForMap(tev.pairMap[p], &pcopy[p]);
				pwhite[p] = ptex[p] == nullptr;
				if (ptex[p] && !pcopy[p]) {
					const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, tev.pairMap[p])];
					tev.pairTexels[p] = ((img0 & 0x3FF) + 1) * (((img0 >> 10) & 0x3FF) + 1);
					tev.pairFmt[p] = uint8_t((img0 >> 20) & 15);
					// (Not a movie plane served in its place: no values for that.)
					const TexEntry* me = s_mapEntry[tev.pairMap[p] & 7];
					if (me && me->tex == ptex[p] && me->hasAvg) {
						for (int i = 0; i < 4; i++) tev.pairConst[p][i] = int16_t((me->avg >> (24 - 8 * i)) & 0xFF);
						tev.pairMinA[p] = me->minA;
					}
				}
			}
			// A mask's step that is the same everywhere (the goop all on or all off), folded, and the
			// textures it leaves unread left out, when what remains translates exactly; before any
			// special case or fallback counts textures.
			// The answer is remembered per setup (FoldMemo): the trial translation is the costly part,
			// and the same goop-masked materials draw every frame.
			if (foldMayApply(tev)) {
				uint64_t fk = hashBytes(pwhite, sizeof pwhite, hashBytes(&tev, sizeof tev));
				fk = hashBytes(rs.kreg, sizeof rs.kreg, hashBytes(&rs.bp[BP_TEV_REG], 8 * sizeof rs.bp[0], fk));
				if (!fk) fk = 1;
				FoldMemo* set = s_foldMemo[fk % kFoldMemoSets];
				if (set[1].key == fk) std::swap(set[0], set[1]);
				if (set[0].key != fk) {
					set[1] = set[0];
					FoldMemo& fm = set[0];
					fm.key = fk;
					fm.fold = false;
					memset(fm.unread, 0, sizeof fm.unread);
					TevSetup folded = tev;
					if (foldConstantStep(folded, fm.unread)) {
						bool w[kMaxPairs];
						for (int p = 0; p < kMaxPairs; p++) w[p] = pwhite[p] || fm.unread[p];
						PicaState trial = st;
						resetTev(trial, folded);
						TevSetup t2 = folded;
						fm.fold = translateTev(t2, w, trial);
					}
					memcpy(fm.colorEnv, folded.colorEnv, sizeof fm.colorEnv);
				}
				const FoldMemo& fm = set[0];
				if (fm.fold) {
					tevLogOnce("a mask's step the same everywhere, folded, textures it leaves unread left out", 0,
					           tev.numStages, tev.colorEnv[0], tev.alphaEnv[0]);
					memcpy(tev.colorEnv, fm.colorEnv, sizeof fm.colorEnv);
					for (int p = 0; p < tev.nPairs; p++)
						if (fm.unread[p]) {
							ptex[p] = nullptr;
							pwhite[p] = true;
						}
				}
			}
		}
		// A movie with stages of its own after the conversion (isThpPrefix): the frame as RGB.
		if (!debug && isThpPrefix(tev)) {
			const int pu = tev.stagePair[0], pv = tev.stagePair[1], py = tev.stagePair[2];
			if (ptex[pu] && ptex[pv] && ptex[py] && !pcopy[pu] && !pcopy[pv] && !pcopy[py])
				if (PicaTex* rgb = thpRgbTexture(tev)) {
					thpPrefixToTexture(tev);
					ptex[py] = rgb;
					pwhite[pu] = pwhite[pv] = true;  // no stage reads them now
					tevLogOnce("movie converted on the CPU for the stages after it", 4, tev.numStages, tev.colorEnv[0],
					           tev.alphaEnv[0]);
				}
		}
		perfTev0 = perfTick();

		const uint64_t tevKey = tevCacheKey(pwhite, tev.nPairs, debug, ptex);
		// The last batch's entry when the key repeats (the map's elements stay where they are until it
		// is cleared), else a lookup.
		static uint64_t s_lastTevKey;
		static const TevCacheEntry* s_lastTevEntry;
		const TevCacheEntry* hitEntry = nullptr;
		if (s_lastTevEntry && tevKey == s_lastTevKey) {
			hitEntry = s_lastTevEntry;
		} else {
			TevFront& f = s_tevFront[(tevKey ^ tevKey >> 32) & 255];
			if (f.gen == s_tevFrontGen && f.key == tevKey) {
				hitEntry = f.e;
			} else {
				auto tevHit = s_tevCache.find(tevKey);
				if (tevHit != s_tevCache.end()) {
					hitEntry = &tevHit->second;
					f = TevFront{tevKey, &tevHit->second, s_tevFrontGen};
				}
			}
		}
		const bool cached = hitEntry != nullptr;
		s_fp.tp = cached ? &hitEntry->tev : &tev;
		if (cached) {
			const_cast<TevCacheEntry*>(hitEntry)->usedFrame = s_rFrames;
			// (Its setup is read where it is, s_fp.tp: copying it was ~4 us a hit on a console, its
			// cache lines missed.)
			st = hitEntry->st;
			translated = hitEntry->translated;
			dumpId = hitEntry->dumpId;
			s_lastTevKey = tevKey;
			s_lastTevEntry = hitEntry;
		}
		tevT1 = perfTick();
		s_tevPartTicks[1] += tevT1 - perfTev0;
		if (cached) s_tevHits++;
		else s_tevMisses++;
		if (!cached) {  // the state the setup is translated with (a hit's is the entry's)
			memset(&st, 0, sizeof st);  // the PICA side compares states bytewise
			currentPicaState(st);
			alphaTest(st);
		}
		if (cached) {
		} else if (debug) {
			tev.nUnits = 0;
		} else if (isThpSetup(tev) && ptex[tev.stagePair[0]] && ptex[tev.stagePair[1]] && ptex[tev.stagePair[2]]) {
			translateThp(tev, st);
		} else if (isStampSetup(tev) && ptex[tev.stagePair[0]] && ptex[tev.stagePair[2]]) {
			translateStamp(tev, st);
		} else if (isSeaWrapSetup(tev) && ptex[tev.stagePair[0]] && ptex[tev.stagePair[1]]) {
			translateSeaWrap(tev, st);
		} else if (isGoopRimSetup(tev) && ptex[tev.stagePair[0]] && ptex[tev.stagePair[1]]) {
			translateGoopRim(tev, st);
		} else if (isFourTexSetup(tev) && ptex[tev.stagePair[0]] && ptex[tev.stagePair[1]] && ptex[tev.stagePair[2]] &&
		           ptex[tev.stagePair[3]]) {
			translateFourTex(tev, st);
		} else if (isCoinSpecSetup(tev)) {
			translateCoinSpec(tev, st);
		} else if (isGroundGlintSetup(tev, st) && ptex[tev.stagePair[0]] && ptex[tev.stagePair[1]]) {
			translateGroundGlint(tev, st);
		} else {
			translated = translateTevFallback(tev, pwhite, st);
			if (s_tevSymOn) tevSymImprove(tev, pwhite, st, translated);
		}
		if (!cached && !debug && !translated) {
			resetTev(st, tev);
			for (uint32_t s = 0; s < tev.numStages; s++) {
				const int pr = tev.stagePair[s];
				if (pr < 0 || !ptex[pr]) continue;
				PicaTevStage& ps = st.stage[0];
				const bool rasNull = ((tev.order[s] >> 7) & 7) == 7;
				ps.src_rgb = ps.src_alpha = uint16_t(SRC_TEX0) | (rasNull ? 0 : SRC_PRIMARY << 4);
				ps.func_rgb = ps.func_alpha = rasNull ? FN_REPLACE : FN_MODULATE;
				st.nstages = 1;
				tev.nUnits = 1;
				tev.unitPair[0] = pr;
				break;
			}
		}
		if (!cached) {
			const uint64_t t2 = perfTick();
			s_tevPartTicks[2] += t2 - tevT1;
			tevT1 = t2;
			if (s_tevCache.size() >= kTevCacheMax) {
				// The entries not found in the last two frames go (animated TEV colours make new keys
				// every frame); emptying the whole cache made every material miss again after it.
				for (auto it = s_tevCache.begin(); it != s_tevCache.end();)
					it = it->second.usedFrame + 2 < s_rFrames ? s_tevCache.erase(it) : std::next(it);
				if (s_tevCache.size() >= kTevCacheMax) s_tevCache.clear();
				s_lastTevEntry = nullptr;
				s_tevFrontGen++;
				s_tevClears++;
			}
			TevCacheEntry& e = s_tevCache[tevKey];
			e.usedFrame = s_rFrames;
			s_lastTevKey = tevKey;
			s_lastTevEntry = &e;
			s_tevEntries = uint32_t(s_tevCache.size());
			e.tev = tev;
			e.st = st;
			e.translated = translated;
			e.dumpId = 0;
		}
		const TevSetup* tu = s_fp.tp;
		static const uint8_t kWrap[4] = {0, 2, 3, 2};  // clamp, repeat, mirror -> GPU_TEXTURE_WRAP_PARAM
		for (int u = 0; u < tu->nUnits; u++) {
			const int pr = tu->unitPair[u];
			utex[u] = ptex[pr];
			ucopy[u] = pcopy[pr];
			ucoord[u] = tu->pairCoord[pr];
			if (!utex[u]) continue;
			const uint32_t mode0 = rs.bp[bpTexReg(BP_TX_MODE0, tu->pairMap[pr])];
			st.tex[u] = utex[u];
			st.wrap_s[u] = kWrap[mode0 & 3];
			st.wrap_t[u] = kWrap[(mode0 >> 2) & 3];
			// GX's filters: bit 4 when magnified; bits 5-7 when minified, the mip mode (0 none, 1 nearest
			// level, 2 between levels) and bit 7 linear within a level (sms-pc-port's kFiltGx). The magnified
			// one once stood for both, so textures the game samples nearest when minified (Delfino Plaza's
			// roof atlas) were blended there. Bits 5-7 were then read as the GX API's enum, which put the
			// game's usual filters (4 linear, 6 trilinear) at nearest within a level.
			const uint32_t minf = (mode0 >> 5) & 7;
			st.linear[u] = uint8_t(((mode0 >> 4) & 1) | (minf & 4 ? 2 : 0) | ((minf & 3) == 2 ? 4 : 0));
			// movie_decode = half: the player samples its planes nearest (THPDraw.c, GX_NEAR), which at
			// half the size, drawn at about its own size, doubled or dropped a row every few: linear.
			if (s_movieHalf && moviePlane(rs.texImage[tu->pairMap[pr]])) st.linear[u] = 1 | 2;
			st.lod_bias[u] = int16_t(int8_t((mode0 >> 9) & 0xFF) * 8);  // s2.5 -> 1/256
			// A perspective draw reading a one-byte map copy is the goop layer on the ground.
			if (ucopy[u] && (ucopy[u]->fmt == 1 || (ucopy[u]->fmt >= 7 && ucopy[u]->fmt <= 10)) &&
			    !(rs.xfReg[XFR_PROJ + 6] & 1))
				st.depth_bias = 1;
		}
		if (!debug && ((!cached && s_verbose) || s_tracing)) {
			// Blend (BP 0x41), depth (0x40), alpha compare (0xF3), channel controls and the first
			// vertex's colours, for the dump.
			const VtxFmtLayout& L0 = r_layout;
			uint32_t c0 = 0, c1 = 0;
			if (r_count && (r_fmt & VF_CLR0)) memcpy(&c0, r_verts + L0.clr[0], 4);
			if (r_count && (r_fmt & (VF_CLR0 << 1))) memcpy(&c1, r_verts + L0.clr[1], 4);
			char extra[240];
			snprintf(extra, sizeof extra,
			         "clip %s cmode0 %06x zmode %06x alphacmp %06x chans %u ctrl %04x/%04x %04x/%04x mat %08x %08x amb %08x %08x "
			         "vtx clr %08x %08x (fmt %x)",
			         rs.xfReg[0x05] ? "off" : "on", rs.bp[BP_CMODE0] & 0xFFFFFF, rs.bp[BP_ZMODE] & 0xFFFFFF, rs.bp[BP_ALPHACOMPARE] & 0xFFFFFF,
			         rs.xfReg[XFR_NUMCHANS] & 3, rs.xfReg[XFR_COLOR0CTRL] & 0x7FFF, rs.xfReg[XFR_ALPHA0CTRL] & 0x7FFF,
			         rs.xfReg[XFR_COLOR0CTRL + 1] & 0x7FFF, rs.xfReg[XFR_ALPHA0CTRL + 1] & 0x7FFF, rs.xfReg[XFR_MAT0],
			         rs.xfReg[XFR_MAT0 + 1], rs.xfReg[XFR_AMB0], rs.xfReg[XFR_AMB0 + 1], __builtin_bswap32(c0),
			         __builtin_bswap32(c1), r_fmt);
			dumpId = tevDump(*tu, st, translated, ptex, pcopy, extra);
			if (!cached || !s_tevCache[tevKey].dumpId) s_tevCache[tevKey].dumpId = dumpId;
		}
		if (s_opaque) {
			if (s_opaque == 1) st.blend = 0;
			st.alpha_test = st.alpha_test2 = 0;
			st.alpha_func = 1;  // GPU_ALWAYS
		}
		// The check (settings.txt draw_state_check): a draw that could have taken the last draw's
		// setup works it out, and each part is compared with what it would have taken.
		if (same) {
			s_fpChecked++;
			const bool differs = memcmp(s_fp.tp, &s_fpOld.tev, sizeof tev) != 0 || memcmp(ptex, s_fpOld.ptex, sizeof ptex) != 0 ||
			                     memcmp(pcopy, s_fpOld.pcopy, sizeof pcopy) != 0 ||
			                     memcmp(pwhite, s_fpOld.pwhite, sizeof pwhite) != 0 || memcmp(&st, &s_fpOld.st, sizeof st) != 0 ||
			                     translated != s_fpOld.translated || memcmp(utex, s_fpOld.utex, sizeof utex) != 0 ||
			                     memcmp(ucopy, s_fpOld.ucopy, sizeof ucopy) != 0 ||
			                     memcmp(ucoord, s_fpOld.ucoord, sizeof ucoord) != 0;
			if (differs) s_fpDiffer++;
		}
		s_fp.valid = true;
		s_fp.gen = s_rsGen;
		s_fp.fmt = r_fmt;
		s_fp.frame = s_rFrames;
		s_fp.debug = debug;
		s_fp.opaque = s_opaque;
	}
	{
		const uint64_t t3 = perfTick();
		perfAdd(PERF_TEV, t3 - perfTev0);
		s_tevPartTicks[3] += t3 - tevT1;
	}
	PICA_RZONE(RZ_PROJ);
	if (s_skipTev && dumpId >= s_skipTev && dumpId <= s_skipTevTo) return;  // (GX3DS_SetSkipTev: a debugging aid)
	// A projective texgen on a unit other than 0 (Bowser's hot tub: the water's lookup of the screen
	// copy, ~14K vertices): that unit and unit 0 swap, as the PICA divides per pixel on unit 0 only
	// (otherwise the draw takes the CPU path). Once swapped, unit 0 is the projective one, so draws
	// taking this setup again leave it as it is.
	const TevSetup* tu = s_fp.tp;  // the setup drawn with (a cache entry's, or tev)
	if (!debug && tu->nUnits > 1 && pica_gx_projective()) {
		auto projective = [&](int un) {
			if (!utex[un]) return false;
			const uint32_t tg = rs.xfReg[XFR_TEXGEN + ucoord[un]];
			return ((tg >> 1) & 1) && ((tg >> 4) & 7) == 0;
		};
		int pu = -1;
		for (int un = 1; un < tu->nUnits && pu < 0; un++)
			if (projective(un)) pu = un;
		if (pu > 0 && !projective(0)) {
			std::swap(utex[0], utex[pu]);
			std::swap(ucopy[0], ucopy[pu]);
			std::swap(ucoord[0], ucoord[pu]);
			if (tu != &tev) {  // the entry's setup is shared: this draw's own copy, swapped
				tev = *tu;
				tu = s_fp.tp = &tev;
			}
			std::swap(tev.unitPair[0], tev.unitPair[pu]);
			std::swap(st.tex[0], st.tex[pu]);
			std::swap(st.wrap_s[0], st.wrap_s[pu]);
			std::swap(st.wrap_t[0], st.wrap_t[pu]);
			std::swap(st.linear[0], st.linear[pu]);
			std::swap(st.lod_bias[0], st.lod_bias[pu]);
			auto swapSrc = [&](uint16_t& srcs) {
				uint16_t o = 0;
				for (int k = 0; k < 3; k++) {
					uint16_t v = (srcs >> (4 * k)) & 15;
					if (v == SRC_TEX0) v = uint16_t(SRC_TEX0 + pu);
					else if (v == SRC_TEX0 + pu) v = SRC_TEX0;
					o |= uint16_t(v << (4 * k));
				}
				srcs = o;
			};
			for (int i = 0; i < st.nstages; i++) {
				swapSrc(st.stage[i].src_rgb);
				swapSrc(st.stage[i].src_alpha);
			}
			if (++s_stGen == 0) s_stGen = 1;
		}
	}
	// In 3D, a draw reading a copy of the screen (the heat haze, the distance blur on the same mesh,
	// water and Shadow Mario's warps) pastes a flat picture over the scene, and in the right eye
	// that picture can be the left eye's: left out while the slider is up. Copies of a part of
	// the screen (maps such as the goop's, small render targets) are drawn as usual.
	// Only single-stage ones in the world: the haze's mesh (Bianco Hills: 6624 vertices, the
	// distance blur on it). Draws mixing the copy with more (the goop enemies' bodies) are drawn,
	// each eye from its own copy, or they vanished; so are 2D pastes of the screen (the title's
	// fade into the file select, 8 vertices), which have no depth.
	if (s_eye >= 0 && !debug && tu->numStages == 1 && !(rs.xfReg[XFR_PROJ + 6] & 1)) {
		for (int u = 0; u < PICA_MAX_TEX; u++) {
			const EfbCopy* c = ucopy[u];
			if (!c || c->fmt == 1 || (c->fmt >= 7 && c->fmt <= 10)) continue;
			if (c->w >= 480.f && c->h >= 336.f) {
				s_stereoScreenSkips++;
				return;
			}
		}
	}
	IndUnit ind[PICA_MAX_TEX];
	IndKind indKind = IND_WATER;
	static uint32_t s_densFrame;
	static uint16_t s_densSeen[256], s_densSeenGen[256], s_densGenNow;  // draws of each key this frame
	bool densTurn = false;
	if (s_texReduce == 3 && !debug && reduceActive()) {
		if (s_densFrame != s_rFrames) s_densFrame = s_rFrames, s_densGenNow++;
		uint32_t key = uint32_t(n) * 0x9E3779B1u ^ nidx * 0x85EBCA77u;
		for (int u = 0; u < PICA_MAX_TEX; u++) key = (key ^ uint32_t(uintptr_t(utex[u]) >> 4)) * 0xC2B2AE35u;
		key ^= key >> 15;
		const uint32_t slot = key & 255;
		if (s_densSeenGen[slot] != s_densGenNow) s_densSeenGen[slot] = s_densGenNow, s_densSeen[slot] = 0;
		densTurn = (key + s_densSeen[slot]++ + s_rFrames) % kDensEvery == 0;
	}
	if (densTurn) {
		const uint64_t t0 = perfTick();
		RZONE(RZ_DENSITY);
		densityNote(*tu, utex, ucopy, ucoord);
		if (s_perfTimers) s_densTicks += perfTick() - t0;
	}
	PICA_RZONE(RZ_INDIRECT);
	const bool indirect = !debug && planIndirect(*tu, utex, ucopy, ind, indKind);
	s_lastFb = -1;
	if (indirect && indKind == IND_HEAT_HAZE && s_hazeMode == 2 && s_gpuTransform &&
	    drawHazeGpu(L, n, nidx, *tu, utex, ucopy, ucoord, st, ind))
		return;
	if (indirect && indKind == IND_SHADOW_MARIO && s_smGpu && s_gpuTransform && drawIndGpu(L, n, nidx, *tu, utex, ucopy, ucoord, st, ind))
		return;
	if (indirect) gpuFail(FB_INDIRECT, n);
	else if (s_gpuTransform && drawGpu(L, n, nidx, *tu, debug, utex, ucopy, ucoord, st)) return;
	PICA_RZONE(RZ_CPU_PATH);
	s_cpuBatches++;
	s_fp.valid = false;  // (the CPU path changes the state for its own draw)
	if (r_spans) {
		flattenSpans();
		n = r_count;
	}
	// A projective texgen on unit 0 (the sea's lookup of the screen copy, which the sea's colour
	// comes from): its (s q, t q, q) go to the GPU, which divides per pixel (texture unit 0 in
	// projection mode). Divided here per vertex, the coordinates bend across a large polygon and
	// it shows the wrong part of the screen. q travels in unit 2's coordinate, so unit 2 must be free.
	if (utex[0] && !utex[2]) {
		const uint32_t tg0 = rs.xfReg[XFR_TEXGEN + ucoord[0]];
		const bool proj0 = ((tg0 >> 1) & 1) && ((tg0 >> 4) & 7) == 0;
		if (st.proj0 != proj0) {
			st.proj0 = proj0;
			if (++s_stGen == 0) s_stGen = 1;
		}
	}
	PicaVtx* out;
	uint16_t* oidx;
	// A traced frame draws everything on this path; when the ring is full, its draws still go to
	// the trace (transformed into a heap buffer), they are just not drawn.
	// Indirect draws: transformed into scratch, then subdivided into the ring (indSubdivide).
	static std::vector<PicaVtx> s_indVtx;
	static std::vector<uint16_t> s_indIdx;
	static std::vector<float> s_indCrd;  // per vertex and unit: the indirect stage's (s, t)
	bool submit = true;
	if (indirect) {
		s_indVtx.resize(n);
		s_indIdx.resize(nidx);
		s_indCrd.resize(size_t(n) * PICA_MAX_TEX * 2);
		out = s_indVtx.data();
		oidx = s_indIdx.data();
	} else {
		submit = pica_alloc(n, nidx, &out, &oidx);
	}
	static std::vector<PicaVtx> s_traceVtx;
	static std::vector<uint16_t> s_traceIdx;
	if (!submit) {
		if (!s_tracing) return;
		s_traceVtx.resize(n);
		s_traceIdx.resize(nidx);
		out = s_traceVtx.data();
		oidx = s_traceIdx.data();
	}
	const uint64_t perfXform0 = perfTick();
	gxLightsChanged();

	// Projection (GXSetProjection) and viewport (GXSetViewport), as the GX shader reads them.
	const float p0 = xff(XFR_PROJ), p1 = xff(XFR_PROJ + 1), p2 = xff(XFR_PROJ + 2), p3 = xff(XFR_PROJ + 3),
	            p4 = xff(XFR_PROJ + 4), p5 = xff(XFR_PROJ + 5);
	const bool ortho = rs.xfReg[XFR_PROJ + 6] & 1;
	const float rowScale = efbRowScale();
	const float vsx = xff(XFR_VIEWPORT), vsy = xff(XFR_VIEWPORT + 1) / rowScale, vsz = xff(XFR_VIEWPORT + 2);
	const float vcx = xff(XFR_VIEWPORT + 3) - 342.0f, vcy = (xff(XFR_VIEWPORT + 4) - 342.0f) / rowScale,
	            vcz = xff(XFR_VIEWPORT + 5);
	const bool noClip = rs.xfReg[0x05] != 0;
	const bool eyeOn = s_eye >= 0 && stereoView(vsx);
	const float eyeS = eyeOn && !ortho ? s_eyeShift : 0.f;  // as the shader's: x + s max(w - K, 0)

	// The colour channels the TEV stages read (0 or 1) for the rgb and the alpha: material
	// register or vertex colour, times GX's lighting where it is on (gxLighting).
	const int ch = debug ? 0 : tu->rasRgbChan, cha = debug ? 0 : tu->rasAChan;
	const uint32_t cctrl = rs.xfReg[XFR_COLOR0CTRL + ch], actrl = rs.xfReg[XFR_ALPHA0CTRL + cha], mat = rs.xfReg[XFR_MAT0 + ch],
	               amat = rs.xfReg[XFR_MAT0 + cha];
	const bool hasClr = (r_fmt & (VF_CLR0 << ch)) != 0, hasAClr = (r_fmt & (VF_CLR0 << cha)) != 0,
	           hasNrm = (r_fmt & VF_NRM) != 0, hasMtx = (r_fmt & VF_MTX) != 0;
	const bool clrFromVtx = (cctrl & 1) && hasClr, alphaFromVtx = (actrl & 1) && hasAClr;
	const bool lightOn = ((cctrl >> 1) & 1) || ((actrl >> 1) & 1);
	const uint32_t amb = rs.xfReg[XFR_AMB0 + ch], aamb = rs.xfReg[XFR_AMB0 + cha];
	const uint8_t matRGBA[4] = {uint8_t(mat >> 24), uint8_t(mat >> 16), uint8_t(mat >> 8), uint8_t(amat)};
	const uint32_t defPm = rs.xfReg[XFR_MATIDX_A] & 63;
	const uint32_t matA = rs.xfReg[XFR_MATIDX_A], matB = rs.xfReg[XFR_MATIDX_B];
	const uint8_t defTex[8] = {uint8_t((matA >> 6) & 63),  uint8_t((matA >> 12) & 63), uint8_t((matA >> 18) & 63),
	                           uint8_t((matA >> 24) & 63), uint8_t(matB & 63),         uint8_t((matB >> 6) & 63),
	                           uint8_t((matB >> 12) & 63), uint8_t((matB >> 18) & 63)};
	uint8_t dbg[3] = {0, 0, 0};
	if (debug) debugColor(hasMtx ? r_verts[L.mtx] : defPm, r_verts, r_stride, nidx, dbg);
	uint32_t srtgChan = 0;  // colour channels the units' colour texgens read
	for (int u = 0; u < PICA_MAX_TEX; u++) {
		const uint32_t type = utex[u] ? (rs.xfReg[XFR_TEXGEN + ucoord[u]] >> 4) & 7 : 0;
		if (type == 2 || type == 3) srtgChan |= 1u << (type - 2);
	}

	float copyM[PICA_MAX_TEX][4];  // each copy unit's copyMap, the same for every vertex
	for (int u = 0; u < PICA_MAX_TEX; u++)
		if (ucopy[u]) copyMap(ucopy[u], copyM[u][0], copyM[u][1], copyM[u][2], copyM[u][3]);
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t* v = r_verts + size_t(i) * r_stride;
		float pos[3];
		memcpy(pos, v, 12);
		uint32_t pm = hasMtx ? v[L.mtx] : defPm;
		const float* m = xfMtx(pm * 4);
		float vx = m[0] * pos[0] + m[1] * pos[1] + m[2] * pos[2] + m[3];
		float vy = m[4] * pos[0] + m[5] * pos[1] + m[6] * pos[2] + m[7];
		float vz = m[8] * pos[0] + m[9] * pos[1] + m[10] * pos[2] + m[11];
		float cx, cy, cz, cw;
		if (!ortho) {
			cx = p0 * vx + p1 * vz;
			cy = p2 * vy + p3 * vz;
			cz = p4 * vz + p5;
			cw = -vz;
		} else {
			cx = p0 * vx + p1;
			cy = p2 * vy + p3;
			cz = p4 * vz + p5;
			cw = 1.0f;
		}
		PicaVtx& o = out[i];
		o.x = vcx * cw + vsx * cx;
		if (eyeS != 0.f && cw > kEyeConverge) o.x += eyeS * (cw - kEyeConverge);  // stereo (#87)
		o.y = vcy * cw + vsy * cy;
		// (GameCube depth - 1) w (pica_draw.c's depth), in double: the - 1 cancels most of it.
		o.z = float((double(vcz) * cw + double(vsz) * cz) / 16777215.0 - cw);
		// GX clipping off (XF 0x1005): nothing is clipped by depth, it is clamped. The PICA always
		// clips, so keep the depth inside its range (skies sit on or past the far plane).
		if (noClip && cw > 0.f) o.z = o.z < -cw ? -cw : o.z > 0.f ? 0.f : o.z;
		o.w = cw;

		float q0 = 1.f;
		float chanRG[2][2] = {{0, 0}, {0, 0}};  // for colour texgens
		for (int c = 0; c < 2; c++)
			if (srtgChan & (1u << c)) {
				const float vp[3] = {vx, vy, vz};
				chanLitRG(c, v, L, r_fmt, vp, pm, chanRG[c]);
			}
		for (int u = 0; u < PICA_MAX_TEX; u++) {
			float* tc = o.tc[u];
			if (!utex[u]) {
				tc[0] = tc[1] = 0.f;
				continue;
			}
			float q = 1.f;
			texCoord(ucoord[u], v, L, r_fmt, defTex, tc[0], tc[1], u == 0 && st.proj0 ? &q : nullptr, chanRG);
			if (ucopy[u]) {  // through the copy's source rectangle into its texture's window
				const float* cm = copyM[u];
				tc[0] = tc[0] * cm[0] + cm[1] * q;
				tc[1] = tc[1] * cm[2] + cm[3] * q;
			}
			float us, ut;
			if (pica_tex_uv_scale(utex[u], &us, &ut)) tc[0] *= us, tc[1] *= ut;  // (movie_upload pad)
			if (indirect && ind[u].on) {  // the indirect stage's coordinates here (offsets: indSubdivide)
				float* ic = &s_indCrd[(size_t(i) * PICA_MAX_TEX + u) * 2];
				texCoord(ind[u].coord, v, L, r_fmt, defTex, ic[0], ic[1], nullptr, chanRG);
			}
			if (u == 0) q0 = q;
		}
		if (st.proj0) o.tc[2][0] = q0;

		const uint8_t* src = debug ? dbg : clrFromVtx ? v + L.clr[ch] : matRGBA;
		float f[4] = {1.f, 1.f, 1.f, 1.f};
		if (lightOn || (debug && hasNrm)) {
			float vn[3];
			const float* np = nullptr;
			if (hasNrm) {
				float nrm[3];
				memcpy(nrm, v + L.nrm, 12);
				const float* nm = xfMtx(kXfNrm + pm * 3);  // normal matrices: 3x3, word 0x400 + 3 * index
				vn[0] = nm[0] * nrm[0] + nm[1] * nrm[1] + nm[2] * nrm[2];
				vn[1] = nm[3] * nrm[0] + nm[4] * nrm[1] + nm[5] * nrm[2];
				vn[2] = nm[6] * nrm[0] + nm[7] * nrm[1] + nm[8] * nrm[2];
				const float len = sqrtf(vn[0] * vn[0] + vn[1] * vn[1] + vn[2] * vn[2]);
				for (int k = 0; k < 3; k++) vn[k] = len > 0.f ? vn[k] / len : 0.f;
				np = vn;
			}
			if (debug) {  // debug colours: shaded by one light from up-front
				const float d = 0.3f * vn[0] + 0.6f * vn[1] + 0.74f * vn[2];
				f[0] = f[1] = f[2] = 0.35f + 0.65f * (d > 0.f ? d : 0.f);
			} else {
				const float vp[3] = {vx, vy, vz};
				gxLighting(cctrl, actrl, amb, aamb, vp, np, hasClr ? v + L.clr[ch] : nullptr, hasAClr ? v + L.clr[cha] : nullptr,
				           f);
			}
		}
		o.rgba[0] = clamp255(src[0] * f[0]);
		o.rgba[1] = clamp255(src[1] * f[1]);
		o.rgba[2] = clamp255(src[2] * f[2]);
		o.rgba[3] = clamp255((alphaFromVtx ? v[L.clr[cha] + 3] : matRGBA[3]) * f[3]);
	}
	memcpy(oidx, r_idx, size_t(nidx) * 2);
	if (indirect) {
		if (!indSubdivide(ind, indKind, st.proj0, n, nidx, s_indCrd.data(), out, oidx, submit)) return;
		s_fbSplitVerts += s_indOutVtx > n ? s_indOutVtx - n : 0;
		n = s_indOutVtx;  // the subdivided draw's
		nidx = s_indOutIdx;
	}

	if (s_tracing) {
		float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, z0 = 1e9f, z1 = -1e9f, w0 = 1e9f, w1 = -1e9f;
		unsigned nan = 0;
		for (uint32_t i = 0; i < n; i++) {
			const PicaVtx& o = out[i];
			if (o.w != o.w || o.x != o.x || o.y != o.y) nan++;
			w0 = o.w < w0 ? o.w : w0, w1 = o.w > w1 ? o.w : w1;
			if (o.w <= 0.f) continue;
			const float x = o.x / o.w, y = o.y / o.w, z = o.z / o.w + 1.f;  // GameCube depth
			x0 = x < x0 ? x : x0, x1 = x > x1 ? x : x1, y0 = y < y0 ? y : y0, y1 = y > y1 ? y : y1;
			z0 = z < z0 ? z : z0, z1 = z > z1 ? z : z1;
		}
		fprintf(tf(),
		        "[trace] draw %u tev#%u v%u x %.0f..%.0f y %.0f..%.0f z %.4f..%.4f blend %u eq %u/%u f %u,%u/%u,%u bc %08lx "
		        "mask %x depth %u f%u w%u sc %u %u,%u-%u,%u atest %u f%u r%u%s stages %u tr %d units %d copy %d proj %u v0 %02x%02x%02x%02x\n",
		        s_traceDraw++, dumpId, n, x0, x1, y0, y1, z0, z1, st.blend, st.blend_eq, st.blend_aeq, st.blend_src, st.blend_dst,
		        st.blend_asrc, st.blend_adst, (unsigned long)st.blend_color, st.write_mask, st.depth_test, st.depth_func,
		        st.depth_write, st.scissor, st.sc_x0, st.sc_y0, st.sc_x1, st.sc_y1, st.alpha_test, st.alpha_func, st.alpha_ref,
		        st.alpha_test2 ? " +2nd" : "", st.nstages, translated, tu->nUnits, ucopy[0] != nullptr, st.proj0, n ? out[0].rgba[0] : 0, n ? out[0].rgba[1] : 0,
		        n ? out[0].rgba[2] : 0, n ? out[0].rgba[3] : 0);
		const float* m0 = xfMtx((hasMtx ? r_verts[L.mtx] : defPm) * 4);
		float p0f[3] = {0, 0, 0};
		if (n) memcpy(p0f, r_verts, 12);
		for (int u = 0; u < tu->nUnits; u++) {
			const int map = tu->pairMap[tu->unitPair[u]];
			const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map)], tl = rs.bp[bpTexReg(BP_TX_TLUT, map)];
			char bytes[40] = "";
			if (const uint8_t* tp = rs.texImage[map])
				for (int b = 0; b < 16; b++) snprintf(bytes + 2 * b, 3, "%02x", tp[b]);
			fprintf(tf(), "[trace]   unit %d: map %d mode %06lx/%06lx\n", u, map,
			        (unsigned long)(rs.bp[bpTexReg(BP_TX_MODE0, map)] & 0xFFFFFF), (unsigned long)(rs.bp[bpTexReg(BP_TX_MODE1, map)] & 0xFFFFFF));
			fprintf(tf(), "[trace]   unit %d: map %d fmt %u %ux%u at %p [%s] tlut %03x/%u avg rgba %08lx (min a %u, max %08lx) tc0 %g %g%s\n", u,
			        map, (img0 >> 20) & 15, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1, (const void*)rs.texImage[map], bytes,
			        tl & 0x3FF, (tl >> 10) & 3, (unsigned long)traceTexAvg(map), unsigned(s_traceMinA), (unsigned long)s_traceMax,
			        n ? out[0].tc[u][0] : 0.f, n ? out[0].tc[u][1] : 0.f,
			        ucopy[u] ? " (EFB copy)" : utex[u] ? "" : " (none)");
			if (!ucopy[u] && utex[u]) traceTexCheck(tf(), u, map, utex[u]);
			// A 256x256 I8 texture (the goop layer's height map): saved once as a PGM image.
			if (!ucopy[u] && rs.texImage[map] && ((img0 >> 20) & 15) == 1 && (img0 & 0x3FF) == 255 &&
			    ((img0 >> 10) & 0x3FF) == 255) {
				static std::vector<const void*> saved;
				const uint8_t* tp = rs.texImage[map];
				if (std::find(saved.begin(), saved.end(), (const void*)tp) == saved.end()) {
					saved.push_back(tp);
					char path[64];
					snprintf(path, sizeof path, "sdmc:/sms/tex-%08lx.pgm", (unsigned long)(uintptr_t)tp);
					if (FILE* f = fopen(path, "wb")) {
						fprintf(f, "P5 256 256 255\n");
						for (int y = 0; y < 256; y++)
							for (int x = 0; x < 256; x++) fputc(tp[((y >> 2) * 32 + (x >> 3)) * 32 + (y & 3) * 8 + (x & 7)], f);
						fclose(f);
						fprintf(tf(), "[trace]     I8 texture saved to %s\n", path);
					}
				}
			}
			// An all-zero texture (the water's wave map): the 32 bytes before it (a .bti header
			// there?) and how much of its image is zero.
			if (!ucopy[u] && rs.texImage[map] && traceTexAvg(map) == 0) {
				const uint8_t* tp = rs.texImage[map];
				char hdr[72] = "";
				for (int b = 0; b < 32; b++) snprintf(hdr + 2 * b, 3, "%02x", tp[b - 32]);
				const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1;
				uint32_t nz = 0, sz = w * h / 2;
				for (uint32_t b = 0; b < sz; b++) nz += tp[b] != 0;
				fprintf(tf(), "[trace]     zero texture: 32 bytes before [%s], %lu of the first %lu bytes not zero\n", hdr,
				        (unsigned long)nz, (unsigned long)sz);
			}
		}
		for (int p = 0; p < tu->nPairs; p++) {  // textures the draw leaves without a unit (read as a constant)
			bool has = false;
			for (int u = 0; u < tu->nUnits; u++) has |= tu->unitPair[u] == p;
			if (has || tu->pairMap[p] < 0) continue;
			const int map = tu->pairMap[p];
			const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map)];
			const uint32_t avg = traceTexAvg(map);
			fprintf(tf(), "[trace]   pair %d (no unit): map %d fmt %u %ux%u avg rgba %08lx (min a %u, max %08lx)\n", p, map,
			        (img0 >> 20) & 15, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1, (unsigned long)avg, unsigned(s_traceMinA),
			        (unsigned long)s_traceMax);
		}
		fprintf(tf(), "[trace]   w %g..%g nan %u v0 %g %g %g %g pos %g %g %g pm %u m %g %g %g %g / %g %g %g %g / %g %g %g %g proj %g %g %g %g %g %g %s vp %g %g %g %g %g %g fmt %x\n",
		        w0, w1, nan, n ? out[0].x : 0.f, n ? out[0].y : 0.f, n ? out[0].z : 0.f, n ? out[0].w : 0.f, p0f[0], p0f[1], p0f[2],
		        hasMtx ? r_verts[L.mtx] : defPm, m0[0], m0[1], m0[2], m0[3], m0[4], m0[5], m0[6], m0[7], m0[8], m0[9], m0[10],
		        m0[11], p0, p1, p2, p3, p4, p5, ortho ? "ortho" : "persp", vsx, vsy, vsz, vcx, vcy, vcz, r_fmt);
		// GX fog is not drawn (docs/PORTING.md): its registers, for a draw that has it on (the PC port's
		// gx_render.cpp decodes them).
		if ((rs.bp[0xF1] >> 21) & 7)
			fprintf(tf(), "[trace]   fog type %u: %06x %06x %06x %06x colour %06x\n", unsigned((rs.bp[0xF1] >> 21) & 7),
			        unsigned(rs.bp[0xEE] & 0xFFFFFF), unsigned(rs.bp[0xEF] & 0xFFFFFF), unsigned(rs.bp[0xF0] & 0xFFFFFF),
			        unsigned(rs.bp[0xF1] & 0xFFFFFF), unsigned(rs.bp[0xF2] & 0xFFFFFF));
		uint32_t said = 0;
		for (uint32_t t = 0; s_traceRectOn && t + 2 < nidx && said < 200; t += 3) {
			// Its extent on screen, clipped against w > 0 as the GPU clips it (its points in front, and
			// where its edges cross the camera plane).
			float tx0 = 1e9f, tx1 = -1e9f, ty0 = 1e9f, ty1 = -1e9f;
			auto extend = [&](float x, float y, float w) {
				x /= w, y /= w;
				tx0 = x < tx0 ? x : tx0, tx1 = x > tx1 ? x : tx1, ty0 = y < ty0 ? y : ty0, ty1 = y > ty1 ? y : ty1;
			};
			for (int k = 0; k < 3; k++) {
				const PicaVtx& o = out[oidx[t + k]];
				const PicaVtx& p = out[oidx[t + (k + 1) % 3]];
				if (o.w > 1e-3f) extend(o.x, o.y, o.w);
				if ((o.w > 1e-3f) != (p.w > 1e-3f)) {
					const float f = (o.w - 1e-3f) / (o.w - p.w);
					extend(o.x + f * (p.x - o.x), o.y + f * (p.y - o.y), 1e-3f);
				}
			}
			if (tx1 < s_traceRect[0] || tx0 > s_traceRect[2] || ty1 < s_traceRect[1] || ty0 > s_traceRect[3]) continue;
			said++;
			fprintf(tf(), "[trace]   tri %u:", t / 3);
			for (int k = 0; k < 3; k++) {
				const uint32_t i = oidx[t + k];
				const PicaVtx& o = out[i];
				const uint8_t* v = r_verts + size_t(i) * r_stride;
				float pos[3] = {0.f, 0.f, 0.f};  // (a vertex an indirect draw added, past the game's: none)
				if (i < r_count) memcpy(pos, v, 12);
				fprintf(tf(), " [%u screen %.3f %.3f %.6f w %.3f | pos %.4f %.4f %.4f pm %u | tc0 %.6f %.6f q %.6f]", unsigned(i), o.x / o.w,
				        o.y / o.w, o.z / o.w + 1.f, o.w, pos[0], pos[1], pos[2], unsigned(hasMtx && i < r_count ? v[L.mtx] : defPm), o.tc[0][0], o.tc[0][1],
				        o.tc[2][0]);
			}
			fprintf(tf(), "\n");
		}
		// Unit 0's texture as the game's data decodes, for the draws with triangles there (a few).
		if (said && utex[0] && !ucopy[0] && s_traceTexDumps < 16) {
			const int map = tu->pairMap[tu->unitPair[0]];
			const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, map)];
			const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
			if (rs.texImage[map] && fmt != 8 && fmt != 9 && fmt != 10) {
				std::vector<uint8_t> rgba(size_t(w) * h * 4);
				decodeTexture(rs.texImage[map], fmt, w, h, nullptr, 0, rgba.data());
				char path[64];
				snprintf(path, sizeof path, "sdmc:/sms/trace-tex-%u.pam", s_traceDraw - 1);
				if (FILE* f = fopen(path, "wb")) {
					fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", unsigned(w), unsigned(h));
					fwrite(rgba.data(), 1, rgba.size(), f);
					fclose(f);
					s_traceTexDumps++;
					fprintf(tf(), "[trace]   unit 0's texture (%ux%u fmt %u) written to %s\n", unsigned(w), unsigned(h), unsigned(fmt), path);
				}
			}
		}
	}
	perfAdd(PERF_XFORM, perfTick() - perfXform0);
	{
		PerfScope ps(PERF_SUBMIT);
		if (submit) {
			pica_draw_same = s_stGen;
			pica_draw_triangles(out, oidx, nidx, &st);
		}
	}
	if (s_perfTimers && s_lastFb >= 0) s_fbTicks[s_lastFb] += perfTick() - perfXform0;
}

// The PICA200 draw: r_verts/r_idx hold the batch, rs the register state.
static void drawBatch() {
	if (r_class == PRIM_TRIS && r_count) drawTriangles();  // lines and points: not yet
	switch (r_class) {
	case PRIM_TRIS:   s_frame.triangles += uint32_t(r_nidx / 3); break;
	case PRIM_LINES:  s_frame.lines += uint32_t(r_nidx / 2); break;
	case PRIM_POINTS: s_frame.points += uint32_t(r_nidx); break;
	}
	s_frame.vertices += r_count;
	s_frame.batches++;
}

// ---- render thread ---------------------------------------------------------------------------
// The renderer (textures, TEV translation, vertex setup, citro3d) runs on its own CPU core: the
// game thread queues records in a single-producer, single-consumer ring and goes on with the game.
// Records: the registers changed since the last one (the front half reports each write:
// bpTouched/xfTouched/tlutTouched, patch 0016), each batch with its vertices and 16-bit indices
// (a resident batch: its indices only), and each EFB copy. The game thread runs at most one frame
// ahead of the render thread. GX3DS_SetRenderThread(0) (D-pad left at launch) draws each record
// as it is queued, on the game thread.
enum RecType : uint32_t { RC_WRAP = 1, RC_STATE, RC_DRAW, RC_COPY, RC_J3DMAT, RC_J3DXF, RC_J3DSIG, RC_PEEK, RC_SCREEN, RC_STAGECLEAR };
struct RecHdr {
	uint32_t type, size;  // size: the whole record, a multiple of 8
};
struct DrawRec {
	uint32_t cls, fmt, stride, count, nidx;
	const uint8_t* arena;  // resident: the batch's first vertex in its page; else the vertices follow
	uint8_t* ext;          // a batch too large for the ring: its vertices and indices, malloc'd
	VtxFmtLayout L;
	uint32_t kreg[8];      // the registers the front half also sets directly (gx_api.cpp)
	const uint8_t* texImage[8];
	void* copyDest;
	uint32_t stateOff;     // non-zero: the registers to apply first, at this offset in the record
	uint8_t cut;           // pixels cut (profile runs)
	uint8_t amtx;          // resident with matrix indices: pnMax and texMtx hold its runs' matrices
	uint8_t pnMax, texMtx[8];
	uint32_t nspans;       // non-zero: a resident batch, its data nspans IdxSpans (arena at the page's start)
	uint32_t bmin;         // its first vertex in the page
	float bbox[6];         // with nspans: its runs' box (s_bBox)
	uint8_t native;        // native J3D draws (kreg and texture images as the native ops leave them)
};
// Where a draw record's data starts (vertices, then indices; or nothing, with ext).
static const uint32_t kDrawHead = uint32_t(sizeof(RecHdr) + sizeof(DrawRec) + 7) & ~7u;
struct CopyRec {
	uint32_t ctrl;
	void* copyDest;
	uint64_t gAcc[PERF_COUNT];  // the game thread's phases since the last copy
	uint64_t gWait[3];          // its waits for the render thread so far: queue full, frame ahead, arena reset
	uint64_t qBytes;            // bytes queued so far
	uint32_t qPeak, qExt;       // most bytes in the queue since the last copy; batches kept outside it so far
};

static uint8_t* s_ring;
static uint32_t s_ringCap, s_ringMask;
static std::atomic<uint32_t> s_head{0}, s_tail{0};  // bytes queued (game), bytes done (render)
static uint32_t s_wpos;                               // game: where the next record goes
static std::atomic<int> s_rSleeping{0}, s_gSleeping{0};
static bool s_rtWanted = true;
static int s_rtCore = -1;                             // the render thread's core; -1: none
static uint32_t s_gFrames;                            // display copies queued
// For the movie decoder (thp_3ds.cpp): the frame being recorded, and the frames the render side
// has finished. GXDrawDone does not wait for the render side, so a THP texture set the player
// frees after it (THPPlayerDrawDone) may still be read by this frame's draws.
extern "C" uint32_t GX3DS_FrameRecording(void) { return s_gFrames + 1; }
extern "C" uint32_t GX3DS_FramesRendered(void) { return s_rDone.load(); }
static bool s_bNative;                                // the open batch's draws are native J3D ones (j3dBatchNative)
// Registers written since the last state record (game side).
static uint32_t s_dBp[8], s_dXm[4], s_dTlut[32];  // BP registers, 16-word XF memory blocks, 512-byte TLUT blocks
// The bits set in each mask, kept as they are set: stateBytes() is asked many times a frame, and a
// population count of all 44 words cost the GX thread ~7% of its time (the ARM11 has no popcount
// instruction).
static uint32_t s_dNbp, s_dNxm, s_dNt;
// The XF registers written since the last state record (bit r: register r), and their number: a
// record carries only these (it carried all 88 whenever one changed). The render side gives every
// register its last sent value again where native J3D changed it since (renderState), as copying
// all 88 did.
static uint32_t s_dXrMask[3], s_dNxr;
static bool s_dXr, s_dAny, s_dAll = true;
static const uint32_t kXmBlocks = XF_MEM_WORDS / 16, kTlutBlocks = TMEM_TLUT_SIZE / 512;
// Profiler. Game side: waits, queue use. Render side: busy and idle time, and the game side's
// numbers as the last copy record brought them.
static uint64_t s_gWait[3], s_qBytes;
static uint32_t s_qPeak, s_qExt;
static std::atomic<uint64_t> s_rBusy{0};  // (read by profile runs on the game thread: GX3DS_ThreadTicks)
static uint64_t s_rIdle, s_perfRBusy0, s_perfRIdle0;
static uint64_t s_gWaitSeen[3], s_perfGWait0[3], s_qBytesSeen, s_perfQBytes0;
static uint32_t s_qPeakWin, s_qExtSeen;

static bool renderThreaded() { return s_rtCore >= 0; }
static uint64_t gameWaitTicks() {
	uint64_t t = 0;
	for (int i = 0; i < 3; i++) t += s_gWaitSeen[i] - s_perfGWait0[i];
	return t;
}
static void renderThreadPerf(double frames) {
	const double perMs = 1.0 / frames / kTicksPerMs;
	double w[3];
	for (int i = 0; i < 3; i++) {
		w[i] = double(s_gWaitSeen[i] - s_perfGWait0[i]) * perMs;
		s_perfGWait0[i] = s_gWaitSeen[i];
	}
	const double kb = double(s_qBytesSeen - s_perfQBytes0) / frames / 1024.0;
	s_perfQBytes0 = s_qBytesSeen;
	if (s_rtCore >= 0) {
		fprintf(stderr,
		        "[perf]   render thread (core %d): busy %.1f, idle %.1f ms/frame | %s thread waited for it %.1f "
		        "ms/frame (queue full %.1f, a frame ahead %.1f, arena reset %.1f) | queue %.0f KB/frame, peak %u of %u "
		        "KB, %lu big batches outside it so far\n",
		        s_rtCore, double(s_rBusy - s_perfRBusy0) * perMs, double(s_rIdle - s_perfRIdle0) * perMs,
		        streamOn() ? "GX" : "game",
		        w[0] + w[1] + w[2], w[0], w[1], w[2], kb, unsigned(s_qPeakWin >> 10), unsigned(s_ringCap >> 10),
		        (unsigned long)s_qExtSeen);
	} else {
		fprintf(stderr, "[perf]   render thread: off (%s), records drawn on the game thread as queued | queue %.0f "
		        "KB/frame\n", s_rtWanted ? "could not start" : "Left held at launch", kb);
	}
	fprintf(stderr, "[perf]   goop counters: %lu histograms and %lu rasterized counts reused so far (map unchanged), %lu "
	        "histograms kept by the readbacks\n", (unsigned long)s_pmHistReused, (unsigned long)s_pmRasterReused,
	        (unsigned long)s_pmHistKept);
	static uint32_t s_toHeap0;
	fprintf(stderr, "[perf]   %s thread queueing (in batch): registers %.2f, vertices %.2f, indices %.2f ms/frame | "
	        "%.1f batches/frame moved out of the queue\n", streamOn() ? "GX" : "game", s_perfAvgMs[PERF_QSTATE], s_perfAvgMs[PERF_QVERT],
	        s_perfAvgMs[PERF_QIDX], (s_batchToHeap - s_toHeap0) / frames);
	s_toHeap0 = s_batchToHeap;
	s_perfRBusy0 = s_rBusy;
	s_perfRIdle0 = s_rIdle;
	s_qPeakWin = 0;
}

// Front-half hooks (patch 0016).
void bpTouched(uint32_t reg) {
	uint32_t& w = s_dBp[(reg >> 5) & 7];
	const uint32_t bit = 1u << (reg & 31);
	s_dNbp += (w & bit) == 0;
	w |= bit;
	s_dAny = true;
}
void xfTouched(uint32_t addr) {
	if (addr < XF_MEM_WORDS) {
		const uint32_t b = addr >> 4;
		uint32_t& w = s_dXm[b >> 5];
		const uint32_t bit = 1u << (b & 31);
		s_dNxm += (w & bit) == 0;
		w |= bit;
	} else {
		const uint32_t r = addr - XF_REG_BASE;
		if (r < XF_REG_COUNT) {
			uint32_t& w = s_dXrMask[r >> 5];
			const uint32_t bit = 1u << (r & 31);
			s_dNxr += (w & bit) == 0;
			w |= bit;
		}
		s_dXr = true;
	}
	s_dAny = true;
}
void tlutTouched(uint32_t off, uint32_t bytes) {
	if (!bytes) return;
	for (uint32_t b = off >> 9, e = (off + bytes - 1) >> 9; b <= e && b < kTlutBlocks; b++) {
		uint32_t& w = s_dTlut[b >> 5];
		const uint32_t bit = 1u << (b & 31);
		s_dNt += (w & bit) == 0;
		w |= bit;
	}
	s_dAny = true;
}
void stateReset() { s_dAll = true; }

// Game thread: waits until ready(), sleeping on event 1 (the render thread signals it as it goes).
template <class F>
static void gameWaitFor(uint64_t& acc, F ready) {
	if (ready()) return;
	const int why = &acc == &s_gWait[0] ? 0 : &acc == &s_gWait[1] ? 1 : 2;
	SMS3DS_TimelineEvent(7, why);
	const uint64_t t0 = svcGetSystemTick();
	for (;;) {
		s_gSleeping.store(1);
		if (ready()) break;
		pica_event_wait(1);
		s_gSleeping.store(0);
		if (ready()) break;
	}
	s_gSleeping.store(0);
	const uint64_t dt = svcGetSystemTick() - t0;
	acc += dt;
	SMS3DS_TimelineEvent(8, why);
	GX3DS_OursTicks += dt;  // not the front half's own time
	GX3DS_GxWaitTicks += dt;
}

static void renderDrain();
static void renderMain(void*);

// settings.txt render_queue_kb (1024 by default; 2048 measured no different on a New 3DS, where no stage
// filled 1 MB once Bowser's lit draws moved to the GPU). A "queue full" wait in the [perf] line says when
// a bigger one would help.
static uint32_t s_ringWant = 1u << 20;
static void rcInit() {
	if (s_ring) return;
	// Small enough to stay in the New 3DS's 2 MB L2 cache: the game thread writes each byte and the
	// render thread reads it moments later (an 8 MB ring went to memory and back every frame).
	for (uint32_t cap = s_ringWant; cap >= (1u << 20) && !s_ring; cap >>= 1) {  // (the first state record is ~0.5 MB)
		s_ring = static_cast<uint8_t*>(memalign(64, cap));
		s_ringCap = cap;
	}
	if (!s_ring) fatal("gx3ds: no memory for the render queue");
	s_ringMask = s_ringCap - 1;
	s_rtCore = s_rtWanted ? pica_thread_start(renderMain, nullptr) : -1;
	if (s_rtCore >= 0)
		fprintf(stderr, "[gx3ds] render thread on core %d, queue %u KB\n", s_rtCore, unsigned(s_ringCap >> 10));
	else
		fprintf(stderr, "[gx3ds] render thread %s: drawing on the game thread, queue %u KB\n",
		        s_rtWanted ? "could not start" : "off (Left held at launch)", unsigned(s_ringCap >> 10));
}

// Compact rings (GX3DS_SetCompactRings, bit 1; profile runs): when the render thread has caught up
// and the next record would start past kRewindAt, the queue starts again at its beginning (a wrap
// record), so it keeps reusing the same few hundred KB, which stay in the L2 cache the cores share,
// instead of cycling through the whole 1 MB (the game thread slows down sharply when another core
// sweeps the L2: prof_3ds.cpp's part 4). s_qSpan: the furthest a record has reached into the ring
// since GX3DS_RingStats last read it.
static const uint32_t kRewindAt = 128u << 10;
static std::atomic<bool> s_qCompact{false};
static uint32_t s_qSpan;
static void rcRewind() {
	const uint32_t off = s_wpos & s_ringMask;
	if (!s_qCompact.load(std::memory_order_relaxed) || off < kRewindAt || s_tail.load() != s_wpos) return;
	RecHdr* h = reinterpret_cast<RecHdr*>(s_ring + off);
	h->type = RC_WRAP;
	h->size = s_ringCap - off;
	s_wpos += s_ringCap - off;
	s_head.store(s_wpos);
}

// Room for a record of `size` bytes (a multiple of 8, at most the ring's size), contiguous.
static uint8_t* rcReserve(uint32_t size) {
	if (!s_vdata.inRing()) rcRewind();  // (a batch being written in the queue stays where it is)
	uint32_t off = s_wpos & s_ringMask;
	if (off + size > s_ringCap) {  // not before the end: a wrap record there, and on from the start
		const uint32_t pad = s_ringCap - off;
		gameWaitFor(s_gWait[0], [&] { return s_wpos + pad - s_tail.load() <= s_ringCap; });
		RecHdr* h = reinterpret_cast<RecHdr*>(s_ring + off);
		h->type = RC_WRAP;
		h->size = pad;
		s_wpos += pad;
		s_head.store(s_wpos);
		off = 0;
	}
	gameWaitFor(s_gWait[0], [&] { return s_wpos + size - s_tail.load() <= s_ringCap; });
	const uint32_t used = s_wpos + size - s_tail.load();
	if (used > s_qPeak) s_qPeak = used;
	if (off + size > s_qSpan) s_qSpan = off + size;
	return s_ring + off;
}

static void rcCommit(uint32_t size) {
	s_wpos += size;
	s_qBytes += size;
	s_head.store(s_wpos);
	if (s_rtCore < 0) renderDrain();
	else if (s_rSleeping.load()) pica_event_signal(0);
}

static inline uint32_t popcount(const uint32_t* m, int words) {
	uint32_t n = 0;
	for (int i = 0; i < words; i++) n += uint32_t(__builtin_popcount(m[i]));
	return n;
}

// The registers written since the last state record, as one. Layout after the header: flags (bit
// 0: XF registers follow, bit 1: XF memory blocks, bit 2: TLUT blocks), BP mask (8 words) and the
// registers it names, then if flagged the XF memory block mask (4) and the blocks, the TLUT block
// mask (32) and the blocks, and the XF register mask (3) and the registers it names. (The masks of no blocks are left out: TLUTs
// change a few times a frame, and copying and scanning their 32-word mask in every record cost the
// GX and render threads more than the registers.)
// Bytes of the registers written since the last state record (0: none).
static uint32_t stateBytes() {
	if (s_dAll) {
		memset(s_dBp, 0xFF, sizeof s_dBp);
		memset(s_dXm, 0, sizeof s_dXm);
		for (uint32_t b = 0; b < kXmBlocks; b++) s_dXm[b >> 5] |= 1u << (b & 31);
		memset(s_dTlut, 0xFF, sizeof s_dTlut);
		s_dNbp = popcount(s_dBp, 8);
		s_dNxm = popcount(s_dXm, 4);
		s_dNt = popcount(s_dTlut, 32);
		for (uint32_t r = 0; r < XF_REG_COUNT; r++) s_dXrMask[r >> 5] |= 1u << (r & 31);
		s_dNxr = XF_REG_COUNT;
		s_dXr = s_dAny = true;
		s_dAll = false;
	}
	if (!s_dAny) return 0;
	return 4 + 32 + s_dNbp * 4 + (s_dNxm ? 16 + s_dNxm * 64 : 0) + (s_dNt ? 128 + s_dNt * 512 : 0) +
	       (s_dXr ? 12 + s_dNxr * 4 : 0);
}

// Writes them (stateBytes() bytes) and starts over.
static void writeState(uint8_t* dst) {
	PerfScope ps(PERF_QSTATE);
	uint32_t* w = reinterpret_cast<uint32_t*>(dst);
	*w++ = (s_dXr ? 1 : 0) | (s_dNxm ? 2 : 0) | (s_dNt ? 4 : 0);
	memcpy(w, s_dBp, 32);
	w += 8;
	for (int k = 0; k < 8; k++)
		for (uint32_t m = s_dBp[k]; m; m &= m - 1) *w++ = g.bp[k * 32 + __builtin_ctz(m)];
	if (s_dNxm) {
		memcpy(w, s_dXm, 16);
		w += 4;
		for (int k = 0; k < 4; k++)
			for (uint32_t m = s_dXm[k]; m; m &= m - 1) {
				memcpy(w, &g.xfMem[(k * 32 + __builtin_ctz(m)) * 16], 64);
				w += 16;
			}
		memset(s_dXm, 0, sizeof s_dXm);
	}
	if (s_dNt) {
		memcpy(w, s_dTlut, 128);
		w += 32;
		for (int k = 0; k < 32; k++)
			for (uint32_t m = s_dTlut[k]; m; m &= m - 1) {
				memcpy(w, g.tlutMem + (k * 32 + __builtin_ctz(m)) * 512, 512);
				w += 128;
			}
		memset(s_dTlut, 0, sizeof s_dTlut);
	}
	if (s_dXr) {
		memcpy(w, s_dXrMask, 12);
		w += 3;
		for (int k = 0; k < 3; k++)
			for (uint32_t m = s_dXrMask[k]; m; m &= m - 1) *w++ = g.xfReg[k * 32 + __builtin_ctz(m)];
		memset(s_dXrMask, 0, sizeof s_dXrMask);
		s_dNxr = 0;
	}
	memset(s_dBp, 0, sizeof s_dBp);
	s_dNbp = s_dNxm = s_dNt = 0;
	s_dXr = s_dAny = false;
}

static void emitState() {
	GX_ZONE(GZ_STATE_REC);
	const uint32_t n = stateBytes();
	if (!n) return;
	const uint32_t size = (uint32_t(sizeof(RecHdr)) + n + 7) & ~7u;
	uint8_t* p = rcReserve(size);
	RecHdr* h = reinterpret_cast<RecHdr*>(p);
	h->type = RC_STATE;
	h->size = size;
	writeState(p + sizeof(RecHdr));
	rcCommit(size);
}

static uint8_t* rcOpenBatch(size_t* cap) {
	rcInit();
	rcRewind();
	const uint32_t want = 128u << 10;  // room before the ring's end, else it starts at the beginning
	uint32_t off = s_wpos & s_ringMask;
	if (off + kDrawHead + want > s_ringCap) {
		const uint32_t pad = s_ringCap - off;
		gameWaitFor(s_gWait[0], [&] { return s_wpos + pad - s_tail.load() <= s_ringCap; });
		RecHdr* h = reinterpret_cast<RecHdr*>(s_ring + off);
		h->type = RC_WRAP;
		h->size = pad;
		s_wpos += pad;
		s_head.store(s_wpos);
		off = 0;
	}
	*cap = s_ringCap - off - kDrawHead;
	return s_ring + off + kDrawHead;
}

static void rcBatchRoom(size_t bytes) {
	const uint32_t need = kDrawHead + uint32_t(bytes);
	gameWaitFor(s_gWait[0], [&] { return s_wpos + need - s_tail.load() <= s_ringCap; });
	const uint32_t used = s_wpos + need - s_tail.load();
	if (used > s_qPeak) s_qPeak = used;
	const uint32_t end = (s_wpos & s_ringMask) + need;
	if (end > s_qSpan) s_qSpan = end;
}

static uint32_t s_xrSent[XF_REG_COUNT];  // render side: each XF register's last value sent
static uint32_t s_xrNative[3];            // ... the registers native J3D changed since (bit r)
static void renderState(const uint8_t* p) {
	RZONE(RZ_STATE);
	const uint32_t* w = reinterpret_cast<const uint32_t*>(p);
	const uint32_t flags = *w++;
	if ((flags & 5) || w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7]) s_rsGen++;
	uint32_t m[32];
	memcpy(m, w, 32);
	w += 8;
	for (int k = 0; k < 8; k++)
		for (uint32_t b = m[k]; b; b &= b - 1) rs.bp[k * 32 + __builtin_ctz(b)] = *w++;
	if (flags & 2) {
		memcpy(m, w, 16);
		w += 4;
		for (int k = 0; k < 4; k++)
			for (uint32_t b = m[k]; b; b &= b - 1) {
				const uint32_t w0 = (k * 32 + __builtin_ctz(b)) * 16;
				memcpy(&rs.xfMem[w0], w, 64);
				w += 16;
				xfMemChanged(w0, w0 + 15);
			}
	}
	if (flags & 4) {
		memcpy(m, w, 128);
		w += 32;
		for (int k = 0; k < 32; k++)
			for (uint32_t b = m[k]; b; b &= b - 1) {
				memcpy(rs.tlutMem + (k * 32 + __builtin_ctz(b)) * 512, w, 512);
				w += 128;
			}
	}
	if (flags & 1) {
		// The XF registers sent, then the last sent value again for each register native J3D
		// changed since: what copying all 88 from the GX thread's set did.
		uint32_t m3[3];
		memcpy(m3, w, 12);
		w += 3;
		for (int k = 0; k < 3; k++)
			for (uint32_t b = m3[k]; b; b &= b - 1) {
				const int r = k * 32 + __builtin_ctz(b);
				rs.xfReg[r] = s_xrSent[r] = *w++;
			}
		for (int k = 0; k < 3; k++)
			for (uint32_t b = s_xrNative[k]; b; b &= b - 1) {
				const int r = k * 32 + __builtin_ctz(b);
				rs.xfReg[r] = s_xrSent[r];
			}
		memset(s_xrNative, 0, sizeof s_xrNative);
	}
}

static void enqueueDraw() {
	const uint8_t* verts;
	uint32_t count;
	if (s_bArena) {
		// Drawn from the resident page where it is, its indices where the arena stored them (spans).
		count = s_bmax;
		verts = s_bArena;
		s_arenaDrawVerts += s_bmax - s_bmin;
		s_fmtVerts[s_bfmt & 0x1FFF] += s_bmax - s_bmin;
	} else {
		count = s_bcount;
		verts = s_vdata.data();
		s_fmtVerts[s_bfmt & 0x1FFF] += s_bcount;
	}
	const uint32_t nspans = s_bArena ? uint32_t(s_bSpans.size()) : 0;
	const uint32_t nidx = s_bArena ? s_bSpanIdx : uint32_t(s_idx.size());
	const size_t vbytes = s_bArena ? 0 : (size_t(count) * s_bstride + 3) & ~size_t(3);
	const size_t ibytes = s_bArena ? size_t(nspans) * sizeof(IdxSpan) : size_t(nidx) * 2;
	const size_t head = kDrawHead;
	uint8_t* p = nullptr;
	uint32_t stateOff = 0;
	size_t size;
	if (!s_bArena && s_vdata.inRing()) {
		// The vertices are already in the queue, after this record's header: the indices and the
		// registers follow them, if they fit before the ring's end.
		const size_t ib4 = (ibytes + 3) & ~size_t(3);
		const uint32_t sb = stateBytes();
		size = (head + vbytes + ib4 + sb + 7) & ~size_t(7);
		p = s_vdata.data() - head;
		if (p == s_ring + (s_wpos & s_ringMask) && size_t(p - s_ring) + size <= s_ringCap) {
			rcBatchRoom(size - head);
			if (sb) {
				stateOff = uint32_t(head + vbytes + ib4);
				writeState(p + stateOff);
			}
		} else {
			s_vdata.moveToHeap();
			verts = s_vdata.data();
			p = nullptr;
		}
	}
	if (!p) emitState();
	if (!p) size = (head + vbytes + ibytes + 7) & ~size_t(7);
	uint8_t* ext = nullptr;
	if (!p && size > s_ringCap / 4) {
		ext = static_cast<uint8_t*>(malloc(vbytes + ibytes));
		if (!ext) return;  // dropped
		size = head;
		s_qExt++;
	}
	const bool inPlace = p != nullptr;
	if (!inPlace) p = rcReserve(uint32_t(size));
	RecHdr* h = reinterpret_cast<RecHdr*>(p);
	h->type = RC_DRAW;
	h->size = uint32_t(size);
	DrawRec* d = reinterpret_cast<DrawRec*>(p + sizeof(RecHdr));
	d->cls = s_bclass;
	d->fmt = s_bfmt;
	d->stride = s_bstride;
	d->count = count;
	d->nidx = nidx;
	d->arena = s_bArena ? verts : nullptr;
	d->ext = ext;
	d->L = vtxFmtLayout(s_bfmt);
	if (s_bNative) {  // as the native ops leave them (not yet in g)
		j3dEffKregTex(d->kreg, d->texImage);
	} else {
		memcpy(d->kreg, g.kreg, sizeof d->kreg);
		memcpy(d->texImage, g.texImage, sizeof d->texImage);
	}
	d->copyDest = g.copyDest;
	d->stateOff = stateOff;
	d->cut = s_bcut;
	d->amtx = s_bArena && (s_bfmt & VF_MTX);
	d->pnMax = s_bPnMax;
	memcpy(d->texMtx, s_bTexMtx, sizeof d->texMtx);
	d->nspans = nspans;
	d->bmin = s_bArena ? s_bmin : 0;
	memcpy(d->bbox, s_bBox, sizeof d->bbox);
	d->native = s_bNative;
	uint8_t* data = ext ? ext : p + head;
	if (!s_bArena && !inPlace) {
		PerfScope pv(PERF_QVERT);
		memcpy(data, verts, size_t(count) * s_bstride);
	}
	{
		PerfScope pi(PERF_QIDX);
		if (s_bArena) {
			memcpy(data + vbytes, s_bSpans.data(), ibytes);
		} else {
			uint16_t* ix = reinterpret_cast<uint16_t*>(data + vbytes);
			const uint32_t* si = s_idx.data();
			for (uint32_t i = 0; i < nidx; i++) ix[i] = uint16_t(si[i]);
		}
	}
	rcCommit(uint32_t(size));
}

// Map copies left out as the same as the last (mapSame, at the copy). Each frame a goop map is drawn
// from its own last copy plus the frame's stamps, copied out and read back: the GPU's copy and
// fetch and the render thread's convert cost about 8 ms a frame in Bianco Hills, for a map that
// changes only while something is sprayed or spreads. Exact: a pass is a function of its draws'
// inputs (registers, matrices, vertices, the textures it samples) and of the map's last copy; when
// two copies in a row came out the same (pica_efb_readback_same) under draws whose inputs were the
// same, the copy is a fixed point of those draws, and every later frame with the same inputs would
// copy it again. Its copy texture and memory already hold it: the copy and the readback are left out
// until an input changes. Anything that may change on its own (another map's copy, resident
// vertices, texture memory the CPU wrote) is hashed with what tells its version, or stops the skip.
static bool s_mapSameOn = true;  // autorun.txt map_same = off (testing)
extern "C" void GX3DS_SetMapSame(int on) { s_mapSameOn = on != 0; }
static uint64_t s_mpHash;  // this pass's draws' inputs so far
static bool s_mpBad;       // it sampled or drew something whose version is not known
struct MpTex {
	const uint8_t* ptr;
	uint32_t bytes;  // a texture read from memory: checked against the write stamps at the copy
	uint32_t clock;  // an EFB copy (bytes 0): its copy's writeClock()
};
static MpTex s_mpTex[8];
static uint32_t s_mpNTex;
struct MapSame {
	const void* dest;
	uint64_t hash;      // the inputs of its last copy
	uint32_t frame;     // that copy's frame (s_rFrames)
	uint32_t runFrom;   // the first frame of the run of copies with those inputs
	uint32_t clock;     // writeClock() at that copy
	const PicaTex* tex;
	bool fixed;         // two copies in a row in this run came out the same: left out
};
static MapSame s_mapSameAt[kMapCopies];
static void mpBegin() {
	s_mpHash = 0x6D61705061737331ull;
	s_mpBad = false;
	s_mpNTex = 0;
}
static void mpNoteTex(const uint8_t* ptr, uint32_t bytes, uint32_t clock) {
	for (uint32_t i = 0; i < s_mpNTex; i++)
		if (s_mpTex[i].ptr == ptr && s_mpTex[i].bytes == bytes && s_mpTex[i].clock == clock) return;
	if (s_mpNTex == 8) {
		s_mpBad = true;
		return;
	}
	s_mpTex[s_mpNTex++] = MpTex{ptr, bytes, clock};
}
// The part of a map pass its draws may change (pica_efb_readback_rect). A goop map's pass fills the
// map, draws the map's last copy back over all of it, replacing, then the frame's stamps (Bianco Hills:
// 2 to 4 flat quads): with the copy drawn back texel for texel, everything outside the stamps is last
// frame's map, which the map's memory holds already. So the stamps' rectangles bound what changed.
// Unknown (whole, or the GPU's comparison) when the pass draws something not bounded here: a draw
// before any copy drawn back that does not replace the whole scissor, skinned or resident vertices,
// a point behind the eye.
// The copy is not drawn back unchanged everywhere: TPollutionCounterLayer's draw-back (its TEV,
// initGXforPollutionLayer) takes step off the texels below a threshold (goop fading out), takes
// step off every texel (a decaying layer), or adds step to those above it (goop that grows). Those
// texels are known from the map's last readback in memory: the readback converts the tiles holding
// one as well (s_mdLo, s_mdHi: the texels above lo and below hi change). Another draw-back: unknown.
static bool s_mdOk, s_mdBack;
static const uint8_t* s_mdBackTex;
static float s_mdRect[4];  // the stamp being bounded
static float s_mdRects[16][4];
static int s_mdN, s_mdLo, s_mdHi;
// A draw not bounded here (Delfino Plaza: a skinned model, resident, after the copy drawn back,
// every frame): its hash; the pass is still bounded when each such draw is the one at its place in
// the map's previous pass (the frame before), with the textures it reads unwritten since. Drawn
// alike over a map that changed only in the tiles already taken, it changes only those.
static uint64_t s_mdUnbH[8];
static int s_mdUnbN;
static struct { const uint8_t* ptr; uint32_t bytes; } s_mdUnbTex[8];
static int s_mdUnbTexN;
struct MdPrev { const void* dest; uint32_t frame, clock; int n; uint64_t h[8]; };
static MdPrev s_mdPrev[16];
static void mdBegin() {
	s_mdUnbN = s_mdUnbTexN = 0;
	s_mdOk = true;
	s_mdBack = false;
	s_mdBackTex = nullptr;
	s_mdN = 0;
	s_mdLo = s_mdHi = 0;
}
// The draw-back's TEV as one of the three, into s_mdLo / s_mdHi; false if it is none of them.
static bool mdBackMode() {
	const uint32_t n = ((rs.bp[BP_GENMODE] >> 10) & 15) + 1;
	auto in = [](uint32_t ce, int i) { return (ce >> (12 - 4 * i)) & 15; };  // a, b, c, d
	const uint32_t c0 = rs.bp[BP_TEV_COLOR_ENV] & 0xFFFFFF, c1 = rs.bp[BP_TEV_COLOR_ENV + 2] & 0xFFFFFF;
	const bool cmp0 = ((c0 >> 16) & 3) == 3, sub0 = (c0 >> 18) & 1;
	const int step = tevRegComp(1, 0), thr = tevRegComp(2, 0);
	enum { CPREV = 0, C0 = 2, C1 = 4, TEXC = 8, ZERO = 15 };
	if (n == 1 && !cmp0 && sub0 && in(c0, 0) == C0 && in(c0, 1) == ZERO && in(c0, 2) == ZERO && in(c0, 3) == TEXC) {
		s_mdLo = 0, s_mdHi = step > 0 ? 256 : 1;  // decaying: every texel above 0
		return true;
	}
	if (n != 2 || !cmp0 || sub0 || ((c0 >> 20) & 3) != 0 || in(c0, 2) != C0 || in(c0, 3) != ZERO) return false;
	const bool cmp1 = ((c1 >> 16) & 3) == 3, sub1 = (c1 >> 18) & 1;
	if (cmp1 || in(c1, 0) != CPREV || in(c1, 1) != ZERO || in(c1, 2) != ZERO || in(c1, 3) != TEXC) return false;
	if (step <= 0) {
		s_mdLo = 0, s_mdHi = 1;  // nothing changes
		return true;
	}
	if (in(c0, 0) == C1 && in(c0, 1) == TEXC && sub1) {  // fading: 0 < v < threshold
		s_mdLo = 0, s_mdHi = std::max(1, std::min(thr, 256));
		return true;
	}
	if (in(c0, 0) == TEXC && in(c0, 1) == C1 && !sub1) {  // growing: threshold < v < 255
		s_mdLo = std::max(0, std::min(thr, 255)), s_mdHi = 255;
		return true;
	}
	return false;
}
static bool mdUnbNote(const DrawRec* d, const uint8_t* data, size_t vbytes) {
	if (s_mdUnbN >= 8 || !data) return false;
	uint32_t bp[256];
	memcpy(bp, rs.bp, sizeof bp);
	bp[BP_DRAWDONE] = bp[BP_PE_TOKEN] = bp[BP_PE_TOKEN_INT] = 0;
	uint64_t h = hashBytes(bp, sizeof bp, 0x6d64u);
	h = hashBytes(rs.kreg, sizeof rs.kreg, h);
	h = hashBytes(rs.xfReg, sizeof rs.xfReg, h);
	const uint32_t ia = rs.xfReg[XFR_MATIDX_A], ib = rs.xfReg[XFR_MATIDX_B];
	if (d->fmt & VF_MTX) {
		h = hashBytes(&rs.xfMem[0], 0x100 * 4, h);
		h = hashBytes(&rs.xfMem[kXfNrm], 0x60 * 4, h);
	} else {
		const uint32_t pos = ia & 63;
		h = hashBytes(&rs.xfMem[pos * 4], 12 * 4, h);
		h = hashBytes(&rs.xfMem[kXfNrm + pos * 3], 9 * 4, h);
		for (uint32_t t = 0; t < 8; t++) {
			const uint32_t tm = t < 4 ? (ia >> (6 + 6 * t)) & 63 : (ib >> (6 * (t - 4))) & 63;
			h = hashBytes(&rs.xfMem[tm * 4], 12 * 4, h);
		}
	}
	if (rs.xfReg[XFR_DUALTEX] & 1)
		for (uint32_t t = 0; t < 8; t++) h = hashBytes(&rs.xfMem[0x500 + (rs.xfReg[XFR_POSTTEX + t] & 63) * 4], 12 * 4, h);
	bool lit = false;  // lights: when a channel is lit
	for (uint32_t ch = 0; ch < 4; ch++) lit |= (rs.xfReg[XFR_COLOR0CTRL + ch] >> 1) & 1;
	if (lit) h = hashBytes(&rs.xfMem[0x600], 0x80 * 4, h);
	const uint32_t head[6] = {d->cls, d->fmt, d->stride, d->count, d->nidx, uint32_t(d->native) | uint32_t(d->pnMax) << 8};
	h = hashBytes(head, sizeof head, h);
	h = hashBytes(&d->L, sizeof d->L, h);
	h = hashBytes(d->texMtx, sizeof d->texMtx, h);
	if (d->nspans) {
		const uintptr_t at[3] = {uintptr_t(d->arena), uintptr_t(d->bmin), uintptr_t(arenaGeneration())};
		h = hashBytes(at, sizeof at, h);
		h = hashBytes(data, size_t(d->nspans) * sizeof(IdxSpan), h);
	} else {
		h = hashBytes(data, vbytes + size_t(d->nidx) * 2, h);
	}
	uint32_t used = 0;
	const uint32_t gen = rs.bp[BP_GENMODE], n = ((gen >> 10) & 15) + 1, nInd = (gen >> 16) & 7;
	for (uint32_t st = 0; st < n; st++) {
		const uint32_t o = (rs.bp[BP_TREF + (st >> 1)] >> ((st & 1) * 12)) & 0x3FF;
		if ((o >> 6) & 1) used |= 1u << (o & 7);
	}
	for (uint32_t st = 0; st < nInd && st < 4; st++) used |= 1u << ((rs.bp[BP_RAS1_IREF] >> (6 * st)) & 7);
	for (int m = 0; m < 8; m++) {
		if (!(used & (1u << m))) continue;
		const uint8_t* ptr = rs.texImage[m];
		if (!ptr) continue;
		if (const EfbCopy* c = findEfbCopy(ptr)) {  // a copy: which one
			const uintptr_t at[2] = {uintptr_t(ptr), uintptr_t(c->clock)};
			h = hashBytes(at, sizeof at, h);
			continue;
		}
		const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, m)];
		const uint32_t fmt = (img0 >> 20) & 15;
		if (fmt >= 8 && fmt <= 10) return false;  // (a palette: not followed here)
		if (s_mdUnbTexN >= 8) return false;
		s_mdUnbTex[s_mdUnbTexN].ptr = ptr;
		s_mdUnbTex[s_mdUnbTexN++].bytes = texLevelBytes(fmt, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1);
		h = hashBytes(&ptr, sizeof ptr, h);
	}
	s_mdUnbH[s_mdUnbN++] = h;
	return true;
}
static bool mdZeroWriter() {
	const uint32_t n = ((rs.bp[BP_GENMODE] >> 10) & 15) + 1;
	for (uint32_t st = 0; st < n; st++) {
		const uint32_t ce = rs.bp[BP_TEV_COLOR_ENV + 2 * st] & 0xFFFFFF;
		if ((ce & 0xFFFF) != 0xFFFF || ((ce >> 16) & 3) == 3) return false;  // a, b, c, d zero; no compare
		if (((ce >> 16) & 3) != 0) return false;  // no bias
	}
	const uint32_t cm = rs.bp[BP_CMODE0];
	if (cm & 2) return false;                                      // logic op
	if ((cm & 1) && (((cm >> 5) & 7) != 0 || (cm & 0x800))) return false;  // blended: dst factor zero, adding
	return true;
}
static void mdDraw(const DrawRec* d, const uint8_t* data, size_t vbytes) {
	if (!s_mdOk) return;
	// The EFB copy it samples, if any (one: the map's own last copy, drawn back)
	const uint8_t* copy = nullptr;
	int ncopy = 0;
	for (int m = 0; m < 8; m++)
		if (rs.texImage[m] && findEfbCopy(rs.texImage[m])) copy = rs.texImage[m], ncopy++;
	const uint32_t cm = rs.bp[BP_CMODE0];
	// replacing: no blending (or one times source plus zero), no logic op
	const bool replace = !(cm & 2) && (!(cm & 1) || (((cm >> 8) & 7) == 1 && ((cm >> 5) & 7) == 0 && !(cm & 0x800)));
	if (!s_mdBack && ncopy == 1 && replace && !d->nspans && !d->arena && !(d->fmt & VF_MTX) && d->count == 4) {
		// the copy drawn back: from here on only later draws change the map
		s_mdBack = true;
		s_mdBackTex = copy;
		s_mdN = 0;
		if (!mdBackMode()) s_mdOk = false;
		return;
	}
	s_mdRect[0] = s_mdRect[1] = INFINITY;
	s_mdRect[2] = s_mdRect[3] = -INFINITY;
	float P[6];
	memcpy(P, &rs.xfReg[XFR_PROJ], sizeof P);
	const bool ortho = rs.xfReg[XFR_PROJ + 6] & 1;
	const float sx = xff(XFR_VIEWPORT), sy = xff(XFR_VIEWPORT + 1), ox = xff(XFR_VIEWPORT + 3) - 342.f,
	            oy = xff(XFR_VIEWPORT + 4) - 342.f;
	// a point through matrix m into s_mdRect; false: not bounded (behind the eye, not finite)
	auto point = [&](const float* m, const float* p) {
		const float vx = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
		const float vy = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
		const float vz = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11];
		float X, Y, W;
		if (ortho) X = P[0] * vx + P[1], Y = P[2] * vy + P[3], W = 1.f;
		else X = P[0] * vx + P[1] * vz, Y = P[2] * vy + P[3] * vz, W = -vz;
		if (!(W > 1e-6f)) return false;
		const float x = ox + sx * (X / W), y = oy + sy * (Y / W);
		if (!(x > -1e6f && x < 1e6f && y > -1e6f && y < 1e6f)) return false;
		s_mdRect[0] = std::min(s_mdRect[0], x), s_mdRect[1] = std::min(s_mdRect[1], y);
		s_mdRect[2] = std::max(s_mdRect[2], x), s_mdRect[3] = std::max(s_mdRect[3], y);
		return true;
	};
	// A draw that writes only zero (its colour stages all zero, blended over nothing of the map: a
	// destination factor of zero) where its alpha test lets it: TPollutionCounterLayer::
	// cleanProhibitArea, a quad over all of Delfino Plaza's map every frame, clearing the goop where
	// a fixed mask forbids it. Drawn as in the frame before, it clears texels it cleared then, which
	// stay clear unless this pass's earlier draws (bounded) changed them: it changes nothing more.
	if (s_mdBack && data && !d->nspans && !d->arena && !(d->fmt & VF_MTX) && mdZeroWriter()) {
		if (!mdUnbNote(d, data, vbytes)) s_mdOk = false;
		return;
	}
	if (d->nspans || d->arena || (d->fmt & VF_MTX) || !data) {
		if (!s_mdBack) {
			s_mdOk = false;
			return;
		}
		// A skinned resident mesh (Delfino Plaza's goop Piranha Plant, stamping the goop it sits in):
		// bounded by its boxes (skinGeoFor, as tiny_skinned measures it), one per matrix around the
		// vertices it moves, each box's corners through that matrix as it is now.
		const SkinGeo* sg = d->arena && (d->fmt & VF_MTX) && r_nidx ? skinGeoFor() : nullptr;
		if (sg && !sg->boxes.empty()) {
			for (const SkinBox& b : sg->boxes) {
				const float* m = xfMtx(uint32_t(b.pm) * 4);
				for (int c = 0; c < 8; c++) {
					const float p[3] = {c & 1 ? b.hi[0] : b.lo[0], c & 2 ? b.hi[1] : b.lo[1], c & 4 ? b.hi[2] : b.lo[2]};
					if (!point(m, p)) {
						s_mdOk = false;
						return;
					}
				}
			}
		} else {
			if (!mdUnbNote(d, data, vbytes)) s_mdOk = false;
			return;
		}
	} else {
		const float* m = xfMtx((rs.xfReg[XFR_MATIDX_A] & 63) * 4);
		for (uint32_t i = 0; i < d->count; i++) {
			float p[3];
			memcpy(p, data + size_t(i) * d->stride, 12);
			if (!point(m, p)) {
				s_mdOk = false;
				return;
			}
		}
	}
	if (!s_mdBack || !d->count) return;
	// a rectangle a stamp; past 16, the rest grow the last one
	if (s_mdN < 16) {
		memcpy(s_mdRects[s_mdN++], s_mdRect, sizeof s_mdRect);
	} else {
		float* q = s_mdRects[15];
		q[0] = std::min(q[0], s_mdRect[0]), q[1] = std::min(q[1], s_mdRect[1]);
		q[2] = std::max(q[2], s_mdRect[2]), q[3] = std::max(q[3], s_mdRect[3]);
	}
}
// At the map's copy: its changed rectangle for the readback (pica_efb_readback_rect), in GX pixels
// with two pixels' margin (rasterising and filtering at the stamps' edges).
// readback_rect_ab (profile runs): the rectangle on and off every 300 frames, an [ab] line at each switch.
extern "C" int g_rectAb = 0;
static void mdForCopy(const void* dest) {
	if (g_rectAb) {
		static int s_on = -1;
		const int on = !((s_rFrames / 300) & 1);
		if (on != s_on) s_on = on, fprintf(stderr, "[ab] frame %u readback_rect %s\n", s_rFrames, on ? "on" : "off");
		if (!on) {
			pica_efb_readback_rect(0, nullptr, 0, 0, 0);
			return;
		}
	}
	if (!s_mapOn || !s_mdOk || !s_mdBack || s_mdBackTex != dest) {
		pica_efb_readback_rect(0, nullptr, 0, 0, 0);
		return;
	}
	// the draws not bounded: as in this map's pass the frame before
	MdPrev* pv = nullptr;
	for (auto& e : s_mdPrev)
		if (e.dest == dest) pv = &e;
	if (!pv) {
		pv = &s_mdPrev[0];
		for (auto& e : s_mdPrev)
			if (e.frame < pv->frame) pv = &e;
		*pv = MdPrev{dest, 0, 0, -1, {}};
	}
	bool same = pv->frame + 1 == s_rFrames && pv->n == s_mdUnbN;
	for (int i = 0; i < s_mdUnbN && same; i++) same = pv->h[i] == s_mdUnbH[i];
	for (int i = 0; i < s_mdUnbTexN && same; i++) same = unwrittenSince(s_mdUnbTex[i].ptr, s_mdUnbTex[i].bytes, pv->clock);
	pv->frame = s_rFrames, pv->clock = writeClock(), pv->n = s_mdUnbN;
	memcpy(pv->h, s_mdUnbH, sizeof s_mdUnbH);
	if (s_mdUnbN && !same) {
		pica_efb_readback_rect(0, nullptr, 0, 0, 0);
		return;
	}
	float r[16][4];
	for (int i = 0; i < s_mdN; i++)
		r[i][0] = s_mdRects[i][0] - 2.f, r[i][1] = s_mdRects[i][1] - 2.f, r[i][2] = s_mdRects[i][2] + 2.f,
		r[i][3] = s_mdRects[i][3] + 2.f;
	pica_efb_readback_rect(1, &r[0][0], s_mdN, s_mdLo, s_mdHi);
}
// After a map pass's draw: what it drew with, into the pass's hash.
static void mpNoteDraw(const DrawRec* d, const uint8_t* data, size_t vbytes) {
	if (s_mpBad) return;
	if (d->cut) {  // (profile runs)
		s_mpBad = true;
		return;
	}
	uint32_t bp[256];
	memcpy(bp, rs.bp, sizeof bp);
	bp[BP_DRAWDONE] = bp[BP_PE_TOKEN] = bp[BP_PE_TOKEN_INT] = 0;  // frame markers, not drawing state
	uint64_t h = hashBytes(bp, sizeof bp, s_mpHash);
	h = hashBytes(rs.kreg, sizeof rs.kreg, h);
	h = hashBytes(rs.xfReg, sizeof rs.xfReg, h);
	// The matrices it reads only: the scene's draws rewrite the other slots every frame.
	const uint32_t ia = rs.xfReg[XFR_MATIDX_A], ib = rs.xfReg[XFR_MATIDX_B];
	if (d->fmt & VF_MTX) {  // per-vertex indices: any of them
		h = hashBytes(&rs.xfMem[0], 0x100 * 4, h);
		h = hashBytes(&rs.xfMem[kXfNrm], 0x60 * 4, h);
	} else {
		const uint32_t pos = ia & 63;
		h = hashBytes(&rs.xfMem[pos * 4], 12 * 4, h);
		h = hashBytes(&rs.xfMem[kXfNrm + pos * 3], 9 * 4, h);
		for (uint32_t t = 0; t < 8; t++) {
			const uint32_t tm = t < 4 ? (ia >> (6 + 6 * t)) & 63 : (ib >> (6 * (t - 4))) & 63;
			h = hashBytes(&rs.xfMem[tm * 4], 12 * 4, h);
		}
	}
	if (rs.xfReg[XFR_DUALTEX] & 1)
		for (uint32_t t = 0; t < 8; t++) h = hashBytes(&rs.xfMem[0x500 + (rs.xfReg[XFR_POSTTEX + t] & 63) * 4], 12 * 4, h);
	bool lit = false;  // lights: when a channel is lit
	for (uint32_t ch = 0; ch < 4; ch++) lit |= (rs.xfReg[XFR_COLOR0CTRL + ch] >> 1) & 1;
	if (lit) h = hashBytes(&rs.xfMem[0x600], 0x80 * 4, h);
	const uint32_t head[6] = {d->cls, d->fmt, d->stride, d->count, d->nidx, uint32_t(d->native) | uint32_t(d->pnMax) << 8};
	h = hashBytes(head, sizeof head, h);
	h = hashBytes(&d->L, sizeof d->L, h);
	h = hashBytes(d->texMtx, sizeof d->texMtx, h);
	if (d->nspans) {
		// Resident vertices: a stored run's page and indices are written once and kept until the pages
		// are emptied (arenaFrameEnd, with the render thread idle), which counts a generation.
		const uintptr_t at[3] = {uintptr_t(d->arena), uintptr_t(d->bmin), uintptr_t(arenaGeneration())};
		h = hashBytes(at, sizeof at, h);
		h = hashBytes(data, size_t(d->nspans) * sizeof(IdxSpan), h);
	} else {
		h = hashBytes(data, vbytes + size_t(d->nidx) * 2, h);
	}
	// The maps its TEV stages and indirect stages read.
	uint32_t used = 0;
	const uint32_t gen = rs.bp[BP_GENMODE], n = ((gen >> 10) & 15) + 1, nInd = (gen >> 16) & 7;
	for (uint32_t s = 0; s < n; s++) {
		const uint32_t o = (rs.bp[BP_TREF + (s >> 1)] >> ((s & 1) * 12)) & 0x3FF;
		if ((o >> 6) & 1) used |= 1u << (o & 7);
	}
	for (uint32_t s = 0; s < nInd && s < 4; s++) used |= 1u << ((rs.bp[BP_RAS1_IREF] >> (6 * s)) & 7);
	for (int m = 0; m < 8; m++) {
		if (!(used & (1u << m))) continue;
		const uint8_t* ptr = rs.texImage[m];
		if (!ptr) continue;
		if (const EfbCopy* c = findEfbCopy(ptr)) {
			mpNoteTex(ptr, 0, c->clock);
			continue;
		}
		const uint32_t img0 = rs.bp[bpTexReg(BP_TX_IMAGE0, m)];
		const uint32_t fmt = (img0 >> 20) & 15;
		mpNoteTex(ptr, texLevelBytes(fmt, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1), 0);
		if (fmt >= 8 && fmt <= 10) {  // its palette, in TMEM
			const uint32_t tlutReg = rs.bp[bpTexReg(BP_TX_TLUT, m)], at = (tlutReg & 0x3FF) << 9;
			uint32_t bytes = fmt == 8 ? 32 : fmt == 9 ? 512 : 0x8000;
			if (at + bytes > TMEM_TLUT_SIZE) bytes = at < TMEM_TLUT_SIZE ? TMEM_TLUT_SIZE - at : 0;  // (as textureForMap)
			h = hashBytes(rs.tlutMem + at, bytes, h);
		}
	}
	s_mpHash = h;
}
// At a map's copy (exact, its copy texture c kept): true when it may be left out (see above).
static bool mapSame(const void* dest, const EfbCopy* c, uint32_t ctrl, float rowScale) {
	const bool can = s_mapSameOn && s_mapOn && !s_mpBad && c && trustWriteStamps();
	MapSame* m = nullptr;
	for (uint32_t i = 0; i < s_mapSameN && !m; i++)
		if (s_mapSameAt[i].dest == dest) m = &s_mapSameAt[i];
	if (!m) {
		if (!can) return false;
		if (s_mapSameN < kMapCopies) {
			m = &s_mapSameAt[s_mapSameN++];
		} else {  // the one copied longest ago gives way
			m = &s_mapSameAt[0];
			for (uint32_t i = 1; i < s_mapSameN; i++)
				if (s_mapSameAt[i].frame < m->frame) m = &s_mapSameAt[i];
		}
		*m = MapSame{dest, 0, 0, 0, 0, nullptr, false};
	}
	uint64_t h = s_mpHash;
	bool ok = can;
	for (uint32_t i = 0; i < s_mpNTex && ok; i++) {
		const MpTex& t = s_mpTex[i];
		if (t.bytes) {
			// Texture memory: unchanged since this map's last copy, and not the map itself read from
			// memory (its readbacks write it unstamped).
			ok = t.ptr != dest && m->frame && unwrittenSince(t.ptr, t.bytes, m->clock);
			h = hashBytes(&t.ptr, sizeof t.ptr, h);
		} else if (t.ptr != dest) {  // another copy: which one of it
			h = hashBytes(&t, sizeof t, h);
		}
	}
	const uint32_t regs[6] = {ctrl, rs.bp[BP_COPY_SRC_TL], rs.bp[BP_COPY_SRC_WH], rs.bp[BP_CLEAR_AR], rs.bp[BP_CLEAR_GB],
	                          rs.bp[BP_CLEAR_Z]};
	h = hashBytes(regs, sizeof regs, h);
	h = hashBytes(&rowScale, sizeof rowScale, h);
	const bool cont = ok && m->tex == c->tex && m->hash == h && m->frame + 1 == s_rFrames;
	if (!cont) {
		m->runFrom = s_rFrames;
		m->fixed = false;
	} else if (!m->fixed) {
		// The readback of a copy after the run's first (the one before it had these inputs and read
		// this copy texture) wrote what the copy before it did.
		uint32_t tag;
		m->fixed = pica_efb_readback_same(dest, &tag) && tag > m->runFrom;
	}
	m->hash = h;
	m->frame = s_rFrames;
	m->tex = c ? c->tex : nullptr;
	if (!m->fixed) m->clock = writeClock();
	if (m->fixed) s_mapSameSkips++;
	return m->fixed;
}

// Profile runs (prof_3ds.cpp, part 4; GX3DS_SetDropDraws): the render thread applies every record
// but draws nothing, so its draw work and the GPU's are gone while the GX thread works as ever.
static std::atomic<bool> s_dropDraws{false};
// A draw's record carries the registers written before it: taken in even where the draw is left out
// (the right eye's bottom screen pass), or the next frame started from other state (the save prompt's
// menu drawn with no blending, #87).
static void renderDrawState(const RecHdr* h) {
	const DrawRec* d = reinterpret_cast<const DrawRec*>(h + 1);
	if (d->stateOff) renderState(reinterpret_cast<const uint8_t*>(h) + d->stateOff);
	mapPassDraw();
	if (memcmp(rs.kreg, d->kreg, sizeof rs.kreg) != 0 || memcmp(rs.texImage, d->texImage, sizeof rs.texImage) != 0 ||
	    rs.copyDest != d->copyDest) {
		memcpy(rs.kreg, d->kreg, sizeof rs.kreg);
		memcpy(rs.texImage, d->texImage, sizeof rs.texImage);
		rs.copyDest = d->copyDest;
		s_rsGen++;
	}
}
// A draw's own vertices (too big for the queue) freed once no eye reads them again.
static inline void drawRecDone(const RecHdr* h) {
	if (s_eye != 0) free(reinterpret_cast<const DrawRec*>(h + 1)->ext);
}
static void renderDraw(const RecHdr* h) {
	RZONE(RZ_DRAW_SETUP);
	const DrawRec* d = reinterpret_cast<const DrawRec*>(h + 1);
	renderDrawState(h);
	const uint8_t* data = d->ext ? d->ext : reinterpret_cast<const uint8_t*>(h) + kDrawHead;
	const size_t vbytes = d->arena ? 0 : (size_t(d->count) * d->stride + 3) & ~size_t(3);
	r_class = PrimClass(d->cls);
	r_fmt = d->fmt;
	r_stride = d->stride;
	r_count = d->count;
	r_nidx = d->nidx;
	r_layout = d->L;
	r_arena = d->arena;
	r_verts = d->arena ? d->arena : data;
	r_amtx = d->amtx != 0;
	r_pnMax = d->pnMax;
	memcpy(r_texMtx, d->texMtx, sizeof r_texMtx);
	r_spans = d->nspans ? reinterpret_cast<const IdxSpan*>(data) : nullptr;
	r_nspans = d->nspans;
	r_bmin = d->bmin;
	r_bbox = d->bbox;
	r_idx = d->nspans ? nullptr : reinterpret_cast<const uint16_t*>(data + vbytes);
	if (!d->cut && !s_dropDraws.load(std::memory_order_relaxed)) drawBatch();  // (part 3 of a profile run: the target object's draws left out)
	PICA_RZONE(RZ_MAP_NOTE);
	if (s_mapOn) mdDraw(d, data, vbytes), mpNoteDraw(d, data, vbytes);
	drawRecDone(h);
}

static void renderCopy(const CopyRec* c);
static void renderPeek(const uint8_t* body);
// A draw starts a map pass, or ends one it is not part of (see s_mapOn).
static void mapPassDraw() {
	if (!s_mapPassesOn) return;
	const uint32_t tl = rs.bp[BP_SCISSOR_TL], br = rs.bp[BP_SCISSOR_BR];
	const int y0 = int(tl & 0x7FF) - 342, x0 = int((tl >> 12) & 0x7FF) - 342;
	const int y1 = int(br & 0x7FF) - 342 + 1, x1 = int((br >> 12) & 0x7FF) - 342 + 1;
	if (s_mapOn) {
		if (x0 != s_mapX0 || y0 != s_mapY0 || x1 != s_mapX1 || y1 != s_mapY1) mapPassEnd(true);
		return;
	}
	if (s_mapCurN >= s_mapPrevN) return;
	const MapCopySeen& p = s_mapPrev[s_mapCurN];
	if (!p.exact || p.x != x0 || p.y != y0 || p.x + p.w != x1 || p.y + p.h != y1) return;
	s_mapOn = true;
	mpBegin();
	mdBegin();
	s_mapX0 = x0, s_mapY0 = y0, s_mapX1 = x1, s_mapY1 = y1;
	s_mapPasses++;
	pica_efb_map_pass(float(x1), float(y1));
}

// Native J3D (sms-pc-port patch 0035, gx_fifo.cpp; docs/native-j3d.md stage 1). GX thread: a
// material's image, the XF words a shape loads, and the native flag of the batches that follow,
// as records in order with everything else. Render thread: applied to its registers as the
// commands they stand for would have been.
void j3dBatchNative(bool native) {
	if (native == s_bNative) return;
	if (batchHasVertices()) flushBatch();
	s_bNative = native;
}
void j3dStateOut() {
	GX_ZONE(GZ_J3D_OUT);
	rcInit();
	if (!stateBytes()) return;
	if (batchHasVertices()) flushBatch();
	emitState();
}
void j3dEmitMaterial(const J3DImage* img) {
	rcInit();
	emitState();
	const uint32_t size = (uint32_t(sizeof(RecHdr)) + 8 + 7) & ~7u;
	uint8_t* p = rcReserve(size);
	RecHdr* h = reinterpret_cast<RecHdr*>(p);
	h->type = RC_J3DMAT;
	h->size = size;
	memcpy(p + sizeof(RecHdr), &img, sizeof img);
	rcCommit(size);
}
void j3dEmitXF(const uint32_t* pairs, uint32_t n) {
	rcInit();
	const uint32_t size = (uint32_t(sizeof(RecHdr)) + 8 + n * 8 + 7) & ~7u;
	uint8_t* p = rcReserve(size);
	RecHdr* h = reinterpret_cast<RecHdr*>(p);
	h->type = RC_J3DXF;
	h->size = size;
	uint32_t* w = reinterpret_cast<uint32_t*>(p + sizeof(RecHdr));
	w[0] = n;
	memcpy(w + 2, pairs, size_t(n) * 8);
	rcCommit(size);
}
static void renderXFWord(uint32_t a, uint32_t v) {
	if (a < XF_MEM_WORDS) {
		rs.xfMem[a] = v;
		xfMemChanged(a, a);
	} else if (a >= XF_REG_BASE && a < XF_REG_BASE + XF_REG_COUNT && rs.xfReg[a - XF_REG_BASE] != v) {
		const uint32_t r = a - XF_REG_BASE;
		rs.xfReg[r] = v;
		s_xrNative[r >> 5] |= 1u << (r & 31);
		s_rsGen++;
	}
}
static void renderJ3DMat(const uint8_t* body) {
	RZONE(RZ_J3D);
	const J3DImage* img;
	memcpy(&img, body, sizeof img);
	s_rsGen++;
	for (const J3DImage::Bp& b : img->bp) {
		if (b.reg < 256) rs.bp[b.reg] = (rs.bp[b.reg] & ~b.mask) | (b.v & b.mask);
		else rs.kreg[b.reg - 256] = b.v;
	}
	for (const J3DImage::Xf& x : img->xf) renderXFWord(x.addr, x.v);
	for (int m = 0; m < 8; m++)
		if ((img->texMask >> m) & 1) rs.texImage[m] = img->texImage[m];
}
void j3dEmitSig(const uint32_t* w, uint32_t n) {
	rcInit();
	const uint32_t size = (uint32_t(sizeof(RecHdr)) + 8 + n * 4 + 7) & ~7u;
	uint8_t* p = rcReserve(size);
	RecHdr* h = reinterpret_cast<RecHdr*>(p);
	h->type = RC_J3DSIG;
	h->size = size;
	uint32_t* d = reinterpret_cast<uint32_t*>(p + sizeof(RecHdr));
	d[0] = n;
	memcpy(d + 2, w, size_t(n) * 4);
	rcCommit(size);
}
// Verify mode: the render side's registers against what the GX thread says they should be (see
// gx_fifo.cpp, natVerifySig); each difference counted (s_j3dSigBad), the first ones logged.
static void renderJ3DSig(const uint8_t* body) {
	RZONE(RZ_J3D);
	const uint32_t* w = reinterpret_cast<const uint32_t*>(body);
	const uint32_t* v = w + 2;
	s_j3dSigs++;
	static uint32_t logged;
	auto bad = [&](const char* what, uint32_t i, uint32_t want, uint32_t got) {
		s_j3dSigBad++;
		if (logged++ < 60)
			fprintf(stderr, "[j3d] verify (native draw check %lu): %s %03lx: render side %08lx, should be %08lx\n",
			        (unsigned long)s_j3dSigs, what, (unsigned long)i, (unsigned long)got, (unsigned long)want);
	};
	uint32_t k = 0;
	for (uint32_t i = 0; i < 256; i++, k++)
		if ((rs.bp[i] & 0xFFFFFF) != (v[k] & 0xFFFFFF)) bad("BP", i, v[k], rs.bp[i]);
	k += 16;  // konst colours and texture images: from the draw's record, as for every draw
	for (uint32_t i = 0; i < XF_REG_COUNT; i++, k++)
		if (rs.xfReg[i] != v[k]) bad("XF register", XF_REG_BASE + i, v[k], rs.xfReg[i]);
	for (uint32_t b = 0; b < XF_MEM_WORDS; b += 64, k++) {
		uint32_t h = 2166136261u;
		for (uint32_t a = b; a < b + 64 && a < XF_MEM_WORDS; a++) h = (h ^ rs.xfMem[a]) * 16777619u;
		if (h != v[k]) {
			bad("XF memory block at", b, v[k], h);
			if (logged <= 60)
				for (uint32_t a = b; a < b + 64 && a < XF_MEM_WORDS; a += 16)
					fprintf(stderr, "[j3d]   render side XF %03lx: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
					        (unsigned long)a, (unsigned long)rs.xfMem[a], (unsigned long)rs.xfMem[a + 1], (unsigned long)rs.xfMem[a + 2],
					        (unsigned long)rs.xfMem[a + 3], (unsigned long)rs.xfMem[a + 4], (unsigned long)rs.xfMem[a + 5],
					        (unsigned long)rs.xfMem[a + 6], (unsigned long)rs.xfMem[a + 7], (unsigned long)rs.xfMem[a + 8],
					        (unsigned long)rs.xfMem[a + 9], (unsigned long)rs.xfMem[a + 10], (unsigned long)rs.xfMem[a + 11],
					        (unsigned long)rs.xfMem[a + 12], (unsigned long)rs.xfMem[a + 13], (unsigned long)rs.xfMem[a + 14],
					        (unsigned long)rs.xfMem[a + 15]);
		}
	}
}
static void renderJ3DXF(const uint8_t* body) {
	RZONE(RZ_J3D);
	const uint32_t* w = reinterpret_cast<const uint32_t*>(body);
	const uint32_t n = w[0];
	for (uint32_t i = 0; i < n; i++) renderXFWord(w[2 + 2 * i], w[3 + 2 * i]);
}

// Draws every record queued so far.
// Stereoscopic 3D (#87). While the 3D slider is up, a frame's records are drawn twice: once for
// the left eye, then again from the frame's first record, the register file as it was there, for
// the right eye, each eye's perspective projections shifted sideways (uniformPrep). The right eye's
// pass leaves out what only needs doing once: the CPU's depth peeks and copies read back to memory,
// and the bottom screen's HUD. The ring keeps the frame's records until the right eye is done
// (s_tail held at the frame's start), so the GX thread cannot write over them.
static bool s_stereoOn;               // settings.txt stereo
static bool s_frameStart = true;      // the next record starts a frame
static bool s_eyeRewind;              // the left eye's display copy done: the right eye from the start
static bool s_eyeSkipBot;             // the right eye, in a bottom screen pass: its draws left out
// Passes both eyes would draw the same (#210): the draws since the last texture copy, all in
// a scissor narrower than the picture (stereoView: the eye does not shift them) and inside the
// rectangle of the copy that ends them, which clears it (a shadow or goop map's pass). The left
// eye's copy holds them for both: the right eye leaves the draws and the copy out, its clear kept.
static const int kEyeSegs = 64;
static bool s_segShared[kEyeSegs];  // by texture copy of the frame (the left eye's)
static int s_segN;                  // texture copies of this eye so far
static bool s_segFlat, s_segDrawn;  // the left eye: this pass's draws, all unshifted; any
static int s_segX0, s_segY0, s_segX1, s_segY1;  // their scissors' bounds
static bool s_eyeSkipSeg;           // the right eye: this pass's draws left out (shared)
static uint32_t s_eyeSharedDraws, s_eyeSharedPasses;
static inline void segReset() {
	s_segFlat = true, s_segDrawn = false;
	s_segX0 = s_segY0 = 1 << 20, s_segX1 = s_segY1 = -(1 << 20);
}
// The left eye, a draw: the pass it is in stays shared while its draws do not shift.
static inline void segDraw() {
	if (s_onBottom) return;  // (the right eye leaves bottom screen passes out anyway)
	s_segDrawn = true;
	if (!s_segFlat) return;
	if (stereoView(0.f)) {
		s_segFlat = false;
		return;
	}
	const uint32_t tl = rs.bp[BP_SCISSOR_TL], br = rs.bp[BP_SCISSOR_BR];
	s_segY0 = std::min(s_segY0, int(tl & 0x7FF) - 342), s_segX0 = std::min(s_segX0, int((tl >> 12) & 0x7FF) - 342);
	s_segY1 = std::max(s_segY1, int(br & 0x7FF) - 342 + 1), s_segX1 = std::max(s_segX1, int((br >> 12) & 0x7FF) - 342 + 1);
}
// A texture copy, before it is made: the left eye notes whether its pass is shared; the right eye
// says whether to leave the copy out (its pass's draws were) and which pass comes next.
static bool segCopy(bool clear) {
	if (s_eye == 0) {
		bool shared = false;
		if (s_segDrawn && s_segFlat && clear) {
			const uint32_t tl = rs.bp[BP_COPY_SRC_TL], wh = rs.bp[BP_COPY_SRC_WH];
			const int x = int(tl & 0x3FF), y = int((tl >> 10) & 0x3FF);
			const int w = int(wh & 0x3FF) + 1, h = int((wh >> 10) & 0x3FF) + 1;
			shared = s_segX0 >= x && s_segY0 >= y && s_segX1 <= x + w && s_segY1 <= y + h;
		}
		if (s_segN < kEyeSegs) s_segShared[s_segN] = shared;
		s_segN++;
		// The pass after it not shared until its copy says so: the last one is the picture.
		if (s_segN < kEyeSegs) s_segShared[s_segN] = false;
		segReset();
		return false;
	}
	if (s_eye != 1) return false;
	const bool skip = s_eyeSkipSeg;
	s_segN++;
	s_eyeSkipSeg = s_segN < kEyeSegs && s_segShared[s_segN];
	if (skip) s_eyeSharedPasses++;
	return skip;
}
static uint32_t s_eyeStart;           // the frame's first record (ring position)
static State* s_rsEye;                // the register file at the frame's start
static uint32_t s_xrSentEye[XF_REG_COUNT], s_xrNativeEye[3];
static uint32_t s_stereoDropped;      // frames drawn once for their size
static const float kEyeMaxPx = 12.0f;     // the shift at infinity with the slider all the way up
extern "C" void GX3DS_SetStereo(int on) {
	s_stereoOn = on != 0;
	pica_set_stereo(s_stereoOn);
	// The right eye needs the whole frame kept in the ring: Bianco Hills' frames are ~490 KB, so with
	// 1 MB one in five passed half of it and was drawn once (flat frames among 3D ones: jitter).
	if (s_stereoOn && s_ringWant < (2u << 20)) s_ringWant = 2u << 20;
}
// The game's question (Shimmer.cpp): will frames be drawn for both eyes (stereoFrameBegin's test).
extern "C" int SMS3DS_StereoActive(void) {
	return s_stereoOn && pica_stereo_ready() && pica_slider_3d() >= 0.02f;
}
static std::atomic<uint32_t> s_hideFrom{1}, s_hideTo{0};  // frames not shown (a stage's warm-up)
static void stereoFrameBegin(uint32_t t) {
	s_eye = -1;
	if (!s_stereoOn || !pica_stereo_ready()) return;
	// A hidden frame leaves the screen's picture as it was: drawn once, or the left eye's would show
	// (white in one eye, black in the other as a stage's warm-up starts).
	const uint32_t fr = s_rFrames + 1;
	if (fr >= s_hideFrom.load(std::memory_order_acquire) && fr <= s_hideTo.load(std::memory_order_relaxed)) return;
	// A frame drawn over the last one's picture (no clear at its display copy: the save prompt over
	// the stage) is drawn once: the right eye could not start from what the left eye did.
	if (!s_frameCleared) {
		s_stereoUncleared++;
		return;
	}
	const float slider = pica_slider_3d();
	if (slider < 0.02f) return;
	if (!s_rsEye) s_rsEye = static_cast<State*>(malloc(sizeof(State)));
	if (!s_rsEye) return;
	memcpy(s_rsEye, &rs, sizeof(State));
	memcpy(s_xrSentEye, s_xrSent, sizeof s_xrSent);
	memcpy(s_xrNativeEye, s_xrNative, sizeof s_xrNative);
	static uint32_t s_logFrames;
	if (++s_logFrames % 600 == 0)
		fprintf(stderr, "[3ds] stereo: the right eye left out %u passes both eyes draw the same (%u draws)\n",
		        (unsigned)s_eyeSharedPasses, (unsigned)s_eyeSharedDraws), s_eyeSharedPasses = s_eyeSharedDraws = 0;
		fprintf(stderr, "[3ds] stereo: %u screen-copy draws left out, %u frames drawn once (%u too big, %u not cleared) (last 600 3D frames)\n",
		        (unsigned)s_stereoScreenSkips, (unsigned)(s_stereoDropped + s_stereoUncleared), (unsigned)s_stereoDropped,
		        (unsigned)s_stereoUncleared), s_stereoScreenSkips = s_stereoDropped = s_stereoUncleared = 0;
	s_eyeStart = t;
	s_eye = 0;
	s_eyeShift = -kEyeMaxPx * slider;
	s_segN = 0;
	s_segShared[0] = false;
	segReset();
}
static void stereoRewind() {
	memcpy(&rs, s_rsEye, sizeof(State));
	memcpy(s_xrSent, s_xrSentEye, sizeof s_xrSent);
	memcpy(s_xrNative, s_xrNativeEye, sizeof s_xrNative);
	xfMemChanged(0, XF_MEM_WORDS - 1);
	s_rsGen++;
	s_eye = 1;
	s_eyeShift = -s_eyeShift;
	s_eyeSkipBot = false;
	s_onBottom = false;
	s_segN = 0;
	s_eyeSkipSeg = s_segShared[0];
	// The right eye repeats the left's copies in order: its map passes (renderCopy, the frame
	// before's copies) counted from the frame's first again, or none matched and Mario's shadow pass
	// was drawn into the picture's corner.
	s_mapCurN = 0;
}

static uint32_t s_rpos;  // the next record to draw (render side; s_tail lags it during a left eye)
// The stage clear's render-thread part (RC_STAGECLEAR, after stageClear on the GX thread): every
// texture and EFB copy of the stage left behind, and the density and skinned-geometry caches, go
// now instead of at the next stage's first frame or first measured draw, so none of their blocks is
// left between the next stage's (#222). Then the game thread, waiting in GX3DS_StageClear, goes on.
static std::atomic<uint32_t> s_stageClears{0};
static void renderStageClear() {
	SlabMap<uint64_t, DensGeo>().swap(s_densGeo);
	s_densBytes = 0;
	s_densGen = arenaGeneration();
	SlabMap<uint64_t, SkinGeo>().swap(s_skinGeo);
	s_skinGen = arenaGeneration();
	s_stageFrame.store(0, std::memory_order_relaxed);
	stageSweep(s_rFrames + 1, "the stage clear");
	s_stageLate = s_rFrames + kStageLateFrames;  // what the next stage's loading made and left unused, as before
	s_stageLateFrom = s_rFrames + 1;
	s_reduceOn = false, s_reduceNoRoomBase = pica_vram_no_room();
	s_stageClears.fetch_add(1, std::memory_order_release);
}

static void renderDrain() {
	uint32_t t = s_rpos;
	const uint32_t hd = s_head.load();
	while (t != hd) {
		if (s_frameStart) {
			s_frameStart = false;
			stereoFrameBegin(t);
		}
		const RecHdr* h = reinterpret_cast<const RecHdr*>(s_ring + (t & s_ringMask));
		const uint8_t* body = reinterpret_cast<const uint8_t*>(h + 1);
		const bool right = s_eye == 1;
		switch (h->type) {
		case RC_STATE: renderState(body); break;
		case RC_DRAW:
			if (!(right && (s_eyeSkipBot || s_eyeSkipSeg))) {
				if (s_eye == 0) segDraw();
				renderDraw(h);
			} else {
				renderDrawState(h), drawRecDone(h);
				if (!s_eyeSkipBot) s_eyeSharedDraws++;
			}
			break;
		case RC_COPY: renderCopy(reinterpret_cast<const CopyRec*>(body)); break;  // (the HUD's: renderCopy)
		case RC_PEEK: if (!right) renderPeek(body); break;
		case RC_STAGECLEAR: if (!right) renderStageClear(); break;
		case RC_SCREEN:
			// The right eye: only a switch of screens (pica_bottom_pass's 0, 1, 2) changes it; its
			// clips, tile copies (0x40/0x80/0xC0) and marks (3, 4) leave the screen as it was, and
			// as a switch one after the HUD's pass left the top screen's talk bubbles out.
			if (!(body[0] & 0xC0) && body[0] != 3 && body[0] != 4) s_onBottom = body[0] != 0;
			if (right) s_eyeSkipBot = s_onBottom;
			else {
				RZONE(RZ_SCREEN);
				pica_bottom_pass(body[0]);
			}
			break;
		case RC_J3DMAT: renderJ3DMat(body); break;
		case RC_J3DXF: renderJ3DXF(body); break;
		case RC_J3DSIG: renderJ3DSig(body); break;
		default: break;
		}
		if (s_eyeRewind) {
			s_eyeRewind = false;
			stereoRewind();
			t = s_rpos = s_eyeStart;
			continue;
		}
		t += h->size;
		s_rpos = t;
		// A frame too big to keep (a stage's first: its vertices all copied in): drawn once, as
		// the GX thread would otherwise wait for room the kept records hold.
		if (s_eye == 0 && t - s_eyeStart > s_ringCap / 2) {
			for (uint32_t r = s_eyeStart; r != t;) {  // the left eye's draws kept their own vertices
				const RecHdr* k = reinterpret_cast<const RecHdr*>(s_ring + (r & s_ringMask));
				if (k->type == RC_DRAW) free(reinterpret_cast<const DrawRec*>(k + 1)->ext);
				r += k->size;
			}
			s_eye = -1;
			s_eyeShift = 0.0f;
			s_stereoDropped++;
		}
		if (s_eye != 0) s_tail.store(t);  // (a left eye's records kept for the right eye)
		if (s_gSleeping.load()) pica_event_signal(1);
	}
}

static void renderMain(void*) {
	t_render = true;
	for (;;) {
		// Busy time is credited after each pass over the queue, not only when it empties: a render
		// thread that stays behind for seconds credited nothing in one profile window and all of it
		// in the next (0.0 ms, then 112.8).
		uint64_t t0 = svcGetSystemTick();
		PICA_RZONE(RZ_LOOP);
		while (s_head.load() != s_rpos) {
			renderDrain();
			const uint64_t t = svcGetSystemTick();
			s_rBusy += t - t0;
			t0 = t;
		}
		const uint64_t t1 = t0;
		PICA_RZONE(RZ_IDLE);
		SMS3DS_TimelineEvent(3, 0);
		// Alone on its core: poll for a while before sleeping, so the game thread rarely has to
		// wake it (a kernel call per record otherwise).
		if (s_rtCore == 2) {
			const uint64_t until = t1 + uint64_t(0.3 * kTicksPerMs);
			bool more = false;
			for (int i = 0; !more; i++) {
				more = s_head.load() != s_rpos;
				if ((i & 255) == 255 && svcGetSystemTick() > until) break;
			}
			if (more) {
				s_rIdle += svcGetSystemTick() - t1;
				SMS3DS_TimelineEvent(4, 0);
				continue;
			}
		}
		s_rSleeping.store(1);
		if (s_head.load() == s_rpos) pica_event_wait(0);
		s_rSleeping.store(0);
		s_rIdle += svcGetSystemTick() - t1;
		SMS3DS_TimelineEvent(4, 0);
	}
}

// The pixels a counter draw other than one quad passes (TPollutionCounterObj: an object's model
// textured into its goop map by its own coordinates, drawn from above at a pixel a map texel; the
// count tells whether the object is clean, which raises Bianco Hills' ramp to the bridge): its
// triangles rasterised at pixel centres (GX's top-left rule) with the GX thread's matrices, and
// the map texel under each (nearest) tested. Texgens other than a plain matrix one count 0, as
// every such draw did before.
// floorf's result as an int, without the library call (for values well inside int's range).
static inline int floorInt(float f) {
	const int i = int(f);
	return i - (float(i) > f);
}
static bool s_pmNative;  // pixMetricCount's map is a native goop map (#283): its layout
template <class Pass>
static uint32_t pixMetricRaster(const uint8_t* mem, uint32_t w, uint32_t h, uint32_t fmt, int map, int coord, uint64_t memoKey,
                                Pass&& passes) {
	const uint32_t tg = g.xfReg[XFR_TEXGEN + coord];
	const uint32_t tproj = (tg >> 1) & 1, form = (tg >> 2) & 1, type = (tg >> 4) & 7, row = (tg >> 7) & 31;
	if (type != 0 || (g.xfReg[XFR_DUALTEX] & 1) || !(row == 0 || (row >= 5 && row <= 12))) return 0;
	if (row >= 5 && !(s_bfmt & (VF_TEX0 << (row - 5)))) return 0;
	const VtxFmtLayout& L = vtxFmtLayout(s_bfmt);
	const uint8_t* base = s_bArena ? s_bArena : s_vdata.data();
	auto f = [](uint32_t x) {
		float v;
		memcpy(&v, &x, 4);
		return v;
	};
	const float p0 = f(g.xfReg[XFR_PROJ]), p1 = f(g.xfReg[XFR_PROJ + 1]), p2 = f(g.xfReg[XFR_PROJ + 2]),
	            p3 = f(g.xfReg[XFR_PROJ + 3]);
	const bool ortho = g.xfReg[XFR_PROJ + 6] & 1;
	const float vsx = f(g.xfReg[XFR_VIEWPORT]), vsy = f(g.xfReg[XFR_VIEWPORT + 1]);
	const float vcx = f(g.xfReg[XFR_VIEWPORT + 3]) - 342.0f, vcy = f(g.xfReg[XFR_VIEWPORT + 4]) - 342.0f;
	const uint32_t matA = g.xfReg[XFR_MATIDX_A], matB = g.xfReg[XFR_MATIDX_B];
	const uint32_t defTm = coord < 4 ? (matA >> (6 + 6 * coord)) & 63 : (matB >> (6 * (coord - 4))) & 63;
	const uint32_t mode0 = g.bp[bpTexReg(BP_TX_MODE0, map)];
	const uint32_t wrapS = mode0 & 3, wrapT = (mode0 >> 2) & 3;
	struct SV {
		float x, y, iw, u, v;  // screen position, 1/w, texel coordinates over w
	};
	auto vert = [&](uint32_t i) {
		const uint8_t* v = base + size_t(i) * L.stride;
		float p[3];
		memcpy(p, v, 12);
		const uint32_t pm = (s_bfmt & VF_MTX) ? v[L.mtx] : (matA & 63);
		const float* m = reinterpret_cast<const float*>(&g.xfMem[pm * 4]);
		const float vx = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
		const float vy = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
		const float vz = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11];
		float cx, cy, cw;
		if (ortho) cx = p0 * vx + p1, cy = p2 * vy + p3, cw = 1.0f;
		else cx = p0 * vx + p1 * vz, cy = p2 * vy + p3 * vz, cw = -vz;
		SV o;
		o.iw = cw != 0.0f ? 1.0f / cw : 0.0f;
		o.x = vsx * cx * o.iw + vcx;
		o.y = vsy * cy * o.iw + vcy;
		float sv[4] = {0, 0, 1, 1};
		if (row == 0) memcpy(sv, p, 12);
		else memcpy(sv, v + L.tex[row - 5], 8);
		if (form == 0 && row < 5) sv[2] = 1.0f;
		const uint32_t tm = (s_bfmt & VF_MTX) ? v[L.mtx + 1 + coord] : defTm;
		const float* t = reinterpret_cast<const float*>(&g.xfMem[tm * 4]);
		float s0 = t[0] * sv[0] + t[1] * sv[1] + t[2] * sv[2] + t[3] * sv[3];
		float t0 = t[4] * sv[0] + t[5] * sv[1] + t[6] * sv[2] + t[7] * sv[3];
		if (tproj) {
			const float q = t[8] * sv[0] + t[9] * sv[1] + t[10] * sv[2] + t[11] * sv[3];
			if (q != 0.0f) s0 /= q, t0 /= q;
		}
		o.u = s0 * float(w) * o.iw;
		o.v = t0 * float(h) * o.iw;
		return o;
	};
	auto texel = [&](int x, int y) -> int {
		// (sizes are powers of two, as GX textures here are: masks, not the ARM11's software division)
		auto wrap = [](int c, int n, uint32_t mode) {
			const bool pow2 = (n & (n - 1)) == 0;
			if (mode == 1) return pow2 ? c & (n - 1) : ((c % n) + n) % n;
			if (mode == 2) {
				const int p = pow2 ? c & (2 * n - 1) : ((c % (2 * n)) + 2 * n) % (2 * n);
				return p < n ? p : 2 * n - 1 - p;
			}
			return c < 0 ? 0 : c >= n ? n - 1 : c;
		};
		x = wrap(x, int(w), wrapS), y = wrap(y, int(h), wrapT);
		if (fmt == 1 && s_pmNative) {  // a native goop map (#283): the PICA's 8x8 tiles, rows from the bottom
			const uint32_t ry = h - 1 - uint32_t(y), ux = uint32_t(x);
			return mem[((ry >> 3) * (w >> 3) + (ux >> 3)) * 64 + ((ux & 1) | (ry & 1) << 1 | (ux & 2) << 1 | (ry & 2) << 2 |
			                                                     (ux & 4) << 2 | (ry & 4) << 3)];
		}
		if (fmt == 1) {  // I8: 8x4 tiles of 32 bytes
			return mem[(uint32_t(y) / 4 * (w / 8) + uint32_t(x) / 8) * 32 + (y % 4) * 8 + x % 8];
		}
		const uint8_t b = mem[(uint32_t(y) / 8 * (w / 8) + uint32_t(x) / 8) * 32 + (y % 8) * 4 + (x % 8) / 2];
		return (x & 1) ? b & 15 : b >> 4;  // I4: 8x8 tiles
	};
	uint32_t count = 0;
	auto tri = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
		SV a = vert(i0), b = vert(i1), c = vert(i2);
		float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
		if (area == 0.0f || !(a.iw > 0.0f && b.iw > 0.0f && c.iw > 0.0f)) return;
		if (area < 0.0f) std::swap(b, c), area = -area;
		const float ia = 1.0f / area;
		int x0 = int(floorf(std::min({a.x, b.x, c.x}))), x1 = int(ceilf(std::max({a.x, b.x, c.x})));
		int y0 = int(floorf(std::min({a.y, b.y, c.y}))), y1 = int(ceilf(std::max({a.y, b.y, c.y})));
		x0 = std::max(x0, 0), y0 = std::max(y0, 0), x1 = std::min(x1, 1023), y1 = std::min(y1, 1023);
		// Edge (p, q) of a triangle wound this way: a pixel centre on it counts on a top or left edge.
		auto topLeft = [](const SV& p, const SV& q) { return (p.y == q.y && q.x < p.x) || q.y > p.y; };
		const bool tl0 = topLeft(b, c), tl1 = topLeft(c, a), tl2 = topLeft(a, b);
		for (int y = y0; y < y1; y++) {
			const float py = float(y) + 0.5f;
			for (int x = x0; x < x1; x++) {
				const float px = float(x) + 0.5f;
				const float e0 = (c.x - b.x) * (py - b.y) - (c.y - b.y) * (px - b.x);
				const float e1 = (a.x - c.x) * (py - c.y) - (a.y - c.y) * (px - c.x);
				const float e2 = (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x);
				if (e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) continue;
				if ((e0 == 0.0f && !tl0) || (e1 == 0.0f && !tl1) || (e2 == 0.0f && !tl2)) continue;
				const float l0 = e0 * ia, l1 = e1 * ia, l2 = e2 * ia;
				const float iw = l0 * a.iw + l1 * b.iw + l2 * c.iw;
				const float u = (l0 * a.u + l1 * b.u + l2 * c.u) / iw, v = (l0 * a.v + l1 * b.v + l2 * c.v) / iw;
				if (passes(texel(floorInt(u), floorInt(v)))) count++;
			}
		}
	};
	auto each = [&](auto&& f) {
		if (s_bArena) {
			for (const IdxSpan& sp : s_bSpans)
				for (uint32_t k = 0; k + 2 < sp.n; k += 3) f(sp.idx[k], sp.idx[k + 1], sp.idx[k + 2]);
		} else {
			for (size_t k = 0; k + 2 < s_idx.size(); k += 3) f(s_idx[k], s_idx[k + 1], s_idx[k + 2]);
		}
	};
	// The count stays as it was while the map's memory, the stage and the draw's setup (memoKey) and
	// its vertices where they land on screen with their texel coordinates all do: the counters draw
	// the same meshes from the same place every frame.
	struct RasterMemo {
		const uint8_t* mem;
		uint64_t key;
		uint32_t count;
	};
	static RasterMemo s_rm[8];
	static uint32_t s_rmNext;
	memoKey ^= uint64_t(mode0 & 0xF) << 24 ^ (uint64_t(w) << 12 | h) ^ uint64_t(fmt) << 40;
	auto mixf = [&](const SV& o) {
		uint32_t b[5];
		memcpy(b, &o, sizeof b);
		for (uint32_t x : b) memoKey = (memoKey ^ x) * 1099511628211ull;
	};
	each([&](uint32_t a, uint32_t b, uint32_t c) {
		mixf(vert(a));
		mixf(vert(b));
		mixf(vert(c));
	});
	for (const RasterMemo& e : s_rm)
		if (e.mem == mem && e.key == memoKey) {
			s_pmRasterReused++;
			return e.count;
		}
	each(tri);
	s_rm[s_rmNext++ & 7] = {mem, memoKey, count};
	return count;
}

// Pixel metrics. The goop counters (TPollutionCounterLayer::drawPollutionLayer) draw each goop map
// over its own size with an alpha test and read how many pixels passed; the game takes 4 off per
// polygon it drew, so a read is the pixels passed plus 4 a triangle (as on the GameCube, and in
// sms-pc-port's occlusion queries). The PICA has no counter: a draw of one quad textured with a
// one-byte map (I4, I8) is counted on the GX thread from the map's memory, through a table of
// which texel values pass (the TEV as GX computes it, then the alpha test). Its memory is the
// readback of the map's last copy, two frames behind. Other draws count their triangles only.
// With 0 the counters went to -8, each, which the event scripts take as a clean level at once
// (Sirena Beach's scrubbing episode ended as its timer started) and the unsigned checks as never
// clean (Noki Bay's goop-sealed rock).
static void pixMetricCount() {
	// (a resident batch's indices are in its spans: counted as 0 triangles, a counter the game then
	// took 4 a polygon off went below 0, read as never clean)
	const uint32_t tris = uint32_t((s_idx.size() + s_bSpanIdx) / 3);
	s_pmTris += tris;
	if (s_bclass != PRIM_TRIS || !tris) return;
	const bool quad = !s_bArena && s_bcount == 4 && tris == 2;
	const uint32_t n = ((g.bp[BP_GENMODE] >> 10) & 15) + 1;
	if (n > 4 || ((g.bp[BP_GENMODE] >> 16) & 7) != 0) return;
	TevSymIn in;
	memset(&in, 0, sizeof in);
	in.numStages = int(n);
	int map = -1, mapCoord = 0;
	for (uint32_t s = 0; s < n; s++) {
		in.ce[s] = g.bp[BP_TEV_COLOR_ENV + 2 * s] & 0xFFFFFF;
		in.ae[s] = g.bp[BP_TEV_COLOR_ENV + 2 * s + 1] & 0xFFFFFF;
		in.order[s] = (g.bp[BP_TREF + (s >> 1)] >> ((s & 1) * 12)) & 0x3FF;
		const uint32_t ks = g.bp[BP_TEV_KSEL + (s >> 1)];
		in.ksel[s] = (s & 1) ? ((ks >> 14) & 0x3FF) : ((ks >> 4) & 0x3FF);
		in.stagePair[s] = -1;
		if ((in.order[s] >> 6) & 1) {
			const int m = int(in.order[s] & 7);
			if (map >= 0 && m != map) return;  // one map only
			map = m;
			mapCoord = int((in.order[s] >> 3) & 7);
			in.stagePair[s] = 0;
		}
	}
	if (map < 0) return;
	const uint32_t img0 = g.bp[bpTexReg(BP_TX_IMAGE0, map)];
	const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 15;
	const uint8_t* mem = g.texImage[map];
	if (!mem || fmt > 1) return;
	// A native goop map (#283): its own buffer, in the PICA's layout (counted whole each time: its
	// readbacks keep no histogram)
	const GoopNative* gnat = fmt == 1 ? goopNativeFor(mem) : nullptr;
	if (gnat && (w != gnat->w || h != gnat->h)) gnat = nullptr;
	if (gnat) mem = gnat->data;
	s_pmNative = gnat != nullptr;
	for (int i = 0; i < 4; i++) in.swap[i] = uint8_t((g.bp[BP_TEV_KSEL + 2 * i] & 15) | (g.bp[BP_TEV_KSEL + 2 * i + 1] & 15) << 4);
	for (int r = 0; r < 4; r++) {
		const uint32_t ra = g.bp[BP_TEV_REG + 2 * r], bg = g.bp[BP_TEV_REG + 2 * r + 1];
		in.reg[r][0] = int16_t(sext11(ra & 0x7FF));
		in.reg[r][1] = int16_t(sext11((bg >> 12) & 0x7FF));
		in.reg[r][2] = int16_t(sext11(bg & 0x7FF));
		in.reg[r][3] = int16_t(sext11((ra >> 12) & 0x7FF));
		const uint32_t ka = g.kreg[2 * r], kb = g.kreg[2 * r + 1];
		in.konst[r][0] = uint8_t(ka & 0xFF);
		in.konst[r][1] = uint8_t((kb >> 12) & 0xFF);
		in.konst[r][2] = uint8_t(kb & 0xFF);
		in.konst[r][3] = uint8_t((ka >> 12) & 0xFF);
	}
	in.nPairs = 1;
	for (int c = 0; c < 2; c++) {
		const uint32_t mat = g.xfReg[XFR_MAT0 + c];
		in.rasConst[c][0] = int16_t(mat >> 24);
		in.rasConst[c][1] = int16_t((mat >> 16) & 0xFF);
		in.rasConst[c][2] = int16_t((mat >> 8) & 0xFF);
		in.rasConst[c][3] = int16_t(mat & 0xFF);
	}
	// The map's texel values (a histogram), then which of those pass the alpha test: worked out once
	// per setup and value (the counters' setups stay the same from frame to frame; 256 TEV
	// evaluations a map every frame doubled Noki Bay's GX thread).
	// (a word at a time: goop maps are mostly clean, and a zero word is four clean texels)
	static uint32_t hist[256];
	memset(hist, 0, sizeof hist);
	// A map's histogram stays as it was while its memory does: most frames, its copy was left out as
	// the same as the last and nothing was read back into it (9.7 ms of Bianco Hills' GX thread a
	// frame on a New 3DS counted them all again).
	struct HistMemo {
		const uint8_t* mem;
		uint32_t gen, stage, shape;
		uint32_t hist[256];
	};
	static HistMemo s_hm[8];
	static uint32_t s_pmBytes[256];
	static uint32_t s_hmNext;
	const uint32_t gen = pica_readback_gen(mem, fmt == 1 ? w * h : w * h / 2), stage = s_pmStage.load(std::memory_order_relaxed);
	const uint32_t shape = w << 16 | h << 4 | fmt;
	HistMemo* hm = nullptr;
	if (quad && !gnat)
		for (HistMemo& e : s_hm)
			if (e.mem == mem && e.shape == shape && e.stage == stage) hm = &e;
	if (hm && hm->gen == gen) {
		memcpy(hist, hm->hist, sizeof hist);
		s_pmHistReused++;
	} else if (quad && !gnat && pica_readback_hist(mem, fmt == 1 ? w * h : w * h / 2, gen, s_pmBytes)) {
		// The readbacks kept its bytes' count as they changed them (pica_readback_hist): an I4
		// map's texels are its bytes' two halves.
		const uint32_t* bh = s_pmBytes;
		if (fmt == 1) {
			memcpy(hist, bh, sizeof hist);
		} else {
			memset(hist, 0, sizeof hist);
			for (int b = 0; b < 256; b++) hist[b >> 4] += bh[b], hist[b & 15] += bh[b];
		}
		if (!hm) {
			hm = &s_hm[s_hmNext++ & 7];
			hm->mem = mem, hm->shape = shape, hm->stage = stage;
		}
		hm->gen = gen;
		memcpy(hm->hist, hist, sizeof hist);
		s_pmHistKept++;
	} else if (quad) {
		const uint32_t bytes = fmt == 1 ? w * h : w * h / 2;
		uint32_t zeroWords = 0, i = 0;
		if ((uintptr_t(mem) & 3) == 0) {
			const uint32_t* wp = reinterpret_cast<const uint32_t*>(mem);
			for (; i + 4 <= bytes; i += 4) {
				const uint32_t x = wp[i >> 2];
				if (!x) {
					zeroWords++;
					continue;
				}
				for (int k = 0; k < 4; k++) {
					const uint8_t b = uint8_t(x >> (8 * k));
					if (fmt == 1) hist[b]++;
					else hist[b >> 4]++, hist[b & 15]++;
				}
			}
		}
		for (; i < bytes; i++) {
			if (fmt == 1) hist[mem[i]]++;
			else hist[mem[i] >> 4]++, hist[mem[i] & 15]++;
		}
		hist[0] += zeroWords * (fmt == 1 ? 4 : 8);
		if (gnat) {
		} else if (!hm) {
			hm = &s_hm[s_hmNext++ & 7];
			hm->mem = mem, hm->shape = shape, hm->stage = stage;
		}
		if (hm) {
			hm->gen = gen;
			memcpy(hm->hist, hist, sizeof hist);
		}
	}
	const uint32_t ac = g.bp[BP_ALPHACOMPARE];
	uint64_t key = 1469598103934665603ull;
	auto mix = [&](uint64_t x) { key = (key ^ x) * 1099511628211ull; };
	mix(n | fmt << 8 | uint64_t(ac & 0xFFFFFF) << 16);
	for (uint32_t st = 0; st < n; st++) {
		mix(uint64_t(in.ce[st]) | uint64_t(in.ae[st]) << 24 | uint64_t(in.order[st] & 0x3FF) << 48);
		mix(in.ksel[st]);
	}
	for (int r = 0; r < 4; r++) {
		mix(uint64_t(uint16_t(in.reg[r][0])) | uint64_t(uint16_t(in.reg[r][1])) << 16 | uint64_t(uint16_t(in.reg[r][2])) << 32 |
		    uint64_t(uint16_t(in.reg[r][3])) << 48);
		mix(uint64_t(in.konst[r][0]) | uint64_t(in.konst[r][1]) << 8 | uint64_t(in.konst[r][2]) << 16 | uint64_t(in.konst[r][3]) << 24 |
		    uint64_t(in.swap[r]) << 32);
	}
	struct PassTable {
		uint64_t key;
		uint32_t used;
		uint8_t pass[256];  // 0: not worked out yet, 1: fails, 2: passes
	};
	static PassTable s_tables[32];
	static uint32_t s_tableClock;
	PassTable* t = nullptr;
	for (PassTable& x : s_tables)
		if (x.key == key && x.used) t = &x;
	if (!t) {  // the least recently used one
		t = &s_tables[0];
		for (PassTable& x : s_tables)
			if (x.used < t->used) t = &x;
		t->key = key;
		memset(t->pass, 0, sizeof t->pass);
	}
	t->used = ++s_tableClock;
	const uint32_t ref0 = ac & 0xFF, ref1 = (ac >> 8) & 0xFF, c0 = (ac >> 16) & 7, c1 = (ac >> 19) & 7, op = (ac >> 22) & 3;
	const int prim[4] = {in.rasConst[0][0], in.rasConst[0][1], in.rasConst[0][2], in.rasConst[0][3]};
	auto passes = [&](int v) {
		if (!t->pass[v]) {
			const int tv = fmt == 0 ? v * 17 : v;
			const int tex[1][4] = {{tv, tv, tv, tv}};
			const uint32_t a = uint32_t(tevSymGxAlpha(in, tex, prim));
			const bool p0 = gxCompare(c0, a, ref0), p1 = gxCompare(c1, a, ref1);
			const bool p = op == 0 ? (p0 && p1) : op == 1 ? (p0 || p1) : op == 2 ? (p0 != p1) : (p0 == p1);
			t->pass[v] = p ? 2 : 1;
		}
		return t->pass[v] == 2;
	};
	uint32_t count = 0;
	if (quad) {
		for (int v = 0; v < (fmt == 0 ? 16 : 256); v++)
			if (hist[v] && passes(v)) count += hist[v];
	} else {
		static uint32_t s_pmNativeSeq;  // (a native map's count is never taken from the memo: its memory has no change number)
		const uint64_t mk = gnat ? key ^ (uint64_t(++s_pmNativeSeq) << 32 | 0x283) : key ^ (uint64_t(gen) << 32 | stage);
		count = pixMetricRaster(mem, w, h, fmt, map, mapCoord, mk, passes);
	}
	s_pmCount += count;
	if (s_verbose) {  // each map's count about every 5 s
		static const uint8_t* s_seen[16];
		static uint32_t s_when[16];
		int i = 0;
		while (i < 16 && s_seen[i] && s_seen[i] != mem) i++;
		if (i < 16 && (!s_seen[i] || s_rFrames - s_when[i] >= 150)) {
			s_seen[i] = mem;
			s_when[i] = s_rFrames;
			fprintf(stderr, "[gx] pixel count of %p (%ux%u %s): %lu passed\n", (const void*)mem, unsigned(w), unsigned(h),
			        fmt ? "I8" : "I4", (unsigned long)count);
		}
	}
}

void flushBatch() {
	if (!s_ready) return;
	GX_ZONE(GZ_DRAW_REC);
	PerfScopeExcl ps(PERF_BATCH);
	if (batchHasVertices()) {
		if (s_pmActive) pixMetricCount();
		rcInit();
		enqueueDraw();
	}
	s_vdata.clear();
	s_idx.clear();
	s_bSpans.clear();
	bBoxReset();
	s_bSpanIdx = 0;
	s_bcount = 0;
	s_bArena = nullptr;
}

void onStateChange() {
	if (batchHasVertices()) flushBatch();
}

PrimClass primClass(uint8_t op) { return op >= 0xB8 ? PRIM_POINTS : op >= 0xA8 ? PRIM_LINES : PRIM_TRIS; }

// A batch holds only cut or only uncut vertices.
static inline void cutCheck() {
	const uint8_t cut = SMS3DS_ProfCutActive ? uint8_t(SMS3DS_ProfCutNow() != 0) : 0;
	if (cut != s_bcut) {
		if (batchHasVertices()) flushBatch();
		s_bcut = cut;
	}
}

uint8_t* primitiveBegin(uint8_t op, uint32_t n, uint32_t fmt, uint32_t stride) {
	GX_ZONE(GZ_PRIM_BEGIN);
	PrimClass cls = primClass(op);
	cutCheck();
	if (batchHasVertices() && (cls != s_bclass || fmt != s_bfmt || s_bArena)) flushBatch();
	s_bclass = cls;
	s_bfmt = fmt;
	s_bstride = stride;
	size_t at = size_t(s_bcount) * stride;
	s_vdata.resize(at + size_t(n) * stride);
	s_decodeT0 = perfTick();  // the front half decodes the vertices until primitiveEnd (0: not timed)
	return s_vdata.data() + at;
}

uint32_t primitiveIndices(uint8_t op, uint32_t n, uint32_t base, uint32_t* w) {
	uint32_t* const w0 = w;
	auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
		w[0] = base + a;
		w[1] = base + b;
		w[2] = base + c;
		w += 3;
	};
	switch (op & 0xF8) {
	case 0x80:
	case 0x88:  // quads
		for (uint32_t i = 0; i + 3 < n; i += 4) {
			tri(i, i + 1, i + 2);
			tri(i, i + 2, i + 3);
		}
		break;
	case 0x90:  // triangles
		for (uint32_t i = 0; i + 2 < n; i += 3) tri(i, i + 1, i + 2);
		break;
	case 0x98:  // strip
		for (uint32_t i = 2; i < n; i++) {
			if (i & 1) tri(i - 1, i - 2, i);
			else tri(i - 2, i - 1, i);
		}
		break;
	case 0xA0:  // fan
		for (uint32_t i = 2; i < n; i++) tri(0, i - 1, i);
		break;
	case 0xA8:  // lines
		for (uint32_t i = 0; i + 1 < n; i += 2) {
			*w++ = base + i;
			*w++ = base + i + 1;
		}
		break;
	case 0xB0:  // line strip
		for (uint32_t i = 1; i < n; i++) {
			*w++ = base + i - 1;
			*w++ = base + i;
		}
		break;
	default:  // points
		for (uint32_t i = 0; i < n; i++) *w++ = base + i;
		break;
	}
	return uint32_t(w - w0);
}

void primitiveEnd(uint8_t op, uint32_t n) {
	GX_ZONE(GZ_PRIM_END);
	if (s_decodeT0) {
		perfAdd(PERF_DECODE, svcGetSystemTick() - s_decodeT0);
		s_decodeT0 = 0;
	}
	if (!s_ready || n == 0) return;
	uint32_t base = s_bcount;
	s_bcount += n;
	GX3DS_GameVerts += n;
	if (SMS3DS_ProfOn) SMS3DS_ProfGxVerts(n);
	s_copyDirectVerts += n;
	s_vdata.resize(size_t(s_bcount) * s_bstride);
	size_t at = s_idx.size();
	s_idx.resize(at + size_t(n) * 3);  // no primitive makes more than 3 indices per vertex
	uint32_t k = primitiveIndices(op, n, base, s_idx.data() + at);
	s_idx.resize(at + k);
}

void appendDecoded(PrimClass cls, uint32_t fmt, uint32_t stride, const uint8_t* verts, uint32_t n, const uint32_t* idx,
                   uint32_t nidx) {
	PerfScopeExcl ps(PERF_APPEND);
	cutCheck();
	if (batchHasVertices() && (cls != s_bclass || fmt != s_bfmt || s_bArena)) flushBatch();
	s_bclass = cls;
	s_bfmt = fmt;
	s_bstride = stride;
	if (!s_ready || n == 0) return;
	s_vdata.resize(size_t(s_bcount) * stride);
	s_vdata.insert(s_vdata.end(), verts, verts + size_t(n) * stride);
	uint32_t base = s_bcount;
	s_bcount += n;
	GX3DS_GameVerts += n;
	if (SMS3DS_ProfOn) SMS3DS_ProfGxVerts(n);
	s_copyRunVerts += n;
	size_t at = s_idx.size();
	s_idx.resize(at + nidx);
	for (uint32_t i = 0; i < nidx; i++) s_idx[at + i] = idx[i] + base;
}

// ---- display-list arena: resident vertices ------------------------------------------------
// Cached display-list runs (gx_fifo.cpp, patch 0015: triangles without per-vertex matrices, the
// map and most scenery) are stored once in linear memory the GPU reads, and batches draw them
// where they are: no per-frame copy into the ring (append was ~25-30 ms a frame in Delfino Plaza)
// and no per-frame cache write-back. One page per vertex stride at a time, at most 65535
// vertices so 16-bit indices reach them all; runs on the same page still merge into one draw. A
// run too large for a shared page gets a page of its own.
// Their indices, already relative to the page, stay on the heap and are copied into the batch.
// When the pages may take no more linear memory, uploads stop and, between two frames (the GPU
// done with everything that drew from them), the pages are emptied and the runs stored again as
// they are drawn: at most once every few seconds, so a scene larger than the budget does not
// thrash. GX3DS_SetArena(0) (D-pad up at launch) keeps copying them into each batch instead.
struct ArenaPage {
	uint8_t* base;
	uint32_t stride, cap, used;
	int iblock = -1;  // its runs' current index block (s_ablocks): a page's runs' indices stay together
};
static std::vector<ArenaPage> s_apages;
static int s_apageFor[256];  // current page of each stride, or -1
static std::vector<uint32_t> s_aidx;
static uint32_t s_agen = 1;
static bool s_arenaOn = true, s_aresetDue, s_apagesInit;
static size_t s_abytes;
static uint32_t s_aresetFrame, s_aresets, s_afull;
static std::atomic<bool> s_newStage(false);  // GX3DS_NewStage: the main thread saw a new stage load
static const uint32_t kArenaPage = 256u << 10;
static const size_t kArenaMax = size_t(8) << 20;
static const uint32_t kArenaReserve = 3u << 20;  // linear memory left for textures and the rest
static const uint32_t kArenaResetGap = 300;      // frames between two resets at most
extern "C" void GX3DS_SetArena(int on) { s_arenaOn = on != 0; }

bool arenaEnabled() { return s_arenaOn; }
uint32_t arenaGeneration() { return s_agen; }

// Each stored run's indices are preceded by kRunInfo words: the matrices its vertices use when they
// carry matrix indices, worked out on its first draw from its CPU copy. [0]: bit 31 once worked out,
// low byte the highest position matrix index; [1], [2]: each coordinate's texture matrix index,
// 0xFF where it varies. The render side checks these instead of the page window's vertices.
// [3]: where its 16-bit indices are stored (arenaIdxAlloc), [4]: how many (with padding).
// [5]: the vertices stored (fewer than the run's when duplicates were merged), [6]: bit 0 when its
// triangles were reordered, [7...]: its vertex reuse (runReuse, kRunStat words).
// [7 + kRunStat]: its block's chunk boxes, [8 + kRunStat]: where in the block its indices start.
// [9 + kRunStat...14 + kRunStat]: the box of its own vertices (floats: min x y z, max x y z), merged
// into its batch's box (s_bBox, chunkCull's test of the whole batch).
static const uint32_t kRunInfo = 15 + kRunStat;

// Duplicate vertices (the same bytes) are stored once and their indices pointed at that one
// (s_mergeDup; circle pad right at launch: off).
extern "C" void GX3DS_SetMergeDuplicates(int on) { s_mergeDup = on != 0; }
// Their triangles reordered for the vertex cache (tipsify, 16 entries: about a third fewer vertices
// shaded in Delfino Plaza), when merged and the GX state draws them the same in any order
// (s_reorder; A held at launch: off).
extern "C" void GX3DS_SetReorder(int on) { s_reorder = on != 0; }
// Their vertices numbered in spatial order first (spatialTipsify); off: tipsify alone (autorun.txt
// triangle_order = tipsify, to compare).
static bool s_spatialOrder = true;
extern "C" void GX3DS_SetSpatialOrder(int on) { s_spatialOrder = on != 0; }
// The current GX state draws a run's triangles the same in any order: depth test and update on with
// an ordering compare (less or greater, with or without equal), and no blending, logic op or
// subtraction. (Exactly equal depths still go to the later triangle: coplanar overlaps in one run.)
static int orderWhy() {  // 0: free, else the first reason it is not (s_reordWhy)
	const uint32_t z = g.bp[BP_ZMODE], c = g.bp[BP_CMODE0];
	const uint32_t fn = (z >> 1) & 7;  // never, less, equal, lequal, greater, nequal, gequal, always
	if ((c & 3) || (c & (1u << 11))) return 1;
	if (!(z & 1)) return 2;
	if (!(z & 0x10)) return 3;
	if (!(fn == 1 || fn == 3 || fn == 4 || fn == 6)) return 4;
	return 0;
}
static bool orderFree() { return orderWhy() == 0; }

// Scratch vectors of the run reordering and reuse counts below, sized by the largest run seen: given
// back at each stage clear (#228). Sand Bird's lists left them at several MB for the rest of the
// session (in use after each clear rose from 66.4 to 71 MB on the console). GX thread only.
struct ScratchEntry {
	void (*release)(void*);
	size_t (*bytes)(void*);
	void* v;
};
static ScratchEntry s_scratch[48];
static int s_scratchN;
template <class V> struct ScratchHook {
	explicit ScratchHook(V& v) {
		if (s_scratchN < int(sizeof s_scratch / sizeof s_scratch[0]))
			s_scratch[s_scratchN++] = ScratchEntry{
			    [](void* p) { V().swap(*static_cast<V*>(p)); },
			    [](void* p) { return static_cast<V*>(p)->capacity() * sizeof(typename V::value_type); }, &v};
	}
};
#define SCRATCH(name, ...) static __VA_ARGS__ name; static ScratchHook<__VA_ARGS__> name##Hook(name)
static size_t scratchRelease() {
	size_t bytes = 0;
	for (int i = 0; i < s_scratchN; i++) {
		bytes += s_scratch[i].bytes(s_scratch[i].v);
		s_scratch[i].release(s_scratch[i].v);
	}
	return bytes;
}

// Distinct vertices by content: canon[v] is the first vertex with v's bytes. Returns their count.
static uint32_t distinctVertices(const uint8_t* verts, uint32_t n, uint32_t stride, std::vector<uint32_t>& canon) {
	SCRATCH(table, std::vector<uint32_t>);
	canon.resize(n);
	uint32_t size = 16;
	while (size < n * 2) size <<= 1;
	table.assign(size, ~0u);
	uint32_t distinct = 0;
	for (uint32_t v = 0; v < n; v++) {
		const uint8_t* p = verts + size_t(v) * stride;
		uint32_t h = 2166136261u;
		for (uint32_t b = 0; b < stride; b++) h = (h ^ p[b]) * 16777619u;
		for (uint32_t at = h & (size - 1);; at = (at + 1) & (size - 1)) {
			if (table[at] == ~0u) {
				table[at] = v;
				canon[v] = v;
				distinct++;
				break;
			}
			if (memcmp(verts + size_t(table[at]) * stride, p, stride) == 0) {
				canon[v] = table[at];
				break;
			}
		}
	}
	return distinct;
}

// Tipsify (Sander, Nehab and Barczak 2007): the triangles reordered for a FIFO vertex cache of k
// entries, each keeping its winding. For the [perf] estimate only (runReuse): reordering changes
// the drawing order, which blended triangles show.
static void tipsify(const uint32_t* idx, uint32_t nidx, uint32_t n, uint32_t k, std::vector<uint32_t>& out);
// Tipsify over a run whose vertices are first numbered in its triangles' spatial order (Morton order of
// their centres in the run's box). Tipsify goes from a triangle to its neighbours; where it runs out of
// them it starts again from the lowest-numbered vertex still in use, anywhere in the run as stored,
// so the chunks off-screen culling tests (chunkCull) spread over the run: renumbered, that vertex is
// the next one in space. Azahar, per frame, against tipsify alone: Delfino Plaza 94.8K indices left out
// (70.4K) and 62.7K vertices shaded by a 16-entry cache after culling (74.1K); Bianco Hills 27.0K
// (25.0K) and 86.7K (87.6K). Cutting the spatial order into groups tipsified apiece culled as well but
// shaded up to 26% more in Bianco Hills (the cache starting over at each group).
static void spatialTipsify(const uint32_t* idx, uint32_t nidx, const uint8_t* pos, uint32_t stride,
                         std::vector<uint32_t>& out) {
	SCRATCH(key, std::vector<std::pair<uint32_t, uint32_t>>);
	SCRATCH(gidx, std::vector<uint32_t>);
	SCRATCH(back, std::vector<uint32_t>);
	SCRATCH(sub, std::vector<uint32_t>);
	const uint32_t nt = nidx / 3;
	float lo[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, hi[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
	auto P = [&](uint32_t v, int k) {
		float q;
		memcpy(&q, pos + size_t(v) * stride + 4 * k, 4);
		return q;
	};
	for (uint32_t i = 0; i < nt * 3; i++)
		for (int k = 0; k < 3; k++) {
			const float q = P(idx[i], k);
			if (q < lo[k]) lo[k] = q;
			if (q > hi[k]) hi[k] = q;
		}
	for (int k = 0; k < 3; k++)
		if (!(lo[k] >= -FLT_MAX && hi[k] <= FLT_MAX)) {  // not finite: the order as it is
			out.assign(idx, idx + nt * 3);
			return;
		}
	auto spread = [](uint32_t x) {  // 10 bits to every third of 30
		x &= 1023;
		x = (x | (x << 16)) & 0x030000FF;
		x = (x | (x << 8)) & 0x0300F00F;
		x = (x | (x << 4)) & 0x030C30C3;
		x = (x | (x << 2)) & 0x09249249;
		return x;
	};
	key.resize(nt);
	for (uint32_t t = 0; t < nt; t++) {
		uint32_t m = 0;
		for (int k = 0; k < 3; k++) {
			const float c = (P(idx[3 * t], k) + P(idx[3 * t + 1], k) + P(idx[3 * t + 2], k)) / 3.f;
			const float span = hi[k] - lo[k];
			const uint32_t q = span > 0 ? uint32_t(std::min(1023.f, (c - lo[k]) / span * 1023.f)) : 0;
			m |= spread(q) << k;
		}
		key[t] = {m, t};
	}
	std::stable_sort(key.begin(), key.end());
	out.clear();
	{
		gidx.clear();
		back.clear();
		SCRATCH(num, std::vector<uint32_t>);
		uint32_t nv = 0;
		for (uint32_t i = 0; i < nt * 3; i++) nv = std::max(nv, idx[i] + 1);
		num.assign(nv, ~0u);
		for (uint32_t i = 0; i < nt; i++)
			for (int j = 0; j < 3; j++) {
				const uint32_t v = idx[3 * key[i].second + j];
				if (num[v] == ~0u) {
					num[v] = uint32_t(back.size());
					back.push_back(v);
				}
				gidx.push_back(num[v]);
			}
		tipsify(gidx.data(), uint32_t(gidx.size()), uint32_t(back.size()), 16, sub);
		if (sub.size() != gidx.size()) sub = gidx;
		for (uint32_t l : sub) out.push_back(back[l]);
	}
}
static void tipsify(const uint32_t* idx, uint32_t nidx, uint32_t n, uint32_t k, std::vector<uint32_t>& out) {
	SCRATCH(start, std::vector<uint32_t>);
	SCRATCH(adj, std::vector<uint32_t>);
	SCRATCH(live, std::vector<uint32_t>);
	SCRATCH(ctime, std::vector<uint32_t>);
	SCRATCH(dead, std::vector<uint32_t>);
	SCRATCH(done, std::vector<uint8_t>);
	const uint32_t nt = nidx / 3;
	start.assign(n + 1, 0);
	for (uint32_t i = 0; i < nt * 3; i++) start[idx[i] + 1]++;
	for (uint32_t v = 0; v < n; v++) start[v + 1] += start[v];
	live.assign(n, 0);
	for (uint32_t v = 0; v < n; v++) live[v] = start[v + 1] - start[v];
	adj.resize(nt * 3);
	{
		SCRATCH(fill, std::vector<uint32_t>);
		fill.assign(start.begin(), start.end() - 1);
		for (uint32_t t = 0; t < nt; t++)
			for (int j = 0; j < 3; j++) adj[fill[idx[t * 3 + j]]++] = t;
	}
	ctime.assign(n, 0);
	done.assign(nt, 0);
	dead.clear();
	out.clear();
	uint32_t s = k + 1, cursor = 0;
	SCRATCH(cand, std::vector<uint32_t>);
	int64_t f = 0;
	while (f >= 0 && live[uint32_t(f)] == 0) f = ++cursor < n ? int64_t(cursor) : -1;
	while (f >= 0) {
		cand.clear();
		for (uint32_t a = start[uint32_t(f)]; a < start[uint32_t(f) + 1]; a++) {
			const uint32_t t = adj[a];
			if (done[t]) continue;
			done[t] = 1;
			for (int j = 0; j < 3; j++) {
				const uint32_t v = idx[t * 3 + j];
				out.push_back(v);
				dead.push_back(v);
				cand.push_back(v);
				live[v]--;
				if (s - ctime[v] > k) ctime[v] = s++;
			}
		}
		int64_t best = -1, bp = -1;
		for (uint32_t v : cand) {
			if (!live[v]) continue;
			int64_t pr = 0;
			if (int64_t(s - ctime[v]) + 2 * int64_t(live[v]) <= int64_t(k)) pr = s - ctime[v];
			if (pr > bp) bp = pr, best = v;
		}
		if (best < 0) {
			while (!dead.empty() && best < 0) {
				const uint32_t d = dead.back();
				dead.pop_back();
				if (live[d]) best = d;
			}
			while (best < 0 && cursor < n) {
				if (live[cursor]) best = cursor;
				else cursor++;
			}
		}
		f = best;
	}
}

// A run's vertex reuse, worked out when it is stored: its triangles, those that continue the one
// before as a strip does (a native strip would draw them with one index each), its distinct
// vertices (the same bytes: the same vertex), and the vertices a FIFO post-transform cache of 8,
// 16 and 32 entries would shade, for the indices as stored and with duplicates merged (the GPU
// shades a vertex again whenever its index has left the cache, and duplicates never hit it).
static void runReuse(const uint8_t* verts, uint32_t n, uint32_t stride, const uint32_t* idx, uint32_t nidx,
                     uint32_t* st) {
	SCRATCH(canon, std::vector<uint32_t>);
	SCRATCH(ins, std::vector<uint32_t>);
	SCRATCH(merged, std::vector<uint32_t>);
	SCRATCH(order, std::vector<uint32_t>);
	const uint32_t distinct = distinctVertices(verts, n, stride, canon);
	static const uint32_t kSizes[3] = {8, 16, 32};
	ins.resize(n);
	for (int merged = 0; merged < 2; merged++)
		for (int k = 0; k < 3; k++) {
			std::fill(ins.begin(), ins.end(), ~0u);
			uint32_t shaded = 0;  // misses; ins[v]: the miss count when v went in
			for (uint32_t i = 0; i < nidx; i++) {
				const uint32_t v = merged ? canon[idx[i]] : idx[i];
				if (ins[v] == ~0u || shaded - ins[v] >= kSizes[k]) ins[v] = shaded++;
			}
			st[RS_C8 + merged * 3 + k] = shaded;
		}
	uint32_t strip = 0;
	for (uint32_t t = 3; t + 2 < nidx; t += 3) {
		const uint32_t* a = idx + t - 3;
		const uint32_t* b = idx + t;
		uint32_t m1 = std::max(a[0], std::max(a[1], a[2]));
		uint32_t m2 = a[0] + a[1] + a[2] - m1 - std::min(a[0], std::min(a[1], a[2]));
		int has = 0;
		uint32_t third = 0;
		for (int j = 0; j < 3; j++) {
			if (b[j] == m1 || b[j] == m2) has++;
			else third = b[j];
		}
		if (has == 2 && third == m1 + 1) strip++;
	}
	st[RS_TRIS] = nidx / 3;
	st[RS_STRIP] = strip;
	st[RS_DISTINCT] = distinct;
	// duplicates merged and the triangles reordered (tipsify), with the GPU's cache of about 16
	merged.resize(nidx);
	for (uint32_t i = 0; i < nidx; i++) merged[i] = canon[idx[i]];
	tipsify(merged.data(), nidx, n, 16, order);
	std::fill(ins.begin(), ins.end(), ~0u);
	uint32_t shaded = 0;
	for (uint32_t v : order)
		if (ins[v] == ~0u || shaded - ins[v] >= 16) ins[v] = shaded++;
	st[RS_T16] = order.size() == nidx - nidx % 3 ? shaded : 0;
}

// The runs' indices, 16-bit and relative to their page, in GPU-readable blocks: written once when
// the run is stored, drawn from there (IdxSpan). Each page has blocks of its own, so the runs a
// batch draws from one page, stored one after another, make one span (every span is a draw of its
// own, which on the PICA leaves drawing mode and clears the vertex cache: with the pages' runs
// interleaved, Delfino Plaza's GPU time went up 47 -> 55 ms). Each run's start stays 4-byte aligned
// (as the ring's indices are): an odd count is padded with one degenerate triangle. Blocks count
// towards the arena's budget and go with its reset.
struct IdxBlock {
	uint16_t* base;
	uint32_t cap, used;  // indices
	float* box;          // per kChunk indices of the block: the box of their vertices (chunkCull)
};

static std::vector<IdxBlock> s_ablocks;
static const uint32_t kIdxBlock = 128u << 10;  // indices (256 KB)
static uint16_t* arenaIdxAlloc(ArenaPage& pg, uint32_t n) {
	if (pg.iblock >= 0) {
		IdxBlock& b = s_ablocks[size_t(pg.iblock)];
		if (b.used + n <= b.cap) {
			uint16_t* p = b.base + b.used;
			b.used += n;
			return p;
		}
	}
	// about three indices a vertex the page holds, at most kIdxBlock (a run larger gets its own)
	const uint32_t cap = std::max(n, std::min(kIdxBlock, (pg.cap * 3u + 1023u) & ~1023u));
	const uint32_t bytes = (cap * 2u + 4095u) & ~4095u;
	if (s_abytes + bytes > kArenaMax || pica_linear_free() <= kArenaReserve + bytes) return nullptr;
	uint16_t* p = static_cast<uint16_t*>(pica_linear_alloc(bytes));
	if (!p) return nullptr;
	const uint32_t chunks = bytes / 2 / kChunk + 1;
	float* box = static_cast<float*>(malloc(size_t(chunks) * 6 * sizeof(float)));
	if (!box) {
		pica_linear_free_block(p);
		return nullptr;
	}
	for (uint32_t c = 0; c < chunks; c++) {
		float* b = box + 6 * c;
		b[0] = b[1] = b[2] = FLT_MAX;
		b[3] = b[4] = b[5] = -FLT_MAX;
	}
	s_abytes += bytes;
	s_ablocks.push_back(IdxBlock{p, bytes / 2, n, box});
	pg.iblock = int(s_ablocks.size() - 1);
	return p;
}
static const uint32_t* arenaRunMtx(const ArenaRef& ref, const uint8_t* verts, uint32_t n, uint32_t stride,
                                   uint32_t mtxOff) {
	uint32_t* info = &s_aidx[ref.iOff - kRunInfo];
	if (!(info[0] >> 31)) {
		uint8_t pn = 0, tex[8];
		memcpy(tex, verts + mtxOff + 1, 8);
		for (uint32_t i = 0; i < n; i++) {
			const uint8_t* m = verts + size_t(i) * stride + mtxOff;
			if (m[0] > pn) pn = m[0];
			for (int c = 0; c < 8; c++)
				if (m[1 + c] != tex[c]) tex[c] = 0xFF;
		}
		info[0] = 0x80000000u | pn;
		memcpy(&info[1], tex, 8);
	}
	return info;
}

bool arenaUpload(const uint8_t* verts, uint32_t n, uint32_t stride, const uint32_t* idx, uint32_t nidx, ArenaRef& out) {
	if (!s_ready || !s_arenaOn || n == 0 || nidx == 0 || stride == 0 || stride >= 256) return false;
	if (!s_apagesInit) {
		for (int& p : s_apageFor) p = -1;
		s_apagesInit = true;
	}
	// A page: shared by the runs of one stride, or, for a run larger than that, its own and sized to
	// it (Delfino Plaza's map pieces; 16-bit indices still bound it to 65535 vertices).
	const uint32_t cap = std::min<uint32_t>(65535u, kArenaPage / stride);
	const bool own = n > cap;
	if (n > 65535u) {
		s_aTooBigVerts += n;
		return false;
	}
	int& cur = s_apageFor[stride];
	int pi = cur;
	if (own || pi < 0 || s_apages[pi].used + n > s_apages[pi].cap) {
		const uint32_t bytes = own ? (n * stride + 4095u) & ~4095u : kArenaPage;
		void* b = nullptr;
		if (s_abytes + bytes <= kArenaMax && pica_linear_free() > kArenaReserve + bytes) b = pica_linear_alloc(bytes);
		if (!b) {
			s_afull++;
			s_aNoRoomVerts += n;
			s_aresetDue = true;  // between frames, if the last reset was long enough ago
			return false;
		}
		s_apages.push_back(ArenaPage{static_cast<uint8_t*>(b), stride, own ? n : cap, 0});
		pi = int(s_apages.size() - 1);
		if (!own) cur = pi;
		s_abytes += bytes;
	}
	ArenaPage& pg = s_apages[size_t(pi)];
	const uint32_t nstore = (nidx + 5) / 6 * 6;  // even (4-byte aligned starts), and whole triangles (chunkCull)
	// (n and the page were chosen for the run's own vertex count: merging only stores fewer)
	uint16_t* ix = arenaIdxAlloc(pg, nstore);
	if (!ix) {
		s_afull++;
		s_aNoRoomVerts += n;
		s_aresetDue = true;
		return false;
	}
	const uint32_t vb = pg.used;
	uint8_t* dst = pg.base + size_t(vb) * stride;
	uint32_t nstored = n, flags = 0;
	if (s_mergeDup) {
		SCRATCH(canon, std::vector<uint32_t>);
		SCRATCH(slot, std::vector<uint32_t>);
		SCRATCH(merged, std::vector<uint32_t>);
		SCRATCH(order, std::vector<uint32_t>);
		distinctVertices(verts, n, stride, canon);
		slot.resize(n);
		nstored = 0;
		for (uint32_t v = 0; v < n; v++)
			if (canon[v] == v) {
				memcpy(dst + size_t(nstored) * stride, verts + size_t(v) * stride, stride);
				slot[v] = nstored++;
			}
		merged.resize(nidx);
		for (uint32_t i = 0; i < nidx; i++) merged[i] = slot[canon[idx[i]]];
		const uint32_t ntri = nidx - nidx % 3;
		const int why = orderWhy();
		s_reordWhy[why] += nidx;
		if (s_reorder && ntri >= 6 && why == 0) {
			if (s_spatialOrder) spatialTipsify(merged.data(), ntri, dst, stride, order);
			else tipsify(merged.data(), ntri, nstored, 16, order);
			if (order.size() == ntri) {
				memcpy(merged.data(), order.data(), size_t(ntri) * 4);
				flags |= 1;
			}
		}
		for (uint32_t i = 0; i < nidx; i++) ix[i] = uint16_t(merged[i] + vb);
	} else {
		for (uint32_t i = 0; i < nidx; i++) ix[i] = uint16_t(idx[i] + vb);
		memcpy(dst, verts, size_t(n) * stride);
	}
	for (uint32_t i = nidx; i < nstore; i++) ix[i] = ix[nidx - 1];
	pica_flush(ix, nstore * 2);
	const IdxBlock& blk = s_ablocks[size_t(pg.iblock)];
	const uint32_t at = uint32_t(ix - blk.base);
	float rb[6] = {FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX};  // the run's own box
	for (uint32_t i = 0; i < nstore; i++) {
		float* b = blk.box + 6 * ((at + i) / kChunk);
		float q[3];
		memcpy(q, pg.base + size_t(ix[i]) * stride, 12);  // the position, three floats at the start
		for (int k = 0; k < 3; k++) {
			if (!(q[k] >= -FLT_MAX && q[k] <= FLT_MAX)) {  // not finite: the chunk is never left out
				b[k] = rb[k] = -INFINITY;
				b[3 + k] = rb[3 + k] = INFINITY;
				continue;
			}
			if (q[k] < b[k]) b[k] = q[k];
			if (q[k] > b[3 + k]) b[3 + k] = q[k];
			if (q[k] < rb[k]) rb[k] = q[k];
			if (q[k] > rb[3 + k]) rb[3 + k] = q[k];
		}
	}
	pica_flush(dst, nstored * stride);
	pg.used += nstored;
	const size_t io = s_aidx.size() + kRunInfo;
	s_aidx.resize(io);
	s_aidx[io - kRunInfo] = 0;  // its matrices: not worked out yet (arenaRunMtx)
	s_aidx[io - kRunInfo + 3] = uint32_t(uintptr_t(ix));
	s_aidx[io - kRunInfo + 4] = nstore;
	s_aidx[io - kRunInfo + 5] = nstored;
	s_aidx[io - kRunInfo + 6] = flags;
	s_aidx[io - kRunInfo + 7 + kRunStat] = uint32_t(uintptr_t(blk.box));
	s_aidx[io - kRunInfo + 8 + kRunStat] = at;
	memcpy(&s_aidx[io - kRunInfo + 9 + kRunStat], rb, sizeof rb);
	runReuse(verts, n, stride, idx, nidx, &s_aidx[io - kRunInfo + 7]);
	{
		// the vertices a 16-entry FIFO cache shades for the indices as stored (merged, reordered)
		SCRATCH(ins, std::vector<uint32_t>);
		ins.assign(nstored, ~0u);
		uint32_t shaded = 0;
		for (uint32_t i = 0; i < nidx; i++) {
			const uint32_t v = uint32_t(ix[i]) - vb;
			if (ins[v] == ~0u || shaded - ins[v] >= 16) ins[v] = shaded++;
		}
		s_aidx[io - kRunInfo + 7 + RS_S16] = shaded;
	}
	out.gen = s_agen;
	out.baseVertex = int32_t((uint32_t(pi) << 16) | vb);
	out.iOff = io;
	s_arenaUploadBytes += uint64_t(nstored) * stride;
	return true;
}

void appendArena(PrimClass cls, uint32_t fmt, uint32_t stride, const ArenaRef& ref, uint32_t n, uint32_t nidx,
                 const uint8_t* verts) {
	PerfScopeExcl ps(PERF_APPEND);
	GX3DS_GameVerts += n;
	if (SMS3DS_ProfOn) SMS3DS_ProfGxVerts(n);
	const ArenaPage& pg = s_apages[size_t(uint32_t(ref.baseVertex) >> 16)];
	const uint32_t vb = uint32_t(ref.baseVertex) & 0xFFFF;
	cutCheck();
	if (batchHasVertices() && (cls != s_bclass || fmt != s_bfmt || s_bArena != pg.base)) flushBatch();
	s_bclass = cls;
	s_bfmt = fmt;
	s_bstride = stride;
	if (!s_ready || n == 0 || nidx == 0) return;
	if (fmt & VF_MTX) {
		const uint32_t* info = arenaRunMtx(ref, verts, n, stride, vtxFmtLayout(fmt).mtx);
		const uint8_t pn = uint8_t(info[0]);
		uint8_t tex[8];
		memcpy(tex, &info[1], 8);
		if (!batchHasVertices()) {
			s_bPnMax = pn;
			memcpy(s_bTexMtx, tex, 8);
		} else {
			if (pn > s_bPnMax) s_bPnMax = pn;
			for (int c = 0; c < 8; c++)
				if (s_bTexMtx[c] != tex[c]) s_bTexMtx[c] = 0xFF;
		}
	}
	const uint32_t* info = &s_aidx[ref.iOff - kRunInfo];
	const uint32_t nstored = info[5];
	if (!batchHasVertices()) {
		s_bArena = pg.base;
		s_bmin = vb;
		s_bmax = vb + nstored;
	} else {
		s_bmin = std::min(s_bmin, vb);
		s_bmax = std::max(s_bmax, vb + nstored);
	}
	const uint16_t* ix = reinterpret_cast<const uint16_t*>(uintptr_t(info[3]));
	const uint32_t ns = info[4];
	s_reuse[0] += nidx;
	s_reuse[1] += nstored;
	for (int j = 0; j < kRunStat; j++) s_reuse[2 + j] += info[7 + j];
	if (info[6] & 1) {
		s_reordDraws++;
		if (!orderFree()) s_reordUnsafe++;
	}
	const float* box = reinterpret_cast<const float*>(uintptr_t(info[7 + kRunStat]));
	float rb[6];
	memcpy(rb, &info[9 + kRunStat], sizeof rb);
	for (int k = 0; k < 3; k++) s_bBox[k] = std::min(s_bBox[k], rb[k]), s_bBox[3 + k] = std::max(s_bBox[3 + k], rb[3 + k]);
	if (!s_bSpans.empty() && s_bSpans.back().idx + s_bSpans.back().n == ix && s_bSpans.back().box == box)
		s_bSpans.back().n += ns;
	else
		s_bSpans.push_back(IdxSpan{ix, ns, box, info[8 + kRunStat]});
	s_bSpanIdx += ns;
}

// The batch reads its indices from s_aidx's copy, never from the front half's runs.
bool batchUsesArena() { return false; }

static size_t arenaPageCount() { return s_apages.size(); }
static size_t arenaBytes() { return s_abytes; }
static uint32_t arenaResets() { return s_aresets; }
static uint32_t arenaFullCount() { return s_afull; }

// After a frame went to the GPU: empty the pages once uploads have stopped for lack of room (or
// at once for a new stage: force). Game side, after a display copy was queued: the render thread
// and the GPU are let finish first.
static void arenaFrameEnd(bool force) {
	if (!s_aresetDue) return;
	s_aresetDue = false;
	if (!force && g_displayFrames - s_aresetFrame < kArenaResetGap && s_aresets) return;
	if (s_rtCore >= 0) gameWaitFor(s_gWait[2], [] { return s_tail.load() == s_wpos; });
	pica_gpu_idle();  // every queued frame done with the pages
	for (const ArenaPage& p : s_apages) pica_linear_free_block(p.base);
	s_apages.clear();
	for (const IdxBlock& b : s_ablocks) {
		pica_linear_free_block(b.base);
		free(b.box);
	}
	s_ablocks.clear();
	for (int& p : s_apageFor) p = -1;
	s_aidx.clear();
	s_aidx.shrink_to_fit();
	s_abytes = 0;
	s_agen++;
	s_aresets++;
	s_aresetFrame = g_displayFrames;
}

// ---- GX thread: streamed GX ---------------------------------------------------------------------
// The game thread's GX calls only write command bytes (patch 0017: the API sends everything as
// FIFO bytes and keeps its own copy of the registers, as the SDK's __GXData; the write-gather pipe
// fills 64 KB chunks). This thread, on core 1, parses them: the command parser, the display-list
// cache and this file's front half (batches, the render queue) run here, a frame at most behind
// the game, which then only waits when it gets further ahead (J3D double-buffers what the GPU reads
// and expects it read within a frame). Draw-sync tokens go back to the game thread, whose callback
// runs game code: an interrupt source there runs it at its next check point. Off with D-pad right
// held at launch (GX3DS_SetGxThread), and with the render thread off.
// 3DS port: 8 KB chunks (32, the most s_sFree's mask holds): the GX thread starts on a frame's
// commands as soon as the first chunk fills, and 64 KB ones left it idle longer at each frame's
// start, on the frame's critical path in Azahar (41.5 -> 38.6 ms a frame with 16 KB ones).
static const uint32_t kStreamChunk = 8u << 10, kStreamChunks = 32;
// Each chunk's size (settings.txt gx_queue_kb, the whole queue: 32 chunks of it), fixed at GXInit.
// 1 MB by default: the game writes a frame's draws in bursts faster than the GX thread parses them, and
// with 256 KB it waited for a free chunk (9 ms a frame in Gelato on a New 3DS) while the GX thread then
// sat idle through the game's logic. With room for the burst the two overlap: Gelato 53.7 -> 47.5 ms.
static uint32_t s_sChunkBytes = 4 * kStreamChunk;
static uint8_t* s_sChunk[kStreamChunks];
static uint32_t s_sLen[kStreamChunks];
// Which buffer each chunk fills (by chunk number), and the buffers free. Taken in turn, or with
// compact rings (GX3DS_SetCompactRings, bit 0; profile runs) the lowest free one: the few in use
// are then the ones the GX thread has just read, still in the L2 cache, instead of all 16 (1 MB)
// in turn. The GX thread frees a chunk's buffer before it marks the chunk done. s_sUsed: buffers
// taken since GX3DS_RingStats last read it.
static uint8_t s_sBufOf[kStreamChunks];
static std::atomic<uint32_t> s_sFree{kStreamChunks >= 32 ? ~0u : (1u << (kStreamChunks & 31)) - 1};  // (no shift by 32)
static std::atomic<bool> s_sCompact{false};
static uint32_t s_sNext, s_sUsed;
static std::atomic<uint32_t> s_sHead{0}, s_sTail{0};  // chunks handed over; done (released after parsing)
static std::atomic<uint32_t> s_sFramesDone{0};        // display copies the GX thread has run
static uint32_t s_sFramesSent;                         // ... and the game thread has sent
static bool s_gxWanted = true, s_streamOn;
static std::atomic<uint64_t> s_sWait[4];  // game thread waiting: a free chunk, the frame's end, a drain, a list rewrite
static std::atomic<uint64_t> s_sBusy{0}, s_sIdle{0};  // GX thread: parsing, waiting for chunks
// When the GX thread went idle, 0 while it works: its idle up to any moment, for long_frame_ms
// (s_sIdle is only credited on waking, s_sBusy only on going idle).
static std::atomic<uint64_t> s_sIdleSince{0};
// 3DS port: each thread signals the other's event only while that one waits on it (GXPC_GxIdle for the
// GX thread, s_gameWaits for the game thread): a signal is a kernel call, which costs a lot in Azahar,
// and there were two a chunk. Each sets its flag, then (a full fence between) tests its condition
// again before it waits; the other publishes its change, then (a fence) tests the flag: one of the
// two sees the other's write, so no wake-up is lost (the events are one-shot: a spare signal only
// ends one wait early, and every wait is in a loop).
static std::atomic<int> s_gameWaits{0};
// Whether the GX thread polls before it sleeps (settings.txt gx_poll; on by default, off in builds
// made with SMS3DS_GX_POLL_DEFAULT=0). On the New 3DS the GX thread shares core 1 with the system,
// which caps the application's time there: polling may spend that share for nothing.
#ifndef SMS3DS_GX_POLL_DEFAULT
#define SMS3DS_GX_POLL_DEFAULT 1
#endif
static bool s_gxPoll = SMS3DS_GX_POLL_DEFAULT;
static bool s_gamePoll = true;  // the game thread's waits poll first too (GX3DS_SetGamePoll; the profiler)
enum { EV_GX = 2, EV_GAME = 3 };

// Game thread: waits until ready() (the GX thread signals EV_GAME as it releases chunks and frames).
template <class F>
static void streamWait(std::atomic<uint64_t>& acc, F ready) {
	if (ready()) return;
	const uint64_t t0 = svcGetSystemTick();
	SMS3DS_SampWaiting = int(&acc - s_sWait) + 1;
	// Polled for up to 2 ms before it sleeps, a pause between checks (pica_poll_pause): Azahar runs the
	// cores in turn, a slice at a time, and the game thread saw the GX thread's frame done only at its
	// slice's end, 1.2-1.4 ms after the signal at each frame's end, sleeping or not.
	for (uint32_t i = 1; s_gamePoll; i++) {
		if (ready()) break;
		pica_poll_pause();
		if ((i & 15) == 0 && svcGetSystemTick() - t0 > uint64_t(2.0 * kTicksPerMs)) break;
	}
	for (;;) {
		s_gameWaits.store(1, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (ready()) break;
		pica_event_wait(EV_GAME);
	}
	s_gameWaits.store(0, std::memory_order_relaxed);
	SMS3DS_SampWaiting = 0;
	acc += svcGetSystemTick() - t0;
}

// The write-gather pipe's hand-over (gx_fifo.cpp): publishes the full chunk and returns the next,
// once the GX thread is done with what it held last.
// Bytes the game thread has written to the stream (handed over, plus the current buffer's), and
// the writes that took the slow path (GXPC_StreamPuts, patch 0017): a profile run reports them
// per object (prof_3ds.cpp).
static uint64_t s_sBytesSent;
extern "C" uint32_t GXPC_StreamPuts, GXPC_PipeLen;
uint32_t GXPC_StreamPuts;
extern "C" uint64_t GX3DS_StreamWritten(void) { return s_sBytesSent + GXPC_PipeLen; }

static uint8_t* streamSwap(uint8_t* buf, uint32_t len, uint32_t* cap) {
	*cap = s_sChunkBytes;
	if (buf) {
		s_sBytesSent += len;
		s_sLen[s_sHead.load(std::memory_order_relaxed) % kStreamChunks] = len;
		s_sHead.fetch_add(1, std::memory_order_release);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (GXPC_GxIdle) pica_event_signal(EV_GX);  // (only while the GX thread waits: see s_gameWaits)
	}
	const uint32_t h = s_sHead.load(std::memory_order_relaxed);
	streamWait(s_sWait[0], [h] { return h - s_sTail.load(std::memory_order_acquire) < kStreamChunks; });
	const uint32_t free = s_sFree.load(std::memory_order_acquire);  // (at least one: a chunk is free)
	uint32_t i;
	if (s_sCompact.load(std::memory_order_relaxed)) {
		i = uint32_t(__builtin_ctz(free));
	} else {
		i = s_sNext;
		while (!((free >> i) & 1)) i = (i + 1) % kStreamChunks;
		s_sNext = (i + 1) % kStreamChunks;
	}
	s_sFree.fetch_and(~(1u << i), std::memory_order_relaxed);
	s_sBufOf[h % kStreamChunks] = uint8_t(i);
	s_sUsed |= 1u << i;
	return s_sChunk[i];
}

// Display lists the game rewrites in place. J3D rebuilds a material's list (GD) every time a model
// is entered for drawing, and a list shared by every instance of a model (J3DMaterial's
// newSharedDisplayList) swaps its two buffers once per instance: with an even number on screen the
// same buffer is rewritten every frame, while the GX thread may not yet have read last frame's call
// of it (a crash on Delfino Airstrip: a nested call out of a half-rewritten list). The GameCube
// is safe through the frame's GXDrawDone (THPPlayerDrawDone, before the copy); here each call
// through the stream stamps the 32-byte blocks of MEM1 it covers with the chunk that carries it,
// and before the game starts writing a list (GDInitGDLObj) it waits while the GX thread has not
// finished that chunk. Those waits cost the game thread 4-5 ms a frame on Delfino Plaza, so a list
// written through GDInitGDLObj in the last kDlCopyFrames frames is sent as a copy
// (kStreamOpCallDLCopy, up to kDlCopyMax bytes): the GX thread reads the copy and the game
// rewrites the list without waiting. A list written once (at setup) goes by address again after
// that, as copies are hashed on every call while a list by address is trusted to its write stamps
// (copying every list ever written doubled the bytes hashed on Delfino Plaza). Calls by address
// are stamped as before.
static uint32_t* s_dlMark;  // per 32-byte block of MEM1: 1 + the chunk of its last call (0: none)
static uint8_t* s_dlRw;     // per 32-byte block of MEM1: rwStamp of its last GDInitGDLObj (0: never)
static uint32_t s_dlBlocks, s_dlWaits, s_dlCopies, s_dlCopyBytes;
// 3DS port: the same by 4 KB page, so that the lists in pages no list was ever written in (the
// models' shapes, hundreds of blocks a call) cost a store a page, not one a block. A page's block
// marks are kept only once a list in it has been written (s_dlPageRw): until then its page mark
// stands for each of its blocks (conservatively: a write waits for any call in the page), and its
// first write starts its blocks at the page mark. In a page never written every s_dlRw is 0, so
// streamCopyList's answer there is known without its blocks.
static uint32_t* s_dlPageMark;  // per page: 1 + the chunk of the last call in it (0: none)
static uint8_t* s_dlPageRw;     // per page: 1 once a list in it was written (GDInitGDLObj)
static const uint32_t kDlPageShift = 7;  // 128 blocks a page
static const uint32_t kDlCopyMax = 16u << 10, kDlCopyFrames = 4;
static bool s_dlCopyOn = true;  // off (SELECT held at launch): every rewrite waits, as before copies
static uint8_t rwStamp(uint32_t frame) { return uint8_t(frame % 255u + 1u); }

static bool mem1Blocks(const void* p, uint32_t n, uint32_t& b0, uint32_t& b1) {
	const uintptr_t a = reinterpret_cast<uintptr_t>(p), base = reinterpret_cast<uintptr_t>(port_mem1_base);
	if (!s_dlMark || !n || a < base || a - base >= port_mem1_size) return false;
	b0 = uint32_t(a - base) >> 5;
	b1 = std::min<uint32_t>(uint32_t(a - base + n - 1) >> 5, s_dlBlocks - 1);
	return true;
}
// Game thread, after the call's command is in the stream: the chunk being filled carries its end.
static void streamNoteDL(const void* list, uint32_t n) {
	uint32_t b0, b1;
	if (!mem1Blocks(list, n, b0, b1)) return;
	const uint32_t mark = s_sHead.load(std::memory_order_relaxed) + 1;
	for (uint32_t pg = b0 >> kDlPageShift; pg <= b1 >> kDlPageShift; pg++) {
		s_dlPageMark[pg] = mark;
		if (!s_dlPageRw[pg]) continue;
		uint32_t b = std::max(b0, pg << kDlPageShift);
		const uint32_t e = std::min(b1, ((pg + 1) << kDlPageShift) - 1);
		for (; b + 3 <= e; b += 4) {  // (four a step)
			s_dlMark[b] = mark;
			s_dlMark[b + 1] = mark;
			s_dlMark[b + 2] = mark;
			s_dlMark[b + 3] = mark;
		}
		for (; b <= e; b++) s_dlMark[b] = mark;
	}
}
// Game thread, before it writes [p, p + n).
static void streamBeforeWrite(const void* p, uint32_t n) {
	uint32_t b0, b1;
	if (!s_streamOn || !mem1Blocks(p, n, b0, b1)) return;
	const uint32_t tail = s_sTail.load(std::memory_order_acquire);
	int32_t ahead = 0;  // the latest call's chunk + 1, past the GX thread's
	for (uint32_t pg = b0 >> kDlPageShift; pg <= b1 >> kDlPageShift; pg++) {
		if (!s_dlPageRw[pg]) {
			ahead = std::max(ahead, int32_t(s_dlPageMark[pg] - tail));
			continue;
		}
		const uint32_t e = std::min(b1, ((pg + 1) << kDlPageShift) - 1);
		for (uint32_t b = std::max(b0, pg << kDlPageShift); b <= e; b++) ahead = std::max(ahead, int32_t(s_dlMark[b] - tail));
	}
	if (ahead <= 0) return;  // read already (or never called)
	const uint32_t mark = tail + uint32_t(ahead);
	if (mark - 1 == s_sHead.load(std::memory_order_relaxed)) GXPC_StreamFlush();  // still being filled
	s_dlWaits++;
	streamWait(s_sWait[3], [mark] { return int32_t(mark - s_sTail.load(std::memory_order_acquire)) <= 0; });
}
// Game thread, as GDInitGDLObj starts on [p, p + n): calls of it go as copies for a while.
static void streamNoteRewrite(const void* p, uint32_t n) {
	uint32_t b0, b1;
	if (!s_streamOn || !mem1Blocks(p, n, b0, b1)) return;
	for (uint32_t pg = b0 >> kDlPageShift; pg <= b1 >> kDlPageShift; pg++) {
		if (s_dlPageRw[pg]) continue;
		s_dlPageRw[pg] = 1;  // its blocks kept from here on, from its page mark
		const uint32_t e = std::min(s_dlBlocks, (pg + 1) << kDlPageShift);
		for (uint32_t b = pg << kDlPageShift; b < e; b++) s_dlMark[b] = s_dlPageMark[pg];
	}
	memset(s_dlRw + b0, rwStamp(s_sFramesSent), b1 - b0 + 1);
}
// Game thread, GXCallDisplayList: true when the call should carry the list's bytes.
static bool streamCopyList(const void* list, uint32_t n) {
	uint32_t b0, b1;
	if (!s_dlCopyOn || n > kDlCopyMax || !mem1Blocks(list, n, b0, b1)) return false;
	const int now = rwStamp(s_sFramesSent);
	const auto recent = [now](uint32_t b) {
		if (!s_dlRw[b]) return false;
		int age = now - int(s_dlRw[b]);
		if (age < 0) age += 255;
		return uint32_t(age) <= kDlCopyFrames;
	};
	// Pages no list was ever written in: none of their blocks is recent.
	uint32_t pg = b0 >> kDlPageShift;
	while (pg <= b1 >> kDlPageShift && !s_dlPageRw[pg]) pg++;
	if (pg > b1 >> kDlPageShift) return false;
	// Blocks never rewritten (almost all) four at a time: a shape's list spans hundreds of blocks.
	uint32_t b = b0;
	bool hit = false;
	for (; b <= b1 && (b & 3) && !hit; b++) hit = recent(b);
	for (; b + 3 <= b1 && !hit; b += 4) {
		uint32_t w;
		memcpy(&w, s_dlRw + b, 4);
		if (w) hit = recent(b) || recent(b + 1) || recent(b + 2) || recent(b + 3);
	}
	for (; b <= b1 && !hit; b++) hit = recent(b);
	if (hit) {
		s_dlCopies++;
		s_dlCopyBytes += n;
	}
	return hit;
}

static void peekQueue(uint16_t token);  // the EFB peeks' snapshots (below)
// EFB peeks (GXPeekZ, GXPeekARGB). The game peeks from draw-sync callbacks, at points of the frame
// its tokens mark: the sun's glare reads the depth at 17 points over the sun after the opaque scene
// (TSunModel::getZBufValue, token 0x7D: 0xFFFFFF where nothing was drawn, so the sun shows there),
// and Mario's occlusion probe reads the alpha at his screen position after a cube drawn there with
// destination alpha 0x10 (TMario::drawSyncCallback: 0x10 in view, else hidden, which draws his
// silhouette through what hides him). Here the GX thread passes a token long before the GPU draws
// that point, so the EFB cannot be read in the callback. Instead, a callback's peeks are noted (the
// token and the points' box), and from then on when the GX thread passes that token, a window of
// the EFB around those points (depth, or colour's alpha) is copied at that place in the frame and
// read back (pica_efb_readback_flag, two frames later); a peek answers from the newest window that
// has arrived and holds its point: a value two to three frames old, as from a GPU that far behind.
// Until one has (the first frames, or a point outside it), the old answers: depth 0 (the sun
// hidden) and alpha 0x10 (Mario in view). Colour peeks give the alpha only (red, green, blue 0):
// the one caller reads nothing else.
static const int kPeekKinds = 2, kPeekSlots = 4, kPeekMax = 128, kPeekMargin = 16;  // kinds: 0 alpha, 1 depth
struct PeekSlot {
	volatile uint32_t done;  // the seq it holds once written (render thread)
	volatile uint32_t seq;
	volatile int16_t x, y, w, h;  // EFB pixels
	uint8_t* buf;                 // GX tiles: A8 (8x4); depth: the copy's texels (pica_efb_readback_raw_z)
};
// Depth slots hold the copy texture's texels around the window (whole 8x8 tiles) and a header.
static const uint32_t kPeekBufZ = kPeekMax * kPeekMax * 4 + 16384;
alignas(32) static uint8_t s_peekBufA[kPeekSlots][kPeekMax * kPeekMax], s_peekBufZ[kPeekSlots][kPeekBufZ];
static PeekSlot s_peekSlot[kPeekKinds][kPeekSlots] = {
    {{0, 0, 0, 0, 0, 0, s_peekBufA[0]}, {0, 0, 0, 0, 0, 0, s_peekBufA[1]}, {0, 0, 0, 0, 0, 0, s_peekBufA[2]}, {0, 0, 0, 0, 0, 0, s_peekBufA[3]}},
    {{0, 0, 0, 0, 0, 0, s_peekBufZ[0]}, {0, 0, 0, 0, 0, 0, s_peekBufZ[1]}, {0, 0, 0, 0, 0, 0, s_peekBufZ[2]}, {0, 0, 0, 0, 0, 0, s_peekBufZ[3]}}};
static std::atomic<uint32_t> s_peekWantToken[kPeekKinds] = {{0x10000u}, {0x10000u}};  // none: 0x10000
static std::atomic<uint64_t> s_peekWantBox[kPeekKinds];  // x0, y0, x1, y1 (16 bits each)
static uint32_t s_peekSeq[kPeekKinds];   // GX thread: snapshots queued
static uint16_t s_peekToken;             // game thread: the token whose callback runs
static uint32_t s_peekCall, s_peekBoxCall[kPeekKinds];  // game thread: callbacks so far; the box's callback
static int s_peekBox[kPeekKinds][4];
static uint32_t s_peekAsked[kPeekKinds], s_peekHit[kPeekKinds];
struct PeekRec {
	uint8_t kind, slot;
	uint16_t token;
	uint32_t seq;
	int16_t x, y, w, h;
};

// Game thread: the point noted for the next frames' snapshots, and the value from the newest one.
static bool peekRead(int kind, int x, int y, uint32_t* out) {
	if (!s_pmInToken) return false;  // (not from a callback: no token to snapshot at)
	s_peekAsked[kind]++;
	int* b = s_peekBox[kind];
	if (s_peekBoxCall[kind] != s_peekCall || s_peekWantToken[kind].load(std::memory_order_relaxed) != s_peekToken) {
		s_peekBoxCall[kind] = s_peekCall;
		b[0] = b[2] = x, b[1] = b[3] = y;
		s_peekWantToken[kind].store(s_peekToken, std::memory_order_relaxed);
	} else {
		b[0] = std::min(b[0], x), b[1] = std::min(b[1], y), b[2] = std::max(b[2], x), b[3] = std::max(b[3], y);
	}
	s_peekWantBox[kind].store(uint64_t(uint16_t(b[0])) | uint64_t(uint16_t(b[1])) << 16 | uint64_t(uint16_t(b[2])) << 32 |
	                              uint64_t(uint16_t(b[3])) << 48,
	                          std::memory_order_release);
	const PeekSlot* best = nullptr;
	uint32_t bestSeq = 0;
	for (const PeekSlot& sl : s_peekSlot[kind]) {
		const uint32_t d = sl.done;
		std::atomic_thread_fence(std::memory_order_acquire);
		if (!d || d != sl.seq || d <= bestSeq) continue;
		if (x < sl.x || y < sl.y || x >= sl.x + sl.w || y >= sl.y + sl.h) continue;
		best = &sl;
		bestSeq = d;
	}
	if (!best) return false;
	const int u = x - best->x, v = y - best->y;
	uint32_t val;
	if (kind == 1 && (val = pica_rb_raw_z24(best->buf, u, v)) != 0xFFFFFFFFu) {
	} else if (kind == 1) {
		const uint8_t* t = best->buf + (uint32_t(v >> 2) * uint32_t((best->w + 3) / 4) + uint32_t(u >> 2)) * 64 +
		                   uint32_t(v & 3) * 8 + uint32_t(u & 3) * 2;
		val = uint32_t(t[1]) << 16 | uint32_t(t[32]) << 8 | t[33];
	} else {
		val = uint32_t(best->buf[(uint32_t(v >> 2) * uint32_t((best->w + 7) / 8) + uint32_t(u >> 3)) * 32 +
		                         uint32_t(v & 3) * 8 + uint32_t(u & 7)]) << 24;
	}
	std::atomic_thread_fence(std::memory_order_acquire);
	if (best->done != bestSeq) return false;  // reused meanwhile
	if (++s_peekHit[kind] % 1000 == 1)
		fprintf(stderr, "[gx3ds] EFB peeks (%s): %lu of %lu answered from a snapshot\n", kind ? "depth" : "alpha",
		        (unsigned long)s_peekHit[kind], (unsigned long)s_peekAsked[kind]);
	*out = val;
	return true;
}

uint32_t peekColor(int x, int y) {
	uint32_t v;
	return peekRead(0, x, y, &v) ? v : 0x10000000u;
}
uint32_t peekZ(int x, int y) {
	uint32_t v;
	return peekRead(1, x, y, &v) ? v : 0;
}


// Draw-sync tokens, GX thread -> game thread.
static const uint32_t kTokens = 256;
static uint16_t s_tok[kTokens];
static uint32_t s_tokMetric[kTokens];  // the pixel count as each token passed (pixMetricRead)
static std::atomic<uint32_t> s_tokHead{0}, s_tokTail{0};
static uint32_t s_tokDropped;
static void streamToken(uint16_t t) {
	const uint32_t h = s_tokHead.load(std::memory_order_relaxed);
	if (h - s_tokTail.load(std::memory_order_acquire) >= kTokens) {
		if (!s_tokDropped++) fprintf(stderr, "[gx3ds] draw-sync tokens not taken by the game: dropped\n");
		return;
	}
	peekQueue(t);
	s_tok[h % kTokens] = t;
	s_tokMetric[h % kTokens] = s_pmCount + 4 * s_pmTris;
	s_pmActive = false;  // a count runs from its clear to the token its read waits for
	s_tokHead.store(h + 1, std::memory_order_release);
	port_irq_kick();
}
// Game thread, in interrupt context (an emulated-OS interrupt source): the callbacks.
static void streamTokenPoll() {
	for (;;) {
		const uint32_t t = s_tokTail.load(std::memory_order_relaxed);
		if (t == s_tokHead.load(std::memory_order_acquire)) return;
		const uint16_t token = s_tok[t % kTokens];
		s_pmTokenValue = s_tokMetric[t % kTokens];
		s_tokTail.store(t + 1, std::memory_order_release);
		s_peekToken = token;
		s_peekCall++;
		if (!drawSyncCallback) continue;
		GXPC_DrawSyncCalls++;
		const uint64_t t0 = svcGetSystemTick();
		s_pmInToken = true;
		drawSyncCallback(token);
		s_pmInToken = false;
		GXPC_DrawSyncTicks += svcGetSystemTick() - t0;
	}
}

static void gxMain(void*) {
	std::vector<uint8_t> carry;  // a command the last chunk cut, and its whole length
	uint32_t carryNeed = 0;
	uint64_t woke = svcGetSystemTick();  // (busy time is counted up to each wait: the clock read only there)
	for (;;) {
		if (s_sTail.load(std::memory_order_relaxed) == s_sHead.load(std::memory_order_acquire)) {
			const uint64_t t0 = svcGetSystemTick();
			s_sBusy += t0 - woke;
			s_sIdleSince.store(t0, std::memory_order_relaxed);
			SMS3DS_TimelineEvent(1, 0);
			GXPC_GxIdle = 1;  // (the game thread hands over what it has, and signals: streamOp, streamSwap)
			GX_ZONE_SET(GZ_IDLE);
			std::atomic_thread_fence(std::memory_order_seq_cst);
			// polled for up to 2 ms first, as the game thread's waits (streamWait), unless s_gxPoll is off
			for (uint32_t i = 1; s_gxPoll && s_sTail.load(std::memory_order_relaxed) == s_sHead.load(std::memory_order_acquire); i++) {
				pica_poll_pause();
				if ((i & 15) == 0 && svcGetSystemTick() - t0 > uint64_t(2.0 * kTicksPerMs)) break;
			}
			while (s_sTail.load(std::memory_order_relaxed) == s_sHead.load(std::memory_order_acquire)) pica_event_wait(EV_GX);
			GXPC_GxIdle = 0;
			GX_ZONE_SET(GZ_CARRY);
			SMS3DS_TimelineEvent(2, 0);
			woke = svcGetSystemTick();
			s_sIdle += woke - t0;
			s_sIdleSince.store(0, std::memory_order_relaxed);
			GX3DS_GxWaitTicks += woke - t0;
		}
		const uint32_t t = s_sTail.load(std::memory_order_relaxed);
		const uint32_t buf = s_sBufOf[t % kStreamChunks];
		const uint8_t* p = s_sChunk[buf];
		uint32_t n = s_sLen[t % kStreamChunks];
		while (!carry.empty() && n) {
			const uint32_t k = std::min(n, carryNeed - uint32_t(carry.size()));
			carry.insert(carry.end(), p, p + k);
			p += k;
			n -= k;
			if (carry.size() < carryNeed) break;
			uint32_t need = 0;
			const uint32_t used = GXPC_StreamParse(carry.data(), uint32_t(carry.size()), &need);
			carry.erase(carry.begin(), carry.begin() + used);
			carryNeed = need;
		}
		if (carry.empty() && n) {
			uint32_t need = 0;
			const uint32_t used = GXPC_StreamParse(p, n, &need);
			if (used < n) {
				carry.assign(p + used, p + n);
				carryNeed = need;
			}
		}
		s_sFree.fetch_or(1u << buf, std::memory_order_release);  // (before the chunk is marked done)
		s_sTail.store(t + 1, std::memory_order_release);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (s_gameWaits.load(std::memory_order_relaxed)) pica_event_signal(EV_GAME);  // (only while it waits)
	}
}

// From GXPC_InitAuto (GXInit, game thread), before the game's first GX command.
static void streamStart() {
	if (!s_gxWanted || !s_rtWanted) return;
	for (uint32_t i = 0; i < kStreamChunks; i++) {
		s_sChunk[i] = static_cast<uint8_t*>(memalign(64, s_sChunkBytes));
		if (!s_sChunk[i]) {
			fprintf(stderr, "[gx3ds] no memory for the GX thread's buffers: GX on the game thread\n");
			return;
		}
	}
	s_dlBlocks = port_mem1_size >> 5;
	s_dlMark = static_cast<uint32_t*>(calloc(s_dlBlocks, sizeof(uint32_t)));
	s_dlRw = static_cast<uint8_t*>(calloc(s_dlBlocks, 1));
	const uint32_t pages = (s_dlBlocks + (1u << kDlPageShift) - 1) >> kDlPageShift;
	s_dlPageMark = static_cast<uint32_t*>(calloc(pages, sizeof(uint32_t)));
	s_dlPageRw = static_cast<uint8_t*>(calloc(pages, 1));
	if (!s_dlMark || !s_dlRw || !s_dlPageMark || !s_dlPageRw) {
		fprintf(stderr, "[gx3ds] no memory for the GX thread's display-list marks: GX on the game thread\n");
		return;
	}
	s_sFramesSent = g_displayFrames;
	s_sFramesDone.store(g_displayFrames);
	port_irq_add_source(streamTokenPoll);
	if (pica_gx_thread_start(gxMain, nullptr) < 0) {
		fprintf(stderr, "[gx3ds] GX thread could not start: GX on the game thread\n");
		return;
	}
	s_streamOn = true;
	GXPC_SetStream(streamSwap, streamToken);
	fprintf(stderr, "[gx3ds] GX thread on core 1: the game thread only writes commands (%u KB of buffers)\n",
	        unsigned(s_sChunkBytes * kStreamChunks >> 10));
}

static bool streamOn() { return s_streamOn; }
// Game thread (or the threads taking turns with it): the frame it records, counted there (the GX
// thread's s_gFrames lags while it parses the queue).
uint32_t gameFrameRecording() { return (s_streamOn ? s_sFramesSent : s_gFrames) + 1; }
extern "C" uint32_t GX3DS_GameFrameRecording(void) { return gameFrameRecording(); }

// Frames kept off the top screen, by the numbers gameFrameRecording gives (main.cpp: a stage's
// warm-up, #111): the render side presents them without drawing them there, so the screen keeps
// the picture before them (the transition's cover). from > to: none.
extern "C" void GX3DS_HideFrames(uint32_t from, uint32_t to)
{
	s_hideTo.store(to, std::memory_order_relaxed);
	s_hideFrom.store(from, std::memory_order_release);
}
extern "C" uint32_t GX3DS_GameFramesSent(void) { return gameFrameRecording() - 1; }  // (THPPlayer's PlayControl)
extern "C" uint64_t GXPC_OpTicks[10];
extern uint32_t GXPC_WrAll[2][3], GXPC_WrSame[2][3], GXPC_BpSame[256], GXPC_CpSame[256];  // patch 0022
extern uint32_t GXPC_WrFilter[2][3];
extern "C" uint32_t GXPC_FilterDropped[3];  // patch 0023: writes the game thread left out
extern "C" uint32_t GXPC_OpTimed[10], GXPC_OpAll[10];
// The profiler window's GX-thread numbers (render thread, at the window's end): the game thread's
// wait for it, then, with print, the line (which starts the next window).
static void streamPerf(uint64_t& gameWait, double perMs, bool print) {
	static uint64_t w0[4], busy0, idle0;
	static uint32_t dlWaits0, dlCopies0, dlCopyBytes0;
	uint64_t w[4];
	for (int i = 0; i < 4; i++) w[i] = s_sWait[i].load() - w0[i];
	gameWait = w[0] + w[1] + w[2] + w[3];
	if (!print) return;
	const uint64_t busy = s_sBusy.load(), idle = s_sIdle.load();
	const double perFrame = perMs * kTicksPerMs;  // 1 / frames
	fprintf(stderr,
	        "[perf]   GX thread (core 1): busy %.1f, idle %.1f ms/frame | game thread waited for it %.1f ms/frame "
	        "(buffers full %.1f, frame end %.1f, GXInit %.1f, rewriting a list it had yet to read %.1f, %u times) "
	        "| %u chunks queued | lists sent as copies %.1f per frame, %.1f KB\n",
	        double(busy - busy0) * perMs, double(idle - idle0) * perMs, double(gameWait) * perMs, double(w[0]) * perMs,
	        double(w[1]) * perMs, double(w[2]) * perMs, double(w[3]) * perMs, unsigned(s_dlWaits - dlWaits0),
	        unsigned(s_sHead.load() - s_sTail.load()), (s_dlCopies - dlCopies0) * perFrame,
	        (s_dlCopyBytes - dlCopyBytes0) * perFrame / 1024.0);
	if (GX3DS_ZoneSampling) {  // the zone sampler's shares since the last line
		static const char* const kZone[gx::GZ_COUNT] = {
		    "parse", "idle", "BP", "CP", "XF", "indexed XF", "list check", "list state", "list runs", "list uncached",
		    "list record", "vertices", "state record", "draw record", "J3D material", "J3D shape", "J3D hand-over",
		    "state block", "stream op", "copy", "chunk start", "vertex setup", "primitive begin", "primitive end",
		    "J3D matrices", "J3D runs", "J3D state out"};
		uint32_t h[gx::GZ_COUNT], all = 0;
		for (int z = 0; z < gx::GZ_COUNT; z++) {
			h[z] = GX3DS_ZoneHist[z];
			GX3DS_ZoneHist[z] = 0;
			all += h[z];
		}
		if (all) {
			char line[700];
			int at = 0;
			for (int z = 0; z < gx::GZ_COUNT; z++)
				if (h[z]) at += snprintf(line + at, sizeof line - at, "%s %s %.1f%%", at ? " |" : "", kZone[z], 100.0 * h[z] / all);
			fprintf(stderr, "[perf]   GX thread by zone (%u samples):%s\n", all, line);
		}
		// The render thread's (#147): every zone in a fixed order, so runs line up for comparing; the
		// ms are its share of the frame (samples come at a steady rate, idle included).
		static const char* const kRZone[RZ_COUNT] = {
		    "loop", "idle", "state", "draw setup", "skin", "TEV", "textures", "projective", "density", "indirect",
		    "uniforms", "xform", "submit", "CPU path", "map note", "J3D", "copy", "copy GPU", "readback", "peek",
		    "screen", "present", "p.state", "p.uniforms", "p.buffer", "p.draw", "GPU wait", "u.cull", "u.texgen",
	    "u.lights", "u.proj", "u.rows"};
		uint32_t rh[RZ_COUNT], rall = 0;
		for (int z = 0; z < RZ_COUNT; z++) {
			rh[z] = GX3DS_RZoneHist[z];
			GX3DS_RZoneHist[z] = 0;
			rall += rh[z];
		}
		if (rall) {
			const double frameMs = s_perfAvgMs[PERF_COUNT];
			char line[1100];
			int at = 0;
			for (int z = 0; z < RZ_COUNT; z++)
				at += snprintf(line + at, sizeof line - at, "%s %s %.2f", z ? " |" : "", kRZone[z], frameMs * rh[z] / rall);
			fprintf(stderr, "[perf]   render thread by zone, ms/frame (%u samples):%s\n", rall, line);
		}
	}
	{
		// Its top-level commands by kind (patch 0020): count a frame and estimated ms a frame, from
		// the one in 16 timed.
		static const char* const kKind[10] = {"BP", "CP", "XF", "indexed XF", "list call", "primitives",
		                                      "stream list call", "stream list-copy call", "flush", "other stream"};
		static uint64_t t0[10];
		static uint32_t n0[10], a0[10];
		char line[640];
		int at = 0;
		double sum = 0;
		for (int k = 0; k < 10; k++) {
			const uint64_t t = GXPC_OpTicks[k] - t0[k];
			const uint32_t timed = GXPC_OpTimed[k] - n0[k], all = GXPC_OpAll[k] - a0[k];
			t0[k] += t;
			n0[k] += timed;
			a0[k] += all;
			if (!all) continue;
			const double ms = timed ? double(t) / timed * all * perMs : 0.0;
			sum += ms;
			at += snprintf(line + at, sizeof line - at, "%s %s %.0f/%.1f ms", at ? " |" : "", kKind[k], all * perFrame,
			               ms);
		}
		if (sum > 0)  // timed only in profile runs (GXPC_Detail, patch 0027)
			fprintf(stderr, "[perf]   GX thread by command (count/frame, ms/frame estimated from 1 in 16 timed; %.1f "
			        "ms in all):%s\n", sum, line);
	}
	{
		// Register writes that changed nothing (patch 0022), and the registers most direct ones hit.
		static uint32_t all0[2][3], same0[2][3], bp0[256], cp0[256];
		uint32_t all[2][3], same[2][3];
		for (int k = 0; k < 2; k++)
			for (int t = 0; t < 3; t++) {
				all[k][t] = GXPC_WrAll[k][t] - all0[k][t];
				same[k][t] = GXPC_WrSame[k][t] - same0[k][t];
				all0[k][t] = GXPC_WrAll[k][t];
				same0[k][t] = GXPC_WrSame[k][t];
			}
		auto top = [&](const uint32_t* now, uint32_t* before, int nTop, char* out, size_t cap) {
			uint32_t d[256];
			for (int r = 0; r < 256; r++) d[r] = now[r] - before[r], before[r] = now[r];
			int at = 0;
			for (int i = 0; i < nTop; i++) {
				int best = -1;
				for (int r = 0; r < 256; r++)
					if (d[r] && (best < 0 || d[r] > d[best])) best = r;
				if (best < 0) break;
				at += snprintf(out + at, cap - at, " %02x:%.0f", best, d[best] * perFrame);
				d[best] = 0;
			}
			if (!at) out[0] = 0;
		};
		{
			static uint32_t f0[2][3];
			uint32_t f[2][3];
			for (int k = 0; k < 2; k++)
				for (int t = 0; t < 3; t++) f[k][t] = GXPC_WrFilter[k][t] - f0[k][t], f0[k][t] = GXPC_WrFilter[k][t];
			static uint32_t d0[3];
			uint32_t d[3];
			for (int t = 0; t < 3; t++) d[t] = GXPC_FilterDropped[t] - d0[t], d0[t] = GXPC_FilterDropped[t];
			if (all[0][0] + all[0][1] + all[0][2] == 0)  // the GX thread's counters run in profile runs only
				fprintf(stderr, "[perf]   the game thread's write filter left out BP %.0f, CP %.0f, XF words %.0f\n",
				        d[0] * perFrame, d[1] * perFrame, d[2] * perFrame);
			else
				fprintf(stderr,
				        "[perf]   the game thread's write filter left out BP %.0f, CP %.0f, XF words %.0f | of the rest, a "
				        "filter could still drop: forgetting everything at each list call BP %.0f, CP %.0f, XF words %.0f "
				        "| forgetting only what each list writes BP %.0f, CP %.0f, XF words %.0f\n",
				        d[0] * perFrame, d[1] * perFrame, d[2] * perFrame, f[0][0] * perFrame, f[0][1] * perFrame,
				        f[0][2] * perFrame, f[1][0] * perFrame, f[1][1] * perFrame, f[1][2] * perFrame);
			static uint32_t sb0[3];
			uint32_t sb[3];
			for (int t = 0; t < 3; t++) sb[t] = GXPC_StateBlockCalls[t] - sb0[t], sb0[t] = GXPC_StateBlockCalls[t];
			if (sb[0] + sb[1] + sb[2])
				fprintf(stderr, "[perf]   GX state resets per frame: %.1f written as blocks, %.1f checked against the game's calls, %.1f as the calls\n",
				        sb[0] * perFrame, sb[1] * perFrame, sb[2] * perFrame);
		}
		char bpTop[160], cpTop[120];
		top(GXPC_BpSame, bp0, 8, bpTop, sizeof bpTop);
		top(GXPC_CpSame, cp0, 6, cpTop, sizeof cpTop);
		if (all[0][0] + all[0][1] + all[0][2] + all[1][0] + all[1][1] + all[1][2])
		fprintf(stderr,
		        "[perf]   writes that changed nothing, per frame: direct BP %.0f of %.0f, CP %.0f of %.0f, XF words %.0f "
		        "of %.0f | in cached lists BP %.0f of %.0f, CP %.0f of %.0f, XF words %.0f of %.0f | direct BP by register"
		        "%s | CP%s\n",
		        same[0][0] * perFrame, all[0][0] * perFrame, same[0][1] * perFrame, all[0][1] * perFrame,
		        same[0][2] * perFrame, all[0][2] * perFrame, same[1][0] * perFrame, all[1][0] * perFrame,
		        same[1][1] * perFrame, all[1][1] * perFrame, same[1][2] * perFrame, all[1][2] * perFrame, bpTop, cpTop);
	}
	for (int i = 0; i < 4; i++) w0[i] += w[i];
	dlWaits0 = s_dlWaits;
	dlCopies0 = s_dlCopies;
	dlCopyBytes0 = s_dlCopyBytes;
	busy0 = busy;
	idle0 = idle;
}

// ---- frame / copies ---------------------------------------------------------------------------
// Called when a frame is complete (a display copy). Set by the 3DS side to present it.
typedef void (*FrameHook)(const Stats& frame, uint32_t frameNumber);
static FrameHook s_frameHook;

// Game side: the copy goes into the queue after the batch and the registers it needs. A display
// copy ends the game's frame: the arena is emptied here when due, and the game waits while the
// render thread is still a frame behind.
void executeCopy(uint32_t ctrl) {
	if (!s_ready) return;
	GX_ZONE(GZ_COPY);
	flushBatch();
	rcInit();
	emitState();
	const uint32_t size = uint32_t(sizeof(RecHdr) + sizeof(CopyRec) + 7) & ~7u;
	uint8_t* p = rcReserve(size);
	RecHdr* h = reinterpret_cast<RecHdr*>(p);
	h->type = RC_COPY;
	h->size = size;
	CopyRec* c = reinterpret_cast<CopyRec*>(p + sizeof(RecHdr));
	c->ctrl = ctrl;
	c->copyDest = g.copyDest;
	memcpy(c->gAcc, s_gAcc, sizeof c->gAcc);
	memset(s_gAcc, 0, sizeof s_gAcc);
	memcpy(c->gWait, s_gWait, sizeof c->gWait);
	c->qBytes = s_qBytes + size;
	c->qPeak = s_qPeak;
	c->qExt = s_qExt;
	s_qPeak = 0;
	rcCommit(size);
	if ((ctrl >> 14) & 1) {
		g_displayFrames++;
		s_gFrames++;
		if (s_streamOn) {  // the game thread may start its next frame
			s_sFramesDone.store(g_displayFrames, std::memory_order_release);
			pica_event_signal(EV_GAME);
		}
		// A new stage (GX3DS_NewStage): the display-list cache and the resident vertex pages start
		// over, here between two frames (kept, the stages left behind filled the heap).
		bool fresh = false;
		// Out of heap (main.cpp's out-of-memory handler gave its reserve back): the same, and the reserve
		// taken again.
		const bool relief = SMS3DS_MemReserveSpent && SMS3DS_MemReserveSpent();
		const bool newStage = s_newStage.load(std::memory_order_relaxed);
		if (newStage || relief) {
			const uint32_t n = GXPC_DlEntryCount(), kb = uint32_t(GXPC_DlCacheBytes() >> 10);
			if (GXPC_DlCacheClearNow()) {
				s_newStage.store(false);
				if (newStage) s_stageFrame.store(s_gFrames, std::memory_order_release);
				s_aresetDue = fresh = true;
				// The batch's own buffers too, when a big batch grew them (#222); small ones are kept.
				size_t batchKb = s_vdata.releaseHeap();
				if (!batchHasVertices() && s_idx.capacity() * sizeof(uint32_t) > (256u << 10)) {
					batchKb += s_idx.capacity() * sizeof(uint32_t);
					decltype(s_idx)().swap(s_idx);
				}
				fprintf(stderr, "[gx] %s: the display-list cache (%lu lists, %lu KB), the resident vertex pages (%lu KB) and "
				        "the batch's heap buffers (%lu KB) emptied\n", relief ? "out of heap" : "new stage", (unsigned long)n,
				        (unsigned long)kb, (unsigned long)(s_abytes >> 10), (unsigned long)(batchKb >> 10));
				if (relief && SMS3DS_MemReserveRestore) SMS3DS_MemReserveRestore();
				if (SMS3DS_HeapMapWalk) SMS3DS_HeapMapWalk(s_gFrames, "after the caches were emptied");
			}
		}
		arenaFrameEnd(fresh);
		if (s_rtCore >= 0) gameWaitFor(s_gWait[1], [] { return s_gFrames - s_rDone.load() <= 1; });
	}
}

// GX thread, at a token: the EFB windows the peeks of its callback want (peekRead), queued here
// in the frame, after the draws before the token.
static void peekQueue(uint16_t token) {
	if (!s_ready) return;
	for (int k = 0; k < kPeekKinds; k++) {
		if (s_peekWantToken[k].load(std::memory_order_relaxed) != token) continue;
		const uint64_t b = s_peekWantBox[k].load(std::memory_order_acquire);
		const int x0 = int(b & 0xFFFF), y0 = int((b >> 16) & 0xFFFF), x1 = int((b >> 32) & 0xFFFF), y1 = int(b >> 48);
		if (x1 < x0 || y1 < y0) continue;
		// The box and a margin (the points move between frames), in 8-pixel steps, at most kPeekMax
		// across (centred on the box when it is wider).
		auto span = [](int lo, int hi, int* o, int* n) {
			int w = std::min(kPeekMax, (hi - lo + 1 + 2 * kPeekMargin + 7) & ~7);
			int a = (lo + hi + 1) / 2 - w / 2;
			a = std::max(0, std::min(a, 1023 - w + 1));
			*o = a;
			*n = w;
		};
		int x, y, w, h;
		span(x0, x1, &x, &w);
		span(y0, y1, &y, &h);
		const uint32_t seq = ++s_peekSeq[k];
		PeekSlot& sl = s_peekSlot[k][seq % kPeekSlots];
		sl.done = 0;
		std::atomic_thread_fence(std::memory_order_release);
		sl.seq = seq;
		sl.x = int16_t(x), sl.y = int16_t(y), sl.w = int16_t(w), sl.h = int16_t(h);
		flushBatch();
		rcInit();
		emitState();
		const uint32_t size = uint32_t(sizeof(RecHdr) + sizeof(PeekRec) + 7) & ~7u;
		uint8_t* p = rcReserve(size);
		RecHdr* hd = reinterpret_cast<RecHdr*>(p);
		hd->type = RC_PEEK;
		hd->size = size;
		PeekRec* r = reinterpret_cast<PeekRec*>(p + sizeof(RecHdr));
		r->kind = uint8_t(k);
		r->slot = uint8_t(seq % kPeekSlots);
		r->token = token;
		r->seq = seq;
		r->x = int16_t(x), r->y = int16_t(y), r->w = int16_t(w), r->h = int16_t(h);
		rcCommit(size);
	}
}

// The HUD on the bottom screen (settings.txt hud_screen = bottom). The game thread marks where the HUD's
// draws start and end (decomp patch 3ds-0038, TGCConsole2::perform; SMS3DS_HudScreen), as a command in
// the stream (kStreamOpScreen, GXPC_StreamScreen); the GX thread ends its batch there and queues the
// switch (screenSwitch), and the render side draws what follows on the bottom screen's picture
// (pica_bottom_pass), the 640x448 GX pixels over its 320x240.
static bool s_hudBottom;
extern "C" void GXPC_StreamScreen(uint8_t bottom);  // gx_fifo.cpp (patch 0057)
extern "C" void GX3DS_SetHudScreen(int bottom) {
	s_hudBottom = bottom != 0;
	pica_set_hud_bottom(s_hudBottom);
}
// settings.txt touch_screen = off, in a stage (main.cpp): the HUD back on the top screen as the game drew
// it, nothing on the bottom one. On the game thread, as are the HUD's calls below.
static bool s_bottomOff;
extern "C" void GX3DS_SetBottomOff(int off) { s_bottomOff = off != 0; }
extern "C" int SMS3DS_HudAlways(void) { return s_hudBottom && !s_bottomOff; }  // decomp patch 3ds-0038: the HUD always shown
// The mode byte goes through the stream as is: pica_bottom_pass lists them (the HUD redrawn only
// where it changed: TGCConsole2's SMS3DS_DrawHud, decomp patch 3ds-0038).
extern "C" void SMS3DS_HudScreen(int mode) {
	if (s_hudBottom && !s_bottomOff) GXPC_StreamScreen(uint8_t(mode));
}
// The rectangles those modes use (read by the render side when it gets to them: a ring of 16), and
// whether the picture was cleared since (a frame without the HUD).
extern "C" int SMS3DS_HudRect(int slot, int x0, int y0, int x1, int y1) { return pica_bottom_rect(slot, x0, y0, x1, y1); }
extern "C" int SMS3DS_HudLost(void) { return pica_bottom_lost(); }
extern "C" int SMS3DS_HudRectsApart(int slotA, int slotB) { return pica_bottom_apart(slotA, slotB); }
// settings.txt hud_redraw: changes (default: the bottom screen's HUD redrawn only where it changed)
// or always (all of it every frame, as the top screen's).
static bool s_hudRedrawAlways;
extern "C" void GX3DS_SetHudRedraw(int always) {
	s_hudRedrawAlways = always != 0;
	pica_set_hud_cache(s_hudBottom && !s_hudRedrawAlways);
}
// (and all of it while the stage's map is under it: the map moves under the HUD, mapview_3ds.cpp)
extern "C" int SMS3DS_MapShown(void);
// (with a map under the HUD: only in its own layer, pica_set_hud_layer; without the layer, whole each frame)
extern "C" int SMS3DS_HudRedrawChanges(void) { return s_hudBottom && !s_bottomOff && !s_hudRedrawAlways && (!SMS3DS_MapShown() || pica_hud_layer()); }
// kStreamOpStageClear (GX3DS_StageClear): the game has freed the stage it leaves and has yet to load
// the next. Everything the renderer kept for the stage left behind goes here, in one step: the
// display-list cache, the batch's heap buffers and the resident vertex pages (after the render thread
// and the GPU are done with them), then the render thread's part (renderStageClear). What the next
// stage allocates then finds the heap as free as it gets, not holes between the last stage's leftovers.
void stageClear() {
	flushBatch();
	const uint32_t n = GXPC_DlEntryCount(), kb = uint32_t(GXPC_DlCacheBytes() >> 10);
	const bool dl = GXPC_DlCacheClearNow();
	size_t batchKb = s_vdata.releaseHeap();
	if (s_idx.capacity() * sizeof(uint32_t) > (256u << 10)) {
		batchKb += s_idx.capacity() * sizeof(uint32_t);
		decltype(s_idx)().swap(s_idx);
	}
	const uint32_t pagesKb = uint32_t(s_abytes >> 10);
	const size_t scratchKb = scratchRelease() >> 10;
	s_aresetDue = true;
	arenaFrameEnd(true);
	s_newStage.store(false);  // done here, not again at the next frame's end
	rcInit();
	const uint32_t size = uint32_t(sizeof(RecHdr) + 7) & ~7u;
	RecHdr* hd = reinterpret_cast<RecHdr*>(rcReserve(size));
	hd->type = RC_STAGECLEAR;
	hd->size = size;
	rcCommit(size);
	fprintf(stderr, "[gx] stage clear: the display-list cache (%lu lists, %lu KB%s), the resident vertex pages (%lu KB) and the "
	        "batch's heap buffers (%lu KB) emptied, the run reordering's scratch (%lu KB) freed\n", (unsigned long)n,
	        (unsigned long)kb, dl ? "" : ", NOT emptied: a list mid-replay", (unsigned long)pagesKb, (unsigned long)(batchKb >> 10),
	        (unsigned long)scratchKb);
}

void screenSwitch(uint8_t bottom) {
	if (batchHasVertices()) flushBatch();
	rcInit();
	emitState();
	const uint32_t size = uint32_t(sizeof(RecHdr) + 8 + 7) & ~7u;
	uint8_t* p = rcReserve(size);
	RecHdr* hd = reinterpret_cast<RecHdr*>(p);
	hd->type = RC_SCREEN;
	hd->size = size;
	p[sizeof(RecHdr)] = bottom;
	rcCommit(size);
}

// Render side: the window copied (depth as is, colour with its alpha in all four channels) and
// read back into the slot.
static void renderPeek(const uint8_t* body) {
	RZONE(RZ_PEEK);
	const PeekRec* r = reinterpret_cast<const PeekRec*>(body);
	mapPassEnd(true);
	static PicaTex* tex[kPeekKinds];
	static bool said[kPeekKinds];
	const float rx = r->x, ry = r->y, rw = r->w, rh = r->h, rowScale = efbRowScale();
	uint16_t tw, th;
	float win[4];
	pica_copy_tex_layout(rx, ry, rw, rh, 0, 1, rowScale, &tw, &th, win);
	PicaTex*& t = tex[r->kind];
	if (t && !pica_copy_tex_fits(t, tw, th, 0)) {
		pica_tex_free(t);
		t = nullptr;
	}
	if (!t) t = pica_copy_tex_create(tw, th, 0);
	if (!t) return;
	PeekSlot& sl = s_peekSlot[r->kind][r->slot];
	if (r->kind == 1) {
		pica_efb_depth_copy_to(t, win, rowScale);
		// Left raw: the game peeks a handful of points, decoded as it reads them (peekRead), rather
		// than every texel converted here (Sirena Beach's sun window: 128x112, ~2.7 ms a frame).
		pica_efb_readback_raw_z(t, sl.buf, kPeekBufZ, r->w, r->h, rx, ry, rw, rh, &sl.done, r->seq);
	} else {
		const bool noAlpha = (rs.bp[BP_PE_CONTROL] & 7) != 1;  // EFB alpha reads as 1 without it
		pica_efb_copy_to_ch(t, noAlpha, 3, win, rowScale);
		pica_efb_readback_flag(t, sl.buf, r->w, r->h, (r->w + 7) / 8, 3, rx, ry, rw, rh, &sl.done, r->seq);
	}
	if (!said[r->kind]) {
		said[r->kind] = true;
		fprintf(stderr, "[gx3ds] EFB peeks: token %u reads the %s, from a %dx%d window at %d,%d copied there\n",
		        unsigned(r->token), r->kind ? "depth" : "alpha", r->w, r->h, r->x, r->y);
	}
}

// Render side.
static void renderCopy(const CopyRec* cr) {
	RZONE(RZ_COPY);
	const uint32_t ctrl = cr->ctrl;
	rs.copyDest = cr->copyDest;
	s_rsGen++;  // (the EFB copies, which textures can be found among, change below)
	for (int i = 0; i < PERF_COUNT; i++) s_perfAcc[i] += cr->gAcc[i];
	memcpy(s_gWaitSeen, cr->gWait, sizeof s_gWaitSeen);
	s_qBytesSeen = cr->qBytes;
	s_qPeakWin = std::max(s_qPeakWin, cr->qPeak);
	s_qExtSeen = cr->qExt;
	if (s_tracing) {
		const uint32_t tl = rs.bp[BP_COPY_SRC_TL], wh = rs.bp[BP_COPY_SRC_WH];
		fprintf(tf(), "[trace] copy %s rect %u,%u %ux%u fmt %u clear %u (AR %04x GB %04x Z %06x) dest %p\n",
		        (ctrl >> 14) & 1 ? "DISPLAY" : "texture", tl & 0x3FF, (tl >> 10) & 0x3FF, (wh & 0x3FF) + 1,
		        ((wh >> 10) & 0x3FF) + 1, ((ctrl >> 3) & 1) << 3 | ((ctrl >> 4) & 7), (ctrl >> 11) & 1,
		        rs.bp[BP_CLEAR_AR] & 0xFFFF, rs.bp[BP_CLEAR_GB] & 0xFFFF, rs.bp[BP_CLEAR_Z] & 0xFFFFFF, rs.copyDest);
	}
	if ((ctrl >> 14) & 1) {  // a display copy ends the traced frame, or starts the armed one
		if (s_tracing) {
			s_tracing = false;
			fprintf(tf(), "[trace] end\n");
			if (s_traceFile) {
				fclose(s_traceFile);
				s_traceFile = nullptr;
				fprintf(stderr, "[trace] frame %u written to sdmc:/sms/trace-%u.txt\n", s_rFrames, s_traceNo);
			}
		} else if (s_traceArm) {
			s_traceArm = false;
			s_tracing = true;
			s_traceDraw = 0;
			s_traceDumped.clear();
			s_traceTexDumps = 0;
			char path[48];
			snprintf(path, sizeof path, "sdmc:/sms/trace-%u.txt", ++s_traceNo);
			s_traceFile = fopen(path, "w");
			if (!s_traceFile) fprintf(stderr, "[trace] cannot create %s: the trace goes to this log\n", path);
			fprintf(tf(), "[trace] begin frame %u\n", s_rFrames + 1);
		}
	}
	s_stats.copies++;
	bool disp = (ctrl >> 14) & 1;  // copy to the external frame buffer: the frame is done
	// A pass both eyes draw the same (segCopy): the right eye's copy left out, its clear kept. (Before
	// the bottom screen's early return, so both eyes count the same copies.)
	bool eyeShared = false;
	if (!disp) {
		const uint32_t f = ((ctrl >> 3) & 1) << 3 | ((ctrl >> 4) & 7);
		const bool map = f == 1 || (f >= 7 && f <= 10);
		eyeShared = segCopy(((ctrl >> 11) & 1) && !(s_skipColourCopies && !map));
	}
	// Stereo's right eye in a bottom screen pass: its copies left out, but not the display copy (a
	// HUD pass can end at the frame's end, without a switch back).
	if (s_eye == 1 && s_eyeSkipBot) {
		if (!disp) return;
		s_eyeSkipBot = false;
	}
	bool clear = (ctrl >> 11) & 1;
	bool leftOut = false;  // a colour copy, and its clear, left out (GX3DS_SetSkipColourCopies)
	bool skipMap = false;  // a map's copy left out, its clear kept (see s_mapSkipped)
	if (disp) mapPassEnd(true);  // a map pass the frame ended without its copy
	if (!disp) {
		s_texCopies++;
		s_afterTexCopy = true;
		{  // this copy, for the next frame's map passes; a map pass not ended by it ends here
			const uint32_t tl = rs.bp[BP_COPY_SRC_TL], wh = rs.bp[BP_COPY_SRC_WH];
			const uint32_t f = ((ctrl >> 3) & 1) << 3 | ((ctrl >> 4) & 7);
			// Not A8 (7): the game's A8 copies are not maps but screens the GPU alone reads (Sirena's
			// Phantamanta shadow, 640x448; the bath water). As one, Sirena's started a pass at the
			// first full-screen draw after the copy before it, and everything until its own, the heat haze among it,
			// was drawn at 512x256's scale on a smaller render_size: the haze's picture came back
			// enlarged over the scene, doubled.
			const MapCopySeen m{int(tl & 0x3FF), int((tl >> 10) & 0x3FF), int(wh & 0x3FF) + 1, int((wh >> 10) & 0x3FF) + 1,
			                    f == 1 || (f >= 8 && f <= 10)};
			if (s_mapOn && (!m.exact || m.x != s_mapX0 || m.y != s_mapY0 || m.x + m.w != s_mapX1 || m.y + m.h != s_mapY1))
				mapPassEnd(true);
			const MapCopySeen* p = s_mapCurN < s_mapPrevN ? &s_mapPrev[s_mapCurN] : nullptr;
			const bool predicted = p && p->exact && p->x == m.x && p->y == m.y && p->w == m.w && p->h == m.h;
			// A map's copy that came where none was the frame before (a stage's first frame): its pass
			// was drawn at render_size's scale, and read back it would leave the map that coarse for
			// good (each frame draws the last copy back). Left out: the map stays as it was in memory,
			// which this frame's draws then read, and only this frame's stamps are lost. (Predicted but
			// not drawn as one, its scissor not the copy's rectangle: copied as before.)
			skipMap = s_mapPassesOn && m.exact && !s_mapOn && !predicted;
			if (skipMap) s_mapSkipped++;
			if (s_mapCurN < kMapCopies) s_mapCur[s_mapCurN] = m;
			s_mapCurN++;
		}
		// A goop layer done on the CPU (#283) still copies, to GX3DS_GoopCopySkip: its place among the
		// frame's copies kept (map passes are told by that order), nothing else done.
		if (rs.copyDest == s_goopSkip) {
			mapPassEnd(false);
			return;
		}
		const void* d = rs.copyDest;
		// BP 0x49: top-left (x, y), 0x4A: size - 1 (w, h), in EFB pixels.
		const uint32_t tl = rs.bp[BP_COPY_SRC_TL], wh = rs.bp[BP_COPY_SRC_WH];
		const float rx = float(tl & 0x3FF), ry = float((tl >> 10) & 0x3FF);
		const float rw = float((wh & 0x3FF) + 1), rh = float(((wh >> 10) & 0x3FF) + 1);
		const uint32_t cfmt = ((ctrl >> 3) & 1) << 3 | ((ctrl >> 4) & 7);
		const bool half = (ctrl >> 9) & 1;
		// One-byte formats are maps the game draws back and copies again (the goop): texel for texel.
		const bool exact = cfmt == 1 || (cfmt >= 7 && cfmt <= 10);
		leftOut = s_skipColourCopies && !exact;
		uint16_t tw, th;
		float win[4];
		const float rowScale = efbRowScale();
		pica_copy_tex_layout(rx, ry, rw, rh, half, exact, rowScale, &tw, &th, win);
		const int rgb565 = cfmt == 4;  // RGB565: no alpha to keep
		EfbCopy* c = d ? findEfbCopy(d) : nullptr;
		if (skipMap && c) {  // draws read the map's memory instead
			pica_tex_free(c->tex);
			s_efbMaskOk = false, s_efbCopies.erase(s_efbCopies.begin() + (c - s_efbCopies.data()));
			c = nullptr;
		}
		// Another size or format than its last copy: a new texture. Not for a copy that is not a map
		// while its texture has the format and at least half the size: that holds the copy's window
		// as well (finer or coarser), and making the texture again each time the size changed, with
		// VRAM short, lost the copy on some frames and not others (issue #1: the water's and FLUDD's
		// screen copy flickered). A coarser one tries for its own size every 2 s.
		if (c && !pica_copy_tex_fits(c->tex, tw, th, rgb565)) {
			if (exact || !pica_copy_tex_at_least(c->tex, tw / 2, th / 2, rgb565)) {
				pica_tex_free(c->tex);
				s_efbMaskOk = false, s_efbCopies.erase(s_efbCopies.begin() + (c - s_efbCopies.data()));
				c = nullptr;
			} else if (!pica_copy_tex_at_least(c->tex, tw, th, rgb565) && s_rFrames - c->triedFrame >= 60) {
				c->triedFrame = s_rFrames;
				if (PicaTex* t = pica_copy_tex_try(tw, th, rgb565)) {
					pica_tex_free(c->tex);
					c->tex = t;
					c->reduced = false;
				}
			}
		}
		if (d && !c && !skipMap) {
			// The least recently sampled copy other than a map (exact) first, else any (-1: none).
			auto victim = [&](bool mapsToo) {
				int v = -1;
				for (size_t i = 0; i < s_efbCopies.size(); i++) {
					const uint32_t f = s_efbCopies[i].fmt;
					const bool map = f == 1 || (f >= 7 && f <= 10);
					if ((!map || mapsToo) && (v < 0 || s_efbCopies[i].usedFrame < s_efbCopies[size_t(v)].usedFrame)) v = int(i);
				}
				return v;
			};
			if (s_efbCopies.size() >= kMaxEfbCopies) {  // replace the least recently sampled
				int v = victim(false);
				if (v < 0) v = victim(true);
				pica_tex_free(s_efbCopies[size_t(v)].tex);
				s_efbMaskOk = false, s_efbCopies.erase(s_efbCopies.begin() + v);
			}
			// (a map: a channel of a texture shared with maps of its size, goop_pack)
			auto create = [&] { return exact ? pica_copy_tex_create_map(tw, th) : pica_copy_tex_create(tw, th, rgb565); };
			PicaTex* t = create();
			// No VRAM for a map's copy (a goop map, drawn back and copied every frame): the other
			// copies give way, least recently sampled first (they are made again when copied next).
			while (!t && exact) {
				const int v = victim(false);
				if (v < 0) break;
				pica_tex_free(s_efbCopies[size_t(v)].tex);
				s_efbMaskOk = false, s_efbCopies.erase(s_efbCopies.begin() + v);
				t = create();
				if (t) logCopyOnce(d, "no VRAM for a map's copy: other copies gave way", tw, th);
			}
			// No VRAM for it at its size (the copy arena full, the scene's textures in VRAM): at half the
			// size, which samples the same (the texture holds the copy's window, whatever its size), only
			// coarser. Without one, draws read the destination's memory, which nothing wrote: on a
			// console whatever the heap held (Sirena Beach's Phantamanta tints the screen through its
			// 640x448 alpha copy, the fourth copy of the frame: manta-coloured noise everywhere). Not a
			// map: its copy must hold its texels as they are (halved, a goop map read back and drawn
			// again shrank, and its goop moved: Pianta Village, the Bowser fight).
			bool reduced = false;
			if (!t && !exact && tw >= 16 && th >= 16) {
				t = pica_copy_tex_create(tw / 2, th / 2, rgb565);
				reduced = t != nullptr;
				if (reduced) logCopyOnce(d, "no VRAM at its size: a texture of half the size", tw, th);
			}
			if (t) {
				s_efbMaskOk = false, s_efbCopies.push_back(EfbCopy{d, t, 0, 0, 0, 0, {0, 0, 1, 1}, s_rFrames, 0, 0, reduced, s_rFrames});
				c = &s_efbCopies.back();
			} else if (!exact) {  // a map keeps its memory as the last readback left it
				lostCopy(d, cfmt, half, rw, rh, tw, th);
			}
		}
		if (c) {
			c->copiedFrame = s_rFrames;
			c->x = rx;
			c->y = ry;
			c->w = rw;
			c->h = rh;
			memcpy(c->win, win, sizeof win);
			// A goop map's copy the same as its last (mapSame): its texture and memory hold it already.
			const bool readsBack = cfmt == 1 || (cfmt >= 8 && cfmt <= 10);
			const bool same = readsBack && !leftOut && !eyeShared && !pica_gpu_test_seen() && !goopNativeFor(d) && mapSame(d, c, ctrl, rowScale);
			if (!same && !eyeShared) c->clock = writeClock();
			// Alpha reads as 1 when the EFB format has none (anything but RGBA6_Z24, as sms-pc-port's
			// copy) or the copy's texture format has none (RGB565: a GX texture of it decodes alpha 1).
			const uint32_t pix = rs.bp[BP_PE_CONTROL] & 7;
			c->fmt = cfmt;
			// A frame a GPU test may have touched (profile runs): a map's copy is left out, so the
			// map stays as before the test (the goop map is drawn from its last copy, then copied).
			const bool keep = (exact && pica_gpu_test_seen()) || eyeShared;
			// A Z copy as Z24X8 (Bowser's hot tub: the water's height field is drawn as depth and
			// copied, and the CPU reads it to shape the water and float what is on it): from the
			// depth buffer, read back to memory.
			const bool zcopy = pix == 3 && cfmt == 6 && !leftOut && !eyeShared;
			if (zcopy) {
				RZONE(RZ_COPY_GPU);
				pica_efb_depth_copy_to(c->tex, c->win, rowScale);
				const int dw = half ? int(c->w) / 2 : int(c->w), dh = half ? int(c->h) / 2 : int(c->h);
				PICA_RZONE(RZ_READBACK);
				if (s_eye != 1) pica_efb_readback(c->tex, const_cast<void*>(d), dw, dh, (dw + 3) / 4, 6, c->x, c->y, c->w, c->h);
			} else if (!keep && !leftOut && !same) {
				PerfScope ps(PERF_COPY);
				RZONE(RZ_COPY_GPU);
				// One-channel formats read back with that channel in all four (R8 and I8 as I8),
				// RA4 / RA8 with red as the intensity.
				const int rep = cfmt == 0 || cfmt == 1 || cfmt == 8 ? 0 : cfmt == 7 ? 3 : cfmt == 9 ? 1 : cfmt == 10 ? 2
				                : cfmt == 2 || cfmt == 3 ? 5 : -1;
				pica_efb_copy_to_ch(c->tex, pix != 1 || cfmt == 4, rep, c->win, rowScale);
			}
			// One-byte formats (I8, R8, G8, B8) go back to memory too: the CPU may read them (the goop
			// map, TPollutionLayer::isPolluted). Not A8: the game's two A8 copies (Sirena Beach's
			// Phantamanta shadow, 640x448 every frame, and the bath water) only feed the GPU, and
			// converting the manta's took the render thread ~5 ms a frame on a console.
			if (!keep && !zcopy && !same && readsBack && s_eye != 1) {
				RZONE(RZ_READBACK);
				const bool intensity = ((ctrl >> 15) & 3) == 3;
				const int dw = half ? int(c->w) / 2 : int(c->w), dh = half ? int(c->h) / 2 : int(c->h);
				const int chan = cfmt == 7 ? 3 : cfmt == 9 ? 1 : cfmt == 10 ? 2 : cfmt == 1 && intensity ? 4 : 0;
				// Tiles a row from the copy's width (BP_COPY_STRIDE holds bytes a texel row in sms-pc-port's
				// front half, not the hardware's 32-byte tile units).
				mdForCopy(d);
				if (GoopNative* n = goopNativeFor(d)) {  // #283: into the map's own buffer, in its layout
					pica_efb_readback_native(int(n->w), int(n->h));
					pica_efb_readback(c->tex, n->data, dw, dh, (dw + 7) / 8, chan, c->x, c->y, c->w, c->h);
				} else {
				pica_efb_readback(c->tex, const_cast<void*>(d), dw, dh, (dw + 7) / 8, chan, c->x, c->y, c->w, c->h);
				pica_efb_readback_tag(d, s_rFrames);
				// readback_tiles (#79): converted only where the map changed, unless the game wrote its
				// memory since the last readback (a new stage sets the map up again; readbacks write it
				// unstamped). Unknown, or no stamps to go by: whole.
				{
					struct RbClock { const void* dest; uint32_t clock; };
					static RbClock s_rbClock[16];
					static uint32_t s_rbClockNext;
					const size_t bytes = size_t((dh + 3) / 4) * size_t((dw + 7) / 8) * 32;
					RbClock* k = nullptr;
					for (RbClock& e : s_rbClock)
						if (e.dest == d) k = &e;
					if (!k || !unwrittenSince(d, bytes, k->clock)) pica_efb_readback_full(d);
					if (!k) {
						k = &s_rbClock[s_rbClockNext++ % 16];
						k->dest = d;
					}
					k->clock = writeClock();
				}
				}
			}
			logCopyKind(c, ctrl, pix);
		}
		if (s_tracing)
			fprintf(tf(), "[trace]   copy to %p: %s (%ux%u texture, %u copies kept)\n", d,
			        c ? (pica_tex_where(c->tex), "kept as a copy texture") : d ? "NO COPY TEXTURE (draws read the memory)" : "no destination",
			        unsigned(tw), unsigned(th), unsigned(s_efbCopies.size()));
	}
	if (clear || disp) {
		// BP 0x4F: A<<8|R, 0x50: G<<8|B, 0x51: 24-bit Z.
		uint32_t ar = rs.bp[BP_CLEAR_AR], gb = rs.bp[BP_CLEAR_GB];
		uint32_t rgba = ((ar & 0xFF) << 24) | (((gb >> 8) & 0xFF) << 16) | ((gb & 0xFF) << 8) | ((ar >> 8) & 0xFF);
		if (disp && s_eye == 0) {  // stereo: the left eye on the screen, the right eye drawn next
			PICA_RZONE(RZ_PRESENT);
			pica_present_left();
			pica_clear(s_frameClearRgba, s_frameClearZ);  // as the left eye's frame began
			mapPassEnd(false);
			s_eyeRewind = true;
			return;
		}
		if (disp) {
			{
				PerfScope ps(PERF_PRESENT);
				RZONE(RZ_PRESENT);
				const uint32_t fr = s_rFrames + 1, from = s_hideFrom.load(std::memory_order_acquire);
				pica_present_hide(fr >= from && fr <= s_hideTo.load(std::memory_order_relaxed));
				pica_present();
			}
			perfFrameEnd();
		}
		// The display copy's clear applies to the next frame.
		if (disp) {  // what the next frame starts from (stereo: the right eye's start)
			s_frameCleared = clear;
			s_frameClearRgba = rgba, s_frameClearZ = rs.bp[BP_CLEAR_Z] & 0xFFFFFF;
		}
		if (clear && disp) {
			pica_clear(rgba, rs.bp[BP_CLEAR_Z] & 0xFFFFFF);
		} else if (clear && !leftOut) {  // a texture copy clears its source rectangle only
			const uint32_t tl = rs.bp[BP_COPY_SRC_TL], wh = rs.bp[BP_COPY_SRC_WH];
			const float rows = efbRowScale();
			pica_clear_rect(float(tl & 0x3FF), float((tl >> 10) & 0x3FF) / rows, float((wh & 0x3FF) + 1),
			                float(((wh >> 10) & 0x3FF) + 1) / rows, rgba, rs.bp[BP_CLEAR_Z] & 0xFFFFFF);
		}
	}
	mapPassEnd(false);  // its copy (and clear) done
	if (disp) {  // this frame's copies, for the next frame's map passes
		const uint32_t n = std::min(s_mapCurN, kMapCopies);
		memcpy(s_mapPrev, s_mapCur, n * sizeof s_mapCur[0]);
		s_mapPrevN = n;
		s_mapCurN = 0;
	}
	if (disp) {
		s_frameStart = true;
		s_eye = -1;
		s_onBottom = false;
		s_rFrames++;
		s_rDone.store(s_rFrames);
		const uint32_t sf = s_stageFrame.load(std::memory_order_acquire);
		if (sf && s_rFrames >= sf) {  // the frame the new stage was found at (its index sf - 1) drawn
			s_stageFrame.store(0, std::memory_order_relaxed);
			stageSweep(sf - 1, "the new stage's first frame");
			if (SMS3DS_HeapMapWalk) SMS3DS_HeapMapWalk(s_rFrames, "after the new stage's first-frame texture sweep");
			s_stageLate = s_rFrames + kStageLateFrames;
			s_stageLateFrom = sf;
		} else if (s_stageLate && s_rFrames >= s_stageLate) {
			s_stageLate = 0;
			stageSweep(s_stageLateFrom, "2 s on");
		}
		movieFreeRetired();
		s_stats.frames++;
		s_stats.batches += s_frame.batches;
		s_stats.vertices += s_frame.vertices;
		s_stats.triangles += s_frame.triangles;
		s_stats.lines += s_frame.lines;
		s_stats.points += s_frame.points;
		if (s_frameHook) s_frameHook(s_frame, s_rFrames);
		memset(&s_frame, 0, sizeof s_frame);
		s_lastBefore = s_drawsBeforeCopy;
		s_lastAfter = s_drawsAfterCopy;
		s_lastCopies = s_texCopies;
		s_drawsBeforeCopy = s_drawsAfterCopy = s_texCopies = 0;
		s_afterTexCopy = false;
	}
}

void markXfMemDirty() {}
void textureInvalidateAll() {}
void textureInvalidateRange(const void*, uint32_t) {}
void textureCpuWrote(const void*, uint32_t) {}
unsigned efbCopyLookup(const void*, int*, int*) { return 0; }
// Pixel metrics (GXClearPixMetric, GXReadPixMetric): pixMetricCount below; the read is what that
// counted (with each draw-sync token: pixMetricToken).
void pixMetricClear() {
	s_pmCount = s_pmTris = 0;
	s_pmActive = true;
}
uint32_t pixMetricRead() {
	if (s_pmInToken) return s_pmTokenValue;
	s_pmActive = false;
	return s_pmCount + 4 * s_pmTris;
}
bool rendererReady() { return s_ready; }
float efbScale() { return 1.0f; }

// settings.txt long_frame_ms (#83): a [long] line for each presented frame that took longer, with
// that frame's own share of what the [perf] lines average over 60, so single hitches show and what
// they spent their time on. 0 (the default) is off. At most kLongPerWindow lines each 60 frames, so
// a stage load does not flood the log.
static uint32_t s_longFrameMs;
extern "C" volatile uint64_t SMS3DS_MapIoTicks, SMS3DS_MapIoBytes;  // (mapview_3ds.cpp's loader: part of the files)
static void longFrameCheck(uint64_t now) {
	// The threads' busy time as the frame less their idle time: credited busy time comes in lumps (the
	// render thread's per pass over its queue, the GX thread's when it next goes idle), idle time
	// does not. This runs on the render thread, whose idle up to now is all credited; the GX
	// thread's counts an idle stretch still going up to now.
	static uint64_t last, s0, r0, w0, m0, io0, iob0, mio0, miob0;
	static double gpu0;
	static uint32_t up0, cp0, rb0, frame, printed, unprinted, windowEnd;
	frame++;
	if (!s_longFrameMs) {
		last = 0;
		return;
	}
	const uint64_t since = s_sIdleSince.load(std::memory_order_relaxed);
	const uint64_t s = s_sIdle.load(std::memory_order_relaxed) + (since && now > since ? now - since : 0);
	const uint64_t r = s_rIdle;
	const uint64_t w = pica_wait_ticks();
	const uint64_t m = GX3DS_MainBusyTicks, io = SMS3DS_IoTicks, iob = SMS3DS_IoBytes;
	const uint64_t mio = SMS3DS_MapIoTicks, miob = SMS3DS_MapIoBytes;
	const double gpu = pica_gpu_ms_sum();
	const uint32_t up = s_texUploads, cp = pica_copies(), rb = pica_readbacks();
	if (last) {
		const double ms = double(now - last) / kTicksPerMs;
		if (frame >= windowEnd) {
			if (unprinted)
				fprintf(stderr, "[long] %u more frames over %u ms in the last 60 not logged\n", unprinted, s_longFrameMs);
			windowEnd = frame + 60;
			printed = unprinted = 0;
		}
		static const uint32_t kLongPerWindow = 10;
		if (ms > s_longFrameMs && printed++ < kLongPerWindow) {
			auto tm = [](uint64_t t) { return double(t) / kTicksPerMs; };
			auto busy = [&](uint64_t idle) { return idle >= now - last ? 0.0 : tm(now - last - idle); };
			fprintf(stderr,
			        "[long] presented frame %u: %.1f ms | busy: GX thread %.1f, render thread %.1f (of it waiting "
			        "for the GPU %.1f), main thread %.1f | GPU %.1f | files %.1f ms, %llu KB read and written (of "
			        "them the map's %.1f ms, %llu KB) | %u texture uploads, %u VRAM copies, %u readbacks\n",
			        frame, ms, busy(s - s0), busy(r - r0), tm(w - w0), tm(m - m0), gpu - gpu0,
			        tm(io - io0), (unsigned long long)((iob - iob0) >> 10), tm(mio - mio0),
			        (unsigned long long)((miob - miob0) >> 10), up - up0, cp - cp0, rb - rb0);
		} else if (ms > s_longFrameMs) {
			unprinted++;
		}
	}
	last = now, s0 = s, r0 = r, w0 = w, m0 = m, io0 = io, iob0 = iob, mio0 = mio, miob0 = miob, gpu0 = gpu;
	up0 = up, cp0 = cp, rb0 = rb;
}

}  // namespace gx

// ---- C interface -------------------------------------------------------------------------------
extern "C" {

// GXInit calls this when the renderer is not ready; the 3DS side normally calls it first.
int GXPC_InitAuto(int) {
	if (!gx::s_ready) {
		gx::resetState();
		gx::s_ready = true;
		gx::streamStart();
	}
	return 1;
}

// Streamed GX, game thread (gx_api.cpp): a display copy was sent; waits until the GX thread has
// finished the frame. The GX thread reads the game's memory as it parses (vertex arrays, matrices
// for indexed loads, display lists), and the game refills some of it in place each frame (the
// water's, for one), as the console allows: its CPU waits for the GPU at each frame's end. Letting
// the game simulate the next frame while the GX thread was still a frame behind made those draws
// read the next frame's data (flicker and ghost copies in Delfino Plaza, worse once the write
// filter sped both threads up). It costs Delfino Plaza about 1 ms a frame.
void GXPC_StreamFrameEnd(void) {
	gx::GXPC_StreamFlush();
	const uint32_t sent = ++gx::s_sFramesSent;
	gx::SMS3DS_TimelineEvent(5, 0);
	gx::streamWait(gx::s_sWait[1], [sent] { return int32_t(sent - gx::s_sFramesDone.load(std::memory_order_acquire)) <= 0; });
	gx::SMS3DS_TimelineEvent(6, 0);
}
// ... a display list was called through the stream by address (GXCallDisplayList).
void GXPC_StreamNoteDL(const void* list, uint32_t nbytes) { gx::streamNoteDL(list, nbytes); }
// ... GXCallDisplayList: 1 when the call should carry a copy of the list (one the game rewrites).
int GXPC_StreamCopyDL(const void* list, uint32_t nbytes) { return gx::streamCopyList(list, nbytes); }
// The game is about to write a display list (GD; linked with --wrap=GDInitGDLObj): waits while
// the GX thread has yet to read a call of it by address; its calls go as copies from then on.
void __real_GDInitGDLObj(void* dl, void* start, uint32_t length);
void __wrap_GDInitGDLObj(void* dl, void* start, uint32_t length) {
	gx::streamBeforeWrite(start, length);
	gx::streamNoteRewrite(start, length);
	__real_GDInitGDLObj(dl, start, length);
}
// ... waits until the GX thread has run every command sent (GXInit: the registers start over).
void GXPC_StreamDrain(void) {
	if (!gx::s_streamOn) return;
	gx::GXPC_StreamFlush();
	const uint32_t h = gx::s_sHead.load();
	gx::streamWait(gx::s_sWait[2], [h] { return gx::s_sTail.load(std::memory_order_acquire) == h; });
}
// Off before the first frame: GX runs on the game thread (no GX thread).
void GX3DS_SetGxThread(int on) { gx::s_gxWanted = on != 0; }
void GX3DS_SetPerfTimers(int on) { gx::s_perfTimers = on != 0; }  // settings.txt perf_timers
void GX3DS_SetGxPoll(int on) { gx::s_gxPoll = on != 0; }  // settings.txt gx_poll
void GX3DS_SetRenderQueueKB(int kb) {  // settings.txt render_queue_kb, before the first frame
	uint32_t cap = 1u << 20;
	while (cap < uint32_t(kb) << 10 && cap < (8u << 20)) cap <<= 1;
	gx::s_ringWant = cap;
}
void GX3DS_SetQueueKB(int kb) {  // settings.txt gx_queue_kb, before GXInit
	const int chunk = std::min(std::max(kb / int(gx::kStreamChunks), 8), 64);
	gx::s_sChunkBytes = uint32_t(chunk) << 10;
}
void GX3DS_SetGamePoll(int on) { gx::s_gamePoll = on != 0; }
void GX3DS_SetSkipColourCopies(int on) { gx::s_skipColourCopies = on != 0; }
void GX3DS_SetLightMode(int mode) { gx::s_lightMode = mode; }
// The game thread, between freeing the stage it leaves and loading the next (decomp patch 3ds-0077,
// TApplication::proc): the renderer's caches of the stage left behind emptied (stageClear), waited
// for. Without the GX thread (before the first frame) the next frame's end does it, as GX3DS_NewStage.
void GX3DS_StageClear(void) {
	gx::s_pmStage.fetch_add(1);
	gx::s_gnStage.fetch_add(1);
	gx::goopNativeStageClear();
	pica_readback_new_stage();
	pica_vram_new_stage();
	if (!gx::s_streamOn) {
		gx::s_newStage.store(true);
		return;
	}
	const uint32_t want = gx::s_stageClears.load() + 1;
	const uint64_t kMs = 268112;  // system ticks a millisecond
	const uint64_t t0 = gx::svcGetSystemTick();
	gx::GXPC_StreamOp(gx::kStreamOpStageClear, nullptr, 0);
	gx::GXPC_StreamFlush();
	while (gx::s_stageClears.load(std::memory_order_acquire) < want) {
		if (gx::svcGetSystemTick() - t0 > 5000 * kMs) {
			fprintf(stderr, "[gx] stage clear: not done after 5 s, the game goes on\n");
			return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	fprintf(stderr, "[gx] stage clear: done in %lu ms\n", (unsigned long)((gx::svcGetSystemTick() - t0) / kMs));
}
void GX3DS_NewStage(void) {
	gx::s_newStage.store(true);
	gx::s_pmStage.fetch_add(1);
	gx::s_gnStage.fetch_add(1);
	pica_readback_new_stage();
	pica_vram_new_stage();
}
void GX3DS_SetSkipTev(unsigned id, unsigned to) {
	gx::s_skipTev = id;
	gx::s_skipTevTo = to > id ? to : id;
}
// The game thread's waits for the GX thread so far (ticks): a free chunk, the frame's end, a drain,
// a list rewrite (the profiler's game-thread work without phase timers).
uint64_t GX3DS_GameWaitTicks(void) {
	uint64_t t = 0;
	for (int i = 0; i < 4; i++) t += gx::s_sWait[i].load(std::memory_order_relaxed);
	return t;
}
int GX3DS_GxPoll(void) { return gx::s_gxPoll; }
void GX3DS_SetDrawStateCheck(int on) {  // settings.txt draw_state_check
	gx::s_fpCheck = on != 0;
	gx::GXPC_FastListCheck = on != 0;
}
void GX3DS_SetListCopies(int on) { gx::s_dlCopyOn = on != 0; }

// 0: material, 1: debug colours, 2: opaque (material colours, no blending or alpha test).
void GX3DS_TraceNextFrame(void) {
	gx::s_traceArm = true;
	fprintf(stderr, "[trace] armed: the next frame goes to sdmc:/sms/trace-%u.txt\n", gx::s_traceNo + 1);
}
void GX3DS_TraceState(int out[2]) {
	out[0] = gx::s_traceArm || gx::s_tracing;
	out[1] = int(gx::s_traceNo) - (gx::s_tracing ? 1 : 0);
}

void GX3DS_SetGpuTransform(int on) { gx::s_gpuTransform = on != 0; }
// Off before the first frame: the renderer draws on the game thread (no render thread).
void GX3DS_SetRenderThread(int on) { gx::s_rtWanted = on != 0; }
void GX3DS_SetDropDraws(int on) { gx::s_dropDraws.store(on != 0); }
// Compact rings (profile runs): bit 0 the stream's buffers, lowest free first; bit 1 the render
// queue started again at its beginning when the render thread has caught up.
void GX3DS_SetCompactRings(int mask) {
	gx::s_sCompact.store((mask & 1) != 0);
	gx::s_qCompact.store((mask & 2) != 0);
}
// Since the last call: the stream buffers taken (how many), the furthest into the render queue a
// record reached (bytes).
void GX3DS_RingStats(uint32_t out[2]) {
	out[0] = uint32_t(__builtin_popcount(gx::s_sUsed));
	out[1] = gx::s_qSpan;
	gx::s_sUsed = 0;
	gx::s_qSpan = 0;
}
// Native J3D's verify mode: differences the render thread has found so far.
uint32_t GX3DS_J3DSigBad(void) { return uint32_t(gx::s_j3dSigBad); }
// The GX thread's and the render thread's busy time so far, in ticks (profile runs).
void GX3DS_ThreadTicks(uint64_t out[2]) {
	out[0] = gx::s_sBusy.load();
	out[1] = gx::s_rBusy;
}
void GX3DS_SetVerboseLog(int on) { gx::s_verbose = on != 0; }
void GX3DS_SetLongFrameMs(int ms) { gx::s_longFrameMs = ms > 0 ? uint32_t(ms) : 0; }
int GX3DS_GetGpuTransform(void) { return gx::s_gpuTransform ? 1 : 0; }
// Batches drawn on the GPU and the CPU path so far.
void GX3DS_GetPathStats(uint32_t out[2]) {
	out[0] = gx::s_gpuBatches;
	out[1] = gx::s_cpuBatches;
}

// os_core.cpp's cache operations (DCFlushRange, DCStoreRange, ...) report CPU writes here (a weak
// reference sms-pc-port's GL renderer defines): stamp the pages, so the texture cache rehashes
// only what the game rewrote.
void GXPC_InvalidateRange(const void* p, uint32_t n) { gx::memoryWritten(p, n); }

// Averages over the last profiler window, in ms: tex, tev, xform, submit, copy, present, frame,
// other; then batches and vertices per frame.
void GX3DS_GetPerf(float out[11]) {
	// tex, tev, xform, submit, copy, present, frame, other, batches, verts, decode
	for (int i = 0; i < 6; i++) out[i] = gx::s_perfAvgMs[i];
	out[6] = gx::s_perfAvgMs[gx::PERF_COUNT];
	out[7] = gx::s_perfAvgMs[gx::PERF_COUNT + 1];
	out[8] = gx::s_perfAvgBatches;
	out[9] = gx::s_perfAvgVerts;
	out[10] = gx::s_perfAvgMs[gx::PERF_DECODE];
}

void GX3DS_SetDebugColors(int mode) {
	gx::s_debugColors = mode == 1;
	gx::s_opaque = mode == 2 ? 1 : mode == 3 ? 2 : 0;
}
int GX3DS_GetDebugColors(void) { return gx::s_debugColors ? 1 : gx::s_opaque ? gx::s_opaque + 1 : 0; }

// Last frame: triangle draws before its first EFB-to-texture copy, after it, and the copies.
// Texture uploads so far, cache bytes, draws skipped for sampling an EFB copy.
void GX3DS_GetTexStats(uint32_t out[3]) {
	out[0] = gx::s_texUploads;
	out[1] = gx::s_texBytes;
	out[2] = gx::s_copyTexDraws;
}

void GX3DS_GetCopyStats(uint32_t out[3]) {
	out[0] = gx::s_lastBefore;
	out[1] = gx::s_lastAfter;
	out[2] = gx::s_lastCopies;
}

void GX3DS_SetFrameHook(void (*hook)(const void* frameStats, uint32_t frameNumber)) {
	gx::s_frameHook = reinterpret_cast<gx::FrameHook>(hook);
}

// frames, batches, vertices, triangles, lines, points, copies (all frames so far)
void GX3DS_GetStats(uint32_t out[7]) {
	out[0] = gx::s_stats.frames;
	out[1] = gx::s_stats.batches;
	out[2] = gx::s_stats.vertices;
	out[3] = gx::s_stats.triangles;
	out[4] = gx::s_stats.lines;
	out[5] = gx::s_stats.points;
	out[6] = gx::s_stats.copies;
}

}  // extern "C"

// slab_alloc.h: the hash tables' nodes, in 64 KB slabs of their own.
extern "C" {  // libctru (as declared in namespace gx above)
void LightLock_Lock(int32_t* lock);
void LightLock_Unlock(int32_t* lock);
}
namespace slab {
namespace {
int32_t s_lock = 1;  // LightLock (libctru), unlocked
void* s_free[kClasses];
uint8_t* s_cur;   // the slab being carved
size_t s_left;    // bytes left in it
size_t s_slabs;
struct Guard {
	Guard() { ::LightLock_Lock(&s_lock); }
	~Guard() { ::LightLock_Unlock(&s_lock); }
};
}  // namespace
// Up to 512 bytes: malloc, which takes them from the small blocks' region (smallheap_3ds.cpp, #222): its
// pages sit at the heap's bottom, where this file's 64 KB slabs, never given back, sat between the
// stages' big blocks and held the holes beside them apart. The slabs keep the larger sizes.
static const size_t kToRegion = 512;
void* alloc(size_t bytes) {
	if (bytes <= kToRegion) return malloc(bytes ? bytes : 1);
	const size_t c = (bytes + kStep - 1) / kStep - (bytes ? 1 : 0);
	const size_t sz = (c + 1) * kStep;
	Guard g;
	if (void* p = s_free[c]) {
		s_free[c] = *static_cast<void**>(p);
		return p;
	}
	if (s_left < sz) {
		s_cur = static_cast<uint8_t*>(malloc(kSlabBytes));
		if (!s_cur) {
			s_left = 0;
			return nullptr;
		}
		s_left = kSlabBytes;
		s_slabs++;
	}
	void* p = s_cur;
	s_cur += sz;
	s_left -= sz;
	return p;
}
void release(void* p, size_t bytes) {
	if (!p) return;
	if (bytes <= kToRegion) {
		free(p);
		return;
	}
	const size_t c = (bytes + kStep - 1) / kStep - (bytes ? 1 : 0);
	Guard g;
	*static_cast<void**>(p) = s_free[c];
	s_free[c] = p;
}
}  // namespace slab
