// texprep (texprep.h): the disc image's CMPR textures as ETC1 encodes, ahead of the game.
#include "texprep.h"
#include "texconv.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctype.h>
#include <math.h>
#include <map>
#include <mutex>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <sys/stat.h>
#ifdef _WIN32  // the PC tool built for Windows (tools/texprep)
#include <direct.h>
#define mkdir(dir, mode) _mkdir(dir)
#define fseek _fseeki64  // long is 32 bits there
#endif
#include <vector>

// gx3ds_texdecode.cpp's decoder (the game's own), and pica/etc1_enc.c's encoder.
namespace gx {
void decodeTexture(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* tlut, uint32_t tlutFmt,
                   uint8_t* out);
uint32_t texLevelBytes(uint32_t fmt, uint32_t w, uint32_t h);
}  // namespace gx
using gx::decodeTexture;
using gx::texLevelBytes;
#include "../pica/etc1_enc.h"

static const uint32_t kMaxSide = 1024;  // gx3ds_backend.cpp's kMaxTexSide

uint32_t texprepSide(uint32_t v) {
	uint32_t p = 8;
	while (p < v && p < kMaxSide) p <<= 1;
	return p;
}

int texprepLevels(uint32_t pw, uint32_t ph) {
	int mr = 0;
	while (mr < 2 && (pw >> (mr + 1)) >= 8 && (ph >> (mr + 1)) >= 8) mr++;
	return 1 + mr;
}

uint32_t texprepLevelBytes(uint32_t pw, uint32_t ph, int l, bool alpha) { return (pw >> l) * (ph >> l) / (alpha ? 1 : 2); }

void texprepPath(char* out, size_t n, const char* dir, uint64_t hash, uint32_t pw, uint32_t ph, bool alpha) {
	snprintf(out, n, "%s/%016llx-%ux%u-%c.etc", dir, (unsigned long long)hash, unsigned(pw), unsigned(ph), alpha ? 'a' : 'n');
}

// The 3DS build's hashBytes (seed 0), from patches/sms-port/0019-3ds-hash-32bit.patch, not the PC
// port's 64-bit one: the game looks its encodes up by this, so the PC tool must make the same.
static inline uint32_t hashRotl(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }
static inline uint32_t hashMix(uint32_t h) {
	h ^= h >> 15;
	h *= 0x85EBCA77u;
	h ^= h >> 13;
	h *= 0xC2B2AE3Du;
	h ^= h >> 16;
	return h;
}

uint64_t texprepHash(const void* data, size_t n) {
	const uint32_t P1 = 0x9E3779B1u, P2 = 0x85EBCA77u, P3 = 0xC2B2AE3Du, P4 = 0x27D4EB2Fu;
	const uint8_t* p = static_cast<const uint8_t*>(data);
	const uint32_t s0 = uint32_t(n), s1 = 0x165667B1u;
	uint32_t a = s0 + P1 + P2, b = s0 + P2, c = s1, d = s1 - P1;
	size_t left = n;
	while (left >= 16) {
		uint32_t w[4];
		memcpy(w, p, 16);
		a = hashRotl(a + w[0] * P2, 13) * P1;
		b = hashRotl(b + w[1] * P2, 13) * P1;
		c = hashRotl(c + w[2] * P2, 13) * P1;
		d = hashRotl(d + w[3] * P2, 13) * P1;
		p += 16;
		left -= 16;
	}
	while (left >= 4) {
		uint32_t w;
		memcpy(&w, p, 4);
		a = hashRotl(a + w * P3, 17) * P4;
		b ^= a;
		p += 4;
		left -= 4;
	}
	uint32_t w = 0;
	memcpy(&w, p, left);
	a = hashRotl(a + (w + uint32_t(left)) * P3, 17) * P4;
	const uint32_t hi = hashMix(hashRotl(a, 1) + hashRotl(b, 7) + hashRotl(c, 12) + hashRotl(d, 18) + uint32_t(n));
	const uint32_t lo = hashMix((a ^ hashRotl(c, 16)) * P2 + (b ^ hashRotl(d, 16)) * P3 + s1);
	return (uint64_t(hi) << 32) | lo;
}

bool texprepEncode(const uint8_t* data, uint32_t w, uint32_t h, uint8_t** out, uint32_t* bytes, bool* alpha, uint32_t* pwOut,
                   uint32_t* phOut, uint64_t* err, const Etc1Effort* effort, uint32_t* avg, uint8_t* minA) {
	// As textureForMap: decoded (RGBA8), alpha when any texel is not opaque (smallTexFormat's choice
	// for CMPR comes to that), resampled to the power-of-2 size by nearest texel.
	std::vector<uint8_t> rgba(size_t(w) * h * 4), scaled;
	decodeTexture(data, 14, w, h, nullptr, 0, rgba.data());
	bool a = false;
	for (size_t i = 3; i < rgba.size() && !a; i += 4) a = rgba[i] != 255;
	const uint32_t pw = texprepSide(w), ph = texprepSide(h);
	const uint8_t* src = rgba.data();
	if (pw != w || ph != h) {
		scaled.resize(size_t(pw) * ph * 4);
		for (uint32_t y = 0; y < ph; y++) {
			const uint8_t* row = rgba.data() + size_t(y * h / ph) * w * 4;
			uint8_t* o = scaled.data() + size_t(y) * pw * 4;
			for (uint32_t x = 0; x < pw; x++) memcpy(o + x * 4, row + (x * w / pw) * 4, 4);
		}
		src = scaled.data();
	}
	if (avg) {  // (textureForMap's "average colour", over the same texels)
		uint64_t sum[4] = {0, 0, 0, 0};
		uint8_t lo = 255;
		const size_t px = size_t(pw) * ph;
		for (size_t i = 0; i < px; i++) {
			for (int c = 0; c < 4; c++) sum[c] += src[i * 4 + c];
			lo = src[i * 4 + 3] < lo ? src[i * 4 + 3] : lo;
		}
		*avg = uint32_t(sum[0] / px) << 24 | uint32_t(sum[1] / px) << 16 | uint32_t(sum[2] / px) << 8 | uint32_t(sum[3] / px);
		if (minA) *minA = lo;
	}
	const int levels = texprepLevels(pw, ph);
	uint32_t total = 0;
	for (int l = 0; l < levels; l++) total += texprepLevelBytes(pw, ph, l, a);
	uint8_t* o = static_cast<uint8_t*>(malloc(total));
	if (!o) return false;
	std::vector<uint8_t> chain[2];
	const uint8_t* lv = src;
	uint8_t* d = o;
	for (int l = 0; l < levels; l++) {
		const uint32_t lw = pw >> l, lh = ph >> l;
		if (l) {  // the 2x2 averages of the level before (gx3ds_backend.cpp's etcEncode, textureForMap)
			const uint32_t sw = pw >> (l - 1);
			std::vector<uint8_t>& c = chain[(l - 1) & 1];
			c.resize(size_t(lw) * lh * 4);
			for (uint32_t y = 0; y < lh; y++) {
				const uint8_t* r0 = lv + size_t(2 * y) * sw * 4;
				const uint8_t* r1 = r0 + size_t(sw) * 4;
				uint8_t* q = c.data() + size_t(y) * lw * 4;
				for (uint32_t x = 0; x < lw; x++, r0 += 8, r1 += 8, q += 4)
					for (int k = 0; k < 4; k++) q[k] = uint8_t((r0[k] + r0[4 + k] + r1[k] + r1[4 + k] + 2) >> 2);
			}
			lv = c.data();
		}
		const uint64_t e = etc1_encode_tex(d, lw, lh, lv, a, effort);
		if (l == 0 && err) *err = e;
		d += texprepLevelBytes(pw, ph, l, a);
	}
	*out = o;
	*bytes = total;
	*alpha = a;
	*pwOut = pw;
	*phOut = ph;
	return true;
}

// ---- The disc image: its file system, Yaz0, RARC, J3D models' TEX1 and BTI files ----

static inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
static inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

struct DiscFile {
	std::string path;
	uint32_t off, size;
};

