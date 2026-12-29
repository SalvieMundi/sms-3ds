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

#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>

#include "../pack/disc.h"
#include "gx_vertdec.h"  // gx::VtxDecState, buildLayout/buildSetup/runOps, vtxFmtLayout

// gx_vertdec calls gx::fatal when a vertex format is inconsistent. In the game (the console's first-run
// pass, __3DS__) that is gx_fifo.cpp's fatal, which aborts; the player's own working disc never trips it.
// In the PC/Linux tools this throws instead, so one unreadable shape is skipped rather than failing the
// whole pack. The try/catch in decodeModel below is paired with it and likewise PC-only -- the game is
// built -fno-exceptions.
#ifndef __3DS__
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
#endif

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
// keyOnly: compute only list.key (walk the primitives for the array ranges), skipping the per-vertex
// dequant and run assembly -- the cheap scan used to tell whether a list's key is already packed before
// paying the full decode (most models repeat a key already seen).
bool decodeList(const gx::VtxDecState& st, const uint8_t* dl, uint32_t len, List& list, const uint8_t* swapW,
                bool keyOnly) {
	const uint8_t* q = dl;
	const uint8_t* const end = dl + len;
	gx::VtxLayout L;
	gx::DecSetup S;
	int builtVat = -1;
	std::vector<uint8_t> out;
	std::vector<uint32_t> tmp;  // a primitive's indices; on the heap (a count is a uint16, so up to 3*0x10000
	                            // entries -- 768 KB, far past the console first-run's main-thread stack)
	// The index range each CP array slot is read over, accumulated across the list's primitives (as the
	// recorder tracks s_dlLo/s_dlHi/s_dlElem), for the array-hash half of the key.
	uint32_t aLo[16], aHi[16], aElem[16];
	for (int i = 0; i < 16; i++) aLo[i] = ~0u, aHi[i] = 0, aElem[i] = 0;
	int nprims = 0;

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
		nprims++;
		if (!keyOnly) {
			out.resize(size_t(count) * S.stride);
			gx::runOps(S, q, count, vs, out.data());
		}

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

		if (!keyOnly) {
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
			if (tmp.size() < size_t(count) * 3) tmp.resize(size_t(count) * 3);  // at most 3 indices per vertex
			const uint32_t k = primitiveIndices(op, count, base, tmp.data());
			r.idx.insert(r.idx.end(), tmp.data(), tmp.data() + k);
			r.nverts += count;
		}
	}
	if (nprims == 0) return false;  // no primitives: nothing to pack (matches the old runs-empty skip)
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
// A list's 128-bit content signature, over its serialised blob: two lists with the same hash-key but
// different geometry (a residual collision) are told apart by it without holding both blobs in memory.
struct Sig {
	uint64_t a, b;
	bool operator==(const Sig& o) const { return a == o.a && b == o.b; }
	bool operator!=(const Sig& o) const { return !(*this == o); }
};
void hashBlob(const uint8_t* p, size_t n, Sig& s) {
	uint64_t a = 1469598103934665603ULL, b = 14695981039346656037ULL;  // two FNV-1a lanes, one rotated
	for (size_t i = 0; i < n; i++) {
		a = (a ^ p[i]) * 1099511628211ULL;
		b = ((b ^ p[i]) * 1099511628211ULL);
		b = (b << 13) | (b >> 51);
	}
	s.a = a;
	s.b = b;
}

void putU32(std::vector<uint8_t>& v, uint32_t x) {
	v.insert(v.end(), reinterpret_cast<const uint8_t*>(&x), reinterpret_cast<const uint8_t*>(&x) + 4);
}

// Serialise one list's runs into `out`, byte for byte as the pack stores a blob (see vertprep.h).
void serializeBlob(const List& L, std::vector<uint8_t>& out) {
	out.clear();
	putU32(out, uint32_t(L.runs.size()));
	for (const Run& r : L.runs) {
		const uint8_t hdr8[4] = {r.cls, uint8_t(r.hasBox ? 1 : 0), 0, 0};
		out.insert(out.end(), hdr8, hdr8 + 4);
		putU32(out, r.fmt);
		putU32(out, r.stride);
		putU32(out, r.nverts);
		putU32(out, uint32_t(r.idx.size()));
		const uint8_t* bx = reinterpret_cast<const uint8_t*>(r.box);
		out.insert(out.end(), bx, bx + sizeof r.box);
		out.insert(out.end(), r.verts.begin(), r.verts.end());
		const uint8_t* ix = reinterpret_cast<const uint8_t*>(r.idx.data());
		out.insert(out.end(), ix, ix + r.idx.size() * sizeof(uint32_t));
	}
}

