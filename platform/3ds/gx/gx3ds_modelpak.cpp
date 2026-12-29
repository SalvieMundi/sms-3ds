// models.pak on the console (modelpak.h; memory model-pack-design, direct-model-draw-plan). J3D's
// model load (decomp patch 3ds-0104) calls SMS3DS_ModelLoad on the game thread with the model's bytes:
// the model is hashed and its record read, whole, into GPU-readable memory. Then
// - its baked TEV combiners are queued for the render thread, which takes them at its next frame
//   (gx3ds_backend.cpp bakedTake) and uses one for a draw whose full TEV cache key it was made for,
//   instead of translating;
// - each of its shapes is given its part of the record (decomp patch 3ds-0105: SMS3DS_ModelShape, kept
//   in the J3DShape and sent with its draws), and the GX thread draws the shape's runs from the record
//   (gx_fifo.cpp natRecDraw) instead of decoding, recording and checking its display lists.
// - each of its materials is given its entry for the flags the model was loaded with (decomp patch
//   3ds-0107: SMS3DS_ModelMaterial, kept in the J3DMaterial): the list's registers taken apart once, so
//   a draw sends only the words that change (SMS3DS_ModelMatSend) and the GX thread never reads the list.
// Records of models in the stage's heap go at the stage clear (the game thread waits for it, so
// nothing is loaded meanwhile); the others (Mario's, the common archives') stay.
// settings.txt models_pak: off, on, check (shapes drawn the old way, their runs compared with the
// record's once each).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "gx_internal.h"                 // gx::hashBytes (the 3DS branch the tool copies)
#include "../modelprep/modelpak.h"
#include "../pica/pica_draw.h"

namespace gx {
void appendRecordRun(PrimClass cls, uint32_t fmt, uint32_t stride, const uint8_t* pageBase, uint32_t base, uint32_t nstored,
                     const uint16_t* ix, uint32_t nstore, uint32_t nidx, const float* chunkBox, uint32_t at, const float rb[6],
                     uint32_t flags, uint8_t pn, const uint8_t tex[8], uint32_t nverts);
bool arenaRunView(const ArenaRef& ref, uint32_t stride, const uint8_t** verts, uint32_t* nstored, const uint16_t** ix,
                  uint32_t* nstore, uint32_t* vb, uint32_t* flags);
uint32_t arenaStoreFlags();
uint32_t arenaChunk();
}  // namespace gx
extern "C" uint32_t GXPC_ModelMatStats[4];  // gx_fifo.cpp natModelMat: ops, applied, same as the last, check differences
extern "C" int GXPC_ModelMatOp(uint32_t entry, const void* list, uint32_t size, const uint32_t* vals, uint32_t n, int check);

extern "C" int GX3DS_ModelPakMode = 0;  // 0 off, 1 on, 2 check
extern "C" void GX3DS_SetModelPak(int mode) { GX3DS_ModelPakMode = mode; }