static bool readAt(FILE* f, uint64_t off, void* out, size_t n) {
	return fseek(f, off, SEEK_SET) == 0 && fread(out, 1, n, f) == n;
}

static bool discFiles(FILE* f, std::vector<DiscFile>& out) {
	uint8_t head[0x440];
	if (!readAt(f, 0, head, sizeof head)) return false;
	const uint32_t fstOff = be32(head + 0x424), fstSize = be32(head + 0x428);
	if (!fstSize || fstSize > (64u << 20)) return false;
	std::vector<uint8_t> fst(fstSize);
	if (!readAt(f, fstOff, fst.data(), fstSize)) return false;
	const uint32_t n = be32(&fst[8]);
	if (size_t(n) * 12 > fstSize) return false;
	const size_t strtab = size_t(n) * 12;
	std::vector<std::pair<uint32_t, std::string>> stack{{n, ""}};
	for (uint32_t i = 1; i < n; i++) {
		while (stack.size() > 1 && i >= stack.back().first) stack.pop_back();
		const size_t no = strtab + (be32(&fst[i * 12]) & 0xFFFFFF);
		if (no >= fstSize) return false;
		const std::string path = stack.back().second + "/" + reinterpret_cast<const char*>(&fst[no]);
		const uint32_t a = be32(&fst[i * 12 + 4]), b = be32(&fst[i * 12 + 8]);
		if (fst[i * 12]) stack.push_back({b, path});
		else out.push_back(DiscFile{path, a, b});
	}
	return true;
}

static bool yaz0(const uint8_t* d, size_t n, std::vector<uint8_t>& out) {
	if (n < 16 || memcmp(d, "Yaz0", 4) != 0) return false;
	const uint32_t size = be32(d + 4);
	out.assign(size, 0);
	size_t src = 16, dst = 0;
	while (dst < size && src < n) {
		const uint8_t code = d[src++];
		for (int bit = 7; bit >= 0 && dst < size && src < n; bit--) {
			if (code & (1 << bit)) {
				out[dst++] = d[src++];
			} else {
				if (src + 1 >= n) return false;
				const uint8_t b1 = d[src], b2 = d[src + 1];
				src += 2;
				const size_t back = ((b1 & 0xF) << 8 | b2) + 1;
				uint32_t len = b1 >> 4;
				if (len == 0) {
					if (src >= n) return false;
					len = d[src++] + 0x12;
				} else {
					len += 2;
				}
				if (back > dst) return false;
				for (uint32_t k = 0; k < len && dst < size; k++, dst++) out[dst] = out[dst - back];
			}
		}
	}
	return dst == size;
}

struct Found {
	const uint8_t* data;  // level 0
	uint32_t w, h;
	uint64_t hash;
	uint32_t fmt = 14;      // CMPR, or a picture on kShrinkList ...
	uint32_t tw = 0, th = 0;  // ... and the size it is made at
	int mips = 1;             // the levels a draw uses (texconvMipLevels), all of them in the data
	bool bti = false;         // a BTI file's (drawn as a 2D picture or on a model), else a model's
	uint64_t levelsHash = 0;  // with levels: the hash of levels 1 and on (texprepLevelsKey)
	bool flat = false;        // a model drawn in 2D (texprepModelIn2D): its flat form too
	bool indirect = false;    // read by an indirect stage: its disc bytes too (TEXPREP_RAW) ...
	bool rawOnly = false;     // ... made by an entry of its own, this
};

// 2D pictures made ahead at the size they are drawn at (TEXPREP_PICTURE), the game's own being
// larger: stretched to a power of 2 (nearest) and shrunk again on the screen, they look rough. By
// format, size and data hash, and the size on the 400x240 top screen (render_size's default).
struct Shrink {
	uint32_t fmt, w, h;
	uint64_t hash;
	uint32_t tw, th;
};
static const Shrink kShrinkList[] = {
    {5, 460, 304, 0x7580065394cb5ed3ull, 356, 189},  // the title screen's logo (#137): 570x353 of 640x448
};

// A BTI header (0x20 bytes) at hdr, its image at base + its offset: a CMPR one into found.
static void btiHeader(const uint8_t* buf, size_t n, size_t hdr, size_t base, std::vector<Found>& found) {
	if (hdr + 0x20 > n) return;
	const uint8_t* p = buf + hdr;
	const uint32_t fmt = p[0], w = be16(p + 2), h = be16(p + 4), img = be32(p + 0x1C);
	for (const Shrink& s : kShrinkList)
		if (fmt == s.fmt && w == s.w && h == s.h && base + img + texLevelBytes(fmt, w, h) <= n) {
			const uint8_t* data = buf + base + img;
			const uint64_t hash = texprepHash(data, texLevelBytes(fmt, w, h));
			if (hash == s.hash) found.push_back(Found{data, w, h, hash, fmt, s.tw, s.th});
		}
	// Every format but the palette ones (their palette is hashed as TMEM holds it, which the file
	// does not say all of: left to the game). CMPR ones as ETC1 (texprepEncode) when 8 a side or more.
	if (w < 1 || h < 1 || w > 1024 || h > 1024 || fmt > 14 || fmt == 7 || (fmt >= 8 && fmt <= 13)) return;
	if (fmt == 14 && (w < 8 || h < 8)) return;
	const uint32_t bytes = texLevelBytes(fmt, w, h);
	if (base + img + bytes > n) return;
	const uint8_t* data = buf + base + img;
	Found t{data, w, h, texprepHash(data, bytes), fmt};
	t.bti = hdr == 0 && base == 0;
	t.mips = texconvMipLevels(fmt, w, h, p[0x14], int8_t(p[0x17]));
	if (t.mips > p[0x18]) t.mips = p[0x18] ? p[0x18] : 1;
	size_t need = 0;
	for (int l = 0; l < t.mips; l++) need += texLevelBytes(fmt, w >> l, h >> l);
	if (base + img + need > n) t.mips = 1;
	found.push_back(t);
}

// A J3D file (bmd, bdl, bmt...): its TEX1 section's textures.
void texprepIndirectTextures(const uint8_t* sec, uint32_t len, std::vector<bool>& out) {
	// MAT3: material count +8, init data +0x0C, material ids +0x10, indirect data +0x18, the texture
	// numbers +0x48; an init (0x14C) has its texture slots at 0x84, an indirect entry (0x138) is
	// enabled at +0, its stage count at +1 and its stages' (texcoord, map) at +4. A material's index
	// and the init it remaps to are not told apart here: more marked, never fewer.
	if (len < 0x4C) return;
	const uint32_t n = be16(sec + 8), init = be32(sec + 0x0C), ids = be32(sec + 0x10), ind = be32(sec + 0x18), texNo = be32(sec + 0x48);
	if (!ind || !init || !texNo || ind >= len || init >= len || texNo >= len) return;
	auto mark = [&](uint32_t initIdx, uint32_t map) {
		const uint32_t m = init + initIdx * 0x14C;
		if (map >= 8 || m + 0x14C > len) return;
		const uint32_t slot = be16(sec + m + 0x84 + map * 2);
		if (slot == 0xFFFF || texNo + slot * 2 + 2 > len) return;
		const uint32_t tex = be16(sec + texNo + slot * 2);
		if (tex < 1024) {
			if (out.size() <= tex) out.resize(tex + 1, false);
			out[tex] = true;
		}
	};
	for (uint32_t k = 0; k < n; k++) {
		const uint32_t e = ind + k * 0x138;
		if (e + 0x138 > len) break;
		const uint32_t stages = sec[e + 1];
		if (!sec[e] || !stages) continue;
		for (uint32_t st = 0; st < stages && st < 4; st++) {
			const uint32_t map = sec[e + 4 + st * 4 + 1];
			mark(k, map);
			if (ids && ids + k * 2 + 2 <= len) mark(be16(sec + ids + k * 2), map);
		}
	}
}