// The disc walk streams each decoded list straight into the pack, holding only this bookkeeping -- the
// whole pack need not fit in RAM (the console's first-run heap cannot hold it). `where` is the per-key
// offset/length and descriptor fingerprint (key-sorted, so it is the pack's sorted index); `poisoned` the
// keys that saw conflicting geometry; `fileKeys` the current disc file's keys (for its group).
struct StreamCtx {
	pack::Writer* w = nullptr;
	struct Rec {
		uint32_t off, len;
		Sig desc;     // the first sighting's descriptor: a later sighting with the same desc is a true duplicate
		Sig content;  // the first sighting's blob hash: the authority when descriptors differ (poison check)
	};
	std::map<uint64_t, Rec> where;
	std::set<uint64_t> poisoned;
	std::set<uint64_t>* fileKeys = nullptr;
	uint64_t models = 0;
	std::vector<uint8_t> blob;  // reused: one list serialised, then written
	FILE* log = nullptr;
};

// A packet's descriptor fingerprint: the layout inputs (VCD + the three VAT words) that, with the key's
// DL-bytes and array-range hashes, fully determine the decode. Two packets with the same key but a
// different descriptor decode to different geometry (the residual collision the old build caught by
// comparing decoded content) -- the key is poisoned. matrix-index state is always zero here, excluded.
Sig descFP(const gx::VtxDecState& st) {
	uint32_t f[2 + 24];
	f[0] = st.vcdLo;
	f[1] = st.vcdHi;
	for (int i = 0; i < 8; i++) { f[2 + i] = st.vatA[i]; f[10 + i] = st.vatB[i]; f[18 + i] = st.vatC[i]; }
	Sig s;
	hashBlob(reinterpret_cast<const uint8_t*>(f), sizeof f, s);
	return s;
}

// Full-decode one packet and serialise its blob into c.blob; returns false if malformed. Fills `content`
// with the blob's hash.
bool decodeBlob(StreamCtx& c, const gx::VtxDecState& st, const uint8_t* dl, uint32_t dlLen, const uint8_t* swapW,
                Sig& content) {
	List full;
	if (!decodeList(st, dl, dlLen, full, swapW, /*keyOnly=*/false)) return false;
	serializeBlob(full, c.blob);
	hashBlob(c.blob.data(), c.blob.size(), content);
	return true;
}

// Scan one packet for its key; on the first sighting, full-decode and stream the blob. On a later
// sighting: if the descriptor matches the first's, it is a true duplicate and the expensive decode is
// skipped (the common case -- most models repeat a key already packed); if the descriptor differs, decode
// and compare the blob hash -- a mismatch poisons the key (the old content-compare, which a differing but
// decode-irrelevant descriptor must not pre-empt). A poisoned key's first blob is already written, left
// as an unreferenced orphan the index omits (the game decodes that one list). Blobs stay in first-seen
// order, so one disc file's lists are contiguous.
void streamPacket(StreamCtx& c, const gx::VtxDecState& st, const uint8_t* dl, uint32_t dlLen, const uint8_t* swapW) {
	List probe;
	if (!decodeList(st, dl, dlLen, probe, swapW, /*keyOnly=*/true)) return;
	const uint64_t key = probe.key;
	if (c.fileKeys) c.fileKeys->insert(key);  // every file that reads this list (shared lists span groups)
	const Sig desc = descFP(st);
	auto it = c.where.find(key);
	if (it != c.where.end()) {
		if (it->second.desc == desc) return;  // same descriptor: a true duplicate, skip the full decode
		Sig content;
		if (decodeBlob(c, st, dl, dlLen, swapW, content) && content != it->second.content) c.poisoned.insert(key);
		return;
	}
	Sig content;
	if (!decodeBlob(c, st, dl, dlLen, swapW, content)) return;
	const uint32_t off = c.w->tell();
	c.w->write(c.blob.data(), c.blob.size());
	c.where.emplace(key, StreamCtx::Rec{off, uint32_t(c.blob.size()), desc, content});
}

void decodeModel(const uint8_t* vtx, const uint8_t* shp, StreamCtx& c) {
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
#ifdef __3DS__
			streamPacket(c, st, dl, dlLen, A.swapW);  // gx::fatal aborts; the player's disc is known-good
#else
			try {
				streamPacket(c, st, dl, dlLen, A.swapW);
			} catch (const std::exception& ex) {
				if (c.log) fprintf(c.log, "  shape %u packet %u: %s\n", s, p, ex.what());
			}
#endif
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

void tryModel(const uint8_t* buf, size_t n, StreamCtx& c) {
	const uint8_t *vtx = nullptr, *shp = nullptr;
	j3dVtxShp(buf, n, vtx, shp);
	if (!vtx || !shp) return;
	c.models++;
	decodeModel(vtx, shp, c);
}

}  // namespace

