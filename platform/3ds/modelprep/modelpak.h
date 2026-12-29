// models.pak: per J3D model file, what the renderer would otherwise work out at run time (memory
// model-pack-design, direct-model-draw-plan). The game finds a model's record when J3D loads it (decomp
// patch 3ds-0104, gx3ds_modelpak.cpp) by modelKey (the model's sections but TEX1, in host order, as the
// loader receives them) and reads it, whole, into GPU-readable memory, where it is used in place.
//
// A record holds:
//  - its shapes' vertices as the renderer's arena stores them (gx3ds_runprep.inc: duplicates merged,
//    triangles reordered where the shape's material allows, boxes per chunk of indices for culling), in
//    pages of one vertex size each with their 16-bit indices, so a shape draws from the record without
//    decoding its display lists or checking them;
//  - its baked TEV combiners (version 1's entries): a combiner is used only for a draw whose full TEV
//    cache key it was made for, so it is exact by construction;
//  - its materials (version 5), per set of load flags: each material's display list as J3D's own
//    makeDisplayList writes it, taken apart once: the register image its constant words make, and where
//    in the list each word lies that changes at run time (colours, textures, texture matrices), so a
//    draw sends those words and the renderer applies the image without reading the list. A model
//    loads with one set of flags: each set's materials lie after the record (outside Index.bytes, not
//    read with it), and the game reads only its own set's into its heap.
//
// Layout (little-endian, as both the console and the PC tool read and write it):
//   Header
//   Index[models]            sorted by (key, size)
//   records, 16-aligned: Record, then its tables (CPU part), then its pages' vertices and indices (GPU
//   part, 16-aligned). Offsets in a record count from the record's start.
#pragma once
#include <stdint.h>
#include <string.h>