static void j3d(const uint8_t* buf, size_t n, std::vector<Found>& found, const std::string& name) {
	const size_t first = found.size();
	if (n < 0x20 || memcmp(buf, "J3D", 3) != 0) return;
	const uint32_t sections = be32(buf + 0x0C);
	size_t at = 0x20;
	std::vector<bool> ind;  // (MAT3 comes before TEX1)
	for (uint32_t s = 0; s < sections && at + 8 <= n; s++) {
		const uint32_t size = be32(buf + at + 4);
		if (memcmp(buf + at, "MAT3", 4) == 0 && at + size <= n) texprepIndirectTextures(buf + at, size, ind);
		if (memcmp(buf + at, "TEX1", 4) == 0 && at + 0x14 <= n) {
			const uint32_t count = be16(buf + at + 8), hdrs = be32(buf + at + 0x0C);
			for (uint32_t i = 0; i < count; i++) {
				const size_t h = at + hdrs + size_t(i) * 0x20;
				const size_t before = found.size();
				btiHeader(buf, n, h, h, found);  // (a TEX1 entry's image offset counts from the entry)
				if (i < ind.size() && ind[i])
					for (size_t k = before; k < found.size(); k++) found[k].indirect = true;
			}
		}
		if (size < 8) break;
		at += size;
	}
	if (texprepModelIn2D(name.c_str()))
		for (size_t i = first; i < found.size(); i++) found[i].bti = found[i].flat = true;  // (the 2D forms too)
	if (texprepGoopCpu(name.c_str()))
		for (size_t i = first; i < found.size(); i++) found[i].indirect = true;  // (the disc bytes too: the goop's CPU frame reads them)
}

// A particle file (JPA, "JEFFjpa1"): each TEX1 block holds a name (0x14 bytes) and then one BTI
// header, its image offset counting from that header. Particles are drawn on 3D quads, and the
// screen's own (the shine get's stars, ms_2d_*) as 2D pictures: both forms (#290, the arena strip
// leaves their pixels to the pack).
static void jpa(const uint8_t* buf, size_t n, std::vector<Found>& found) {
	const size_t first = found.size();
	for (size_t at = 0x20; at + 0x40 <= n; at += 4) {  // (blocks are 4-aligned)
		if (memcmp(buf + at, "TEX1", 4) != 0) continue;
		const size_t size = be32(buf + at + 4);
		if (size >= 0x40 && at + size <= n) btiHeader(buf, at + size, at + 0x20, at + 0x20, found);
	}
	for (size_t i = first; i < found.size(); i++) found[i].bti = found[i].flat = true;
}

// A font (BFN, "FONTbfn1"): blocks of a tag and a size after a 32-byte header, a count of them at
// 0x0C. A GLY1 block's glyph sheets (pages) follow its 32-byte header, textureSize bytes each, all
// of one format and size: each a 2D picture, drawn at its own size (#290: the arena strip leaves
// the font's pixels to the pack).
static void bfn(const uint8_t* buf, size_t n, std::vector<Found>& found) {
	const uint32_t blocks = be32(buf + 0x0C);
	size_t at = 0x20;
	for (uint32_t i = 0; i < blocks && at + 0x20 <= n; i++) {
		const size_t size = be32(buf + at + 4);
		if (size < 8 || at + size > n) return;
		if (memcmp(buf + at, "GLY1", 4) == 0) {
			const uint8_t* g = buf + at;
			const uint32_t page = be32(g + 0x10), fmt = be16(g + 0x14), w = be16(g + 0x1A), h = be16(g + 0x1C);
			if (page && w && h && w <= 1024 && h <= 1024 && fmt <= 6 && page >= texLevelBytes(fmt, w, h))
				for (size_t p = at + 0x20; p + page <= at + size; p += page) {
					Found f{buf + p, w, h, texprepHash(buf + p, texLevelBytes(fmt, w, h)), fmt};
					f.bti = true;
					found.push_back(f);
				}
		}
		at += size;
	}
}

static void scan(const uint8_t* buf, size_t n, const std::string& name, std::vector<Found>& found,
                 std::vector<std::vector<uint8_t>>& keep, int depth);

// A RARC archive's files, each scanned.
static void rarc(const uint8_t* d, size_t n, std::vector<Found>& found, std::vector<std::vector<uint8_t>>& keep, int depth) {
	if (n < 0x40 || memcmp(d, "RARC", 4) != 0) return;
	const size_t dataOff = size_t(be32(d + 0x0C)) + 0x20, info = 0x20;
	const uint32_t numEnt = be32(d + info + 8);
	const size_t entOff = be32(d + info + 0x0C) + info, strOff = be32(d + info + 0x14) + info;
	for (uint32_t e = 0; e < numEnt; e++) {
		const size_t q = entOff + size_t(e) * 0x14;
		if (q + 0x10 > n) break;
		const uint16_t flags = be16(d + q + 4), noff = be16(d + q + 6);
		const uint32_t a = be32(d + q + 8), b = be32(d + q + 12);
		if ((flags >> 8) & 0x02) continue;  // (a folder: its files are entries too)
		const char* nm = strOff + noff < n ? reinterpret_cast<const char*>(d + strOff + noff) : "";
		if (dataOff + a + b > n) continue;
		scan(d + dataOff + a, b, nm, found, keep, depth + 1);
	}
}

static bool endsWith(const std::string& s, const char* e) {
	const size_t k = strlen(e);
	if (s.size() < k) return false;
	for (size_t i = 0; i < k; i++)
		if (tolower(s[s.size() - k + i]) != e[i]) return false;
	return true;
}

static void scan(const uint8_t* buf, size_t n, const std::string& name, std::vector<Found>& found,
                 std::vector<std::vector<uint8_t>>& keep, int depth) {
	if (depth > 12 || n < 0x20) return;
	if (memcmp(buf, "Yaz0", 4) == 0) {
		keep.emplace_back();
		if (yaz0(buf, n, keep.back())) scan(keep.back().data(), keep.back().size(), name, found, keep, depth + 1);
		return;
	}
	if (memcmp(buf, "RARC", 4) == 0) return rarc(buf, n, found, keep, depth);
	if (memcmp(buf, "J3D", 3) == 0) return j3d(buf, n, found, name);
	if (memcmp(buf, "JEFFjpa1", 8) == 0) return jpa(buf, n, found);
	if (memcmp(buf, "FONTbfn1", 8) == 0) return bfn(buf, n, found);
	if (endsWith(name, ".bti")) {
		const size_t before = found.size();
		btiHeader(buf, n, 0, 0, found);
		if (texprepIndirectBti(name.c_str()) || texprepGoopCpu(name.c_str()))
			for (size_t k = before; k < found.size(); k++) found[k].indirect = true;  // (the disc bytes too)
	}
}

// ---- The run ----
// A pipeline: each thread encodes while there is a texture to take, and otherwise reads and
// unpacks the next disc file (one thread at a time, at most kLive files' data in memory), so the
// disc reads and the unpacking, one file at a time, overlap the encoding instead of leaving the
// other threads waiting. The pack takes the encodes as they finish, through a 1 MB buffer.

static uint32_t msSince(std::chrono::steady_clock::time_point t0) {
	return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
}