// The packed vertex formats (gx::DecSetup::fmt, the renderer's r_fmt) a J3D model's draws use: one per
// shape packet and vertex format its primitives name, from the same layout code the game decodes with.
// models.pak bakes each material for these (the TEV cache key holds the draw's format). `buf` is the
// model file as on the disc (big-endian).
void shapeFormats(const uint8_t* buf, size_t n, std::vector<uint32_t>& fmts) {
	fmts.clear();
	const uint8_t *vtx = nullptr, *shp = nullptr;
	j3dVtxShp(buf, n, vtx, shp);
	if (!vtx || !shp) return;
	Arrays A;
	readVtx1(vtx, A);
	if (!A.present[9]) return;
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
			const uint8_t* q = sDl + dlOff;
			const uint8_t* const end = q + dlLen;
			int builtVat = -1;
			gx::VtxLayout L;
			gx::DecSetup S;
			while (q + 3 <= end) {
				const uint8_t op = *q;
				if (op < 0x80 || op >= 0xC0) break;  // padding or a packet end
				const int vat = op & 7;
				const uint32_t count = be16(q + 1);
				q += 3;
				if (builtVat != vat) {
					gx::buildLayout(st, vat, L);
					gx::buildSetup(st, S, L);
					builtVat = vat;
					if (std::find(fmts.begin(), fmts.end(), S.fmt) == fmts.end()) fmts.push_back(S.fmt);
				}
				if (L.size == 0 || size_t(end - q) < size_t(count) * L.size) break;
				q += size_t(count) * L.size;
			}
		}
	}
	std::sort(fmts.begin(), fmts.end());
}

uint32_t shapeVcdLo(const uint8_t* buf, size_t n, uint32_t shape) {
	const uint8_t *vtx = nullptr, *shp = nullptr;
	j3dVtxShp(buf, n, vtx, shp);
	if (!vtx || !shp || shape >= be16(shp + 0x08)) return 0;
	const uint8_t* e = shp + be32(shp + 0x0C) + size_t(shape) * 0x28;
	gx::VtxDecState st{};
	buildVcd(shp + be32(shp + 0x18) + be16(e + 4), st);
	return st.vcdLo;
}

uint32_t decodeShapes(const uint8_t* buf, size_t n, ShapePacketFn fn, void* arg, const uint32_t* mtxRegs) {
	const uint8_t *vtx = nullptr, *shp = nullptr;
	j3dVtxShp(buf, n, vtx, shp);
	if (!vtx || !shp) return 0;
	Arrays A;
	readVtx1(vtx, A);
	if (!A.present[9]) return 0;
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
		if (mtxRegs) st.matIdxA = mtxRegs[2 * s], st.matIdxB = mtxRegs[2 * s + 1];
		for (uint32_t p = 0; p < npkt; p++) {
			const uint8_t* pk = sPkt + size_t(firstPkt + p) * 8;
			const uint32_t dlLen = be32(pk), dlOff = be32(pk + 4);
			List L;
			bool ok = false;
#ifdef __3DS__
			ok = dlLen && decodeList(st, sDl + dlOff, dlLen, L, A.swapW, false);
#else
			try {
				ok = dlLen && decodeList(st, sDl + dlOff, dlLen, L, A.swapW, false);
			} catch (const std::exception&) {
				ok = false;
			}
#endif
			fn(arg, s, p, ok ? &L : nullptr);
		}
	}
	return numShapes;
}

