// The arena strip (#278): a stage archive, as loaded and before it is mounted (all of it big-endian as
// on the disc), loses the pixels of every texture the pack can serve. Each such texture's pixels are
// replaced by a 32-byte stub holding the pack's key for them (gx3ds_backend.cpp, TexStub); the
// archive's files are then packed down over what was freed, and the caller hands the tail back to
// the heap. The game keeps every texture header (sizes, formats, wrap modes), so its materials are
// set up as before; only the renderer ever looked at the pixels, and for these it takes the pack's
// copy by the stub's key, without hashing, rechecking or decoding anything.
//
// Left whole: the goop's own files (the game writes their maps while it runs), palette formats (the GPU has none: the renderer
// expands them once, at the first draw), pixels shared in a way this does not follow, and anything the pack
// cannot serve as a model's texture would ask for (GX3DS_PackServes).

#include "texprep/texprep.h"

#include <algorithm>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <vector>

extern "C" uint64_t GX3DS_TexHash(const void* p, uint32_t fmt, uint32_t w, uint32_t h, uint32_t mips);
// (its answer: 0 when the pack cannot serve it, else its slot, 1 + its place in the pack's index)
extern "C" int GX3DS_PackServes(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h, uint32_t mips);
extern "C" int GX3DS_PackHasRaw(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h);

namespace {

uint32_t be16(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v); }
uint32_t align32(uint32_t v) { return (v + 31) & ~31u; }
// A level's bytes as GX tiles it (gx3ds_texdecode.cpp's texLevelBytes, which builds into another unit type).
uint32_t texLevelBytes(uint32_t fmt, uint32_t w, uint32_t h)
{
	uint32_t bw, bh, bb;
	switch (fmt) {
	case 0: case 8: case 14: bw = 8, bh = 8, bb = 32; break;   // I4, CI4, CMPR
	case 1: case 2: case 9: bw = 8, bh = 4, bb = 32; break;    // I8, IA4, CI8
	case 3: case 4: case 5: case 10: bw = 4, bh = 4, bb = 32; break;
	case 6: bw = 4, bh = 4, bb = 64; break;                    // RGBA8
	default: return 0;
	}
	return (w + bw - 1) / bw * ((h + bh - 1) / bh) * bb;
}

// As the renderer's TexStub (gx3ds_backend.cpp), in the 3DS's own byte order.
struct Stub {
	uint32_t magic[2];
	uint64_t hash;
	uint32_t fmt, w, h, levels;
};
const uint32_t kStubMagic = 0x53334453;
const uint32_t kStubBlank = 0x80000000;  // in levels: level 0 all zero, as the renderer's TexStub
const uint32_t kStubSlotShift = 8, kStubSlotMask = 0xFFFFF;  // in levels: its pack slot (#291), as the renderer's
static_assert(sizeof(Stub) == 32, "the renderer's TexStub");

struct Totals {
	uint32_t stubbed, kept, freed;
};

// A run of texture data in a block: pixels (tex true: their texture's size, format, levels) or a palette.
struct Region {
	uint32_t off, len;
	bool tex, stub, keep;
	bool ind;    // read by an indirect stage: its disc bytes from the pack too (TEXPREP_RAW)
	bool blank;  // level 0 all zero (the sea's distant waves): the stub says so (kStubBlank)
	uint32_t fmt, w, h, mips;
	uint64_t hash;
	uint32_t newOff;
};

