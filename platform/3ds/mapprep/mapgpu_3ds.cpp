// The bottom screen's maps drawn on the console's GPU (#89): a proof of concept beside the CPU drawing
// (mapprep.cpp's raster), compared with it tile by tile (MAPPREP_GPU). Runs before the renderer starts
// (pica_init), on a citro3d session of its own (mapGpuEnd closes it), so the whole of VRAM is free: the
// drawing tile (colour and depth) and as many of the map's textures as fit go there, the rest to the
// linear heap.
#ifdef __3DS__
#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <unordered_map>
#include <vector>
#include "mapprep.h"
#include "../texprep/texprep.h"
#include "../texprep/texconv.h"
#include "../pack/pak.h"  // pack::headerOk
#include "mapgpu_3ds.h"
#include "mapdraw_shbin.h"

namespace {
constexpr int kTile = 512;                  // the drawing tile: 1 MB of colour and 1 MB of depth in VRAM
constexpr int kStrip = 64;                  // rows of a tile handed back to mapprep at a time
constexpr size_t kVboBytes = 1u << 20;      // vertices for one draw, in the linear heap (the GPU reads them there)
bool s_up = false;
DVLB_s* s_dvlb = nullptr;
shaderProgram_s s_prog;
int s_uProj = -1;
C3D_RenderTarget* s_tgt = nullptr;
// A vertex as the GPU reads it: MapGpuVert's, with the triangle's material (the materials pass's colour)
// after its colour. A tile's vertices are copied once, for the materials pass, and the colour pass draws the
// same ones again, its loader reading the colour and passing over the material (the other way round for
// the materials pass): copied once for both, they cost 8.8 s of the console's pack, copied twice
struct GpuVert {
	float x, y, z, u, v;
	uint8_t c[4], t[4];
};
GpuVert* s_vbo = nullptr;
void loaderFor(bool tagPass) {  // (a padding entry, 0xC: four bytes passed over)
	C3D_BufInfo* bi = C3D_GetBufInfo();
	BufInfo_Init(bi);
	BufInfo_Add(bi, s_vbo, sizeof(GpuVert), 4, tagPass ? 0x2C10 : 0xC210);
}
uint32_t *s_outC = nullptr, *s_outZ = nullptr;  // a tile's colour and depth, read back (linear)
// How the read tile lies against the map (found on the first tile against the CPU's drawing): bit 0 x
// mirrored, bit 1 y mirrored, bit 2 x and y swapped; and whether v runs up the texture (t = 1 - v)
// Which way the read tile lies against the map, and which way v runs: as compare mode measures them against
// the CPU's drawing (every map it was run on: orientation 2, the rows upside down, and v as it is). Replace
// mode has no drawing to measure against and took these as they were (0, v flipped): every tile upside down,
// every texture mirrored. Compare mode still measures, and its findings stand for the run.
int s_orient = 2;
bool s_flipV = false;
bool s_measured = false;
// libctru's VRAM and linear allocators set themselves up when they find no free block, and that is
// also what a pool filled to its last byte looks like: the next allocation then starts over from the
// pool's start, over the tile and every texture placed before (Plaza's crates and roofs drawn over by
// the tile). So neither pool is ever let fill: 4 KB stay free.
constexpr size_t kPoolSpare = 4096;
bool vramRoom(size_t bytes) { return vramSpaceFree() >= bytes + kPoolSpare; }
bool linearRoom(size_t bytes) { return linearSpaceFree() >= bytes + kPoolSpare; }
uint32_t s_vramTex = 0, s_linTex = 0;  // textures placed in each, this run
uint32_t s_packTex = 0, s_rgbaTex = 0;  // textures read ready-made from the pack, and built as RGBA here
uint64_t s_texBytes = 0, s_packMs = 0;  // what they took on the GPU's side, and the time reading the pack
uint8_t* s_tileRgba = nullptr;  // a strip's colour and heights, a tile's materials, as handed to mapprep (linear: no heap)
float* s_tileHeight = nullptr;
uint16_t* s_tileTag = nullptr;

// The texture pack (sdmc:/sms/etc1/etc1.pak, made before the maps): its index, read once
FILE* s_pack = nullptr;
bool s_packTried = false;
std::vector<TexprepPackEntry> s_packIdx;
// a texture's GX data (its hash, with its kind) -> its entry (-1: none). Keyed on the data, not where it lies:
// keyed on the address, a lookup made after a map's drawing (its movers) outlived the clearing at the end of
// the map, and the next map's archive, loaded where the last one was, got another texture's entry for its own
// (wrong textures and noise in the maps that followed, differently every run).
std::unordered_map<uint64_t, int32_t> s_packOf;

void packOpen() {
	s_packTried = true;
	s_pack = fopen("sdmc:/sms/etc1/" TEXPREP_PACK_NAME, "rb");
	if (!s_pack) return;
	TexprepPackHeader h{};
	if (fread(&h, sizeof h, 1, s_pack) != 1 || !pack::headerOk(h.magic, h.version, "ETCP", TEXPREP_PACK_VERSION) ||
	    fseek(s_pack, long(h.indexOffset), SEEK_SET) != 0) {
		fclose(s_pack), s_pack = nullptr;
		return;
	}
	s_packIdx.resize(h.count);
	if (fread(s_packIdx.data(), sizeof(TexprepPackEntry), h.count, s_pack) != h.count) {
		fclose(s_pack), s_pack = nullptr, s_packIdx.clear();
		return;
	}
	setvbuf(s_pack, nullptr, _IONBF, 0);  // (reads go straight into the staging buffer)
	fprintf(stderr, "[3ds] mapgpu: the texture pack's %u entries read\n", unsigned(h.count));
}
// The pack's entry for a texture as the game draws it on a model: CMPR ones as ETC1 or ETC1A4, the rest in
// their final form (TEXPREP_PLAIN); the one with the most levels where several
int32_t packFind(const uint8_t* gx, size_t bytes, uint32_t fmt) {
	const uint64_t hash = texprepHash(gx, bytes);
	const uint64_t key = hash ^ (fmt == 14 ? 0x8000000000000000ull : 0);
	auto it = s_packOf.find(key);
	if (it != s_packOf.end()) return it->second;
	if (!s_packTried) packOpen();
	int32_t best = -1;
	if (s_pack) {
		const TexprepPackEntry key{hash, 0, 0, 0, 0, 0, 0, 0};
		for (auto e = std::lower_bound(s_packIdx.begin(), s_packIdx.end(), key, texprepEntryLess); e != s_packIdx.end() && e->hash == hash; ++e) {
			const bool kind = fmt == 14 ? e->alpha <= 1 : e->alpha == TEXPREP_PLAIN;
			if (kind && (fmt == 14 || e->bytes >= sizeof(TexprepPlainHead)) && (best < 0 || e->levels > s_packIdx[size_t(best)].levels))
				best = int32_t(e - s_packIdx.begin());
		}
	}
	s_packOf[key] = best;
	return best;
}

double nowMs() { return double(svcGetSystemTick()) / (SYSCLOCK_ARM11 / 1000.0); }

bool up() {
	if (s_up) return true;
	if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) return false;
	s_dvlb = DVLB_ParseFile((u32*)mapdraw_shbin, mapdraw_shbin_size);
	shaderProgramInit(&s_prog);
	shaderProgramSetVsh(&s_prog, &s_dvlb->DVLE[0]);
	s_uProj = shaderInstanceGetUniformLocation(s_prog.vertexShader, "projection");
	s_tgt = C3D_RenderTargetCreate(kTile, kTile, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
	s_vbo = (GpuVert*)linearAlloc(kVboBytes);
	s_outC = (uint32_t*)linearAlloc(size_t(kTile) * kTile * 4);
	s_outZ = (uint32_t*)linearAlloc(size_t(kTile) * kTile * 4);
	s_tileRgba = (uint8_t*)linearAlloc(size_t(kTile) * kStrip * 4);
	s_tileHeight = (float*)linearAlloc(size_t(kTile) * kStrip * 4);
	s_tileTag = (uint16_t*)linearAlloc(size_t(kTile) * kTile * 2);
	s_up = true;
	if (!s_tgt || !s_vbo || !s_outC || !s_outZ || !s_tileRgba || !s_tileHeight || !s_tileTag) {
		fprintf(stderr, "[3ds] mapgpu: no room for the tile or buffers (VRAM free %u KB, linear free %u KB)\n",
		        unsigned(vramSpaceFree() >> 10), unsigned(linearSpaceFree() >> 10));
		mapGpuEnd();
		return false;
	}
	C3D_BindProgram(&s_prog);
	C3D_AttrInfo* ai = C3D_GetAttrInfo();
	AttrInfo_Init(ai);
	AttrInfo_AddLoader(ai, 0, GPU_FLOAT, 3);          // x, y, height
	AttrInfo_AddLoader(ai, 1, GPU_FLOAT, 2);          // u, v
	AttrInfo_AddLoader(ai, 2, GPU_UNSIGNED_BYTE, 4);  // colour
	loaderFor(false);
	C3D_CullFace(GPU_CULL_NONE);  // (which faces show is the CPU's choice, made before)
	C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);  // the highest surface: as raster's "height < top: skip"
	C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	fprintf(stderr, "[3ds] mapgpu: up; VRAM free %u KB, linear free %u KB\n", unsigned(vramSpaceFree() >> 10), unsigned(linearSpaceFree() >> 10));
	return true;
}