// Makes verts.pak in `outDir`, streaming each list's blob as it is decoded. Returns nullptr on success,
// else a short error string (and leaves no pack). generate() and run() are thin wrappers; `log` (PC
// tools) receives verbose per-shape notes, `st`/`progress` (console first-run) the tallies and the
// disc-file progress.
const char* runCore(const char* iso, const char* outDir, FILE* log, VertprepStats* st,
                    VertprepProgress progress, void* progressArg) {
	FILE* f = fopen(iso, "rb");
	if (!f) return "cannot open the disc image";
	std::vector<pack::DiscFile> files;
	if (!pack::discFiles(f, files)) {
		fclose(f);
		return "the disc image is not readable";
	}

	pack::Writer w;
	if (!w.open(outDir, "verts.pak", 1 << 20)) {
		fclose(f);
		return "cannot write verts.pak";
	}
	auto put32 = [&](uint32_t v) { w.write(&v, 4); };
	auto put64 = [&](uint64_t v) { w.write(&v, 8); };

	// Header: count and the two offsets are filled in at the end (seekStart).
	w.write(kMagic, 4);
	put32(kVersion);
	put32(0);  // count
	put32(0);  // indexOff
	put32(0);  // groupsOff

	StreamCtx c;
	c.w = &w;
	c.log = log;
	std::vector<std::pair<uint64_t, std::set<uint64_t>>> groups;  // (fileNameHash, keys) one per disc file
	std::vector<uint8_t> raw, dec;
	const uint32_t total = uint32_t(files.size());
	uint32_t done = 0;
	// No model archive is anywhere near this big (the disc's largest is a few MB); the files that are --
	// the .thp movies, 30-125 MB -- hold no models, and reading one would need far more than the console's
	// first-run heap. Skipping them cannot change the pack. The cap sits well above every model file and
	// below every movie.
	constexpr uint32_t kMaxModelFile = 16u << 20;
	for (const pack::DiscFile& df : files) {
		if (df.size <= kMaxModelFile) {
			raw.resize(df.size);
			if (pack::readAt(f, df.off, raw.data(), df.size)) {
				// A Yaz0 file is decompressed into `dec`; an uncompressed one is read straight from `raw`
				// (no needless copy, which would double the memory the biggest files take).
				const uint8_t* data = raw.data();
				size_t dlen = raw.size();
				bool ok = true;
				if (raw.size() >= 16 && memcmp(raw.data(), "Yaz0", 4) == 0) {
					ok = pack::yaz0(raw.data(), raw.size(), dec);
					data = dec.data();
					dlen = dec.size();
				}
				if (ok) {
					std::set<uint64_t> fileKeys;
					c.fileKeys = &fileKeys;
					pack::Rarc ar;
					if (ar.open(data, dlen)) {  // an archive: every J3D file inside it
						for (uint32_t i = 0; i < ar.numEnt; i++) {
							pack::Rarc::Entry en;
							if (!ar.entry(i, en) || en.isDir() || en.size < 0x20) continue;
							if (size_t(en.start) + en.size > dlen - ar.dataOff) continue;
							tryModel(ar.fileData(en), en.size, c);
						}
					} else {  // a bare model file
						tryModel(data, dlen, c);
					}
					c.fileKeys = nullptr;
					if (!fileKeys.empty()) groups.push_back({pack::fileNameHash(df.path.c_str()), std::move(fileKeys)});
				}
			}
		}
		if (progress) progress(progressArg, ++done, total);
	}
	fclose(f);

	// Index: the surviving (non-poisoned) keys, key-sorted (c.where is a std::map). A poisoned key's blob
	// is left in the pack as an orphan the index omits.
	const uint32_t indexOff = w.tell();
	uint32_t survivors = 0;
	for (const auto& kv : c.where) {
		if (c.poisoned.count(kv.first)) continue;
		put64(kv.first);
		put32(kv.second.off);
		put32(kv.second.len);
		survivors++;
	}

	// Groups: per disc file, the surviving keys it reads. groupKeys is one flat array the Group entries
	// index into. A key sits in every group whose disc file read it (shared models).
	const uint32_t groupsOff = w.tell();
	std::vector<Group> gs;
	std::vector<uint64_t> groupKeys;
	for (const auto& g : groups) {
		Group out{g.first, uint32_t(groupKeys.size()), 0};
		for (uint64_t k : g.second)  // g.second is a std::set: sorted, deterministic
			if (c.where.count(k) && !c.poisoned.count(k)) groupKeys.push_back(k), out.count++;
		if (out.count) gs.push_back(out);
	}
	put32(uint32_t(gs.size()));
	for (const Group& g : gs) {
		put64(g.name);
		put32(g.first);
		put32(g.count);
	}
	for (uint64_t k : groupKeys) put64(k);

	const uint32_t packBytes = w.tell();

	w.seekStart();
	w.write(kMagic, 4);
	put32(kVersion);
	put32(survivors);
	put32(indexOff);
	put32(groupsOff);

	const bool ok = !w.failed();
	if (!w.finish(ok)) return "writing verts.pak failed";

	if (log)
		fprintf(log, "vertprep: %llu models, %u lists, %u poisoned, %u disc-file groups -> verts.pak\n",
		        (unsigned long long)c.models, survivors, uint32_t(c.poisoned.size()), uint32_t(gs.size()));
	if (st) {
		st->models = c.models;
		st->lists = survivors;
		st->poisoned = uint32_t(c.poisoned.size());
		st->groups = uint32_t(gs.size());
		st->bytesWritten = packBytes;
	}
	return nullptr;
}

bool generate(const char* iso, const char* outDir, FILE* log) {
	return runCore(iso, outDir, log, nullptr, nullptr, nullptr) == nullptr;
}

const char* run(const char* iso, const char* outDir, VertprepStats* st, VertprepProgress progress,
                void* progressArg) {
	return runCore(iso, outDir, nullptr, st, progress, progressArg);
}

}  // namespace vertprep