// The textures of a block (a model's TEX1 section, or a .bti file: base 32-byte aligned in memory),
// n headers from hdrOff (each 0x20, its offsets counted from itself), and nothing but texture data
// from dataMin on, except one more run kept with it (keepOff, keepLen: a TEX1's name table, which
// most models put after the pixels; its new place in *keepNew): the block again with the pixels the
// pack serves as stubs, into out. False when it stays as it is (nothing to strip, or a layout not
// followed).
// The goop layers' maps (pollution*'s I8 textures): stubbed whether or not the pack holds them. Their
// pixels are never read since #283: the game's map is a native buffer of its own (GX3DS_GoopMap,
// started zeroed), and draws binding these pixels are given that buffer.
static bool s_dropMaps;
// Every texture of a model the goop's CPU frame reads (texprepGoopCpu): left to the pack only with its
// disc bytes there, as an indirect texture's.
static bool s_allRaw;
bool stripBlock(const uint8_t* blk, uint32_t len, uint32_t hdrOff, uint32_t n, uint32_t dataMin, uint32_t keepOff, uint32_t keepLen,
                uint32_t* keepNew, const std::vector<bool>* whole, const std::vector<bool>* ind, std::vector<uint8_t>& out, Totals& t)
{
	if (reinterpret_cast<uintptr_t>(blk) & 31) return false;
	std::vector<Region> rs;
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t h = hdrOff + i * 0x20;
		if (h + 0x20 > len) return false;
		const uint8_t* p = blk + h;
		const uint32_t fmt = p[0], w = be16(p + 2), ht = be16(p + 4), pals = be16(p + 0x0A), palOff = be32(p + 0x0C);
		// (The levels as the renderer takes them: textureForMap uploads a texture's mip levels only for
		// GX formats up to RGBA8 but I8, with sides powers of 2. A CMPR texture's are never drawn: it is
		// the pack's ETC1 encode of level 0, whatever its header holds.)
		const uint32_t fileMips = p[0x18] ? p[0x18] : 1, imgOff = be32(p + 0x1C);
		const uint32_t mips = fmt == 1 || fmt > 6 || (w & (w - 1)) || (ht & (ht - 1)) ? 1 : fileMips;
		if (fmt > 14 || !w || !ht || w > 1024 || ht > 1024) return false;
		uint32_t bytes = 0;
		for (uint32_t l = 0; l < fileMips && (w >> l) && (ht >> l); l++) bytes += texLevelBytes(fmt, w >> l, ht >> l);  // (all the file holds)
		if (!bytes || h + imgOff < dataMin || h + imgOff + bytes > len) return false;
		rs.push_back(Region{h + imgOff, bytes, true, false, whole && i < whole->size() && (*whole)[i], s_allRaw || (ind && i < ind->size() && (*ind)[i]), false, fmt, w, ht, mips, 0, 0});
		// (CI formats, palette and indices both kept: the GPU has no palette formats, so the renderer
		// expands them once, at the first draw, with the palette then in TMEM; a pack entry would save
		// only the indices, one 2 KB texture on the disc, in common.szs.)
		if (p[8] && pals) {  // a palette: kept as it is
			if (h + palOff < dataMin || h + palOff + pals * 2 > len) return false;
			rs.push_back(Region{h + palOff, pals * 2, false, false, true, false, false, 0, 0, 0, 0, 0, 0});
		}
	}
	if (keepLen) {
		if (keepOff < dataMin || keepOff + keepLen > len) return false;
		rs.push_back(Region{keepOff, keepLen, false, false, true, false, false, 0xFF, 0, 0, 0, 0, 0});
	}
	std::sort(rs.begin(), rs.end(), [](const Region& a, const Region& b) { return a.off < b.off; });
	// Pixels used by several headers: one region (the same texture); any other overlap: left alone.
	std::vector<Region> u;
	for (const Region& r : rs) {
		if (!u.empty() && r.off < u.back().off + u.back().len) {
			if (r.off != u.back().off || r.len != u.back().len || r.tex != u.back().tex || r.fmt != u.back().fmt) return false;
			u.back().keep = u.back().keep || r.keep;  // (any header that needs the pixels keeps them)
			u.back().ind = u.back().ind || r.ind;
			continue;
		}
		u.push_back(r);
	}
	if (u.empty() || u.front().off < dataMin) return false;
	bool any = false;
	for (Region& r : u) {
		// (A texture of one 32-byte tile, the least any is, as well: its stub frees nothing but leaves the
		// renderer one way to every texture, #290.)
		if (!r.tex || r.keep || r.fmt == 8 || r.fmt == 9 || r.fmt == 10 || r.len < sizeof(Stub)) continue;
		const uint32_t l0 = texLevelBytes(r.fmt, r.w, r.h);
		if (r.mips > 1) {  // a blank level 0 (the sea's distant waves): the renderer draws the levels below
			r.blank = true;
			for (uint32_t i = 0; i < l0 && r.blank; i++) r.blank = blk[r.off + i] == 0;
		}
		r.hash = GX3DS_TexHash(blk + r.off, r.fmt, r.w, r.h, r.mips);  // (the pack's key: with its levels' hash when ambiguous)
		if (s_dropMaps && r.fmt == 1 && !GX3DS_PackServes(r.hash, r.fmt, r.w, r.h, r.mips)) {
			r.stub = any = true;  // (a goop layer's map: nothing reads these pixels, see below)
			continue;
		}
		if (!GX3DS_PackServes(r.hash, r.fmt, r.w, r.h, r.mips) || (r.ind && !GX3DS_PackHasRaw(r.hash, r.fmt, r.w, r.h))) {
			t.kept += r.len;
			continue;
		}
		r.stub = any = true;
	}
	if (!any) return false;
	const uint32_t dataStart = u.front().off;
	out.assign(blk, blk + dataStart);
	for (Region& r : u) {
		out.resize(align32(uint32_t(out.size())), 0);
		r.newOff = uint32_t(out.size());
		if (r.stub) {
			// (its slot: where the pack's index holds it, so its binds go straight to it, #291; 0 for a
			// goop layer's map, which the pack does not hold)
			const uint32_t slot = uint32_t(GX3DS_PackServes(r.hash, r.fmt, r.w, r.h, r.mips));
			const Stub s{{kStubMagic, ~kStubMagic}, r.hash, r.fmt, r.w, r.h,
			             r.mips | (slot <= kStubSlotMask ? slot << kStubSlotShift : 0) | (r.blank ? kStubBlank : 0)};
			const uint8_t* sp = reinterpret_cast<const uint8_t*>(&s);
			out.insert(out.end(), sp, sp + sizeof s);
			t.stubbed++, t.freed += r.len - sizeof s;
		} else {
			out.insert(out.end(), blk + r.off, blk + r.off + r.len);
		}
	}
	out.resize(align32(uint32_t(out.size())), 0);
	if (keepLen && keepNew)
		for (const Region& r : u)
			if (r.off == keepOff && r.fmt == 0xFF) *keepNew = r.newOff;
	// Each header's offsets to where its pixels and palette now are.
	for (uint32_t i = 0; i < n; i++) {
		const uint32_t h = hdrOff + i * 0x20;
		uint8_t* p = out.data() + h;
		for (int which = 0; which < 2; which++) {
			const uint32_t at = which ? 0x0C : 0x1C;
			if (which && !(p[8] && be16(p + 0x0A))) continue;
			const uint32_t old = h + be32(p + at);
			for (const Region& r : u)
				if (r.off == old) {
					put32(p + at, r.newOff - h);
					break;
				}
		}
	}
	return true;
}