inline uint32_t morton(uint32_t x, uint32_t y) {  // within an 8x8 tile
	return (x & 1) | (y & 1) << 1 | (x & 2) << 1 | (y & 2) << 2 | (x & 4) << 2 | (y & 4) << 3;
}
inline bool pow2(uint32_t n) { return n && !(n & (n - 1)); }

// One level into the GPU's tiled RGBA8 (bytes A, B, G, R), its first row the image's bottom (t = 0).
// A level of another size (not a power of two, or under 8) is resampled to tw x th, nearest.
void tileLevel(const MapGpuLevel& L, uint32_t tw, uint32_t th, uint8_t* out) {
	for (uint32_t y = 0; y < th; y++) {
		const uint32_t sy = (L.h == th ? y : y * L.h / th);
		const uint32_t py = th - 1 - y;
		for (uint32_t x = 0; x < tw; x++) {
			const uint32_t sx = (L.w == tw ? x : x * L.w / tw);
			const uint8_t* p = &L.rgba[(size_t(sy) * L.w + sx) * 4];
			uint8_t* o = &out[((size_t((py >> 3) * (tw >> 3) + (x >> 3)) << 6) + morton(x & 7, py & 7)) * 4];
			o[0] = p[3], o[1] = p[2], o[2] = p[1], o[3] = p[0];
		}
	}
}
uint32_t fitSize(uint32_t n) {
	uint32_t p = 8;
	while (p < n && p < 1024) p <<= 1;
	return p;
}

struct GpuTex { C3D_Tex t, f; bool ok = false, fok = false, fShared = false, intensity = false, cached = false; };  // intensity: alpha read from red (GX I4/I8)  // f: the full size alone (alpha-tested)
// Pack textures kept on the GPU from one map to the next: an episode's map takes nearly all of the one
// before's (the same stage), and reading and placing them again was half the GPU's time on the console. Before
// a map's textures are placed, those it does not take are let go, so no more than one map's are held.
struct CachedTex { int32_t pe; uint8_t finest; bool wrapS, wrapT, used; GpuTex g; };
std::vector<CachedTex> s_cache;
uint32_t s_cacheHits = 0, s_cacheMisses = 0;
void cacheFree(CachedTex& c) {
	if (c.g.ok) C3D_TexDelete(&c.g.t);
	if (c.g.fok && !c.g.fShared) C3D_TexDelete(&c.g.f);
}