namespace {

const uint32_t kLive = 2;
// The exceptions: textures the fast encoder visibly spoils, given the thorough one
// (the data hash names them, as the pack does). Add one when a player notices a texture.
const uint64_t kThoroughList[] = {
    0x8930340a1ebd89a6ull,  // Pianta Village (monte0.szs): the grass Mario stands on, 256x256, plain green
};
bool onThoroughList(uint64_t h) {
	for (uint64_t x : kThoroughList)
		if (x == h) return true;
	return false;
}

struct Batch {  // one disc file's textures, and the data they point into
	std::vector<uint8_t> raw;
	std::vector<std::vector<uint8_t>> keep;
	std::vector<Found> found;
	uint32_t next = 0, done = 0;
};

struct Run {
	FILE* iso;
	FILE* pack;
	std::vector<DiscFile> files;
	std::mutex lock;          // everything below but the pack's
	std::set<uint64_t> seen;  // textures handled (hash, size)
	std::set<uint64_t> rawSeen;  // indirect textures' disc bytes handled (hash, size, format)
	// The pack names a texture by its level 0's hash, as the game looks it up. Two disc textures
	// with the same level 0 and different mip levels (the file select's ocean and another
	// archive's: same image, brighter small levels) would share one entry and one of them be drawn
	// with the other's levels (#78's run: the file select's ocean drawn white): both are made, and
	// their entries that carry the disc's levels named by texprepLevelsKey instead (texprep.h).
	std::map<uint64_t, uint64_t> mipsHash;  // seen's key without the levels: the first one's levels hash
	std::set<uint64_t> ambiguous;           // level-0 hashes
	std::vector<std::pair<size_t, uint64_t>> levelEntries;  // (packLock) index entries with the disc's levels, and their levels hash
	std::vector<Batch*> live;
	uint32_t nextFile = 0;
	bool producing = false;
	const char* fail = nullptr;
	std::string current;  // the disc file last read
	TexprepStats st{};
	std::mutex packLock;  // the pack file, its index and offset
	std::vector<TexprepPackEntry> index;
	std::map<uint64_t, std::set<uint64_t>> groups;  // disc file (texprepNameHash): its textures' hashes (r.lock)
	uint32_t at = sizeof(TexprepPackHeader);
	bool writeFailed = false;
};

std::mutex s_liveLock;  // s_run while it runs (texprepLive)
Run* s_run;
std::atomic<bool> s_stop{false};

bool wanted(const std::string& p) {
	// Only what can hold models or textures (stage and object archives, BTI files).
	return endsWith(p, ".szs") || endsWith(p, ".arc") || endsWith(p, ".bmd") || endsWith(p, ".bdl") || endsWith(p, ".bti") ||
	       endsWith(p, ".bmt") || endsWith(p, ".jpa") || endsWith(p, ".bfn");
}

// A picture on kShrinkList: decoded as the game decodes it, shrunk, into the pack.
void shrinkOne(Run& r, const Found& t) {
	std::vector<uint8_t> rgba(size_t(t.w) * t.h * 4), out(size_t(t.tw) * t.th * 4);
	decodeTexture(t.data, t.fmt, t.w, t.h, nullptr, 0, rgba.data());
	texprepShrink(rgba.data(), t.w, t.h, out.data(), t.tw, t.th);
	std::lock_guard<std::mutex> g(r.packLock);
	const uint32_t bytes = uint32_t(out.size());
	if (fwrite(out.data(), 1, bytes, r.pack) != bytes) r.writeFailed = true;
	r.index.push_back(TexprepPackEntry{t.hash, uint16_t(t.tw), uint16_t(t.th), TEXPREP_PICTURE, 1, 65535, r.at, bytes});
	r.at += bytes;
	std::lock_guard<std::mutex> g2(r.lock);
	r.st.written++, r.st.bytesWritten += bytes;
}

// A texture in its final PICA form (TEXPREP_PLAIN or _2D), as textureForMap makes it for that use.
void plainOne(Run& r, const Found& t, TexconvUse use) {
	const auto t0 = std::chrono::steady_clock::now();
	TexconvResult res;
	const TexconvOptions o;
	if (!texconvMake(t.data, t.fmt, t.w, t.h, nullptr, 0, t.mips, use, o, &res)) return;
	const uint32_t msEnc = msSince(t0);
	const TexprepPlainHead hd{res.avg, res.minA, {0, 0, 0}};
	const uint32_t bytes = uint32_t(sizeof hd + res.data.size());
	{
		std::lock_guard<std::mutex> g(r.packLock);
		if (fwrite(&hd, sizeof hd, 1, r.pack) != 1 || fwrite(res.data.data(), 1, res.data.size(), r.pack) != res.data.size())
			r.writeFailed = true;
		r.index.push_back(TexprepPackEntry{t.hash, uint16_t(res.pw), uint16_t(res.ph),
		                                   uint8_t(use == TEXCONV_2D ? TEXPREP_PLAIN_2D : use == TEXCONV_2D_FLAT ? TEXPREP_PLAIN_FLAT : TEXPREP_PLAIN), uint8_t(res.levels),
		                                   uint16_t(res.tf | res.extra << 8 | (res.half ? 1 << 12 : 0)), r.at, bytes});
		if (res.levels > 1 && !res.extra && t.levelsHash) r.levelEntries.emplace_back(r.index.size() - 1, t.levelsHash);
		r.at += bytes;
	}
	std::lock_guard<std::mutex> g(r.lock);
	r.st.msEncode += msEnc;
	r.st.written++, r.st.bytesWritten += bytes;
}

// An indirect texture's level 0 as on the disc (TEXPREP_RAW).
void rawOne(Run& r, const Found& t) {
	const uint32_t bytes = texLevelBytes(t.fmt, t.w, t.h);
	std::lock_guard<std::mutex> g(r.packLock);
	if (fwrite(t.data, 1, bytes, r.pack) != bytes) r.writeFailed = true;
	r.index.push_back(TexprepPackEntry{t.hash, uint16_t(t.w), uint16_t(t.h), uint8_t(TEXPREP_RAW), 1, uint16_t(t.fmt), r.at, bytes});
	r.at += bytes;
	std::lock_guard<std::mutex> g2(r.lock);
	r.st.written++, r.st.bytesWritten += bytes;
}

void encodeOne(Run& r, const Found& t) {
	if (t.rawOnly) return rawOne(r, t);
	if (t.tw) return shrinkOne(r, t);
	if (t.bti) plainOne(r, t, TEXCONV_2D);  // (a BTI file may be drawn either way: both)
	if (t.flat) plainOne(r, t, TEXCONV_2D_FLAT);
	if (t.fmt != 14) return plainOne(r, t, TEXCONV_3D);
	static const Etc1Effort kFast = ETC1_EFFORT_FAST, kThorough = ETC1_EFFORT_THOROUGH;
	uint8_t* out = nullptr;
	uint32_t bytes = 0, w2, h2;
	bool alpha = false;
	uint64_t err = 0;
	TexprepPlainHead hd{0, 255, {0, 0, 0}};
	const auto t0 = std::chrono::steady_clock::now();
	const bool thorough = onThoroughList(t.hash);
	const bool ok = texprepEncode(t.data, t.w, t.h, &out, &bytes, &alpha, &w2, &h2, &err, thorough ? &kThorough : &kFast,
	                              &hd.avg, &hd.minA);
	const uint32_t msEnc = msSince(t0);
	if (ok) {
		std::lock_guard<std::mutex> g(r.packLock);
		const auto t1 = std::chrono::steady_clock::now();
		if (fwrite(&hd, sizeof hd, 1, r.pack) != 1 || fwrite(out, 1, bytes, r.pack) != bytes) r.writeFailed = true;
		bytes += uint32_t(sizeof hd);
		r.index.push_back(TexprepPackEntry{t.hash, uint16_t(w2), uint16_t(h2), uint8_t(alpha), uint8_t(texprepLevels(w2, h2)),
		                                   texprepQuality(err, w2, h2), r.at, bytes});
		r.at += bytes;
		const uint32_t msW = msSince(t1);
		std::lock_guard<std::mutex> g2(r.lock);
		r.st.msWrite += msW;
		r.st.written++, r.st.bytesWritten += bytes;
		r.st.thorough += thorough;
	}
	free(out);
	std::lock_guard<std::mutex> g(r.lock);
	r.st.msEncode += msEnc;
}

// The next disc file read and unpacked into a batch (the caller holds the producing turn).
void produce(Run& r, uint32_t f) {
	const DiscFile& df = r.files[f];
	Batch* b = nullptr;
	uint32_t msR = 0, msU = 0;
	const char* fail = nullptr;
	if (wanted(df.path)) {
		b = new Batch;
		b->raw.resize(df.size);
		const auto t0 = std::chrono::steady_clock::now();
		if (!readAt(r.iso, df.off, b->raw.data(), df.size)) fail = "the disc image is shorter than its file table says";
		msR = msSince(t0);
		if (!fail) {
			const auto t1 = std::chrono::steady_clock::now();
			std::vector<Found> found;
			scan(b->raw.data(), b->raw.size(), df.path, found, b->keep, 0);
			msU = msSince(t1);
			std::lock_guard<std::mutex> g(r.lock);
			std::set<uint64_t>& grp = r.groups[texprepNameHash(df.path.c_str())];
			for (const Found& t : found) grp.insert(t.hash);
			for (const Found& t : found) {
				const uint64_t k = t.hash ^ (uint64_t(t.w) << 48) ^ (uint64_t(t.h) << 36) ^ (uint64_t(t.fmt) << 30) ^
				                   (uint64_t(t.bti) << 29) ^ (uint64_t(t.mips) << 25) ^ (uint64_t(t.tw) << 12);
				uint64_t mh = 0;
				if (t.mips > 1) {
					size_t n = 0;
					for (int l = 1; l < t.mips; l++) n += texLevelBytes(t.fmt, t.w >> l, t.h >> l);
					mh = texprepHash(t.data + texLevelBytes(t.fmt, t.w, t.h), n);
				}
				auto mi = r.mipsHash.emplace(k, mh);
				if (!mi.second && mi.first->second != mh) r.ambiguous.insert(t.hash);
				if (r.seen.insert(k ^ (mh * 0xC2B2AE3D27D4EB4Full)).second) {
					b->found.push_back(t);
					b->found.back().levelsHash = mh, b->found.back().indirect = false;
				}
				// (an indirect texture's disc bytes: once per texture, whichever file made its other forms)
				if (t.indirect && r.rawSeen.insert(t.hash ^ (uint64_t(t.w) << 48) ^ (uint64_t(t.h) << 36) ^ (uint64_t(t.fmt) << 30)).second) {
					b->found.push_back(t);
					b->found.back().rawOnly = true;
				}
			}
		}
	}
	std::lock_guard<std::mutex> g(r.lock);
	r.st.msRead += msR, r.st.msUnpack += msU;
	r.st.filesDone++;
	r.current = df.path;
	if (fail && !r.fail) r.fail = fail;
	if (b && !fail && !b->found.empty()) {
		r.st.found += uint32_t(b->found.size());
		r.live.push_back(b);
	} else {
		delete b;
	}
	r.producing = false;
}

void work(void* arg) {
	Run& r = *static_cast<Run*>(arg);
	for (;;) {
		if (s_stop) return;
		Batch* b = nullptr;
		uint32_t i = 0, f = 0;
		bool prod = false;
		{
			std::lock_guard<std::mutex> g(r.lock);
			if (r.fail) return;
			for (Batch* x : r.live)
				if (x->next < x->found.size()) {
					b = x;
					i = x->next++;
					break;
				}
			if (!b) {
				if (!r.producing && r.nextFile < r.files.size() && r.live.size() < kLive) {
					r.producing = prod = true;
					f = r.nextFile++;
				} else if (!r.producing && r.nextFile >= r.files.size() && r.live.empty()) {
					return;  // all done
				}
			}
		}
		if (b) {
			encodeOne(r, b->found[i]);
			std::lock_guard<std::mutex> g(r.lock);
			if (++b->done == b->found.size()) {
				r.live.erase(std::find(r.live.begin(), r.live.end(), b));
				delete b;
			}
		} else if (prod) {
			produce(r, f);
		} else {
			std::this_thread::sleep_for(std::chrono::milliseconds(2));  // (the others' encodes or the next file)
		}
	}
}

}  // namespace

