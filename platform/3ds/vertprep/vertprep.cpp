// Offline vertex pack (vertprep.h). Walks the disc's J3D models and replays each shape's display-list
// packets through the shared GX vertex decode (gx_vertdec), producing the same packed runs the game's
// display-list cache builds at run time (gx_fifo.cpp dlRecordPrimitive) -- so the game can load them
// instead of decoding. The decode itself is the game's; this file only derives the GX state a model's
// shape implies (its vertex descriptor, the VAT from VTX1, the attribute arrays) and assembles the
// decoded primitives into runs exactly as the recorder does.
#include "vertprep.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <map>
#include <set>
#include <stdexcept>

#include "../pack/disc.h"
#include "gx_vertdec.h"  // gx::VtxDecState, buildLayout/buildSetup/runOps, vtxFmtLayout

// gx_vertdec calls gx::fatal when a vertex format is inconsistent. In the game that aborts; here it
// throws so one unreadable shape is skipped instead of failing the whole pack.
namespace gx {
[[noreturn]] void fatal(const char* fmt, ...) {
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	throw std::runtime_error(buf);
}
}  // namespace gx

namespace vertprep {
namespace {

using pack::be16;
using pack::be32;

// Component and colour element sizes (as gx_vertdec reads them): type 0 u8, 1 s8, 2 u16, 3 s16, 4 f32;
// colour 0 RGB565, 1 RGB8, 2 RGBX8, 3 RGBA4, 4 RGBA6, 5 RGBA8.
const uint8_t kCompSize[5] = {1, 1, 2, 2, 4};
const uint8_t kColorSize[6] = {2, 3, 4, 2, 3, 4};
constexpr uint32_t kVfMtx = 1u << 12;  // gx VF_MTX: a run with per-vertex matrix indices (no box)
uint32_t compSize(uint32_t type) { return type < 5 ? kCompSize[type] : 4; }
uint32_t colorSize(uint32_t type) { return type < 6 ? kColorSize[type] : 4; }

// ---- the run assembler (fixed GameCube primitive topology; mirrors gx_render.cpp primClass/
// primitiveIndices and gx_fifo.cpp dlRunBox, which turn a decoded primitive stream into runs) ----
uint8_t primClass(uint8_t op) { return op >= 0xB8 ? 2 : op >= 0xA8 ? 1 : 0; }  // 0 tris, 1 lines, 2 points

// Triangle/line indices for a primitive of `n` vertices starting at `base`, relative to the run; at
// most 3 per vertex. Returns how many were written.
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
	case 0x98:  // triangle strip
		for (uint32_t i = 2; i < n; i++) {
			if (i & 1) tri(i - 1, i - 2, i);
			else tri(i - 2, i - 1, i);
		}
		break;
	case 0xA0:  // triangle fan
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

// Model-space bounding box over a run's positions (the first 12 bytes of each vertex), for culling.
// Only triangle runs with no per-vertex matrices, as in the game.
void runBox(Run& r) {
	r.hasBox = false;
	if ((r.fmt & kVfMtx) || r.cls != 0 || r.nverts == 0 || r.stride < 12) return;
	float lo[3], hi[3];
	memcpy(lo, r.verts.data(), 12);
	memcpy(hi, lo, 12);
	for (uint32_t i = 1; i < r.nverts; i++) {
		float p[3];
		memcpy(p, r.verts.data() + size_t(i) * r.stride, 12);
		for (int k = 0; k < 3; k++) {
			if (p[k] < lo[k]) lo[k] = p[k];
			if (p[k] > hi[k]) hi[k] = p[k];
		}
	}
	for (int k = 0; k < 3; k++)
		if (!isfinite(lo[k]) || !isfinite(hi[k])) return;
	memcpy(r.box, lo, 12);
	memcpy(r.box + 3, hi, 12);
	r.hasBox = true;
}

// ---- a J3D model's VTX1: the attribute arrays and the VAT the game would set from them ----
struct Arrays {
	gx::VtxDecState base;  // vat* and array* filled; vcd* set per shape
	bool present[21] = {false};
	// Per CP array slot (attr-9), the byte width each component is swapped by when the J3D loader converts
	// VTX1 to little-endian in memory (platform/endian/endian_j3d.cpp comp_width): the game hashes that
	// swapped memory, so the key's array hashes must be taken over the same swapped bytes, not the disc's.
	uint8_t swapW[12] = {0};
};

// GX attribute → VTX1 offset-table slot (as mapprep reads it): pos 0, nrm 1, clr0 3, clr1 4, tex t 5+t.
int vtxSlot(uint32_t attr) {
	return attr == 9 ? 0 : attr == 10 ? 1 : attr == 11 ? 3 : attr == 12 ? 4 : (attr >= 13 && attr <= 20) ? int(attr - 8) : -1;
}

// Fills the VAT words and attribute arrays from VTX1. The VAT holds, per attribute, the component count
// (1 bit), type (3 bits) and fixed-point fraction (5 bits) in the exact positions gx::buildLayout reads;
// all eight VAT slots get the same format (a model's format is uniform, and primitives may name any).
void readVtx1(const uint8_t* vtx, Arrays& A) {
	memset(&A.base, 0, sizeof A.base);
	const uint8_t* f = vtx + be32(vtx + 8);
	for (; be32(f) != 0xFF; f += 16) {
		const uint32_t attr = be32(f);
		const int slot = vtxSlot(attr);
		if (slot < 0) continue;
		const uint32_t off = be32(vtx + 0x0C + slot * 4);
		if (!off) continue;
		const uint32_t cnt = be32(f + 4) & 1, type = be32(f + 8) & 7, frac = f[12] & 31;
		uint32_t& a = A.base.vatA[0];
		uint32_t& b = A.base.vatB[0];
		uint32_t& c = A.base.vatC[0];
		uint32_t elem = 0;
		switch (attr) {
		case 9:  // position
			a |= cnt | (type << 1) | (frac << 4);
			elem = (be32(f + 4) ? 3 : 2) * compSize(be32(f + 8));
			break;
		case 10:  // normal
			a |= (cnt << 9) | (type << 10);
			elem = 3 * compSize(be32(f + 8));
			break;
		case 11:  // colour 0
			a |= (cnt << 13) | (type << 14);
			elem = colorSize(be32(f + 8));
			break;
		case 12:  // colour 1
			a |= (cnt << 17) | (type << 18);
			elem = colorSize(be32(f + 8));
			break;
		case 13:  // texcoord 0
			a |= (cnt << 21) | (type << 22) | (frac << 25);
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		case 14:
			b |= cnt | (type << 1) | (frac << 4);
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		case 15:
			b |= (cnt << 9) | (type << 10) | (frac << 13);
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		case 16:
			b |= (cnt << 18) | (type << 19) | (frac << 22);
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		case 17:
			b |= (cnt << 27) | (type << 28);
			c |= frac;
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		case 18:
			c |= (cnt << 5) | (type << 6) | (frac << 9);
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		case 19:
			c |= (cnt << 14) | (type << 15) | (frac << 18);
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		case 20:
			c |= (cnt << 23) | (type << 24) | (frac << 27);
			elem = (be32(f + 4) ? 2 : 1) * compSize(be32(f + 8));
			break;
		}
		const int arr = int(attr) - 9;  // gx CP array slot (ARR_POS=0..ARR_TEX7=11)
		A.base.arrayBase[arr] = vtx + off;
		A.base.arrayStride[arr] = elem;
		A.base.arrayBigEndian[arr] = true;
		const uint32_t rtype = be32(f + 8);  // endian_j3d comp_width: colour by RGB565/RGBA4, else component
		A.swapW[arr] = uint8_t((attr == 11 || attr == 12) ? ((rtype == 0 || rtype == 3) ? 2 : 1) : compSize(rtype));
		A.present[attr] = true;
	}
	for (int v = 1; v < 8; v++) {  // one format, every VAT slot
		A.base.vatA[v] = A.base.vatA[0];
		A.base.vatB[v] = A.base.vatB[0];
		A.base.vatC[v] = A.base.vatC[0];
	}
}

// The vertex descriptor (VCD words) a shape's attribute-descriptor list implies, in the bit positions
// gx::buildLayout reads: pnmtx bit 0, tex-matrices 1-8, position 9-10, normal 11-12, colours 13-16,
// texcoords two bits each in the high word.
void buildVcd(const uint8_t* desc, gx::VtxDecState& st) {
	st.vcdLo = 0;
	st.vcdHi = 0;
	for (const uint8_t* q = desc; be32(q) != 0xFF; q += 8) {
		const uint32_t attr = be32(q), it = be32(q + 4) & 3;
		if (attr == 0) st.vcdLo |= it ? 1u : 0u;
		else if (attr >= 1 && attr <= 8) st.vcdLo |= (it ? 1u : 0u) << attr;
		else if (attr == 9) st.vcdLo |= it << 9;
		else if (attr == 10) st.vcdLo |= it << 11;
		else if (attr == 11) st.vcdLo |= it << 13;
		else if (attr == 12) st.vcdLo |= it << 15;
		else if (attr >= 13 && attr <= 20) st.vcdHi |= it << (2 * (attr - 13));
	}
}

// Decodes one display list (dl, len bytes) of a shape with state `st` into `list`, setting list.key to
// the folded pack key (its bytes-hash plus the hashes of the array ranges it reads, as the game would).
// Returns false if the list is malformed (truncated primitive); a false list is dropped, not packed.
bool decodeList(const gx::VtxDecState& st, const uint8_t* dl, uint32_t len, List& list, const uint8_t* swapW) {
	const uint8_t* q = dl;
	const uint8_t* const end = dl + len;
	gx::VtxLayout L;
	gx::DecSetup S;
	int builtVat = -1;
	std::vector<uint8_t> out;
	// The index range each CP array slot is read over, accumulated across the list's primitives (as the
	// recorder tracks s_dlLo/s_dlHi/s_dlElem), for the array-hash half of the key.
	uint32_t aLo[16], aHi[16], aElem[16];
	for (int i = 0; i < 16; i++) aLo[i] = ~0u, aHi[i] = 0, aElem[i] = 0;

	while (q + 3 <= end) {
		const uint8_t op = *q;
		if (op == 0x00) break;  // packet end / padding
		if (op < 0x80 || op >= 0xC0) return false;  // not a primitive (J3D packets hold only primitives)
		const int vat = op & 7;
		const uint32_t count = be16(q + 1);
		q += 3;
		if (builtVat != vat) {
			gx::buildLayout(st, vat, L);
			gx::buildSetup(st, S, L);
			builtVat = vat;
		}
		const uint32_t vs = L.size;
		if (vs == 0 || size_t(end - q) < size_t(count) * vs) return false;
		out.resize(size_t(count) * S.stride);
		gx::runOps(S, q, count, vs, out.data());

		// index range per indexed array over this primitive (q is the primitive's first vertex)
		for (int k = 0; k < S.nops; k++) {
			const gx::DecOp& o = S.ops[k];
			if (!o.idxBytes || !o.base) continue;
			uint32_t lo = aLo[o.slot], hi = aHi[o.slot];
			const uint8_t* b = q + o.src;
			for (uint32_t v = 0; v < count; v++, b += vs) {
				const uint32_t idx = o.idxBytes == 1 ? b[0] : uint32_t(b[0]) << 8 | b[1];
				if (idx < lo) lo = idx;
				if (idx > hi) hi = idx;
			}
			aLo[o.slot] = lo;
			aHi[o.slot] = hi;
			if (o.elemBytes > aElem[o.slot]) aElem[o.slot] = o.elemBytes;
		}
		q += size_t(count) * vs;

		const uint8_t cls = primClass(op);
		if (list.runs.empty() || list.runs.back().cls != cls || list.runs.back().fmt != S.fmt) {
			Run r;
			r.cls = cls;
			r.hasBox = false;
			r.fmt = S.fmt;
			r.stride = S.stride;
			r.nverts = 0;
			memset(r.box, 0, sizeof r.box);
			list.runs.push_back(std::move(r));
		}
		Run& r = list.runs.back();
		const uint32_t base = r.nverts;
		r.verts.insert(r.verts.end(), out.begin(), out.end());
		uint32_t tmp[3 * 0x10000];  // a primitive's count is a uint16; at most 3 indices per vertex
		const uint32_t k = primitiveIndices(op, count, base, tmp);
		r.idx.insert(r.idx.end(), tmp, tmp + k);
		r.nverts += count;
	}
	for (Run& r : list.runs) runBox(r);

	// Fold the array-range hashes (slot order) into the list's bytes-hash for the key.
	gx::ArrHash arr[16];
	int na = 0;
	for (int i = 0; i < 16; i++) {
		if (!aElem[i]) continue;
		const uint32_t stride = st.arrayStride[i];
		const uint32_t lo = aLo[i] * stride, hi = aHi[i] * stride + aElem[i], rlen = hi - lo;
		// Hash the array range as the game sees it in memory: the J3D loader byte-swaps each multi-byte
		// component to little-endian (endian_j3d comp_width), so swap the disc's big-endian bytes to match.
		const uint32_t w = (i < 12) ? swapW[i] : 0;
		uint64_t h;
		if (w > 1) {
			std::vector<uint8_t> tmp(st.arrayBase[i] + lo, st.arrayBase[i] + lo + rlen);
			for (uint32_t o = 0; o + w <= rlen; o += w)
				for (uint32_t a = 0; a < w / 2; a++) std::swap(tmp[o + a], tmp[o + w - 1 - a]);
			h = gx::hashDL(tmp.data(), rlen);
		} else {
			h = gx::hashDL(st.arrayBase[i] + lo, rlen);
		}
		arr[na].slot = uint8_t(i);
		arr[na].hash = h;
		na++;
	}
	list.key = gx::hashDLKey(gx::hashDL(dl, len), arr, na);
	return true;
}

// Decodes every shape of one J3D model (its sections already found) into `out`, keyed by each packet's
// display-list bytes-hash. Skips a shape whose vertex format gx_vertdec rejects.
void decodeModel(const uint8_t* vtx, const uint8_t* shp, std::map<uint64_t, List>& out,
                 std::set<uint64_t>& poisoned, std::vector<uint64_t>& order, std::set<uint64_t>& fileKeys,
                 FILE* log) {
	Arrays A;
	readVtx1(vtx, A);
	if (!A.present[9]) return;  // no positions: nothing to draw

	const uint16_t numShapes = be16(shp + 0x08);
	const uint8_t* sEnt = shp + be32(shp + 0x0C);
	const uint8_t* sDesc = shp + be32(shp + 0x18);
	const uint8_t* sDl = shp + be32(shp + 0x20);
	const uint8_t* sPkt = shp + be32(shp + 0x28);

	for (uint16_t s = 0; s < numShapes; s++) {
		const uint8_t* e = sEnt + size_t(s) * 0x28;
		const uint32_t npkt = be16(e + 2), descOff = be16(e + 4), firstPkt = be16(e + 8);

		gx::VtxDecState st = A.base;
		buildVcd(sDesc + descOff, st);

		for (uint32_t p = 0; p < npkt; p++) {
			const uint8_t* pk = sPkt + size_t(firstPkt + p) * 8;
			const uint32_t dlLen = be32(pk), dlOff = be32(pk + 4);
			const uint8_t* dl = sDl + dlOff;
			if (dlLen == 0) continue;

			List list;
			list.key = 0;
			bool ok = true;
			try {
				ok = decodeList(st, dl, dlLen, list, A.swapW);
			} catch (const std::exception& ex) {
				if (log) fprintf(log, "  shape %u packet %u: %s\n", s, p, ex.what());
				ok = false;
			}
			if (!ok || list.runs.empty()) continue;
			const uint64_t key = list.key;
			fileKeys.insert(key);  // this disc file reads this list (shared lists land in several groups)

			auto it = out.find(key);
			if (it == out.end()) {
				order.push_back(key);  // blobs are written in first-seen order so a disc file's are contiguous
				out.emplace(key, std::move(list));
			} else {
				// Same key already packed. Usually identical geometry (the same model reused across
				// archives); a residual collision (same bytes-hash and array ranges but a different decode,
				// e.g. a differing vertex descriptor) would serve the wrong geometry, so the key is poisoned
				// and dropped -- the game decodes those few lists itself.
				const List& had = it->second;
				bool same = had.runs.size() == list.runs.size();
				for (size_t i = 0; same && i < had.runs.size(); i++)
					same = had.runs[i].verts == list.runs[i].verts && had.runs[i].idx == list.runs[i].idx;
				if (!same) poisoned.insert(key);
			}
		}
	}
}

// A J3D model file begins with "J3D" (bmd/bdl). Returns its VTX1 and SHP1 sections, or nulls.
void j3dVtxShp(const uint8_t* buf, size_t n, const uint8_t*& vtx, const uint8_t*& shp) {
	vtx = shp = nullptr;
	if (n < 0x20 || memcmp(buf, "J3D", 3) != 0) return;
	const uint8_t* v = nullptr;
	const uint8_t* s = nullptr;
	pack::j3dSections(buf, n, [&](const char* tag, const uint8_t* sec, uint32_t) {
		if (!memcmp(tag, "VTX1", 4)) v = sec;
		else if (!memcmp(tag, "SHP1", 4)) s = sec;
		return true;
	});
	vtx = v;
	shp = s;
}

void tryModel(const uint8_t* buf, size_t n, std::map<uint64_t, List>& out, std::set<uint64_t>& poisoned,
              std::vector<uint64_t>& order, std::set<uint64_t>& fileKeys, FILE* log, uint64_t& models) {
	const uint8_t *vtx = nullptr, *shp = nullptr;
	j3dVtxShp(buf, n, vtx, shp);
	if (!vtx || !shp) return;
	models++;
	decodeModel(vtx, shp, out, poisoned, order, fileKeys, log);
}

}  // namespace

bool generate(const char* iso, const char* outDir, FILE* log) {
	FILE* f = fopen(iso, "rb");
	if (!f) {
		if (log) fprintf(log, "vertprep: cannot open %s\n", iso);
		return false;
	}
	std::vector<pack::DiscFile> files;
	if (!pack::discFiles(f, files)) {
		if (log) fprintf(log, "vertprep: %s is not a readable disc image\n", iso);
		fclose(f);
		return false;
	}

	std::map<uint64_t, List> lists;  // ordered by key: the pack's index is sorted, deterministically
	std::set<uint64_t> poisoned;     // keys that saw conflicting geometry: dropped, decoded at run time
	std::vector<uint64_t> order;     // keys in first-seen order: blobs are written so a disc file's are contiguous
	std::vector<std::pair<uint64_t, std::set<uint64_t>>> groups;  // (fileNameHash, keys) one per disc file with lists
	uint64_t models = 0;
	std::vector<uint8_t> raw, dec;
	for (const pack::DiscFile& df : files) {
		raw.resize(df.size);
		if (!pack::readAt(f, df.off, raw.data(), df.size)) continue;
		if (!pack::yaz0OrCopy(raw, dec)) continue;

		std::set<uint64_t> fileKeys;
		pack::Rarc ar;
		if (ar.open(dec.data(), dec.size())) {  // an archive: every J3D file inside it
			for (uint32_t i = 0; i < ar.numEnt; i++) {
				pack::Rarc::Entry en;
				if (!ar.entry(i, en) || en.isDir() || en.size < 0x20) continue;
				if (size_t(en.start) + en.size > dec.size() - ar.dataOff) continue;
				tryModel(ar.fileData(en), en.size, lists, poisoned, order, fileKeys, log, models);
			}
		} else {  // a bare model file
			tryModel(dec.data(), dec.size(), lists, poisoned, order, fileKeys, log, models);
		}
		if (!fileKeys.empty()) groups.push_back({pack::fileNameHash(df.path.c_str()), std::move(fileKeys)});
	}
	fclose(f);

	for (uint64_t k : poisoned) lists.erase(k);  // conflicting geometry: leave these to run-time decode

	// Write verts.pak: header, blobs (disc-file discovery order), the key-sorted index, then the groups.
	pack::Writer w;
	if (!w.open(outDir, "verts.pak", 1 << 20)) {
		if (log) fprintf(log, "vertprep: cannot write verts.pak in %s\n", outDir);
		return false;
	}
	auto put32 = [&](uint32_t v) { w.write(&v, 4); };
	auto put64 = [&](uint64_t v) { w.write(&v, 8); };

	w.write(kMagic, 4);
	put32(kVersion);
	put32(uint32_t(lists.size()));
	const uint32_t offFields = w.tell();
	put32(0);  // indexOff, filled at the end
	put32(0);  // groupsOff, filled at the end

	// Blobs in first-seen order, so each disc file's lists sit in one contiguous range (shared lists,
	// seen earlier, read through the small gaps). Record each key's offset for the sorted index.
	std::map<uint64_t, Index> where;
	for (uint64_t key : order) {
		auto it = lists.find(key);
		if (it == lists.end()) continue;  // poisoned: dropped
		const List& L = it->second;
		Index ix{key, w.tell(), 0};
		put32(uint32_t(L.runs.size()));
		for (const Run& r : L.runs) {
			const uint8_t hdr8[4] = {r.cls, uint8_t(r.hasBox ? 1 : 0), 0, 0};
			w.write(hdr8, 4);
			put32(r.fmt);
			put32(r.stride);
			put32(r.nverts);
			put32(uint32_t(r.idx.size()));
			w.write(r.box, sizeof r.box);
			w.write(r.verts.data(), r.verts.size());
			w.write(r.idx.data(), r.idx.size() * sizeof(uint32_t));
		}
		ix.blobLen = w.tell() - ix.blobOff;
		where.emplace(key, ix);
	}

	const uint32_t indexOff = w.tell();
	for (const auto& kv : where) {  // where is key-ordered (std::map), so the index is sorted
		put64(kv.second.key);
		put32(kv.second.blobOff);
		put32(kv.second.blobLen);
	}

	// Groups: per disc file, the surviving (non-poisoned) keys it reads. groupKeys is one flat array the
	// Group entries index into. A key sits in every group whose disc file read it (shared models).
	const uint32_t groupsOff = w.tell();
	std::vector<Group> gs;
	std::vector<uint64_t> groupKeys;
	for (const auto& g : groups) {
		Group out{g.first, uint32_t(groupKeys.size()), 0};
		for (uint64_t k : g.second)  // g.second is a std::set: sorted, deterministic
			if (where.count(k)) groupKeys.push_back(k), out.count++;
		if (out.count) gs.push_back(out);
	}
	put32(uint32_t(gs.size()));
	for (const Group& g : gs) {
		put64(g.name);
		put32(g.first);
		put32(g.count);
	}
	for (uint64_t k : groupKeys) put64(k);

	w.seekStart();
	w.write(kMagic, 4);
	put32(kVersion);
	put32(uint32_t(lists.size()));
	(void)offFields;
	put32(indexOff);
	put32(groupsOff);

	const bool ok = !w.failed();
	if (!w.finish(ok)) {
		if (log) fprintf(log, "vertprep: writing verts.pak failed\n");
		return false;
	}
	if (log)
		fprintf(log, "vertprep: %llu models, %zu lists, %zu poisoned, %zu disc-file groups -> verts.pak\n",
		        (unsigned long long)models, lists.size(), poisoned.size(), gs.size());
	return true;
}

}  // namespace vertprep
