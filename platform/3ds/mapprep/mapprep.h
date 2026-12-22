// mapprep (#89): the bottom screen's maps, each stage drawn from straight above, made from the
// player's own disc image once (like texprep's pack) into one file the game reads them from. Portable
// C++ with no 3DS calls: the console's first-run pass and the PC tool (tools/mapprep) share it.
#pragma once
#include <stddef.h>
#include <stdint.h>

// The pack, dir/maps.pak: a header, then the blocks and grids as they were made, then the index.
//   Blocks: a map cut into 64 x 64 blocks, ETC1 (2048 bytes), and its water mask at half the map's
//   resolution in 32 x 32 blocks of 4-bit grey (512 bytes); each kept once, by its content's hash.
//   A map: its grid, one uint64 per block, row by row: a block's hash, or MAPPREP_SOLID | its colour
//   (0xRRGGBB) when it is one colour all over; then the water's: a hash, or 0 (dry) / 1 (all water).
#define MAPPREP_PACK_NAME "maps.pak"
#define MAPPREP_PACK_VERSION 11  // (2: the GPU-drawn maps, block hashes with their top bit clear; 3: Ricco Harbor's episodes regrouped; 4: movers drawn with their placed x and z turns; 5: trees and more as movers, marked objects left out, sprites' tops; 6: baked wooden blocks tinted, the Sand Bird's body; 7: crates and the big windmill's platforms as movers, 1-ups and the Airstrip's FLUDD left out; 8: manholes as movers, with their underside; 9: the hotel of the later episodes (delfino1-4) in four levels: its floors and the vents; 10: episodes sharing a map make only their movers; 11: egg blocks' white parts cut from their spots halfway between the two)
#define MAPPREP_SOLID 0x8000000000000000ull
#define MAPPREP_BLOCK 64
struct MapprepPackHeader {
	char magic[4];  // "MAPP"
	uint32_t version;
	uint32_t blocks, blocksOffset;  // the block index: that many MapprepBlock
	uint32_t maps, mapsOffset;      // then that many MapprepMap
};
struct MapprepBlock {
	uint64_t hash;
	uint32_t offset;
	uint16_t bytes;
	uint8_t kind, pad;  // 0: map (ETC1), 1: water (4-bit grey)
};
struct MapprepMap {
	char name[24];       // the stage archive ("bianco0"), with "-l<n>" for a layer of a layered one
	char sameMap[24];    // set: its map is that entry's (an episode drawn the same), and this has no grid of its own
	char sameWater[24];  // set: its water is that entry's, or "none": no water effects
	uint16_t w, h;       // the map's size in pixels
	uint16_t nx, ny;     // its blocks across and down
	uint32_t grid;       // the grid's offset (none: 0): nx * ny map entries, then nx * ny water ones (none: 0 there)
	uint32_t movers, moversBytes;  // the moving objects' sheet (RGBA8), and its manifest after it (text)
	uint16_t moversW, moversH;
	float x0, z0, unitsPerPixel;   // the world position of the map's top left pixel, and its scale
};
static_assert(sizeof(MapprepPackHeader) == 24 && sizeof(MapprepBlock) == 16 && sizeof(MapprepMap) == 108, "the pack's layout");

struct MapprepStats {
	uint32_t maps, mapsDone;  // maps to make (stage archives and their layers), and made
	uint32_t blocks;          // blocks written (each once)
	uint64_t bytesWritten;
	uint32_t msMaps;          // summed over the threads
	uint32_t peakHeld;        // the memory budget's highest use, MB
	uint32_t skipped;         // maps left out: no room for their buffers
};
// Runs fn(arg) on n threads and returns when all are done (texprep's TexprepParallel).
typedef void (*MapprepParallel)(void (*fn)(void*), void* arg, int n);
// Every stage's maps from the disc image at iso into dir/maps.pak (dir made if missing; written whole or
// not at all): one map at a time on the calling thread, each map's drawing shared out among `threads`
// threads through parallel (called again for each drawing step). budgetMB: unused (0). Returns 0, or a
// message saying what failed ("stopped" after mapprepStop).
const char* mapprepRun(const char* iso, const char* dir, int threads, MapprepParallel parallel, uint32_t budgetMB,
                       MapprepStats* stats);