namespace {

const char* kPath = "sdmc:/sms/models.pak";

struct Pak {
	FILE* f = nullptr;
	modelpak::Header hd{};
	std::vector<modelpak::Index> index;
	bool tried = false, ok = false;
	bool shapes = false;  // its runs were stored as the arena stores them now
};
Pak s_pak;

// A model's record, read whole into linear memory (GPU-readable: its pages are drawn in place). Kept
// by key: a model file loaded twice shares one.
struct Rec {
	uint64_t key;
	uint32_t size, bytes, refs;
	uint8_t* mem;
	uint32_t off;                                      // its place in the pack (its material blobs follow)
	std::vector<std::pair<uint32_t, uint8_t*>> blobs;  // material blobs read (blobOff, heap copy)
};
std::vector<Rec*> s_recs;  // game thread (the stage clear while it waits)
Rec* s_last = nullptr;     // the record of the model being loaded (SMS3DS_ModelLoad, then its shapes)

// A shape's part of its model's record (SMS3DS_ModelShape): what the GX thread checks a draw against
// and draws from.
struct RecShape {
	Rec* rec;
	const modelpak::Shape* shape;
	uint32_t pos, nrm, col;  // the model's arrays (J3DShape::draw's CP values, as the record was made with)
	const void* model;       // its J3DModelData (the stage clear frees those in the stage's heap)
	RecShape* next;
	bool checked;            // check mode: compared once (GX thread)
};
RecShape* s_shapes = nullptr;  // (a model's material holder too: shape null, one per model with entries)
uint32_t s_lastFlags = 0;      // the load flags of the model being loaded (masked: kMatFlagsMask)
const void* s_lastModel = nullptr;  // the model data whose materials were last given entries
const uint8_t* s_lastBlob = nullptr;
uintptr_t s_heapLo = 0, s_heapHi = 0;  // the stage's heap (SMS3DS_StageHeap)
uint32_t s_recBytes = 0;               // records in memory
uint32_t s_matBytes = 0;               // material blobs in memory
uint32_t s_lastNmats = 0;
// The GX thread's images of the entries it was sent (modelpakMatImg); freed at the stage clear (every
// record the render thread had naming one is done by then, and the GX thread waits).
std::unordered_map<uint32_t, gx::ModelMatImg*> s_matImgs;

// The GX thread's counts since the last stage clear (read there while it waits).
uint32_t s_shapesDrawn = 0, s_chkShapes = 0, s_chkRuns = 0, s_chkBad = 0, s_chkOrder = 0, s_chkNoHold = 0, s_chkLogged = 0;

std::mutex s_mu;                 // the queue: game thread appends, render thread takes
std::vector<uint8_t> s_pending;  // whole entries, back to back (hd.entryBytes each)
std::atomic<bool> s_have{false};  // set with the queue (released after it), so the render thread
                                  // checks one flag per miss instead of taking the lock

// Models found since the last stage clear (game thread; the stage clear reads it while the game thread
// waits for it): for the one line per stage that says the pack was used.
uint32_t s_found = 0;

// The build's own layout signature (gx3ds_backend.cpp, from the shared TEV core), set before the
// first model loads; the pack is refused unless the tool that wrote it had the same.
uint32_t s_layout = 0, s_stageBytes = 0, s_tevBytes = 0;

void loadOnce() {
	if (s_pak.tried) return;
	s_pak.tried = true;
	FILE* f = fopen(kPath, "rb");
	if (!f) {
		fprintf(stderr, "[modelpak] %s not found: off\n", kPath);
		return;
	}
	modelpak::Header& hd = s_pak.hd;
	if (fread(&hd, sizeof hd, 1, f) != 1 || memcmp(hd.magic, modelpak::kMagic, 4) != 0 ||
	    hd.version != modelpak::kVersion) {
		fprintf(stderr, "[modelpak] %s: not a version %u pack: off\n", kPath, unsigned(modelpak::kVersion));
		fclose(f);
		return;
	}
	if (hd.layout != s_layout || hd.stageBytes != s_stageBytes || hd.tevBytes != s_tevBytes ||
	    hd.entryBytes != modelpak::entryBytes(s_stageBytes, s_tevBytes)) {
		fprintf(stderr, "[modelpak] %s: made by a build with other structures (layout %08lx, this one %08lx): off\n",
		        kPath, (unsigned long)hd.layout, (unsigned long)s_layout);
		fclose(f);
		return;
	}
	s_pak.index.resize(hd.models);
	if (hd.models && (fseek(f, long(hd.indexOff), SEEK_SET) != 0 ||
	                  fread(s_pak.index.data(), sizeof(modelpak::Index), hd.models, f) != hd.models)) {
		fprintf(stderr, "[modelpak] %s: index read failed: off\n", kPath);
		fclose(f);
		s_pak.index.clear();
		return;
	}
	s_pak.f = f;
	s_pak.ok = true;
	s_pak.shapes = hd.flags == gx::arenaStoreFlags() && hd.chunk == gx::arenaChunk();
	fprintf(stderr, "[modelpak] %s: %u models, %u-byte entries%s\n", kPath, unsigned(hd.models), unsigned(hd.entryBytes),
	        s_pak.shapes ? "" : "; its shapes stored otherwise than the arena stores them now: drawn the old way");
}

const modelpak::Index* findModel(uint64_t key, uint32_t size) {
	const modelpak::Index* b = s_pak.index.data();
	const modelpak::Index* e = b + s_pak.index.size();
	const modelpak::Index* it = std::lower_bound(b, e, key, [](const modelpak::Index& x, uint64_t k) { return x.key < k; });
	for (; it != e && it->key == key; ++it)
		if (it->size == size) return it;
	return nullptr;
}

}  // namespace

// gx3ds_backend.cpp: its structures' signature, before any model loads (GX3DS init).
extern "C" void GX3DS_ModelPakLayout(uint32_t layout, uint32_t stageBytes, uint32_t tevBytes) {
	s_layout = layout, s_stageBytes = stageBytes, s_tevBytes = tevBytes;
}