// The end of a TEX1 section's name table (ResNTAB: a count, then a hash and an offset per name).
uint32_t ntabEnd(const uint8_t* sec, uint32_t len, uint32_t at)
{
	if (at + 4 > len) return len;
	const uint32_t n = be16(sec + at);
	uint32_t end = at + 4 + n * 4;
	for (uint32_t i = 0; i < n && at + 4 + i * 4 + 4 <= len; i++) {
		uint32_t s = at + be16(sec + at + 4 + i * 4 + 2);
		while (s < len && sec[s]) s++;
		end = std::max(end, s + 1);
	}
	return end;
}


// A model file (J3D2, big-endian): its TEX1 section stripped, the file again into out.
bool stripModel(const uint8_t* d, uint32_t size, std::vector<uint8_t>& out, Totals& t)
{
	if (size < 0x20 || be32(d) != 0x4A334432) return false;  // 'J3D2'
	uint32_t at = 0x20;
	const uint32_t sections = be32(d + 12);
	std::vector<bool> whole, ind;  // TEX1 textures to keep, and those indirect stages read (MAT3 comes before TEX1)
	for (uint32_t s = 0; s < sections && at + 8 <= size; s++) {
		const uint32_t tag = be32(d + at), len = be32(d + at + 4);
		if (len < 8 || at + len > size) return false;
		if (tag == 0x4D415433) texprepIndirectTextures(d + at, len, ind);  // 'MAT3'
		if (tag == 0x54455831) {  // 'TEX1'
			const uint8_t* sec = d + at;
			if (len < 0x14) return false;
			const uint32_t n = be16(sec + 8), hdr = be32(sec + 12), names = be32(sec + 16);
			// The name table before the headers' end: part of what stays at the front; after it (most
			// models: after the pixels), moved with the texture data.
			uint32_t dataMin = hdr + n * 0x20, keepOff = 0, keepLen = 0, keepNew = 0;
			if (names && names < dataMin) dataMin = std::max(dataMin, ntabEnd(sec, len, names));
			else if (names) keepOff = names, keepLen = ntabEnd(sec, len, names) - names;
			std::vector<uint8_t> tex;
			if (!stripBlock(sec, len, hdr, n, dataMin, keepOff, keepLen, &keepNew, &whole, &ind, tex, t)) return false;
			put32(tex.data() + 4, uint32_t(tex.size()));
			if (keepLen) put32(tex.data() + 16, keepNew);
			out.assign(d, d + at);
			out.insert(out.end(), tex.begin(), tex.end());
			out.insert(out.end(), d + at + len, d + size);
			put32(out.data() + 8, uint32_t(out.size()));
			return true;
		}
		at += len;
	}
	return false;
}