uint64_t texprepNameHash(const char* path) {
	const char* b = path;
	for (const char* p = path; *p; p++)
		if (*p == '/' || *p == '\\') b = p + 1;
	uint64_t h = 0xcbf29ce484222325ull;
	for (; *b; b++) h = (h ^ uint8_t(tolower(uint8_t(*b)))) * 0x100000001b3ull;
	return h;
}

void texprepShrink(const uint8_t* rgba, uint32_t w, uint32_t h, uint8_t* out, uint32_t tw, uint32_t th) {
	// Output texel (x, y) covers source [x*w, (x+1)*w) across in units of 1/tw of a source texel,
	// and source texel i covers [i*tw, (i+1)*tw): the overlaps are whole numbers.
	for (uint32_t y = 0; y < th; y++) {
		const uint32_t y0 = y * h, y1 = y0 + h;
		for (uint32_t x = 0; x < tw; x++) {
			const uint32_t x0 = x * w, x1 = x0 + w;
			uint64_t sa = 0, sc[3] = {0, 0, 0}, sw = 0;
			for (uint32_t j = y0 / th; j * th < y1 && j < h; j++) {
				const uint32_t wy = std::min(y1, (j + 1) * th) - std::max(y0, j * th);
				for (uint32_t i = x0 / tw; i * tw < x1 && i < w; i++) {
					const uint32_t wt = wy * (std::min(x1, (i + 1) * tw) - std::max(x0, i * tw));
					const uint8_t* p = rgba + (size_t(j) * w + i) * 4;
					sw += wt, sa += uint64_t(p[3]) * wt;
					for (int c = 0; c < 3; c++) sc[c] += uint64_t(p[c]) * p[3] * wt;
				}
			}
			uint8_t* o = out + (size_t(y) * tw + x) * 4;
			for (int c = 0; c < 3; c++) o[c] = sa ? uint8_t((sc[c] + sa / 2) / sa) : 0;
			o[3] = uint8_t((sa + sw / 2) / sw);
		}
	}
}

uint16_t texprepQuality(uint64_t err, uint32_t pw, uint32_t ph) {
	if (!err) return 65535;
	const double db = 10.0 * log10(65025.0 * 3.0 * pw * ph / double(err));
	return db <= 0 ? 0 : db >= 655.0 ? 65535 : uint16_t(db * 100.0 + 0.5);
}

bool texprepEntryLess(const TexprepPackEntry& a, const TexprepPackEntry& b) {
	if (a.hash != b.hash) return a.hash < b.hash;
	if (a.pw != b.pw) return a.pw < b.pw;
	if (a.ph != b.ph) return a.ph < b.ph;
	return a.alpha < b.alpha;
}

void texprepLive(TexprepStats* s, char* file, size_t n) {
	std::lock_guard<std::mutex> g(s_liveLock);
	if (!s_run) return;
	std::lock_guard<std::mutex> g2(s_run->lock);
	*s = s_run->st;
	if (file && n) snprintf(file, n, "%s", s_run->current.c_str());
}

void texprepStop() { s_stop = true; }