// Decomp patch 3ds-0104: J3DModelLoaderDataBase::load, on the game thread, before the loader reads
// the model (so the bytes are the file as loaded, host order: the port swapped them as the resource
// came in, as the tool does with port_endian_j3d).
extern "C" void SMS3DS_ModelLoad(const void* data, unsigned flags) {
	s_last = nullptr;
	if (!GX3DS_ModelPakMode || !data) return;
	const uint8_t* p = static_cast<const uint8_t*>(data);
	if (memcmp(p, "2D3J", 4) != 0 && memcmp(p, "J3D2", 4) != 0) return;  // (the magic as a host word)
	uint32_t size;
	memcpy(&size, p + 8, 4);
	if (size < 0x20 || size > (32u << 20)) return;
	s_lastFlags = flags & modelpak::kMatFlagsMask;
	s_lastModel = nullptr;
	s_lastBlob = nullptr;
	loadOnce();
	if (!s_pak.ok) return;
	uint32_t keyBytes = 0;
	const uint64_t key = modelpak::modelKey(p, size, gx::hashBytes, keyBytes);
	const modelpak::Index* ix = key ? findModel(key, keyBytes) : nullptr;
	if (!ix || ix->bytes < sizeof(modelpak::Record)) return;
	Rec* r = nullptr;
	for (Rec* x : s_recs)
		if (x->key == key && x->size == keyBytes) r = x;
	if (!r) {
		uint8_t* mem = static_cast<uint8_t*>(pica_linear_alloc(ix->bytes));
		if (!mem) return;
		if (fseek(s_pak.f, long(ix->off), SEEK_SET) != 0 || fread(mem, 1, ix->bytes, s_pak.f) != ix->bytes ||
		    reinterpret_cast<const modelpak::Record*>(mem)->bytes != ix->bytes) {
			pica_linear_free_block(mem);
			return;
		}
		pica_flush(mem, ix->bytes);
		r = new Rec{key, keyBytes, ix->bytes, 0, mem, ix->off, {}};
		s_recs.push_back(r);
		s_recBytes += ix->bytes;
	}
	s_found++;
	s_last = r;
	const modelpak::Record& hd = *reinterpret_cast<const modelpak::Record*>(r->mem);
	const size_t bytes = size_t(hd.ncombiners) * s_pak.hd.entryBytes;
	if (!bytes || hd.combinersOff + bytes > r->bytes) return;
	std::lock_guard<std::mutex> lk(s_mu);
	s_pending.insert(s_pending.end(), r->mem + hd.combinersOff, r->mem + hd.combinersOff + bytes);
	s_have.store(true, std::memory_order_release);
}

// Decomp patch 3ds-0105: after J3D loaded the model SMS3DS_ModelLoad just saw, for each of its shapes
// (index: SHP1's), with the model's arrays as its draws will send them. Null: the shape draws the old way.
extern "C" void* SMS3DS_ModelShape(const void* model, uint32_t index, uint32_t pos, uint32_t nrm, uint32_t col) {
	if (GX3DS_ModelPakMode < 1 || !s_last || !s_pak.shapes) return nullptr;
	const modelpak::Record& hd = *reinterpret_cast<const modelpak::Record*>(s_last->mem);
	if (index >= hd.nshapes) return nullptr;
	const modelpak::Shape* sh = reinterpret_cast<const modelpak::Shape*>(s_last->mem + hd.shapesOff) + index;
	if (!sh->ok || !sh->ngroups) return nullptr;
	RecShape* rs = static_cast<RecShape*>(malloc(sizeof(RecShape)));
	if (!rs) return nullptr;
	*rs = RecShape{s_last, sh, pos, nrm, col, model, s_shapes, false};
	s_shapes = rs;
	s_last->refs++;
	return rs;
}