// A BTI file (one header at 0, its offsets counted from it): stripped as a block of one texture.
bool stripBti(const uint8_t* d, uint32_t size, bool indirect, std::vector<uint8_t>& out, Totals& t)
{
	uint32_t keepNew = 0;
	const std::vector<bool> ind(1, indirect);
	return size > 0x20 && stripBlock(d, size, 0, 1, 0x20, 0, 0, &keepNew, nullptr, &ind, out, t);
}

// A particle file (JPA, "JEFFjpa1", big-endian): blocks of a tag and a size after a 32-byte header,
// a count of them at 0x0C. A TEX1 block holds a name and then one BTI header at +0x20, its offsets
// counted from that header: each stripped as a block of one texture (#290), the block's size made
// again. A block shrinks by whole 32-byte steps, so the blocks after it keep their alignment.
bool stripJpa(const uint8_t* d, uint32_t size, std::vector<uint8_t>& out, Totals& t)
{
	if (size < 0x20 || memcmp(d, "JEFFjpa1", 8) != 0) return false;
	const uint32_t n = be32(d + 0x0C);
	out.assign(d, d + 0x20);
	bool any = false;
	uint32_t at = 0x20;
	for (uint32_t i = 0; i < n; i++) {
		if (at + 8 > size) return false;
		const uint32_t tag = be32(d + at), len = be32(d + at + 4);
		if (len < 8 || at + len > size) return false;
		std::vector<uint8_t> tex;
		uint32_t keepNew = 0;
		if (tag == 0x54455831 && len > 0x40 && stripBlock(d + at + 0x20, len - 0x20, 0, 1, 0x20, 0, 0, &keepNew, nullptr, nullptr, tex, t)) {
			uint32_t newLen = 0x20 + uint32_t(tex.size());
			while ((len - newLen) & 31) newLen++;  // (zero padding after the texture)
			const size_t b = out.size();
			out.insert(out.end(), d + at, d + at + 0x20);
			out.insert(out.end(), tex.begin(), tex.end());
			out.resize(b + newLen, 0);
			put32(out.data() + b + 4, newLen);
			any = true;
		} else {
			out.insert(out.end(), d + at, d + at + len);
		}
		at += len;
	}
	out.insert(out.end(), d + at, d + size);  // (anything after the blocks)
	return any;
}