const char* texprepRun(const char* iso, const char* dir, int threads, TexprepParallel parallel, TexprepStats* stats) {
	Run r;
	s_stop = false;
	r.iso = fopen(iso, "rb");
	if (!r.iso) return "the disc image could not be opened";
	if (!discFiles(r.iso, r.files)) {
		fclose(r.iso);
		return "the disc image's file table could not be read";
	}
	mkdir(dir, 0777);
	std::string path = std::string(dir) + "/" TEXPREP_PACK_NAME, tmp = path + ".tmp";
	r.pack = fopen(tmp.c_str(), "wb");
	if (!r.pack) {
		fclose(r.iso);
		return "the pack could not be made on the output folder";
	}
	setvbuf(r.pack, nullptr, _IOFBF, 1u << 20);  // (the SD card: few large writes, not one per texture)
	TexprepPackHeader hd{{'E', 'T', 'C', 'P'}, TEXPREP_PACK_VERSION, 0, 0};
	fwrite(&hd, sizeof hd, 1, r.pack);  // (filled in at the end)
	r.st.files = uint32_t(r.files.size());
	{
		std::lock_guard<std::mutex> g(s_liveLock);
		s_run = &r;
	}
	parallel(work, &r, threads < 1 ? 1 : threads);
	{
		std::lock_guard<std::mutex> g(s_liveLock);
		s_run = nullptr;
	}
	for (Batch* b : r.live) delete b;  // (left by a stop or a failure)
	fclose(r.iso);
	const char* fail = r.fail;
	const bool stopped = s_stop;
	if (!fail && !stopped) {
		// (the ambiguous textures' entries with the disc's mip levels: named by their levels too, and
		// those keys in the groups their level 0 is in, for the read-ahead)
		std::map<uint64_t, std::set<uint64_t>> levelKeys;  // level-0 hash: its entries' new keys
		for (const auto& le : r.levelEntries) {
			TexprepPackEntry& e = r.index[le.first];
			if (!r.ambiguous.count(e.hash)) continue;
			const uint64_t k = texprepLevelsKey(e.hash, le.second);
			levelKeys[e.hash].insert(k);
			e.hash = k;
		}
		for (auto& g : r.groups) {
			std::vector<uint64_t> add;
			for (uint64_t h : g.second)
				if (levelKeys.count(h)) add.insert(add.end(), levelKeys[h].begin(), levelKeys[h].end());
			g.second.insert(add.begin(), add.end());
		}
		r.st.ambiguous = uint32_t(r.ambiguous.size());
		std::sort(r.index.begin(), r.index.end(), texprepEntryLess);
		hd.count = uint32_t(r.index.size());
		hd.indexOffset = r.at;
		std::vector<TexprepPackGroup> groups;
		std::vector<uint64_t> hashes;
		for (const auto& g : r.groups) {
			if (g.second.empty()) continue;
			groups.push_back(TexprepPackGroup{g.first, uint32_t(hashes.size()), uint32_t(g.second.size())});
			hashes.insert(hashes.end(), g.second.begin(), g.second.end());
		}
		const uint32_t ng = uint32_t(groups.size());
		const std::vector<uint64_t> amb(r.ambiguous.begin(), r.ambiguous.end());
		const uint32_t na = uint32_t(amb.size());
		if (fwrite(r.index.data(), sizeof(TexprepPackEntry), r.index.size(), r.pack) != r.index.size() ||
		    fwrite(&ng, sizeof ng, 1, r.pack) != 1 || fwrite(groups.data(), sizeof(TexprepPackGroup), ng, r.pack) != ng ||
		    fwrite(hashes.data(), sizeof(uint64_t), hashes.size(), r.pack) != hashes.size() ||
		    fwrite(&na, sizeof na, 1, r.pack) != 1 || fwrite(amb.data(), sizeof(uint64_t), na, r.pack) != na || fseek(r.pack, 0, SEEK_SET) != 0 ||
		    fwrite(&hd, sizeof hd, 1, r.pack) != 1)
			r.writeFailed = true;
	}
	if (fclose(r.pack) != 0) r.writeFailed = true;
	if (!fail && r.writeFailed) fail = "the pack could not be written (is the card or disk full?)";
	// (FAT's rename does not replace a file: the old pack goes first, after the new one is whole.)
	if (!fail && !stopped) remove(path.c_str());
	if (fail || stopped || rename(tmp.c_str(), path.c_str()) != 0) {
		remove(tmp.c_str());
		if (!fail && !stopped) fail = "the pack could not be put in place";
	}
	if (stats) *stats = r.st;
	return fail ? fail : stopped ? "stopped" : nullptr;
}

// ---- The map's markers ----
// Where each comes from: a disc file, a path inside its archive, and for a model's texture its name.
// Tint: 0 none; else the colour the grey picture's brightest grey becomes (the coins), or with
// kRecolour the colour its dark parts become, its light parts kept (the egg's spots).
namespace {
constexpr uint32_t kRecolour = 1u << 31;
// The coins' picture is see-through in its middle (the game fills it with its own colour): here it lies
// on a darker shade of the tint, filled to its circle.
constexpr uint32_t kFillCircle = 1u << 30;
struct MarkSource {
	const char* disc;
	const char* inner;
	const char* tex;
	uint32_t tint;  // 0xRRGGBB, with kRecolour or kFillCircle
	uint32_t side;  // the square it fits, pixels (the coins smaller: there are many)
};
const MarkSource kMarkSources[TEXPREP_MARK_COUNT] = {
    {"/data/game_6.szs", "timg/shine_get_icon.bti", nullptr, 0, TEXPREP_MARK_SIDE},
    {"/data/guide.szs", "timg/guide_blue_coin.bti", nullptr, kFillCircle | 0xFFD028, 12},
    {"/data/guide.szs", "timg/guide_blue_coin.bti", nullptr, kFillCircle | 0x3C78FF, 12},
    {"/data/guide.szs", "timg/guide_blue_coin.bti", nullptr, kFillCircle | 0xF02828, 12},
    {"/data/game_6.szs", "timg/water_nozzle_02.bti", nullptr, 0, TEXPREP_MARK_SIDE},
    {"/data/game_6.szs", "timg/water_nozzle_03.bti", nullptr, 0, TEXPREP_MARK_SIDE},
    {"/data/game_6.szs", "timg/water_nozzle_04.bti", nullptr, 0, TEXPREP_MARK_SIDE},
    {"/data/scene/dolpic0.szs", "mapobj/eggyoshi_fukidashi.bmd", "H_eggFukidashi_banana", 0, TEXPREP_MARK_SIDE},
    {"/data/scene/dolpic0.szs", "mapobj/eggyoshi_fukidashi.bmd", "H_eggFukidashi_durian", 0, TEXPREP_MARK_SIDE},
    {"/data/scene/dolpic0.szs", "mapobj/eggyoshi_fukidashi.bmd", "H_eggFukidashi_papaya", 0, TEXPREP_MARK_SIDE},
    {"/data/scene/dolpic0.szs", "mapobj/eggyoshi_fukidashi.bmd", "H_eggFukidashi_pine", 0, TEXPREP_MARK_SIDE},
    {"/data/scene/dolpic0.szs", "mapobj/eggyoshi_fukidashi.bmd", "H_eggFukidashi_yashi", 0, TEXPREP_MARK_SIDE},
    {"/data/scene/pinnaBeach2.szs", "egggen/bad_gene_egg_model1.bmd", "Q_gene_egg_mip_s3tc", kRecolour | 0x3CBE46, TEXPREP_MARK_SIDE},
};

// The file at path (folders split by '/') in a RARC, from its root folder: its bytes, or null.
const uint8_t* rarcFile(const uint8_t* d, size_t n, const char* path, size_t* size) {
	if (n < 0x40 || memcmp(d, "RARC", 4) != 0) return nullptr;
	const size_t info = 0x20, nodeOff = be32(d + info + 4) + info, entOff = be32(d + info + 0x0C) + info,
	             strOff = be32(d + info + 0x14) + info, dataOff = size_t(be32(d + 0x0C)) + 0x20;
	uint32_t node = 0;
	for (;;) {
		const char* slash = strchr(path, '/');
		const size_t len = slash ? size_t(slash - path) : strlen(path);
		const size_t q = nodeOff + size_t(node) * 0x10;
		if (q + 0x10 > n) return nullptr;
		const uint16_t cnt = be16(d + q + 0x0A);
		const uint32_t first = be32(d + q + 0x0C);
		bool found = false;
		for (uint32_t e = first; e < first + cnt && !found; e++) {
			const size_t r = entOff + size_t(e) * 0x14;
			if (r + 0x10 > n) return nullptr;
			const uint16_t flags = be16(d + r + 4), noff = be16(d + r + 6);
			const uint32_t a = be32(d + r + 8), b = be32(d + r + 12);
			if (strOff + noff + len >= n) continue;
			const char* nm = reinterpret_cast<const char*>(d + strOff + noff);
			if (strncmp(nm, path, len) != 0 || nm[len] != 0) continue;
			const bool dir = (flags >> 8) & 0x02;
			if (slash && dir) {
				node = a, path = slash + 1, found = true;
			} else if (!slash && !dir && dataOff + a + b <= n) {
				*size = b;
				return d + dataOff + a;
			}
		}
		if (!found) return nullptr;
	}
}

// A BTI header at hdr (its image and palette counted from base) decoded: false if not a format here.
bool markDecode(const uint8_t* buf, size_t n, size_t hdr, size_t base, std::vector<uint8_t>& rgba, uint32_t* w, uint32_t* h) {
	if (hdr + 0x20 > n) return false;
	const uint8_t* p = buf + hdr;
	const uint32_t fmt = p[0], img = be32(p + 0x1C);
	*w = be16(p + 2), *h = be16(p + 4);
	if (!*w || !*h || *w > 1024 || *h > 1024 || fmt > 14 || fmt == 7 || (fmt >= 11 && fmt <= 13)) return false;
	if (base + img + texLevelBytes(fmt, *w, *h) > n) return false;
	const uint8_t* tlut = nullptr;
	if (fmt >= 8 && fmt <= 10) {
		const uint32_t pal = be32(p + 0x0C);
		if (!pal || base + pal + be16(p + 0x0A) * 2u > n) return false;
		tlut = buf + base + pal;
	}
	rgba.assign(size_t(*w) * *h * 4, 0);
	decodeTexture(buf + base + img, fmt, *w, *h, tlut, p[9], rgba.data());
	return true;
}

// A model's texture by name (its TEX1 section's name table).
bool markModelTex(const uint8_t* buf, size_t n, const char* name, std::vector<uint8_t>& rgba, uint32_t* w, uint32_t* h) {
	if (n < 0x20 || memcmp(buf, "J3D", 3) != 0) return false;
	const uint32_t sections = be32(buf + 0x0C);
	size_t at = 0x20;
	for (uint32_t s = 0; s < sections && at + 8 <= n; s++) {
		const uint32_t size = be32(buf + at + 4);
		if (memcmp(buf + at, "TEX1", 4) == 0 && at + 0x14 <= n) {
			const uint32_t count = be16(buf + at + 8), hdrs = be32(buf + at + 0x0C), names = be32(buf + at + 0x10);
			const size_t st = at + names;
			for (uint32_t i = 0; names && i < count && st + 8 + 4 * i <= n; i++) {
				const size_t so = st + be16(buf + st + 4 + 4 * i + 2);
				if (so >= n || strncmp(reinterpret_cast<const char*>(buf + so), name, n - so) != 0) continue;
				const size_t hh = at + hdrs + size_t(i) * 0x20;
				return markDecode(buf, n, hh, hh, rgba, w, h);
			}
		}
		if (size < 8) break;
		at += size;
	}
	return false;
}

// src (w x h) into dst's tw x th at (dx, dy) of a sheet sw wide: each texel the average of the source
// area it covers, weighted by alpha (no dark fringes round see-through edges).
void markShrink(const uint8_t* src, uint32_t w, uint32_t h, uint8_t* dst, uint32_t sw, uint32_t dx, uint32_t dy, uint32_t tw, uint32_t th) {
	for (uint32_t y = 0; y < th; y++)
		for (uint32_t x = 0; x < tw; x++) {
			const float x0 = float(x) * w / tw, x1 = float(x + 1) * w / tw, y0 = float(y) * h / th, y1 = float(y + 1) * h / th;
			float c[3] = {0, 0, 0}, a = 0, area = 0;
			for (uint32_t sy = uint32_t(y0); sy < h && float(sy) < y1; sy++)
				for (uint32_t sx = uint32_t(x0); sx < w && float(sx) < x1; sx++) {
					const float cover = (std::min(x1, float(sx + 1)) - std::max(x0, float(sx))) * (std::min(y1, float(sy + 1)) - std::max(y0, float(sy)));
					const uint8_t* q = src + (size_t(sy) * w + sx) * 4;
					const float qa = q[3] * cover;
					for (int k = 0; k < 3; k++) c[k] += q[k] * qa;
					a += qa, area += cover;
				}
			uint8_t* o = dst + (size_t(dy + y) * sw + dx + x) * 4;
			for (int k = 0; k < 3; k++) o[k] = uint8_t(a > 0 ? c[k] / a + 0.5f : 0);
			o[3] = uint8_t(area > 0 ? a / area + 0.5f : 0);
		}
}

bool sameName(const char* a, const char* b) {  // (case aside: discs differ)
	for (; *a && *b; a++, b++)
		if (tolower(uint8_t(*a)) != tolower(uint8_t(*b))) return false;
	return *a == *b;
}

void markTint(std::vector<uint8_t>& rgba, uint32_t tint) {
	const float tc[3] = {float(tint >> 16 & 255), float(tint >> 8 & 255), float(tint & 255)};
	if (tint & kRecolour) {
		for (size_t i = 0; i < rgba.size(); i += 4) {
			const float l = (rgba[i] + rgba[i + 1] + rgba[i + 2]) / (3.f * 255.f);
			for (int k = 0; k < 3; k++) rgba[i + k] = uint8_t(tc[k] + (rgba[i + k] - tc[k]) * l + 0.5f);
		}
		return;
	}
	const bool fill = tint & kFillCircle;
	uint8_t most = 1;
	for (size_t i = 0; i < rgba.size(); i += 4)
		if (rgba[i + 3]) most = std::max<uint8_t>(most, std::max(rgba[i], std::max(rgba[i + 1], rgba[i + 2])));
	for (size_t i = 0; i < rgba.size(); i += 4)
		for (int k = 0; k < 3; k++) rgba[i + k] = uint8_t(std::min(255.f, rgba[i + k] * tc[k] / most + 0.5f));
	if (!fill) return;
	// over the tint at 60%, inside the circle the picture's opaque texels reach (its edge kept as drawn)
	const uint32_t side = uint32_t(sqrtf(float(rgba.size() / 4)) + 0.5f);
	float reach = 0;
	for (uint32_t y = 0; y < side; y++)
		for (uint32_t x = 0; x < side; x++)
			if (rgba[(size_t(y) * side + x) * 4 + 3] > 200)
				reach = std::max(reach, hypotf(x + 0.5f - side / 2.f, y + 0.5f - side / 2.f));
	for (uint32_t y = 0; y < side; y++)
		for (uint32_t x = 0; x < side; x++) {
			uint8_t* q = &rgba[(size_t(y) * side + x) * 4];
			if (hypotf(x + 0.5f - side / 2.f, y + 0.5f - side / 2.f) > reach - 0.5f) continue;
			const float a = q[3] / 255.f;
			for (int k = 0; k < 3; k++) q[k] = uint8_t(q[k] * a + tc[k] * 0.6f * (1 - a) + 0.5f);
			q[3] = 255;
		}
}
}  // namespace