// Decomp patch 3ds-0107: after J3D loaded the model SMS3DS_ModelLoad just saw, for each of its
// materials (index: MAT3's): its entry for the flags the model was loaded with, or null (the material's
// list goes as before). The first call for a model reads its flag set's blob (heap: only the GX thread
// and the game thread read entries) and holds the record for the model.
extern "C" void* SMS3DS_ModelMaterial(const void* model, uint32_t index) {
	if (GX3DS_ModelPakMode < 1 || !s_last || !model) return nullptr;
	Rec* r = s_last;
	const modelpak::Record& hd = *reinterpret_cast<const modelpak::Record*>(r->mem);
	if (model != s_lastModel) {
		s_lastModel = model;
		s_lastBlob = nullptr;
		const modelpak::MatTable* tabs = reinterpret_cast<const modelpak::MatTable*>(r->mem + hd.matTablesOff);
		const modelpak::MatTable* t = nullptr;
		for (uint32_t i = 0; i < hd.nmatTables && hd.matTablesOff + (i + 1) * sizeof *tabs <= r->bytes; i++)
			if (tabs[i].flags == s_lastFlags) t = &tabs[i];
		if (!t || !t->blobBytes) return nullptr;
		uint8_t* blob = nullptr;
		for (auto& b : r->blobs)
			if (b.first == t->blobOff) blob = b.second;
		if (!blob) {
			blob = static_cast<uint8_t*>(malloc(t->blobBytes));
			if (!blob) return nullptr;
			if (fseek(s_pak.f, long(r->off + t->blobOff), SEEK_SET) != 0 || fread(blob, 1, t->blobBytes, s_pak.f) != t->blobBytes) {
				free(blob);
				return nullptr;
			}
			r->blobs.push_back({t->blobOff, blob});
			s_matBytes += t->blobBytes;
		}
		RecShape* holder = static_cast<RecShape*>(malloc(sizeof(RecShape)));
		if (!holder) return nullptr;
		*holder = RecShape{r, nullptr, 0, 0, 0, model, s_shapes, false};
		s_shapes = holder;
		r->refs++;
		s_lastBlob = blob;
		s_lastNmats = t->nmats;
	}
	if (!s_lastBlob || index >= s_lastNmats) return nullptr;
	uint32_t off;
	memcpy(&off, s_lastBlob + index * 4, 4);
	return off ? const_cast<uint8_t*>(s_lastBlob + off) : nullptr;
}

// Decomp patch 3ds-0107 (J3DMaterial::load, game thread): the material's list as its entry's values,
// read from the list (big-endian words at the slots' offsets; a BP word's data bits).
extern "C" int SMS3DS_ModelMatSend(void* mat, const void* list, uint32_t size, int eligible) {
	const modelpak::MatEntry* e = static_cast<const modelpak::MatEntry*>(mat);
	if (!e || !list || e->listBytes != size || (GX3DS_ModelPakMode == 1 && !eligible) || !GX3DS_ModelPakMode) return 0;
	const modelpak::MatSlot* sl = reinterpret_cast<const modelpak::MatSlot*>(
	    reinterpret_cast<const uint8_t*>(e + 1) + e->nbp * sizeof(modelpak::MatBp) + e->nxf * sizeof(modelpak::MatXf));
	const uint32_t n = e->nslots;
	if (n > 256) return 0;
	uint32_t v[256];
	const uint8_t* l = static_cast<const uint8_t*>(list);
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t* w = l + sl[i].off;
		const uint32_t x = uint32_t(w[0]) << 24 | uint32_t(w[1]) << 16 | uint32_t(w[2]) << 8 | w[3];
		v[i] = sl[i].kind == 0 ? x & 0xFFFFFF : x;
	}
	const bool check = GX3DS_ModelPakMode == 2;
	if (!GXPC_ModelMatOp(uint32_t(uintptr_t(e)), list, size, v, n, check)) return 0;
	return check ? 0 : 1;
}

// Decomp patch 3ds-0105 (J3DShape::draw, game thread): whether a draw with these arrays can take the
// shape's record. Outside the native draw buffers a shape sends its op only then: one that cannot
// (skinned or deformed in software: its arrays are a per-frame copy) keeps its calls, as before.
// The fields read never change after SMS3DS_ModelShape.
extern "C" int SMS3DS_ModelShapeFits(const void* rec, uint32_t pos, uint32_t nrm, uint32_t col) {
	const RecShape* r = static_cast<const RecShape*>(rec);
	return GX3DS_ModelPakMode == 1 && r && r->pos == pos && r->nrm == nrm && r->col == col;
}

// Decomp patch 3ds-0077's caller (TApplication, after it freed the stage's heap and before the stage
// clear): that heap's range, so the stage clear knows which models went with it.
extern "C" void SMS3DS_StageHeap(const void* start, const void* end) {
	s_heapLo = uintptr_t(start), s_heapHi = uintptr_t(end);
}