// The map's textures onto the GPU: VRAM first (the GPU's own, fastest to read), the linear heap when full
bool uploadTex(const MapGpuLevel* L, uint32_t nLevels, bool wrapS, bool wrapT, C3D_Tex& t) {
	if (!nLevels) return false;
	const MapGpuLevel& b = L[0];
	const uint32_t w = pow2(b.w) && b.w >= 8 && b.w <= 1024 ? b.w : fitSize(b.w);
	const uint32_t h = pow2(b.h) && b.h >= 8 && b.h <= 1024 ? b.h : fitSize(b.h);
	// the levels the GPU can take: each half the one before, none under 8, and given as such
	uint32_t levels = 1;
	if (w == b.w && h == b.h)
		while (levels < nLevels && (w >> levels) >= 8 && (h >> levels) >= 8 && L[levels].w == (w >> levels) && L[levels].h == (h >> levels))
			levels++;
	size_t bytes = 0;
	for (uint32_t l = 0; l < levels; l++) bytes += size_t(w >> l) * (h >> l) * 4;
	if (!linearRoom(bytes)) return false;
	uint8_t* stage = (uint8_t*)linearAlloc(bytes);
	if (!stage) return false;
	C3D_TexInitParams p{};
	p.width = uint16_t(w), p.height = uint16_t(h), p.maxLevel = uint8_t(levels - 1), p.format = GPU_RGBA8, p.type = GPU_TEX_2D;
	p.onVram = true;
	bool vram = vramRoom(bytes) && C3D_TexInitWithParams(&t, nullptr, p);
	if (!vram) {
		p.onVram = false;
		if (!linearRoom(bytes) || !C3D_TexInitWithParams(&t, nullptr, p)) { linearFree(stage); return false; }
	}
	size_t at = 0;
	for (uint32_t l = 0; l < levels; l++) {
		tileLevel(L[l], w >> l, h >> l, stage + at);
		at += size_t(w >> l) * (h >> l) * 4;
	}
	GSPGPU_FlushDataCache(stage, bytes);
	at = 0;
	for (uint32_t l = 0; l < levels; l++) {
		C3D_TexLoadImage(&t, stage + at, GPU_TEXFACE_2D, int(l));
		at += size_t(w >> l) * (h >> l) * 4;
	}
	if (!vram) C3D_TexFlush(&t);
	linearFree(stage);
	C3D_TexSetFilter(&t, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetFilterMipmap(&t, GPU_NEAREST);  // (the CPU takes one level a triangle, not a blend of two)
	C3D_TexSetWrap(&t, wrapS ? GPU_REPEAT : GPU_CLAMP_TO_EDGE, wrapT ? GPU_REPEAT : GPU_CLAMP_TO_EDGE);
	(vram ? s_vramTex : s_linTex)++;
	s_texBytes += bytes;
	return true;
}

// Where levels from..from + n - 1 of a pack entry lie in the pack (n 0: all from there), as uploadPack reads them
bool packSpan(const TexprepPackEntry& e, int& from, int& n, int& tf, uint32_t& skip, uint32_t& bytes) {
	const bool etc = e.alpha <= 1;
	tf = etc ? (e.alpha ? PICA_TF_ETC1A4 : PICA_TF_ETC1) : int(e.quality & 0xFF);
	if (tf < 0 || tf > PICA_TF_I4) return false;
	const int levels = e.levels ? e.levels : 1;
	if (from > levels - 1) from = levels - 1;
	if (n <= 0 || from + n > levels) n = levels - from;
	auto lvBytes = [&](int l) { return etc ? texprepLevelBytes(e.pw, e.ph, l, e.alpha) : texconvLevelBytes(tf, e.pw >> l, e.ph >> l); };
	skip = uint32_t(sizeof(TexprepPlainHead)), bytes = 0;
	for (int l = 0; l < from; l++) skip += lvBytes(l);
	for (int l = from; l < from + n; l++) bytes += lvBytes(l);
	return skip + bytes <= e.bytes;
}
// A stretch of the pack read in one go: a map's textures read in the pack's order, many to a read (each read
// on the SD card costs ~9 ms however small: one a texture, 1,577 of them took 14 s for 29 MB)
// (256 KB, taken from the heap only while a map's textures are read: the heap's margin for small things is
// a few MB, and the maps' own work needs it)
struct PackRun {
	uint32_t off = 0, size = 0;
	uint8_t* buf = nullptr;
} s_run;
constexpr uint32_t kRunMax = 256u << 10, kRunGap = 32u << 10;  // (a gap that small is read through: cheaper than a read)
bool packBytes(uint32_t off, void* dst, uint32_t n) {
	if (off >= s_run.off && off + uint64_t(n) <= uint64_t(s_run.off) + s_run.size) return memcpy(dst, &s_run.buf[off - s_run.off], n), true;
	return fseek(s_pack, long(off), SEEK_SET) == 0 && fread(dst, 1, n, s_pack) == n;
}
void packRunRead(uint32_t off, uint32_t n) {
	s_run.size = 0;
	if (!s_run.buf) s_run.buf = (uint8_t*)malloc(kRunMax);
	if (s_run.buf && n <= kRunMax && fseek(s_pack, long(off), SEEK_SET) == 0 && fread(s_run.buf, 1, n, s_pack) == n) s_run.off = off, s_run.size = n;
}

// A pack entry's levels from..from + n - 1 (n 0: all from there) onto the GPU as they are: no decoding or
// tiling, a quarter to an eighth of RGBA8's bytes. VRAM first, the linear heap when full (L4 and I4 always:
// the GPU breaks down reading 4-bit grey from VRAM).
bool uploadPack(const TexprepPackEntry& e, int from, int n, bool wrapS, bool wrapT, C3D_Tex& t, bool& intensity) {
	static const GPU_TEXCOLOR kGpu[] = {GPU_RGBA8, GPU_RGB565, GPU_RGBA5551, GPU_RGBA4, GPU_LA8, GPU_L8, GPU_ETC1, GPU_ETC1A4, GPU_RGB8, GPU_LA4, GPU_L4, GPU_L8, GPU_L4};
	const bool etc = e.alpha <= 1;
	const int tf = etc ? (e.alpha ? PICA_TF_ETC1A4 : PICA_TF_ETC1) : int(e.quality & 0xFF);
	if (tf < 0 || tf > PICA_TF_I4) return false;
	intensity = tf == PICA_TF_I8 || tf == PICA_TF_I4;
	const int levels = e.levels ? e.levels : 1;
	if (from > levels - 1) from = levels - 1;
	if (n <= 0 || from + n > levels) n = levels - from;
	auto lvBytes = [&](int l) { return etc ? texprepLevelBytes(e.pw, e.ph, l, e.alpha) : texconvLevelBytes(tf, e.pw >> l, e.ph >> l); };
	uint32_t skip = uint32_t(sizeof(TexprepPlainHead)), bytes = 0;
	for (int l = 0; l < from; l++) skip += lvBytes(l);
	for (int l = from; l < from + n; l++) bytes += lvBytes(l);
	if (skip + bytes > e.bytes || !linearRoom(bytes)) return false;
	uint8_t* stage = (uint8_t*)linearAlloc(bytes);
	if (!stage) return false;
	const double t0 = nowMs();
	const bool read = packBytes(e.offset + skip, stage, bytes);
	s_packMs += uint64_t(nowMs() - t0);
	if (!read) { linearFree(stage); return false; }
	C3D_TexInitParams p{};
	p.width = uint16_t(e.pw >> from), p.height = uint16_t(e.ph >> from), p.maxLevel = uint8_t(n - 1), p.format = kGpu[tf], p.type = GPU_TEX_2D;
	const bool grey4 = tf == PICA_TF_L4 || tf == PICA_TF_I4;
	p.onVram = !grey4;
	bool vram = !grey4 && vramRoom(bytes) && C3D_TexInitWithParams(&t, nullptr, p);
	if (!vram) {
		p.onVram = false;
		if (!linearRoom(bytes) || !C3D_TexInitWithParams(&t, nullptr, p)) { linearFree(stage); return false; }
	}
	GSPGPU_FlushDataCache(stage, bytes);
	uint32_t at = 0;
	for (int l = 0; l < n; l++) {
		C3D_TexLoadImage(&t, stage + at, GPU_TEXFACE_2D, l);
		at += lvBytes(from + l);
	}
	if (!vram) C3D_TexFlush(&t);
	linearFree(stage);
	C3D_TexSetFilter(&t, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetFilterMipmap(&t, GPU_NEAREST);
	C3D_TexSetWrap(&t, wrapS ? GPU_REPEAT : GPU_CLAMP_TO_EDGE, wrapT ? GPU_REPEAT : GPU_CLAMP_TO_EDGE);
	(vram ? s_vramTex : s_linTex)++;
	s_texBytes += bytes;
	return true;
}

// Reads the tile just drawn into s_outC (and s_outZ), untiled by the GPU's display transfer
void readTile(bool depth) {
	const u32 flags = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
	                  GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
	                  GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
	const u32 dim = GX_BUFFER_DIM(kTile, kTile);
	C3D_SyncDisplayTransfer((u32*)s_tgt->frameBuf.colorBuf, dim, s_outC, dim, flags);
	GSPGPU_InvalidateDataCache(s_outC, size_t(kTile) * kTile * 4);
	if (!depth) return;
	C3D_SyncDisplayTransfer((u32*)s_tgt->frameBuf.depthBuf, dim, s_outZ, dim, flags);
	GSPGPU_InvalidateDataCache(s_outZ, size_t(kTile) * kTile * 4);
}
// The read pixel that map pixel (x, y) of the tile lies at, in orientation o
inline size_t readAt(int o, int x, int y) {
	if (o & 4) { const int t = x; x = y, y = t; }
	if (o & 1) x = kTile - 1 - x;
	if (o & 2) y = kTile - 1 - y;
	return size_t(y) * kTile + x;
}

void stagePass(C3D_TexEnv* e) {  // a stage that hands on the one before
	C3D_TexEnvInit(e);
	C3D_TexEnvSrc(e, C3D_Both, GPU_PREVIOUS, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
	C3D_TexEnvFunc(e, C3D_Both, GPU_REPLACE);
}

struct Drawer {
	const MapGpuJob* J;
	std::vector<GpuTex>* tex;
	MapGpuTimes* tm;
	bool flipV;
	// The triangles each tile touches (their first vertex's index / 3, in order), sorted once a map: each tile
	// then went through all of the map's to find its own, twice (materials, colour), a third of the GPU's time.
	// Null: every triangle tested (the calibration's draw).
	const uint32_t* binStart = nullptr;
	const uint32_t* binTris = nullptr;
	int binNx = 0;
	// A batch's combiner stages, as raster works a pixel out: the texel (its alpha from the full size where
	// alpha-tested), turned toward the texture's average by the batch's fade, then times the vertex colour
	// (which carries the material colour). In the material pass the vertex colour carries the material
	// instead, and the stages keep only the alpha, so the alpha test keeps the same pixels.
	void bind(const MapGpuBatch& B, bool tagPass) {
		C3D_TexEnv* e0 = C3D_GetTexEnv(0);
		C3D_TexEnv* e1 = C3D_GetTexEnv(1);
		C3D_TexEnv* e2 = C3D_GetTexEnv(2);
		const bool t = B.tex >= 0 && (*tex)[size_t(B.tex)].ok;
		if (!t) {  // untextured; or a texture that found no room: its average colour in its place
			const uint8_t* a = B.tex >= 0 ? J->texs[B.tex].avg : nullptr;
			C3D_TexEnvInit(e0);
			C3D_TexEnvSrc(e0, C3D_Both, GPU_PRIMARY_COLOR, GPU_CONSTANT, GPU_PRIMARY_COLOR);
			C3D_TexEnvFunc(e0, C3D_Both, a ? GPU_MODULATE : GPU_REPLACE);
			if (a) C3D_TexEnvColor(e0, uint32_t(a[0]) | uint32_t(a[1]) << 8 | uint32_t(a[2]) << 16 | uint32_t(a[3]) << 24);
			stagePass(e1), stagePass(e2);
		} else {
			GpuTex& g = (*tex)[size_t(B.tex)];
			const MapGpuTex& T = J->texs[B.tex];
			C3D_TexSetLodBias(&g.t, J->lodBias);
			C3D_TexBind(0, &g.t);
			const bool full = B.alphaTest && g.fok;
			if (full) C3D_TexBind(1, &g.f);
			// stage 0: colour = texel * (1 - fade) + average * fade (the constant: the average, fade in alpha)
			C3D_TexEnvInit(e0);
			C3D_TexEnvSrc(e0, C3D_RGB, GPU_TEXTURE0, GPU_CONSTANT, GPU_CONSTANT);
			C3D_TexEnvOpRgb(e0, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA);
			C3D_TexEnvFunc(e0, C3D_RGB, GPU_INTERPOLATE);
			C3D_TexEnvSrc(e0, C3D_Alpha, full ? GPU_TEXTURE1 : GPU_TEXTURE0, GPU_CONSTANT, GPU_CONSTANT);
			C3D_TexEnvOpAlpha(e0, g.intensity ? GPU_TEVOP_A_SRC_R : GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA);
			C3D_TexEnvFunc(e0, C3D_Alpha, GPU_REPLACE);
			C3D_TexEnvColor(e0, uint32_t(T.avg[0]) | uint32_t(T.avg[1]) << 8 | uint32_t(T.avg[2]) << 16 | uint32_t(B.fade) << 24);
			// stage 1: alpha the same way (the constant: fade in red, the average's alpha)
			C3D_TexEnvInit(e1);
			C3D_TexEnvSrc(e1, C3D_RGB, GPU_PREVIOUS, GPU_CONSTANT, GPU_CONSTANT);
			C3D_TexEnvFunc(e1, C3D_RGB, GPU_REPLACE);
			C3D_TexEnvSrc(e1, C3D_Alpha, GPU_PREVIOUS, GPU_CONSTANT, GPU_CONSTANT);
			C3D_TexEnvOpAlpha(e1, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_SRC_ALPHA, GPU_TEVOP_A_ONE_MINUS_SRC_R);
			C3D_TexEnvFunc(e1, C3D_Alpha, GPU_INTERPOLATE);
			C3D_TexEnvColor(e1, uint32_t(B.fade) | uint32_t(T.avg[3]) << 24);
			// stage 2: times the vertex colour
			C3D_TexEnvInit(e2);
			C3D_TexEnvSrc(e2, C3D_Both, GPU_PREVIOUS, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
			C3D_TexEnvFunc(e2, C3D_Both, GPU_MODULATE);
		}
		if (tagPass) {  // the material in the colour, the alpha as drawn
			C3D_TexEnv* e = t ? e2 : e0;
			C3D_TexEnvSrc(e, C3D_RGB, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
			C3D_TexEnvFunc(e, C3D_RGB, GPU_REPLACE);
		}
		C3D_AlphaTest(B.alphaTest, GPU_GEQUAL, 128);
		// the solid faces mark the stencil; the fill faces draw only where it is still clear (raster's
		// "a pixel already drawn: skip"), the highest of them winning by the depth test as before
		if (B.fill) C3D_StencilTest(true, GPU_EQUAL, 0, 0xFF, 0x00);
		else C3D_StencilTest(true, GPU_ALWAYS, 1, 0xFF, 0xFF);
		C3D_StencilOp(GPU_STENCIL_KEEP, GPU_STENCIL_KEEP, GPU_STENCIL_REPLACE);
	}
	// the materials pass's draws (batch, first vertex, count), for the colour pass of the same tile
	struct Range { uint32_t b, start, count; };
	std::vector<Range> rec;
	bool recOk = false, recFlip = false;
	int recX = -1, recY = -1;
	// Draws the tile at (x0, y0) and waits for it; tagPass: the materials in place of the colours
	void draw(int x0, int y0, bool tagPass = false) {
		C3D_FrameBegin(0);
		C3D_FrameDrawOn(s_tgt);
		C3D_RenderTargetClear(s_tgt, C3D_CLEAR_ALL, 0, 0);
		C3D_Mtx m;
		Mtx_Zeros(&m);
		const float R = J->hHi - J->hLo;
		m.r[0].x = 2.f / kTile, m.r[0].w = -2.f * x0 / kTile - 1.f;
		m.r[1].y = 2.f / kTile, m.r[1].w = -2.f * y0 / kTile - 1.f;
		m.r[2].z = -1.f / R, m.r[2].w = J->hLo / R;  // height -> 0 (lowest) .. -1 (highest): depth 0 .. 1
		m.r[3].w = 1.f;
		C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uProj, &m);
		uint32_t used = 0;
		const float fx0 = float(x0), fy0 = float(y0), fx1 = float(x0 + kTile), fy1 = float(y0 + kTile);
		const double tp = nowMs();
		double waited = 0;
		loaderFor(tagPass);
		const bool replay = !tagPass && recOk && recX == x0 && recY == y0 && recFlip == flipV;
		if (replay)  // (this tile's vertices as the materials pass left them: its draws again, in colour)
			for (const Range& r : rec) {
				bind(J->batches[r.b], false);
				C3D_DrawArrays(GPU_TRIANGLES, int(r.start), int(r.count));
			}
		recOk = false, rec.clear();
		bool full = false;
		if (!replay) {
		// (with bins: this tile's triangles alone, the batches stepped through as their triangles come)
		const uint32_t* bt = nullptr;
		const uint32_t* btEnd = nullptr;
		if (binTris) {
			const size_t cell = size_t(y0 / kTile) * binNx + x0 / kTile;
			bt = binTris + binStart[cell], btEnd = binTris + binStart[cell + 1];
		}
		for (uint32_t b = 0; b < J->nBatches; b++) {
			const MapGpuBatch& B = J->batches[b];
			bool bound = false;
			uint32_t start = used;
			auto flush = [&]() {
				if (used > start) {
					GSPGPU_FlushDataCache(s_vbo + start, (used - start) * sizeof(GpuVert));
					C3D_DrawArrays(GPU_TRIANGLES, int(start), int(used - start));
					if (tagPass) rec.push_back({b, start, used - start});
				}
				start = used;
			};
			// (the bins hold the triangles batch by batch, in the order drawn: none of this batch's in the tile)
			if (bt && (bt == btEnd || *bt * 3 < B.first || *bt * 3 >= B.first + B.count)) continue;
			for (uint32_t k = bt ? *bt * 3 : B.first; k >= B.first && k < B.first + B.count; k = bt && bt != btEnd ? *bt * 3 : k + 3) {
				const MapGpuVert* v = &J->verts[k];
				if (bt) {
					if (bt == btEnd || *bt * 3 != k) break;  // (the tile's next triangle is in a later batch)
					++bt;
				} else {
					const float mnx = fminf(v[0].x, fminf(v[1].x, v[2].x)), mxx = fmaxf(v[0].x, fmaxf(v[1].x, v[2].x));
					const float mny = fminf(v[0].y, fminf(v[1].y, v[2].y)), mxy = fmaxf(v[0].y, fmaxf(v[1].y, v[2].y));
					if (mxx < fx0 || mnx > fx1 || mxy < fy0 || mny > fy1) continue;
				}
				if (!bound) bind(B, tagPass), bound = true;  // (this batch's state, once it has a triangle in the tile)
				if (used + 3 > kVboBytes / sizeof(GpuVert)) {  // the buffer full: draw it, wait, go on into it afresh
					flush();
					full = true;  // (what is in it then is not the whole tile: the colour pass copies again)
					const double tw = nowMs();
					C3D_FrameEnd(0);
					C3D_FrameBegin(0);
					C3D_FrameDrawOn(s_tgt);
					waited += nowMs() - tw;
					used = start = 0;
					bind(B, tagPass);
				}
				const uint16_t tag = tagPass ? J->triTag[k / 3] : 0;
				for (int i = 0; i < 3; i++) {
					GpuVert& o = s_vbo[used + i];
					o.x = v[i].x, o.y = v[i].y, o.z = v[i].z, o.u = v[i].u, o.v = flipV ? 1.f - v[i].v : v[i].v;
					memcpy(o.c, v[i].c, 4);
					o.t[0] = uint8_t(tag), o.t[1] = uint8_t(tag >> 8), o.t[2] = 0, o.t[3] = v[i].c[3];
				}
				used += 3;
			}
			flush();
		}
		}
		if (tagPass && !full) recOk = true, recX = x0, recY = y0, recFlip = flipV;
		tm->prep += uint32_t(nowMs() - tp - waited);
		const double td = nowMs();
		C3D_FrameEnd(0);
		C3D_FrameBegin(0);  // (waits for the GPU)
		C3D_FrameEnd(0);
		tm->draw += uint32_t(nowMs() - td + waited);
	}
};

// How far the read tile is from the CPU's drawing in orientation o: pixels drawn by one and not the other,
// and the mean colour difference where both drew
void compare(const MapGpuJob* J, int x0, int y0, int o, size_t& mismatch, double& colour) {
	mismatch = 0, colour = 0;
	size_t both = 0;
	for (int y = 0; y < kTile && y0 + y < J->h; y++)
		for (int x = 0; x < kTile && x0 + x < J->w; x++) {
			const size_t r = readAt(o, x, y);
			const bool g = (s_outZ[r] & 0xFFFFFF) != 0;
			const uint8_t* c = &J->ref[(size_t(y0 + y) * J->w + x0 + x) * 4];
			if (g != (c[3] != 0)) { mismatch++; continue; }
			if (!g) continue;
			const uint8_t* p = (const uint8_t*)&s_outC[r];
			colour += abs(p[3] - c[0]) + abs(p[2] - c[1]) + abs(p[1] - c[2]);
			both++;
		}
	if (both) colour /= 3.0 * both;
}
// citro3d closed and its buffers let go, the textures placed (the cache) and the pack kept. Between maps:
// kept open from one map to the next, the second map's colours and textures came out wrong, in bands and
// differently every run (Gelato after Plaza, Azahar and the console alike), and a session opened afresh for
// each map drew every one right.
void sessionClose() {
	if (s_tgt) C3D_RenderTargetDelete(s_tgt);
	if (s_vbo) linearFree(s_vbo);
	if (s_outC) linearFree(s_outC);
	if (s_outZ) linearFree(s_outZ);
	if (s_tileRgba) linearFree(s_tileRgba);
	if (s_tileHeight) linearFree(s_tileHeight);
	if (s_tileTag) linearFree(s_tileTag);
	s_tgt = nullptr, s_vbo = nullptr, s_outC = s_outZ = nullptr, s_tileRgba = nullptr, s_tileHeight = nullptr, s_tileTag = nullptr;
	if (s_dvlb) shaderProgramFree(&s_prog), DVLB_Free(s_dvlb), s_dvlb = nullptr;
	C3D_Fini();
	s_up = false;
}

}  // namespace

bool mapGpuDraw(const MapGpuJob* J, MapGpuTimes* tm) {
	*tm = MapGpuTimes{};
	if (!up()) return false;
	const double t0 = nowMs();
	std::vector<GpuTex> tex(J->nTexs);
	size_t texFailed = 0;
	const uint64_t b0 = s_texBytes;
	uint64_t alphaBytes = 0, lv0Bytes = 0;  // (debug: the alpha test's level-0 copies; chains kept from level 0)
	uint32_t skipped = 0;
	std::vector<uint32_t> pend;  // the pack's textures to read
	// the textures kept from the map before that this one takes; the rest let go before any is placed
	std::vector<int32_t> packOf(J->nTexs, -1), hit(J->nTexs, -1);
	for (CachedTex& c : s_cache) c.used = false;
	for (uint32_t k = 0; k < J->nTexs; k++) {
		const MapGpuTex& T = J->texs[k];
		if (!T.gx || (packOf[k] = packFind(T.gx, T.gxBytes, T.gxFmt)) < 0) continue;
		for (size_t c = 0; c < s_cache.size(); c++) {
			const CachedTex& C = s_cache[c];
			if (C.pe == packOf[k] && C.finest == T.finest && C.wrapS == T.wrapS && C.wrapT == T.wrapT && (!T.alphaTested || C.g.fok)) {
				hit[k] = int32_t(c), s_cache[c].used = true;
				break;
			}
		}
	}
	{
		size_t keep = 0;
		for (size_t c = 0; c < s_cache.size(); c++) {
			if (!s_cache[c].used) { cacheFree(s_cache[c]); continue; }
			for (uint32_t k = 0; k < J->nTexs; k++)
				if (hit[k] == int32_t(c)) hit[k] = int32_t(keep);
			s_cache[keep++] = s_cache[c];
		}
		s_cache.resize(keep);
	}
	for (uint32_t k = 0; k < J->nTexs; k++) {
		const MapGpuTex& T = J->texs[k];
		if (hit[k] >= 0) { tex[k] = s_cache[size_t(hit[k])].g, s_cacheHits++; continue; }
		if (T.gx) {  // ready-made in the pack: read after the rest, in the pack's order (below)
			if (packOf[k] < 0) texFailed++;
			else pend.push_back(k);
			continue;
		}
		if (!T.nLevels) continue;
		if (!(tex[k].ok = uploadTex(T.levels, T.nLevels, T.wrapS, T.wrapT, tex[k].t))) texFailed++;
		if (tex[k].ok && T.full && !(tex[k].fok = uploadTex(T.full, 1, T.wrapS, T.wrapT, tex[k].f))) texFailed++;
		s_rgbaTex++;
	}
	{	// the pack's textures: where each one's bytes lie (the levels the map takes, and level 0 where alpha-tested),
		// then in that order, a stretch of them read at a time
		struct Op { uint32_t k, lo, hi; };
		std::vector<Op> ops;
		for (uint32_t k : pend) {
			const MapGpuTex& T = J->texs[k];
			const TexprepPackEntry& e = s_packIdx[size_t(packOf[k])];
			int from = T.finest, n = 0, tf, f0 = 0, n0 = 1;
			uint32_t skip, bytes, s0, b0;
			uint32_t lo = e.offset, hi = e.offset + e.bytes;  // (unknown: the whole entry)
			if (packSpan(e, from, n, tf, skip, bytes)) {
				lo = e.offset + skip, hi = lo + bytes;
				if (T.alphaTested && T.finest != 0 && packSpan(e, f0, n0, tf, s0, b0)) lo = std::min(lo, e.offset + s0), hi = std::max(hi, e.offset + s0 + b0);
			}
			ops.push_back({k, lo, hi});
		}
		std::sort(ops.begin(), ops.end(), [](const Op& a, const Op& b) { return a.lo < b.lo; });
		for (size_t i = 0; i < ops.size(); i++) {
			if (!(ops[i].lo >= s_run.off && ops[i].hi <= s_run.off + s_run.size)) {
				uint32_t end = ops[i].hi;
				for (size_t j = i + 1; j < ops.size() && ops[j].lo <= end + kRunGap && ops[j].hi - ops[i].lo <= kRunMax; j++) end = std::max(end, ops[j].hi);
				packRunRead(ops[i].lo, end - ops[i].lo);
			}
			const uint32_t k = ops[i].k;
			const MapGpuTex& T = J->texs[k];
			const int32_t pe = packOf[k];
			const TexprepPackEntry& e = s_packIdx[size_t(pe)];
			const uint64_t bb = s_texBytes;
			if (!(tex[k].ok = uploadPack(e, T.finest, 0, T.wrapS, T.wrapT, tex[k].t, tex[k].intensity))) texFailed++;
			if (T.finest == 0) lv0Bytes += s_texBytes - bb; else skipped++;
			bool ia;
			const uint64_t ba = s_texBytes;
			if (tex[k].ok && T.alphaTested) {
				if (T.finest == 0) {  // its level 0 already there: the alpha test's unit reads that alone, no copy
					tex[k].f = tex[k].t;
					tex[k].f.maxLevel = 0, tex[k].f.minLevel = 0;
					tex[k].fok = true, tex[k].fShared = true;
				} else if (!(tex[k].fok = uploadPack(e, 0, 1, T.wrapS, T.wrapT, tex[k].f, ia))) texFailed++;
			}
			alphaBytes += s_texBytes - ba;
			s_packTex++, s_cacheMisses++;
			if (tex[k].ok) {
				tex[k].cached = true;
				s_cache.push_back(CachedTex{pe, T.finest, T.wrapS, T.wrapT, true, tex[k]});
			}
		}
		s_run.size = 0;
		free(s_run.buf), s_run.buf = nullptr;
	}
	tm->upload = uint32_t(nowMs() - t0);
	if (texFailed) fprintf(stderr, "[3ds] mapgpu: %zu textures found no room\n", texFailed);
	fprintf(stderr, "[3ds] mapgpu: textures %u KB placed: %u KB of chains from level 0, %u KB of alpha-test copies; %u started coarser\n",
	        unsigned((s_texBytes - b0) >> 10), unsigned(lv0Bytes >> 10), unsigned(alphaBytes >> 10), unsigned(skipped));
	Drawer d{J, &tex, tm, s_flipV};
	if (!s_measured && J->ref) {
		s_measured = true, s_orient = -1;
		// Once a run, on the tile the CPU drew most of: which way the read tile lies, and which way v runs
		int cx = 0, cy = 0;
		size_t most = 0;
		for (int y0 = 0; y0 < J->h; y0 += kTile)
			for (int x0 = 0; x0 < J->w; x0 += kTile) {
				size_t n = 0;
				for (int y = y0; y < std::min(J->h, y0 + kTile); y++)
					for (int x = x0; x < std::min(J->w, x0 + kTile); x++) n += J->ref[(size_t(y) * J->w + x) * 4 + 3] != 0;
				if (n > most) most = n, cx = x0, cy = y0;
			}
		d.draw(cx, cy);
		readTile(true);
		// (by the pixels drawn by one side only; where those don't tell (a tile drawn all over), by the colour)
		size_t mmAt[8];
		double colAt[8], col;
		size_t mm, fewest = SIZE_MAX;
		for (int o = 0; o < 8; o++) {
			compare(J, cx, cy, o, mmAt[o], colAt[o]);
			fewest = std::min(fewest, mmAt[o]);
		}
		for (int o = 0; o < 8; o++)
			if (mmAt[o] <= fewest + most / 200 && (s_orient < 0 || colAt[o] < colAt[s_orient])) s_orient = o;
		compare(J, cx, cy, s_orient, mm, col);
		d.flipV = !d.flipV;  // the other way for v: drawn again, compared
		d.draw(cx, cy);
		readTile(true);
		double col2;
		compare(J, cx, cy, s_orient, mm, col2);
		if (col2 < col) s_flipV = d.flipV;
		d.flipV = s_flipV;
		fprintf(stderr, "[3ds] mapgpu: orientation %d (colour off by %.1f; the next best %.1f), v as t = %s (%.1f; the other way %.1f)\n", s_orient,
		        colAt[s_orient], [&] { double b = 1e9; for (int o = 0; o < 8; o++) if (o != s_orient && mmAt[o] <= fewest + most / 200) b = std::min(b, colAt[o]); return b; }(),
		        s_flipV ? "1 - v" : "v", std::min(col, col2), std::max(col, col2));
		*tm = MapGpuTimes{tm->upload, 0, 0, 0, 0};  // (the calibration's drawing not counted)
	}
	const int o = s_orient < 0 ? 0 : s_orient;
	// Each tile's triangles, sorted once (as the drawer tested them: a triangle whose box reaches a tile's
	// edge is in both). Counted first, then filled: two passes, no growing.
	const int bnx = (J->w + kTile - 1) / kTile, bny = (J->h + kTile - 1) / kTile;
	std::vector<uint32_t> binStart(size_t(bnx) * bny + 1, 0), binTris;
	{
		const double tb = nowMs();
		auto range = [&](const MapGpuVert* v, int& tx0, int& tx1, int& ty0, int& ty1) {
			const float mnx = fminf(v[0].x, fminf(v[1].x, v[2].x)), mxx = fmaxf(v[0].x, fmaxf(v[1].x, v[2].x));
			const float mny = fminf(v[0].y, fminf(v[1].y, v[2].y)), mxy = fmaxf(v[0].y, fmaxf(v[1].y, v[2].y));
			// tile t covers [t * kTile, (t + 1) * kTile], both ends (the drawer's test)
			tx0 = std::max(0, int(ceilf(mnx / kTile)) - 1), tx1 = std::min(bnx - 1, int(floorf(mxx / kTile)));
			ty0 = std::max(0, int(ceilf(mny / kTile)) - 1), ty1 = std::min(bny - 1, int(floorf(mxy / kTile)));
			return mxx >= 0.f && mxy >= 0.f && tx0 <= tx1 && ty0 <= ty1;
		};
		for (int pass = 0; pass < 2; pass++) {
			std::vector<uint32_t> at;
			if (pass) {
				for (size_t c = 1; c < binStart.size(); c++) binStart[c] += binStart[c - 1];
				binTris.resize(binStart.back());
				at.assign(binStart.begin(), binStart.end() - 1);
			}
			for (uint32_t b = 0; b < J->nBatches; b++)
				for (uint32_t k = J->batches[b].first; k < J->batches[b].first + J->batches[b].count; k += 3) {
					int tx0, tx1, ty0, ty1;
					if (!range(&J->verts[k], tx0, tx1, ty0, ty1)) continue;
					for (int ty = ty0; ty <= ty1; ty++)
						for (int tx = tx0; tx <= tx1; tx++) {
							const size_t c = size_t(ty) * bnx + tx;
							if (pass) binTris[at[c]++] = k / 3;
							else binStart[c + 1]++;
						}
				}
		}
		d.binStart = binStart.data(), d.binTris = binTris.data(), d.binNx = bnx;
		tm->prep += uint32_t(nowMs() - tb);
	}
	uint8_t* const rgba = s_tileRgba;
	float* const height = s_tileHeight;
	uint16_t* const tags = s_tileTag;
	const float R = J->hHi - J->hLo;
	for (int y0 = 0; y0 < J->h; y0 += kTile)
		for (int x0 = 0; x0 < J->w; x0 += kTile) {
			const int tw = std::min(kTile, J->w - x0), th = std::min(kTile, J->h - y0);
			double tr;
			if (J->triTag) {  // the materials first: drawn with them in the colour, read into the tile's own buffer
				d.draw(x0, y0, true);
				tr = nowMs();
				readTile(false);
				for (int y = 0; y < th; y++) {
					const size_t r0 = readAt(o, 0, y);
					const ptrdiff_t step = ptrdiff_t(readAt(o, 1, y)) - ptrdiff_t(r0);
					const uint32_t* pc = s_outC + r0;
					uint16_t* ot = &tags[size_t(y) * tw];
					for (int x = 0; x < tw; x++, pc += step) ot[x] = uint16_t((*pc >> 24) | (*pc >> 16 & 0xFF) << 8);
				}
				tm->read += uint32_t(nowMs() - tr);
			}
			d.draw(x0, y0);
			tr = nowMs();
			readTile(true);
			if (J->tileRaw && (o == 0 || o == 2)) {
				// (read pixel (x, y) at y * kTile + x, or (kTile - 1 - y) * kTile + x upside down: handed over as it
				// lies, its rows run upward)
				const size_t first = readAt(o, 0, 0);
				const int stride = o == 2 ? -kTile : kTile;
				J->tileRaw(J->user, x0, y0, tw, th, s_outC + first, s_outZ + first, stride, J->triTag ? tags : nullptr);
				tm->read += uint32_t(nowMs() - tr);
				tm->tiles++;
				continue;
			}
			// then the colour and heights, kStrip rows at a time (row by row: a row's first read pixel and the
			// step between its pixels), each strip handed on as it is done
			for (int ys = 0; ys < th; ys += kStrip) {
				const int sh = std::min(kStrip, th - ys);
				for (int y = 0; y < sh; y++) {
					const size_t r0 = readAt(o, 0, ys + y);
					const ptrdiff_t step = ptrdiff_t(readAt(o, 1, ys + y)) - ptrdiff_t(r0);
					const uint32_t *pc = s_outC + r0, *pz = s_outZ + r0;
					uint8_t* oc = &rgba[size_t(y) * tw * 4];
					float* oh = &height[size_t(y) * tw];
					uint16_t* ot = J->triTag ? &tags[size_t(ys + y) * tw] : nullptr;
					for (int x = 0; x < tw; x++, pc += step, pz += step) {
						const uint32_t z = *pz & 0xFFFFFF, c = *pc;  // (c: 0xRRGGBBAA)
						oc[x * 4] = uint8_t(c >> 24), oc[x * 4 + 1] = uint8_t(c >> 16), oc[x * 4 + 2] = uint8_t(c >> 8), oc[x * 4 + 3] = z ? 255 : 0;
						oh[x] = z ? J->hLo + R * float(z) * (1.f / 16777215.f) : -1e30f;
						if (ot && !z) ot[x] = 0xFFFF;
					}
				}
				J->tile(J->user, x0, y0 + ys, tw, sh, rgba, height, J->triTag ? &tags[size_t(ys) * tw] : nullptr);
			}
			tm->read += uint32_t(nowMs() - tr);
			tm->tiles++;
		}
	for (GpuTex& g : tex) {
		if (g.cached) continue;  // (kept for the next map: s_cache)
		if (g.ok) C3D_TexDelete(&g.t);
		if (g.fok && !g.fShared) C3D_TexDelete(&g.f);
	}
	sessionClose();
	return true;
}

void mapGpuEnd() {
	if (!s_up && s_cache.empty() && !s_pack) return;  // (closed after each map: the cache and the pack still to let go)
	for (CachedTex& c : s_cache) cacheFree(c);
	std::vector<CachedTex>().swap(s_cache);
	sessionClose();
	if (s_pack) fclose(s_pack), s_pack = nullptr;
	s_packTried = false, std::vector<TexprepPackEntry>().swap(s_packIdx), s_packOf.clear();
	fprintf(stderr, "[3ds] mapgpu: textures placed in VRAM %u, in the linear heap %u; %u from the pack, %u built as RGBA; %u MB in all; %u ms reading the pack; %u kept from the map before, %u placed\n",
	        unsigned(s_vramTex), unsigned(s_linTex), unsigned(s_packTex), unsigned(s_rgbaTex), unsigned(s_texBytes >> 20), unsigned(s_packMs), unsigned(s_cacheHits), unsigned(s_cacheMisses));
}
#endif

#ifdef __3DS__
bool mapGpuHas(const uint8_t* gx, size_t bytes, uint32_t fmt) { return packFind(gx, bytes, fmt) >= 0; }
#endif