const char* texprepMarkers(const char* iso, const char* dir) {
	FILE* f = fopen(iso, "rb");
	if (!f) return "the disc image could not be opened";
	std::vector<DiscFile> files;
	if (!discFiles(f, files)) {
		fclose(f);
		return "the disc image's file table could not be read";
	}
	TexprepMarkHeader hd{};
	memcpy(hd.magic, "MRKS", 4);
	hd.version = TEXPREP_MARK_VERSION, hd.count = TEXPREP_MARK_COUNT;
	std::vector<uint8_t> sheet(size_t(TEXPREP_MARK_SHEET_W) * TEXPREP_MARK_SHEET_H * 4, 0);
	const char* lastDisc = nullptr;
	std::vector<uint8_t> arc;
	for (int m = 0; m < TEXPREP_MARK_COUNT; m++) {
		const MarkSource& s = kMarkSources[m];
		if (!lastDisc || strcmp(lastDisc, s.disc) != 0) {  // (the table keeps each disc file's markers together)
			lastDisc = s.disc;
			arc.clear();
			for (const DiscFile& df : files) {
				if (!sameName(df.path.c_str(), s.disc)) continue;
				std::vector<uint8_t> raw(df.size);
				if (readAt(f, df.off, raw.data(), df.size) && !(memcmp(raw.data(), "Yaz0", 4) == 0 ? yaz0(raw.data(), raw.size(), arc) : (arc = raw, true)))
					arc.clear();
				break;
			}
		}
		size_t size = 0;
		const uint8_t* file = arc.empty() ? nullptr : rarcFile(arc.data(), arc.size(), s.inner, &size);
		std::vector<uint8_t> rgba;
		uint32_t w = 0, h = 0;
		if (!file || !(s.tex ? markModelTex(file, size, s.tex, rgba, &w, &h) : markDecode(file, size, 0, 0, rgba, &w, &h))) continue;
		if (s.tint) markTint(rgba, s.tint);
		const uint32_t side = s.side, tw = w >= h ? side : std::max<uint32_t>(1u, (w * side + h / 2) / h),
		               th = h >= w ? side : std::max<uint32_t>(1u, (h * side + w / 2) / w);
		const uint32_t cell = TEXPREP_MARK_SIDE, per = TEXPREP_MARK_SHEET_W / cell, cx = (m % per) * cell, cy = (m / per) * cell;
		const uint32_t dx = cx + (cell - tw) / 2, dy = cy + (cell - th) / 2;
		markShrink(rgba.data(), w, h, sheet.data(), TEXPREP_MARK_SHEET_W, dx, dy, tw, th);
		hd.rect[m][0] = uint8_t(dx), hd.rect[m][1] = uint8_t(dy), hd.rect[m][2] = uint8_t(tw), hd.rect[m][3] = uint8_t(th);
	}
	fclose(f);
	mkdir(dir, 0777);
	const std::string path = std::string(dir) + "/" TEXPREP_MARK_NAME, tmp = path + ".tmp";
	FILE* o = fopen(tmp.c_str(), "wb");
	if (!o) return "the markers could not be made on the output folder";
	bool ok = fwrite(&hd, sizeof hd, 1, o) == 1 && fwrite(sheet.data(), 1, sheet.size(), o) == sheet.size();
	ok = fclose(o) == 0 && ok;
	remove(path.c_str());  // (FAT's rename does not replace a file)
	if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
		remove(tmp.c_str());
		return "the markers could not be written";
	}
	return nullptr;
}