namespace gx {

// The render thread, once a frame: the entries queued since, swapped out (false when none).
bool modelpakTake(std::vector<uint8_t>& out, uint32_t& entryBytes) {
	if (!s_have.load(std::memory_order_acquire)) return false;
	std::lock_guard<std::mutex> lk(s_mu);
	s_have.store(false, std::memory_order_relaxed);
	if (s_pending.empty()) return false;
	out.swap(s_pending);
	s_pending.clear();
	entryBytes = s_pak.hd.entryBytes;
	return true;
}

// The render thread's stage clear (the game thread waits in GX3DS_StageClear, the GX thread has
// drawn its last, the arena's generation has moved on, so no copy of a record page is left in VRAM):
// what the stage left behind queued is dropped with its entries, the records of models in the stage's
// heap are freed, and one line says how much of the pack the stage used (served: the backend's count
// of combiners used).
void modelpakStageClear(uint32_t served) {
	if (GX3DS_ModelPakMode) {
		fprintf(stderr, "[modelpak] the stage just left: %lu models found, %lu combiners served, %lu shapes drawn from records, "
		        "%lu materials from entries (%lu applied, %lu as the last)\n",
		        (unsigned long)s_found, (unsigned long)served, (unsigned long)s_shapesDrawn, (unsigned long)GXPC_ModelMatStats[0],
		        (unsigned long)GXPC_ModelMatStats[1], (unsigned long)GXPC_ModelMatStats[2]);
		if (GX3DS_ModelPakMode == 2)
			fprintf(stderr, "[modelpak] check: %lu material ops compared, %lu differing\n", (unsigned long)GXPC_ModelMatStats[0],
			        (unsigned long)GXPC_ModelMatStats[3]);
		if (GX3DS_ModelPakMode == 2)
			fprintf(stderr, "[modelpak] check: %lu shapes, %lu runs compared, %lu differing, %lu stored in another order; "
			        "%lu shapes whose draws the record does not fit\n",
			        (unsigned long)s_chkShapes, (unsigned long)s_chkRuns, (unsigned long)s_chkBad, (unsigned long)s_chkOrder,
			        (unsigned long)s_chkNoHold);
	}
	{
		memset(GXPC_ModelMatStats, 0, sizeof GXPC_ModelMatStats);
	}
	for (auto& kv : s_matImgs) delete kv.second;
	s_matImgs.clear();
	s_found = 0;
	s_shapesDrawn = s_chkShapes = s_chkRuns = s_chkBad = s_chkOrder = s_chkNoHold = 0;
	{
		std::lock_guard<std::mutex> lk(s_mu);
		std::vector<uint8_t>().swap(s_pending);
		s_have.store(false, std::memory_order_relaxed);
	}
	for (RecShape** pp = &s_shapes; *pp;) {
		RecShape* rs = *pp;
		const uintptr_t m = uintptr_t(rs->model);
		if (m >= s_heapLo && m < s_heapHi) {
			*pp = rs->next;
			rs->rec->refs--;
			free(rs);
		} else {
			pp = &rs->next;
		}
	}
	uint32_t kept = 0, freed = 0;
	for (size_t i = 0; i < s_recs.size();) {
		Rec* r = s_recs[i];
		if (r->refs) {
			kept += r->bytes;
			i++;
			continue;
		}
		freed += r->bytes;
		s_recBytes -= r->bytes;
		for (auto& b : r->blobs) {
			const modelpak::Record& hd = *reinterpret_cast<const modelpak::Record*>(r->mem);
			const modelpak::MatTable* tabs = reinterpret_cast<const modelpak::MatTable*>(r->mem + hd.matTablesOff);
			for (uint32_t i = 0; i < hd.nmatTables; i++)
				if (tabs[i].blobOff == b.first) {
					s_matBytes -= tabs[i].blobBytes;
					break;
				}
			free(b.second);
		}
		pica_linear_free_block(r->mem);
		delete r;
		s_recs[i] = s_recs.back();
		s_recs.pop_back();
	}
	s_last = nullptr;
	s_lastModel = nullptr;
	s_lastBlob = nullptr;
	if (GX3DS_ModelPakMode && (kept || freed))
		fprintf(stderr, "[modelpak] records: %lu KB freed, %lu KB kept; material entries: %lu KB kept\n", (unsigned long)freed >> 10,
		        (unsigned long)kept >> 10, (unsigned long)s_matBytes >> 10);
}

// The GX thread: whether a shape's draw can take its record (rec: the op's; the arrays and groups it
// sends must be those the record was made with).
bool modelpakShapeHolds(uint32_t rec, uint32_t pos, uint32_t nrm, uint32_t col, uint32_t ngroups, uint32_t matA,
                        uint32_t matB) {
	const RecShape* r = reinterpret_cast<const RecShape*>(uintptr_t(rec));
	(void)matB;
	return r && r->pos == pos && r->nrm == nrm && r->col == col && r->shape->ngroups == ngroups &&
	       (!r->shape->pnDefault || ((r->shape->matA ^ matA) & 63) == 0);
}

// Draws group gi of the shape from its record: its runs into the batch (offscreen: true for a run to
// leave out, given its box and vertices). Returns the vertices its runs decode to.
uint32_t modelpakDrawGroup(uint32_t rec, uint32_t gi, uint32_t matA, uint32_t matB,
                           bool (*offscreen)(const float* box, uint32_t nverts)) {
	const RecShape* r = reinterpret_cast<const RecShape*>(uintptr_t(rec));
	const uint8_t* m = r->rec->mem;
	const modelpak::Record& hd = *reinterpret_cast<const modelpak::Record*>(m);
	const modelpak::Group& g = reinterpret_cast<const modelpak::Group*>(m + hd.groupsOff)[r->shape->firstGroup + gi];
	const modelpak::Run* runs = reinterpret_cast<const modelpak::Run*>(m + hd.runsOff) + g.firstRun;
	const modelpak::Page* pages = reinterpret_cast<const modelpak::Page*>(m + hd.pagesOff);
	if (gi == 0) s_shapesDrawn++;
	// The texture matrix of each coordinate that takes it from the registers: this draw's.
	const uint8_t def = r->shape->texDefault;
	const uint8_t now[8] = {uint8_t(matA >> 6 & 63),  uint8_t(matA >> 12 & 63), uint8_t(matA >> 18 & 63),
	                        uint8_t(matA >> 24 & 63), uint8_t(matB & 63),        uint8_t(matB >> 6 & 63),
	                        uint8_t(matB >> 12 & 63), uint8_t(matB >> 18 & 63)};
	for (uint32_t i = 0; i < g.nruns; i++) {
		const modelpak::Run& x = runs[i];
		if ((x.flags & 2) && offscreen(x.box, x.nverts)) continue;
		const modelpak::Page& pg = pages[x.page];
		uint8_t tex[8];
		for (int c = 0; c < 8; c++) tex[c] = ((def >> c) & 1) ? now[c] : x.tex[c];
		appendRecordRun(PrimClass(x.cls), x.fmt, x.stride, m + pg.vtxOff, x.base, x.nstored,
		                reinterpret_cast<const uint16_t*>(m + pg.idxOff) + x.at, x.nstore, x.nidx,
		                reinterpret_cast<const float*>(m + pg.boxesOff), x.at, x.rb, x.flags & 1, x.pn, tex, x.nverts);
	}
	return g.verts;
}

// Check mode: whether this shape's runs are still to be compared (once a shape).
bool modelpakCheckWanted(uint32_t rec, uint32_t pos, uint32_t nrm, uint32_t col, uint32_t ngroups, uint32_t matA,
                         uint32_t matB) {
	if (GX3DS_ModelPakMode != 2 || !rec) return false;
	RecShape* r = reinterpret_cast<RecShape*>(uintptr_t(rec));
	if (r->checked) return false;
	if (modelpakShapeHolds(rec, pos, nrm, col, ngroups, matA, matB)) return true;
	// Not drawable from its record: say why, once a shape.
	r->checked = true;
	s_chkNoHold++;
	if (s_chkLogged++ < 30)
		logmsg("[modelpak] check: model %016llx shape %u not taken: arrays %s, groups %lu/%u, matrix registers %08lx %08lx / %08lx %08lx",
		       (unsigned long long)r->rec->key,
		       unsigned(r->shape - reinterpret_cast<const modelpak::Shape*>(
		                               r->rec->mem + reinterpret_cast<const modelpak::Record*>(r->rec->mem)->shapesOff)),
		       r->pos == pos && r->nrm == nrm && r->col == col ? "same" : "others", (unsigned long)ngroups,
		       unsigned(r->shape->ngroups), (unsigned long)matA, (unsigned long)matB, (unsigned long)r->shape->matA,
		       (unsigned long)r->shape->matB);
	return false;
}

// Check mode: run ri of group gi (nruns in the group) as the display-list cache decoded it and the arena
// stored it, against the record's.
void modelpakCheckRun(uint32_t rec, uint32_t gi, uint32_t ri, uint32_t nruns, PrimClass cls, uint32_t fmt, uint32_t stride,
                      uint32_t nverts, uint32_t nidx, const ArenaRef& ar, const float* box, bool hasBox) {
	const RecShape* r = reinterpret_cast<const RecShape*>(uintptr_t(rec));
	const uint8_t* m = r->rec->mem;
	const modelpak::Record& hd = *reinterpret_cast<const modelpak::Record*>(m);
	const modelpak::Group& g = reinterpret_cast<const modelpak::Group*>(m + hd.groupsOff)[r->shape->firstGroup + gi];
	s_chkRuns++;
	const char* why = nullptr;
	uint32_t a = 0, b = 0;
	const uint8_t* av;
	const uint16_t* aix;
	uint32_t ans, anst, avb, afl;
	if (g.nruns != nruns) {
		why = "runs in the group", a = nruns, b = g.nruns;
	} else if (!arenaRunView(ar, stride, &av, &ans, &aix, &anst, &avb, &afl)) {
		s_chkRuns--;  // (not stored now: nothing to compare)
		return;
	} else {
		const modelpak::Run& x = reinterpret_cast<const modelpak::Run*>(m + hd.runsOff)[g.firstRun + ri];
		const modelpak::Page& pg = reinterpret_cast<const modelpak::Page*>(m + hd.pagesOff)[x.page];
		const uint16_t* rix = reinterpret_cast<const uint16_t*>(m + pg.idxOff) + x.at;
		if (x.cls != uint8_t(cls)) why = "class", a = cls, b = x.cls;
		else if (x.fmt != fmt) why = "format", a = fmt, b = x.fmt;
		else if (x.stride != stride) why = "stride", a = stride, b = x.stride;
		else if (x.nverts != nverts) why = "vertices", a = nverts, b = x.nverts;
		else if (x.nidx != nidx) why = "indices", a = nidx, b = x.nidx;
		else if (x.nstored != ans) why = "stored vertices", a = ans, b = x.nstored;
		else if ((x.flags & 1) != (afl & 1)) {
			// The arena reorders a run or not by the blending and depth state when its list is first
			// recorded (whichever pass draws it first: Mario's silhouette, a fade), the record by its
			// material's: both orders draw the same triangles.
			s_chkOrder++;
			return;
		}
		else if (((x.flags >> 1) & 1) != uint32_t(hasBox) || (hasBox && memcmp(x.box, box, sizeof x.box) != 0))
			why = "box", a = hasBox, b = (x.flags >> 1) & 1;
		else if (memcmp(av, m + pg.vtxOff + size_t(x.base) * stride, size_t(ans) * stride) != 0) {
			const uint8_t* rv = m + pg.vtxOff + size_t(x.base) * stride;
			uint32_t at = 0, nd = 0;
			for (uint32_t i = 0; i < ans * stride; i++)
				if (av[i] != rv[i]) {
					if (!nd) at = i;
					nd++;
				}
			uint32_t dw = 0, rw = 0;
			memcpy(&dw, av + (at & ~3u), 4);
			memcpy(&rw, rv + (at & ~3u), 4);
			why = "vertex bytes";
			a = dw, b = rw;
			if (s_chkLogged < 30)
				logmsg("[modelpak] check: vertex bytes: %lu of %lu differ, first at vertex %lu byte %lu (stride %lu, format %08lx)",
				       (unsigned long)nd, (unsigned long)(ans * stride), (unsigned long)(at / stride), (unsigned long)(at % stride),
				       (unsigned long)stride, (unsigned long)fmt);
		}
		else
			for (uint32_t i = 0; i < nidx && !why; i++)
				if (uint32_t(aix[i] - avb) != uint32_t(rix[i] - x.base)) why = "index", a = aix[i] - avb, b = rix[i] - x.base;
	}
	if (!why) return;
	s_chkBad++;
	if (s_chkLogged++ < 30)
		logmsg("[modelpak] check: model %016llx shape %u group %u run %u: %s differ (drawn %lu, record %lu)",
		       (unsigned long long)r->rec->key, unsigned(r->shape - reinterpret_cast<const modelpak::Shape*>(m + hd.shapesOff)),
		       unsigned(gi), unsigned(ri), why, (unsigned long)a, (unsigned long)b);
}

void modelpakCheckDone(uint32_t rec) {
	RecShape* r = reinterpret_cast<RecShape*>(uintptr_t(rec));
	if (!r->checked) s_chkShapes++;
	r->checked = true;
}

// The GX thread: an entry's image (ModelMatImg), made the first time it is sent. The image as
// natCompileMaterial takes the list; texture images come only with the values (TX_SETIMAGE3 is
// always a value word).
ModelMatImg* modelpakMatImg(uint32_t entry) {
	auto it = s_matImgs.find(entry);
	if (it != s_matImgs.end()) return it->second;
	const modelpak::MatEntry* e = reinterpret_cast<const modelpak::MatEntry*>(uintptr_t(entry));
	const modelpak::MatBp* bp = reinterpret_cast<const modelpak::MatBp*>(e + 1);
	const modelpak::MatXf* xf = reinterpret_cast<const modelpak::MatXf*>(bp + e->nbp);
	const modelpak::MatSlot* sl = reinterpret_cast<const modelpak::MatSlot*>(xf + e->nxf);
	ModelMatImg* mm = new ModelMatImg;
	mm->nvals = e->nslots;
	mm->listBytes = e->listBytes;
	for (uint32_t i = 0; i < e->nbp; i++) mm->base.bp.push_back({bp[i].reg, bp[i].v, bp[i].mask});
	for (uint32_t i = 0; i < e->nxf; i++) mm->base.xf.push_back({xf[i].addr, xf[i].v});
	mm->bpVal.assign(e->nbp, 0xFFFF);
	mm->xfVal.assign(e->nxf, 0xFFFF);
	mm->valMap.assign(e->nslots, -1);
	for (uint32_t i = 0; i < e->nslots; i++) {
		if (sl[i].kind == 0 && sl[i].index < e->nbp) mm->bpVal[sl[i].index] = uint16_t(i);
		else if (sl[i].kind == 1 && sl[i].index < e->nxf) mm->xfVal[sl[i].index] = uint16_t(i);
		if (sl[i].map) {
			mm->valMap[i] = int8_t(sl[i].map - 1);
			mm->base.texMask |= uint8_t(1u << (sl[i].map - 1));
		}
	}
	mm->cur = mm->base;
	s_matImgs.emplace(entry, mm);
	return mm;
}

// Check mode: cur (the entry with the op's values) against the list's own image. False: they differ
// (the first ones logged).
bool modelpakMatCheck(const ModelMatImg& mm, const J3DImage* li) {
	static uint32_t logged;
	const char* why = nullptr;
	uint32_t at = 0, a = 0, b = 0;
	const J3DImage& c = mm.cur;
	if (!li) why = "list refused by the GX thread";
	else if (li->bp.size() != c.bp.size()) why = "BP words", a = uint32_t(li->bp.size()), b = uint32_t(c.bp.size());
	else if (li->xf.size() != c.xf.size()) why = "XF words", a = uint32_t(li->xf.size()), b = uint32_t(c.xf.size());
	else if (li->texMask != c.texMask) why = "texture maps", a = li->texMask, b = c.texMask;
	if (!why)
		for (size_t i = 0; i < c.bp.size() && !why; i++)
			if (li->bp[i].reg != c.bp[i].reg || li->bp[i].v != c.bp[i].v || li->bp[i].mask != c.bp[i].mask)
				why = "BP word", at = uint32_t(i), a = uint32_t(li->bp[i].reg) << 24 | (li->bp[i].v & 0xFFFFFF),
				b = uint32_t(c.bp[i].reg) << 24 | (c.bp[i].v & 0xFFFFFF);
	if (!why)
		for (size_t i = 0; i < c.xf.size() && !why; i++)
			if (li->xf[i].addr != c.xf[i].addr || li->xf[i].v != c.xf[i].v)
				why = "XF word", at = li->xf[i].addr, a = li->xf[i].v, b = c.xf[i].v;
	if (!why)
		for (int m = 0; m < 8 && !why; m++)
			if (((c.texMask >> m) & 1) && li->texImage[m] != c.texImage[m]) why = "texture image", at = uint32_t(m);
	if (!why) return true;
	if (logged++ < 30)
		logmsg("[modelpak] check: material entry %08lx: %s %lu differ (list %08lx, entry %08lx)", (unsigned long)uintptr_t(&mm), why,
		       (unsigned long)at, (unsigned long)a, (unsigned long)b);
	return false;
}

}  // namespace gx