// A font (BFN, "FONTbfn1", big-endian): blocks after a 32-byte header, their count at 0x0C, the
// file's size at 0x08. A GLY1 block's glyph sheets follow its 32-byte header, textureSize bytes
// each (JUTResFont::loadImage finds sheet i at data + i * textureSize): with the pack holding every
// sheet, each is a stub and textureSize 32, so that arithmetic lands on the stubs (#290).
bool stripFont(const uint8_t* d, uint32_t size, std::vector<uint8_t>& out, Totals& t)
{
	if (size < 0x20 || memcmp(d, "FONTbfn1", 8) != 0) return false;
	const uint32_t n = be32(d + 0x0C);
	out.assign(d, d + 0x20);
	bool any = false;
	uint32_t at = 0x20;
	for (uint32_t i = 0; i < n; i++) {
		if (at + 8 > size) return false;
		const uint32_t tag = be32(d + at), len = be32(d + at + 4);
		if (len < 8 || at + len > size) return false;
		const uint8_t* g = d + at;
		const uint32_t page = tag == 0x474C5931 && len >= 0x20 ? be32(g + 0x10) : 0;  // 'GLY1'
		const uint32_t fmt = page ? be16(g + 0x14) : 0, w = page ? be16(g + 0x1A) : 0, h = page ? be16(g + 0x1C) : 0;
		const uint32_t pages = page ? (len - 0x20) / page : 0;
		bool all = pages && w && h && fmt <= 6 && page >= texLevelBytes(fmt, w, h) && !(reinterpret_cast<uintptr_t>(g + 0x20) & 31);
		std::vector<uint64_t> hash(pages);
		for (uint32_t p = 0; p < pages && all; p++) {
			hash[p] = GX3DS_TexHash(g + 0x20 + p * page, fmt, w, h, 1);
			all = GX3DS_PackServes(hash[p], fmt, w, h, 1) != 0;
		}
		if (all) {
			const size_t b = out.size();
			out.insert(out.end(), g, g + 0x20);
			for (uint32_t p = 0; p < pages; p++) {
				const Stub s{{kStubMagic, ~kStubMagic}, hash[p], fmt, w, h, 1};
				const uint8_t* sp = reinterpret_cast<const uint8_t*>(&s);
				out.insert(out.end(), sp, sp + sizeof s);
				t.stubbed++, t.freed += page - sizeof s;
			}
			put32(out.data() + b + 4, uint32_t(out.size() - b));
			put32(out.data() + b + 0x10, sizeof(Stub));
			any = true;
		} else {
			if (page) t.kept += len - 0x20;
			out.insert(out.end(), g, g + len);
		}
		at += len;
	}
	out.insert(out.end(), d + at, d + size);
	put32(out.data() + 8, uint32_t(out.size()));
	return any;
}

bool hasExt(const char* name, const char* ext)
{
	const char* dot = strrchr(name, '.');
	return dot && strcasecmp(dot, ext) == 0;
}

}  // namespace

