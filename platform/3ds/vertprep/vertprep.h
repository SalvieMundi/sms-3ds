// Offline vertex pack (verts.pak): the GameCube display lists of the disc's J3D models decoded, once,
// into the packed host/PICA vertex layout the game draws from (gx::vtxFmtLayout) -- the same work the
// game's display-list cache does at run time (gx_fifo.cpp dlRecordPrimitive), lifted off the console's
// per-session path. A model's shape is a list of GX primitives indexed into its attribute arrays; this
// replays each list through the shared decode (gx_vertdec) and stores the resulting runs keyed by the
// list's bytes-hash, so the game finds a pre-built entry for a list it is about to record.
//
// Portable C++ (no 3DS calls, integer arithmetic), so the console's first-run pass and the PC/Linux
// tools make an identical pack from the player's disc.
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

#include "../pack/pak.h"  // pack::Writer (the list key hash is gx::hashDL/hashDLKey, in gx_vertdec.h)

namespace vertprep {

// verts.pak: header, then the blobs (in disc-file discovery order, so one disc file's lists sit in one
// contiguous range read in a single pass at archive load), then an index sorted by key (binary-searched
// at run time), then the disc files' groups.
//   char   magic[4] = "VTXP"
//   uint32 version
//   uint32 count          // number of lists
//   uint32 indexOff       // byte offset of the index
//   uint32 groupsOff      // byte offset of the groups section
//   ... blobs ...
//   Index[count], sorted by key: { uint64 key; uint32 blobOff; uint32 blobLen; }     @ indexOff
//   uint32 groupCount; Group[groupCount]; uint64 groupKeys[...]                       @ groupsOff
// A blob is one list's runs:
//   uint32 nruns
//   per run: { uint8 cls; uint8 hasBox; uint16 _pad; uint32 fmt; uint32 stride; uint32 nverts;
//              uint32 nidx; float box[6]; } then nverts*stride vertex bytes then nidx*uint32 indices.
inline const char* kMagic = "VTXP";
constexpr uint32_t kVersion = 2;

struct Index {  // one per list, written sorted by key
	uint64_t key;
	uint32_t blobOff, blobLen;
};

// The lists one disc file's models produced (#169's model, for vertices): so the game reads a stage's
// vertex blobs while it loads that disc file, in one coalesced pass, instead of one list at a time as
// they record. `name` is pack::fileNameHash of the disc file; first/count index into groupKeys.
struct Group {
	uint64_t name;
	uint32_t first, count;
};

// A decoded run (mirrors gx_fifo.cpp DlRun's serialisable fields): one class and packed format, its
// vertices already in host layout and its triangle/line indices relative to the run's first vertex.
struct Run {
	uint8_t cls;  // PrimClass: 0 tris, 1 lines, 2 points
	bool hasBox;
	uint32_t fmt, stride, nverts;
	float box[6];
	std::vector<uint8_t> verts;   // nverts * stride
	std::vector<uint32_t> idx;    // relative to the run's first vertex
};

// One display list's decoded result, keyed by the hash of its bytes.
struct List {
	uint64_t key;
	std::vector<Run> runs;
};

// Reads the disc image `iso`, decodes every J3D model's lists, and writes verts.pak into `outDir`.
// Returns false (and leaves no pack) on a read/parse/write failure. `log` (optional) receives one-line
// progress. Deterministic: the pack's bytes depend only on the disc. (Thin wrapper over run().)
bool generate(const char* iso, const char* outDir, FILE* log);

// What the make produced, for the first-run pass's log line.
struct VertprepStats {
	uint64_t models = 0;        // J3D models seen
	uint32_t lists = 0;         // lists indexed (the game serves these)
	uint32_t poisoned = 0;      // keys dropped for conflicting geometry (left as orphans; the game decodes them)
	uint32_t groups = 0;        // disc-file groups
	uint32_t bytesWritten = 0;  // verts.pak size
};
// Progress: called once per disc file as the walk advances (done of total).
typedef void (*VertprepProgress)(void* arg, uint32_t done, uint32_t total);

// The console's first-run entry (and the tools'): makes verts.pak in `outDir`, streaming each list's
// blob as it is decoded, so the whole pack need not fit in RAM. Returns nullptr on success, else a short
// error string (no pack is left). `st`/`progress` are optional. Memory is flat and small: only the index
// (a key, offset, length and 16-byte signature each) and the per-file key sets are held.
const char* run(const char* iso, const char* outDir, VertprepStats* st, VertprepProgress progress, void* progressArg);

// The packed vertex formats (the renderer's r_fmt) a J3D model file's shapes draw with, sorted; empty when
// the file is not a model with geometry. `buf` is the file as on the disc. (models.pak bakes for these.)
void shapeFormats(const uint8_t* buf, size_t n, std::vector<uint32_t>& fmts);

// Every packet of every shape of a J3D model file (`buf` as on the disc), decoded as the game's
// display-list cache decodes it (the runs and list key verts.pak holds for that list). Calls
// fn(arg, shape, packet, list) in shape then packet order; list is null for a packet that does not decode.
// Returns the shape count (0: not a model with geometry). (models.pak's per-shape vertex records.)
typedef void (*ShapePacketFn)(void* arg, uint32_t shape, uint32_t packet, const List* list);
// Shape `shape`'s vertex descriptor, low word (GX's VCD_LO: bit 0 the position matrix index, bits 1-8
// the texture coordinates' matrix indices, given by the lists when set), or 0.
uint32_t shapeVcdLo(const uint8_t* buf, size_t n, uint32_t shape);
// mtxRegs: per shape, the matrix-index registers (A, B) to decode its lists with (null: the arrays'
// defaults).
uint32_t decodeShapes(const uint8_t* buf, size_t n, ShapePacketFn fn, void* arg, const uint32_t* mtxRegs = nullptr);

}  // namespace vertprep