// ---- The map's water: the pattern it lays over the water ----
namespace {
struct WaterSource {
	const char* disc;
	const char* inner;
	const char* tex;
};
// Two sources, a soft sea warp and a fine puddle noise; the patterns are made from them (below).
constexpr int kWaterSourceCount = 2;
const WaterSource kWaterSources[kWaterSourceCount] = {
    {"/data/scene/option.szs", "map/map/seaindirect.bmd", "B_indYURAYURA_s"},
    {"/data/scene/monte3.szs", "map/mirror/puddle_ind00.bmd", "H_mizutamari_noise_i4"},
};

// Spread a pattern over 0..255 (the sea warp spans only about 40..91), then shape it by gamma.
void waterStretch(std::vector<uint8_t>& a, float gamma) {
	const uint8_t lo = *std::min_element(a.begin(), a.end()), hi = *std::max_element(a.begin(), a.end());
	const float span = hi > lo ? float(hi - lo) : 1.f;
	for (uint8_t& v : a) v = uint8_t(255.f * powf(float(v - lo) / span, gamma) + .5f);
}
// A box average of radius r, wrapping: calms the puddle noise's grain.
std::vector<uint8_t> waterBlur(const std::vector<uint8_t>& a, int r) {
	constexpr int S = TEXPREP_WATER_SIDE;
	std::vector<uint8_t> o(a.size());
	for (int y = 0; y < S; y++)
		for (int x = 0; x < S; x++) {
			uint32_t sum = 0, n = 0;
			for (int j = -r; j <= r; j++)
				for (int i = -r; i <= r; i++, n++) sum += a[size_t((y + j + S) % S) * S + (x + i + S) % S];
			o[size_t(y) * S + x] = uint8_t(sum / n);
		}
	return o;
}
}  // namespace

const char* texprepWater(const char* iso, const char* dir) {
	FILE* f = fopen(iso, "rb");
	if (!f) return "the disc image could not be opened";
	std::vector<DiscFile> files;
	if (!discFiles(f, files)) {
		fclose(f);
		return "the disc image's file table could not be read";
	}
	TexprepWaterHeader hd{};
	memcpy(hd.magic, "WTRS", 4);
	hd.version = TEXPREP_WATER_VERSION, hd.count = TEXPREP_WATER_COUNT;
	constexpr uint32_t S = TEXPREP_WATER_SIDE;
	std::vector<uint8_t> src[kWaterSourceCount];
	for (int m = 0; m < kWaterSourceCount; m++) {
		const WaterSource& s = kWaterSources[m];
		std::vector<uint8_t> arc;
		for (const DiscFile& df : files) {
			if (!sameName(df.path.c_str(), s.disc)) continue;
			std::vector<uint8_t> raw(df.size);
			if (readAt(f, df.off, raw.data(), df.size) && !(memcmp(raw.data(), "Yaz0", 4) == 0 ? yaz0(raw.data(), raw.size(), arc) : (arc = raw, true)))
				arc.clear();
			break;
		}
		size_t size = 0;
		const uint8_t* file = arc.empty() ? nullptr : rarcFile(arc.data(), arc.size(), s.inner, &size);
		std::vector<uint8_t> rgba;
		uint32_t w = 0, h = 0;
		if (!file || !markModelTex(file, size, s.tex, rgba, &w, &h) || !w || !h) continue;
		// S x S, tiled (a smaller one repeated, a larger one averaged): white, its brightness (and alpha) as the
		// pattern's strength
		src[m].assign(size_t(S) * S, 0);
		uint8_t* o = src[m].data();
		const uint32_t fx = w > S ? w / S : 1, fy = h > S ? h / S : 1;
		for (uint32_t y = 0; y < S; y++)
			for (uint32_t x = 0; x < S; x++) {
				uint32_t sum = 0;
				for (uint32_t j = 0; j < fy; j++)
					for (uint32_t i = 0; i < fx; i++) {
						const uint32_t sx = (w > S ? x * fx + i : x % w), sy = (h > S ? y * fy + j : y % h);
						const uint8_t* c = &rgba[(size_t(sy) * w + sx) * 4];
						sum += std::max(c[0], std::max(c[1], c[2])) * uint32_t(c[3]) / 255u;
					}
				o[size_t(y) * S + x] = uint8_t(sum / (fx * fy));
			}
	}
	fclose(f);
	if (src[0].empty() || src[1].empty()) return "the water textures were not found on the disc image";
	// The pattern: the warp stretched (its broad patches, made visible), 2/3, with the noise smoothed (a
	// fine shimmer inside them, without its grain), 1/3
	std::vector<uint8_t> warp = src[0], noise = waterBlur(src[1], 2), pat[TEXPREP_WATER_COUNT];
	waterStretch(warp, 1.3f), waterStretch(noise, 1.4f);
	pat[0].resize(size_t(S) * S);
	for (size_t i = 0; i < pat[0].size(); i++) pat[0][i] = uint8_t((warp[i] * 2u + noise[i]) / 3u);
	// and the shimmer: short bright glints scattered over it (the sparkle on the game's water), each its
	// own place, length, tilt and brightness, from a fixed seed (the same file each time); a bright pixel
	// with a soft one above and below, fading at its ends; wrapping, so it tiles
	uint32_t seed = 0x5EA5u;
	auto rnd = [&seed](int n) { seed = seed * 1103515245u + 12345u; return int((seed >> 16) % uint32_t(n)); };
	for (int g = 0; g < 11; g++) {
		const int gx = rnd(S), gy = rnd(S), len = 3 + rnd(8), peak = 230 + rnd(26);
		const float tilt = float(rnd(5) - 2) * 0.12f;
		for (int t = 0; t < len; t++) {
			const float edge = std::min(t + 1, len - t) / 2.f;  // (dimmer at the ends)
			const int bright = int(float(peak) * std::min(1.f, 0.65f + 0.3f * edge));
			const int x = (gx + t) % S, yc = gy + int(floorf(tilt * float(t) + .5f));
			for (int dy = -1; dy <= 1; dy++) {
				uint8_t& v = pat[0][size_t((yc + dy + S) % S) * S + x];
				v = std::max<uint8_t>(v, uint8_t(dy ? bright * 3 / 4 : bright));
			}
		}
	}
	std::vector<uint8_t> out(size_t(S) * S * 4 * TEXPREP_WATER_COUNT, 255);
	for (int m = 0; m < TEXPREP_WATER_COUNT; m++)
		for (size_t i = 0; i < size_t(S) * S; i++) out[(size_t(m) * S * S + i) * 4 + 3] = pat[m][i];
	mkdir(dir, 0777);
	const std::string path = std::string(dir) + "/" TEXPREP_WATER_NAME, tmp = path + ".tmp";
	FILE* o = fopen(tmp.c_str(), "wb");
	if (!o) return "the water patterns could not be made on the output folder";
	bool ok = fwrite(&hd, sizeof hd, 1, o) == 1 && fwrite(out.data(), 1, out.size(), o) == out.size();
	ok = fclose(o) == 0 && ok;
	remove(path.c_str());  // (FAT's rename does not replace a file)
	if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
		remove(tmp.c_str());
		return "the water patterns could not be written";
	}
	return nullptr;
}