// arc: a RARC archive as loaded (big-endian, not yet mounted), 32-byte aligned. Strips it in place;
// returns its new size (its old one when nothing changed). name: for the log.
extern "C" uint32_t SMS3DS_StripArchive(void* arc, const char* name)
{
	uint8_t* h = static_cast<uint8_t*>(arc);
	if (!h || be32(h) != 0x52415243) return 0;  // 'RARC'
	const uint32_t total = be32(h + 4), hdrLen = be32(h + 8), fdOff = be32(h + 0x0C), fdLen = be32(h + 0x10);
	if (reinterpret_cast<uintptr_t>(h) & 31) return total;
	const uint8_t* info = h + hdrLen;
	const uint32_t nFiles = be32(info + 8), feOff = be32(info + 0x0C), strOff = be32(info + 0x14);
	uint8_t* fe = const_cast<uint8_t*>(info) + feOff;
	const char* strs = reinterpret_cast<const char*>(info + strOff);
	uint8_t* data = h + hdrLen + fdOff;
	// The files, in the order of their data (each moved down over what the ones before it freed).
	std::vector<uint32_t> order;
	for (uint32_t i = 0; i < nFiles; i++) {
		const uint8_t* e = fe + i * 0x14;
		const uint32_t type = e[4];
		if ((type & 1) && !(type & 2)) order.push_back(i);
	}
	std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return be32(fe + a * 0x14 + 8) < be32(fe + b * 0x14 + 8); });
	Totals t{};
	std::vector<uint8_t> out;
	uint32_t pos = 0, lastOld = ~0u, lastNew = 0, lastLen = 0;
	for (uint32_t i : order) {
		uint8_t* e = fe + i * 0x14;
		const uint32_t off = be32(e + 8), size = be32(e + 12);
		if (off == lastOld) {  // (two entries for the same data)
			put32(e + 8, lastNew), put32(e + 12, lastLen);
			continue;
		}
		if (off + size > fdLen || off < pos) return total;  // (a layout not followed: left; nothing moved yet past here)
		const char* fname = strs + (be32(e + 4) & 0xFFFFFF);
		bool stripped = false;
		out.clear();
		// (The goop layers' own files (pollution*): their maps dropped (s_dropMaps), their other
		// textures as any. The textures the goop's CPU frame reads (texprepGoopCpu: the stamps' shapes
		// and models, Petey's goop ball among them, #290): left to the pack only with their disc bytes
		// there, which the CPU frame then reads (#283).)
		s_dropMaps = !strncasecmp(fname, "pollution", 9);
		s_allRaw = texprepGoopCpu(fname) && !hasExt(fname, ".bti");
		if (hasExt(fname, ".bmd") || hasExt(fname, ".bdl") || hasExt(fname, ".bmt")) {  // (.bmt: a material set, J3D2 with MAT3 and TEX1, #290)
			stripped = stripModel(data + off, size, out, t);
		} else if (hasExt(fname, ".bfn")) {
			stripped = stripFont(data + off, size, out, t);
		} else if (hasExt(fname, ".jpa")) {
			stripped = stripJpa(data + off, size, out, t);
		} else if (hasExt(fname, ".bti")) {
			stripped = stripBti(data + off, size, texprepIndirectBti(fname) || texprepGoopCpu(fname), out, t);
		}
		s_dropMaps = s_allRaw = false;
		pos = align32(pos);
		const uint32_t newLen = stripped ? uint32_t(out.size()) : size;
		memmove(data + pos, stripped ? out.data() : data + off, newLen);
		put32(e + 8, pos), put32(e + 12, newLen);
		lastOld = off, lastNew = pos, lastLen = newLen;
		pos += newLen;
	}
	if (!t.stubbed) return total;
	const uint32_t newFd = align32(pos);
	put32(h + 4, hdrLen + fdOff + newFd);
	put32(h + 0x10, newFd);
	if (be32(h + 0x14) == fdLen) put32(h + 0x14, newFd);
	fprintf(stderr, "[strip] %s: %lu textures' pixels left to the pack, %lu KB freed (%lu KB -> %lu KB); %lu KB of textures the pack cannot serve kept\n",
	        name ? name : "archive", (unsigned long)t.stubbed, (unsigned long)((total - (hdrLen + fdOff + newFd)) >> 10), (unsigned long)(total >> 10),
	        (unsigned long)((hdrLen + fdOff + newFd) >> 10), (unsigned long)(t.kept >> 10));
	return hdrLen + fdOff + newFd;
}
