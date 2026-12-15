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
                   uint32_t* phOut, uint64_t* err, const Etc1Effort* effort) {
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
static void j3d(const uint8_t* buf, size_t n, std::vector<Found>& found) {
	if (n < 0x20 || memcmp(buf, "J3D", 3) != 0) return;
	const uint32_t sections = be32(buf + 0x0C);
	size_t at = 0x20;
	for (uint32_t s = 0; s < sections && at + 8 <= n; s++) {
		const uint32_t size = be32(buf + at + 4);
		if (memcmp(buf + at, "TEX1", 4) == 0 && at + 0x14 <= n) {
			const uint32_t count = be16(buf + at + 8), hdrs = be32(buf + at + 0x0C);
			for (uint32_t i = 0; i < count; i++) {
				const size_t h = at + hdrs + size_t(i) * 0x20;
				btiHeader(buf, n, h, h, found);  // (a TEX1 entry's image offset counts from the entry)
			}
		}
		if (size < 8) break;
		at += size;
	}
}

// A particle file (JPA, "JEFFjpa1"): each TEX1 block holds a name (0x14 bytes) and then one BTI
// header, its image offset counting from that header. Particles are drawn on 3D quads.
static void jpa(const uint8_t* buf, size_t n, std::vector<Found>& found) {
	for (size_t at = 0x20; at + 0x40 <= n; at += 4) {  // (blocks are 4-aligned)
		if (memcmp(buf + at, "TEX1", 4) != 0) continue;
		const size_t size = be32(buf + at + 4);
		if (size >= 0x40 && at + size <= n) btiHeader(buf, at + size, at + 0x20, at + 0x20, found);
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
	if (memcmp(buf, "J3D", 3) == 0) return j3d(buf, n, found);
	if (memcmp(buf, "JEFFjpa1", 8) == 0) return jpa(buf, n, found);
	if (endsWith(name, ".bti")) btiHeader(buf, n, 0, 0, found);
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
	// The pack names a texture by its level 0's hash, as the game looks it up. Two disc textures
	// with the same level 0 and different mip levels (the file select's ocean and another
	// archive's: same image, brighter small levels) would share one entry and one of them be drawn
	// with the other's levels: their entries that carry the disc's levels are left out (ambiguous),
	// and the game makes those textures itself (#78's run: the file select's ocean drawn white).
	std::map<uint64_t, uint64_t> mipsHash;  // seen's key: the hash of levels 1 and on
	std::set<uint64_t> ambiguous;           // level-0 hashes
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
	       endsWith(p, ".bmt") || endsWith(p, ".jpa");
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
	if (!texconvMake(t.data, t.fmt, t.w, t.h, nullptr, 0, t.mips, use, o, &res)) return;  // (I8 the game uploads as it is)
	const uint32_t msEnc = msSince(t0);
	const TexprepPlainHead hd{res.avg, res.minA, {0, 0, 0}};
	const uint32_t bytes = uint32_t(sizeof hd + res.data.size());
	{
		std::lock_guard<std::mutex> g(r.packLock);
		if (fwrite(&hd, sizeof hd, 1, r.pack) != 1 || fwrite(res.data.data(), 1, res.data.size(), r.pack) != res.data.size())
			r.writeFailed = true;
		r.index.push_back(TexprepPackEntry{t.hash, uint16_t(res.pw), uint16_t(res.ph),
		                                   uint8_t(use == TEXCONV_2D ? TEXPREP_PLAIN_2D : TEXPREP_PLAIN), uint8_t(res.levels),
		                                   uint16_t(res.tf | res.extra << 8 | (res.half ? 1 << 12 : 0)), r.at, bytes});
		r.at += bytes;
	}
	std::lock_guard<std::mutex> g(r.lock);
	r.st.msEncode += msEnc;
	r.st.written++, r.st.bytesWritten += bytes;
}

void encodeOne(Run& r, const Found& t) {
	if (t.tw) return shrinkOne(r, t);
	if (t.bti) plainOne(r, t, TEXCONV_2D);  // (a BTI file may be drawn either way: both)
	if (t.fmt != 14) return plainOne(r, t, TEXCONV_3D);
	static const Etc1Effort kFast = ETC1_EFFORT_FAST, kThorough = ETC1_EFFORT_THOROUGH;
	uint8_t* out = nullptr;
	uint32_t bytes = 0, w2, h2;
	bool alpha = false;
	uint64_t err = 0;
	const auto t0 = std::chrono::steady_clock::now();
	const bool thorough = onThoroughList(t.hash);
	const bool ok = texprepEncode(t.data, t.w, t.h, &out, &bytes, &alpha, &w2, &h2, &err, thorough ? &kThorough : &kFast);
	const uint32_t msEnc = msSince(t0);
	if (ok) {
		std::lock_guard<std::mutex> g(r.packLock);
		const auto t1 = std::chrono::steady_clock::now();
		if (fwrite(out, 1, bytes, r.pack) != bytes) r.writeFailed = true;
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
				if (r.seen.insert(k).second) {
					b->found.push_back(t);
					r.mipsHash[k] = mh;
				} else if (r.mipsHash[k] != mh) {
					r.ambiguous.insert(t.hash);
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
		// (the ambiguous textures' entries with the disc's mip levels: a plain kind, more than one
		// level and none of them made here)
		r.index.erase(std::remove_if(r.index.begin(), r.index.end(),
		                             [&](const TexprepPackEntry& e) {
			                             return (e.alpha == TEXPREP_PLAIN || e.alpha == TEXPREP_PLAIN_2D) && e.levels > 1 &&
			                                    ((e.quality >> 8) & 15) == 0 && r.ambiguous.count(e.hash);
		                             }),
		              r.index.end());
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
		if (fwrite(r.index.data(), sizeof(TexprepPackEntry), r.index.size(), r.pack) != r.index.size() ||
		    fwrite(&ng, sizeof ng, 1, r.pack) != 1 || fwrite(groups.data(), sizeof(TexprepPackGroup), ng, r.pack) != ng ||
		    fwrite(hashes.data(), sizeof(uint64_t), hashes.size(), r.pack) != hashes.size() || fseek(r.pack, 0, SEEK_SET) != 0 ||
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