namespace modelpak {

inline const char* kMagic = "MDLP";
constexpr uint32_t kVersion = 5;
inline const char* kFileName = "models.pak";

struct Header {
	char magic[4];
	uint32_t version;
	uint32_t models;       // index entries
	uint32_t indexOff;     // byte offset of Index[models]
	uint32_t layout;       // tevPackLayout() of the build that wrote it: the game refuses another
	uint32_t stageBytes;   // sizeof(PicaTevStage) * PICA_MAX_STAGES
	uint32_t tevBytes;     // sizeof(TevSetup)
	uint32_t entryBytes;   // one Entry, padded to 8
	uint32_t chunk;        // indices per culling box (the renderer's kChunk): the game refuses another
	uint32_t flags;        // kMerged | kReordered | kSpatial: how the runs were stored (the game's settings must match)
	uint32_t pad[2];
};
static_assert(sizeof(Header) == 48, "models.pak header");
enum : uint32_t { kMerged = 1, kReordered = 2, kSpatial = 4 };

struct Index {
	uint64_t key;    // modelKey of the model file
	uint32_t size;   // the bytes it hashed (a second check on the key)
	uint32_t off;    // its Record
	uint32_t bytes;  // the record's size
	uint32_t pad;
};
static_assert(sizeof(Index) == 24, "models.pak index");

// The start of a model's record.
struct Record {
	uint32_t bytes;           // the whole record
	uint16_t nshapes, pad0;   // SHP1's shapes, in its order (J3DShape::getIndex)
	uint32_t ngroups, nruns, npages, ncombiners;
	uint32_t shapesOff, groupsOff, runsOff, pagesOff, boxesOff, combinersOff;
	uint32_t gpuOff, gpuBytes;  // the pages' vertices and indices
	uint32_t nmatTables, matTablesOff;  // MatTable[nmatTables]
};
static_assert(sizeof(Record) == 64, "models.pak record");

// A shape: its packets (matrix groups) in SHP1's order.
struct Shape {
	uint32_t firstGroup;
	uint16_t ngroups;
	uint16_t material;  // its material (INF1: the last one its joint was given), 0xFFFF: none
	uint8_t ok;         // every packet decoded (else the game draws the shape the old way)
	uint8_t reorder;    // its material lets its triangles be reordered (runOrderWhy)
	uint8_t texDefault;  // texture coordinates whose matrix index comes from the registers, not the lists (bit c)
	uint8_t pnDefault;   // 1: the position matrix index comes from the registers
	// The matrix-index registers its lists were decoded with: J3DShape::draw's, from its material's
	// texgen matrices (J3DMaterial::setCurrentMtx). A vertex whose list gives no matrix index takes
	// its default from them. The game sends others for some draws (Mario's: identity in one pass, the
	// texgen's in another): the renderer takes a resident run's texture matrices from the batch, so a
	// draw passes its own for the coordinates in texDefault; a position default must match.
	uint32_t matA, matB;
};
static_assert(sizeof(Shape) == 20, "models.pak shape");

// A packet: the runs its display list decodes to, in order.
struct Group {
	uint64_t listKey;  // the key the display-list cache gives that list (gx::hashDLKey; verts.pak's)
	uint32_t firstRun;
	uint16_t nruns, pad;
	uint32_t verts;    // vertices its runs decode to (before merging)
	uint32_t pad1;
};
static_assert(sizeof(Group) == 24, "models.pak group");

// A page: vertices of one size, at most 65535, with the 16-bit indices of its runs (relative to its
// first vertex) and a box per `chunk` of those indices.
struct Page {
	uint32_t vtxOff, nverts, stride;
	uint32_t idxOff, nidx;
	uint32_t boxesOff, nchunks;
	uint32_t pad;
};
static_assert(sizeof(Page) == 32, "models.pak page");

// A run as the arena keeps it (gx3ds_backend.cpp arenaUpload's run information).
struct Run {
	uint8_t cls;      // 0 triangles, 1 lines, 2 points
	uint8_t flags;    // bit 0: triangles reordered; bit 1: box valid
	uint8_t pn;       // with per-vertex matrices: the highest position matrix index
	uint8_t page8;    // (unused)
	uint8_t tex[8];   // with per-vertex matrices: each coordinate's texture matrix index, 0xFF where it varies
	uint32_t page;
	uint32_t fmt, stride;
	uint32_t nverts;  // as decoded
	uint32_t nstored; // after merging
	uint32_t nidx;    // indices
	uint32_t nstore;  // with padding (whole triangles, even)
	uint32_t base;    // its first vertex in the page
	uint32_t at;      // its first index in the page's indices
	float rb[6];      // the box of its stored vertices (the arena's)
	float box[6];     // the decoded run's box, for culling it whole (valid with flags bit 1)
};
static_assert(sizeof(Run) == 96, "models.pak run");

// One set of load flags' materials: blobBytes at blobOff (from the record's start, past its end): a
// uint32_t[nmats], by MAT3 material index, each a MatEntry's offset in the blob (0: none, the material
// draws the old way), then the entries.
struct MatTable {
	uint32_t flags;  // the load flags masked with kMatFlagsMask
	uint32_t nmats, blobOff, blobBytes;
};
static_assert(sizeof(MatTable) == 16, "models.pak material table");
constexpr uint32_t kMatFlagsMask = 0x5D1F0000;  // the material-deciding load flags (modelprep's list)

// A material: its list's size, then MatBp[nbp], MatXf[nxf], MatSlot[nslots], 4-aligned. The image is
// natCompileMaterial's (gx_fifo.cpp) for that list: BP writes with their masks (konst colours as
// registers 256 + n), XF writes, in list order. A slot is a big-endian word of the list that the
// game's values replace: the BP word's low 24 bits, or the XF word.
struct MatEntry {
	uint16_t listBytes;
	uint16_t nbp, nxf, nslots;
	uint8_t texMask;  // maps whose image pointer the list sets (TX_SETIMAGE3: always a slot)
	uint8_t pad[7];
};
static_assert(sizeof(MatEntry) == 16, "models.pak material");
struct MatBp {
	uint16_t reg, pad;
	uint32_t v, mask;
};
struct MatXf {
	uint16_t addr, pad;
	uint32_t v;
};
struct MatSlot {
	uint16_t off;    // byte offset of the word in the list
	uint8_t kind;    // 0: MatBp[index], 1: MatXf[index]
	uint8_t map;     // TX_SETIMAGE3 of map - 1 (the image pointer), else 0
	uint16_t index, pad;
};
static_assert(sizeof(MatBp) == 12 && sizeof(MatXf) == 8 && sizeof(MatSlot) == 8, "models.pak material parts");

// The fixed part of an entry; the combiner stages and the translated TevSetup follow it.
struct EntryHead {
	uint64_t key;     // the TEV cache key (tevCacheKey) the combiner answers
	uint8_t translated, nstages, bufRgb, bufAlpha;
	uint32_t bufColor;
};
static_assert(sizeof(EntryHead) == 16, "models.pak entry head");

inline uint32_t entryBytes(uint32_t stageBytes, uint32_t tevBytes) {
	return (uint32_t(sizeof(EntryHead)) + stageBytes + tevBytes + 7u) & ~7u;
}

// A model's key: its sections in file order, each tag, length and contents, but TEX1 left out. The
// arena strip (#278/#290, strip_3ds.cpp) rewrites a stage archive's models as they load without the
// TEX1 pixels the texture pack serves (so the file's size and bytes change, and TEX1 is the last
// section), while the combiners hang on MAT3 and the shapes' vertex formats only. p: the file in host
// order (sections' tag and length words swapped), n: its length. hash(p, n, seed) is gx::hashBytes.
// Returns 0 for a file whose sections run past n; bytes: what was hashed.
template <class Hash>
uint64_t modelKey(const uint8_t* p, uint32_t n, Hash hash, uint32_t& bytes) {
	bytes = 0;
	if (n < 0x20) return 0;
	uint32_t count;
	memcpy(&count, p + 0x0C, 4);
	uint64_t h = hash(p, 8, 0);  // magic and kind
	for (uint32_t i = 0, at = 0x20; i < count; i++) {
		uint32_t tag, len;
		if (at + 8 > n) return 0;
		memcpy(&tag, p + at, 4);
		memcpy(&len, p + at + 4, 4);
		if (len < 8 || len > n - at) return 0;
		if (tag != 0x54455831u) {  // 'TEX1'
			h = hash(p + at, len, h);
			bytes += len;
		}
		at += len;
	}
	return h ? h : 1;
}

}  // namespace modelpak