// A layered stage's layers ("monte3", "delfino0", "dolpic5"...): n maps, layer i for Mario's heights
// heights[2i]..heights[2i + 1] (they overlap: the bottom screen takes the narrowest). False: one map.
bool mapprepLayers(const char* scene, const float** heights, int* n);
// A running mapprepRun's progress, and the map it last started (any thread, any time).
void mapprepLive(MapprepStats* s, char* name, size_t n);
// Asks a running mapprepRun to stop (its threads end after their current map).
void mapprepStop();
// A thread of its own for reading ahead: the next stage's archive read from the disc image and unpacked
// while this one's map is made (start: null when it could not start one; join waits for it to end).
// Without it each archive is read when its map starts.
typedef void* (*MapprepStart)(void (*fn)(void*), void* arg);
typedef void (*MapprepJoin)(void* thread);
void mapprepSetReader(MapprepStart start, MapprepJoin join);
// A pool for the big per-pixel buffers, tried before the heap (blocks of 64 KB and more): alloc returns
// null when it has no room; owns says whether a block is the pool's (the console: its linear heap).
void mapprepSetBigMemory(void* (*alloc)(size_t), void (*release)(void*), bool (*owns)(void*));
// The map area: memory given once, before mapprepRun, that only the maps' buffers use (each map gives all
// of it back, so the next finds it in one piece). Up to four blocks (the console: most of its linear heap
// and a block of its heap). With one, the big-memory pool above is not used. Clear it after the run,
// before freeing the blocks.
void mapprepArenaAdd(void* base, size_t bytes);
void mapprepArenaInfo(size_t* total, size_t* peak, size_t* largestFree);
void mapprepArenaClear();
// The heap the run keeps for its archive slots (the disc's largest stage archive unpacked, twice, and once
// as read): leave it out of the map area.
size_t mapprepSharedBytes(const char* iso);
// The maps' drawing on the console's GPU (platform/3ds/mapprep/mapgpu_3ds.cpp): a proof of concept, drawn
// beside the CPU's and compared with it (MAPPREP_GPU). A map's solid surfaces as triangles in map pixels,
// grouped by texture; the GPU draws them in tiles and hands each tile back as it is read.
struct MapGpuVert { float x, y, z, u, v; uint8_t c[4]; };  // map pixels, height; GX texture coordinates (v = 0: top row); colour
struct MapGpuLevel { const uint8_t* rgba; uint32_t w, h; };  // RGBA, top row first
struct MapGpuTex {
	const MapGpuLevel* levels;  // each level half the one before
	uint32_t nLevels;
	bool wrapS, wrapT;
	const MapGpuLevel* full;  // alpha-tested: the full size, whose alpha the test reads (thin meshes stay); else null
	uint8_t avg[4];           // the texture's average (its smallest mip), that the fade turns it toward
	// In the texture pack (the GPU side's mapprepSetGpuHas said so): its GX level 0 (what the pack's hash is
	// of), its GX format, and the finest level the map takes (0: the full size); levels and full then null
	const uint8_t* gx;
	size_t gxBytes;
	uint32_t gxFmt;
	uint8_t finest;
	bool alphaTested;  // (its level 0 then bound alone too, for the alpha test)
};
struct MapGpuBatch { int tex; bool alphaTest; uint8_t fade; uint32_t first, count; bool fill; };  // fill: drawn only where no solid face drew  // verts[first..first + count), 3 a triangle; tex -1: none; fade 0..255 toward the average
struct MapGpuJob {
	const MapGpuVert* verts;
	const MapGpuTex* texs;
	const MapGpuBatch* batches;
	uint32_t nTexs, nBatches;
	int w, h;           // the map, in pixels
	float hLo, hHi;     // its heights (the depth range)
	float lodBias;
	const uint8_t* ref;  // the CPU's drawing of the same (RGBA, w x h): the first tile ever finds the GPU's orientation against it
	const uint16_t* triTag;  // each triangle's material (verts / 3 of them; 0xFFFF none): drawn again for the material map, if given
	// each tile, as read: its place and size, its colour (RGBA, top row first, tw a row), heights (-1e30: nothing
	// drawn) and materials (null without triTag)
	void (*tile)(void* user, int x0, int y0, int tw, int th, const uint8_t* rgba, const float* height, const uint16_t* tag);
	void* user;
	// Or (when given, and the read tile lies as the map does): the tile as read, untouched: colour words
	// (0xRRGGBBAA), depth words (low 24 bits; 0: nothing drawn, else hLo + (hHi - hLo) * z / 0xFFFFFF), stride
	// words a row (below 0: the rows run upward from colour and depth, the map's first row); materials as tile. Read once, into the map, on the threads (the RGBA and float copy before
	// was a second pass over every pixel, on one thread).
	void (*tileRaw)(void* user, int x0, int y0, int tw, int th, const uint32_t* colour, const uint32_t* depth, int stride, const uint16_t* tag);
};
struct MapGpuTimes { uint32_t upload, prep, draw, read, tiles; };  // ms: textures, vertices into the GPU's buffer, drawing (waited for), readback
typedef bool (*MapprepGpuDraw)(const MapGpuJob* job, MapGpuTimes* times);
void mapprepSetGpuDraw(MapprepGpuDraw draw);
// Whether the GPU side has a texture ready-made (the texture pack): then its levels aren't built here
typedef bool (*MapprepGpuHas)(const uint8_t* gx, size_t bytes, uint32_t fmt);
void mapprepSetGpuHas(MapprepGpuHas has);
// The PC tool's command line (tools/mapprep/main.cpp).
int mapprepTool(int argc, char** argv);
