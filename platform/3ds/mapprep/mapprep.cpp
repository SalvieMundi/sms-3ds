// mapprep (#89): the bottom screen's maps, each stage's map model and objects drawn from straight above
// from the player's own disc image, into the pack the game reads them from (mapprep.h). The console's
// first run and the PC tool (tools/mapprep: one map as a PNG, the debugging switches MAPPREP_*) share it.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#ifdef _WIN32
#include <direct.h>
#define mkdir(dir, mode) _mkdir(dir)
#endif
#include <math.h>
#ifndef M_PI  // (not in the C standard: MinGW leaves it out)
#define M_PI 3.14159265358979323846
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <set>
#include <unordered_map>
#include <functional>
#ifndef __APPLE__
#include <malloc.h>  // (mallinfo, for MAPPREP_HEAPLOG/BIGLOG; macOS has neither)
#endif

#include "mapprep.h"
#ifdef __3DS__
#include <unistd.h>
extern "C" {
extern char* fake_heap_end;  // (libctru's: where the heap stops)
uint32_t linearSpaceFree(void);
uint32_t vramSpaceFree(void);
}
#endif
#include "../pica/etc1_enc.h"
#include <map>
#include <string>
#include <vector>

namespace gx {
void decodeTexture(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, const uint8_t* tlut, uint32_t tlutFmt,
                   uint8_t* out);
}

static inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
static inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
static inline float bef(const uint8_t* p) {
	const uint32_t u = be32(p);
	float f;
	memcpy(&f, &u, 4);
	return f;
}

// The per-pixel buffers (a map's colour, heights, materials and the like, tens of MB for a big stage) come
// from mapprepSetBigMemory's pool when it has room (the console: its linear heap, which the first run
// leaves unused), else from the heap.
static void* (*s_bigAlloc)(size_t) = nullptr;
static void (*s_bigFree)(void*) = nullptr;
static bool (*s_bigOwns)(void*) = nullptr;
void mapprepSetBigMemory(void* (*alloc)(size_t), void (*release)(void*), bool (*owns)(void*)) {
	s_bigAlloc = alloc, s_bigFree = release, s_bigOwns = owns;
}
// The map area (mapprepRun with mapprepSetMemory, or MAPPREP_ARENA on PC): memory set aside once, before
// the first map, that only the maps' buffers use. Every map gives all of it back, so each starts in one
// piece; the heap and its small allocations never sit between two maps' buffers. (A map's buffers from the
// heap left it in pieces: after about 60 maps none was large enough for the next, with half of it free.)
// Best fit over a list of free spans kept in address order; a block's size sits just before it.
struct MapArena {
	struct Span { uintptr_t at; size_t n; };
	static const int kMax = 8192;
	Span free_[kMax];
	int nFree = 0;
	struct Region { uintptr_t at; size_t n; } regions[4];
	int nRegions = 0;
	size_t inUse = 0, peak = 0;
	std::mutex m;
	static const size_t kHead = 16;
	void add(void* base, size_t n) {
		std::lock_guard<std::mutex> g(m);
		uintptr_t a = (uintptr_t(base) + 15) & ~uintptr_t(15);
		n = (n - (a - uintptr_t(base))) & ~size_t(15);
		if (nRegions == 4 || n < 4096) return;
		regions[nRegions++] = {a, n};
		insert(a, n);
	}
	void insert(uintptr_t a, size_t n) {  // (lock held) back into the list, joined to its neighbours
		int i = 0;
		while (i < nFree && free_[i].at < a) i++;
		const bool joinPrev = i > 0 && free_[i - 1].at + free_[i - 1].n == a;
		const bool joinNext = i < nFree && a + n == free_[i].at;
		if (joinPrev && joinNext) {
			free_[i - 1].n += n + free_[i].n;
			memmove(&free_[i], &free_[i + 1], sizeof(Span) * size_t(nFree - i - 1)), nFree--;
		} else if (joinPrev) free_[i - 1].n += n;
		else if (joinNext) free_[i].at = a, free_[i].n += n;
		else if (nFree < kMax) {
			memmove(&free_[i + 1], &free_[i], sizeof(Span) * size_t(nFree - i)), nFree++;
			free_[i] = {a, n};
		}  // (else lost until the run ends: never seen, the list holds thousands)
	}
	void* alloc(size_t want) {
		const size_t need = ((want + 15) & ~size_t(15)) + kHead;
		std::lock_guard<std::mutex> g(m);
		int best = -1;
		for (int i = 0; i < nFree; i++)
			if (free_[i].n >= need && (best < 0 || free_[i].n < free_[best].n)) best = i;
		if (best < 0) return nullptr;
		Span& sp = free_[best];
		const uintptr_t a = sp.at;
		if (sp.n - need < 64) {  // (a sliver left: taken with it)
			const size_t all = sp.n;
			memmove(&free_[best], &free_[best + 1], sizeof(Span) * size_t(nFree - best - 1)), nFree--;
			*(size_t*)a = all;
		} else sp.at += need, sp.n -= need, *(size_t*)a = need;
		inUse += *(size_t*)a, peak = std::max(peak, inUse);
		return (void*)(a + kHead);
	}
	bool owns(const void* p) const {
		for (int i = 0; i < nRegions; i++)
			if (uintptr_t(p) >= regions[i].at && uintptr_t(p) < regions[i].at + regions[i].n) return true;
		return false;
	}
	void release(void* p) {
		const uintptr_t a = uintptr_t(p) - kHead;
		std::lock_guard<std::mutex> g(m);
		const size_t n = *(size_t*)a;
		inUse -= n;
		insert(a, n);
	}
	size_t largest() {
		std::lock_guard<std::mutex> g(m);
		size_t b = 0;
		for (int i = 0; i < nFree; i++) b = std::max(b, free_[i].n);
		return b;
	}
	size_t total() const {
		size_t t = 0;
		for (int i = 0; i < nRegions; i++) t += regions[i].n;
		return t;
	}
};
static MapArena s_arena;
static const size_t kArenaMin = 1u << 10;  // smaller allocations stay in the heap (16 KB left 7 MB of a map's small buffers there)
// MAPPREP_BIGLOG (debugging): the big buffers live at each new peak, by size
static std::mutex s_bigLogLock;
static std::map<void*, size_t> s_bigLive;
static size_t s_bigNow = 0, s_bigPeak = 0;
static void* bigAlloc(size_t n) {  // null: no room in either
	void* p = nullptr;
	if (s_arena.nRegions) {  // the map area, and nothing else: the heap is kept out of the maps' way
		if (n < kArenaMin) return malloc(n);
		p = s_arena.alloc(n);
		if (!p) {
			static std::atomic<int> told{0};
			if (told++ < 8)
				fprintf(stderr, "mapprep: the map area has no room for %zu KB (%zu KB in use, the largest free piece %zu KB)\n", n >> 10,
				        s_arena.inUse >> 10, s_arena.largest() >> 10);
		}
		return p;
	}
	if (s_bigAlloc && n >= (64u << 10)) p = s_bigAlloc(n);
	if (!p) p = malloc(n);
	if (p && n >= (64u << 10) && getenv("MAPPREP_BIGLOG")) {
		std::lock_guard<std::mutex> g(s_bigLogLock);
		s_bigLive[p] = n, s_bigNow += n;
		if (s_bigNow > s_bigPeak) {
			s_bigPeak = s_bigNow;
			if (getenv("MAPPREP_BIGLOG")[0] == '2') {
				fprintf(stderr, "big peak %zu MB:", s_bigPeak >> 20);
				for (auto& [q, m] : s_bigLive) fprintf(stderr, " %zu", m >> 10);
				fprintf(stderr, " KB\n");
			}
		}
	}
	return p;
}
static void bigFree(void* p) {
	if (p && getenv("MAPPREP_BIGLOG")) {
		std::lock_guard<std::mutex> g(s_bigLogLock);
		auto it = s_bigLive.find(p);
		if (it != s_bigLive.end()) s_bigNow -= it->second, s_bigLive.erase(it);
	}
	if (p && s_arena.nRegions && s_arena.owns(p)) s_arena.release(p);
	else if (p && s_bigOwns && s_bigOwns(p)) s_bigFree(p);
	else free(p);
}
template <class T> struct BigAlloc {
	using value_type = T;
	BigAlloc() = default;
	template <class U> BigAlloc(const BigAlloc<U>&) {}
	T* allocate(size_t n) {
		void* p = bigAlloc(n * sizeof(T));
		if (!p) p = ::operator new(n * sizeof(T));  // (no room: as a vector would, the game's handler then)
		return (T*)p;
	}
	void deallocate(T* p, size_t) { bigFree(p); }
	template <class U> bool operator==(const BigAlloc<U>&) const { return true; }
	template <class U> bool operator!=(const BigAlloc<U>&) const { return false; }
};
template <class T> using BigVec = std::vector<T, BigAlloc<T>>;

// A map's heights, one a pixel: 16 bits of whole world units, half the memory of floats (Bianco's map:
// 10 MB less). A map pixel is 17 units across, so a unit of height is far finer than anything drawn needs.
// Read as floats, as they were: nothing drawn (-1e30) is a value of its own, heights beyond +-32767 are held
// at the ends.
struct HeightBuf {
	static constexpr int16_t kNone = INT16_MIN;
	static int16_t enc(float f) {
		if (f < -1e29f) return kNone;
		const float r = floorf(f + 0.5f);
		return int16_t(r < -32767.f ? -32767.f : r > 32767.f ? 32767.f : r);
	}
	static float dec(int16_t v) { return v == kNone ? -1e30f : float(v); }
	struct Ref {
		int16_t& r;
		operator float() const { return dec(r); }
		Ref& operator=(float f) { r = enc(f); return *this; }
		Ref& operator=(const Ref& o) { r = o.r; return *this; }
	};
	BigVec<int16_t> v;
	Ref operator[](size_t i) { return Ref{v[i]}; }
	float operator[](size_t i) const { return dec(v[i]); }
	size_t size() const { return v.size(); }
	bool empty() const { return v.empty(); }
	void assign(size_t n, float f) { v.assign(n, enc(f)); }
	void swap(HeightBuf& o) { v.swap(o.v); }
};

// ---------------------------------------------------------------- disc, Yaz0, RARC
// Where a file lies in the disc image
static bool discLocate(const char* iso, const std::string& want, uint32_t& off, uint32_t& size) {
	FILE* f = fopen(iso, "rb");
	if (!f) return false;
	uint8_t head[0x440];
	bool ok = fread(head, 1, sizeof head, f) == sizeof head;
	const uint32_t fstOff = be32(head + 0x424), fstSize = be32(head + 0x428);
	std::vector<uint8_t> fst(fstSize);
	ok = ok && fseek(f, fstOff, SEEK_SET) == 0 && fread(fst.data(), 1, fstSize, f) == fstSize;
	fclose(f);
	if (!ok) return false;
	const uint32_t n = be32(&fst[8]);
	const size_t strtab = size_t(n) * 12;
	std::vector<std::pair<uint32_t, std::string>> stack{{n, ""}};
	for (uint32_t i = 1; i < n; i++) {
		while (stack.size() > 1 && i >= stack.back().first) stack.pop_back();
		const std::string path = stack.back().second + "/" + (const char*)&fst[strtab + (be32(&fst[i * 12]) & 0xFFFFFF)];
		const uint32_t a = be32(&fst[i * 12 + 4]), b = be32(&fst[i * 12 + 8]);
		if (fst[i * 12]) stack.push_back({b, path});
		else if (path == want) return off = a, size = b, true;
	}
	return false;
}
static bool discRead(const char* iso, const std::string& want, std::vector<uint8_t>& out) {
	FILE* f = fopen(iso, "rb");
	if (!f) return false;
	uint8_t head[0x440];
	bool ok = fread(head, 1, sizeof head, f) == sizeof head;
	const uint32_t fstOff = be32(head + 0x424), fstSize = be32(head + 0x428);
	std::vector<uint8_t> fst(fstSize);
	ok = ok && fseek(f, fstOff, SEEK_SET) == 0 && fread(fst.data(), 1, fstSize, f) == fstSize;
	if (!ok) return fclose(f), false;
	const uint32_t n = be32(&fst[8]);
	const size_t strtab = size_t(n) * 12;
	std::vector<std::pair<uint32_t, std::string>> stack{{n, ""}};
	for (uint32_t i = 1; i < n; i++) {
		while (stack.size() > 1 && i >= stack.back().first) stack.pop_back();
		const std::string path = stack.back().second + "/" + (const char*)&fst[strtab + (be32(&fst[i * 12]) & 0xFFFFFF)];
		const uint32_t a = be32(&fst[i * 12 + 4]), b = be32(&fst[i * 12 + 8]);
		if (fst[i * 12]) stack.push_back({b, path});
		else if (path == want) {
			out.resize(b);
			ok = fseek(f, a, SEEK_SET) == 0 && fread(out.data(), 1, b, f) == b;
			fclose(f);
			return ok;
		}
	}
	fclose(f);
	return false;
}

// Every scene archive's size on the disc and unpacked (its Yaz0 header): the archive slots are made that
// large once, before the first map, so reading one never takes new memory between a map's buffers.
static bool sceneSizes(const char* iso, size_t& maxSzs, size_t& maxArc) {
	maxSzs = maxArc = 0;
	FILE* f = fopen(iso, "rb");
	if (!f) return false;
	uint8_t head[0x440];
	bool ok = fread(head, 1, sizeof head, f) == sizeof head;
	const uint32_t fstOff = be32(head + 0x424), fstSize = be32(head + 0x428);
	std::vector<uint8_t> fst(fstSize);
	ok = ok && fseek(f, fstOff, SEEK_SET) == 0 && fread(fst.data(), 1, fstSize, f) == fstSize;
	if (!ok) return fclose(f), false;
	const uint32_t n = be32(&fst[8]);
	const size_t strtab = size_t(n) * 12;
	std::vector<std::pair<uint32_t, std::string>> stack{{n, ""}};
	for (uint32_t i = 1; i < n; i++) {
		while (stack.size() > 1 && i >= stack.back().first) stack.pop_back();
		const std::string path = stack.back().second + "/" + (const char*)&fst[strtab + (be32(&fst[i * 12]) & 0xFFFFFF)];
		const uint32_t a = be32(&fst[i * 12 + 4]), b = be32(&fst[i * 12 + 8]);
		if (fst[i * 12]) { stack.push_back({b, path}); continue; }
		if (path.compare(0, 12, "/data/scene/") != 0 || path.size() < 4 || path.compare(path.size() - 4, 4, ".szs") != 0) continue;
		uint8_t y[8];
		size_t unpacked = b;
		if (fseek(f, a, SEEK_SET) == 0 && fread(y, 1, 8, f) == 8 && memcmp(y, "Yaz0", 4) == 0) unpacked = be32(y + 4);
		maxSzs = std::max(maxSzs, size_t(b)), maxArc = std::max(maxArc, unpacked);
	}
	fclose(f);
	return maxArc > 0;
}

static bool yaz0(const std::vector<uint8_t>& d, std::vector<uint8_t>& out) {
	if (d.size() < 16 || memcmp(d.data(), "Yaz0", 4) != 0) return out = d, true;
	const uint32_t size = be32(&d[4]);
	out.clear();
	out.reserve(size);
	size_t i = 16;
	while (out.size() < size && i < d.size()) {
		const uint8_t code = d[i++];
		for (int bit = 0; bit < 8 && out.size() < size && i < d.size(); bit++) {
			if (code & (0x80 >> bit)) {
				out.push_back(d[i++]);
				continue;
			}
			const uint8_t b1 = d[i], b2 = d[i + 1];
			i += 2;
			const size_t dist = (size_t(b1 & 0xF) << 8 | b2) + 1;
			size_t len = b1 >> 4;
			len = len ? len + 2 : size_t(d[i++]) + 0x12;
			if (dist > out.size()) return false;
			const size_t s = out.size() - dist;
			for (size_t k = 0; k < len; k++) out.push_back(out[s + k]);
		}
	}
	return out.size() == size;
}

// Yaz0 that stops and goes on: where the packed stream was left (a stage file unpacked only as far as a
// movers-only episode needs it, finished when it needs more)
struct Yaz0Pos {
	size_t in = 16, out = 0, size = 0;
	uint8_t code = 0;
	int bit = 8;
};
// Unpacks from d (avail bytes of it read so far, all of it: last) into out until `until` bytes are out
static bool yaz0Run(const uint8_t* d, size_t avail, bool last, uint8_t* out, Yaz0Pos& z, size_t until) {
	until = std::min(until, z.size);
	while (z.out < until) {
		if (z.bit == 8) {
			if (z.in >= avail) break;
			z.code = d[z.in++], z.bit = 0;
		}
		if (z.code & (0x80 >> z.bit)) {
			if (z.in >= avail) break;
			out[z.out++] = d[z.in++];
		} else {
			if (z.in + 2 > avail) break;
			const uint8_t b1 = d[z.in], b2 = d[z.in + 1];
			if (!(b1 >> 4) && z.in + 3 > avail) break;
			z.in += 2;
			const size_t dist = (size_t(b1 & 0xF) << 8 | b2) + 1;
			size_t len = b1 >> 4;
			len = len ? len + 2 : size_t(d[z.in++]) + 0x12;
			if (dist > z.out) return false;
			len = std::min(len, z.size - z.out);
			for (size_t k = 0; k < len; k++, z.out++) out[z.out] = out[z.out - dist];
		}
		z.bit++;
	}
	return !last || z.out >= until || z.in < avail;
}

// A file inside the stage's archive, read where it lies (the archive stays for the whole map: copies of
// its files took another 5-6 MB a stage).
struct View {
	const uint8_t* p = nullptr;
	size_t n = 0;
	View() = default;
	View(const uint8_t* p_, size_t n_) : p(p_), n(n_) {}
	template <class A> View(const std::vector<uint8_t, A>& v) : p(v.data()), n(v.size()) {}
	const uint8_t* data() const { return p; }
	size_t size() const { return n; }
	bool empty() const { return !n; }
	const uint8_t& operator[](size_t i) const { return p[i]; }
	const uint8_t* begin() const { return p; }
	const uint8_t* end() const { return p + n; }
};
static void rarc(const std::vector<uint8_t>& d, std::map<std::string, View>& out) {
	const uint8_t* b = d.data();
	const uint32_t dataOff = be32(b + 0x0C) + 0x20, nodeOff = be32(b + 0x24) + 0x20, entOff = be32(b + 0x2C) + 0x20,
	               strOff = be32(b + 0x34) + 0x20;
	auto name = [&](uint32_t o) { return std::string((const char*)b + strOff + o); };
	std::vector<std::pair<uint32_t, std::string>> todo{{0, ""}};
	while (!todo.empty()) {
		auto [ni, path] = todo.back();
		todo.pop_back();
		const uint8_t* no = b + nodeOff + ni * 16;
		const uint32_t cnt = be16(no + 10), first = be32(no + 12);
		for (uint32_t e = first; e < first + cnt; e++) {
			const uint8_t* eo = b + entOff + e * 20;
			const uint16_t typ = be16(eo + 4);
			const std::string en = name(be16(eo + 6));
			if (en == "." || en == "..") continue;
			if (typ & 0x0200) todo.push_back({be32(eo + 8), path + "/" + en});
			else {
				const uint32_t a = be32(eo + 8), s = be32(eo + 12);
				out[path + "/" + en] = View(b + dataOff + a, s);
			}
		}
	}
}

// ---------------------------------------------------------------- the model
static thread_local float g_ceil = 1e30f, g_floor = -1e30f;
static thread_local bool g_keepBackdrop = false;  // a layer that is all rooms above the stage keeps them
static thread_local float g_frame = 0, g_frameZ = 0;
static thread_local float g_frameRect[4] = {0, 0, 0, 0};  // set: the map covers x0..x1, z0..z1 (a narrow course in a vast sky)  // set: the map is this far each way from the stage's centre (an arena on a vast plane)  // only geometry between these heights (rooms above, layers)
static thread_local float g_repeatyFade = 0.75f;  // the fade for the textures named in loadTextures's list
static thread_local float g_lodBias = 0;                     // mip levels added: blurs textures that repeat obviously
struct Mtx {
	float m[3][4];
};
static Mtx mul(const Mtx& a, const Mtx& b) {
	Mtx r;
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 4; j++)
			r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + (j == 3 ? a.m[i][3] : 0);
	return r;
}
static Mtx ident() {
	Mtx r{};
	r.m[0][0] = r.m[1][1] = r.m[2][2] = 1;
	return r;
}
static Mtx srt(float sx, float sy, float sz, int16_t rx, int16_t ry, int16_t rz, float tx, float ty, float tz) {
	const float k = float(M_PI) / 32768.f;
	const float cx = cosf(rx * k), sxr = sinf(rx * k), cy = cosf(ry * k), syr = sinf(ry * k), cz = cosf(rz * k), szr = sinf(rz * k);
	// R = Rz * Ry * Rx, then scaled per column
	Mtx r{};
	r.m[0][0] = cy * cz, r.m[0][1] = sxr * syr * cz - cx * szr, r.m[0][2] = cx * syr * cz + sxr * szr;
	r.m[1][0] = cy * szr, r.m[1][1] = sxr * syr * szr + cx * cz, r.m[1][2] = cx * syr * szr - sxr * cz;
	r.m[2][0] = -syr, r.m[2][1] = sxr * cy, r.m[2][2] = cx * cy;
	for (int i = 0; i < 3; i++) r.m[i][0] *= sx, r.m[i][1] *= sy, r.m[i][2] *= sz;
	r.m[0][3] = tx, r.m[1][3] = ty, r.m[2][3] = tz;
	return r;
}
static void xform(const Mtx& m, const float* p, float* o) {
	for (int i = 0; i < 3; i++) o[i] = m.m[i][0] * p[0] + m.m[i][1] * p[1] + m.m[i][2] * p[2] + m.m[i][3];
}

struct Tex {
	uint32_t w = 0, h = 0;
	BigVec<uint8_t> rgba;  // (a stage's decoded textures are 10 MB and more: in the map area)
	bool wrapS = true, wrapT = true;
	uint32_t fmt = 0;       // GX format: 0..3 are intensity (masks, shading), 4 and up carry colour
	float fade = -1;        // >= 0: a fixed fade toward the average (a texture that repeats obviously)
	std::vector<Tex> mips;  // halved down to 1x1, for surfaces seen from far above
	// Decoded only when first drawn (decodeTex), from its GX data still in the archive: a stage's textures
	// all decoded at once with their mips were most of the tool's memory (Noki: 99 MB).
	const uint8_t* src = nullptr;
	const uint8_t* pal = nullptr;
	uint8_t palFmt = 0;
	size_t srcSize = 0, palSize = 0;
	bool decoded = false;
	uint8_t gameMips = 1;
};
static void makeMips(Tex& t);
// The bytes of a GX texture: blocks of 8x8 (4-bit), 8x4 (8-bit) or 4x4 (16- and 32-bit) texels.
static size_t gxTexSize(uint32_t fmt, uint32_t w, uint32_t h) {
	uint32_t bw = 4, bh = 4, bits = 16;
	switch (fmt) {
	case 0: case 8: case 14: bw = 8, bh = 8, bits = 4; break;  // I4, C4, CMPR
	case 1: case 2: case 9: bw = 8, bh = 4, bits = 8; break;   // I8, IA4, C8
	case 6: bits = 32; break;                                   // RGBA8
	default: break;                                             // IA8, RGB565, RGB5A3, C14X2
	}
	return size_t((w + bw - 1) / bw * bw) * ((h + bh - 1) / bh * bh) * bits / 8;
}
// Decodes a texture and its mips, keeping only levels keepFrom and coarser (0: all of them; level k > 0 is
// mips[k - 1]): the finer ones are never read at the map's scale.
static void decodeTex(Tex& t, size_t keepFrom) {
	if (t.decoded || !t.src) return;
	t.decoded = true;
	t.rgba.resize(size_t(t.w) * t.h * 4);
	gx::decodeTexture(t.src, t.fmt, t.w, t.h, t.pal, t.palFmt, t.rgba.data());
	makeMips(t);
	// (the full size is read texel by texel from the game data instead, see texelAt: kept decoded it was
	// most of the decoded textures, a quarter of the biggest maps' memory. Debug switches keep it.)
	if (keepFrom > 0 || !(getenv("MAPPREP_TEXDUMP") || getenv("MAPPREP_TEXPNG"))) BigVec<uint8_t>().swap(t.rgba);
	// (the smallest level always kept: the texture's average, the fade's. Replace mode's "average only" asks
	// to keep from level 99, past any texture's last, and every level went: the fade turned toward white)
	for (size_t k = 1; k < keepFrom && k < t.mips.size(); k++) BigVec<uint8_t>().swap(t.mips[k - 1].rgba);
}
static void makeMips(Tex& t) {
	const Tex* src = &t;
	while (src->w > 1 || src->h > 1) {
		Tex m;
		m.w = src->w > 1 ? src->w / 2 : 1, m.h = src->h > 1 ? src->h / 2 : 1;
		m.wrapS = t.wrapS, m.wrapT = t.wrapT;
		m.rgba.resize(size_t(m.w) * m.h * 4);
		for (uint32_t y = 0; y < m.h; y++)
			for (uint32_t x = 0; x < m.w; x++)
				for (int k = 0; k < 4; k++) {
					uint32_t sum = 0;
					for (uint32_t dy = 0; dy < 2; dy++)
						for (uint32_t dx = 0; dx < 2; dx++) {
							const uint32_t sx = x * 2 + dx < src->w ? x * 2 + dx : src->w - 1, sy = y * 2 + dy < src->h ? y * 2 + dy : src->h - 1;
							sum += src->rgba[(size_t(sy) * src->w + sx) * 4 + k];
						}
					m.rgba[(size_t(y) * m.w + x) * 4 + k] = uint8_t(sum / 4);
				}
		t.mips.push_back(std::move(m));
		src = &t.mips.back();
	}
}
struct Vert {
	float p[3];
	uint8_t c[4];
	float uv[2];
};
struct Tri {
	Vert v[3];
	int tex;          // -1: none
	uint8_t mat[4];   // the material's colour
	bool blend;       // drawn over what is below (water, shadows): with the material's blend factors
	bool alphaTest;
	uint8_t bType, bSrc, bDst;  // GX blend mode and factors
	bool twoSided;              // the material culls neither face
	int tag = -1;               // debug: index in Model::tags (model and material), for MAPPREP_PICK
	bool hidden = false;        // left out of the map (see the map model's loading)
	bool seeThrough = false;    // drawn see-through over the map at the end (a stage's seeThrough setting)
	bool over = false;          // drawn whole over the map's water at the end, after its colour (the sea's goop)
	bool flatShade = false;     // one vertex colour for the whole material (the lake bed; MAPPREP_FLATSHADE)
	float planar = 0;           // > 0: the texture laid straight down, one repeat per this many world units
	uint8_t flatVc[4] = {255, 255, 255, 255};
	int tev = -1;               // index in Model::tevs: the material's one combiner stage, evaluated per pixel
};

// A one-stage TEV material (decals such as shadows take their colour from a register, not the vertices):
// the stage's inputs and formula, as GX computes out = (d op lerp(a, b, c) + bias) * scale.
struct Tev1 {
	uint8_t ca[4], aa[4];
	uint8_t cop, cbias, cscale, aop, abias, ascale;
	int16_t reg[4][4];  // PREV, C0, C1, C2
	uint8_t k[4][4];
	uint8_t kcsel, kasel;
	bool rasVtx[2];      // the colour channel's (colour, alpha) source: the vertices, or the material colour
	uint8_t matCol[4];
};


struct Model {
	BigVec<Tri> tris;  // (a big stage's are several MB: the big buffers' pool first)
	std::vector<Tex> texs;
	std::vector<std::string> tags;
	std::vector<Tev1> tevs;
};

// A J3D file's sections by tag.
static std::map<std::string, const uint8_t*> j3dSections(const View& file) {
	std::map<std::string, const uint8_t*> sec;
	const uint8_t* b = file.data();
	if (file.size() < 0x20 || memcmp(b, "J3D2", 4) != 0) return sec;
	size_t at = 0x20;
	for (uint32_t s = 0, n = be32(b + 0x0C); s < n && at + 8 <= file.size(); s++) {
		sec[std::string((const char*)b + at, 4)] = b + at;
		at += be32(b + at + 4);
	}
	return sec;
}
// A JUTNameTab's i-th name.
static const char* nameAt(const uint8_t* tab, uint32_t i) { return (const char*)(tab + be16(tab + 4 + i * 4 + 2)); }

// Decodes a TEX1 section's textures onto M.texs; returns the index of the first.
static int loadTextures(const uint8_t* tex, Model& M) {
	const int texBase = int(M.texs.size());
	if (!tex) return texBase;
	const uint32_t count = be16(tex + 8), hdrs = be32(tex + 0x0C);
	M.texs.resize(size_t(texBase) + count);
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t* h = tex + hdrs + i * 0x20;
		Tex& t = M.texs[size_t(texBase) + i];
		const uint32_t fmt = h[0];
		t.w = be16(h + 2), t.h = be16(h + 4);
		t.wrapS = h[6] != 0, t.wrapT = h[7] != 0;
		t.fmt = fmt;
		{	// Textures whose repeats show plainly from above, by name, on any stage: kept as a hint of their
			// pattern over their average colour
			static const char* const kRepeaty[] = {"suna", "D_suna", "D_coral_s", "S_green_mon1_mip"};
			const char* nm = be32(tex + 0x10) ? nameAt(tex + be32(tex + 0x10), i) : "";
			for (const char* k : kRepeaty)
				if (strcmp(nm, k) == 0) t.fade = g_repeatyFade;
			if (getenv("MAPPREP_TEXNAMES")) fprintf(stderr, "  texname %u %s fmt %u %ux%u\n", i, nm, unsigned(fmt), unsigned(be16(h + 2)), unsigned(be16(h + 4)));  // debug
		}
		if (!t.w || !t.h || t.w > 1024 || t.h > 1024 || fmt > 14) {
			t.w = t.h = 0;
			continue;
		}
		t.src = h + be32(h + 0x1C), t.srcSize = gxTexSize(fmt, t.w, t.h);
		t.gameMips = h[0x18];  // the mip levels the game stores (1: the full size only)
		t.pal = be16(h + 0x0A) ? h + be32(h + 0x0C) : nullptr, t.palFmt = h[9], t.palSize = size_t(be16(h + 0x0A)) * 2;
		if (getenv("MAPPREP_TEXDUMP") || getenv("MAPPREP_TEXPNG")) decodeTex(t, 0);  // (debug: whole, now)
		if (getenv("MAPPREP_TEXDUMP")) {
			const uint8_t* a = t.mips.back().rgba.data();
			const char* nm = be32(tex + 0x10) ? nameAt(tex + be32(tex + 0x10), i) : "?";
			fprintf(stderr, "  tex %d %s: fmt %u %ux%u avg %02x%02x%02x%02x\n", texBase + int(i), nm, fmt, t.w, t.h, a[0], a[1], a[2], a[3]);
		}
	}
	return texBase;
}

// bmt: a material table (the stage's, or the object's own) that the game copies onto models whose
// textures are only placeholders: materials by name, and its textures.
static thread_local std::string g_modelName;  // debug: the model being loaded, for MAPPREP_PICK
static thread_local float g_lineWidth = 40.f;  // world units across, for GX lines seen from above
static bool loadModel(const View& file, Model& M, const Mtx& root, const View* bmt = nullptr,
                      const View* bck = nullptr, std::vector<Mtx>* jointsOut = nullptr) {
	auto sec = j3dSections(file);
	const uint8_t *inf = sec["INF1"], *vtx = sec["VTX1"], *evp = sec["EVP1"], *drw = sec["DRW1"], *jnt = sec["JNT1"],
	              *shp = sec["SHP1"], *mat = sec["MAT3"], *tex = sec["TEX1"];
	if (!inf || !vtx || !drw || !jnt || !shp || !mat) return false;

	// Map objects often carry only placeholder textures ("..._dammy"); the game gives them the material
	// table's materials (matched by name) and textures. Without a table, a placeholder is drawn white.
	bool dummyTex = false;
	if (tex && be32(tex + 0x10)) {
		dummyTex = be16(tex + 8) > 0;
		for (uint32_t i = 0; i < be16(tex + 8); i++) dummyTex &= strstr(nameAt(tex + be32(tex + 0x10), i), "dammy") != nullptr;
	}
	const uint8_t *bMat = nullptr;
	int bTexBase = -1;
	if (dummyTex && bmt) {
		auto bs = j3dSections(*bmt);
		// (a table with only textures replaces the model's texture list; one with materials too also
		// lends those, matched by name)
		if (bs.count("TEX1")) bTexBase = loadTextures(bs["TEX1"], M);
		if (bs.count("MAT3")) bMat = bs["MAT3"];
		if (getenv("MAPPREP_DUMMIES")) {
			fprintf(stderr, "  table %.8s size %zu sections:", (const char*)bmt->data(), bmt->size());
			for (auto& [k, v] : bs) fprintf(stderr, " %s", k.c_str());
			fprintf(stderr, "\n");
		}
	}
	if (dummyTex && getenv("MAPPREP_DUMMIES")) fprintf(stderr, "  placeholder-textured model at %.0f %.0f, table %s\n", root.m[0][3], root.m[2][3], bMat ? "materials+textures" : bTexBase >= 0 ? "textures" : "none");
	// (with a table, a material it doesn't name keeps the model's own, on the table's textures)
	const int texBase = dummyTex ? bTexBase : loadTextures(tex, M);

	// joints: local matrices, then world ones down INF1's hierarchy
	const uint32_t nj = be16(jnt + 8);
	const uint8_t *jent = jnt + be32(jnt + 0x0C), *jremap = jnt + be32(jnt + 0x10);
	std::vector<Mtx> jlocal(nj), jworld(nj, ident());
	for (uint32_t i = 0; i < nj; i++) {
		const uint8_t* e = jent + be16(jremap + i * 2) * 0x40;
		jlocal[i] = srt(bef(e + 4), bef(e + 8), bef(e + 12), int16_t(be16(e + 16)), int16_t(be16(e + 18)),
		                int16_t(be16(e + 20)), bef(e + 24), bef(e + 28), bef(e + 32));
	}
	// A joint animation (BCK, section ANK1) poses the joints: its first frame replaces the rest pose. (Some
	// models are shaped by one: the coaster's rail is a short piece its animation bends into the track.)
	if (bck) {
		auto as = j3dSections(*bck);
		if (const uint8_t* a = as.count("ANK1") ? as["ANK1"] : nullptr) {
			const int angleMul = a[9];
			const uint32_t naj = be16(a + 0x0C);
			const uint8_t *aj = a + be32(a + 0x14), *sc = a + be32(a + 0x18), *ro = a + be32(a + 0x1C), *tr = a + be32(a + 0x20);
			// a key track (count, index, tangent mode): one value, or keys of (time, value, tangents...)
			auto first = [](const uint8_t* k) { return uint32_t(be16(k)) == 1 ? be16(k + 2) : uint16_t(be16(k + 2) + 1); };
			for (uint32_t i = 0; i < naj && i < nj; i++) {
				const uint8_t* e = aj + i * 54;  // x, y, z; each: scale, rotation, translation (6 bytes each)
				float sv[3], tv[3];
				int16_t rv[3];
				for (int ax = 0; ax < 3; ax++) {
					const uint8_t* k = e + ax * 18;
					sv[ax] = bef(sc + first(k) * 4);
					const int32_t r = int32_t(int16_t(be16(ro + first(k + 6) * 2))) * (1 << angleMul);
					rv[ax] = int16_t(r & 0xFFFF);
					tv[ax] = bef(tr + first(k + 12) * 4);
				}
				jlocal[i] = srt(sv[0], sv[1], sv[2], rv[0], rv[1], rv[2], tv[0], tv[1], tv[2]);
			}
			if (getenv("MAPPREP_DEBUG")) fprintf(stderr, "  posed %u joints from its animation\n", std::min(naj, nj));
		}
	}
	// hierarchy: walk the nodes; joints nest, a material applies to the shapes after it
	struct Draw {
		int mat, shape;
	};
	std::vector<Draw> draws;
	{
		const uint8_t* h = inf + be32(inf + 0x14);
		std::vector<int> jstack;
		int lastJ = -1, curMat = -1;
		for (;; h += 4) {
			const uint16_t type = be16(h), idx = be16(h + 2);
			if (type == 0) break;
			if (type == 1) jstack.push_back(lastJ);
			else if (type == 2) {
				if (!jstack.empty()) jstack.pop_back();
			} else if (type == 0x10 && idx < nj) {
				const int parent = jstack.empty() ? -1 : jstack.back();
				jworld[idx] = parent >= 0 ? mul(jworld[parent], jlocal[idx]) : mul(root, jlocal[idx]);
				lastJ = idx;
			} else if (type == 0x11) curMat = idx;
			else if (type == 0x12) draws.push_back(Draw{curMat, idx});
		}
	}
	if (jointsOut) *jointsOut = jworld;
	// draw matrices (DRW1): a joint's, or an envelope's blend (EVP1)
	const uint32_t nd = be16(drw + 8);
	const uint8_t *dWeighted = drw + be32(drw + 0x0C), *dIndex = drw + be32(drw + 0x10);
	std::vector<Mtx> dm(nd, ident());
	std::vector<Mtx> envs;
	if (evp && be16(evp + 8)) {
		const uint32_t ne = be16(evp + 8);
		const uint8_t *cnt = evp + be32(evp + 0x0C), *ind = evp + be32(evp + 0x10), *wt = evp + be32(evp + 0x14),
		              *inv = evp + be32(evp + 0x18);
		uint32_t k = 0;
		for (uint32_t e = 0; e < ne; e++) {
			Mtx s{};
			for (uint32_t j = 0; j < cnt[e]; j++, k++) {
				const uint32_t ji = be16(ind + k * 2);
				const float w = bef(wt + k * 4);
				Mtx ib;
				for (int r = 0; r < 3; r++)
					for (int c = 0; c < 4; c++) ib.m[r][c] = bef(inv + (ji * 12 + r * 4 + c) * 4);
				const Mtx m = ji < nj ? mul(jworld[ji], ib) : ib;
				for (int r = 0; r < 3; r++)
					for (int c = 0; c < 4; c++) s.m[r][c] += w * m.m[r][c];
			}
			envs.push_back(s);
		}
	}
	for (uint32_t i = 0; i < nd; i++) {
		const uint32_t x = be16(dIndex + i * 2);
		if (dWeighted[i]) {
			if (x < envs.size()) dm[i] = envs[x];
		} else if (x < nj)
			dm[i] = jworld[x];
	}

	// vertex arrays (VTX1)
	struct Arr {
		const uint8_t* data = nullptr;
		uint32_t cnt = 0, type = 0, shift = 0;
	};
	Arr arr[32];
	{
		const uint8_t* f = vtx + be32(vtx + 8);
		for (; be32(f) != 0xFF; f += 16) {
			const uint32_t attr = be32(f);
			int slot = attr == 9 ? 0 : attr == 10 ? 1 : attr == 11 ? 3 : attr == 12 ? 4 : attr >= 13 && attr <= 20 ? int(attr - 8) : -1;
			if (slot < 0) continue;
			const uint32_t off = be32(vtx + 0x0C + slot * 4);
			if (!off) continue;
			arr[attr].data = vtx + off, arr[attr].cnt = be32(f + 4), arr[attr].type = be32(f + 8), arr[attr].shift = f[12];
			if (getenv("MAPPREP_DEBUG")) fprintf(stderr, "vtx attr %u cnt %u type %u shift %u\n", attr, be32(f + 4), be32(f + 8), f[12]);
		}
	}
	auto comp = [](const Arr& a, uint32_t i, int k, int n) -> float {
		const uint32_t e = i * n + k;
		const float sc = 1.f / float(1u << a.shift);
		switch (a.type) {
		case 0: return a.data[e] * sc;
		case 1: return int8_t(a.data[e]) * sc;
		case 2: return be16(a.data + e * 2) * sc;
		case 3: return int16_t(be16(a.data + e * 2)) * sc;
		default: return bef(a.data + e * 4);
		}
	};
	auto colour = [](const Arr& a, uint32_t i, uint8_t* o) {
		switch (a.type) {
		case 0: {  // RGB565
			const uint16_t v = be16(a.data + i * 2);
			o[0] = uint8_t(((v >> 11) & 31) * 255 / 31), o[1] = uint8_t(((v >> 5) & 63) * 255 / 63), o[2] = uint8_t((v & 31) * 255 / 31), o[3] = 255;
			break;
		}
		case 1: memcpy(o, a.data + i * 3, 3), o[3] = 255; break;
		case 2: memcpy(o, a.data + i * 4, 3), o[3] = 255; break;
		case 3: {  // RGBA4
			const uint16_t v = be16(a.data + i * 2);
			o[0] = uint8_t((v >> 12) * 17), o[1] = uint8_t(((v >> 8) & 15) * 17), o[2] = uint8_t(((v >> 4) & 15) * 17), o[3] = uint8_t((v & 15) * 17);
			break;
		}
		case 4: {  // RGBA6
			const uint8_t* p = a.data + i * 3;
			const uint32_t v = uint32_t(p[0]) << 16 | p[1] << 8 | p[2];
			o[0] = uint8_t(((v >> 18) & 63) * 255 / 63), o[1] = uint8_t(((v >> 12) & 63) * 255 / 63), o[2] = uint8_t(((v >> 6) & 63) * 255 / 63), o[3] = uint8_t((v & 63) * 255 / 63);
			break;
		}
		default: memcpy(o, a.data + i * 4, 4); break;
		}
	};
	const int posN = arr[9].cnt ? 3 : 2, texN = 2;

	// materials (MAT3): the first texture, the material colour, blending and the alpha test
	const uint8_t *mEnt = mat + be32(mat + 0x0C), *mRemap = mat + be32(mat + 0x10);
	const uint8_t* const mat_ = mat;
	struct MatInfo {
		int tex = -1, uvSet = 0;
		float uvM[2][3] = {{1, 0, 0}, {0, 1, 0}};  // the stage's texture matrix (scale, rotation, offset)
		uint8_t col[4] = {255, 255, 255, 255};
		bool blend = false, alphaTest = false;
		uint8_t bType = 0, bSrc = 1, bDst = 0;
		bool twoSided = false;
		bool hasTev = false;
		Tev1 tev{};
	};
	auto matInfo = [&](int mi) {
		MatInfo r;
		if (mi < 0) return r;
		// the material: the model's own, or the table's of the same name
		const uint8_t* mat = mat_;
		const uint8_t* e = mEnt + be16(mRemap + mi * 2) * 0x14C;
		int useBase = texBase;
		if (bMat && be32(mat + 0x14)) {
			const char* name = nameAt(mat + be32(mat + 0x14), uint32_t(mi));
			const uint8_t* bn = bMat + be32(bMat + 0x14);
			for (uint32_t k = 0, n = be16(bMat + 8); k < n; k++)
				if (strcmp(nameAt(bn, k), name) == 0) {
					mat = bMat, e = bMat + be32(bMat + 0x0C) + be16(bMat + be32(bMat + 0x10) + k * 2) * 0x14C, useBase = bTexBase;
					break;
				}
		}
		const bool noTex = useBase < 0;
		const uint8_t *mColor = mat + be32(mat + 0x20), *mTexTab = mat + be32(mat + 0x48), *mAlpha = mat + be32(mat + 0x6C),
		              *mBlend = mat + be32(mat + 0x70), *mCull = mat + be32(mat + 0x1C), *mTexCoord = mat + be32(mat + 0x38),
		              *mTevOrder = mat + be32(mat + 0x4C), *mStageNum = mat + be32(mat + 0x58);
		const uint16_t t = be16(e + 0x84), c = be16(e + 0x08), a = be16(e + 0x146), bl = be16(e + 0x148);
		if (t != 0xFFFF && !noTex) r.tex = useBase + be16(mTexTab + t * 2);
		// the first TEV stage that maps a texture with the model's own coordinates (not a reflection or a
		// projection: those come from normals or positions)
		const uint32_t stages = mStageNum[e[4]];
		// Of those, one with a colour texture when there is one: a material can mask a highlight with a grey
		// intensity texture in an early stage and add its real colour in a later one (Ricco's roofs)
		int wantSt = -1;
		for (uint32_t st = 0; st < stages && st < 16 && !noTex; st++) {
			const uint16_t oi = be16(e + 0xBC + st * 2);
			if (oi == 0xFFFF) continue;
			const uint8_t tc = mTevOrder[oi * 4], tm = mTevOrder[oi * 4 + 1];
			if (tm == 0xFF || tc == 0xFF) continue;
			const uint16_t ci = be16(e + 0x28 + tc * 2), tn = be16(e + 0x84 + tm * 2);
			if (ci == 0xFFFF || tn == 0xFFFF) continue;
			const uint8_t src = mTexCoord[ci * 4 + 1];
			if (src < 4 || src > 11) continue;
			const size_t ti = size_t(useBase + be16(mTexTab + tn * 2));
			if (ti < M.texs.size() && M.texs[ti].fmt >= 4) { wantSt = int(st); break; }
		}
		for (uint32_t st = 0; st < stages && st < 16; st++) {
			if (wantSt >= 0 && int(st) != wantSt) continue;
			const uint16_t oi = be16(e + 0xBC + st * 2);
			if (oi == 0xFFFF) continue;
			const uint8_t tc = mTevOrder[oi * 4], tm = mTevOrder[oi * 4 + 1];
			if (tm == 0xFF || tc == 0xFF) continue;
			const uint16_t ci = be16(e + 0x28 + tc * 2);
			if (ci == 0xFFFF) continue;
			const uint8_t src = mTexCoord[ci * 4 + 1];
			if (src < 4 || src > 11) continue;
			const uint16_t tn = be16(e + 0x84 + tm * 2);
			if (tn == 0xFFFF) continue;
			r.tex = noTex ? -1 : useBase + be16(mTexTab + tn * 2), r.uvSet = src - 4;
			// its texture matrix (GX_TEXMTX0 + 3n; 60 is identity): J3D's SRT about a centre
			const uint8_t mtxId = mTexCoord[ci * 4 + 2];
			if (mtxId >= 30 && mtxId < 60) {
				const uint16_t ti = be16(e + 0x48 + ((mtxId - 30) / 3) * 2);
				if (ti != 0xFFFF) {
					const uint8_t* m = mat + be32(mat + 0x40) + ti * 0x64;
					const float cx = bef(m + 4), cy = bef(m + 8), sx = bef(m + 0x10), sy = bef(m + 0x14);
					const float rot = int16_t(be16(m + 0x18)) * float(M_PI) / 32768.f, tx = bef(m + 0x1C), ty = bef(m + 0x20);
					const float c = cosf(rot), sn = sinf(rot);
					r.uvM[0][0] = sx * c, r.uvM[0][1] = -sx * sn, r.uvM[0][2] = cx + tx - (sx * c * cx - sx * sn * cy);
					r.uvM[1][0] = sy * sn, r.uvM[1][1] = sy * c, r.uvM[1][2] = cy + ty - (sy * sn * cx + sy * c * cy);
					if (getenv("MAPPREP_TEXMTX")) fprintf(stderr, "  texmtx mat %d: scale %.3f %.3f rot %.0f trans %.3f %.3f\n", mi, sx, sy, rot * 57.3f, tx, ty);
				}
			}
			break;
		}
		if (c != 0xFFFF) memcpy(r.col, mColor + c * 4, 4);
		r.twoSided = be32(mCull + e[1] * 4) == 0;  // GX_CULL_NONE
		if (getenv("MAPPREP_MATDUMP")) {
			const uint8_t* mAmb = mat + be32(mat + 0x2C);
			const uint8_t* mChan = mat + be32(mat + 0x28);
			const uint16_t ch0 = be16(e + 0x0C), am = be16(e + 0x14);
			fprintf(stderr, "  mat %d: tex %d (fmt %s) uv %d matcol %02x%02x%02x%02x chan0 %s amb %s stages %u blend %d/%d/%d\n", mi, r.tex,
			        "-", r.uvSet, r.col[0], r.col[1], r.col[2], r.col[3],
			        ch0 != 0xFFFF ? (std::to_string(mChan[ch0 * 8]) + "/" + std::to_string(mChan[ch0 * 8 + 1]) + "/" + std::to_string(mChan[ch0 * 8 + 2]) + "/" + std::to_string(mChan[ch0 * 8 + 5])).c_str() : "none",
			        am != 0xFFFF ? (std::to_string(mAmb[am * 4]) + "," + std::to_string(mAmb[am * 4 + 1]) + "," + std::to_string(mAmb[am * 4 + 2])).c_str() : "none",
			        stages, bl != 0xFFFF ? mBlend[bl * 4] : -1, bl != 0xFFFF ? mBlend[bl * 4 + 1] : -1, bl != 0xFFFF ? mBlend[bl * 4 + 2] : -1);
		}
		if (getenv("MAPPREP_TEVDUMP")) {
			const uint8_t *mTevStage = mat + be32(mat + 0x5C), *mTevColor = mat + be32(mat + 0x50), *mKColor = mat + be32(mat + 0x54);
			fprintf(stderr, "  tev mat %d (%s): stages %u tex %d", mi, be32(mat + 0x14) ? nameAt(mat + be32(mat + 0x14), uint32_t(mi)) : "?", stages, r.tex);
			for (int k = 0; k < 4; k++) {
				const uint16_t ci = be16(e + 0x28 + k * 2);
				if (ci != 0xFFFF) fprintf(stderr, " tg%d(type %u src %u mtx %u)", k, mTexCoord[ci * 4], mTexCoord[ci * 4 + 1], mTexCoord[ci * 4 + 2]);
			}
			{ const uint16_t oi = be16(e + 0xBC); if (oi != 0xFFFF) fprintf(stderr, " order0(tc %u map %u ch %u)", mTevOrder[oi * 4], mTevOrder[oi * 4 + 1], mTevOrder[oi * 4 + 2]); }
			for (int k = 0; k < 4; k++) {
				const uint16_t tn = be16(e + 0x84 + k * 2);
				if (tn != 0xFFFF) fprintf(stderr, " map%d=tex%d", k, (noTex ? -1 : useBase) + be16(mTexTab + tn * 2));
			}
			for (uint32_t st = 0; st < stages && st < 4; st++) {
				const uint16_t si = be16(e + 0xE4 + st * 2);
				if (si == 0xFFFF) continue;
				const uint8_t* g = mTevStage + si * 0x14;
				const uint16_t oi2 = be16(e + 0xBC + st * 2);
				fprintf(stderr, " | s%u[tc %d map %d ch %d] c(%u %u %u %u) op%u bias%u sc%u reg%u a(%u %u %u %u) kcsel %u", st,
				        oi2 != 0xFFFF ? mTevOrder[oi2 * 4] : -1, oi2 != 0xFFFF ? mTevOrder[oi2 * 4 + 1] : -1, oi2 != 0xFFFF ? mTevOrder[oi2 * 4 + 2] : -1,
				        g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[9], g[10], g[11], g[12], g[13], e[0x9C + st]);
			}
			for (int k = 0; k < 3; k++) {
				const uint16_t ci = be16(e + 0xDC + k * 2);
				if (ci != 0xFFFF) fprintf(stderr, " C%d=%d,%d,%d", k, int16_t(be16(mTevColor + ci * 8)), int16_t(be16(mTevColor + ci * 8 + 2)), int16_t(be16(mTevColor + ci * 8 + 4)));
			}
			for (int k = 0; k < 4; k++) {
				const uint16_t ki = be16(e + 0x94 + k * 2);
				if (ki != 0xFFFF) fprintf(stderr, " K%d=%02x%02x%02x", k, mKColor[ki * 4], mKColor[ki * 4 + 1], mKColor[ki * 4 + 2]);
			}
			fprintf(stderr, "\n");
		}
		if (stages == 1 && !getenv("MAPPREP_NOTEV")) {  // read the one stage, its registers and konst colours
			const uint8_t *mTevStage = mat + be32(mat + 0x5C), *mTevColor = mat + be32(mat + 0x50), *mKColor = mat + be32(mat + 0x54);
			const uint16_t si = be16(e + 0xE4);
			if (si != 0xFFFF) {
				const uint8_t* g = mTevStage + si * 0x14;
				Tev1& T = r.tev;
				memcpy(T.ca, g + 1, 4), memcpy(T.aa, g + 10, 4);
				T.cop = g[5], T.cbias = g[6], T.cscale = g[7], T.aop = g[14], T.abias = g[15], T.ascale = g[16];
				for (int k = 0; k < 4; k++) {
					const uint16_t ci = be16(e + 0xDC + k * 2);  // J3D's colours 0..2 are GX's C0..C2, 3 is PREV
					int16_t* d = T.reg[k == 3 ? 0 : k + 1];
					for (int j = 0; j < 4; j++) d[j] = ci != 0xFFFF ? int16_t(be16(mTevColor + ci * 8 + j * 2)) : 255;
					const uint16_t ki = be16(e + 0x94 + k * 2);
					for (int j = 0; j < 4; j++) T.k[k][j] = ki != 0xFFFF ? mKColor[ki * 4 + j] : 255;
				}
				T.kcsel = e[0x9C], T.kasel = e[0xAC];
				const uint8_t* mChan = mat + be32(mat + 0x28);
				for (int k = 0; k < 2; k++) {  // (lighting is left out: the map has no light)
					const uint16_t ch = be16(e + 0x0C + k * 2);
					T.rasVtx[k] = ch == 0xFFFF || mChan[ch * 8 + 1] != 0;
				}
				if (c != 0xFFFF) memcpy(T.matCol, mColor + c * 4, 4);
				else memset(T.matCol, 255, 4);
				if (getenv("MAPPREP_CHANDUMP")) {  // debug: the colour channels' setup
					const uint16_t ch = be16(e + 0x0C);
					fprintf(stderr, "  chan mat %d: ch0 %s matCol %02x%02x%02x%02x amb %s\n", mi,
					        ch != 0xFFFF ? (std::to_string(mChan[ch * 8]) + "/" + std::to_string(mChan[ch * 8 + 1]) + "/" + std::to_string(mChan[ch * 8 + 2]) + "/" + std::to_string(mChan[ch * 8 + 5])).c_str() : "none",
					        T.matCol[0], T.matCol[1], T.matCol[2], T.matCol[3], be16(e + 0x14) != 0xFFFF ? "set" : "none");
				}
				r.hasTev = true;
			}
		}
		if (a != 0xFFFF) r.alphaTest = mAlpha[a * 8] != 7 || mAlpha[a * 8 + 3] != 7;  // a compare other than "always"
		if (bl != 0xFFFF) {
			r.bType = mBlend[bl * 4], r.bSrc = mBlend[bl * 4 + 1], r.bDst = mBlend[bl * 4 + 2];
			r.blend = (r.bType == 1 && !(r.bSrc == 1 && r.bDst == 0)) || r.bType == 3;
		}
		return r;
	};

	// shapes (SHP1)
	const uint8_t *sEnt = shp + be32(shp + 0x0C), *sRemap = shp + be32(shp + 0x10), *sDesc = shp + be32(shp + 0x18),
	              *sMtxTab = shp + be32(shp + 0x1C), *sDl = shp + be32(shp + 0x20), *sMtxData = shp + be32(shp + 0x24),
	              *sPkt = shp + be32(shp + 0x28);
	for (const Draw& d : draws) {
		const MatInfo mi = matInfo(d.mat);
		int tev = -1;
		if (mi.hasTev && mi.blend) tev = int(M.tevs.size()), M.tevs.push_back(mi.tev);  // (blended decals for now)
		int tag = -1;
		{
			char tb[160];
			snprintf(tb, sizeof tb, "%s mat %d '%s' tex %d blend %d/%d/%d", g_modelName.c_str(), d.mat,
			         be32(mat_ + 0x14) ? nameAt(mat_ + be32(mat_ + 0x14), uint32_t(d.mat)) : "?", mi.tex, mi.bType, mi.bSrc, mi.bDst);
			tag = int(M.tags.size()), M.tags.push_back(tb);
			if (M.tags.size() > 32767) { fprintf(stderr, "more materials than Image::tag holds\n"); exit(1); }
		}
		const uint8_t* e = sEnt + be16(sRemap + d.shape * 2) * 0x28;
		const uint32_t npkt = be16(e + 2), descOff = be16(e + 4), firstMd = be16(e + 6), firstPkt = be16(e + 8);
		std::vector<std::pair<uint32_t, uint32_t>> desc;  // attribute, index type
		for (const uint8_t* q = sDesc + descOff; be32(q) != 0xFF; q += 8) desc.push_back({be32(q), be32(q + 4)});
		if (getenv("MAPPREP_DEBUG") && d.shape < 3) { fprintf(stderr, "shape %d mat %d pkts %u:", d.shape, d.mat, npkt); for (auto [a, t] : desc) fprintf(stderr, " %u/%u", a, t); fprintf(stderr, "\n"); }
		std::vector<uint16_t> pmtx(10, 0);
		for (uint32_t p = 0; p < npkt; p++) {
			const uint8_t* md = sMtxData + (firstMd + p) * 8;
			const uint32_t mc = be16(md + 2), mf = be32(md + 4);
			if (pmtx.size() < mc) pmtx.resize(mc, 0);
			for (uint32_t k = 0; k < mc; k++) {
				const uint16_t v = be16(sMtxTab + (mf + k) * 2);
				if (v != 0xFFFF) pmtx[k] = v;
			}
			const uint8_t* pk = sPkt + (firstPkt + p) * 8;
			const uint8_t *q = sDl + be32(pk + 4), *end = q + be32(pk);
			while (q + 3 <= end) {
				const uint8_t op = q[0] & 0xF8;
				if (op == 0) break;
				const uint32_t cnt = be16(q + 1);
				q += 3;
				std::vector<Vert> vs(cnt);
				bool ok = true;
				for (uint32_t v = 0; v < cnt; v++) {
					Vert& out = vs[v];
					memcpy(out.c, "\xff\xff\xff\xff", 4);
					out.uv[0] = out.uv[1] = 0;
					uint32_t mIdx = 0, pos = ~0u;
					for (auto [attr, it] : desc) {
						uint32_t val;
						if (attr <= 8 || it == 1) {
							if (attr > 8) { ok = false; break; }  // (direct data other than matrix indices: not in maps)
							val = *q++;
						} else if (it == 2) val = *q++;
						else { val = be16(q); q += 2; }
						if (attr == 0) mIdx = val / 3;
						else if (attr == 9) pos = val;
						// (a channel that takes the material's colour register ignores the vertices' colours: lit models
						// such as the secret stages' boards store black ones)
						else if (attr == 11 && arr[11].data && !(mi.hasTev && !mi.tev.rasVtx[0])) colour(arr[11], val, out.c);
						else if (attr == uint32_t(13 + mi.uvSet) && arr[attr].data) {
							const float u = comp(arr[attr], val, 0, texN), w = comp(arr[attr], val, 1, texN);
							out.uv[0] = mi.uvM[0][0] * u + mi.uvM[0][1] * w + mi.uvM[0][2];
							out.uv[1] = mi.uvM[1][0] * u + mi.uvM[1][1] * w + mi.uvM[1][2];
						}
					}
					if (!ok || pos == ~0u) { ok = false; break; }
					float p3[3] = {comp(arr[9], pos, 0, posN), comp(arr[9], pos, 1, posN), posN == 3 ? comp(arr[9], pos, 2, posN) : 0.f};
					const uint32_t di = mIdx < pmtx.size() ? pmtx[mIdx] : 0;
					if (getenv("MAPPREP_NOMTX")) memcpy(out.p, p3, sizeof p3);
					else xform(di < dm.size() ? dm[di] : ident(), p3, out.p);
				}
				if (!ok) break;
				auto add = [&](const Vert& a, const Vert& b2, const Vert& c) {
					Tri t;
					t.v[0] = a, t.v[1] = b2, t.v[2] = c;
					t.tex = mi.tex;
					memcpy(t.mat, mi.col, 4);
					t.blend = mi.blend, t.alphaTest = mi.alphaTest;
					t.bType = mi.bType, t.bSrc = mi.bSrc, t.bDst = mi.bDst;
					t.twoSided = mi.twoSided;
					t.tag = tag;
					t.tev = tev;
					if (tev >= 0) memset(t.mat, 255, 4);  // the stage gets the bare texel
					M.tris.push_back(t);
				};
				if (op == 0x90) for (uint32_t i = 0; i + 2 < cnt; i += 3) add(vs[i], vs[i + 1], vs[i + 2]);
				else if (op == 0x98) for (uint32_t i = 2; i < cnt; i++) (i & 1) ? add(vs[i - 1], vs[i - 2], vs[i]) : add(vs[i - 2], vs[i - 1], vs[i]);
				else if (op == 0xA0) for (uint32_t i = 2; i < cnt; i++) add(vs[0], vs[i - 1], vs[i]);
				else if (op == 0x80) for (uint32_t i = 0; i + 3 < cnt; i += 4) add(vs[i], vs[i + 1], vs[i + 2]), add(vs[i], vs[i + 2], vs[i + 3]);
				else if (op == 0xA8 || op == 0xB0) {
					// lines (0xA8 pairs, 0xB0 a strip): drawn from above as thin strips, g_lineWidth across
					auto line = [&](const Vert& a, const Vert& b2) {
						const float dx = b2.p[0] - a.p[0], dz = b2.p[2] - a.p[2], len = sqrtf(dx * dx + dz * dz);
						if (len < 1e-3f) return;
						const float nx = -dz / len * g_lineWidth * 0.5f, nz = dx / len * g_lineWidth * 0.5f;
						Vert q[4] = {a, b2, b2, a};
						q[0].p[0] += nx, q[0].p[2] += nz, q[1].p[0] += nx, q[1].p[2] += nz;
						q[2].p[0] -= nx, q[2].p[2] -= nz, q[3].p[0] -= nx, q[3].p[2] -= nz;
						add(q[0], q[1], q[2]), M.tris.back().twoSided = true;  // (a line has no facing)
						add(q[0], q[2], q[3]), M.tris.back().twoSided = true;
					};
					if (op == 0xA8) for (uint32_t i = 0; i + 1 < cnt; i += 2) line(vs[i], vs[i + 1]);
					else for (uint32_t i = 1; i < cnt; i++) line(vs[i - 1], vs[i]);
				}
				if (getenv("MAPPREP_PRIMS")) fprintf(stderr, "  prim %02x x%u in %s\n", op, cnt, g_modelName.c_str());
			}
		}
	}
	return true;
}

// ---------------------------------------------------------------- top-down rasterizer
// A yes-or-no a pixel, a bit each (a byte each was 5 MB on the largest maps, several at once); reads give
// On for yes, as the byte masks held.
template <uint8_t On> struct Mask {
	BigVec<uint32_t> w;
	size_t n = 0;
	Mask() = default;
	explicit Mask(size_t count) { assign(count); }
	void assign(size_t count) { n = count, w.assign((count + 31) / 32, 0); }
	size_t size() const { return n; }
	bool empty() const { return n == 0; }
	uint8_t operator[](size_t i) const { return (w[i >> 5] >> (i & 31) & 1) ? On : 0; }
	void set(size_t i) { w[i >> 5] |= 1u << (i & 31); }
	void clear(size_t i) { w[i >> 5] &= ~(1u << (i & 31)); }
	void setRun(size_t a, size_t b) {  // [a, b)
		while (a < b && (a & 31)) set(a++);
		for (; a + 32 <= b; a += 32) w[a >> 5] = ~0u;
		while (a < b) set(a++);
	}
};
// "Outside the walls": from the map's edges over holes and anything high (4-neighbour), marked in out;
// returns the pixels reached. By spans of a row at a time (the same pixels as one at a time; a stack
// entry a span, not a pixel).
template <class High> static size_t floodOutside(int W, int H, Mask<1>& out, High&& high) {
	out.assign(size_t(W) * H);
	BigVec<uint32_t> stack;  // (seeds as y << 16 | x)
	auto seed = [&](int x, int y) { if (!out[size_t(y) * W + x] && high(size_t(y) * W + x)) stack.push_back(uint32_t(y) << 16 | uint32_t(x)); };
	for (int x = 0; x < W; x++) seed(x, 0), seed(x, H - 1);
	for (int y = 0; y < H; y++) seed(0, y), seed(W - 1, y);
	size_t n = 0;
	while (!stack.empty()) {
		const uint32_t q = stack.back();
		stack.pop_back();
		const int y = int(q >> 16), x = int(q & 0xFFFF);
		const size_t row = size_t(y) * W;
		if (out[row + x]) continue;
		int a = x, b = x;
		while (a > 0 && !out[row + a - 1] && high(row + a - 1)) a--;
		while (b + 1 < W && !out[row + b + 1] && high(row + b + 1)) b++;
		for (int i = a; i <= b; i++) out.set(row + i);
		n += size_t(b - a + 1);
		for (int dy = -1; dy <= 1; dy += 2) {
			const int yy = y + dy;
			if (yy < 0 || yy >= H) continue;
			const size_t r2 = size_t(yy) * W;
			for (int i = a; i <= b; i++)
				if (!out[r2 + i] && high(r2 + i) && (i == a || out[r2 + i - 1] || !high(r2 + i - 1))) stack.push_back(uint32_t(yy) << 16 | uint32_t(i));
		}
	}
	return n;
}
// Whether a w x h map's buffers fit now: each tried in the order and sizes the map takes them (the
// colour, heights, materials, then the hole fill's flags and the bit masks at most at once), then given back.
// A map that does not fit is left out rather than ending the game where a buffer finds no room.
static bool roomForMap(size_t w, size_t h) {
	const size_t px = w * h;
	const size_t sizes[] = {px * 4, px * 2, px * 2, px, px / 8 * 4, 8u << 20};
	void* got[sizeof sizes / sizeof sizes[0]] = {};
	bool ok = true;
	for (size_t i = 0; i < sizeof sizes / sizeof sizes[0] && ok; i++) ok = (got[i] = bigAlloc(sizes[i])) != nullptr;
	for (void* p : got) bigFree(p);
	return ok;
}

struct Image {
	int w, h;
	BigVec<uint8_t> rgba;
	HeightBuf top;  // the highest surface drawn at each pixel
	BigVec<int16_t> tag;  // the material drawn there (Model::tags), for the ground colour
};
// A full-size texel, from the texture's GX data: the tile it lies in decoded (by the same decoder, on that
// tile alone) into a small cache, as neighbouring samples mostly read the same tiles.
static const uint8_t* texelAt(const Tex& x, uint32_t tx, uint32_t ty) {
	static const uint8_t kTw[16] = {8, 8, 8, 4, 4, 4, 4, 0, 8, 8, 4, 0, 0, 0, 8, 0}, kTh[16] = {8, 4, 4, 4, 4, 4, 4, 0, 8, 4, 4, 0, 0, 0, 8, 0};
	static const uint8_t kBytes[16] = {32, 32, 32, 32, 32, 32, 64, 0, 32, 32, 32, 0, 0, 0, 32, 0};
	// (keyed on the game data, not the Tex: a mover's model is loaded afresh for each sprite, and a new
	// texture can sit where a freed one did)
	struct Entry { const uint8_t *src = nullptr, *pal = nullptr; uint32_t fmt = 0, tile = 0; uint8_t px[8 * 8 * 4]; };
	static thread_local Entry cache[256];
	static thread_local uint8_t white[4] = {255, 255, 255, 255};
	const uint32_t f = x.fmt & 15, tw = kTw[f], th = kTh[f];
	if (!tw) return white;
	const uint32_t tile = (ty / th) * ((x.w + tw - 1) / tw) + tx / tw;
	Entry& e = cache[(uintptr_t(x.src) / 32 * 31 + tile) & 255];
	if (e.src != x.src || e.pal != x.pal || e.fmt != x.fmt || e.tile != tile) {
		gx::decodeTexture(x.src + size_t(tile) * kBytes[f], x.fmt, tw, th, x.pal, x.palFmt, e.px);
		e.src = x.src, e.pal = x.pal, e.fmt = x.fmt, e.tile = tile;
	}
	return &e.px[((ty % th) * tw + tx % tw) * 4];
}
static void sample(const Model& M, const Tri& t, float u, float v, float texelsPerPixel, uint8_t* o) {
	o[0] = t.mat[0], o[1] = t.mat[1], o[2] = t.mat[2], o[3] = t.mat[3];
	if (t.tex < 0 || t.tex >= int(M.texs.size()) || !M.texs[size_t(t.tex)].w) return;
	const Tex* xp = &M.texs[size_t(t.tex)];
	for (float tp = texelsPerPixel * exp2f(g_lodBias); tp > 1.5f && !xp->mips.empty();) {
		// mips[0] is half size: 2+ texels per pixel takes it. Below 2 the full size is kept; size_t(lv - 1)
		// would wrap there and pick the last, 1x1 mip (the texture drawn as its average colour)
		const size_t lv = size_t(log2f(tp));
		if (lv < 1) break;
		xp = &M.texs[size_t(t.tex)].mips[lv - 1 < xp->mips.size() ? lv - 1 : xp->mips.size() - 1];
		break;
	}
	if (xp->rgba.empty() && !(xp == &M.texs[size_t(t.tex)] && xp->src)) {  // (a mip decodeTex left out: should not happen; the next coarser one kept)
		static thread_local bool told = false;
		if (!told) told = true, fprintf(stderr, "warning: a texture level left out was read (texture %d, %ux%u, format %u, %zu levels kept of %zu, %.1f texels a pixel)\n",
		                                t.tex, M.texs[size_t(t.tex)].w, M.texs[size_t(t.tex)].h, M.texs[size_t(t.tex)].fmt,
		                                size_t(std::count_if(M.texs[size_t(t.tex)].mips.begin(), M.texs[size_t(t.tex)].mips.end(), [](const Tex& m) { return !m.rgba.empty(); })),
		                                M.texs[size_t(t.tex)].mips.size(), texelsPerPixel);
		const Tex& T = M.texs[size_t(t.tex)];
		xp = &T;
		for (const Tex& m : T.mips) if (xp->rgba.empty()) xp = &m;
		if (xp->rgba.empty()) return;
	}
	const Tex& x = *xp;
	const bool fromGame = x.rgba.empty() && xp == &M.texs[size_t(t.tex)] && x.src;
	auto wrap = [](float c, uint32_t n, bool rep) {
		int i = int(floorf(c * n));
		if (rep) { i %= int(n); if (i < 0) i += int(n); }
		else i = i < 0 ? 0 : i >= int(n) ? int(n) - 1 : i;
		return uint32_t(i);
	};
	// bilinear: the four texels around the point, weighted
	const float fu = u * x.w - 0.5f, fv = v * x.h - 0.5f;
	const float bu = floorf(fu), bv = floorf(fv), au = fu - bu, av = fv - bv;
	float acc[4] = {0, 0, 0, 0};
	for (int dy = 0; dy < 2; dy++)
		for (int dx = 0; dx < 2; dx++) {
			const uint32_t ty = wrap((bv + dy + 0.5f) / x.h, x.h, x.wrapT), tx = wrap((bu + dx + 0.5f) / x.w, x.w, x.wrapS);
			const uint8_t* p = fromGame ? texelAt(x, tx, ty) : &x.rgba[(size_t(ty) * x.w + tx) * 4];
			const float wgt = (dx ? au : 1 - au) * (dy ? av : 1 - av);
			for (int k = 0; k < 4; k++) acc[k] += wgt * p[k];
		}
	for (int k = 0; k < 4; k++) o[k] = uint8_t(o[k] * acc[k] / 255.f + 0.5f);
}
// One TEV stage, 0..255 per channel. tex and ras are the stage's texel and rasterized (vertex) colour.
static void evalTev(const Tev1& T, const uint8_t* tex, const uint8_t* ras, uint8_t* out) {
	static const int kFrac[8] = {255, 223, 191, 159, 128, 96, 64, 32};  // GX_TEV_KCSEL_1 .. 1_8
	auto konst = [&](uint8_t sel, int ch) -> int {
		if (sel < 8) return kFrac[sel];
		if (sel >= 0x0C && sel <= 0x0F) return T.k[sel - 0x0C][ch < 3 ? ch : 3];
		if (sel >= 0x10 && sel <= 0x1F) return T.k[(sel - 0x10) & 3][(sel - 0x10) >> 2];  // K0_R, K1_R, .. K3_A
		return 255;
	};
	// a, b and c take a register's low 8 bits (as Dolphin does); d takes it whole, clamped here
	bool low8 = true;
	auto reg = [&](int r, int ch) { int v = T.reg[r][ch]; return low8 ? (v & 255) : v < 0 ? 0 : v > 255 ? 255 : v; };
	auto cIn = [&](uint8_t a, int ch) -> int {
		switch (a) {
		case 0: return reg(0, ch); case 1: return reg(0, 3);
		case 2: return reg(1, ch); case 3: return reg(1, 3);
		case 4: return reg(2, ch); case 5: return reg(2, 3);
		case 6: return reg(3, ch); case 7: return reg(3, 3);
		case 8: return tex[ch]; case 9: return tex[3];
		case 10: return ras[ch]; case 11: return ras[3];
		case 12: return 255; case 13: return 128;
		case 14: return konst(T.kcsel, ch);
		default: return 0;
		}
	};
	auto aIn = [&](uint8_t a) -> int {
		switch (a) {
		case 0: return reg(0, 3); case 1: return reg(1, 3); case 2: return reg(2, 3); case 3: return reg(3, 3);
		case 4: return tex[3]; case 5: return ras[3];
		case 6: return konst(T.kasel, 3);
		default: return 0;
		}
	};
	auto combine = [](int a, int b, int c, int d, uint8_t op, uint8_t bias, uint8_t scale) {
		const float l = (a * (255 - c) + b * c) / 255.f;
		float v = op == 1 ? d - l : d + l;  // (compare modes: not in map decals)
		v += bias == 1 ? 128 : bias == 2 ? -128 : 0;
		v *= scale == 1 ? 2 : scale == 2 ? 4 : scale == 3 ? 0.5f : 1;
		return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v + 0.5f);
	};
	uint8_t o[4];
	for (int ch = 0; ch < 3; ch++) {
		low8 = true;
		const int a = cIn(T.ca[0], ch), b = cIn(T.ca[1], ch), c = cIn(T.ca[2], ch);
		low8 = false;
		o[ch] = combine(a, b, c, cIn(T.ca[3], ch), T.cop, T.cbias, T.cscale);
	}
	low8 = true;
	const int a = aIn(T.aa[0]), b = aIn(T.aa[1]), c = aIn(T.aa[2]);
	low8 = false;
	o[3] = combine(a, b, c, aIn(T.aa[3]), T.aop, T.abias, T.ascale);
	memcpy(out, o, 4);
}

static thread_local float g_face = -1, g_maxEdge = 12000;
// Stretched textures fade toward their average colour: backdrop scenery lays a texture thinly (each
// triangle shows a small piece of it, unrelated to its neighbours'), which reads as a patchwork from
// above. Full fade below g_fadeLo texels per world unit, none above g_fadeHi; g_fade is the strength.
static thread_local float g_fade = 0.67f, g_fadeLo = 0.05f, g_fadeHi = 0.09f;
// fill: draw only the surfaces the face test turned away, and only where nothing was drawn
// Decodes the textures not yet decoded, each keeping the finest level any of its triangles samples at this
// scale (worked out as raster does) and one finer, to spare rounding; all levels where an alpha-tested
// surface reads the full size (see raster).
// The threads a map's work is shared out among (mapprepRun's parallel, g_strips of them; none: this one)
static MapprepParallel g_parallel = nullptr;
static int g_strips = 1;
// (MAPPREP_TIMES: the time inside the threads' shared work, by step, so the steps left on one thread show)
static MapprepParallel g_parallelRaw = nullptr;
static thread_local double g_parMs = 0;
static void timedParallel(void (*fn)(void*), void* arg, int n) {
	const auto t0 = std::chrono::steady_clock::now();
	g_parallelRaw(fn, arg, n);
	g_parMs += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1000;
}
// f(a, b) on pieces [a, b) of 0..n shared out among those threads, each piece a multiple of align long (32
// rows: no two pieces write the same word of a bit mask)
template <class F> static void forPieces(int n, int align, F&& f) {
	struct C { F* f; int n, len, count; std::atomic<int> next{0}; } c{&f, n, 0, 0};
	const int want = 4 * std::max(1, g_strips);
	c.len = align * std::max(1, (n + align * want - 1) / (align * want));
	c.count = (n + c.len - 1) / c.len;
	auto run = [](void* a) {
		C& c = *(C*)a;
		for (int k; (k = c.next++) < c.count;) (*c.f)(k * c.len, std::min(c.n, (k + 1) * c.len));
	};
	if (g_parallel && g_strips > 1 && c.count > 1) g_parallel(run, &c, g_strips);
	else run(&c);
}
static MapprepGpuHas g_gpuHas = nullptr;  // (mapprepSetGpuHas)
static void prepareTextures(Model& M, float x0, float z0, float scale) {
	std::vector<size_t> need(M.texs.size(), SIZE_MAX);
	std::vector<uint8_t> blendUse(M.texs.size(), 0);  // drawn by a blended triangle (the CPU's pass)
	auto levelOf = [&](const Tex& T, float tpp) -> size_t {
		const float tp = tpp * exp2f(g_lodBias);
		size_t nm = 0;
		for (uint32_t w = T.w, h = T.h; w > 1 || h > 1; w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1) nm++;
		if (!(tp > 1.5f) || !nm) return 0;
		const size_t lv = size_t(log2f(tp));
		return lv < 1 ? 0 : std::min(lv, nm);
	};
	for (const Tri& t : M.tris) {
		if (t.tex < 0 || t.tex >= int(M.texs.size())) continue;
		Tex& T = M.texs[size_t(t.tex)];
		if (T.decoded || !T.w) continue;
		blendUse[size_t(t.tex)] |= t.blend;
		size_t& nd = need[size_t(t.tex)];
		float tpp;
		if (t.planar > 0) tpp = float(T.w) / (t.planar * scale);
		else {
			float sx[3], sy[3];
			for (int i = 0; i < 3; i++) sx[i] = (t.v[i].p[0] - x0) * scale, sy[i] = (t.v[i].p[2] - z0) * scale;
			const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
			if (fabsf(area) < 1e-6f) continue;
			const float uvArea = fabsf((t.v[1].uv[0] - t.v[0].uv[0]) * (t.v[2].uv[1] - t.v[0].uv[1]) -
			                           (t.v[2].uv[0] - t.v[0].uv[0]) * (t.v[1].uv[1] - t.v[0].uv[1])) * T.w * T.h;
			tpp = sqrtf(uvArea / fabsf(area));
		}
		size_t L = levelOf(T, tpp);
		if (t.alphaTest) L = 0;
		nd = std::min(nd, L);
	}
	// MAPPREP_GPU=replace: a texture the GPU draws from the texture pack and no blended triangle uses is
	// read here for its average only (the fade's): its smallest levels kept, not those the CPU would draw
	static const bool kGpuReplace = getenv("MAPPREP_GPU") && strcmp(getenv("MAPPREP_GPU"), "replace") == 0;
	if (kGpuReplace && g_gpuHas)
		for (size_t k = 0; k < M.texs.size(); k++) {
			const Tex& T = M.texs[k];
			if (need[k] != SIZE_MAX && !blendUse[k] && T.src && !(T.fmt >= 8 && T.fmt <= 10) && g_gpuHas(T.src, T.srcSize, T.fmt)) need[k] = 99;
		}
	static const bool kTell = getenv("MAPPREP_TEXLEVELS") != nullptr;  // debug: what each texture keeps
	struct Job { Tex* t; size_t keepFrom; };
	std::vector<Job> jobs;
	for (size_t k = 0; k < M.texs.size(); k++)
		if (!M.texs[k].decoded && need[k] != SIZE_MAX) {  // (one no triangle draws is not decoded at all)
			if (kTell && M.texs[k].w) fprintf(stderr, "texlevel %zu %ux%u fmt %u need %zu gamemips %u\n", k, M.texs[k].w, M.texs[k].h, M.texs[k].fmt, need[k], M.texs[k].gameMips);
			jobs.push_back({&M.texs[k], need[k] > 0 ? need[k] - 1 : 0});
		}
	// each texture decoded on its own: shared out among the drawing's threads (rasterStrips's)
	struct Ctx { std::vector<Job>* jobs; std::atomic<size_t> next{0}; } c{&jobs};
	auto work = [](void* a) {
		Ctx& c = *(Ctx*)a;
		for (size_t j; (j = c.next++) < c.jobs->size();) decodeTex(*(*c.jobs)[j].t, (*c.jobs)[j].keepFrom);
	};
	if (g_parallel && g_strips > 1 && jobs.size() > 1) g_parallel(work, &c, g_strips);
	else work(&c);
}
// rows y0..y1-1 only (a strip, rasterStrips): every pixel is drawn from the triangles alone, so the strips
// draw what one pass over the whole map would. prepare: decode the textures first (a strip's threads find
// them done)
static void raster(const Model& M, Image& img, float x0, float z0, float scale, bool blendPass, bool fill = false, int y0 = 0,
                   int y1 = 1 << 30, bool prepare = true) {
	if (prepare) prepareTextures(const_cast<Model&>(M), x0, z0, scale);
	// (the debug switches, read once: getenv scans the whole environment, and this runs for every pixel)
	static const char* const kPick = getenv("MAPPREP_PICK");
	static const bool kMipAlpha = getenv("MAPPREP_MIPALPHA") != nullptr, kHeight = getenv("MAPPREP_HEIGHT") != nullptr;
	for (const Tri& t : M.tris) {
		if (t.blend != blendPass || t.hidden) continue;
		if (y0 > 0 || y1 < img.h) {  // a strip: a triangle wholly above or below its rows, before any of its setup
			const float a = (t.v[0].p[2] - z0) * scale, b = (t.v[1].p[2] - z0) * scale, c = (t.v[2].p[2] - z0) * scale;
			if (ceilf(fmaxf(a, fmaxf(b, c))) < float(y0) || floorf(fminf(a, fminf(b, c))) > float(y1 - 1)) continue;
		}
		{	// only surfaces facing up: ceilings, the sky's inside and undersides are not what a map shows
			const float ax = t.v[1].p[0] - t.v[0].p[0], ay = t.v[1].p[1] - t.v[0].p[1], az = t.v[1].p[2] - t.v[0].p[2];
			const float bx = t.v[2].p[0] - t.v[0].p[0], by = t.v[2].p[1] - t.v[0].p[1], bz = t.v[2].p[2] - t.v[0].p[2];
			const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
			const float facing = g_face * ny / (sqrtf(nx * nx + ny * ny + nz * nz) + 1e-9f);
			const bool up = g_face == 0 || (t.twoSided ? fabsf(facing) : facing) > 0.2f;
			if (up == fill) continue;
		}
		{	// the sea and the far backdrop are a few huge triangles: left out, so the background shows there
			float e = 0;
			for (int a = 0; a < 3; a++)
				for (int k = 0; k < 3; k += 2) e = fmaxf(e, fabsf(t.v[a].p[k] - t.v[(a + 1) % 3].p[k]));
			if (e > g_maxEdge) continue;
		}
		{
			const float ymax = fmaxf(t.v[0].p[1], fmaxf(t.v[1].p[1], t.v[2].p[1])), ymin = fminf(t.v[0].p[1], fminf(t.v[1].p[1], t.v[2].p[1]));
			if (ymin > g_ceil || ymax < g_floor) continue;
		}
		float sx[3], sy[3];
		for (int i = 0; i < 3; i++) sx[i] = (t.v[i].p[0] - x0) * scale, sy[i] = (t.v[i].p[2] - z0) * scale;
		const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
		if (fabsf(area) < 1e-6f) continue;
		float tpp = 0, density = 1e9f;
		if (t.tex >= 0 && t.tex < int(M.texs.size()) && M.texs[size_t(t.tex)].w) {
			const Tex& tx = M.texs[size_t(t.tex)];
			const float uvArea = fabsf((t.v[1].uv[0] - t.v[0].uv[0]) * (t.v[2].uv[1] - t.v[0].uv[1]) -
			                           (t.v[2].uv[0] - t.v[0].uv[0]) * (t.v[1].uv[1] - t.v[0].uv[1])) * tx.w * tx.h;
			tpp = sqrtf(uvArea / fabsf(area));
			// how densely the texture is laid on the surface, texels per world unit (along the surface)
			const float ax = t.v[1].p[0] - t.v[0].p[0], ay = t.v[1].p[1] - t.v[0].p[1], az = t.v[1].p[2] - t.v[0].p[2];
			const float bx = t.v[2].p[0] - t.v[0].p[0], by = t.v[2].p[1] - t.v[0].p[1], bz = t.v[2].p[2] - t.v[0].p[2];
			const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
			density = sqrtf(uvArea / (sqrtf(nx * nx + ny * ny + nz * nz) + 1e-9f));
		}
		// (laid straight down, evenly: no fade. Set for the whole triangle, not from its first pixel on: a
		// strip's first pixel is not the map's)
		if (t.planar > 0) density = 1e9f;
		int minx = int(floorf(fminf(sx[0], fminf(sx[1], sx[2])))), maxx = int(ceilf(fmaxf(sx[0], fmaxf(sx[1], sx[2]))));
		int miny = int(floorf(fminf(sy[0], fminf(sy[1], sy[2])))), maxy = int(ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2]))));
		minx = minx < 0 ? 0 : minx, miny = miny < y0 ? y0 : miny;
		maxx = maxx > img.w - 1 ? img.w - 1 : maxx, maxy = maxy > img.h - 1 ? img.h - 1 : maxy;
		if (maxy > y1 - 1) maxy = y1 - 1;
		for (int y = miny; y <= maxy; y++)
			for (int x = minx; x <= maxx; x++) {
				const float px = x + 0.5f, py = y + 0.5f;
				const float w0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) / area;
				const float w1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) / area;
				const float w2 = 1 - w0 - w1;
				if (w0 < 0 || w1 < 0 || w2 < 0) continue;
				const float height = w0 * t.v[0].p[1] + w1 * t.v[1].p[1] + w2 * t.v[2].p[1];
				const size_t i = size_t(y) * img.w + x;
				if (height < img.top[i]) continue;
				if (fill && img.rgba[i * 4 + 3]) continue;
				if (kPick) {
					int qx, qy; sscanf(kPick, "%d,%d", &qx, &qy);
					if (x == qx && y == qy) fprintf(stderr, "pick tri: %s height %.0f\n", t.tag >= 0 ? M.tags[size_t(t.tag)].c_str() : "?", height);
				}
				uint8_t c[4];
				if (t.planar > 0) {
					// straight down, mirrored so repeats meet without a seam, on the texture's right 70%: its
					// left edge is the shore's green band
					auto mirror = [](float q) { q = fmodf(fabsf(q), 2.f); return q < 1 ? q : 2 - q; };
					const float wx = w0 * t.v[0].p[0] + w1 * t.v[1].p[0] + w2 * t.v[2].p[0];
					const float wz = w0 * t.v[0].p[2] + w1 * t.v[1].p[2] + w2 * t.v[2].p[2];
					const float tw = float(M.texs[size_t(t.tex)].w);
					static const float u0 = getenv("MAPPREP_LAKEU0") ? float(atof(getenv("MAPPREP_LAKEU0"))) : 0.3f;
					sample(M, t, u0 + (1 - u0) * mirror(wx / t.planar), mirror(wz / t.planar), tw / (t.planar * scale), c);
					if (kPick) {
						int qx, qy; sscanf(kPick, "%d,%d", &qx, &qy);
						if (x == qx && y == qy) fprintf(stderr, "planar: world %.0f %.0f uv %.3f %.3f tpp %.2f per %.0f -> %02x%02x%02x\n", wx, wz,
						        u0 + (1 - u0) * mirror(wx / t.planar), mirror(wz / t.planar), tw / (t.planar * scale), t.planar, c[0], c[1], c[2]);
					}
				} else
				{
				const float su = w0 * t.v[0].uv[0] + w1 * t.v[1].uv[0] + w2 * t.v[2].uv[0];
				const float sv = w0 * t.v[0].uv[1] + w1 * t.v[1].uv[1] + w2 * t.v[2].uv[1];
				sample(M, t, su, sv, tpp, c);
				// Alpha-tested lattices (coaster track, grates): a small mip averages the bars and the gaps,
				// its alpha falls under the test and the whole mesh vanishes. The test reads the full-size
				// texture instead, so the bars stay (thin, as from far away), coloured from the mip.
				if (t.alphaTest && tpp > 1.5f && !kMipAlpha) {
					uint8_t full[4];
					sample(M, t, su, sv, 1.f, full);
					c[3] = full[3];
				}
				}
				const float fixedFade = t.tex >= 0 && t.tex < int(M.texs.size()) ? M.texs[size_t(t.tex)].fade : -1;
				if (fixedFade >= 0 || (density < g_fadeHi && g_fade > 0)) {
					float f = (g_fadeHi - density) / (g_fadeHi - g_fadeLo);
					f = (f > 1 ? 1 : f) * g_fade;
					if (fixedFade >= 0) f = fmaxf(f, fixedFade);
					uint8_t avg[4];
					sample(M, t, 0, 0, 1e9f, avg);  // the smallest mip: the texture's average
					for (int k = 0; k < 4; k++) c[k] = uint8_t(c[k] + (avg[k] - c[k]) * f + 0.5f);
				}
				uint8_t vc[4];
				for (int k = 0; k < 4; k++) vc[k] = uint8_t((w0 * t.v[0].c[k] + w1 * t.v[1].c[k] + w2 * t.v[2].c[k]) + 0.5f);
				if (t.flatShade) memcpy(vc, t.flatVc, 4);
				if (t.tev >= 0 && kPick) {
					int px2, py2; sscanf(kPick, "%d,%d", &px2, &py2);
					const Tev1& T = M.tevs[size_t(t.tev)];
					if (x == px2 && y == py2) fprintf(stderr, "tev texel %02x%02x%02x%02x A0 %d PREV %d fmt tex %d %ux%u\n", c[0], c[1], c[2], c[3], T.reg[1][3], T.reg[0][3], t.tex, M.texs[size_t(t.tex)].w, M.texs[size_t(t.tex)].h);
				}
				if (t.tev >= 0) {
					const Tev1& T = M.tevs[size_t(t.tev)];
					uint8_t ras[4];
					for (int k = 0; k < 4; k++) ras[k] = T.rasVtx[k == 3] ? vc[k] : T.matCol[k];
					evalTev(T, c, ras, c);
				}
				else for (int k = 0; k < 4; k++) c[k] = uint8_t(c[k] * vc[k] / 255);
				if (t.alphaTest && c[3] < 128) continue;
				if (kHeight) {  // debug: grey by height, red where the triangle is a blended one
					const float hn = (height + 1000.f) / 4000.f;
					const uint8_t g = uint8_t(hn < 0 ? 0 : hn > 1 ? 255 : hn * 255);
					c[0] = t.blend ? 255 : g, c[1] = g, c[2] = g, c[3] = 255;
				}
				uint8_t* o = &img.rgba[i * 4];
				if (static int pk[2] = {-1, -1}; kPick) {
					if (pk[0] < 0) sscanf(kPick, "%d,%d", &pk[0], &pk[1]);
					if (x == pk[0] && y == pk[1])
						fprintf(stderr, "pick %s%s h %.0f c %02x%02x%02x%02x vc %02x%02x%02x%02x: %s\n", blendPass ? "blend" : "opaque", fill ? " fill" : "",
						        height, c[0], c[1], c[2], c[3], vc[0], vc[1], vc[2], vc[3], t.tag >= 0 ? M.tags[size_t(t.tag)].c_str() : "?");
					if (x == pk[0] && y == pk[1])
						fprintf(stderr, "   texels per pixel %.2f, texels per unit %.4f\n", tpp, density);
					if (x == pk[0] && y == pk[1])
						for (int a = 0; a < 3; a++) fprintf(stderr, "   v%d pos %.0f %.0f %.0f uv %.3f %.3f\n", a, t.v[a].p[0], t.v[a].p[1], t.v[a].p[2], t.v[a].uv[0], t.v[a].uv[1]);
				}
				if (blendPass && o[3]) {
					// GX blend factors, 0..255. Factor 2/3 is the other side's colour: as the source's factor
					// it means the destination's colour, as the destination's it means the source's.
					auto factor = [&](uint8_t f, int k, bool forSrc) -> int {
						switch (f) {
						case 0: return 0;
						case 1: return 255;
						case 2: return forSrc ? o[k] : c[k];
						case 3: return 255 - (forSrc ? o[k] : c[k]);
						case 4: return c[3];
						case 5: return 255 - c[3];
						case 6: return o[3];
						default: return 255 - o[3];
						}
					};
					for (int k = 0; k < 3; k++) {
						int v;
						if (t.bType == 3) v = o[k] - c[k];  // subtract
						else v = (c[k] * factor(t.bSrc, k, true) + o[k] * factor(t.bDst, k, false)) / 255;
						o[k] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
					}
				} else {
					memcpy(o, c, 3);
					o[3] = 255;
					img.top[i] = height;
					if (!img.tag.empty()) img.tag[i] = int16_t(t.tag);
				}
			}
	}
}

// The map's drawing shared out among the threads (mapprepRun's, g_strips of them), a strip of rows each:
// the map's memory once, not once a thread. Strips are taken in turn from a counter, several a thread, as
// some rows hold far more of the stage than others.
static void rasterStrips(const Model& M, Image& img, float x0, float z0, float scale, bool blendPass, bool fill = false) {
	prepareTextures(const_cast<Model&>(M), x0, z0, scale);
	if (!g_parallel || g_strips < 2 || img.h < 64) return raster(M, img, x0, z0, scale, blendPass, fill, 0, 1 << 30, false);
	struct Ctx {
		const Model* M;
		Image* img;
		float x0, z0, scale;
		bool blendPass, fill;
		int rows, n;
		std::atomic<int> next{0};
		float set[9];  // the stage's settings the drawing reads (thread_local: the strips' threads take them on)
	} c{&M, &img, x0, z0, scale, blendPass, fill, 0, 0, {}, {g_ceil, g_floor, g_face, g_maxEdge, g_fade, g_fadeLo, g_fadeHi, g_lodBias, g_repeatyFade}};
	c.n = g_strips * 4, c.rows = (img.h + c.n - 1) / c.n;
	g_parallel([](void* a) {
		Ctx& c = *(Ctx*)a;
		g_ceil = c.set[0], g_floor = c.set[1], g_face = c.set[2], g_maxEdge = c.set[3], g_fade = c.set[4], g_fadeLo = c.set[5];
		g_fadeHi = c.set[6], g_lodBias = c.set[7], g_repeatyFade = c.set[8];
		for (int k; (k = c.next++) < c.n;)
			raster(*c.M, *c.img, c.x0, c.z0, c.scale, c.blendPass, c.fill, k * c.rows, (k + 1) * c.rows, false);
	}, &c, g_strips);
}

// The maps' drawing on the console's GPU (mapgpu_3ds.cpp), a proof of concept (MAPPREP_GPU): the solid
// surfaces the CPU has just drawn (raster's first pass) drawn again there, and the two compared tile by
// tile. The first version draws texture x material colour x vertex colour with the alpha test and the
// mips; the GX combiners, the fade toward a texture's average and the full-size alpha for thin meshes are
// left to the CPU, so the comparison shows where they matter.
static MapprepGpuDraw g_gpuDraw = nullptr;
static bool g_gpuFill = false;  // the GPU draws the fill pass too (replace mode)
void mapprepSetGpuHas(MapprepGpuHas has) { g_gpuHas = has; }
void mapprepSetGpuDraw(MapprepGpuDraw draw) { g_gpuDraw = draw; }
static void gpuCompare(const Model& M, Image& img, float x0, float z0, float scale, const char* label, uint32_t cpuMs, bool replace) {
	// the triangles raster's solid pass draws (its tests, in its order), sorted by texture, fade and alpha test
	BigVec<uint64_t> order;
	std::vector<uint8_t> finest(M.texs.size(), 255);  // per texture: the finest level any of its triangles takes
	BigVec<uint8_t> fadeOf(M.tris.size(), 0);  // (each triangle's fade, in 16ths, as raster works it out)
	size_t fadeTris = 0;
	for (size_t k = 0; k < M.tris.size(); k++) {
		const Tri& t = M.tris[k];
		if (t.blend || t.hidden) continue;
		const float ax = t.v[1].p[0] - t.v[0].p[0], ay = t.v[1].p[1] - t.v[0].p[1], az = t.v[1].p[2] - t.v[0].p[2];
		const float bx = t.v[2].p[0] - t.v[0].p[0], by = t.v[2].p[1] - t.v[0].p[1], bz = t.v[2].p[2] - t.v[0].p[2];
		const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
		const float facing = g_face * ny / (sqrtf(nx * nx + ny * ny + nz * nz) + 1e-9f);
		// (up: the solid pass; the rest: the fill pass, drawn after it into what it left empty)
		const bool fillTri = !(g_face == 0 || (t.twoSided ? fabsf(facing) : facing) > 0.2f);
		if (fillTri && !g_gpuFill) continue;
		float e = 0;
		for (int a = 0; a < 3; a++)
			for (int q = 0; q < 3; q += 2) e = fmaxf(e, fabsf(t.v[a].p[q] - t.v[(a + 1) % 3].p[q]));
		if (e > g_maxEdge) continue;
		const float ymax = fmaxf(t.v[0].p[1], fmaxf(t.v[1].p[1], t.v[2].p[1])), ymin = fminf(t.v[0].p[1], fminf(t.v[1].p[1], t.v[2].p[1]));
		if (ymin > g_ceil || ymax < g_floor) continue;
		float sx[3], sy[3];
		for (int i = 0; i < 3; i++) sx[i] = (t.v[i].p[0] - x0) * scale, sy[i] = (t.v[i].p[2] - z0) * scale;
		if (fabsf((sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0])) < 1e-6f) continue;
		const int tex = t.tex >= 0 && t.tex < int(M.texs.size()) && M.texs[size_t(t.tex)].w ? t.tex : -1;
		if (tex >= 0) {  // the level raster samples this triangle at (sample's rule); planar ones read per pixel
			const Tex& tx = M.texs[size_t(tex)];
			const float sArea = fabsf((sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]));
			const float uvA = fabsf((t.v[1].uv[0] - t.v[0].uv[0]) * (t.v[2].uv[1] - t.v[0].uv[1]) -
			                        (t.v[2].uv[0] - t.v[0].uv[0]) * (t.v[1].uv[1] - t.v[0].uv[1])) * tx.w * tx.h;
			const float tp = t.planar > 0 ? 0.f : sqrtf(uvA / sArea) * exp2f(g_lodBias);
			uint32_t lv = tp >= 2.f ? uint32_t(log2f(tp)) : 0;
			if (lv > 15) lv = 15;  // (not against tx.mips: those are made only when the texture is first read)
			// (from straight above, the GPU's level at each pixel is the triangle's: the same one)
			if (lv < finest[size_t(tex)]) finest[size_t(tex)] = uint8_t(lv > 254 ? 254 : lv);
		}
		uint32_t fq = 0;
		if (tex >= 0 && t.planar <= 0) {  // the fade toward the texture's average (raster's rule)
			const Tex& tx = M.texs[size_t(tex)];
			const float uvArea = fabsf((t.v[1].uv[0] - t.v[0].uv[0]) * (t.v[2].uv[1] - t.v[0].uv[1]) -
			                           (t.v[2].uv[0] - t.v[0].uv[0]) * (t.v[1].uv[1] - t.v[0].uv[1])) * tx.w * tx.h;
			const float density = sqrtf(uvArea / (sqrtf(nx * nx + ny * ny + nz * nz) + 1e-9f));
			if (tx.fade >= 0 || (density < g_fadeHi && g_fade > 0)) {
				float f = (g_fadeHi - density) / (g_fadeHi - g_fadeLo);
				f = (f > 1 ? 1 : f) * g_fade;
				if (tx.fade >= 0) f = fmaxf(f, tx.fade);
				fq = uint32_t(fminf(16.f, fmaxf(0.f, f * 16.f + 0.5f)));
				fadeTris += fq > 0;
			}
		}
		fadeOf[k] = uint8_t(fq);
		order.push_back(uint64_t((fillTri ? 1u << 30 : 0u) | (uint32_t(tex + 1) * 17 + fq) << 1 | (t.alphaTest ? 1 : 0)) << 32 | k);
	}
	if (order.empty()) return;
	std::sort(order.begin(), order.end());
	BigVec<MapGpuVert> verts(order.size() * 3);
	BigVec<uint16_t> triTag(order.size());
	std::vector<MapGpuBatch> batches;
	float hLo = 1e30f, hHi = -1e30f;
	uint32_t lastKey = UINT32_MAX;
	for (size_t n = 0; n < order.size(); n++) {
		const uint32_t key = uint32_t(order[n] >> 32);
		const size_t k = size_t(uint32_t(order[n]));
		const Tri& t = M.tris[k];
		if (key != lastKey)
			batches.push_back({int(((key & ~(1u << 30)) >> 1) / 17) - 1, bool(key & 1), uint8_t((fadeOf[k] * 255 + 8) / 16), uint32_t(n * 3), 0,
			                   bool(key >> 30 & 1)}), lastKey = key;
		batches.back().count += 3;
		triTag[n] = t.tag < 0 ? 0xFFFF : uint16_t(t.tag);
		for (int i = 0; i < 3; i++) {
			MapGpuVert& v = verts[n * 3 + size_t(i)];
			v.x = (t.v[i].p[0] - x0) * scale, v.y = (t.v[i].p[2] - z0) * scale, v.z = t.v[i].p[1];
			v.u = t.v[i].uv[0], v.v = t.v[i].uv[1];
			const uint8_t* vc = t.flatShade ? t.flatVc : t.v[i].c;
			for (int c = 0; c < 4; c++) v.c[c] = uint8_t((vc[c] * t.mat[c] + 127) / 255);
			hLo = fminf(hLo, v.z), hHi = fmaxf(hHi, v.z);
		}
	}
	BigVec<uint8_t>().swap(fadeOf);
	const float pad = fmaxf(1.f, 0.01f * (hHi - hLo));
	hLo -= pad, hHi += pad;
	// the textures: the finest level decoded and the coarser ones after it; for an alpha-tested one, its full
	// size too (read from the game data where decodeTex left it there); and its average
	std::vector<MapGpuTex> texs(M.texs.size(), MapGpuTex{nullptr, 0, true, true, nullptr, {255, 255, 255, 255}, nullptr, 0, 0, 0, false});
	std::vector<std::array<size_t, 3>> span(M.texs.size(), {0, 0, SIZE_MAX});  // first level, levels, full size's level
	BigVec<MapGpuLevel> levels;
	std::vector<BigVec<uint8_t>> made;
	std::vector<uint8_t> used(M.texs.size(), 0);  // bit 0 drawn, bit 1 alpha-tested
	for (const MapGpuBatch& b : batches)
		if (b.tex >= 0) used[size_t(b.tex)] |= 1 | (b.alphaTest ? 2 : 0);
	auto fullSize = [&](const Tex& T) -> bool {  // the full size from the game data, decoded here
		if (!T.src) return false;
		made.emplace_back(size_t(T.w) * T.h * 4);
		for (uint32_t y = 0; y < T.h; y++)
			for (uint32_t x = 0; x < T.w; x++) memcpy(&made.back()[(size_t(y) * T.w + x) * 4], texelAt(T, x, y), 4);
		levels.push_back({made.back().data(), T.w, T.h});
		return true;
	};
	for (size_t k = 0; k < M.texs.size(); k++) {
		if (!used[k]) continue;
		const Tex& T = M.texs[k];
		span[k][0] = levels.size();
		texs[k].wrapS = T.wrapS, texs[k].wrapT = T.wrapT;
		{
			Tri white{};
			white.tex = int(k);
			memset(white.mat, 255, 4);
			sample(M, white, 0, 0, 1e9f, texs[k].avg);  // (raster's average: the smallest mip)
		}
		// in the pack: drawn from its ready-made 3DS form, nothing built here (palette ones are not in it)
		if (g_gpuHas && T.src && !(T.fmt >= 8 && T.fmt <= 10) && g_gpuHas(T.src, T.srcSize, T.fmt)) {
			texs[k].gx = T.src, texs[k].gxBytes = T.srcSize, texs[k].gxFmt = T.fmt, texs[k].finest = finest[k] == 255 ? 0 : finest[k];
			texs[k].alphaTested = (used[k] & 2) != 0;
			continue;
		}
		bool anyMip = false;
		for (const Tex& m : T.mips) anyMip |= !m.rgba.empty();
		// only the levels the map takes: those finer than any triangle's are left off the GPU (its base level
		// then coarser, the GPU works its level out against that, so it picks the same one)
		const size_t skip = finest[k] == 255 ? 0 : finest[k];  // (0: the full size; i: mips[i - 1])
		if (skip == 0) {
			if (!T.rgba.empty()) levels.push_back({T.rgba.data(), T.w, T.h}), span[k][2] = span[k][0];
			else if (!anyMip && fullSize(T)) span[k][2] = span[k][0];
		}
		for (size_t i = skip ? skip - 1 : 0; i < T.mips.size(); i++)
			if (!T.mips[i].rgba.empty()) levels.push_back({T.mips[i].rgba.data(), T.mips[i].w, T.mips[i].h});
		if (levels.size() == span[k][0]) {  // nothing coarser decoded: the full size after all
			if (!T.rgba.empty()) levels.push_back({T.rgba.data(), T.w, T.h}), span[k][2] = span[k][0];
			else if (fullSize(T)) span[k][2] = span[k][0];
		}
		span[k][1] = levels.size() - span[k][0];
		if ((used[k] & 2) && span[k][2] == SIZE_MAX) {  // alpha-tested, its full size not kept: read for the test
			const size_t at = levels.size();
			if (fullSize(T)) span[k][2] = at;
		}
	}
	size_t nTex = 0;
	for (size_t k = 0; k < M.texs.size(); k++) {
		nTex += texs[k].gx != nullptr;
		if (!span[k][1]) continue;
		texs[k].levels = &levels[span[k][0]], texs[k].nLevels = uint32_t(span[k][1]), nTex++;
		if ((used[k] & 2) && span[k][2] != SIZE_MAX) texs[k].full = &levels[span[k][2]];
	}
	// Replacing: the tiles go into the map's colour, heights and materials as raster's pass would leave them.
	// Comparing: against what raster drew, tile by tile; and for MAPPREP_GPUDUMP's map, both pictures.
	struct Cmp {
		Image* img;
		bool replace;
		FILE* dump;  // the GPU's picture, written tile by tile into a PPM made full size first
		long dumpAt;
		size_t both = 0, cpuOnly = 0, gpuOnly = 0, over32 = 0, tagOff = 0, tagBad = 0;
		size_t nTags = 0;
		double colour = 0, height = 0;
		float hLo = 0, hHi = 0;
	} cmp{&img, replace, nullptr, 0};
	cmp.nTags = M.tags.size(), cmp.hLo = hLo, cmp.hHi = hHi;
	const char* dumpOf = getenv("MAPPREP_GPUDUMP");
	const bool dumping = dumpOf && strcmp(dumpOf, label) == 0 && !replace;
	const std::string dumpDir = getenv("MAPPREP_GPUDUMPDIR") ? getenv("MAPPREP_GPUDUMPDIR") : ".";
	if (dumping && (cmp.dump = fopen((dumpDir + "/" + label + "-gpu.ppm").c_str(), "wb"))) {
		fprintf(cmp.dump, "P6\n%d %d\n255\n", img.w, img.h);
		cmp.dumpAt = ftell(cmp.dump);
		std::vector<uint8_t> zero(size_t(img.w) * 3, 0);
		for (int y = 0; y < img.h; y++) fwrite(zero.data(), 1, zero.size(), cmp.dump);
	}
	MapGpuJob J{verts.data(), texs.data(), batches.data(), uint32_t(texs.size()), uint32_t(batches.size()), img.w, img.h, hLo, hHi,
	            g_lodBias, replace ? nullptr : img.rgba.data(), img.tag.empty() ? nullptr : triTag.data(), nullptr, &cmp};
	J.tile = [](void* u, int tx, int ty, int tw, int th, const uint8_t* rgba, const float* height, const uint16_t* tag) {
		Cmp& c = *(Cmp*)u;
		Image& im = *c.img;
		for (int y = 0; y < th; y++)
			for (int x = 0; x < tw; x++) {
				const size_t i = size_t(ty + y) * im.w + tx + x, g = size_t(y) * tw + x;
				const bool gpu = height[g] > -1e29f;
				if (c.replace) {
					if (!gpu) continue;
					memcpy(&im.rgba[i * 4], &rgba[g * 4], 3);
					im.rgba[i * 4 + 3] = 255, im.top[i] = height[g];
					if (tag) {  // (a material the map doesn't have would index past its tables: none, and counted)
						const bool ok = tag[g] < c.nTags;
						im.tag[i] = ok ? int16_t(tag[g]) : int16_t(-1);
						c.tagBad += !ok && tag[g] != 0xFFFF;
					}
					continue;
				}
				const bool cpu = im.rgba[i * 4 + 3] != 0;
				if (c.dump && x == 0) {  // (the tile's row into its place in the file)
					uint8_t row[3 * 512];
					for (int q = 0; q < tw && q < 512; q++) memcpy(&row[q * 3], &rgba[(g + size_t(q)) * 4], 3);
					fseek(c.dump, c.dumpAt + long(i * 3), SEEK_SET);
					fwrite(row, 1, size_t(std::min(tw, 512)) * 3, c.dump);
				}
				if (cpu != gpu) { (cpu ? c.cpuOnly : c.gpuOnly)++; continue; }
				if (!cpu) continue;
				int worst = 0;
				for (int k = 0; k < 3; k++) {
					const int d = abs(int(im.rgba[i * 4 + k]) - int(rgba[g * 4 + k]));
					c.colour += d, worst = std::max(worst, d);
				}
				c.over32 += worst > 32;
				c.height += fabsf(im.top[i] - height[g]);
				if (tag && !im.tag.empty()) c.tagOff += int16_t(tag[g]) != im.tag[i];
				c.both++;
			}
	};
	if (replace) {
		J.tileRaw = [](void* u, int tx, int ty, int tw, int th, const uint32_t* colour, const uint32_t* depth, int stride, const uint16_t* tag) {
			Cmp& c = *(Cmp*)u;
			Image& im = *c.img;
			const float lo = c.hLo, R = c.hHi - c.hLo;
			std::atomic<size_t> bad{0};
			forPieces(th, 1, [&](int y0, int y1) {  // (rows of the tile on the threads: each its own pixels)
				size_t b = 0;
				for (int y = y0; y < y1; y++) {
					const uint32_t* pc = colour + ptrdiff_t(y) * stride;  // (stride below 0: the rows read bottom up)
					const uint32_t* pz = depth + ptrdiff_t(y) * stride;
					const uint16_t* pt = tag ? tag + size_t(y) * tw : nullptr;
					for (int x = 0; x < tw; x++) {
						const uint32_t z = pz[x] & 0xFFFFFF;
						if (!z) continue;
						const size_t i = size_t(ty + y) * im.w + tx + x;
						const uint32_t col = pc[x];
						im.rgba[i * 4] = uint8_t(col >> 24), im.rgba[i * 4 + 1] = uint8_t(col >> 16), im.rgba[i * 4 + 2] = uint8_t(col >> 8);
						im.rgba[i * 4 + 3] = 255, im.top[i] = lo + R * float(z) * (1.f / 16777215.f);
						if (pt) {  // (a material the map doesn't have would index past its tables: none, and counted)
							const bool ok = pt[x] < c.nTags;
							im.tag[i] = ok ? int16_t(pt[x]) : int16_t(-1);
							b += !ok && pt[x] != 0xFFFF;
						}
					}
				}
				bad += b;
			});
			c.tagBad += bad;
		};
	}
	MapGpuTimes tm{};
	if (!g_gpuDraw(&J, &tm)) { fprintf(stderr, "mapgpu %s: the GPU could not draw\n", label); return; }
	if (cmp.tagBad) fprintf(stderr, "mapgpu %s: %zu pixels read back a material the map doesn't have\n", label, cmp.tagBad);
	if (replace)
		fprintf(stderr, "mapgpu %s: %zu triangles (%zu faded), %zu batches, %zu textures; GPU %u ms (textures %u, vertices %u, drawing %u, readback %u; %u tiles)\n",
		        label, order.size(), fadeTris, batches.size(), nTex, tm.upload + tm.prep + tm.draw + tm.read, tm.upload, tm.prep, tm.draw, tm.read, tm.tiles);
	else
		fprintf(stderr, "mapgpu %s: %zu triangles (%zu faded), %zu batches, %zu textures; GPU %u ms (textures %u, vertices %u, drawing %u, readback %u; "
		        "%u tiles), CPU solid pass %u ms; pixels both %zu, CPU only %zu, GPU only %zu; colour off by %.1f on average, %.1f%% by more than 32; "
		        "height off by %.1f on average; material differs at %zu\n",
		        label, order.size(), fadeTris, batches.size(), nTex, tm.upload + tm.prep + tm.draw + tm.read, tm.upload, tm.prep, tm.draw, tm.read,
		        tm.tiles, cpuMs, cmp.both, cmp.cpuOnly, cmp.gpuOnly, cmp.both ? cmp.colour / (3.0 * cmp.both) : 0.0,
		        cmp.both ? 100.0 * cmp.over32 / cmp.both : 0.0, cmp.both ? cmp.height / cmp.both : 0.0, cmp.tagOff);
	if (cmp.dump) fclose(cmp.dump);
	if (dumping) {  // the CPU's picture beside it, for looking at side by side (PPM, in the maps folder)
		const std::string path = dumpDir + "/" + label + "-cpu.ppm";
		if (FILE* f = fopen(path.c_str(), "wb")) {
			fprintf(f, "P6\n%d %d\n255\n", img.w, img.h);
			std::vector<uint8_t> row(size_t(img.w) * 3);
			for (int y = 0; y < img.h; y++) {
				for (int x = 0; x < img.w; x++) memcpy(&row[size_t(x) * 3], &img.rgba[(size_t(y) * img.w + x) * 4], 3);
				fwrite(row.data(), 1, row.size(), f);
			}
			fclose(f);
			fprintf(stderr, "mapgpu %s: wrote %s and its -gpu twin\n", label, path.c_str());
		}
	}
}

// ---------------------------------------------------------------- PNG (stored deflate: no zlib needed)
static uint32_t crc32(uint32_t crc, const uint8_t* p, size_t n) {
	static thread_local uint32_t t[256];
	if (!t[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			t[i] = c;
		}
	crc = ~crc;
	while (n--) crc = t[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return ~crc;
}
static std::vector<uint8_t> zstore(const std::vector<uint8_t>& raw) {
	std::vector<uint8_t> z{0x78, 0x01};
	uint32_t a = 1, b = 0;
	for (uint8_t c : raw) a = (a + c) % 65521, b = (b + a) % 65521;
	for (size_t i = 0; i < raw.size() || i == 0; i += 65535) {
		const size_t n = raw.size() - i < 65535 ? raw.size() - i : 65535;
		z.push_back(i + n >= raw.size() ? 1 : 0);
		z.push_back(uint8_t(n)), z.push_back(uint8_t(n >> 8)), z.push_back(uint8_t(~n)), z.push_back(uint8_t(~n >> 8));
		z.insert(z.end(), raw.begin() + i, raw.begin() + i + n);
		if (!n) break;
	}
	const uint32_t ad = b << 16 | a;
	for (int s = 24; s >= 0; s -= 8) z.push_back(uint8_t(ad >> s));
	return z;
}
static void put32(std::vector<uint8_t>& v, uint32_t x) {
	for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}
static void chunk(FILE* f, const char* type, const std::vector<uint8_t>& data) {
	std::vector<uint8_t> c;
	put32(c, uint32_t(data.size()));
	c.insert(c.end(), type, type + 4);
	c.insert(c.end(), data.begin(), data.end());
	put32(c, crc32(0, c.data() + 4, c.size() - 4));
	fwrite(c.data(), 1, c.size(), f);
}
static bool writePng(const char* path, const Image& img) {
	FILE* f = fopen(path, "wb");
	if (!f) return false;
	fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
	std::vector<uint8_t> ih;
	put32(ih, uint32_t(img.w)), put32(ih, uint32_t(img.h));
	ih.insert(ih.end(), {8, 6, 0, 0, 0});
	chunk(f, "IHDR", ih);
	std::vector<uint8_t> raw;
	for (int y = 0; y < img.h; y++) {
		raw.push_back(0);
		raw.insert(raw.end(), img.rgba.begin() + size_t(y) * img.w * 4, img.rgba.begin() + size_t(y + 1) * img.w * 4);
	}
	chunk(f, "IDAT", zstore(raw));
	chunk(f, "IEND", {});
	fclose(f);
	return true;
}

// ---------------------------------------------------------------- object key -> model, from the decomp
// MapObjInit.cpp names each map object's models (TMapObjData -> TMapObjAnimDataInfo -> TMapObjAnimData).
// Read here when the tool runs, so no copy of the game's table is kept: key (lower case) -> model file
// name (lower case, without .bmd).
#include "mapobjtable.h"
static std::map<std::string, std::string> g_objTable;  // key (lower case) -> model name
static std::map<std::string, ObjInfo> g_objInfo;  // key (lower case) -> what the table says about it
// PC (MAPPREP_OBJTABLE): the decompilation's MapObjInit.cpp, read now.
static void readObjTable(const char* path) {
	FILE* f = fopen(path, "rb");
	if (!f) return;
	std::string t;
	char buf[65536];
	for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) t.append(buf, n);
	fclose(f);
	g_objTable.clear(), g_objInfo.clear();
	mapObjTableParse(t, g_objTable, g_objInfo);
}
// The game's: the table as the build turned it into mapobj_table.inc.
static void builtInObjTable() {
#if __has_include("mapobj_table.inc")
	struct Row { const char *key, *model; bool physical, move, hold; uint32_t flags; };
	static const Row kRows[] = {
#include "mapobj_table.inc"
	};
	g_objTable.clear(), g_objInfo.clear();
	for (const Row& r : kRows) {
		if (r.model[0]) g_objTable.emplace(r.key, r.model);
		ObjInfo oi;
		oi.physical = r.physical, oi.move = r.move, oi.hold = r.hold, oi.flags = r.flags;
		g_objInfo[r.key] = oi;
	}
#endif
}

// ---------------------------------------------------------------- scene.bin placements
// A model's joint names, by joint index (JNT1's name table)
static std::vector<std::string> jointNames(const View& file) {
	std::vector<std::string> out;
	auto sec = j3dSections(file);
	const uint8_t* jnt = sec["JNT1"];
	if (!jnt) return out;
	const uint32_t nj = be16(jnt + 8);
	const uint8_t* tab = jnt + be32(jnt + 0x14);
	const uint32_t n = be16(tab);
	for (uint32_t i = 0; i < nj && i < n; i++) out.emplace_back((const char*)(tab + be16(tab + 4 + i * 4 + 2)));
	return out;
}
// The sea's goop (Ricco Harbor's and Noki Bay's, a model of its own): its triangles replaced by two over its
// extent with a texture made from its two pictures: the mask (wider than tall: where the goop lies, in its
// alpha, laid over the extent) and the goop's surface (the largest square one), repeated every kSeaGoopTile
// world units.
static const float kPackUnitsPerPixel = 17.f;  // (MAPPREP_UPP's: Petey's arena fits the bottom screen)
static void bakeSeaGoop(Model& M, size_t first, size_t texFirst) {
	// the goop's surface repeated twice as far apart as the map's live goop (mapview's kGoopTile, 160 pixels),
	// by the user's eye: its texture holds finer swirls than the live goop's, so at the same repeat it looks far
	// busier. MAPPREP_SEAGOOP_TILE (world units): another repeat, for comparing
	const float kSeaGoopTile = getenv("MAPPREP_SEAGOOP_TILE") ? float(atof(getenv("MAPPREP_SEAGOOP_TILE"))) : 2.f * 160.f * kPackUnitsPerPixel;
	float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
	int mask = -1, surf = -1;
	for (size_t i = first; i < M.tris.size(); i++) {
		const Tri& t = M.tris[i];
		for (const Vert& v : t.v)
			for (int q = 0; q < 3; q++) lo[q] = fminf(lo[q], v.p[q]), hi[q] = fmaxf(hi[q], v.p[q]);
	}
	for (size_t i = texFirst; i < M.texs.size(); i++) {  // (the model's own: loaded last)
		const Tex& t = M.texs[i];
		if (t.w == 2 * t.h) mask = int(i);
		if (t.w == t.h && (surf < 0 || t.w > M.texs[size_t(surf)].w)) surf = int(i);
	}
	if (mask < 0 || surf < 0 || hi[0] <= lo[0] || hi[2] <= lo[2]) {
		fprintf(stderr, "sea goop: its pictures not found, left as it is\n");
		return;
	}
	const Tex& mt = M.texs[size_t(mask)];
	const Tex& st = M.texs[size_t(surf)];
	if (!mt.src || !st.src || !mt.w || !st.w) {
		fprintf(stderr, "sea goop: its pictures not found, left as it is\n");
		return;
	}
	// (decoded here at full size: the tool keeps only a texture's smaller levels decoded)
	std::vector<uint8_t> mrgba(size_t(mt.w) * mt.h * 4), srgba(size_t(st.w) * st.h * 4);
	gx::decodeTexture(mt.src, mt.fmt, mt.w, mt.h, mt.pal, mt.palFmt, mrgba.data());
	gx::decodeTexture(st.src, st.fmt, st.w, st.h, st.pal, st.palFmt, srgba.data());
	Tex out;
	out.w = 1024, out.h = 512, out.fmt = 6, out.wrapS = out.wrapT = false;
	out.rgba.resize(size_t(out.w) * out.h * 4);
	for (uint32_t y = 0; y < out.h; y++)
		for (uint32_t x = 0; x < out.w; x++) {
			const float u = (x + 0.5f) / out.w, v = (y + 0.5f) / out.h;
			const float wx = lo[0] + u * (hi[0] - lo[0]), wz = lo[2] + v * (hi[2] - lo[2]);
			// the mask read between its pixels (bilinear), so the alpha test's cut gives round edges, not its squares
			const float fx = fmaxf(0.f, u * mt.w - 0.5f), fy = fmaxf(0.f, v * mt.h - 0.5f);
			const uint32_t mx = std::min(mt.w - 1, uint32_t(fx)), my = std::min(mt.h - 1, uint32_t(fy));
			const uint32_t mx1 = std::min(mt.w - 1, mx + 1), my1 = std::min(mt.h - 1, my + 1);
			const float ax = fx - float(mx), ay = fy - float(my);
			auto ma = [&](uint32_t x, uint32_t y) { return float(mrgba[(size_t(y) * mt.w + x) * 4 + 3]); };
			const float alpha = (ma(mx, my) * (1 - ax) + ma(mx1, my) * ax) * (1 - ay) + (ma(mx, my1) * (1 - ax) + ma(mx1, my1) * ax) * ay;
			float sx = fmodf(wx / kSeaGoopTile, 1.f), sz = fmodf(wz / kSeaGoopTile, 1.f);
			if (sx < 0) sx += 1.f;
			if (sz < 0) sz += 1.f;
			const uint32_t tx = std::min(st.w - 1, uint32_t(sx * st.w)), ty = std::min(st.h - 1, uint32_t(sz * st.h));
			uint8_t* o = &out.rgba[(size_t(y) * out.w + x) * 4];
			const uint8_t* c = &srgba[(size_t(ty) * st.w + tx) * 4];
			o[0] = c[0], o[1] = c[1], o[2] = c[2], o[3] = uint8_t(alpha + 0.5f);
		}
	out.decoded = true;
	makeMips(out);  // (its smaller levels for the map's scale, as decodeTex gives a texture)
	const int ti = int(M.texs.size());
	M.texs.push_back(std::move(out));
	Tri base = M.tris[first];
	M.tris.resize(first);
	base.tex = ti, base.blend = false, base.alphaTest = true, base.planar = 0, base.twoSided = true;
	base.tev = -1, base.seeThrough = false, base.flatShade = false;  // (drawn plainly: its own picture, no combiner of the model's)
	base.hidden = true, base.over = true;  // (over the water's colour, which would otherwise paint the sea over it)
	for (int k = 0; k < 4; k++) base.mat[k] = 255;
	// in cells of at most 500 units: the map leaves out triangles longer than its limit (the sea's own)
	const float y = hi[1];
	const int nx = std::max(1, int(ceilf((hi[0] - lo[0]) / 500.f))), nz = std::max(1, int(ceilf((hi[2] - lo[2]) / 500.f)));
	auto corner = [&](int i, int j, Vert& v) {
		const float u = float(i) / nx, w = float(j) / nz;
		v.p[0] = lo[0] + u * (hi[0] - lo[0]), v.p[1] = y, v.p[2] = lo[2] + w * (hi[2] - lo[2]);
		v.c[0] = v.c[1] = v.c[2] = v.c[3] = 255;
		v.uv[0] = u, v.uv[1] = w;
	};
	for (int j = 0; j < nz; j++)
		for (int i = 0; i < nx; i++) {
			Tri a = base, b = base;
			corner(i, j, a.v[0]), corner(i + 1, j, a.v[1]), corner(i + 1, j + 1, a.v[2]);
			corner(i, j, b.v[0]), corner(i + 1, j + 1, b.v[1]), corner(i, j + 1, b.v[2]);
			M.tris.push_back(a), M.tris.push_back(b);
		}
	fprintf(stderr, "sea goop: baked over x %.0f..%.0f, z %.0f..%.0f\n", lo[0], hi[0], lo[2], hi[2]);
}
struct Placed {
	std::string type, key, rail;  // rail: the path a rail object follows ("(null)" or empty: none)
	float pos[3], rot[3], scl[3];
	// a wooden or Yoshi-egg block's colour, its model's TEVREG0 tint (TWoodBlock::load): red, green and blue as
	// the last three s32 of the object's data (after a float of the lift's); 0xFFFFFF: none
	uint32_t tint = 0xFFFFFF;
};
// What the map marks with icons or leaves out: pickups, characters, enemies, effects.
// Objects that move around (not only spin or sway in place): left out of the map picture and drawn by
// the game as sprites at their live positions. Class names from the scene file.
static thread_local const char* g_stage = "";
static thread_local const char* g_layerArg = nullptr;  // the layer to make (MAPPREP_LAYER, or the driver's)
// The nearest colour ETC1 stores exactly in a block of one colour (a base, 4 or 5 bits a channel, plus one of
// its intensity table's steps, the same for all three channels). A flat background that is not: the blocks
// of it alone keep the colour exactly (stored as their colour), the blocks it shares with the stage come out
// a little off, so every block that touches the stage stood out as a box of another shade around it.
static uint32_t etc1Exact(uint32_t rgb) {
	// the colour exactly as the pack's own encoder gives back a block of it (one 8 x 8 tile, decoded)
	uint8_t px[8 * 8 * 4], tile[32];
	for (int i = 0; i < 64; i++) px[i * 4] = uint8_t(rgb >> 16), px[i * 4 + 1] = uint8_t(rgb >> 8), px[i * 4 + 2] = uint8_t(rgb), px[i * 4 + 3] = 255;
	const Etc1Effort fast = ETC1_EFFORT_FAST;
	etc1_encode_tex(tile, 8, 8, px, 0, &fast);
	uint64_t w = 0;
	memcpy(&w, tile, 8);
	const uint32_t hi = uint32_t(w >> 32), lo = uint32_t(w);
	static const int kStep[8][2] = {{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183}};
	int c[3];
	const int table = int(hi >> 5 & 7);  // (the first half's: the texel decoded is in it)
	if (hi >> 1 & 1)
		for (int k = 0; k < 3; k++) { const int v = int(hi >> (27 - k * 8) & 31); c[k] = v << 3 | v >> 2; }
	else
		for (int k = 0; k < 3; k++) c[k] = int(hi >> (28 - k * 8) & 15) * 17;
	const int idx = int((lo >> 16 & 1) << 1 | (lo & 1));
	const int m = idx == 0 ? kStep[table][0] : idx == 1 ? kStep[table][1] : idx == 2 ? -kStep[table][0] : -kStep[table][1];
	uint32_t out = 0;
	for (int k = 0; k < 3; k++) out = out << 8 | uint32_t(std::min(255, std::max(0, c[k] + m)));
	return out;
}
static bool isMover(const std::string& t, const std::string& rail, const std::string& key) {
	// the spinning cubes and the arrow-shaped blocks that fall away move wherever they appear
	if (t.find("EXRollCube") != std::string::npos || key == "WoodBlockTriangle") return true;
	// a lift with no rail stands still: on Corona Mountain they are the rock formations in the lava
	if (t.find("NormalLift") != std::string::npos && (rail.empty() || rail == "(null)")) return false;
	// rail blocks ride their rail (with none they stand still)
	if (t.find("RailBlock") != std::string::npos) return !(rail.empty() || rail == "(null)");
	// (by the user's eye) the wooden blocks of two secret stages: they slide (coro_ex1), or darken, vanish and come
	// back (coro_ex4); elsewhere they stand still (palms grow on them)
	if (t.find("WoodBlock") != std::string::npos && g_stage && (strcmp(g_stage, "coro_ex1") == 0 || strcmp(g_stage, "coro_ex4") == 0))
		return true;
	// the Yoshi-egg blocks move, turn, change colour and vanish; sand blocks erode away and come back
	static const char* const movers[] = {"LeafBoat", "MuddyBoat", "Viking", "RideCloud", "BiaTurnBridge", "RiccoLog", "NormalLift", "RollBlock", "Lift",
	                                     "YoshiBlock", "SandBlock",
	                                     // (by the user's choice) not moving, but drawn as sprites so a mover can pass
	                                     // under them (a tree's crown over a platform) or they come and go: trees, nails,
	                                     // the blocks broken by a ground pound or the Rocket Nozzle, and the crates that
	                                     // break (which stand where changes from episode to episode)
	                                     "Palm", "BananaTree", "MapObjTree", "MapObjNail", "SuperHipDropBlock", "WoodBox",
	                                     // manholes: flipped over by a ground pound, so drawn live with a picture of
	                                     // each side (see the sprites' "~under")
	                                     "Manhole",
	                                     // (by the user's choice) Pianta Village: the hanging bridge's boards (made by
	                                     // code; they sway and sag), the swings, and the chain-link panels that turn
	                                     "HangingBridgeBoard", "SwingBoard", "FenceRevolve"};
	for (const char* k : movers)
		if (t.find(k) != std::string::npos) return true;
	// (by the user's choice) Hotel Delfino's Boos: drawn live there, only those the juice turns into blocks (the
	// pink ones, BoxTelesa) and the vents' ones Yoshi eats: the others give away where they hide (some as coins);
	// enemies elsewhere are not on the map
	if (t == "BoxTelesa" || t == "DebuTelesa") return g_stage && strncmp(g_stage, "delfino", 7) == 0;
	// (by the user's choice) Pianta Village's burning Chain Chomps: drawn live there
	if (t == "FireWanwan" || t == "BossWanwan") return g_stage && strncmp(g_stage, "monte", 5) == 0;
	// a chili pepper (no marker of its own): a sprite, where the fruits are marked and left out
	if (t == "ResetFruit" && key == "RedPepper") return true;
	// (by the user's choice) Ricco Harbor's stack of coloured cargo boxes at the end of the pier: a sprite
	if (key == "container") return true;
	return false;
}
static bool skipType(const std::string& t) {
	static const char* const skip[] = {"Coin", "CoinBlue", "CoinRed", "FlowerCoin", "Shine", "NPC", "Manager", "Light", "Area",
	                                   "Camera", "Sound", "Effect", "Butterfly", "AnimalMew", "Amenbo", "Pakkun", "Sambo",
	                                   "Mario", "Sky", "Sun", "Pollution", "Shimmer", "BalloonHelp", "Strategy", "Mirror",
	                                   // invisible: triggers, walls, spray and sound points; grass is drawn by code
	                                   "HitHideObj", "ChangeStage", "TopOfCorona", "WaterRecover", "WaterSpray", "AirWall",
	                                   "SoundObj", "GrassGroup", "Reflect", "SeaIndirect",
	                                   // secrets: pictures that appear only when sprayed (Plaza's Shine by the lighthouse)
	                                   "PictureHideObj", "HideObjPicture",
	                                   // Gelato's sand shapes that rise when sprayed
	                                   "SandBomb",
	                                   // the sand blocks of one secret stage, which form a bird that flies around
	                                   "SandBird",
	                                   // Noki's waterfall (episode 2 on): its colour comes from an animation not
	                                   // played here, so it drew grey; from above it is a thin sheet
	                                   "MareFall",
	                                   // breakable crates (Plaza's box room, and elsewhere): which stand where changes from
	                                   // episode to episode, so no map shows them
	                                   "WoodBox",
	                                   // (by the user's choice) 1-ups: neither in the map picture nor drawn as movers
	                                   "Mushroom1up",
	                                   // Gelato's grey sand castle (by the user's eye: not for the map)
	                                   "SandCastle",
	                                   // marked on the map (markers), so left out of its picture: nozzle boxes, fruits
	                                   // (a chili pepper is a mover), Yoshi eggs
	                                   "NozzleBox", "ResetFruit", "EggYoshi",
	                                   // Boos: movers in Hotel Delfino (isMover), nowhere else on the map
	                                   "Telesa",
	                                   // burning Chain Chomps: movers in Pianta Village (isMover), nowhere else
	                                   "FireWanwan", "BossWanwan"};
	for (const char* k : skip)
		if (t.find(k) != std::string::npos) return true;
	return false;
}
static void scanScene(const View& d, std::vector<Placed>& out) {
	std::function<void(size_t, size_t, int)> walk = [&](size_t at, size_t end, int depth) {
		for (int guard = 0; at + 8 <= end && guard < 100000 && depth < 16; guard++) {
			const uint32_t size = be32(&d[at]);
			if (size < 8 || at + size > end) return;
			size_t q = at + 6;
			const uint16_t l1 = be16(&d[q]);
			const std::string type((const char*)&d[q + 2], l1);
			q += 2 + l1 + 2;
			q += 2 + be16(&d[q]);  // the object's own name
			const size_t nodeEnd = at + size;
			bool group = false;
			// (a group's child list follows a few fields: IdxGroup has more of them than the others)
			for (size_t g = q; g <= q + 16 && g + 4 + 10 <= nodeEnd; g += 4) {
				const uint32_t n = be32(&d[g]), cs = be32(&d[g + 4]);
				// IdxGroup's index field can look like a count too: take the offset whose n children,
				// chained by their sizes, end exactly at the group's end
				bool chain = n > 0 && n < 5000 && cs >= 10 && g + 4 + cs <= nodeEnd && d[g + 4 + 8] >= 'A' && d[g + 4 + 8] <= 'Z';
				for (size_t c = g + 4, k = 0; chain && k < n; k++) {
					if (c + 4 > nodeEnd) { chain = false; break; }
					const uint32_t sz = be32(&d[c]);
					if (sz < 8 || c + sz > nodeEnd) chain = false;
					c += sz;
					if (k + 1 == n && c != nodeEnd) chain = false;
				}
				if (chain) {
					walk(g + 4, nodeEnd, depth + 1);
					group = true;
					break;
				}
			}
			if (!group && q + 36 <= nodeEnd) {
				Placed p;
				p.type = type;
				for (int k = 0; k < 3; k++) p.pos[k] = bef(&d[q + k * 4]), p.rot[k] = bef(&d[q + 12 + k * 4]), p.scl[k] = bef(&d[q + 24 + k * 4]);
				// then the manager's name, and for map objects two more strings, the key last
				size_t r = q + 36;
				for (int k = 0; k < 5 && r + 2 <= nodeEnd; k++) {
					const uint16_t l = be16(&d[r]);
					if (r + 2 + l > nodeEnd) break;
					if (k == 3) p.key.assign((const char*)&d[r + 2], l);
					if (k == 4) p.rail.assign((const char*)&d[r + 2], l);
					r += 2 + l;
				}
				if ((type == "WoodBlock" || type == "YoshiBlock") && r + 12 <= nodeEnd) {
					const uint8_t* c = &d[nodeEnd - 12];
					p.tint = uint32_t(be32(c) & 0xFF) << 16 | uint32_t(be32(c + 4) & 0xFF) << 8 | (be32(c + 8) & 0xFF);
				}
				// (by the user's choice) Hotel Delfino's Boos: their fourth string is a Japanese name, not a model
				// key, so the key is their model's (the Boos the juice turns into blocks, the Mario-shaped ones,
				// and the vents' ones Yoshi eats)
				if (type.find("Telesa") != std::string::npos)
					p.key = type == "MarioModokiTelesa" ? "modoki" : type == "DebuTelesa" ? "debutelesa" : "telesa";
				// (and Pianta Village's burning Chain Chomps: their model's)
				if (type == "FireWanwan") p.key = "wanwan";
				if (type == "BossWanwan") p.key = "bwanwan_body";
				bool sane = true;
				for (int k = 0; k < 3; k++) sane &= fabsf(p.pos[k]) < 1e6f && p.scl[k] > 0.001f && p.scl[k] < 1000.f;
				for (char c : p.key) sane &= c >= 0x20 && c < 0x7F;
				if (sane) out.push_back(p);
			}
			at += size;
		}
	};
	walk(0, d.size(), 0);
}

// Episodes whose map (or water mask) is within 2% of an earlier one's, at the pack's scale (pixels off by
// more than 24 in a channel): they use that one, and are not made. "none": no water mask, no water effects.
// (measured on every map, 2026-12-17)
static const struct { const char *scene, *map, *water; } kSameAs[] = {
	{"airport1", "airport0", "airport0"},
	{"bia_ex1", nullptr, "none"},
	{"bianco1", "bianco0", "bianco0"},
	{"bianco2", "bianco0", "bianco0"},
	{"bianco3", "bianco0", "bianco0"},
	{"bianco4", "bianco0", "bianco0"},
	{"bianco5", "bianco0", "bianco0"},
	{"bianco6", "bianco0", "bianco0"},
	{"bianco7", "bianco0", "bianco0"},
	{"biancoBoss", nullptr, "none"},
	{"casino0", nullptr, nullptr},
	{"casino1", "casino0", "casino0"},
	{"coro_ex0", nullptr, "none"},
	{"coro_ex1", nullptr, "none"},
	{"coro_ex2", nullptr, "none"},
	{"coro_ex4", nullptr, "none"},
	{"coro_ex5", nullptr, "none"},
	{"coro_ex6", nullptr, "none"},
	{"coronaBoss", nullptr, "none"},
	// (by the user's choice) Hotel Delfino: one set of pictures for every episode, delfino2's (its floors
	// are the fullest, all rooms open; its movers, six crates, hold the others' five), in four levels: the
	// lobby with its pool, the two floors of rooms (the top one's pool), and the vents' maze over them
	{"delfino2-l0", nullptr, nullptr},
	{"delfino2-l1", nullptr, "none"},
	{"delfino2-l2", nullptr, nullptr},
	{"delfino2-l3", nullptr, "none"},
	{"delfino0-l0", "delfino2-l0", "delfino2-l0"},
	{"delfino0-l1", "delfino2-l1", "none"},
	{"delfino0-l2", "delfino2-l2", "delfino2-l2"},
	{"delfino0-l3", "delfino2-l3", "none"},
	{"delfino1-l0", "delfino2-l0", "delfino2-l0"},
	{"delfino1-l1", "delfino2-l1", "none"},
	{"delfino1-l2", "delfino2-l2", "delfino2-l2"},
	{"delfino1-l3", "delfino2-l3", "none"},
	{"delfino3-l0", "delfino2-l0", "delfino2-l0"},
	{"delfino3-l1", "delfino2-l1", "none"},
	{"delfino3-l2", "delfino2-l2", "delfino2-l2"},
	{"delfino3-l3", "delfino2-l3", "none"},
	{"delfino4-l0", "delfino2-l0", "delfino2-l0"},
	{"delfino4-l1", "delfino2-l1", "none"},
	{"delfino4-l2", "delfino2-l2", "delfino2-l2"},
	{"delfino4-l3", "delfino2-l3", "none"},
	{"delfinoBoss", nullptr, "none"},
	{"dolpic6-l0", "dolpic5-l0", "dolpic5-l0"},
	{"dolpic7-l0", "dolpic5-l0", "dolpic5-l0"},
	{"dolpic8-l0", "dolpic5-l0", "dolpic5-l0"},
	{"dolpic10-l0", "dolpic5-l0", "dolpic5-l0"},
	{"dolpic5-l1", nullptr, "none"},
	{"dolpic6-l1", "dolpic5-l1", "none"},
	{"dolpic7-l1", "dolpic5-l1", "none"},
	{"dolpic8-l1", "dolpic5-l1", "none"},
	{"dolpic10-l1", "dolpic5-l1", "none"},
	{"dolpic5-l2", nullptr, "none"},
	{"dolpic6-l2", "dolpic5-l2", "none"},
	{"dolpic7-l2", "dolpic5-l2", "none"},
	{"dolpic8-l2", "dolpic5-l2", "none"},
	{"dolpic10-l2", "dolpic5-l2", "none"},
	{"dolpic_ex1", nullptr, "none"},
	{"dolpic_ex2", nullptr, "none"},
	{"dolpic_ex3", nullptr, "none"},
	{"dolpic_ex4", nullptr, nullptr},  // (its own water, over its floors: it stands in a void)
	{"mam_ex0", nullptr, "none"},
	{"mam_ex1", nullptr, "none"},
	{"mamma1", "mamma0", "mamma0"},
	{"mamma2", "mamma0", "mamma0"},
	{"mamma3", "mamma0", "mamma0"},
	{"mamma4", "mamma0", "mamma0"},
	{"mamma5", "mamma0", "mamma0"},
	{"mamma6", "mamma0", "mamma0"},
	{"mamma7", "mamma0", "mamma0"},
	{"mare1", nullptr, nullptr},  // (its own water: its map differs from mare0's)
	{"mare2", "mare1", "mare1"},
	{"mare3", "mare1", nullptr},
	// (mare4 on: no sea goop, which mare0 to mare3 have; within 2% of each other, measured again 2026-12-21)
	{"mare4", nullptr, "mare3"},
	{"mare5", "mare4", "mare3"},
	{"mare6", "mare4", "mare0"},
	{"mare7", "mare4", "mare3"},
	{"mareBoss", "mareUndersea", "none"},  // the same cave, less its hole (user: use the undersea map for both)
	{"mareUndersea", nullptr, "none"},
	{"mare_ex0", nullptr, "none"},
	{"monte0-l1", nullptr, "none"},  // (the level under the village: no water)
	{"monte1-l1", nullptr, "none"},
	{"monte2-l0", "monte0-l0", "monte0-l0"},
	{"monte3-l0", "monte1-l0", "monte1-l0"},
	{"monte4-l0", "monte0-l0", "monte0-l0"},
	{"monte5-l0", "monte1-l0", "monte1-l0"},
	{"monte6-l0", "monte0-l0", "monte0-l0"},
	{"monte7-l0", "monte1-l0", "monte1-l0"},
	{"monte2-l1", "monte0-l1", "none"},
	{"monte3-l1", "monte1-l1", "none"},
	{"monte4-l1", "monte0-l1", "none"},
	{"monte5-l1", "monte1-l1", "none"},
	{"monte6-l1", "monte0-l1", "none"},
	{"monte7-l1", "monte1-l1", "none"},
	{"monte_ex0", nullptr, "none"},
	{"pinnaBeach1", "pinnaBeach0", "pinnaBeach0"},
	{"pinnaBeach2", "pinnaBeach0", "pinnaBeach0"},
	{"pinnaBeach3", "pinnaBeach0", "pinnaBeach0"},
	{"pinnaBeach4", "pinnaBeach0", "pinnaBeach0"},
	{"pinnaBoss0", "pinnaParco0", "pinnaParco0"},  // the park again, with untextured fight objects (user)
	{"pinnaBoss1", "pinnaParco0", "pinnaParco0"},
	{"pinnaParco1", "pinnaParco0", "pinnaParco0"},
	{"pinnaParco2", "pinnaParco0", "pinnaParco0"},
	{"pinnaParco3", "pinnaParco0", "pinnaParco0"},
	{"pinnaParco4", "pinnaParco0", "pinnaParco0"},
	{"pinnaParco5", "pinnaParco0", "pinnaParco0"},  // the same, but for objects that should not show (user)
	{"pinnaParco6", "pinnaParco0", "pinnaParco0"},
	{"pinnaParco7", "pinnaParco0", "pinnaParco0"},
	{"ricco1", nullptr, "ricco0"},    // (the cage over the harbour)
	{"ricco2", nullptr, "ricco0"},    // (a cage and a boat in the middle, the plaza's pattern by the helipad)
	// (measured again 2026-12-21, with each episode's sea goop drawn: ricco3 and ricco4 have their own)
	{"ricco3", nullptr, "ricco0"},
	{"ricco4", nullptr, "ricco0"},
	{"ricco5", "ricco0", "ricco0"},
	{"ricco6", "ricco0", "ricco0"},
	{"ricco7", "ricco0", "ricco0"},
	{"ricco8", "ricco0", "ricco0"},
	{"rico_ex0", nullptr, "none"},
	{"rico_ex1", nullptr, "none"},
	{"sirena1", "sirena0", "sirena0"},
	{"sirena2", "sirena0", "sirena0"},
	{"sirena3", "sirena0", "sirena0"},
	{"sirena4", "sirena0", "sirena0"},
	{"sirena5", "sirena0", "sirena0"},
	{"sirena6", "sirena0", "sirena0"},
	{"sirena7", "sirena0", "sirena0"},
	{"sirena_ex0", nullptr, "none"},
	{"sirena_ex1", nullptr, "none"},
};

#include <chrono>
// MAPPREP_TIMES: how long each part of a map took, for making the tool fast enough for the console
static thread_local double g_t0 = -1, g_tLast = 0;
struct MapPack;
static MapPack* g_pack = nullptr;  // the pack being made (mapprepRun), else null
static size_t s_otherPeak = 0;
static std::mutex s_stepLock;
static std::map<std::string, double> s_stepMs, s_stepParMs;  // MAPPREP_TIMES: the time in each step, all maps  // MAPPREP_BIGLOG: the heap in use besides the big buffers, at the marks
static void mark(const char* what) {
	if (getenv("MAPPREP_STEPLOG")) fprintf(stderr, "mapprep: step %s done\n", what);  // (debug: where a map stops)
#if defined(__GLIBC__)
	if (getenv("MAPPREP_BIGLOG")) {
		struct mallinfo2 mi = mallinfo2();
		std::lock_guard<std::mutex> g(s_bigLogLock);
		const size_t other = mi.uordblks + mi.hblkhd - (s_arena.nRegions ? s_arena.total() : s_bigNow);
		if (other > s_otherPeak) s_otherPeak = other;
	}
#endif
	if (getenv("MAPPREP_BIGLOG") && getenv("MAPPREP_BIGLOG")[0] == '3') {
#if defined(__GLIBC__)
		struct mallinfo2 mi = mallinfo2();
		fprintf(stderr, "heap at %-14s big %5zu KB other %6zu KB\n", what, s_bigNow >> 10, (mi.uordblks + mi.hblkhd - s_bigNow) >> 10);
#endif
	}
#if !defined(__GLIBC__) && !defined(_WIN32) && !defined(__APPLE__)  // (Windows' and macOS' C libraries have no mallinfo)
	if (getenv("MAPPREP_HEAPLOG")) {  // (debugging, the console: the heap in use at each step)
		struct mallinfo mi = mallinfo();
#ifdef __3DS__
		// (all four pools: the heap and how far it can still grow, the map area, linear memory, VRAM)
		const unsigned grow = unsigned((fake_heap_end - (char*)sbrk(0)) >> 10);
		fprintf(stderr, "mapprep: heap at %s: %u KB in use, arena %u KB, can grow %u KB; map area %u of %u KB in use, largest free piece %u KB; linear free %u KB; VRAM free %u KB\n", what,
		        unsigned(mi.uordblks >> 10), unsigned(mi.arena >> 10), grow, unsigned(s_arena.inUse >> 10), unsigned(s_arena.total() >> 10),
		        unsigned(s_arena.largest() >> 10), unsigned(linearSpaceFree() >> 10), unsigned(vramSpaceFree() >> 10));
#else
		fprintf(stderr, "mapprep: heap at %s: %u KB in use, arena %u KB; map area %u of %u KB in use, largest free piece %u KB\n", what,
		        unsigned(mi.uordblks >> 10), unsigned(mi.arena >> 10), unsigned(s_arena.inUse >> 10), unsigned(s_arena.total() >> 10),
		        unsigned(s_arena.largest() >> 10));
#endif
	}
#endif
	if (!getenv("MAPPREP_TIMES")) return;
	const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	if (g_t0 < 0) g_t0 = g_tLast = t;
	{	// the totals over the run, by step (printed by mapprepRun at its end)
		std::lock_guard<std::mutex> g(s_stepLock);
		s_stepMs[what] += (t - g_tLast) * 1000;
		s_stepParMs[what] += g_parMs;
	}
	g_parMs = 0;
	if (g_pack) {  // (the pack: the totals only, not a line a step for every map)
		g_tLast = t;
		return;
	}
	long rss = 0, hwm = 0;  // memory now and the peak so far, kB
	if (FILE* f = fopen("/proc/self/status", "r")) {
		char ln[128];
		while (fgets(ln, sizeof ln, f)) sscanf(ln, "VmRSS: %ld", &rss), sscanf(ln, "VmHWM: %ld", &hwm);
		fclose(f);
	}
	fprintf(stderr, "time %-14s %7.1f ms  mem %4ld MB peak %4ld MB\n", what, (t - g_tLast) * 1000, rss / 1024, hwm / 1024);
	g_tLast = t;
}
// The memory the maps being made at once may take together (--all with threads, MAPPREP_BUDGET_MB): a map
// takes its estimate before its image is made and gives it back when done, waiting while the others hold
// too much. One bigger than the whole budget waits to run alone. (No budget: no waiting.)
struct MemBudget {
	static inline size_t total = 0, held = 0, peak = 0;
	static inline std::mutex m;
	static inline std::condition_variable cv;
	struct Hold {
		size_t n = 0;
		explicit Hold(size_t want) {
			if (!total) return;
			std::unique_lock<std::mutex> g(m);
			cv.wait(g, [&] { return held == 0 || held + want <= total; });
			n = want, held += n, peak = std::max(peak, held);
		}
		~Hold() {
			if (!n) return;
			{ std::lock_guard<std::mutex> g(m); held -= n; }
			cv.notify_all();
		}
	};
};
// The pack being written (mapprepRun): blocks, grids and movers' sheets appended as each map's thread
// makes them, the index kept here and written at the end.
struct MapPack {
	FILE* f = nullptr;
	std::mutex m;
	uint32_t at = 0;
	bool failed = false;
	// The index in blocks taken once, at the start: a node a block (16,000 of them) landed between the maps'
	// big buffers and kept the console's heap in pieces too small for the next map's.
	std::vector<uint64_t> seen;  // open addressing: hash ^ kind << 56 (+ 1: 0 is empty), a power of 2 long
	std::vector<MapprepBlock> order;
	std::vector<MapprepMap> maps;
	std::vector<std::pair<uint64_t, std::string>> recipes;  // a map's inputs -> the first entry made from them
	MapPack() { seen.assign(1u << 16, 0), order.reserve(40000), maps.reserve(256), recipes.reserve(256), srcToBlock.reserve(20000); }
	bool insert(uint64_t key) {  // false: there already (lock held)
		key += key == ~0ull ? 0 : 1;
		const size_t mask = seen.size() - 1;
		for (size_t i = size_t(key * 0x9E3779B97F4A7C15ull >> 40) & mask;; i = (i + 1) & mask) {
			if (seen[i] == key) return false;
			if (!seen[i]) { seen[i] = key; return true; }
		}
	}
	uint32_t put(const void* d, size_t n) {  // (lock held)
		const uint32_t off = at;
		if (fwrite(d, 1, n, f) != n) failed = true;
		at += uint32_t(n);
		return off;
	}
	// a map block's pixels (their hash) -> its encoded block's, for blocks already kept: an episode's map
	// repeats much of another's, and those blocks are not encoded again (18% of the encoding)
	std::unordered_map<uint64_t, uint64_t> srcToBlock;
	bool srcFind(uint64_t src, uint64_t& h) {
		std::lock_guard<std::mutex> g(m);
		auto f = srcToBlock.find(src);
		return f != srcToBlock.end() ? (h = f->second, true) : false;
	}
	void srcAdd(uint64_t src, uint64_t h) {
		std::lock_guard<std::mutex> g(m);
		srcToBlock.emplace(src, h);
	}
	bool block(uint64_t h, uint8_t kind, const std::vector<uint8_t>& d) {  // false: already kept
		std::lock_guard<std::mutex> g(m);
		if (order.size() * 2 >= seen.size()) failed = true;  // (full: more blocks than the whole disc made)
		if (failed || !insert(h ^ (uint64_t(kind) << 56))) return false;
		order.push_back(MapprepBlock{h, put(d.data(), d.size()), uint16_t(d.size()), kind, 0});
		return true;
	}
	uint32_t blob(const void* d, size_t n) {
		std::lock_guard<std::mutex> g(m);
		return put(d, n);
	}
	void map(const MapprepMap& r) {
		std::lock_guard<std::mutex> g(m);
		maps.push_back(r);
	}
	// The entry an earlier map made from the same inputs, or empty (and this one's name kept for those after)
	std::string recipe(uint64_t h, const char* name) {
		std::lock_guard<std::mutex> g(m);
		for (auto& [k, v] : recipes)
			if (k == h) return v;
		recipes.emplace_back(h, name);
		return std::string();
	}
};
static std::atomic<bool> g_stop{false};
static std::atomic<uint32_t> g_skipped{0};  // maps left out for want of memory
// The map being made by this thread, filled in as it goes and given to the pack at its end
static thread_local MapprepMap g_rec;
static thread_local std::vector<uint64_t> g_grid;
static void packName(char* dst, const std::string& v) { snprintf(dst, 24, "%s", v.c_str()); }

// A stage's archive, read from the disc image and unpacked (by the reader thread, ahead of its map)
struct Archive {
	const char* iso = nullptr;
	std::string scene;
	std::vector<uint8_t> arc;  // (made the disc's largest size once: reading one takes no memory)
	std::vector<uint8_t>* szs = nullptr;  // the packed file as read, one buffer for both slots (one read at a time)
	bool ok = false;
	// (pack mode) a stage whose every map is a listed episode's, sharing another's pictures: unpacked only to
	// the end of its object list (2-15% of it), the rest when one needs its models (partial: not yet)
	bool prefix = false, partial = false;
	uint32_t discOff = 0, discSize = 0;
	Yaz0Pos z;
};
// Pack mode: what a map made keeps for the episodes that share its pictures (a kSameAs entry, or the same
// recipe). They make only their movers, which need the map's frame, its highest surfaces (kHideCovered) and
// Pianta Village's canopy, all the source's: shared pictures mean the same geometry.
struct KeptSprite {  // a mover's sprite, as drawn, and what it was drawn from (Mover's signature)
	int w = 0, h = 0;
	std::vector<uint8_t> rgba;
	float px = 0, pz = 0, top = 0;
	uint64_t sig = 0;
};
struct KeptMap {
	size_t bytes = 0;
	// the movers' sprites, by kind: an episode sharing the map takes those whose mover is drawn the same, so it
	// reads no models (most of its stage file) unless it has movers of its own
	std::map<std::string, KeptSprite> sprites;
	float lo0, lo2;
	int w, h;
	std::vector<int16_t> top4;  // the highest surface, a value each 4x4 pixels (the lowest of the sixteen), or empty
	Image canopy;
	float canopyX = 0, canopyZ = 0;
	bool haveCanopy = false;
};
static std::mutex s_keptLock;
static std::condition_variable s_keptCv;
static std::map<std::string, std::shared_ptr<KeptMap>> s_kept;
static std::vector<std::string> s_keptOrder;  // oldest first
static size_t s_keptBytes = 0;
static std::map<std::string, int> s_making;  // the maps being made now (a sharer waits for its source)
static void keptPut(const std::string& name, std::shared_ptr<KeptMap> k) {
	std::lock_guard<std::mutex> g(s_keptLock);
	const size_t bytes = k->bytes = k->top4.size() * 2 + k->canopy.rgba.size() + 256;
	// (2 MB at most: the console's small heap, which the maps' own work needs; sharers follow their source in the
	// jobs' order, so only the last few maps are needed)
	while (s_keptBytes + bytes > (2u << 20) && !s_keptOrder.empty()) {
		auto it = s_kept.find(s_keptOrder.front());
		if (it != s_kept.end()) s_keptBytes -= it->second->bytes, s_kept.erase(it);
		s_keptOrder.erase(s_keptOrder.begin());
	}
	s_kept[name] = std::move(k), s_keptOrder.push_back(name), s_keptBytes += bytes;
}
static std::shared_ptr<KeptMap> keptGet(const std::string& name) {
	std::unique_lock<std::mutex> g(s_keptLock);
	for (;;) {
		auto it = s_kept.find(name);
		if (it != s_kept.end()) return it->second;
		if (!s_making.count(name)) return nullptr;
		s_keptCv.wait(g);
	}
}
static bool keptSprite(const std::string& name, const std::string& key, uint64_t sig, KeptSprite& out) {
	std::lock_guard<std::mutex> g(s_keptLock);
	auto it = s_kept.find(name);
	if (it == s_kept.end()) return false;
	auto sp = it->second->sprites.find(key);
	if (sp == it->second->sprites.end() || sp->second.sig != sig) return false;
	return out = sp->second, true;
}
static void keptAddSprite(const std::string& name, const std::string& key, KeptSprite&& sp) {
	std::lock_guard<std::mutex> g(s_keptLock);
	auto it = s_kept.find(name);
	if (it == s_kept.end() || it->second->sprites.count(key)) return;
	const size_t b = sp.rgba.size() + key.size() + 64;
	it->second->bytes += b, s_keptBytes += b;
	it->second->sprites.emplace(key, std::move(sp));
}
static void keptMaking(const std::string& name, bool on) {
	std::lock_guard<std::mutex> g(s_keptLock);
	if (on) s_making[name]++;
	else if (!--s_making[name]) s_making.erase(name);
	if (!on) s_keptCv.notify_all();
}
static Archive* g_ready = nullptr;  // the archive of the stage whose maps are being made, when read ahead
// (pack mode) reads the rest of g_ready's stage file, unpacked only as far as its object list
static thread_local std::function<void(size_t)> g_needArchive;  // (to that many bytes unpacked)
// A listed episode's stage file, read and unpacked only to the end of its object list (the archive's
// directory first, then scene.bin), in pieces of 512 KB (each read on the 3DS's SD card costs ~9 ms however
// small: in pieces of 64 KB, 16 MB took 16 s; whole files read at 5.7 MB/s)
static bool readPrefix(Archive& r) {
	std::vector<uint8_t>& d = *r.szs;
	r.partial = false;
	if (!discLocate(r.iso, "/data/scene/" + r.scene + ".szs", r.discOff, r.discSize) || r.discSize < 16) return false;
	FILE* f = fopen(r.iso, "rb");
	if (!f) return false;
	d.resize(r.discSize);
	size_t got = 0;
	auto readMore = [&](size_t n) {
		n = std::min(n, size_t(r.discSize) - got);
		if (n && (fseek(f, long(r.discOff + got), SEEK_SET) != 0 || fread(&d[got], 1, n, f) != n)) return false;
		return got += n, true;
	};
	bool ok = readMore(512u << 10) && got >= 16 && memcmp(d.data(), "Yaz0", 4) == 0;
	if (ok) r.arc.resize(be32(&d[4])), r.z = Yaz0Pos{}, r.z.size = r.arc.size();
	auto unpackTo = [&](size_t until) {
		until = std::min(until, r.z.size);
		while (ok && r.z.out < until) {
			const size_t before = r.z.out;
			ok = yaz0Run(d.data(), got, got == r.discSize, r.arc.data(), r.z, until);
			if (ok && r.z.out < until && !(got < r.discSize && readMore(512u << 10))) ok = r.z.out > before;
		}
	};
	unpackTo(0x40);  // (the RARC header: where its files' data starts, after the directory)
	if (ok && r.z.size >= 0x40) {
		unpackTo(size_t(be32(&r.arc[0xC])) + 0x20);
		std::map<std::string, View> files;
		if (ok) rarc(r.arc, files);
		auto sc = files.find("/map/scene.bin");
		if (ok && sc != files.end()) unpackTo(size_t(sc->second.data() - r.arc.data()) + sc->second.size());
		else unpackTo(r.z.size);
	}
	fclose(f);
	r.partial = ok && r.z.out < r.z.size;
	return ok;
}
// More of a stage file unpacked only in part (readPrefix): to `until` bytes (all: SIZE_MAX), read on from where
// its unpacking stopped
static void finishArchive(Archive& r, size_t until) {
	until = std::min(until, r.z.size);
	if (!r.partial || r.z.out >= until) return;
	std::vector<uint8_t>& d = *r.szs;
	d.resize(r.discSize);
	FILE* f = fopen(r.iso, "rb");
	size_t got = r.z.in;
	bool ok = f != nullptr;
	while (ok && r.z.out < until) {
		const size_t n = std::min(size_t(1u << 20), size_t(r.discSize) - got);
		if (n) ok = fseek(f, long(r.discOff + got), SEEK_SET) == 0 && fread(&d[got], 1, n, f) == n, got += n;
		const size_t before = r.z.out;
		ok = ok && yaz0Run(d.data(), got, got == r.discSize, r.arc.data(), r.z, until) && (r.z.out > before || n);
	}
	if (f) fclose(f);
	r.partial = r.z.out < r.z.size, r.ok = r.ok && ok;
}
static void readArchive(void* a) {
	Archive& r = *(Archive*)a;
	if (r.prefix) {
		r.ok = readPrefix(r);
		return;
	}
	r.partial = false;
	r.ok = discRead(r.iso, "/data/scene/" + r.scene + ".szs", *r.szs);
	r.ok = r.ok && yaz0(*r.szs, r.arc);
}
size_t mapprepSharedBytes(const char* iso) {
	size_t szs, arc;
	if (!sceneSizes(iso, szs, arc)) return 0;
	return szs + 2 * arc;
}
void mapprepArenaAdd(void* base, size_t bytes) { s_arena.add(base, bytes); }
void mapprepArenaInfo(size_t* total, size_t* peak, size_t* largestFree) {
	if (total) *total = s_arena.total();
	if (peak) *peak = s_arena.peak;
	if (largestFree) *largestFree = s_arena.largest();
}
void mapprepArenaClear() {
	std::lock_guard<std::mutex> g(s_arena.m);
	s_arena.nRegions = 0, s_arena.nFree = 0, s_arena.inUse = 0, s_arena.peak = 0;
}
// The layered stages' layers: pairs of heights (from, to), one map each (shared with the bottom screen's
// map, which picks the layer Mario stands in: mapprepLayers)
// Hotel Delfino (every episode, delfino0-4): its three floors, and over them the maze of vents (the user's "upper
// air vents"), which drawn from above hid the floors
const float kHotelFloorsVents[] = {-1e30f, 800.f, 800.f, 1700.f, 1700.f, 2600.f, 2600.f, 1e30f};
// Delfino Plaza (episodes 5-8 and 10; 0, 1 and 9 have no rooms) keeps its rooms high above the town (the Tanooki hut, the box-breaking room): a layer
// each, under their ceilings at 11,000 (the town's own layer is the whole stage, as before)
// (the town's layer stops below the rooms, or they show over the square)
const float kPlazaLayers[] = {-1e30f, 8500.f, 9000.f, 10900.f, 9000.f, 10900.f};
// Pianta Village: the whole village, and the level under it (the walkways and the trunk, below -1,000)
const float kMonteLayers[] = {-1e30f, 1e30f, -1e30f, -1000.f};
bool mapprepLayers(const char* scene, const float** heights, int* n) {
	static const struct { const char* stage; const float* h; int n; } kLayered[] = {
		{"monte", kMonteLayers, 2}, {"delfino0", kHotelFloorsVents, 4}, {"delfino1", kHotelFloorsVents, 4}, {"delfino2", kHotelFloorsVents, 4},
		{"delfino3", kHotelFloorsVents, 4}, {"delfino4", kHotelFloorsVents, 4}, {"dolpic5", kPlazaLayers, 3}, {"dolpic6", kPlazaLayers, 3},
		{"dolpic7", kPlazaLayers, 3}, {"dolpic8", kPlazaLayers, 3}, {"dolpic10", kPlazaLayers, 3}};
	for (const auto& l : kLayered)
		if (strncmp(scene, l.stage, strlen(l.stage)) == 0 && (strlen(l.stage) > 5 || strncmp(scene, "monte_", 6) != 0)) {
			*heights = l.h, *n = l.n;
			return true;
		}
	return false;
}

static MapprepStart s_readerStart = nullptr;
static MapprepJoin s_readerJoin = nullptr;
void mapprepSetReader(MapprepStart start, MapprepJoin join) { s_readerStart = start, s_readerJoin = join; }

static int makeMap(int argc, char** argv) {
	// each map starts from the defaults (a thread makes one map after another: what the last one's stage
	// settings set must not carry over)
	g_ceil = 1e30f, g_floor = -1e30f, g_keepBackdrop = false, g_frame = 0, g_frameZ = 0;
	for (float& v : g_frameRect) v = 0;
	g_repeatyFade = 0.75f, g_lodBias = 0, g_modelName.clear(), g_lineWidth = 40.f;
	g_face = -1, g_maxEdge = 12000, g_fade = 0.67f, g_fadeLo = 0.05f, g_fadeHi = 0.09f;
	g_stage = "", g_t0 = -1, g_tLast = 0;
	mark("start");
	if (argc == 3 && strcmp(argv[2], "--scenes") == 0) {  // list the disc's stage archives
		FILE* f = fopen(argv[1], "rb");
		if (!f) return 1;
		uint8_t head[0x440];
		if (fread(head, 1, sizeof head, f) != sizeof head) return 1;
		std::vector<uint8_t> fst(be32(head + 0x428));
		if (fseek(f, be32(head + 0x424), SEEK_SET) != 0 || fread(fst.data(), 1, fst.size(), f) != fst.size()) return 1;
		fclose(f);
		const uint32_t n = be32(&fst[8]);
		for (uint32_t i = 1; i < n && i < 100000; i++)
			if (!fst[i * 12]) {
				const char* nm = (const char*)&fst[size_t(n) * 12 + (be32(&fst[i * 12]) & 0xFFFFFF)];
				if (strstr(nm, ".szs")) printf("%s\n", nm);
			}
		return 0;
	}
	if (argc < 4) {
		fprintf(stderr, "usage: mapprep <disc image> <stage archive, e.g. bianco0> <output.png> [size]\n");
		return 1;
	}
	const int size = argc > 4 ? atoi(argv[4]) : 512;
	if (argc > 5) g_face = float(atof(argv[5]));
	if (argc > 6) g_maxEdge = float(atof(argv[6]));
	// Each stage's own settings, where the general rules can't tell (matched on the archive's name)
	struct StageSettings {
		const char* stage;
		float ceil;        // geometry above is left out (rooms kept high above the stage)
		const char* hide;  // map materials whose names contain this are left out (backdrop the collision covers)
		uint32_t waterTint = 0;    // RGBA laid over what lies under the water, by depth (A at full depth); 0: none
		float waterFull = 3000.f;  // depth in world units at which the tint reaches its full strength
		uint32_t waterDeep = 0;    // RGB the tint turns to in the deepest parts; 0: it keeps waterTint's colour;
		                           // kDeepOwn: the stage's own colour there, as drawn before any tint
		float waterDeepAt = 6000.f;  // depth at which it has fully turned
		float waterHaze = 0.08f;   // and only this far from the shallows (a share of the map's width): a slow fade
		uint32_t voidTop = 0;      // RGB for every hole (the stage floats over a void, so no hole is ground),
		uint32_t voidLower = 0;    // in the main layer and in a layer below (MAPPREP_CEIL); 0: the usual fill.
		                           // (gaps between leaves, walkways and trunk all look down into it)
		const char* seeThrough = nullptr;  // a map material whose highest piece is drawn see-through (a canopy
		float seeThroughKeep = 0.25f;      // over the stage), and how much of it shows
		bool allFaces = false;     // draw every face, not just those facing up (a cave: its walls show at the cut)
		bool outsideBlack = false; // what lies beyond the stage's walls is black: everything higher than
		float outsideAbove = 1000.f;  // this that reaches the map's edge, and the holes that do
		float fade = -1.f;         // the stretched-texture fade for this stage; below 0: the default
		const float* layers = nullptr;  // a building's floors: pairs of heights (from, to), one map each, picked
		int nLayers = 0;                // with MAPPREP_LAYER; the bottom screen switches by Mario's height
	};
	static constexpr uint32_t kDeepOwn = 0xFF000000u;
	static const StageSettings kStages[] = {
		// the room above the airstrip; holes are the sea, one flat colour (filled from their edges they banded)
		{"airport", 5000, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0x02d6be, 0x02d6be},  // (the deep seabed's own average there)
		{"mare", 1e30f, nullptr, 0x1f7a78d9, 2500.f, kDeepOwn, 6500.f, 0.12f},
		{"monte", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0x061a33, 0x061a33,  // the village floats over an abyss (the shade of the game's baked shadows)
		 "_dis_ha0", 0.25f, false, false, 1000.f, -1.f, kMonteLayers, 2},
		{"delfino0", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, true, 1e30f, -1.f,
		 kHotelFloorsVents, 4},  // Hotel Delfino: three floors and the vents, black around them
		{"delfino1", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, true, 1e30f, -1.f,
		 kHotelFloorsVents, 4},  // its later episodes: the floors, and the vents' maze above them
		{"delfino2", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, true, 1e30f, -1.f,
		 kHotelFloorsVents, 4},
		{"delfino3", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, true, 1e30f, -1.f,
		 kHotelFloorsVents, 4},
		{"delfino4", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, true, 1e30f, -1.f,
		 kHotelFloorsVents, 4},
		{"dolpic5", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, false, 1000.f, -1.f,
		 kPlazaLayers, 3},
		{"dolpic6", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, false, 1000.f, -1.f,
		 kPlazaLayers, 3},
		{"dolpic7", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, false, 1000.f, -1.f,
		 kPlazaLayers, 3},
		{"dolpic8", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, false, 1000.f, -1.f,
		 kPlazaLayers, 3},
		{"dolpic10", 1e30f, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, false, false, 1000.f, -1.f,
		 kPlazaLayers, 3},
		{"coronaBoss", 1e30f, nullptr},   // Bowser's bath: framed to the tub below (its plane spans 32,000)
		{"biancoBoss", 800, nullptr},     // the ceiling's decor hangs over the arena
		{"coro_ex0", 1e30f, "'_o17'|'_neji'"},  // the developers' marker cubes, never seen in the game
		{"mare_ex0", -4600, nullptr},     // a level inside a bottle: its upper glass covers it
		{"rico_ex0", 3000, nullptr},      // an indoor room: the pipes under its ceiling cover it
		{"coro_ex6", 3000, nullptr, 0, 3000.f, 0, 6000.f, 0.08f, 0, 0, nullptr, 0.25f, true, true, 700.f, 0.f},  // (its lava's pattern is the look: no fade)  // Corona Mountain: a covered
		                                                                                      // tunnel, cut below its roof  // and the palm crown over its centre is see-through, so the plots show  // the bay's floor lies deep: from above it reads as a void
	};
	const char* g_hide = nullptr;
	g_stage = argv[2];
	// pack mode: an episode whose map and water mask both come from earlier ones is not opened at all
	const char* sameMap = nullptr;
	const char* sameWater = nullptr;
	char layered[64];  // (a layer's entry: the scene, "-l" and its layer)
	snprintf(layered, sizeof layered, "%s-l%s", argv[2], g_layerArg ? g_layerArg : "0");
	for (const auto& e : kSameAs)
		if (strcmp(argv[2], e.scene) == 0 || strcmp(layered, e.scene) == 0) sameMap = e.map, sameWater = e.water;
	g_rec = MapprepMap{}, g_grid.clear();
	packName(g_rec.name, argv[3]);
	// (episodes that share an earlier one's pictures still have movers of their own: Hotel Delfino's Boos,
	// Pianta Village's daytime episodes: made for their movers, the pictures left to the one they share)
	// (only its movers made: below, once they are known, from what the source map kept)
	const bool shareListed = g_pack && !getenv("MAPPREP_ALL") && sameMap && sameWater;
	// the map whose pictures this episode uses, when it makes only its movers: a listed one, or (below) one
	// whose map comes from the same bytes
	std::string shareMap = shareListed ? sameMap : "", shareWater = shareListed ? sameWater : "";
	uint32_t g_waterTint = 0;
	float g_waterFull = 3000.f, g_waterDeepAt = 6000.f, g_waterHaze = 0.08f;
	uint32_t g_waterDeep = 0, g_voidTop = 0, g_voidLower = 0;
	const char* g_seeThrough = nullptr;
	float g_seeThroughKeep = 0.25f, g_outsideAbove = 1000.f;
	bool g_outsideBlack = false;
	const float* g_layers = nullptr;
	int g_nLayers = 0;
	bool g_outsideSky = false;  // the outside takes the sky's main colour, not black
	uint32_t g_outsideCol = 0;  // or this colour (RGB, set: nonzero)
	float g_caveDark = 0;       // set: the deeper the rock, the more it fades to the outside colour, up to this
	for (const StageSettings& st : kStages)
		if (strncmp(argv[2], st.stage, strlen(st.stage)) == 0)
			g_ceil = st.ceil, g_hide = st.hide, g_waterTint = st.waterTint, g_waterFull = st.waterFull,
			g_waterDeep = st.waterDeep, g_waterDeepAt = st.waterDeepAt, g_waterHaze = st.waterHaze,
			g_voidTop = st.voidTop, g_voidLower = st.voidLower, g_seeThrough = st.seeThrough, g_seeThroughKeep = st.seeThroughKeep,
			g_outsideBlack = st.outsideBlack, g_outsideAbove = st.outsideAbove, g_fade = st.fade >= 0 ? st.fade : g_fade,
			g_layers = st.layers, g_nLayers = st.nLayers, g_face = st.allFaces && argc <= 5 ? 0.f : g_face;
	if (const char* v = getenv("MAPPREP_WATERHAZE")) g_waterHaze = float(atof(v));
	if (const char* v = getenv("MAPPREP_WATERDEEP")) g_waterDeep = uint32_t(strtoul(v, nullptr, 16));
	if (const char* v = getenv("MAPPREP_WATERDEEPAT")) g_waterDeepAt = float(atof(v));
	if (const char* v = getenv("MAPPREP_WATERTINT")) g_waterTint = uint32_t(strtoul(v, nullptr, 16));
	if (const char* v = getenv("MAPPREP_WATERFULL")) g_waterFull = float(atof(v));
	if (const char* v = getenv("MAPPREP_HIDE")) g_hide = v;  // debug: map materials to leave out, by name part
	float g_hideAbove = -1e30f;  // and only their triangles above this height
	if (const char* v = getenv("MAPPREP_HIDEABOVE")) g_hideAbove = float(atof(v));
	float g_hideNear = 0;  // and only those within this distance (across) of the material's highest point
	if (const char* v = getenv("MAPPREP_HIDENEAR")) g_hideNear = float(atof(v));
	if (strcmp(argv[2], "coronaBoss") == 0) g_frame = 6400.f, g_frameZ = -500.f;  // the tub and its grips, on a plane 32,000 across
	// The secret stages float in an open sky: everything around them is one colour, the sky's own.
	// (dolpic_ex0 is a test copy of the airstrip; coro_ex6 is Corona Mountain, set above)
	if (strstr(argv[2], "_ex") && !g_outsideBlack && strncmp(argv[2], "dolpic_ex0", 10) != 0)
		g_outsideBlack = true, g_outsideSky = true, g_outsideAbove = 1e30f;
	// those whose sky is grey or brown read better against the night-blue of Pianta's secret stage
	if (strcmp(argv[2], "coro_ex0") == 0)  // a course of rails and blocks down the middle of a vast sky
		g_frameRect[0] = -4600, g_frameRect[1] = 3800, g_frameRect[2] = -14600, g_frameRect[3] = 14600;
	for (const char* st : {"mam_ex0", "rico_ex0", "rico_ex1", "sirena_ex0", "coro_ex0"})
		if (g_outsideSky && strcmp(argv[2], st) == 0) g_outsideCol = 0x060e14;
	// and the boss arenas that stand alone (Bowser's bath, the roulette, the cave under Noki Bay, the plant's pit)
	for (const char* st : {"coronaBoss", "delfinoBoss", "mareBoss", "mareUndersea", "biancoBoss"})
		if (strcmp(argv[2], st) == 0) g_outsideBlack = true, g_outsideAbove = 1e30f, g_outsideCol = 0x060e14;
	if (strcmp(argv[2], "biancoBoss") == 0) g_outsideCol = 0x002846;  // the plant's pit: a brighter navy, by choice
	// the cave under Noki Bay has no water surface to tint by: its rock darkens with depth instead
	if (strcmp(argv[2], "mareBoss") == 0 || strcmp(argv[2], "mareUndersea") == 0) g_caveDark = 0.6f;
	if (const char* v = getenv("MAPPREP_CAVEDARK")) g_caveDark = float(atof(v));
	if (g_nLayers) {
		int l = 0;
		if (const char* v = g_layerArg) l = atoi(v);
		l = l < 0 ? 0 : l >= g_nLayers ? g_nLayers - 1 : l;
		g_floor = g_layers[l * 2], g_ceil = g_layers[l * 2 + 1];
		fprintf(stderr, "layer %d of %d: heights %.0f..%.0f\n", l, g_nLayers, g_floor, g_ceil);
		// Plaza's rooms: each framed on its own, in the night blue of the special stages around it
		if (g_layers == kPlazaLayers && l > 0) {
			static const float kRooms[2][4] = {{-12300, -8700, 0, 3600},     // the Tanooki hut
			                                   {-4900, -2700, -7300, -3700}};  // the box-breaking room
			for (int i = 0; i < 4; i++) g_frameRect[i] = kRooms[l - 1][i];
			g_outsideBlack = true, g_outsideAbove = 1e30f, g_outsideCol = 0x060e14;
			g_keepBackdrop = true;  // (the rooms lie outside the town's footprint: not backdrop)
		}
	}
	// (flat colours ETC1 keeps the same in every block: see etc1Exact)
	if (g_outsideCol) g_outsideCol = etc1Exact(g_outsideCol);
	if (g_voidTop) g_voidTop = etc1Exact(g_voidTop);
	if (g_voidLower) g_voidLower = etc1Exact(g_voidLower);
	if (const char* v = getenv("MAPPREP_CEIL")) g_ceil = float(atof(v));
	if (const char* v = getenv("MAPPREP_RECT"))  // debug: frame x0,x1,z0,z1
		sscanf(v, "%f,%f,%f,%f", &g_frameRect[0], &g_frameRect[1], &g_frameRect[2], &g_frameRect[3]);
	if (const char* v = getenv("MAPPREP_FLOOR")) g_floor = float(atof(v));
	if (const char* v = getenv("MAPPREP_LODBIAS")) g_lodBias = float(atof(v));
	if (const char* v = getenv("MAPPREP_FADE")) g_fade = float(atof(v));
	if (g_objTable.empty()) {  // (the driver reads it once, before its threads)
		if (const char* tbl = getenv("MAPPREP_OBJTABLE")) readObjTable(tbl);
		else builtInObjTable();
		fprintf(stderr, "object table: %zu keys with a model\n", g_objTable.size());
	}
	std::vector<uint8_t> szs, arc;
	const std::vector<uint8_t>* arcp = &arc;  // (read ahead, mapprepRun: the reader's, not a copy)
	if (g_ready && g_ready->ok && g_ready->scene == argv[2]) arcp = &g_ready->arc;
	else if (!discRead(argv[1], std::string("/data/scene/") + argv[2] + ".szs", szs) || !yaz0(szs, arc)) {
		fprintf(stderr, "can't read the stage's archive\n");
		return 1;
	}
	mark("disc+yaz0");
	std::map<std::string, View> files;
	rarc(*arcp, files);
	// (pack mode) the rest of the stage file, when it was unpacked only as far as its object list
	Archive* const ownArc = arcp == &arc ? nullptr : g_ready;
	std::function<void(size_t)> needAll = [&](size_t n) { if (ownArc && ownArc->partial && g_needArchive) g_needArchive(n); };
	std::vector<uint8_t>().swap(szs);  // (the files are read in the archive, which stays)
	if (getenv("MAPPREP_SCENE")) {  // debug: walk scene.bin, print each node's type, name and first floats
		auto it = files.find("/map/scene.bin");
		if (it == files.end()) return 1;
		const View& d = it->second;
		int printed = 0;
		std::function<void(size_t, size_t, int)> walk = [&](size_t at, size_t end, int depth) {
			for (int guard = 0; at + 8 <= end && guard < 100000; guard++) {
				const uint32_t size = be32(&d[at]);
				if (size < 8 || at + size > end) return;
				size_t q = at + 6;
				const uint16_t tl = be16(&d[at + 4]);
				(void)tl;
				// type: u16 length then chars (JSU strings)
				const uint16_t tlen = be16(&d[q - 2 + 2 - 2 + 2 - 2]);
				(void)tlen;
				q = at + 4 + 2;
				const uint16_t l1 = be16(&d[q]);
				const std::string type((const char*)&d[q + 2], l1);
				q += 2 + l1;
				q += 2;  // key
				const uint16_t l2 = be16(&d[q]);
				const std::string name((const char*)&d[q + 2], l2 < 200 ? l2 : 0);
				q += 2 + l2;
				if (printed < 400 && depth >= 2) {
					fprintf(stderr, "%*s%s (%u)", depth * 2, "", type.c_str(), size);
					if (q + 36 <= at + size) {
						fprintf(stderr, "  pos %.0f %.0f %.0f rot %.0f %.0f %.0f scl %.2f %.2f %.2f", bef(&d[q]), bef(&d[q + 4]), bef(&d[q + 8]), bef(&d[q + 12]),
						        bef(&d[q + 16]), bef(&d[q + 20]), bef(&d[q + 24]), bef(&d[q + 28]), bef(&d[q + 32]));
						size_t r = q + 36;
						for (int k = 0; k < 6 && r + 2 <= at + size; k++) {
							const uint16_t l = be16(&d[r]);
							if (r + 2 + l > at + size || l > 60) break;
							bool ascii = true;
							for (uint16_t c = 0; c < l; c++) ascii &= d[r + 2 + c] >= 0x20 && d[r + 2 + c] < 0x7F;
							fprintf(stderr, " | %s", ascii ? std::string((const char*)&d[r + 2], l).c_str() : "(sjis)");
							r += 2 + l;
						}
					}
					fprintf(stderr, "\n");
					printed++;
				}
				if (getenv("MAPPREP_RAW") && type == getenv("MAPPREP_RAW")) {
					for (size_t k = q; k < q + 48 && k < at + size; k++) fprintf(stderr, "%02x%s", d[k], (k - q) % 4 == 3 ? " " : "");
					fprintf(stderr, "\n");
				}
				// a group: a u32 child count followed by child nodes
				// (some groups have a field or two before the count)
				for (size_t g = q; g <= q + 8 && g + 4 + 10 <= at + size; g += 4) {
					const uint32_t n = be32(&d[g]), cs = be32(&d[g + 4]);
					if (n > 0 && n < 5000 && cs >= 10 && g + 4 + cs <= at + size && d[g + 4 + 8] >= 'A' && d[g + 4 + 8] <= 'Z') {
						walk(g + 4, at + size, depth + 1);
						break;
					}
				}
				at += size;
			}
		};
		walk(0, d.size(), 0);
		return 0;
	}
	if (getenv("MAPPREP_LIST")) {
		int k = 0;
		for (auto& [path, data] : files)
			if (k++ < 400) fprintf(stderr, "%8zu %s\n", data.size(), path.c_str());
		return 0;
	}
	struct Mover {
		std::string kind;
		const View* model;
		const View* bmt;
		float scl[3], x, z, yaw;
		float rx = 0, rz = 0;  // its placing's turn about x and z (its sprite drawn so; the yaw is the game's, live)
		bool flips = false;    // turned over in play (a manhole): a second sprite of its underside, "<kind>~under"
		bool hideCovered = false;  // left out where the stage covers it from above (kHideCovered)
		const View* block = nullptr;  // what it turns into in play (a Boo juiced into a block): a second sprite, "<kind>~block"
		bool over = false;  // a Yoshi egg block: white with spots of its tint; its white drawn untinted over it, "<kind>~over"
		float y = 0;               // its placed height
	};
	std::vector<Mover> movers;
	// The movers (below): a lambda, as an episode sharing an earlier map's pictures makes only them, at the recipe,
	// with that map's frame and what it kept (from); a map made whole keeps that for them (keep)
	auto keep = [&](const float* lo, const Image& img, const Image& canopy, float canopyX, float canopyZ, bool haveCanopy) {
		if (!g_pack) return;
		auto k = std::make_shared<KeptMap>();
		k->lo0 = lo[0], k->lo2 = lo[2], k->w = img.w, k->h = img.h;
		bool covers = false;
		for (const Mover& mv : movers) covers = covers || mv.hideCovered;
		if (covers && !img.top.empty()) {
			const int w4 = (img.w + 3) / 4, h4 = (img.h + 3) / 4;
			k->top4.assign(size_t(w4) * h4, 0);
			for (int y = 0; y < h4; y++)
				for (int x = 0; x < w4; x++) {
					float m = 1e30f;
					for (int q = 0; q < 16; q++) {
						const int xx = std::min(img.w - 1, x * 4 + (q & 3)), yy = std::min(img.h - 1, y * 4 + (q >> 2));
						m = std::min(m, float(img.top[size_t(yy) * img.w + xx]));
					}
					k->top4[size_t(y) * w4 + x] = int16_t(std::max(-32768.f, std::min(32767.f, m)));
				}
		}
		if (haveCanopy) k->canopy = canopy, k->canopyX = canopyX, k->canopyZ = canopyZ, k->haveCanopy = true;
		keptPut(argv[3], std::move(k));
	};
	auto moversPart = [&](const float* lo, Image& img, const float scale, const bool pngs, const KeptMap* from, const std::string& keptName) {
	if (movers.empty() && !from) { Image none; keep(lo, img, none, 0, 0, false); }
	// the movers: each kind drawn alone, unrotated, at the map's scale, into one sheet; a manifest gives
	// each sprite's place in the sheet and the pixel where the object's origin is
	if (!movers.empty()) {
		{	// kHideCovered's kinds where the map's highest surface stands well over them (a manhole under a building
			// or a bridge): left out, the map shows that surface there
			size_t hid = 0;
			std::vector<Mover> kept;
			for (const Mover& mv : movers) {
				const int px = int((mv.x - lo[0]) * scale), py = int((mv.z - lo[2]) * scale);
				const bool in = mv.hideCovered && px >= 0 && py >= 0 && px < img.w && py < img.h;
				const int w4 = (img.w + 3) / 4;
				const float over = !in ? -1e30f : from ? (from->top4.empty() ? -1e30f : float(from->top4[size_t(py / 4) * w4 + px / 4]))
				                         : img.top.empty() ? -1e30f : float(img.top[size_t(py) * img.w + px]);
				if (over > mv.y + 100.f) { hid++; continue; }
				kept.push_back(mv);
			}
			if (hid) fprintf(stderr, "movers: %zu left out under cover\n", hid), movers.swap(kept);
		}
		// (by the user's choice) a canopy: the map's own pixels that stand well over a mover's path, cut out as a
		// sprite the game draws over the movers, so the level covers them as it does from above. Pianta Village's
		// palm leaves over the hanging bridge: the boards' height runs from 0 to -750 along the bridge
		// (THangingBridge::loadAfter), the leaves stand well over it
		Image canopy;
		float canopyX = 0, canopyZ = 0;
		bool haveCanopy = false;
		if (from) canopy = from->canopy, canopyX = from->canopyX, canopyZ = from->canopyZ, haveCanopy = from->haveCanopy;
		if (!img.top.empty() && g_floor < -1e29f && g_ceil > 1e29f && strncmp(argv[2], "monte", 5) == 0)
			for (const Mover& mv : movers)
				if (mv.kind == "hangingbridgeboard") {
					const float zA = 11356.f, zB = 17743.f, half = 450.f;
					const int x0 = std::max(0, int((-half - lo[0]) * scale)), x1 = std::min(img.w, int((half - lo[0]) * scale) + 1);
					const int y0 = std::max(0, int((zA - 200.f - lo[2]) * scale)), y1 = std::min(img.h, int((zB + 200.f - lo[2]) * scale) + 1);
					if (x1 <= x0 || y1 <= y0) break;
					canopy.w = x1 - x0, canopy.h = y1 - y0;
					canopy.rgba.assign(size_t(canopy.w) * canopy.h * 4, 0);
					size_t n = 0;
					for (int y = y0; y < y1; y++) {
						const float z = lo[2] + (y + 0.5f) / scale, t = std::max(0.f, std::min(1.f, (z - zA) / (zB - zA)));
						const float deck = -750.f * t;
						for (int x = x0; x < x1; x++) {
							const size_t i = size_t(y) * img.w + x;
							if (img.top[i] < deck + 150.f) continue;
							uint8_t* o = &canopy.rgba[(size_t(y - y0) * canopy.w + (x - x0)) * 4];
							memcpy(o, &img.rgba[i * 4], 3), o[3] = 255, n++;
						}
					}
					canopyX = lo[0] + x0 / scale, canopyZ = lo[2] + y0 / scale, haveCanopy = n > 0;
					fprintf(stderr, "canopy over the hanging bridge: %dx%d px, %zu covering\n", canopy.w, canopy.h, n);
					break;
				}
		if (!from) keep(lo, img, canopy, canopyX, canopyZ, haveCanopy);
		// the map is written by now: in the pack its buffers are freed before the sprites are drawn (only the
		// preview below reads them, and the pack has none)
		if (!pngs) BigVec<uint8_t>().swap(img.rgba), HeightBuf().swap(img.top), BigVec<int16_t>().swap(img.tag);
		struct Sprite {
			Image img;
			float px, pz;  // the origin's pixel in the sprite
			float top = 0;  // its highest point over its origin (world units): the map sorts movers by it
			int sx = 0, sy = 0;
		};
		std::map<std::string, Sprite> sprites;
		std::map<std::string, uint64_t> sigs;  // each mover sprite's signature: kept with it for the episodes after
		const float keepCeil = g_ceil, keepFloor = g_floor;
		g_ceil = 1e30f, g_floor = -1e30f;
		for (const Mover& mv : movers)
		for (int side = 0; side < (mv.flips || mv.block ? 2 : 1); side++) {
			// (side 1: its underside, the model turned over about its x, for a mover the game flips; or the block
			// it turns into, at size 1: the game gives the block's size)
			const std::string key = !side ? mv.kind : mv.flips ? mv.kind + "~under" : mv.kind + "~block";
			if (sprites.count(key)) continue;
			// what the sprite is drawn from: its model's and material table's sizes (the stage files of episodes
			// sharing a map hold the same models), its size, tilt and side, the map's scale
			uint64_t sig = 1469598103934665603ull;
			{
				auto mix = [&](const void* p, size_t n) { for (size_t q = 0; q < n; q++) sig = (sig ^ ((const uint8_t*)p)[q]) * 1099511628211ull; };
				const bool blk = side && !mv.flips;
				const uint64_t sizes[3] = {blk ? mv.block->size() : mv.model->size(), mv.bmt ? mv.bmt->size() : 0, uint64_t(side) | uint64_t(mv.flips) << 1 | uint64_t(mv.over) << 2};
				mix(sizes, sizeof sizes), mix(mv.scl, sizeof mv.scl), mix(&mv.rx, sizeof mv.rx), mix(&mv.rz, sizeof mv.rz), mix(&scale, sizeof scale);
			}
			{	// kept from the map this one shares (or an episode before that shared it): no model read
				const bool withOver = !side && mv.over;
				KeptSprite a, b;
				if (keptSprite(keptName, key, sig, a) && (!withOver || keptSprite(keptName, key + "~over", sig, b))) {
					auto put = [&](const std::string& k, KeptSprite& ks) {
						Sprite sp;
						sp.img.w = ks.w, sp.img.h = ks.h, sp.px = ks.px, sp.pz = ks.pz, sp.top = ks.top;
						sp.img.rgba.assign(ks.rgba.size(), 0);
						if (!ks.rgba.empty()) memcpy(sp.img.rgba.data(), ks.rgba.data(), ks.rgba.size());
						sprites[k] = std::move(sp), sigs[k] = sig;
					};
					put(key, a);
					if (withOver) put(key + "~over", b);
					continue;
				}
			}
			{	// (its model and material table: the stage file unpacked that far, when only its object list was)
				size_t upto = 0;
				for (const View* v : {side && !mv.flips ? mv.block : mv.model, mv.bmt})
					if (v) upto = std::max(upto, size_t(v->data() - arcp->data()) + v->size());
				needAll(upto);
			}
			Model SM;
			const float dg = 32768.f / 180.f;
			const bool blk = side && !mv.flips;
			if (!loadModel(blk ? *mv.block : *mv.model, SM, blk ? srt(1, 1, 1, 0, 0, 0, 0, 0, 0) : srt(mv.scl[0], mv.scl[1], mv.scl[2], int16_t((mv.rx + (side ? 180.f : 0.f)) * dg), 0, int16_t(mv.rz * dg), 0, 0, 0),
			               mv.bmt) ||
			    SM.tris.empty())
				continue;
			float a[2] = {1e30f, 1e30f}, z[2] = {-1e30f, -1e30f}, top = -1e30f;
			for (const Tri& t : SM.tris)
				for (const Vert& v : t.v)
					a[0] = fminf(a[0], v.p[0]), a[1] = fminf(a[1], v.p[2]), z[0] = fmaxf(z[0], v.p[0]), z[1] = fmaxf(z[1], v.p[2]), top = fmaxf(top, v.p[1]);
			Sprite sp;
			sp.top = top;
			sp.img.w = int((z[0] - a[0]) * scale) + 2, sp.img.h = int((z[1] - a[1]) * scale) + 2;
			sp.img.rgba.assign(size_t(sp.img.w) * sp.img.h * 4, 0);
			sp.img.top.assign(size_t(sp.img.w) * sp.img.h, -1e30f);
			raster(SM, sp.img, a[0], a[1], scale, false);
			raster(SM, sp.img, a[0], a[1], scale, false, true);
			raster(SM, sp.img, a[0], a[1], scale, true);
			sp.px = -a[0] * scale, sp.pz = -a[1] * scale;
			if (!side && mv.over) {
				// (an egg block's material: its tint where its texture is darker than the tint, else white (a TEV
				// compare); its texture is white but for quarter discs. The map tints a sprite by multiplying, so
				// the block in two: the sprite all white, tinted live (the spots), and its white parts over it)
				Sprite ov = sp;
				for (size_t i = 0; i < size_t(sp.img.w) * sp.img.h; i++) {
					uint8_t* p = &sp.img.rgba[i * 4];
					uint8_t* q = &ov.img.rgba[i * 4];
					// (the white parts come out a mid grey, 0x97, the spots 0x33: the cut halfway, so the block's rounded
					// edges, shaded a little darker, stay white; at 150 they read as spots, a line of the tint at its ends)
					const bool white = p[3] && p[0] + p[1] + p[2] > 3 * 100;
					if (p[3]) p[0] = p[1] = p[2] = 255;
					if (white) q[0] = q[1] = q[2] = 255;
					else q[3] = 0;
				}
				sprites[key + "~over"] = std::move(ov), sigs[key + "~over"] = sig;
			}
			sprites[key] = std::move(sp), sigs[key] = sig;
		}
		g_ceil = keepCeil, g_floor = keepFloor;
		if (g_pack)
			for (auto& [k, sg] : sigs) {
				const Sprite& sp = sprites[k];
				KeptSprite ks;
				ks.w = sp.img.w, ks.h = sp.img.h, ks.px = sp.px, ks.pz = sp.pz, ks.top = sp.top, ks.sig = sg;
				ks.rgba.assign(sp.img.rgba.data(), sp.img.rgba.data() + sp.img.rgba.size());
				keptAddSprite(keptName, k, std::move(ks));
			}
		// the canopy in tiles of 32 pixels, only those with leaves in them: whole, it was the sheet's tallest
		// sprite (54x401 at the pack's scale) and made the sheet too tall for its texture
		std::vector<std::pair<float, float>> canopyAt;  // each tile's first pixel, in the world
		if (haveCanopy) {
			const int T = 32;
			for (int ty = 0; ty < canopy.h; ty += T)
				for (int tx = 0; tx < canopy.w; tx += T) {
					Sprite sp;
					sp.img.w = std::min(T, canopy.w - tx), sp.img.h = std::min(T, canopy.h - ty);
					sp.img.rgba.assign(size_t(sp.img.w) * sp.img.h * 4, 0);
					bool any = false;
					for (int y = 0; y < sp.img.h; y++)
						for (int x = 0; x < sp.img.w; x++) {
							const uint8_t* c = &canopy.rgba[(size_t(ty + y) * canopy.w + tx + x) * 4];
							memcpy(&sp.img.rgba[(size_t(y) * sp.img.w + x) * 4], c, 4), any = any || c[3];
						}
					if (!any) continue;
					// (its origin its first pixel; drawn over every mover: the game sorts by top)
					sp.px = 0, sp.pz = 0, sp.top = 100000.f;
					sprites["canopy" + std::to_string(canopyAt.size())] = std::move(sp);
					canopyAt.push_back({canopyX + tx / scale, canopyZ + ty / scale});
				}
		}
		// the sheet: sprites side by side
		Image sheet;
		sheet.w = 0, sheet.h = 0;
		// (in rows, tallest first, each row as tall as its first; the rows' width the one of 128..1024 whose
		// sheet needs the smallest texture: the game makes it in linear memory, rounded up to powers of two,
		// and a 2 MB one found no room)
		{
			std::vector<Sprite*> order;
			for (auto& [k, sp] : sprites) order.push_back(&sp);
			std::stable_sort(order.begin(), order.end(), [](const Sprite* p, const Sprite* q) { return p->img.h > q->img.h; });
			auto lay = [&](int rowW, bool place, int& w, int& h) {
				int x = 0, y = 0, rowH = 0;
				w = 0, h = 0;
				for (Sprite* sp : order) {
					if (x && x + sp->img.w > rowW) y += rowH + 1, x = 0, rowH = 0;
					if (place) sp->sx = x, sp->sy = y;
					x += sp->img.w + 1, rowH = std::max(rowH, sp->img.h);
					w = std::max(w, x), h = std::max(h, y + sp->img.h);
				}
			};
			auto pow2 = [](int v) { int p = 8; while (p < v && p < 1024) p <<= 1; return p; };
			int bestW = 1024;
			long bestArea = -1;
			for (int rowW : {128, 256, 512, 1024}) {
				int w, h;
				lay(rowW, false, w, h);
				const long area = w > 1024 || h > 1024 ? (1L << 40) : long(pow2(w)) * pow2(h);
				if (bestArea < 0 || area < bestArea) bestArea = area, bestW = rowW;
			}
			lay(bestW, true, sheet.w, sheet.h);
		}
		sheet.rgba.assign(size_t(sheet.w) * sheet.h * 4, 0);
		for (auto& [k, sp] : sprites)
			for (int y = 0; y < sp.img.h; y++)
				memcpy(&sheet.rgba[(size_t(sp.sy + y) * sheet.w + sp.sx) * 4], &sp.img.rgba[size_t(y) * sp.img.w * 4], size_t(sp.img.w) * 4);
		const std::string base = std::string(argv[3]).substr(0, std::string(argv[3]).rfind('.'));
		std::string manifest;
		{
			char ln[256];
			manifest += "# sprite: kind x y w h originX originY (pixels in the sheet) top (world units over the origin)\n";
			for (auto& [k, sp] : sprites)
				snprintf(ln, sizeof ln, "sprite %s %d %d %d %d %.1f %.1f %.0f\n", k.c_str(), sp.sx, sp.sy, sp.img.w, sp.img.h, sp.px, sp.pz, sp.top),
				    manifest += ln;
			manifest += "# placed: kind worldX worldZ yawDegrees (the game uses live positions)\n";
			for (const Mover& mv : movers) snprintf(ln, sizeof ln, "placed %s %.0f %.0f %.0f\n", mv.kind.c_str(), mv.x, mv.z, mv.yaw), manifest += ln;
			for (size_t k = 0; k < canopyAt.size(); k++)
				snprintf(ln, sizeof ln, "placed canopy%zu %.1f %.1f 0\n", k, canopyAt[k].first, canopyAt[k].second), manifest += ln;
		}
		if (g_pack) {  // (the sheet, then its manifest right after it)
			g_rec.movers = g_pack->blob(sheet.rgba.data(), sheet.rgba.size());
			g_pack->blob(manifest.data(), manifest.size());
			g_rec.moversBytes = uint32_t(sheet.rgba.size() + manifest.size()), g_rec.moversW = uint16_t(sheet.w), g_rec.moversH = uint16_t(sheet.h);
		} else {
			writePng((base + "-movers.png").c_str(), sheet);
			if (FILE* mf = fopen((base + "-movers.txt").c_str(), "w")) fputs(manifest.c_str(), mf), fclose(mf);
		}
		// a preview: the sprites drawn onto the map at their placed positions and yaw, as the game would
		if (pngs) {
		Image prev = img;
		for (const Mover& mv : movers) {
			auto it = sprites.find(mv.kind);
			if (it == sprites.end()) continue;
			const Sprite& sp = it->second;
			const float cx = (mv.x - lo[0]) * scale, cz = (mv.z - lo[2]) * scale;
			const float th = mv.yaw * float(M_PI) / 180.f, c = cosf(th), sn = sinf(th);
			const int r = int(sqrtf(float(sp.img.w * sp.img.w + sp.img.h * sp.img.h))) + 1;
			for (int dy = -r; dy <= r; dy++)
				for (int dx = -r; dx <= r; dx++) {
					const int ox = int(cx) + dx, oy = int(cz) + dy;
					if (ox < 0 || oy < 0 || ox >= prev.w || oy >= prev.h) continue;
					// back into the sprite: rotate the offset by -yaw (about Y: x' = x cos + z sin, z' = -x sin + z cos)
					const float fx = dx + 0.5f + cx - int(cx), fz = dy + 0.5f + cz - int(cz);
					const float lx = fx * c - fz * sn, lz = fx * sn + fz * c;
					const int sx = int(floorf(lx + sp.px)), sy = int(floorf(lz + sp.pz));
					if (sx < 0 || sy < 0 || sx >= sp.img.w || sy >= sp.img.h) continue;
					const uint8_t* q = &sp.img.rgba[(size_t(sy) * sp.img.w + sx) * 4];
					if (q[3] < 128) continue;
					memcpy(&prev.rgba[(size_t(oy) * prev.w + ox) * 4], q, 4);
				}
		}
		writePng((base + "-preview.png").c_str(), prev);
		}
		fprintf(stderr, "movers: %zu placed, %zu kinds\n", movers.size(), sprites.size());
	}
	};
	mark("archive");
	// Pack mode: the bytes the map is drawn from, hashed before anything is read: the map's own files, each
	// object drawn into it (not the movers, not what the map leaves out) with its place and its model's files,
	// the stage's settings. An episode with the same bytes draws the same map, so it makes only its movers
	// (the recipe below, after reading, still finds maps the same from different bytes).
	if (g_pack && shareMap.empty() && !getenv("MAPPREP_ALL")) {
		uint64_t h = 1469598103934665603ull ^ 0x6561726c79ull;
		auto mix = [&](const void* d, size_t n) {
			const uint8_t* q = (const uint8_t*)d;
			for (; n >= 8; n -= 8, q += 8) {
				uint64_t w;
				memcpy(&w, q, 8);
				h = (h ^ w) * 1099511628211ull, h ^= h >> 29;
			}
			for (; n; n--, q++) h = (h ^ *q) * 1099511628211ull;
		};
		auto mixs = [&](const std::string& str) { mix(str.c_str(), str.size() + 1); };
		auto mixv = [&](auto v) { mix(&v, sizeof v); };
		mixs("mapprep early recipe 1"), mixs(g_layerArg ? g_layerArg : "-");
		for (float v : {g_ceil, g_floor, g_face, g_waterFull, g_waterDeepAt, g_waterHaze, g_seeThroughKeep, g_outsideAbove,
		                g_caveDark, g_fade, g_lodBias})
			mixv(v);
		for (uint32_t v : {g_waterTint, g_waterDeep, g_voidTop, g_voidLower, g_outsideCol}) mixv(v);
		mixv(g_outsideBlack), mixv(g_outsideSky), mixs(g_seeThrough ? g_seeThrough : "-"), mixs(g_hide ? g_hide : "-");
		for (int i = 0; i < g_nLayers * 2; i++) mixv(g_layers[i]);
		// (every file of the map's folder and its collision; the objects' models by their keys)
		std::unordered_map<std::string, std::vector<const View*>> byKey;
		for (auto& [path, data] : files) {
			if (path.compare(0, 9, "/map/map/") == 0 || path == "/map/map.col") mixs(path), mix(data.data(), data.size());
			std::string b = path.substr(path.rfind('/') + 1);
			const size_t dot = b.rfind('.');
			if (dot != std::string::npos) b.resize(dot);
			for (char& c : b) c = char(tolower(c));
			byKey[b].push_back(&data);
		}
		std::vector<Placed> objs;
		auto sc = files.find("/map/scene.bin");
		if (sc != files.end()) scanScene(sc->second, objs);
		for (const Placed& o : objs) {
			if (skipType(o.type) || isMover(o.type, o.rail, o.key)) continue;
			mixs(o.type), mixs(o.key), mixs(o.rail), mix(o.pos, sizeof o.pos), mix(o.rot, sizeof o.rot), mix(o.scl, sizeof o.scl), mixv(o.tint);
			std::string lk = o.key;
			for (char& c : lk) c = char(tolower(c));
			auto it = byKey.find(lk);
			if (it != byKey.end())
				for (const View* v : it->second) mix(v->data(), v->size());
		}
		const std::string same = g_pack->recipe(h, argv[3]);
		if (!same.empty()) shareMap = shareWater = same;
	}
	Model M;
	for (auto& [path, data] : files)
		if (shareMap.empty() && path.size() > 8 && path.find("/map/map/") != std::string::npos && path.compare(path.size() - 8, 8, "/map.bmd") == 0) {
			g_modelName = path;
			if (!loadModel(data, M, ident())) fprintf(stderr, "%s: not a model I can read\n", path.c_str());
			else fprintf(stderr, "%s: %zu triangles, %zu textures\n", path.c_str(), M.tris.size(), M.texs.size());
			// The map's untextured opaque pieces are wall bottoms sunk into the ground under other surfaces
			// (Bianco's "_merikomi": flat dark blue). From above they show only through gaps, as blue
			// patches; left out, the gap gets the ground colour instead.
			if ((g_hide && g_hideNear > 0) || g_seeThrough) {
				const char* growMat = g_seeThrough ? g_seeThrough : g_hide;
				// Only the piece holding the material's highest point: its triangles, then those touching them
				// (a vertex within g_hideNear), and so on. Separate crowns don't touch, so one is taken whole.
				std::vector<size_t> cand;
				for (size_t k = 0; k < M.tris.size(); k++)
					if (M.tris[k].tag >= 0 && M.tags[size_t(M.tris[k].tag)].find(growMat) != std::string::npos) cand.push_back(k);
				size_t top = SIZE_MAX;
				float best = -1e30f;
				for (size_t k : cand)
					for (const Vert& v : M.tris[k].v)
						if (v.p[1] > best) best = v.p[1], top = k;
				const float cell = g_hideNear > 0 ? g_hideNear : 30.f;  // (touching: a vertex this close)
				auto key = [&](const float* p) {
					return (int64_t(floorf(p[0] / cell)) * 73856093) ^ (int64_t(floorf(p[1] / cell)) * 19349663) ^ (int64_t(floorf(p[2] / cell)) * 83492791);
				};
				std::unordered_map<int64_t, std::vector<size_t>> grid;  // candidates by the cells of their vertices
				for (size_t k : cand)
					for (const Vert& v : M.tris[k].v) grid[key(v.p)].push_back(k);
				std::vector<uint8_t> taken(M.tris.size(), 0);
				std::vector<size_t> stack;
				if (top != SIZE_MAX) stack.push_back(top), taken[top] = 1;
				size_t n = 0;
				while (!stack.empty()) {
					const size_t k = stack.back(); stack.pop_back();
					M.tris[k].hidden = true, M.tris[k].seeThrough = g_seeThrough != nullptr, n++;
					for (const Vert& v : M.tris[k].v)
						for (int dx = -1; dx <= 1; dx++)
							for (int dy = -1; dy <= 1; dy++)
								for (int dz = -1; dz <= 1; dz++) {
									const float q[3] = {v.p[0] + dx * cell, v.p[1] + dy * cell, v.p[2] + dz * cell};
									auto it = grid.find(key(q));
									if (it == grid.end()) continue;
									for (size_t o : it->second) {
										if (taken[o]) continue;
										bool near = false;
										for (const Vert& w : M.tris[o].v) {
											const float ex = w.p[0] - v.p[0], ey = w.p[1] - v.p[1], ez = w.p[2] - v.p[2];
											if (ex * ex + ey * ey + ez * ez < cell * cell) { near = true; break; }
										}
										if (near) taken[o] = 1, stack.push_back(o);
									}
								}
				}
				fprintf(stderr, "  %zu of %zu triangles of '%s' touching its top (height %.0f) %s\n", n, cand.size(), growMat, best, g_seeThrough ? "drawn see-through" : "left out");
			} else if (g_hide) {
				size_t n = 0;
				auto hideMatch = [&](const std::string& name) {  // several name parts, split by '|'
					for (const char* p = g_hide; *p;) {
						const char* e = strchr(p, '|');
						const std::string part = e ? std::string(p, size_t(e - p)) : std::string(p);
						if (!part.empty() && name.find(part) != std::string::npos) return true;
						if (!e) break;
						p = e + 1;
					}
					return false;
				};
				for (Tri& t : M.tris)
					if (t.tag >= 0 && hideMatch(M.tags[size_t(t.tag)]) &&
					    (t.v[0].p[1] + t.v[1].p[1] + t.v[2].p[1]) / 3 > g_hideAbove) t.hidden = true, n++;
				fprintf(stderr, "  %zu triangles of '%s' left out (this stage's setting)\n", n, g_hide);
			}
			if (!getenv("MAPPREP_KEEPUNTEXTURED")) {
				size_t n = 0;
				for (Tri& t : M.tris)
					if (t.tex < 0 && !t.blend) {
						// (except pieces that are real scenery drawn in plain colour: Pinna Park's coaster rails)
						static const char* const kKeep[] = {"'_oMTR'", "'_blo'"};  // (coaster rails; a secret stage's
						                                                             // blocks, with palms on them)
						bool keep = false;
						for (const char* k : kKeep) keep |= t.tag >= 0 && M.tags[size_t(t.tag)].find(k) != std::string::npos;
						if (!keep) t.hidden = true, n++;
					}
				fprintf(stderr, "  %zu untextured triangles left out\n", n);
			}
		}
	{	// The water surface: in the game it shows the screen behind it (the bed), warped, with the hills and
		// sky reflected in it. A map can't reflect, so it is a see-through tint, the sky's light blue.
		auto it = files.find("/map/map/seaindirect.bmd");
		uint32_t tint = 0;  // RGBA, off: a tint over the bed didn't read as the lake; MAPPREP_WATER sets one
		if (const char* v = getenv("MAPPREP_WATER")) tint = uint32_t(strtoul(v, nullptr, 16));
		Model W;
		g_modelName = it != files.end() ? it->first : "";
		const bool lakeBed = getenv("MAPPREP_LAKEBED") != nullptr;
		if (it != files.end() && (lakeBed || tint) && !loadModel(it->second, W, ident())) it = files.end();  // (loaded only for those two)
		if (it != files.end() && lakeBed) {  // (off: with the mip fix the model's own layout reads right)
			// The lake bed: materials most of whose triangles lie under the water surface. Its texture runs
			// along the shore (a green band at one edge), and its shading darkens with depth, which from
			// above reads as a patchwork of flat facets. So it is laid straight down instead, evenly, at the
			// density the model gives it on average, in its average shade.
			std::map<int, std::vector<size_t>> byTag;
			for (size_t i = 0; i < M.tris.size(); i++)
				if (M.tris[i].tex >= 0 && !M.tris[i].blend && M.tris[i].tag >= 0) byTag[M.tris[i].tag].push_back(i);
			std::map<std::string, std::vector<size_t>> byMat;  // (the same material is one tag per draw)
			for (auto& [tg, v] : byTag) byMat[M.tags[size_t(tg)]].insert(byMat[M.tags[size_t(tg)]].end(), v.begin(), v.end());
			auto under = [&](const Tri& t) {
				float cx = 0, cy = 0, cz = 0;
				for (const Vert& v : t.v) cx += v.p[0] / 3, cy += v.p[1] / 3, cz += v.p[2] / 3;
				for (const Tri& w : W.tris) {
					const float* a = w.v[0].p; const float* b = w.v[1].p; const float* c = w.v[2].p;
					const float d = (b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2]);
					if (fabsf(d) < 1e-3f) continue;
					const float l1 = ((cx - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (cz - a[2])) / d;
					const float l2 = ((b[0] - a[0]) * (cz - a[2]) - (cx - a[0]) * (b[2] - a[2])) / d;
					if (l1 < 0 || l2 < 0 || l1 + l2 > 1) continue;
					if (a[1] + l1 * (b[1] - a[1]) + l2 * (c[1] - a[1]) > cy) return true;
				}
				return false;
			};
			for (auto& [name, idx] : byMat) {
				size_t n = 0;
				for (size_t i : idx) n += under(M.tris[i]);
				if (idx.size() < 10 || n * 2 < idx.size()) continue;
				double sum[4] = {0, 0, 0, 0}, dens = 0, area = 0;
				for (size_t i : idx) {
					const Tri& t = M.tris[i];
					for (const Vert& v : t.v) for (int k = 0; k < 4; k++) sum[k] += v.c[k];
					const float ax = t.v[1].p[0] - t.v[0].p[0], ay = t.v[1].p[1] - t.v[0].p[1], az = t.v[1].p[2] - t.v[0].p[2];
					const float bx = t.v[2].p[0] - t.v[0].p[0], by = t.v[2].p[1] - t.v[0].p[1], bz = t.v[2].p[2] - t.v[0].p[2];
					const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
					const float a3 = sqrtf(nx * nx + ny * ny + nz * nz);
					const float uva = fabsf((t.v[1].uv[0] - t.v[0].uv[0]) * (t.v[2].uv[1] - t.v[0].uv[1]) - (t.v[2].uv[0] - t.v[0].uv[0]) * (t.v[1].uv[1] - t.v[0].uv[1]));
					dens += sqrt(uva / (a3 + 1e-9)) * a3, area += a3;  // texture repeats per unit, by area
				}
				uint8_t mean[4];
				for (int k = 0; k < 4; k++) mean[k] = uint8_t(sum[k] / (idx.size() * 3) + 0.5);
				if (const char* sh = getenv("MAPPREP_LAKESHADE")) {  // RRGGBB: the shade instead of the average
					const uint32_t v = uint32_t(strtoul(sh, nullptr, 16));
					mean[0] = uint8_t(v >> 16), mean[1] = uint8_t(v >> 8), mean[2] = uint8_t(v);
				}
				const float per = area > 0 && dens > 0 ? float(area / dens) : 4000.f;  // world units per repeat
				for (size_t i : idx) {
					Tri& t = M.tris[i];
					t.flatShade = true, memcpy(t.flatVc, mean, 4), t.planar = per;
				}
				fprintf(stderr, "lake bed: %s, %zu of %zu triangles under water, shade %02x%02x%02x, one repeat per %.0f units\n",
				        name.c_str(), n, idx.size(), mean[0], mean[1], mean[2], per);
			}
		}
		if (it != files.end() && tint) {
			{
				for (Tri& t : W.tris) {
					t.tex = -1, t.tev = -1, t.alphaTest = false, t.twoSided = true;
					t.blend = true, t.bType = 1, t.bSrc = 4, t.bDst = 5;  // source alpha, one minus source alpha
					for (int k = 0; k < 4; k++) t.mat[k] = uint8_t(tint >> (24 - 8 * k));
					for (Vert& v : t.v) memset(v.c, 255, 4);
					M.tris.push_back(t);
				}
				fprintf(stderr, "%s: %zu water triangles\n", it->first.c_str(), W.tris.size());
			}
		}
	}
	if (const char* df = getenv("MAPPREP_DUMPFILE")) {  // debug: "<archive path>,<out>": one file of the archive
		const char* comma = strchr(df, ',');
		if (comma) {
			auto it = files.find(std::string(df, comma));
			if (it != files.end()) {
				FILE* o = fopen(comma + 1, "wb");
				if (o) fwrite(it->second.data(), 1, it->second.size(), o), fclose(o);
				fprintf(stderr, "wrote %s (%zu bytes)\n", comma + 1, it->second.size());
			} else fprintf(stderr, "%s: not in the archive\n", std::string(df, comma).c_str());
		}
	}
	if (const char* tp = getenv("MAPPREP_TEXPNG")) {  // debug: "<index>,<out.png>": a texture's top level
		int idx = atoi(tp);
		const char* out = strchr(tp, ',');
		if (out && idx >= 0 && idx < int(M.texs.size())) {
			const Tex& x = M.texs[size_t(idx)];
			Image ti;
			ti.w = int(x.w), ti.h = int(x.h), ti.rgba.assign(x.rgba.begin(), x.rgba.end()), ti.top.assign(x.rgba.size() / 4, 0);
			for (size_t i = 0; i < ti.rgba.size(); i += 4) ti.rgba[i + 3] = 255;
			writePng(out + 1, ti);
			fprintf(stderr, "texture %d: %ux%u wrap %d/%d\n", idx, x.w, x.h, x.wrapS, x.wrapT);
		}
	}
	if (const char* fs = getenv("MAPPREP_FLATSHADE")) {  // debug: "<substring of the material>[,mode]"
		double sum[4] = {0, 0, 0, 0};
		size_t n = 0;
		for (const Tri& t : M.tris)
			if (t.tag >= 0 && M.tags[size_t(t.tag)].find(fs) != std::string::npos)
				for (const Vert& v : t.v) { for (int k = 0; k < 4; k++) sum[k] += v.c[k]; n++; }
		if (n) {
			uint8_t mean[4];
			for (int k = 0; k < 4; k++) mean[k] = uint8_t(sum[k] / n + 0.5f);
			if (getenv("MAPPREP_FLATWHITE")) memset(mean, 255, 4);
			for (Tri& t : M.tris)
				if (t.tag >= 0 && M.tags[size_t(t.tag)].find(fs) != std::string::npos) t.flatShade = true, memcpy(t.flatVc, mean, 4);
			fprintf(stderr, "flat shade '%s': %zu vertices, mean %02x%02x%02x\n", fs, n, mean[0], mean[1], mean[2]);
		}
	}
	if (const char* extra = getenv("MAPPREP_EXTRA")) {  // debug: other models of the map folder, by name, comma-separated
		std::string list = extra;
		for (size_t a = 0; a <= list.size();) {
			size_t b = list.find(',', a);
			if (b == std::string::npos) b = list.size();
			const std::string path = "/map/map/" + list.substr(a, b - a) + ".bmd";
			a = b + 1;
			auto it = files.find(path);
			if (it == files.end()) { fprintf(stderr, "%s: not in the archive\n", path.c_str()); continue; }
			const size_t before = M.tris.size();
			g_modelName = path;
			if (!loadModel(it->second, M, ident())) { fprintf(stderr, "%s: not a model I can read\n", path.c_str()); continue; }
			float ylo = 1e30f, yhi = -1e30f;
			for (size_t k = before; k < M.tris.size(); k++)
				for (const Vert& v : M.tris[k].v) ylo = fminf(ylo, v.p[1]), yhi = fmaxf(yhi, v.p[1]);
			fprintf(stderr, "%s: %zu triangles, height %.0f..%.0f\n", path.c_str(), M.tris.size() - before, ylo, yhi);
		}
	}
	if (M.tris.empty() && shareMap.empty()) return 1;
	// the placed objects (scene.bin): each one's model, found by its key, at its place
	{
		std::map<std::string, const View*> bmds;  // lower-case file name without .bmd
		for (auto& [path, data] : files)
			if (path.size() > 4 && path.compare(path.size() - 4, 4, ".bmd") == 0 && path.compare(0, 5, "/map/") != 0) {
				std::string base = path.substr(path.rfind('/') + 1);
				base.resize(base.size() - 4);
				for (char& c : base) c = char(tolower(c));
				bmds.emplace(base, &data);
			}
		mark("map_model");
		if (getenv("MAPPREP_TIMES")) {  // what the model holds in memory
			size_t tb = 0, nt = 0;
			std::function<void(const Tex&)> add = [&](const Tex& x) { tb += x.rgba.capacity(); for (const Tex& m : x.mips) add(m); };
			for (const Tex& x : M.texs) add(x), nt++;
			std::vector<uint8_t> used(M.texs.size(), 0);
			for (const Tri& t : M.tris) if (t.tex >= 0 && size_t(t.tex) < used.size()) used[size_t(t.tex)] = 1;
			size_t ub = 0, nu = 0, big = 0;
			for (size_t k = 0; k < M.texs.size(); k++) {
				size_t b = 0;
				std::function<void(const Tex&)> one = [&](const Tex& x) { b += x.rgba.capacity(); for (const Tex& m : x.mips) one(m); };
				one(M.texs[k]);
				if (used[k]) ub += b, nu++;
				big = std::max(big, b);
			}
			fprintf(stderr, "model: %zu triangles (%zu MB), %zu textures (%zu MB with mips), %zu used (%zu MB), largest %zu KB\n", M.tris.size(),
			        M.tris.capacity() * sizeof(Tri) >> 20, nt, tb >> 20, nu, ub >> 20, big >> 10);
		}
		// A developer's marker: a white 1,000-unit square at x -12,000, z -14,000, 11,000 under the origin, in
		// the map model of the stages built of objects and of Bowser's arena. Never seen in play; drawn, it was
		// a white block in a corner, and the frame stretched to reach it (its material, '_oMTR', is also the
		// name of Pinna Park's real scenery, so it goes by where it is, not by name).
		{
			int n = 0;
			for (Tri& t : M.tris) {
				bool stub = t.tag >= 0 && M.tags[size_t(t.tag)].find("'_oMTR'") != std::string::npos;
				for (int v = 0; v < 3 && stub; v++)
					stub = fabsf(t.v[v].p[1] + 11000.f) < 1 && t.v[v].p[0] > -12001.f && t.v[v].p[0] < -10999.f &&
					       t.v[v].p[2] > -14001.f && t.v[v].p[2] < -12999.f;
				if (stub) t.hidden = true, n++;
			}
			if (n) fprintf(stderr, "developer's marker square left out (%d triangles)\n", n);
		}
		if (const char* q = getenv("MAPPREP_MATBOX")) {  // debug: where a material's triangles are
			float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}; int n = 0;
			for (const Tri& t : M.tris)
				if (t.tag >= 0 && M.tags[size_t(t.tag)].find(q) != std::string::npos)
					for (int v = 0; v < 3; v++, n++)
						for (int k = 0; k < 3; k++) lo[k] = fminf(lo[k], t.v[v].p[k]), hi[k] = fmaxf(hi[k], t.v[v].p[k]);
			if (n) fprintf(stderr, "matbox %s: %d tris x %.0f..%.0f y %.0f..%.0f z %.0f..%.0f\n", q, n / 3, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
		}
		std::vector<Placed> objs;
		std::string stagePrefix = argv[2];  // bianco0 -> bianco
		while (!stagePrefix.empty() && isdigit((unsigned char)stagePrefix.back())) stagePrefix.pop_back();
		for (char& c : stagePrefix) c = char(tolower(c));
		auto it = files.find("/map/scene.bin");
		if (it != files.end()) scanScene(it->second, objs);
		// (by the user's choice) Pianta Village's hanging bridge, baked into the map: its boards are made by
		// code, not placed (THangingBridge::loadAfter, this stage's numbers: 19 boards evenly from one end of
		// the bridge to the other, each tipped 15 degrees about x)
		if (stagePrefix == "monte")
			for (const Placed& h : std::vector<Placed>(objs))
				if (h.type == "HangingBridge")
					for (int i = 0; i < 19; i++) {
						const float t = float(i) / 18.f;
						Placed b;
						b.type = b.key = "HangingBridgeBoard";
						b.pos[0] = 0.f, b.pos[1] = -750.f * t, b.pos[2] = 11356.f + t * (17743.f - 11356.f);
						b.rot[0] = 15.f, b.rot[1] = b.rot[2] = 0.f;
						b.scl[0] = b.scl[1] = b.scl[2] = 1.f;
						objs.push_back(b);
					}
		int drawn = 0, missing = 0;
		std::map<std::string, int> missed;
		// the archive's paths in lower case, once (each object had lowered every path, twice for some)
		std::unordered_map<std::string, const View*> lower;
		for (auto& [path, data] : files) {
			std::string lp = path;
			for (char& c : lp) c = char(tolower(c));
			lower.emplace(lp, &data);  // (the first of two that lower the same: none on the disc)
		}
		auto lowerFind = [&](const std::string& lp) -> const View* { auto f = lower.find(lp); return f == lower.end() ? nullptr : f->second; };
		const View* stageBmt = lowerFind("/mapobj/" + stagePrefix + ".bmt");
		int fenceN = 0;  // (the turning fences met so far, in the scene's order)
		for (const Placed& o : objs) {
			if (getenv("MAPPREP_ALLOBJS")) fprintf(stderr, "  placed %s/%s%s rail '%s' at %.0f %.0f %.0f rot %.0f %.0f %.0f scale %.2f %.2f %.2f tint %06x\n", o.type.c_str(), o.key.c_str(), skipType(o.type) ? " (skipped)" : "", o.rail.c_str(), o.pos[0], o.pos[1], o.pos[2], o.rot[0], o.rot[1], o.rot[2], o.scl[0], o.scl[1], o.scl[2], o.tint);
			// (by the user's choice) the Sand Bird's body: the game makes a sand block at each of the bird model's
			// joints whose name has no "none" and names no coin (TSandBird::makeObjFromJointName), so each is a
			// mover, placed at its joint in the bird's rest pose
			// (by the user's choice) FLUDD lying on the Airstrip: not in the map picture, nor a mover
			if (o.key == "watergun_item") continue;
			// (by the user's choice) the big windmill's four platforms (TBigWindmill::load makes them, at nowhere
			// in particular; its control carries them round): movers, matched by order in the game
			if (o.type == "BigWindmill") {
				if (const View* blk = lowerFind("/mapobj/bigwindmillblock.bmd"))
					for (int i = 0; i < 4; i++) {
						Mover mv;
						mv.kind = "bigwindmillblock", mv.model = blk, mv.bmt = stageBmt;
						mv.scl[0] = mv.scl[1] = mv.scl[2] = 1;
						mv.x = o.pos[0], mv.z = o.pos[2], mv.yaw = 0;
						movers.push_back(mv);
					}
				else fprintf(stderr, "big windmill: no platform model\n");
			}
			if (o.type == "SandBird") {
				needAll(SIZE_MAX);
				const View* bm = lowerFind("/mapobj/sandbird.bmd");
				const View* blk = lowerFind("/mapobj/sandbirdblock.bmd");
				int blocks = 0;
				if (bm && blk) {
					const float dg = 32768.f / 180.f;
					const Mtx root = srt(o.scl[0], o.scl[1], o.scl[2], int16_t(o.rot[0] * dg), int16_t(o.rot[1] * dg), int16_t(o.rot[2] * dg), o.pos[0], o.pos[1], o.pos[2]);
					Model scratch;
					std::vector<Mtx> joints;
					const std::vector<std::string> names = jointNames(*bm);
					if (loadModel(*bm, scratch, root, stageBmt, nullptr, &joints))
						for (size_t j = 0; j < joints.size() && j < names.size(); j++) {
							const std::string& nm = names[j];
							if (nm.find("none") != std::string::npos || nm.find("coin") != std::string::npos || nm.find("dust") != std::string::npos) continue;
							Mover mv;
							mv.kind = "sandbirdblock", mv.model = blk, mv.bmt = stageBmt;
							mv.scl[0] = mv.scl[1] = mv.scl[2] = 1;
							mv.x = joints[j].m[0][3], mv.z = joints[j].m[2][3], mv.yaw = o.rot[1];
							movers.push_back(mv), blocks++;
						}
				}
				fprintf(stderr, "sand bird: %d blocks (%s, %s)\n", blocks, bm ? "bird" : "no bird model", blk ? "block" : "no block model");
				continue;
			}
			if ((skipType(o.type) && !isMover(o.type, o.rail, o.key)) || getenv("MAPPREP_NOOBJ")) continue;
			// the roulette arena's red peppers sit out on the void, where the map shows nothing else
			if (o.type == "ResetFruit" && strcmp(argv[2], "delfinoBoss") == 0) continue;
			if (const char* only = getenv("MAPPREP_ONLYOBJ"))
				if (o.type.find(only) == std::string::npos && o.key.find(only) == std::string::npos) continue;
			std::string k = o.key.empty() ? o.type : o.key;
			for (char& c : k) c = char(tolower(c));
			auto b = bmds.find(k);
			if (b == bmds.end()) {
				auto m = g_objTable.find(k);
				if (m != g_objTable.end()) b = bmds.find(m->second);
			}
			if (b == bmds.end()) {
				std::string t = o.type;
				for (char& c : t) c = char(tolower(c));
				b = bmds.find(t);
			}
			// (by the user's choice) the sea's goop that is part of the stage, not goop that can be washed off (Ricco
			// Harbor's and Noki Bay's: it hurts on touch and stays): its model is in the stage's map folder, which
			// the search above leaves out (the map's own models)
			if (b == bmds.end() && k.find("seapollution") != std::string::npos)
				if (const View* sp = lowerFind("/map/map/" + k + ".bmd")) b = bmds.emplace(k, sp).first;
			if (b == bmds.end()) {
				missing++, missed[o.key.empty() ? o.type : o.key]++;
				continue;
			}
			const float dg = 32768.f / 180.f;
			const Mtx root = srt(o.scl[0], o.scl[1], o.scl[2], int16_t(o.rot[0] * dg), int16_t(o.rot[1] * dg), int16_t(o.rot[2] * dg), o.pos[0], o.pos[1], o.pos[2]);
			// the material table: the object's own (key.bmt), else the stage's (/mapobj/<stage>.bmt)
			const View* bmt = lowerFind("/mapobj/" + b->first + ".bmt");
			if (!bmt) bmt = stageBmt;
			if (isMover(o.type, o.rail, o.key)) {
				Mover mv;
				mv.kind = b->first + (o.scl[0] != 1 || o.scl[1] != 1 || o.scl[2] != 1 ? "@" + std::to_string(o.scl[0]) : "");
				// stood on edge or tipped by its placing (a spinning star board laid flat): drawn so
				if (o.rot[0] != 0 || o.rot[2] != 0) mv.kind += "^" + std::to_string(int(o.rot[0])) + "," + std::to_string(int(o.rot[2]));
				// (the hanging bridge's boards, made by code: matched by their order, by this name)
				if (o.type == "HangingBridgeBoard") mv.kind = "hangingbridgeboard";
				mv.model = b->second, mv.bmt = bmt;
				memcpy(mv.scl, o.scl, sizeof mv.scl), mv.x = o.pos[0], mv.z = o.pos[2], mv.yaw = o.rot[1];
				mv.rx = o.rot[0], mv.rz = o.rot[2];
				mv.flips = o.type == "Manhole";
				mv.over = o.type == "YoshiBlock";
				// a Boo sprayed with juice hardens into a block (TSmallEnemy's juice block, "TelesaBlock")
				if (o.type.find("Telesa") != std::string::npos) mv.block = lowerFind("/mapobj/telesablock.bmd");
				mv.y = o.pos[1];
				{	// (by the user's choice) kinds left out of the map where the stage covers them: they cannot be
					// seen from above, and drawing them costs the map for nothing. Not every mover: a platform rides
					// in and out of cover
					static const char* const kHideCovered[] = {"Manhole"};
					for (const char* hk : kHideCovered) mv.hideCovered |= o.type == hk;
				}
				// a stage drawn in levels (Hotel Delfino's floors): listed only in the level whose heights hold where
				// it starts, so the game matches it there (each live object answers one listing) and the list stays
				// short (it was every level's movers in every level: 140 for the hotel, past the game's 128)
				// Levels that overlap (Pianta Village's: the village spans every height, the level under it only
				// the low ones): the narrowest holding it, as the game picks the level Mario is in
				// (by the user's eye) a turning fence and its lattice: on every level its height is in (the village's
				// map would show a hole where it stands), matched by their order in the scene: x NaN, z the group
				// (3 the lattices, 4 the frames, decomp patch 3ds-0079) x 1000 plus the fence's number
				const bool fence = o.type == "FenceRevolve";
				if (fence) mv.x = NAN, mv.z = float(4000 + fenceN++);
				if (g_nLayers > 0 && fence) {
					if (mv.y < g_floor || mv.y >= g_ceil) continue;
				} else if (g_nLayers > 0) {
					int own = -1;
					for (int k = 0; k < g_nLayers; k++)
						if (mv.y >= g_layers[k * 2] && mv.y < g_layers[k * 2 + 1] &&
						    (own < 0 || g_layers[k * 2 + 1] - g_layers[k * 2] < g_layers[own * 2 + 1] - g_layers[own * 2]))
							own = k;
					if (own < 0 || g_layers[own * 2] != g_floor || g_layers[own * 2 + 1] != g_ceil) continue;
				}
				movers.push_back(mv);
				// a turning fence's frame makes the lattice that flips in it (TRevolvingFenceOuter): a mover of
				// its own, where the frame is; both matched by their order (made by code, they start together)
				if (o.type == "FenceRevolve")
					if (const View* in = lowerFind("/mapobj/bamboofence_revolve_inner.bmd")) {
						Mover inner = mv;
						inner.kind = "bamboofence_revolve_inner" + mv.kind.substr(std::string("bamboofence_revolve_outer").size());
						inner.model = in;
						inner.z = mv.z - 1000.f;
						movers.push_back(inner);
					}
				if (!getenv("MAPPREP_MOVERS_IN")) continue;
			}
			// (an episode sharing a listed map: its drawn objects are that map's, only the ferris wheel's
			// gondolas are movers made from a drawn one)
			if (!shareMap.empty() && o.type != "FerrisWheel") continue;
			needAll(SIZE_MAX);
			g_modelName = b->first;
			std::vector<Mtx> joints;
			const size_t triFirst = M.tris.size(), texFirst = M.texs.size();
			if (loadModel(*b->second, M, root, bmt, nullptr, &joints)) {
				drawn++;
				// (by the user's choice) the sea's goop: its model lays a mask (a picture of where the goop lies, its
				// alpha) flat over its extent, through a texture setting the map leaves alone, so nearly all of it
				// failed its alpha test. Baked here as one flat picture over that extent: the goop's surface (the
				// model's own colour texture, repeated) where the mask holds goop, at the model's top.
				if (k.find("seapollution") != std::string::npos && M.tris.size() > triFirst) bakeSeaGoop(M, triFirst, texFirst);
				// its colour, as the game tints the model (a green block stays green on the map)
				if (o.tint != 0xFFFFFF)
					for (size_t i = triFirst; i < M.tris.size(); i++)
						for (int k = 0; k < 3; k++)
							M.tris[i].mat[k] = uint8_t((M.tris[i].mat[k] * ((o.tint >> (16 - 8 * k)) & 0xFF) + 127) / 255);
				if (o.type == "FerrisWheel") {
					// its gondolas (TFerrisWheel::initMapObj): one per joint after the wheel's root, each riding
					// its joint round the wheel, so movers
					const View* gm = lowerFind("/mapobj/ferrisgondola.bmd");
					for (size_t j = 1; gm && j < joints.size(); j++) {
						Mover mv;
						mv.kind = "ferrisgondola", mv.model = gm, mv.bmt = bmt;
						mv.scl[0] = mv.scl[1] = mv.scl[2] = 1;
						mv.x = joints[j].m[0][3], mv.z = joints[j].m[2][3], mv.yaw = o.rot[1];
						movers.push_back(mv);
					}
					fprintf(stderr, "ferris wheel: %zu gondolas\n", joints.empty() ? 0 : joints.size() - 1);
				}
				if (o.type == "Bathtub" && !joints.empty()) {
					// its five grips (TBathtub's setup, TBathtubGrip::calcRootMatrix): the tub's root joint, turned
					// to 360 * (i + 0.5) / 5 - 180 degrees about the vertical
					const View* gm = lowerFind("/mapobj/stand_break.bmd");
					int grips = 0;
					for (int i = 0; gm && i < 5; i++) {
						const float deg = 360.f * (0.5f + float(i)) / 5.f - 180.f;
						const Mtx turn = srt(1, 1, 1, 0, int16_t(deg * 32768.f / 180.f), 0, 0, 0, 0);
						grips += loadModel(*gm, M, mul(joints[0], turn), bmt) ? 1 : 0;
					}
					fprintf(stderr, "bathtub: %d grips\n", grips);
				}
				if (getenv("MAPPREP_OBJS")) fprintf(stderr, "  obj %s/%s at %.0f %.0f -> %s\n", o.type.c_str(), o.key.c_str(), o.pos[0], o.pos[2], b->first.c_str());
			}
		}
		fprintf(stderr, "objects: %zu placed, %d drawn, %d without a model\n", objs.size(), drawn, missing);
		if (getenv("MAPPREP_MOVERS")) {
			std::map<std::string, int> seen;
			for (const Placed& o : objs) {
				if (skipType(o.type)) continue;
				std::string lk = o.key.empty() ? o.type : o.key;
				for (char& ch : lk) ch = char(tolower(ch));
				auto it = g_objInfo.find(lk);
				char line[200];
				snprintf(line, sizeof line, "%-22s %-24s %s%s%s flags %08x", o.type.c_str(), o.key.c_str(),
				         it == g_objInfo.end() ? "(not in table) " : "", it != g_objInfo.end() && it->second.move ? "move " : "",
				         it != g_objInfo.end() && it->second.physical ? "physics " : "", it != g_objInfo.end() ? it->second.flags : 0);
				seen[line]++;
			}
			for (auto& [l, c] : seen) fprintf(stderr, "  %3d x %s\n", c, l.c_str());
		}
		if (getenv("MAPPREP_DEBUG")) {
			int n = 0;
			for (auto& [k, c] : missed)
				if (n++ < 40) fprintf(stderr, "  no model: %s x%d\n", k.c_str(), c);
		}
	}
	if (!shareMap.empty()) {  // (its movers known: made from what that map kept, nothing else read)
		const char* sameMap = shareMap.c_str();
		const char* sameWater = shareWater.c_str();
		const float scale = 1.f / kPackUnitsPerPixel;
		if (auto k = keptGet(sameMap)) {
			fprintf(stderr, "uses %s's map: only its movers made\n", sameMap);
			const float klo[3] = {k->lo0, 0, k->lo2};
			Image kimg;
			kimg.w = k->w, kimg.h = k->h;
			moversPart(klo, kimg, scale, false, k.get(), shareMap);
		} else
			fprintf(stderr, "uses %s's map, which kept nothing: no movers\n", sameMap);
		packName(g_rec.sameMap, sameMap), packName(g_rec.sameWater, sameWater), g_pack->map(g_rec);
		return 0;
	}
	float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
	BigVec<std::array<float, 9>> colTris;  // the collision's triangles: where the map is shown
	BigVec<std::array<float, 9>> colWater;  // those of its water surfaces (a stage with no sea model: pools)
	float colP90 = 0;                            // the collision's 90th-percentile height
	// the bounds: the collision's (where Mario can go), so the sea and the far scenery don't set the scale
	for (const Tri& t : M.tris)
		for (const Vert& v : t.v) lo[1] = fminf(lo[1], v.p[1]), hi[1] = fmaxf(hi[1], v.p[1]);
	{
		auto it = files.find("/map/map.col");
		if (it == files.end() || it->second.size() < 16) {
			fprintf(stderr, "no collision\n");
			return 1;
		}
		const uint8_t* c = it->second.data();
		if (const char* dump = getenv("MAPPREP_DUMPCOL")) {  // debug: the raw file, to work out its layout
			if (FILE* f = fopen(dump, "wb")) fwrite(c, 1, it->second.size(), f), fclose(f);
		}
		const uint32_t nv = be32(c), vo = be32(c + 4);
		if (vo + size_t(nv) * 12 > it->second.size()) {
			fprintf(stderr, "collision header unexpected\n");
			return 1;
		}
		// the 1st to 99th percentile of the collision's vertices: outer walls and sea floors far out don't count
		// The corners of a box around everything (a kill box: some secret stages' collision is a small course
		// and a box tens of thousands of units across, eight vertices of a few hundred, more than the 1% cut)
		// don't count either: vertices at an x extreme and a z extreme at once.
		float bx0 = 1e30f, bx1 = -1e30f, bz0 = 1e30f, bz1 = -1e30f;
		for (uint32_t i = 0; i < nv; i++) {
			const float x = bef(c + vo + i * 12), z = bef(c + vo + i * 12 + 8);
			bx0 = fminf(bx0, x), bx1 = fmaxf(bx1, x), bz0 = fminf(bz0, z), bz1 = fmaxf(bz1, z);
		}
		std::vector<float> xs, zs;
		for (uint32_t i = 0; i < nv; i++) {
			const float x = bef(c + vo + i * 12), z = bef(c + vo + i * 12 + 8);
			if ((x == bx0 || x == bx1) && (z == bz0 || z == bz1)) continue;
			xs.push_back(x), zs.push_back(z);
		}
		// (only when they would get past the cut: on a stage of thousands of vertices the 1% cut takes them
		// already, and leaving them out would only move the cut by a few vertices)
		if (xs.size() < 8 || size_t(nv) - xs.size() <= size_t(nv) / 100) {
			xs.clear(), zs.clear();
			for (uint32_t i = 0; i < nv; i++) xs.push_back(bef(c + vo + i * 12)), zs.push_back(bef(c + vo + i * 12 + 8));
		} else fprintf(stderr, "frame: %zu box corners of the collision left out\n", size_t(nv) - xs.size());
		std::sort(xs.begin(), xs.end()), std::sort(zs.begin(), zs.end());
		// (all of it on the hotel's pool mazes: their outer passages run along the collision's edge, and the
		// percentile cut trims them)
		const bool whole = strncmp(argv[2], "delfino", 7) == 0 || strcmp(argv[2], "mare_ex0") == 0;
		const size_t a = whole ? 0 : xs.size() / 100, b = xs.size() - 1 - (whole ? 0 : xs.size() / 100);
		lo[0] = xs[a], hi[0] = xs[b], lo[2] = zs[a], hi[2] = zs[b];
		// A stage built of objects over a flat plane (some secret stages: the map model is the plane's two
		// triangles, and so is the collision) is framed on what is drawn, its objects and movers, not on the
		// plane: the plane is tens of thousands of units across, and the course a small part of it.
		{
			size_t mapTris = 0;
			for (const Tri& t : M.tris)
				if (t.tag >= 0 && M.tags[size_t(t.tag)].compare(0, 16, "/map/map/map.bmd") == 0) mapTris++;
			if (mapTris <= 2) {
				float olo[2] = {1e30f, 1e30f}, ohi[2] = {-1e30f, -1e30f};
				for (const Tri& t : M.tris) {
					if (t.hidden || t.tag < 0 || M.tags[size_t(t.tag)].compare(0, 9, "/map/map/") == 0) continue;
					for (const Vert& v : t.v)
						olo[0] = fminf(olo[0], v.p[0]), ohi[0] = fmaxf(ohi[0], v.p[0]), olo[1] = fminf(olo[1], v.p[2]), ohi[1] = fmaxf(ohi[1], v.p[2]);
				}
				for (const Mover& mv : movers)
					olo[0] = fminf(olo[0], mv.x), ohi[0] = fmaxf(ohi[0], mv.x), olo[1] = fminf(olo[1], mv.z), ohi[1] = fmaxf(ohi[1], mv.z);
				if (olo[0] < ohi[0] && olo[1] < ohi[1]) {
					// all of it: the percentile cut above is for stray far triangles of a map model, and on a
					// course of objects it trims the course's ends
					lo[0] = olo[0], hi[0] = ohi[0], lo[2] = olo[1], hi[2] = ohi[1];
					fprintf(stderr, "framed on its objects: x %.0f..%.0f, z %.0f..%.0f\n", lo[0], hi[0], lo[2], hi[2]);
				}
			}
		}
		// (by the user's choice) the Sand Bird's course: Mario rides the bird far out over the sea from the round
		// platform the map would frame alone. The bird's route is in its code, not the scene file: the frame is
		// a fixed box around every place Mario was seen riding it (Azahar runs, 2026-12-20: x 5596..12659,
		// z -5019..4000) and the clouds it flies among (x -6900..7700, z -7000..4000), with room to spare.
		if (strcmp(argv[2], "mam_ex1") == 0) {
			lo[0] = fminf(lo[0], -8000.f), hi[0] = fmaxf(hi[0], 14000.f), lo[2] = fminf(lo[2], -8000.f), hi[2] = fmaxf(hi[2], 6000.f);
			fprintf(stderr, "framed on the bird's flight: x %.0f..%.0f, z %.0f..%.0f\n", lo[0], hi[0], lo[2], hi[2]);
		}
		const float pad = 0.04f * fmaxf(hi[0] - lo[0], hi[2] - lo[2]);
		lo[0] -= pad, hi[0] += pad, lo[2] -= pad, hi[2] += pad;
		// scenery that reaches past where Mario walks but belongs on the map (Pinna Park's coaster loops out
		// over the sea) widens the frame to take it in, with a little margin
		{
			static const char* const kInFrame[] = {"'_oMTR'"};
			float elo[2] = {1e30f, 1e30f}, ehi[2] = {-1e30f, -1e30f};
			for (const Tri& t : M.tris) {
				if (t.hidden || t.tag < 0) continue;
				bool in = false;
				for (const char* k : kInFrame) in |= M.tags[size_t(t.tag)].find(k) != std::string::npos;
				if (!in) continue;
				for (const Vert& v : t.v)
					elo[0] = fminf(elo[0], v.p[0]), ehi[0] = fmaxf(ehi[0], v.p[0]), elo[1] = fminf(elo[1], v.p[2]), ehi[1] = fmaxf(ehi[1], v.p[2]);
			}
			if (elo[0] < 1e29f) {
				const float m = 0.02f * fmaxf(hi[0] - lo[0], hi[2] - lo[2]);
				lo[0] = fminf(lo[0], elo[0] - m), hi[0] = fmaxf(hi[0], ehi[0] + m);
				lo[2] = fminf(lo[2], elo[1] - m), hi[2] = fmaxf(hi[2], ehi[1] + m);
			}
		}
		if (getenv("MAPPREP_FRAME")) g_frame = float(atof(getenv("MAPPREP_FRAME")));
		if (g_frame > 0) lo[0] = -g_frame, hi[0] = g_frame, lo[2] = g_frameZ - g_frame, hi[2] = g_frameZ + g_frame;
		if (g_frameRect[1] > g_frameRect[0]) lo[0] = g_frameRect[0], hi[0] = g_frameRect[1], lo[2] = g_frameRect[2], hi[2] = g_frameRect[3];
		// the triangle groups (0x18 each): type, triangle count, flags, then the offset of the triangles'
		// vertex indices (3 x u16 each), and of per-triangle terrain, unknown and state data
		const uint32_t ng = be32(c + 8), go = be32(c + 12);
		const size_t colSize = it->second.size();
		for (uint32_t g = 0; g < ng && go + (g + 1) * 0x18 <= colSize; g++) {
			const uint8_t* G = c + go + g * 0x18;
			const uint32_t nt = be16(G + 2), io = be32(G + 8), type = be16(G);
			if (io + size_t(nt) * 6 > colSize) continue;
			// (TBGCheckData::isWaterSurface: water, damaging water, sea, damaging sea, pool, indoor and shaded pool)
			const bool water = (type >= 0x100 && type <= 0x105) || type == 0x4104;
			for (uint32_t t = 0; t < nt; t++) {
				std::array<float, 9> tri;
				bool ok = true;
				for (int k = 0; k < 3; k++) {
					const uint32_t vi = be16(c + io + t * 6 + k * 2);
					if (vi >= nv) { ok = false; break; }
					for (int j = 0; j < 3; j++) tri[size_t(k * 3 + j)] = bef(c + vo + vi * 12 + j * 4);
				}
				if (ok) colTris.push_back(tri);
				if (ok && water) colWater.push_back(tri);
			}
		}
		std::vector<float> ys;
		for (uint32_t i = 0; i < nv; i++) ys.push_back(bef(c + vo + i * 12 + 4));
		std::sort(ys.begin(), ys.end());
		colP90 = ys[nv * 9 / 10];
		fprintf(stderr, "collision: %u vertices, height 1%% %.0f 50%% %.0f 90%% %.0f 99%% %.0f max %.0f\n", nv, ys[nv / 100], ys[nv / 2],
		        ys[nv * 9 / 10], ys[nv * 99 / 100], ys[nv - 1]);
	}
	mark("objects");
	const float spanX = hi[0] - lo[0], spanZ = hi[2] - lo[2];
	// MAPPREP_UPP: a fixed scale, world units a pixel, the same for every map (the pack's: Petey's arena,
	// 4,054 across, fits the bottom screen's 240 rows at 17), not the size argument's long side
	const char* upp = getenv("MAPPREP_UPP");
	const float scale = upp ? 1.f / float(atof(upp)) : g_pack ? 1.f / kPackUnitsPerPixel : float(size) / fmaxf(spanX, spanZ);
	Image img;
	img.w = int(spanX * scale) + 1, img.h = int(spanZ * scale) + 1;
	const size_t mapBytes = size_t(img.w) * img.h * 10 + (8u << 20);  // (what roomForMap tries, about)
	MemBudget::Hold memHold(mapBytes);  // (waits for room among the threads)
	if (g_pack && !roomForMap(img.w, img.h)) {
		fprintf(stderr, "mapprep: %s left out: no room for its %dx%d map (%zu MB of buffers)\n", argv[3], img.w, img.h, mapBytes >> 20);
		g_skipped++;
		return 3;
	}
	img.rgba.assign(size_t(img.w) * img.h * 4, 0);
	img.top.assign(size_t(img.w) * img.h, -1e30f);
	img.tag.assign(size_t(img.w) * img.h, -1);
	// The collision's footprint seen from above (where Mario can go), widened a little so the edges of
	// walls and banks count as inside.
	auto footprint = [&]() {
		// In strips of rows on the threads (as the drawing): each strip's rows are a multiple of 32, so no two
		// strips write the same word of a mask (a word is 32 pixels of one row or two).
		const int r = getenv("MAPPREP_MASKGROW") ? atoi(getenv("MAPPREP_MASKGROW")) : std::max(2, img.w / 200);
		Mask<1> mask(size_t(img.w) * img.h), grown(size_t(img.w) * img.h);
		struct Ctx {
			decltype(colTris)* tris;
			const float *lo;
			float scale, ceil;
			int w, h, r, rows, n;
			Mask<1>*mask, *grown;
			const uint32_t *first, *list;  // each strip's triangles: list[first[k]..first[k + 1])
			std::atomic<int> next{0};
		} c{&colTris, lo, scale, g_ceil, img.w, img.h, r, 0, 0, &mask, &grown, nullptr, nullptr};
		c.rows = 32 * std::max(1, (img.h + 32 * 4 * std::max(1, g_strips) - 1) / (32 * 4 * std::max(1, g_strips)));
		c.n = (img.h + c.rows - 1) / c.rows;
		// The triangles sorted into the strips they reach, once, rather than every strip testing them all
		// (the same rows as drawRows works out, so each strip draws exactly what it did)
		BigVec<uint32_t> first(size_t(c.n) + 1, 0), list;
		{
			auto rowsOf = [&](const std::array<float, 9>& T, int& a, int& b) {
				if (T[1] > g_ceil && T[4] > g_ceil && T[7] > g_ceil) return false;
				float sy[3];
				for (int i = 0; i < 3; i++) sy[i] = (T[size_t(i * 3 + 2)] - lo[2]) * scale;
				a = std::max(0, int(floorf(fminf(sy[0], fminf(sy[1], sy[2]))))), b = std::min(img.h - 1, int(ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2])))));
				return a <= b;
			};
			for (const auto& T : colTris) {
				int a, b;
				if (rowsOf(T, a, b))
					for (int k = a / c.rows; k <= b / c.rows; k++) first[size_t(k) + 1]++;
			}
			for (int k = 0; k < c.n; k++) first[size_t(k) + 1] += first[size_t(k)];
			list.assign(first[size_t(c.n)], 0);
			BigVec<uint32_t> at(first.begin(), first.end());
			for (size_t t = 0; t < colTris.size(); t++) {
				int a, b;
				if (rowsOf(colTris[t], a, b))
					for (int k = a / c.rows; k <= b / c.rows; k++) list[at[size_t(k)]++] = uint32_t(t);
			}
		}
		c.first = first.data(), c.list = list.data();
		auto drawRows = [](void* a) {  // the collision's triangles, straight down, into mask
			Ctx& c = *(Ctx*)a;
			for (int k; (k = c.next++) < c.n;) {
				const int y0 = k * c.rows, y1 = std::min(c.h, y0 + c.rows);
				for (uint32_t j = c.first[k]; j < c.first[k + 1]; j++) {
					const auto& T = (*c.tris)[c.list[j]];
					float sx[3], sy[3];
					for (int i = 0; i < 3; i++) sx[i] = (T[size_t(i * 3)] - c.lo[0]) * c.scale, sy[i] = (T[size_t(i * 3 + 2)] - c.lo[2]) * c.scale;
					if (T[1] > c.ceil && T[4] > c.ceil && T[7] > c.ceil) continue;
					int miny = int(floorf(fminf(sy[0], fminf(sy[1], sy[2])))), maxy = int(ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2]))));
					miny = miny < y0 ? y0 : miny, maxy = maxy > y1 - 1 ? y1 - 1 : maxy;
					if (miny > maxy) continue;
					const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
					int minx = int(floorf(fminf(sx[0], fminf(sx[1], sx[2])))), maxx = int(ceilf(fmaxf(sx[0], fmaxf(sx[1], sx[2]))));
					minx = minx < 0 ? 0 : minx, maxx = maxx > c.w - 1 ? c.w - 1 : maxx;
					if (minx > maxx) continue;  // (wholly beside the map)
					if (fabsf(area) < 1e-6f) {  // a wall seen edge-on: its line
						for (int y = miny; y <= maxy; y++) c.mask->setRun(size_t(y) * c.w + minx, size_t(y) * c.w + maxx + 1);
						continue;
					}
					// A row's pixels inside: an unbroken run. Its ends found from where each edge crosses the row,
					// then settled by the per-pixel test itself (so the same pixels as testing every one)
					for (int y = miny; y <= maxy; y++) {
						const float py = y + 0.5f;
						auto in = [&](int x) {
							const float px = x + 0.5f;
							const float w0 = ((sx[1] - px) * (sy[2] - py) - (sx[2] - px) * (sy[1] - py)) / area;
							const float w1 = ((sx[2] - px) * (sy[0] - py) - (sx[0] - px) * (sy[2] - py)) / area;
							return w0 >= 0 && w1 >= 0 && w0 + w1 <= 1;
						};
						// the crossings of the row by the edges: the run lies between the leftmost and rightmost
						float xs[3];
						int nx = 0;
						for (int e = 0; e < 3; e++) {
							const float ya = sy[e], yb = sy[(e + 1) % 3];
							if (ya == yb) { if (ya == py && nx < 2) xs[nx++] = sx[e], xs[nx++] = sx[(e + 1) % 3]; continue; }
							if ((ya - py) * (yb - py) > 0) continue;
							if (nx < 3) xs[nx++] = sx[e] + (sx[(e + 1) % 3] - sx[e]) * (py - ya) / (yb - ya);
						}
						if (nx == 0) continue;
						float l = xs[0], r = xs[0];
						for (int i = 1; i < nx && i < 3; i++) l = fminf(l, xs[i]), r = fmaxf(r, xs[i]);
						int a = std::max(minx, int(floorf(l - 0.5f))), b = std::min(maxx, int(ceilf(r - 0.5f)));
						// settled: moved in while outside, out while the next is inside
						while (a <= b && !in(a)) a++;
						while (a > minx && in(a - 1)) a--;
						while (b >= a && !in(b)) b--;
						while (b < maxx && b >= a && in(b + 1)) b++;
						if (a <= b) c.mask->setRun(size_t(y) * c.w + a, size_t(y) * c.w + b + 1);
					}
				}
			}
		};
		// widened by a disc of radius r: a pixel is in if a footprint pixel lies within r of it. Each source
		// row near a strip is widened sideways by 1, 2, ... r pixels in turn, 64 pixels a word, and each of
		// those ORed into the rows at the height whose half-chord it is (not a disc stamped at every pixel:
		// minutes on the large maps; nor each pixel counted against each of the 2r + 1 rows around it)
		auto growRows = [](void* a) {
			Ctx& c = *(Ctx*)a;
			const size_t W64 = (size_t(c.w) + 63) / 64;
			const uint64_t lastBits = (c.w & 63) ? (uint64_t(1) << (c.w & 63)) - 1 : ~uint64_t(0);
			std::vector<int> chord(size_t(c.r) + 1);
			for (int dy = 0; dy <= c.r; dy++) {
				int q = 0;
				while ((q + 1) * (q + 1) + dy * dy <= c.r * c.r) q++;
				chord[size_t(dy)] = q;
			}
			BigVec<uint64_t> acc(size_t(c.rows) * W64), d(W64), e(W64);
			for (int k; (k = c.next++) < c.n;) {
				const int y0 = k * c.rows, y1 = std::min(c.h, y0 + c.rows);
				std::fill(acc.begin(), acc.end(), 0);
				for (int sy = std::max(0, y0 - c.r); sy < std::min(c.h, y1 + c.r); sy++) {
					// the source row's bits, from its place in the mask (which runs on across rows)
					const size_t base = size_t(sy) * c.w;
					uint64_t any = 0;
					for (size_t j = 0; j < W64; j++) {
						const size_t bit = base + j * 64, wi = bit >> 5, sh = bit & 31;
						const auto& mw = c.mask->w;
						uint64_t v = uint64_t(mw[wi]) | (wi + 1 < mw.size() ? uint64_t(mw[wi + 1]) << 32 : 0);
						v >>= sh;
						if (sh && wi + 2 < mw.size()) v |= uint64_t(mw[wi + 2]) << (64 - sh);
						if (j + 1 == W64) v &= lastBits;
						d[j] = v, any |= v;
					}
					if (!any) continue;
					const int ya = std::max(y0, sy - c.r), yb = std::min(y1 - 1, sy + c.r);
					for (int q = 0;; q++) {
						for (int y = ya; y <= yb; y++)
							if (chord[size_t(y > sy ? y - sy : sy - y)] == q) {
								uint64_t* out = &acc[size_t(y - y0) * W64];
								for (size_t j = 0; j < W64; j++) out[j] |= d[j];
							}
						if (q == chord[0]) break;
						for (size_t j = 0; j < W64; j++)  // one pixel wider each side
							e[j] = d[j] | d[j] << 1 | (j ? d[j - 1] >> 63 : 0) | d[j] >> 1 | (j + 1 < W64 ? d[j + 1] << 63 : 0);
						e[W64 - 1] &= lastBits;
						d.swap(e);
					}
				}
				for (int y = y0; y < y1; y++) {
					const uint64_t* row = &acc[size_t(y - y0) * W64];
					const size_t at = size_t(y) * c.w;
					for (size_t j = 0; j < W64; j++)
						for (uint64_t v = row[j]; v; v &= v - 1) c.grown->set(at + j * 64 + size_t(__builtin_ctzll(v)));
				}
			}
		};
		const bool par = g_parallel && g_strips > 1;
		if (par) g_parallel(drawRows, &c, g_strips);
		else drawRows(&c);
		mark("T-fpdraw");
		c.next = 0;
		if (par) g_parallel(growRows, &c, g_strips);
		else growRows(&c);
		mark("T-fpgrow");
		return grown;
	};
	// (built once: the backdrop test and the water both use it)
	Mask<1> footprintCache;
	auto footprintOnce = [&]() -> const Mask<1>& {
		if (footprintCache.empty()) footprintCache = footprint();
		return footprintCache;
	};
	mark("img+collision");
	if (!getenv("MAPPREP_KEEPBACKDROP") && !g_keepBackdrop) {
		// Backdrop scenery that rises above the stage, outside its footprint (Plaza's Corona Mountain), is
		// left out: from above it covers the map's edge as a flat slab. Its gap fills from its edges. (Low
		// backdrop, like Bianco's slopes below the play area, stays: it reads as more land.)
		const Mask<1>& fp = footprintOnce();
		// per material (a slab of backdrop is one material): its share outside the footprint, its mean height
		std::map<std::string, std::array<double, 3>> mats;  // triangles, outside, height sum
		auto outside = [&](const Tri& t, float& cy) {
			float cx = 0, cz = 0;
			cy = 0;
			for (const Vert& v : t.v) cx += v.p[0] / 3, cy += v.p[1] / 3, cz += v.p[2] / 3;
			const int px = int((cx - lo[0]) * scale), py = int((cz - lo[2]) * scale);
			return px < 0 || py < 0 || px >= img.w || py >= img.h || !fp[size_t(py) * img.w + px];
		};
		for (const Tri& t : M.tris) {
			if (t.hidden || t.blend || t.tag < 0) continue;
			float cy;
			const bool out = outside(t, cy);
			auto& e = mats[M.tags[size_t(t.tag)]];
			e[0]++, e[1] += out, e[2] += cy;
		}
		size_t n = 0;
		std::set<std::string> gone;
		for (auto& [nm, e] : mats)
			if (e[1] >= 0.9 * e[0] && e[2] / e[0] > colP90) gone.insert(nm);
		for (Tri& t : M.tris)
			if (!t.hidden && t.tag >= 0 && gone.count(M.tags[size_t(t.tag)])) t.hidden = true, n++;
		for (const std::string& nm : gone) fprintf(stderr, "  backdrop left out: %s\n", nm.c_str());
		fprintf(stderr, "backdrop above the stage: %zu triangles left out (above %.0f)\n", n, colP90);
		if (getenv("MAPPREP_MATSTATS")) {  // debug: per material, the share outside the footprint and its heights
			std::map<std::string, std::array<double, 4>> st;  // count, outside, mean height, max height
			for (const Tri& t : M.tris) {
				if (t.tag < 0 || t.blend) continue;
				float cx = 0, cy = 0, cz = 0;
				for (const Vert& v : t.v) cx += v.p[0] / 3, cy += v.p[1] / 3, cz += v.p[2] / 3;
				const int px = int((cx - lo[0]) * scale), py = int((cz - lo[2]) * scale);
				const bool in = px >= 0 && py >= 0 && px < img.w && py < img.h;
				auto& e = st[M.tags[size_t(t.tag)]];
				e[0]++, e[1] += !in || !fp[size_t(py) * img.w + px], e[2] += cy, e[3] = std::max(e[3], double(cy));
			}
			for (auto& [nm, e] : st)
				if (e[1] / e[0] > (getenv("MAPPREP_MATSTATSALL") ? -1 : 0.5)) fprintf(stderr, "  outside %3.0f%% of %5.0f, height mean %6.0f max %6.0f: %s\n", 100 * e[1] / e[0], e[0], e[2] / e[0], e[3], nm.c_str());
		}
	}
	if (getenv("MAPPREP_FLOORHIST")) {  // debug: upward-facing area by height, to find a building's floors
		std::map<int, double> bins;
		for (const Tri& t : M.tris) {
			const float ax = t.v[1].p[0] - t.v[0].p[0], ay = t.v[1].p[1] - t.v[0].p[1], az = t.v[1].p[2] - t.v[0].p[2];
			const float bx = t.v[2].p[0] - t.v[0].p[0], by = t.v[2].p[1] - t.v[0].p[1], bz = t.v[2].p[2] - t.v[0].p[2];
			const float ny = az * bx - ax * bz;
			if (fabsf(ny) < 1e-3f) continue;
			bins[int(floorf((t.v[0].p[1] + t.v[1].p[1] + t.v[2].p[1]) / 3.f / 100.f)) * 100] += fabsf(ny) * 0.5;
			(void)ay, (void)by;
		}
		for (const auto& b : bins)
			if (b.second > 2e5) fprintf(stderr, "  floor area at %6d: %8.0f k\n", b.first, b.second / 1000);
	}
	// Pack mode: what this map is made from, hashed before anything is drawn (the stage's map files, the
	// geometry and textures of the map and every object on it, the movers, the frame and the settings).
	// Episodes that change nothing seen from above make the same map: the first one made is used again,
	// with nothing drawn, encoded or written.
	mark("backdrop");
	const char* tilesDir = getenv("MAPPREP_TILES");
	const bool pngs = (!tilesDir && !g_pack) || getenv("MAPPREP_PNG");
	std::string recipePath;
	if (tilesDir || g_pack) {
		uint64_t h = 1469598103934665603ull;
		auto mix = [&](const void* d, size_t n) {  // (8 bytes a multiply, not one: megabytes of model and textures a map)
			const uint8_t* q = (const uint8_t*)d;
			for (; n >= 8; n -= 8, q += 8) {
				uint64_t w;
				memcpy(&w, q, 8);
				h = (h ^ w) * 1099511628211ull, h ^= h >> 29;
			}
			for (; n; n--, q++) h = (h ^ *q) * 1099511628211ull;
		};
		auto mixv = [&](auto v) { mix(&v, sizeof v); };
		auto mixs = [&](const char* str) { if (str) mix(str, strlen(str) + 1); else mixv(0); };
		mixs("mapprep recipe 1");
		for (float v : {lo[0], lo[2], hi[0], hi[2], scale}) mixv(v);
		mixv(img.w), mixv(img.h);
		for (float v : {g_ceil, g_floor, g_face, g_waterFull, g_waterDeepAt, g_waterHaze, g_seeThroughKeep, g_outsideAbove,
		                g_caveDark, g_fade, g_lodBias})
			mixv(v);
		for (uint32_t v : {g_waterTint, g_waterDeep, g_voidTop, g_voidLower, g_outsideCol}) mixv(v);
		mixv(g_outsideBlack), mixv(g_outsideSky), mixs(g_seeThrough), mixs(g_hide);
		// (only the files that draw the map: an episode's cameras, particles and goop differ but draw nothing)
		for (const char* path : {"/map/map/map.bmd", "/map/map/map.bmt", "/map/map.col", "/map/map/sea.bmd",
		                         "/map/map/seaindirect.bmd", "/map/map/sky.bmd"}) {
			auto it = files.find(path);
			mixs(path), mixv(it == files.end() ? size_t(0) : it->second.size());
			if (it != files.end()) mix(it->second.data(), it->second.size());
		}
		for (const Tri& t : M.tris) {
			for (const Vert& v : t.v) mix(v.p, sizeof v.p), mix(v.c, sizeof v.c), mix(v.uv, sizeof v.uv);
			mixv(t.tex), mix(t.mat, 4), mixv(t.blend), mixv(t.alphaTest), mixv(t.bType), mixv(t.bSrc), mixv(t.bDst);
			mixv(t.twoSided), mixv(t.tag), mixv(t.hidden), mixv(t.seeThrough), mixv(t.over), mixv(t.flatShade), mixv(t.planar);
			mix(t.flatVc, 4), mixv(t.tev);
		}
		for (const Tex& t : M.texs)
			mixv(t.w), mixv(t.h), mix(t.src, t.src ? t.srcSize : 0), mix(t.pal, t.pal ? t.palSize : 0), mixv(t.wrapS), mixv(t.wrapT), mixv(t.fmt), mixv(t.fade);
		for (const Tev1& t : M.tevs) mix(&t, sizeof t);
		for (const std::string& t : M.tags) mixs(t.c_str());
		// (not the movers: drawn apart, on the map live, never into its pictures; each episode has its own)
		if (getenv("MAPPREP_RECIPEONLY")) { fprintf(stderr, "recipe %016llx\n", (unsigned long long)h); return 0; }
		if (g_pack) {
			const std::string same = shareListed ? std::string(sameMap) : g_pack->recipe(h, argv[3]);
			const std::string sameW = shareListed ? std::string(sameWater) : same;
			if (!same.empty()) {
				if (auto k = keptGet(same)) {
					fprintf(stderr, "same map as %s: only its movers made\n", same.c_str());
					const float klo[3] = {k->lo0, 0, k->lo2};
					Image kimg;
					kimg.w = k->w, kimg.h = k->h;
					moversPart(klo, kimg, scale, pngs, k.get(), same);
					packName(g_rec.sameMap, same), packName(g_rec.sameWater, sameW);
					if (!g_grid.empty()) g_rec.grid = g_pack->blob(g_grid.data(), g_grid.size() * 8);
					g_pack->map(g_rec);
					return 0;
				}
				if (!shareListed) {  // (its source kept nothing, or no longer: its pictures shared, no movers)
					fprintf(stderr, "same map as %s (recipe %016llx), nothing kept: no movers\n", same.c_str(), (unsigned long long)h);
					packName(g_rec.sameMap, same), packName(g_rec.sameWater, same), g_pack->map(g_rec);
					return 0;
				}
				fprintf(stderr, "uses %s's map, nothing kept: made whole\n", sameMap);
			}
		}
		char rp[600];
		snprintf(rp, sizeof rp, "%s/recipe-%016llx", tilesDir ? tilesDir : "", (unsigned long long)h);
		recipePath = rp;
		if (FILE* f = tilesDir ? fopen(rp, "rb") : nullptr) {
			char same[256] = {};
			fgets(same, sizeof same, f), fclose(f);
			fprintf(stderr, "same map as %s (recipe %016llx): nothing to make\n", same, (unsigned long long)h);
			return 0;
		}
	}
	mark("recipe");
	prepareTextures(M, lo[0], lo[2], scale);
	mark("textures");
	{	// MAPPREP_GPU: the solid pass on the GPU as well, compared (compare), or in its place (replace)
		static const char* const kGpu = getenv("MAPPREP_GPU");
		const bool replace = kGpu && g_gpuDraw && strcmp(kGpu, "replace") == 0;
		if (replace) {
			mark("textures");
			g_gpuFill = !getenv("MAPPREP_NOFILL") && !getenv("MAPPREP_CPUFILL");
			gpuCompare(M, img, lo[0], lo[2], scale, argv[3], 0, true);
			mark("gpu-solid");
		} else {
			const auto tc = std::chrono::steady_clock::now();
			rasterStrips(M, img, lo[0], lo[2], scale, false);
			if (kGpu && g_gpuDraw) {
				const uint32_t cpuMs = uint32_t(std::chrono::duration<double>(std::chrono::steady_clock::now() - tc).count() * 1000);
				mark("raster-solid");
				g_gpuFill = false;
				gpuCompare(M, img, lo[0], lo[2], scale, argv[3], cpuMs, false);
				mark("gpu-compare");
			}
		}
	}
	if (!getenv("MAPPREP_NOFILL") && !g_gpuFill) rasterStrips(M, img, lo[0], lo[2], scale, false, true);  // holes the face test left: filled from the other side
	mark("raster-fill");
	if (const char* fd = getenv("MAPPREP_FILLDUMP"); fd && strcmp(fd, argv[3]) == 0) {  // (debug: the picture after the fill pass)
		char path[256];
		snprintf(path, sizeof path, "%sfill-%s%s.ppm", getenv("MAPPREP_DUMPDIR") ? getenv("MAPPREP_DUMPDIR") : "", argv[3], g_gpuFill ? "-gpu" : "-cpu");
		if (FILE* f = fopen(path, "wb")) {
			fprintf(f, "P6 %d %d 255\n", img.w, img.h);
			std::vector<uint8_t> row(size_t(img.w) * 3);
			for (int y = 0; y < img.h; y++) {
				for (int x = 0; x < img.w; x++)
					for (int c = 0; c < 3; c++) row[size_t(x) * 3 + c] = img.rgba[(size_t(y) * img.w + x) * 4 + 3] ? img.rgba[(size_t(y) * img.w + x) * 4 + c] : 255;
				fwrite(row.data(), 1, row.size(), f);
			}
			fclose(f);
		}
	}
	if (!getenv("MAPPREP_NOBLEND")) rasterStrips(M, img, lo[0], lo[2], scale, true);
	mark("raster");
	{	// The ground colour: the average of the material that covers most of the map (Bianco's grass). The
		// map's holes take it, so they read as more ground; the bottom screen can use it around the map too.
		// (counted in a list by tag, not a std::map looked up at every pixel: the same sums, in the same order)
		std::vector<std::pair<size_t, std::array<double, 3>>> coverAt(M.tags.size(), {0, {0, 0, 0}});
		{	// (shared out among the threads, each piece's integer sums added in after: the same totals)
			std::mutex cm;
			const size_t nt = M.tags.size();
			forPieces(int(img.tag.size()), 1, [&](int a, int b) {
				std::vector<uint64_t> loc(nt * 4, 0);
				for (int i = a; i < b; i++) {
					const int tg = img.tag[size_t(i)];
					if (tg < 0 || !img.rgba[size_t(i) * 4 + 3]) continue;
					uint64_t* e = &loc[size_t(tg) * 4];
					e[0]++;
					for (int k = 0; k < 3; k++) e[1 + k] += img.rgba[size_t(i) * 4 + k];
				}
				std::lock_guard<std::mutex> g(cm);
				for (size_t t = 0; t < nt; t++)
					if (loc[t * 4]) {
						coverAt[t].first += loc[t * 4];
						for (int k = 0; k < 3; k++) coverAt[t].second[size_t(k)] += double(loc[t * 4 + 1 + k]);
					}
			});
		}
		// (one material is several tags, one per draw: grouped by name)
		std::map<std::string, std::pair<size_t, std::array<double, 3>>> byName;
		for (size_t tg = 0; tg < coverAt.size(); tg++) {
			const auto& e = coverAt[tg];
			if (!e.first) continue;  // (as the map held only the tags drawn)
			auto& b = byName[M.tags[size_t(tg)]];
			b.first += e.first;
			for (int k = 0; k < 3; k++) b.second[size_t(k)] += e.second[size_t(k)];
		}
		const std::pair<size_t, std::array<double, 3>>* best = nullptr;
		std::string bestName;
		for (auto& [nm, e] : byName)
			if (!best || e.first > best->first) best = &e, bestName = nm;
		if (best && best->first) {
			uint8_t g[3];
			for (int k = 0; k < 3; k++) g[k] = uint8_t(best->second[size_t(k)] / best->first + 0.5);
			// The holes take the colours at their edges, spread inward ring by ring, then smoothed: a hole in
			// Bianco's grass fills with grass, the Airstrip's open sea continues the sea at the map's edge.
			// (One colour for every stage left an edge where it met a sea floor of another shade.) Each hole
			// spreads only the edge of its largest neighbour, the material that covers the most of the map
			// among those around it: Plaza's sea, not the hill that also touches it or a dark canal bed.
			const int W = img.w, H = img.h;
			// (the fill's per-pixel state in one byte, not five: drawn before the fill; the hole state, 0 not
			// reached, 1 in the hole being filled, 2 in an earlier one; what the smoothing may average, the
			// fill and its seeds; and the spread's known and in-ring marks, cleared after each hole)
			enum : uint8_t { kWas = 1, kComp = 6, kSrc = 8, kKnown = 16, kRing = 32 };
			BigVec<uint8_t> fl(size_t(W) * H, 0);
			forPieces(W * H, 1, [&](int a, int b) { for (int i = a; i < b; i++) fl[size_t(i)] = img.rgba[size_t(i) * 4 + 3] != 0 ? kWas : 0; });
			auto was = [&](size_t i) { return (fl[i] & kWas) != 0; };
			auto comp = [&](size_t i) { return (fl[i] & kComp) >> 1; };
			auto setComp = [&](size_t i, int v) { fl[i] = uint8_t((fl[i] & ~kComp) | (v << 1)); };
			std::vector<std::string> nameOf(M.tags.size());  // tag -> material name, and its map coverage
			for (size_t k = 0; k < M.tags.size(); k++) nameOf[k] = M.tags[k];
			auto coverOf = [&](int tg) -> size_t {
				if (tg < 0) return 0;
				auto it = byName.find(nameOf[size_t(tg)]);
				return it == byName.end() ? 0 : it->second.first;
			};
			// (material names as numbers, in name order: the loops below compare and count integers, and visit
			// names in the same order the std::map of names did)
			std::vector<std::string> names(M.tags.begin(), M.tags.end());
			std::sort(names.begin(), names.end());
			names.erase(std::unique(names.begin(), names.end()), names.end());
			std::vector<int> tagName(M.tags.size());
			for (size_t k = 0; k < M.tags.size(); k++)
				tagName[k] = int(std::lower_bound(names.begin(), names.end(), M.tags[k]) - names.begin());
			std::vector<size_t> coverById(names.size(), 0);
			std::vector<uint8_t> isMapName(names.size(), 0);
			for (size_t k = 0; k < names.size(); k++) {
				auto it = byName.find(names[k]);
				coverById[k] = it == byName.end() ? 0 : it->second.first;
				isMapName[k] = names[k].compare(0, 9, "/map/map/") == 0;
			}
			// The holes: runs of undrawn pixels along each row (rows shared out among the threads), joined into
			// holes where runs on neighbouring rows touch, corners included. (Before, a hole was found by spreading
			// from pixel to pixel, one hole after another, on one thread.)
			struct Run { int y, x0, x1; };  // [x0, x1) on row y
			std::vector<std::vector<Run>> rowRuns(static_cast<size_t>(H));
			struct RunCtx {
				std::vector<std::vector<Run>>* rows;
				const uint8_t* fl;
				int W, H;
				std::atomic<int> next{0};
			} rc{&rowRuns, fl.data(), W, H};
			auto findRuns = [](void* a) {
				RunCtx& c = *(RunCtx*)a;
				for (int y; (y = c.next++) < c.H;) {
					auto& rr = (*c.rows)[size_t(y)];
					const uint8_t* row = c.fl + size_t(y) * c.W;
					for (int x = 0; x < c.W;) {
						if (row[x] & kWas) { x++; continue; }
						int e = x;
						while (e < c.W && !(row[e] & kWas)) e++;
						rr.push_back({y, x, e});
						x = e;
					}
				}
			};
			if (g_parallel && g_strips > 1) g_parallel(findRuns, &rc, g_strips);
			else findRuns(&rc);
			mark("h-runs");
			BigVec<uint32_t> rowFirst(size_t(H) + 1, 0);  // (the holes' lists are in the map area too: a hole is millions of pixels)
			for (int y = 0; y < H; y++) rowFirst[size_t(y) + 1] = rowFirst[size_t(y)] + uint32_t(rowRuns[size_t(y)].size());
			const uint32_t nRuns = rowFirst[size_t(H)];
			BigVec<uint32_t> parent(nRuns);
			for (uint32_t i = 0; i < nRuns; i++) parent[i] = i;
			auto root = [&](uint32_t i) {
				while (parent[i] != i) i = parent[i] = parent[parent[i]];
				return i;
			};
			for (int y = 0; y + 1 < H; y++) {  // runs touching on the next row, corners included
				const auto &A = rowRuns[size_t(y)], &B = rowRuns[size_t(y) + 1];
				size_t i = 0, j = 0;
				while (i < A.size() && j < B.size()) {
					if (A[i].x0 <= B[j].x1 && B[j].x0 <= A[i].x1) {
						const uint32_t ra = root(rowFirst[size_t(y)] + uint32_t(i)), rb = root(rowFirst[size_t(y) + 1] + uint32_t(j));
						if (ra != rb) parent[std::max(ra, rb)] = std::min(ra, rb);
					}
					if (A[i].x1 < B[j].x1) i++;
					else j++;
				}
			}
			// each hole's runs, the holes in the order their first pixel comes in the map
			BigVec<uint32_t> holeOf(nRuns), holeFirst, holeRuns(nRuns);
			{
				BigVec<uint32_t> idOfRoot(nRuns, UINT32_MAX), count;
				for (uint32_t i = 0; i < nRuns; i++) {
					const uint32_t r0 = root(i);
					if (idOfRoot[r0] == UINT32_MAX) idOfRoot[r0] = uint32_t(count.size()), count.push_back(0);
					holeOf[i] = idOfRoot[r0], count[holeOf[i]]++;
				}
				holeFirst.assign(count.size() + 1, 0);
				for (size_t h = 0; h < count.size(); h++) holeFirst[h + 1] = holeFirst[h] + count[h];
				BigVec<uint32_t> at(holeFirst.begin(), holeFirst.end() - 1);
				for (uint32_t i = 0; i < nRuns; i++) holeRuns[at[holeOf[i]]++] = i;
			}
			BigVec<uint32_t>().swap(parent);
			BigVec<uint32_t>().swap(holeOf);
			const size_t nHoles = holeFirst.size() - 1;
			mark("h-join");
			// Each hole filled on its own (shared out among the threads, the largest first): holes never touch,
			// so a hole reads only its own pixels and drawn ones, and what it writes no other hole reads. (The
			// one byte two holes may both mark is a drawn seed's kSrc: set with an atomic or.)
			static const bool kStepLog = getenv("MAPPREP_STEPLOG") != nullptr;
			if (kStepLog) fprintf(stderr, "mapprep: h-fill: %zu holes, %zu rows\n", size_t(nHoles), rowFirst.size());
			BigVec<size_t> holeSize(nHoles, 0);
			for (size_t h = 0; h < nHoles; h++)
				for (uint32_t k = holeFirst[h]; k < holeFirst[h + 1]; k++) {
					const uint32_t ri = holeRuns[k];
					int y = int(std::upper_bound(rowFirst.begin(), rowFirst.end(), ri) - rowFirst.begin()) - 1;
					const Run& R = rowRuns[size_t(y)][ri - rowFirst[size_t(y)]];
					holeSize[h] += size_t(R.x1 - R.x0);
				}
			if (kStepLog) fprintf(stderr, "mapprep: h-fill: sizes\n");
			BigVec<uint32_t> holeOrder(nHoles);
			for (size_t h = 0; h < nHoles; h++) holeOrder[h] = uint32_t(h);
			std::stable_sort(holeOrder.begin(), holeOrder.end(), [&](uint32_t a, uint32_t b) { return holeSize[a] > holeSize[b]; });
			struct HoleCtx {
				std::function<void(size_t, std::vector<size_t>&, std::vector<int>&)> fill;
				const BigVec<uint32_t>* order;
				std::atomic<size_t> next{0};
				size_t nNames;
			} hc;
			std::atomic<size_t> filledAll{0};
			std::atomic<int> holesAll{0};
			const uint32_t voidCol = g_ceil < 1e29f ? g_voidLower : g_voidTop;
			const bool outsideFills = g_outsideBlack && !getenv("MAPPREP_NOOUTSIDE") && g_outsideAbove >= 1e29f;
			// What "outside the walls" below will paint over, known now: its flood from the map's edges over
			// holes and anything high (a hole's pixels have no material, so they are on its way whether filled
			// or not). A hole it covers whole is not filled (Corona's arena: two million pixels filled, then
			// painted black). (The paint itself floods again, after the see-through surfaces, as before.)
			Mask<1> outEarly;  // (only for a large hole: the flood costs about what a few small holes' fill does)
			if (g_outsideBlack && !getenv("MAPPREP_NOOUTSIDE") && !holeOrder.empty() && holeSize[holeOrder[0]] > 65536) {
				floodOutside(W, H, outEarly, [&](size_t i) { return img.rgba[i * 4 + 3] == 0 || img.tag[i] < 0 || img.top[i] > g_outsideAbove; });
			}
			const bool logHoles = getenv("MAPPREP_HOLES") != nullptr;
			hc.order = &holeOrder, hc.nNames = names.size();
			hc.fill = [&](size_t h, std::vector<size_t>& edgeCnt, std::vector<int>& edgeIds) {
				if (!outEarly.empty()) {  // (painted over whole by the outside: left as it is)
					bool all = true;
					for (uint32_t k = holeFirst[h]; k < holeFirst[h + 1] && all; k++) {
						const uint32_t ri = holeRuns[k];
						const int y = int(std::upper_bound(rowFirst.begin(), rowFirst.end(), ri) - rowFirst.begin()) - 1;
						const Run& R = rowRuns[size_t(y)][ri - rowFirst[size_t(y)]];
						for (int x = R.x0; x < R.x1 && all; x++) all = outEarly[size_t(y) * W + x] != 0;
					}
					if (all) {
						if (logHoles) fprintf(stderr, "  hole of %u pixels: painted by the outside after, left\n", unsigned(holeSize[h]));
						holesAll++;
						return;
					}
				}
				if (outsideFills) {  // (reaching the map's edge, from its runs: left to the outside fill, as below, before
					                 // listing its pixels: the arenas' and secret stages' outside is millions of them)
					bool edge = false;
					for (uint32_t k = holeFirst[h]; k < holeFirst[h + 1] && !edge; k++) {
						const uint32_t ri = holeRuns[k];
						const int y = int(std::upper_bound(rowFirst.begin(), rowFirst.end(), ri) - rowFirst.begin()) - 1;
						const Run& R = rowRuns[size_t(y)][ri - rowFirst[size_t(y)]];
						edge = R.x0 == 0 || R.x1 == W || y == 0 || y == H - 1;
					}
					if (edge) {
						holesAll++;
						return;
					}
				}
				// (pixels as (y << 16 | x): the ARM11 has no divide, and i % W, i / W for each was a call)
				auto I = [W](int p) { return (p >> 16) * W + (p & 0xFFFF); };
				BigVec<int> px;
				px.reserve(holeSize[h]);
				for (uint32_t k = holeFirst[h]; k < holeFirst[h + 1]; k++) {
					const uint32_t ri = holeRuns[k];
					int y = int(std::upper_bound(rowFirst.begin(), rowFirst.end(), ri) - rowFirst.begin()) - 1;
					const Run& R = rowRuns[size_t(y)][ri - rowFirst[size_t(y)]];
					for (int x = R.x0; x < R.x1; x++) px.push_back(y << 16 | x);
				}
				for (int i2 : px) setComp(size_t(I(i2)), 1);
				// its edge's materials (each drawn neighbour counted once for each hole pixel beside it)
				for (int id : edgeIds) edgeCnt[size_t(id)] = 0;
				edgeIds.clear();
				for (int i2 : px) {
					const int x = i2 & 0xFFFF, y = i2 >> 16;
					for (int dy = -1; dy <= 1; dy++)
						for (int dx = -1; dx <= 1; dx++) {
							const int xx = x + dx, yy = y + dy;
							if ((!dx && !dy) || xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
							const int j2 = yy * W + xx;
							if (was(size_t(j2)) && img.tag[size_t(j2)] >= 0) {
								const int id = tagName[size_t(img.tag[size_t(j2)])];
								if (!edgeCnt[size_t(id)]++) edgeIds.push_back(id);
							}
						}
				}
				std::sort(edgeIds.begin(), edgeIds.end());
				{	// a hole reaching the map's edge, on a stage with a void colour: the void, one flat colour
					bool edge = false;
					for (int i2 : px) {
						const int x = i2 & 0xFFFF, y = i2 >> 16;
						if (x == 0 || y == 0 || x == W - 1 || y == H - 1) { edge = true; break; }
					}
					// (holes bordered mostly by an object, like the bamboo fences' middles, are the object's own
					// and fill from it as usual; holes bordered by the map's leaves, grass and trunk are the void)
					size_t mapEdge = 0, objEdge = 0;
					for (int id : edgeIds) (isMapName[size_t(id)] ? mapEdge : objEdge) += edgeCnt[size_t(id)];
					// a hole reaching the map's edge where the outside fill will paint it (the secret stages' sky, the
					// arenas' dark): left as it is, not filled ring by ring first (millions of pixels on the large ones)
					if (edge && outsideFills) {
						holesAll++;
						return;
					}
					if (voidCol && mapEdge >= objEdge) {
						for (int i2 : px) {
							uint8_t* o = &img.rgba[size_t(I(i2)) * 4];
							o[0] = uint8_t(voidCol >> 16), o[1] = uint8_t(voidCol >> 8), o[2] = uint8_t(voidCol), o[3] = 255;
						}
						filledAll += px.size();
						if (logHoles) fprintf(stderr, "  hole of %zu pixels: the void, %06x\n", px.size(), voidCol);
						holesAll++;
						return;
					}
				}
				int pick = -1;
				size_t pickCover = 0;
				for (int id : edgeIds) {
					const size_t c = coverById[size_t(id)];
					if (edgeCnt[size_t(id)] >= 8 && c > pickCover) pickCover = c, pick = id;  // (a few stray pixels don't count)
				}
				// known: the picked material's pixels (all drawn pixels when there is none), then the filled
				auto isSeed = [&](int j2) {
					return was(size_t(j2)) && (pick < 0 || (img.tag[size_t(j2)] >= 0 && tagName[size_t(img.tag[size_t(j2)])] == pick));
				};
				BigVec<int> ring, next;
				for (int pass = 0; pass < 2 && ring.empty(); pass++) {
					if (pass) {
						if (pick < 0) break;
						pick = -1;  // (the picked edge too thin to seed: all the edge)
					}
					for (int i2 : px) {
						const int x = i2 & 0xFFFF, y = i2 >> 16;
						bool seed = false;
						for (int dy = -1; dy <= 1 && !seed; dy++)
							for (int dx = -1; dx <= 1 && !seed; dx++) {
								const int xx = x + dx, yy = y + dy;
								if (xx >= 0 && yy >= 0 && xx < W && yy < H && isSeed(yy * W + xx)) seed = true;
							}
						if (seed) ring.push_back(i2);
					}
				}
				for (int i2 : ring) fl[size_t(I(i2))] |= kRing;
				for (int i2 : ring) {  // the seeds next to the hole
					const int x = i2 & 0xFFFF, y = i2 >> 16;
					for (int dy = -1; dy <= 1; dy++)
						for (int dx = -1; dx <= 1; dx++) {
							const int xx = x + dx, yy = y + dy;
							if (xx >= 0 && yy >= 0 && xx < W && yy < H && isSeed(yy * W + xx))
								__atomic_fetch_or(&fl[size_t(yy * W + xx)], uint8_t(kSrc), __ATOMIC_RELAXED);
						}
				}
				for (int i2 : px) fl[size_t(I(i2))] |= kSrc;
				size_t filled = 0;
				// A large hole: its first kNearRings rings as below, the rest at a quarter of the size (cells of
				// 4x4 pixels) and blended back up (a sixteenth of the work on the arenas' and beaches' holes of a
				// million pixels and more; the fill is the edge's colours spread smooth, its middle has no detail)
				const int kNearRings = 8;
				const bool coarse = px.size() > 65536 && !getenv("MAPPREP_FULLFILL");
				int rings = 0;
				while (!ring.empty() && !(coarse && rings >= kNearRings)) {
					rings++;
					for (int i2 : ring) {  // the mean of the known neighbours (this ring's own are not known yet)
						const int x = i2 & 0xFFFF, y = i2 >> 16;
						int sum[3] = {0, 0, 0}, n = 0;
						for (int dy = -1; dy <= 1; dy++)
							for (int dx = -1; dx <= 1; dx++) {
								const int xx = x + dx, yy = y + dy;
								if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
								const int j2 = yy * W + xx;
								if (!(fl[size_t(j2)] & kKnown) && !isSeed(j2)) continue;
								for (int k = 0; k < 3; k++) sum[k] += img.rgba[size_t(j2) * 4 + k];
								n++;
							}
						const size_t o = size_t(I(i2)) * 4;
						for (int k = 0; k < 3; k++) img.rgba[o + k] = uint8_t(n ? sum[k] / n : g[k]);
					}
					for (int i2 : ring) {
						const size_t i = size_t(I(i2));
						fl[i] |= kKnown, img.rgba[i * 4 + 3] = 255, filled++;
					}
					next.clear();
					for (int i2 : ring) {
						const int x = i2 & 0xFFFF, y = i2 >> 16;
						for (int dy = -1; dy <= 1; dy++)
							for (int dx = -1; dx <= 1; dx++) {
								const int xx = x + dx, yy = y + dy;
								if (xx < 0 || yy < 0 || xx >= W || yy >= H) continue;
								const int j2 = yy * W + xx;
								if (comp(size_t(j2)) == 1 && !(fl[size_t(j2)] & (kKnown | kRing))) fl[size_t(j2)] |= kRing, next.push_back(yy << 16 | xx);
							}
					}
					ring.swap(next);
				}
				if (!ring.empty()) {  // (coarse: the rest of the hole)
					int bx0 = W, by0 = H, bx1 = 0, by1 = 0;
					for (int i2 : px) {
						const int x = i2 & 0xFFFF, y = i2 >> 16;
						bx0 = std::min(bx0, x), by0 = std::min(by0, y), bx1 = std::max(bx1, x), by1 = std::max(by1, y);
					}
					bx0 = std::max(0, bx0 - 1), by0 = std::max(0, by0 - 1), bx1 = std::min(W - 1, bx1 + 1), by1 = std::min(H - 1, by1 + 1);
					const int cw = (bx1 - bx0) / 4 + 1, ch = (by1 - by0) / 4 + 1;
					// each cell: its known pixels' mean (filled here, or the seeds), else to fill when it holds the rest
					BigVec<uint32_t> cs(size_t(cw) * ch * 3, 0);
					BigVec<uint8_t> cst(size_t(cw) * ch, 0);  // 0 none, 1 known, 2 to fill, 3 filled
					BigVec<uint16_t> cn(size_t(cw) * ch, 0);
					for (int y = by0; y <= by1; y++)
						for (int x = bx0; x <= bx1; x++) {
							const size_t i = size_t(y) * W + x, c = size_t((y - by0) / 4) * cw + (x - bx0) / 4;
							const bool mine = comp(i) == 1;
							if ((mine && (fl[i] & kKnown)) || (!mine && isSeed(int(i)))) {
								for (int k = 0; k < 3; k++) cs[c * 3 + k] += img.rgba[i * 4 + k];
								cn[c]++;
							}
						}
					for (size_t c = 0; c < cst.size(); c++)
						if (cn[c]) cst[c] = 1;
					for (int i2 : px) {
						const size_t i = size_t(I(i2));
						if (fl[i] & kKnown) continue;
						const size_t c = size_t(((i2 >> 16) - by0) / 4) * cw + ((i2 & 0xFFFF) - bx0) / 4;
						if (cst[c] == 0) cst[c] = 2;
					}
					for (size_t c = 0; c < cst.size(); c++)
						if (cst[c] == 1)
							for (int k = 0; k < 3; k++) cs[c * 3 + k] /= cn[c];
					// the cells' rings: each the mean of its known (or filled) neighbours, as the pixels' are
					std::vector<int> cr, cnext;
					for (int cy = 0; cy < ch; cy++)
						for (int cx = 0; cx < cw; cx++) {
							if (cst[size_t(cy) * cw + cx] != 2) continue;
							bool by = false;
							for (int dy = -1; dy <= 1 && !by; dy++)
								for (int dx = -1; dx <= 1 && !by; dx++) {
									const int xx = cx + dx, yy = cy + dy;
									by = xx >= 0 && yy >= 0 && xx < cw && yy < ch && cst[size_t(yy) * cw + xx] == 1;
								}
							if (by) cr.push_back(cy << 16 | cx), cst[size_t(cy) * cw + cx] = 4;  // (4: in the ring)
						}
					while (!cr.empty()) {
						for (int q : cr) {
							const int cx = q & 0xFFFF, cy = q >> 16;
							uint32_t sum[3] = {0, 0, 0}, nn = 0;
							for (int dy = -1; dy <= 1; dy++)
								for (int dx = -1; dx <= 1; dx++) {
									const int xx = cx + dx, yy = cy + dy;
									if (xx < 0 || yy < 0 || xx >= cw || yy >= ch) continue;
									const size_t c = size_t(yy) * cw + xx;
									if (cst[c] != 1 && cst[c] != 3) continue;
									for (int k = 0; k < 3; k++) sum[k] += cs[c * 3 + k];
									nn++;
								}
							const size_t c = size_t(cy) * cw + cx;
							for (int k = 0; k < 3; k++) cs[c * 3 + k] = nn ? sum[k] / nn : g[k];
						}
						for (int q : cr) cst[size_t(q >> 16) * cw + (q & 0xFFFF)] = 3;
						cnext.clear();
						for (int q : cr) {
							const int cx = q & 0xFFFF, cy = q >> 16;
							for (int dy = -1; dy <= 1; dy++)
								for (int dx = -1; dx <= 1; dx++) {
									const int xx = cx + dx, yy = cy + dy;
									if (xx < 0 || yy < 0 || xx >= cw || yy >= ch) continue;
									uint8_t& st = cst[size_t(yy) * cw + xx];
									if (st == 2) st = 4, cnext.push_back(yy << 16 | xx);
								}
						}
						cr.swap(cnext);
					}
					// each pixel left: blended between the four nearest cells' centres (those with a colour)
					for (int i2 : px) {
						const size_t i = size_t(I(i2));
						if (fl[i] & kKnown) continue;
						const int x = i2 & 0xFFFF, y = i2 >> 16;
						const float fx = (x - bx0 - 1.5f) / 4.f, fy = (y - by0 - 1.5f) / 4.f;
						const int x0 = int(floorf(fx)), y0 = int(floorf(fy));
						const float tx = fx - x0, ty = fy - y0;
						float sum[3] = {0, 0, 0}, wsum = 0;
						for (int k2 = 0; k2 < 4; k2++) {
							const int cx = x0 + (k2 & 1), cy = y0 + (k2 >> 1);
							if (cx < 0 || cy < 0 || cx >= cw || cy >= ch) continue;
							const size_t c = size_t(cy) * cw + cx;
							if (cst[c] != 1 && cst[c] != 3) continue;
							const float w = ((k2 & 1) ? tx : 1.f - tx) * ((k2 >> 1) ? ty : 1.f - ty);
							if (w <= 0.f) continue;
							for (int k = 0; k < 3; k++) sum[k] += w * float(cs[c * 3 + k]);
							wsum += w;
						}
						uint8_t* o = &img.rgba[i * 4];
						if (wsum > 0.f)
							for (int k = 0; k < 3; k++) o[k] = uint8_t(std::min(255.f, sum[k] / wsum + 0.5f));
						else {
							const size_t c = size_t((y - by0) / 4) * cw + (x - bx0) / 4;
							for (int k = 0; k < 3; k++) o[k] = (cst[c] == 1 || cst[c] == 3) ? uint8_t(cs[c * 3 + k]) : g[k];
						}
						o[3] = 255, filled++;
					}
					for (int i2 : ring) fl[size_t(I(i2))] &= uint8_t(~kRing);
					ring.clear();
				}
				filledAll += filled;
				if (logHoles && px.size() > 50)
					fprintf(stderr, "  hole of %zu pixels: filled from %s (%d rings%s)\n", px.size(), pick < 0 ? "all its edge" : names[size_t(pick)].c_str(), rings,
					        coarse ? ", the rest coarse" : "");
				for (int i2 : px) fl[size_t(I(i2))] = uint8_t((fl[size_t(I(i2))] & ~(kKnown | kRing | kComp)) | (2 << 1));
				holesAll++;
			};
			auto fillHoles = [](void* a) {
				HoleCtx& c = *(HoleCtx*)a;
				std::vector<size_t> edgeCnt(c.nNames, 0);
				std::vector<int> edgeIds;
				for (size_t k; (k = c.next++) < c.order->size();) c.fill((*c.order)[k], edgeCnt, edgeIds);
			};
			if (kStepLog) fprintf(stderr, "mapprep: h-fill: sorted, filling\n");
			if (g_parallel && g_strips > 1) g_parallel(fillHoles, &hc, g_strips);
			else fillHoles(&hc);
			const size_t filled = filledAll;
			mark("h-fill");
			const int holes = holesAll;
			(void)holes;
			(void)coverOf;
			// smoothed: box blurs over the filled pixels only (the drawn map is left as it is)
			const int passes = 4, r = std::max(2, W / 128);
			// (each line's window from running sums of the fill's colours and count: the same totals as adding
			// up the 2r + 1 pixels around every pixel, at one step a pixel)
			// (a pass along a line reads only that line's pixels: a copy of the line, not of the whole image)
			// (a pass's lines are apart: shared out among the threads, a line at a time)
			struct Blur {
				Image* img;
				const uint8_t* fl;
				int W, H, r, dir;
				std::atomic<int> next{0};
			} bc{&img, fl.data(), W, H, r, 0};
			auto blurLines = [](void* a) {
				Blur& c = *(Blur*)a;
				const int W = c.W, H = c.H, r = c.r, dir = c.dir;
				const int lines = dir ? W : H, len = dir ? H : W;
				std::vector<uint8_t> tmp(size_t(std::max(W, H)) * 4);
				std::vector<int> run(size_t(std::max(W, H) + 1) * 4);
				uint8_t* rgba = c.img->rgba.data();
				for (int l; (l = c.next++) < lines;) {
					auto at = [&](int t) { return dir ? size_t(t) * W + l : size_t(l) * W + t; };
					// the line's first and last filled pixel: only the stretch r around them is read (the sums
					// start there, so they differ from the whole line's by a constant that the differences drop)
					int f0 = -1, f1 = -1;
					for (int t = 0; t < len; t++)
						if (!(c.fl[at(t)] & kWas)) { f0 = t; break; }
					if (f0 < 0) continue;
					for (int t = len - 1; t >= f0; t--)
						if (!(c.fl[at(t)] & kWas)) { f1 = t; break; }
					const int s0 = std::max(0, f0 - r), s1 = std::min(len - 1, f1 + r);
					for (int t = s0; t <= s1; t++) memcpy(&tmp[size_t(t) * 4], &rgba[at(t) * 4], 4);
					for (int k = 0; k < 4; k++) run[size_t(s0) * 4 + k] = 0;
					for (int t = s0; t <= s1; t++) {
						const size_t i = at(t);
						const int on = (c.fl[i] & kSrc) ? 1 : 0;
						for (int k = 0; k < 3; k++) run[size_t(t + 1) * 4 + k] = run[size_t(t) * 4 + k] + (on ? tmp[size_t(t) * 4 + k] : 0);
						run[size_t(t + 1) * 4 + 3] = run[size_t(t) * 4 + 3] + on;
					}
					for (int t = f0; t <= f1; t++) {
						const size_t i = at(t);
						if (c.fl[i] & kWas) continue;
						const int a2 = std::max(0, t - r), b2 = std::min(len - 1, t + r);
						const int n = run[size_t(b2 + 1) * 4 + 3] - run[size_t(a2) * 4 + 3];
						if (n)
							for (int k = 0; k < 3; k++)
								rgba[i * 4 + k] = uint8_t((run[size_t(b2 + 1) * 4 + k] - run[size_t(a2) * 4 + k]) / n);
					}
				}
			};
			for (int p = 0; p < passes; p++)
				for (int dir = 0; dir < 2; dir++) {
					bc.dir = dir, bc.next = 0;
					if (g_parallel && g_strips > 1) g_parallel(blurLines, &bc, g_strips);
					else blurLines(&bc);
				}
			fprintf(stderr, "ground colour %02x%02x%02x (%s, %.0f%% of the map), %zu hole pixels filled from their edges\n", g[0], g[1], g[2],
			        bestName.c_str(), 100.0 * best->first / img.tag.size(), filled);
		}
	}
	mark("seethrough+");
	if (g_outsideBlack && !getenv("MAPPREP_NOOUTSIDE")) {  // beyond the stage's walls: from the map's edges over holes and anything high
		Mask<1> out;
		const size_t n = floodOutside(img.w, img.h, out, [&](size_t i) { return img.rgba[i * 4 + 3] == 0 || img.tag[i] < 0 || img.top[i] > g_outsideAbove; });
		uint8_t col[3] = {0, 0, 0};
		if (g_outsideCol) col[0] = uint8_t(g_outsideCol >> 16), col[1] = uint8_t(g_outsideCol >> 8), col[2] = uint8_t(g_outsideCol);
		else if (g_outsideSky) {  // the sky model's colour, averaged over its surface
			auto it = files.find("/map/map/sky.bmd");
			Model S;
			double sum[3] = {0, 0, 0}, wsum = 0;
			if (it != files.end() && loadModel(it->second, S, ident())) {
				for (Tex& x : S.texs) decodeTex(x, 0);
			}
			if (!S.tris.empty())
				for (const Tri& t : S.tris) {
					const float ax = t.v[1].p[0] - t.v[0].p[0], ay = t.v[1].p[1] - t.v[0].p[1], az = t.v[1].p[2] - t.v[0].p[2];
					const float bx = t.v[2].p[0] - t.v[0].p[0], by = t.v[2].p[1] - t.v[0].p[1], bz = t.v[2].p[2] - t.v[0].p[2];
					const float cx = ay * bz - az * by, cy = az * bx - ax * bz, cz = ax * by - ay * bx;
					const double area = 0.5 * sqrt(double(cx) * cx + double(cy) * cy + double(cz) * cz);
					uint8_t c[4];
					sample(S, t, (t.v[0].uv[0] + t.v[1].uv[0] + t.v[2].uv[0]) / 3.f, (t.v[0].uv[1] + t.v[1].uv[1] + t.v[2].uv[1]) / 3.f, 1e6f, c);
					// the sky's textures are mostly grey: its colour is in the vertex colours
					for (int k = 0; k < 3; k++) sum[k] += c[k] * ((t.v[0].c[k] + t.v[1].c[k] + t.v[2].c[k]) / 765.0) * area;
					wsum += area;
				}
			if (wsum > 0)
				for (int k = 0; k < 3; k++) col[k] = uint8_t(sum[k] / wsum + 0.5);
			fprintf(stderr, "sky colour %02x%02x%02x (%zu sky triangles)\n", col[0], col[1], col[2], S.tris.size());
		}
		// (the passes over the whole map below shared out among the threads, by pieces a multiple of 32
		// pixels long: a word of out each)
		forPieces(int(out.size()), 32, [&](int a, int b) {
			for (int i = a; i < b; i++)
				if (out[size_t(i)]) img.rgba[size_t(i) * 4] = col[0], img.rgba[size_t(i) * 4 + 1] = col[1], img.rgba[size_t(i) * 4 + 2] = col[2], img.rgba[size_t(i) * 4 + 3] = 255;
		});
		fprintf(stderr, "outside the walls: %zu pixels %02x%02x%02x\n", n, col[0], col[1], col[2]);
		if (g_caveDark > 0) {  // by depth between the high and low ends of what is drawn (5% and 95%)
			// (the two heights found exactly without a list of every pixel's: a histogram of the heights, then
			// only the bin each rank falls in sorted. The list was 4 bytes a pixel, 16 MB on the caves.)
			auto counted = [&](size_t i) { return !out[i] && img.rgba[i * 4 + 3] && img.top[i] > -1e29f; };
			size_t cnt = 0;
			float mn = 1e30f, mx = -1e30f;
			std::mutex cm;
			forPieces(int(out.size()), 32, [&](int a, int b) {
				size_t c = 0;
				float lmn = 1e30f, lmx = -1e30f;
				for (int i = a; i < b; i++)
					if (counted(size_t(i))) c++, lmn = fminf(lmn, img.top[size_t(i)]), lmx = fmaxf(lmx, img.top[size_t(i)]);
				std::lock_guard<std::mutex> g(cm);
				cnt += c, mn = fminf(mn, lmn), mx = fmaxf(mx, lmx);
			});
			const int kBins = 1 << 16;
			const float binScale = mx > mn ? float(kBins) / (mx - mn) : 0.f;
			auto binOf = [&](float v) { return std::min(kBins - 1, int((v - mn) * binScale)); };
			auto rankAt = [&](size_t k, const std::vector<uint32_t>& hist) {  // the k-th smallest height
				size_t below = 0;
				int b = 0;
				while (below + hist[size_t(b)] <= k) below += hist[size_t(b++)];
				std::vector<float> in;
				in.reserve(hist[size_t(b)]);
				forPieces(int(out.size()), 32, [&](int a, int e) {
					std::vector<float> loc;
					for (int i = a; i < e; i++)
						if (counted(size_t(i)) && binOf(img.top[size_t(i)]) == b) loc.push_back(img.top[size_t(i)]);
					std::lock_guard<std::mutex> g(cm);
					in.insert(in.end(), loc.begin(), loc.end());
				});
				std::nth_element(in.begin(), in.begin() + long(k - below), in.end());
				return in[k - below];
			};
			if (cnt > 100) {
				std::vector<uint32_t> hist(kBins, 0);
				forPieces(int(out.size()), 32, [&](int a, int b) {
					std::vector<uint32_t> loc(kBins, 0);
					for (int i = a; i < b; i++)
						if (counted(size_t(i))) loc[size_t(binOf(img.top[size_t(i)]))]++;
					std::lock_guard<std::mutex> g(cm);
					for (int k = 0; k < kBins; k++) hist[size_t(k)] += loc[size_t(k)];
				});
				const float lo = rankAt(cnt / 20, hist), hi = rankAt(cnt - 1 - cnt / 20, hist);
				forPieces(int(out.size()), 32, [&](int a, int b) {
					for (int ii = a; ii < b; ii++) {
						const size_t i = size_t(ii);
						if (out[i] || !img.rgba[i * 4 + 3] || img.top[i] < -1e29f) continue;
						float f = (hi - img.top[i]) / fmaxf(hi - lo, 1.f);
						f = g_caveDark * (f < 0 ? 0 : f > 1 ? 1 : f);
						for (int k = 0; k < 3; k++) img.rgba[i * 4 + k] = uint8_t(img.rgba[i * 4 + k] * (1 - f) + col[k] * f + 0.5f);
					}
				});
				fprintf(stderr, "cave darkened by depth: %.0f..%.0f, up to %.0f%%\n", lo, hi, g_caveDark * 100);
			}
		}
	}
	if (getenv("MAPPREP_MASK")) {  // (off: the backdrop scenery reads better on the bottom screen than a cut edge)
		// only where Mario can go: the collision's triangles seen from above, widened a little so the
		// edges of walls and banks stay. The scenery outside (backdrop slopes, far sea floor) is left
		// transparent, for the background colour.
		const Mask<1>& grown = footprintOnce();
		size_t cut = 0;
		for (size_t i = 0; i < grown.size(); i++)
			if (!grown[i] && img.rgba[i * 4 + 3]) img.rgba[i * 4 + 3] = 0, cut++;
		fprintf(stderr, "collision mask: %zu triangles, %zu pixels left out\n", colTris.size(), cut);
	}
	// Where the water is: the stage's water surfaces seen from above, and how far below them the drawn floor
	// lies. Written for every stage as <out>-water.png (0 dry, 1..255 depth up to waterFull), so the bottom
	// screen can lay moving ripples over only the water; and where a stage asks, a tint by that depth.
	mark("holes");
	// From here on the materials are read only as "the map's own ground or not" (the water's shallows): a
	// bit a pixel, and the material map (2 bytes a pixel) given back before the water's buffers are made.
	Mask<1> groundAt(size_t(img.w) * img.h);
	{
		std::vector<uint8_t> isGround(M.tags.size());  // (each material's name read once, not at every pixel)
		for (size_t k = 0; k < M.tags.size(); k++) isGround[k] = M.tags[k].compare(0, 9, "/map/map/") == 0;
		forPieces(int(img.tag.size()), 32, [&](int a, int b) {  // (pieces a multiple of 32: a word of the mask each)
			for (int i = a; i < b; i++) {
				const int tg = img.tag[size_t(i)];
				if (tg < 0 || isGround[size_t(tg)]) groundAt.set(size_t(i));
			}
		});
	}
	mark("T-wground");
	if (!pngs) BigVec<int16_t>().swap(img.tag);
	bool anySeeThrough = false;  // (the see-through piece below compares heights: the height map stays for it)
	for (const Tri& t : M.tris) anySeeThrough |= t.seeThrough || t.over;
	Mask<1> floorAt;  // where a floor was drawn, once the heights are given back
	// The water mask, on or off (the bottom screen's ripples go where it is on, at full strength), in three
	// kinds of stage: under water (the Noki caves), no mask at all, or it would be the whole map; in a void
	// (the stages painted past their walls), only water inside the stage, over its own floor; any other,
	// all the water, the open sea carried out to the map's edges.
	// (and an episode the table says has none: its mask is not worked out, only a tint of the map's water)
	const bool underwater = strcmp(argv[2], "mareBoss") == 0 || strcmp(argv[2], "mareUndersea") == 0 ||
	                        (sameWater && strcmp(sameWater, "none") == 0 && !getenv("MAPPREP_ALL"));
	// (in a void, water only over a floor: no hole and no edge is sea. Pianta floats over one; the casino and the
	// hotel's floors stand in one without the black outside)
	const bool inVoid = (g_outsideBlack || strncmp(argv[2], "monte", 5) == 0 || strncmp(argv[2], "casino", 6) == 0) && !getenv("MAPPREP_NOOUTSIDE");
	Mask<255> waterMask(size_t(img.w) * img.h);
	if (!underwater || g_waterTint) {
		// The heights of the water surfaces, for a stage that tints its water by depth. Any other only asks
		// whether a surface lies over a pixel and whether one lies above its floor (the highest is above it
		// exactly when one is): a byte a pixel, not a float.
		const bool needDepth = g_waterTint != 0;
		BigVec<float> surf(needDepth ? size_t(img.w) * img.h : 0, -1e30f);
		Mask<1> surfOn(needDepth ? 0 : size_t(img.w) * img.h), surfAbove(needDepth ? 0 : size_t(img.w) * img.h);  // a surface; one above the floor
		// The surfaces' triangles in map pixels, then drawn in strips of rows on the threads (as the map):
		// each strip's rows a multiple of 32, so no two write the same word of a mask, and each takes only
		// the triangles that reach it. The order they are drawn in changes nothing (the highest, or a bit set).
		struct WTri { float sx[3], sy[3], d, h[3]; int x0, x1, y0, y1; };
		BigVec<WTri> wtris;
		for (const char* name : {"/map/map/seaindirect.bmd", "/map/map/sea.bmd"}) {
			auto it = files.find(name);
			if (it == files.end()) continue;
			Model W;
			g_modelName = name;
			if (!loadModel(it->second, W, ident())) continue;
			for (const Tri& t : W.tris) {
				WTri w;
				for (int i = 0; i < 3; i++) w.sx[i] = (t.v[i].p[0] - lo[0]) * scale, w.sy[i] = (t.v[i].p[2] - lo[2]) * scale, w.h[i] = t.v[i].p[1];
				w.d = (w.sx[1] - w.sx[0]) * (w.sy[2] - w.sy[0]) - (w.sx[2] - w.sx[0]) * (w.sy[1] - w.sy[0]);
				if (fabsf(w.d) < 1e-6f) continue;
				w.x0 = std::max(0, int(floorf(fminf(w.sx[0], fminf(w.sx[1], w.sx[2]))))), w.x1 = std::min(img.w - 1, int(ceilf(fmaxf(w.sx[0], fmaxf(w.sx[1], w.sx[2])))));
				w.y0 = std::max(0, int(floorf(fminf(w.sy[0], fminf(w.sy[1], w.sy[2]))))), w.y1 = std::min(img.h - 1, int(ceilf(fmaxf(w.sy[0], fmaxf(w.sy[1], w.sy[2])))));
				wtris.push_back(w);
			}
		}
		// no sea model (the casino, the hotel): the collision's water surfaces are the pools
		if (wtris.empty())
			for (const auto& t : colWater) {
				// a building's floors (a layered map): only this floor's water, not a pool on the floor above
				// showing through on the lobby's map
				if (g_nLayers > 0) {
					const float y = (t[1] + t[4] + t[7]) / 3.f;
					if (y < g_floor || y >= g_ceil) continue;
				}
				WTri w;
				for (int i = 0; i < 3; i++) w.sx[i] = (t[size_t(i * 3)] - lo[0]) * scale, w.sy[i] = (t[size_t(i * 3 + 2)] - lo[2]) * scale, w.h[i] = t[size_t(i * 3 + 1)];
				w.d = (w.sx[1] - w.sx[0]) * (w.sy[2] - w.sy[0]) - (w.sx[2] - w.sx[0]) * (w.sy[1] - w.sy[0]);
				if (fabsf(w.d) < 1e-6f) continue;
				w.x0 = std::max(0, int(floorf(fminf(w.sx[0], fminf(w.sx[1], w.sx[2]))))), w.x1 = std::min(img.w - 1, int(ceilf(fmaxf(w.sx[0], fmaxf(w.sx[1], w.sx[2])))));
				w.y0 = std::max(0, int(floorf(fminf(w.sy[0], fminf(w.sy[1], w.sy[2]))))), w.y1 = std::min(img.h - 1, int(ceilf(fmaxf(w.sy[0], fmaxf(w.sy[1], w.sy[2])))));
				if (w.x0 <= w.x1 && w.y0 <= w.y1) wtris.push_back(w);
			}
		// the hotel's top floor: its pool (by the user's eye) is drawn but is no water to the game. The pool is
		// the rectangle its basin's triangles below the rim span, the grey piece in its middle too (its material also
		// makes the raised rim, and a doorway's light: those are higher, or away from the pool's middle)
		// (delfino0 only: the later episodes' hotel, whose pictures every episode now uses, has the pool's water surface)
		if (strcmp(argv[2], "delfino0") == 0 && g_floor >= 1700.f && g_ceil <= 2600.f) {
			auto isPool = [&](const Tri& t) {  // (this floor's: the material is on the floors below too)
				const float y = (t.v[0].p[1] + t.v[1].p[1] + t.v[2].p[1]) / 3.f;
				return !t.hidden && t.tag >= 0 && y >= g_floor && y <= g_ceil && M.tags[size_t(t.tag)].find("'_o12329_20'") != std::string::npos;
			};
			auto mid = [](const Tri& t, int k) { return (t.v[0].p[k] + t.v[1].p[k] + t.v[2].p[k]) / 3.f; };
			double ax = 0, az = 0, aa = 0;
			for (const Tri& t : M.tris)
				if (isPool(t)) {
					const double ar = fabs((t.v[1].p[0] - t.v[0].p[0]) * (t.v[2].p[2] - t.v[0].p[2]) - (t.v[2].p[0] - t.v[0].p[0]) * (t.v[1].p[2] - t.v[0].p[2])) / 2;
					ax += ar * mid(t, 0), az += ar * mid(t, 2), aa += ar;
				}
			const float cx = aa > 0 ? float(ax / aa) : 0, cz = aa > 0 ? float(az / aa) : 0, r = 1.5f * sqrtf(float(aa));
			float yMin = 1e30f, yMax = -1e30f;
			for (const Tri& t : M.tris)
				if (isPool(t) && hypotf(mid(t, 0) - cx, mid(t, 2) - cz) <= r) yMin = fminf(yMin, mid(t, 1)), yMax = fmaxf(yMax, mid(t, 1));
			float b[4] = {1e30f, -1e30f, 1e30f, -1e30f};
			for (const Tri& t : M.tris) {
				if (!isPool(t) || hypotf(mid(t, 0) - cx, mid(t, 2) - cz) > r || mid(t, 1) > 0.5f * (yMin + yMax)) continue;  // (below the rim)
				for (const Vert& v : t.v) b[0] = fminf(b[0], v.p[0]), b[1] = fmaxf(b[1], v.p[0]), b[2] = fminf(b[2], v.p[2]), b[3] = fmaxf(b[3], v.p[2]);
			}
			if (b[0] < b[1]) {
				fprintf(stderr, "water: the top floor's pool, x %.0f..%.0f z %.0f..%.0f at %.0f\n", b[0], b[1], b[2], b[3], yMin);
				const float qx[4] = {b[0], b[1], b[1], b[0]}, qz[4] = {b[2], b[2], b[3], b[3]};
				static const int kQuad[2][3] = {{0, 1, 2}, {0, 2, 3}};
				for (const int* k : kQuad) {
					WTri w;
					for (int i = 0; i < 3; i++) w.sx[i] = (qx[k[i]] - lo[0]) * scale, w.sy[i] = (qz[k[i]] - lo[2]) * scale, w.h[i] = 1e6f;
					w.d = (w.sx[1] - w.sx[0]) * (w.sy[2] - w.sy[0]) - (w.sx[2] - w.sx[0]) * (w.sy[1] - w.sy[0]);
					w.x0 = std::max(0, int(floorf(fminf(w.sx[0], fminf(w.sx[1], w.sx[2]))))), w.x1 = std::min(img.w - 1, int(ceilf(fmaxf(w.sx[0], fmaxf(w.sx[1], w.sx[2])))));
					w.y0 = std::max(0, int(floorf(fminf(w.sy[0], fminf(w.sy[1], w.sy[2]))))), w.y1 = std::min(img.h - 1, int(ceilf(fmaxf(w.sy[0], fmaxf(w.sy[1], w.sy[2])))));
					if (w.x0 <= w.x1 && w.y0 <= w.y1) wtris.push_back(w);
				}
			}
		}
		const size_t surfTris = wtris.size();
		mark("T-wload");
		struct SCtx {
			const WTri* t;
			const HeightBuf* top;
			float* surf;
			Mask<1>*on, *above;
			int w, h, rows, n;
			const uint32_t *first, *list;
			std::atomic<int> next{0};
		} sc{wtris.data(), &img.top, needDepth ? surf.data() : nullptr, &surfOn, &surfAbove, img.w, img.h, 0, 0, nullptr, nullptr};
		sc.rows = 32 * std::max(1, (img.h + 32 * 4 * std::max(1, g_strips) - 1) / (32 * 4 * std::max(1, g_strips)));
		sc.n = (img.h + sc.rows - 1) / sc.rows;
		BigVec<uint32_t> sFirst(size_t(sc.n) + 1, 0), sList;
		for (const WTri& w : wtris)
			if (w.y0 <= w.y1)
				for (int k = w.y0 / sc.rows; k <= w.y1 / sc.rows; k++) sFirst[size_t(k) + 1]++;
		for (int k = 0; k < sc.n; k++) sFirst[size_t(k) + 1] += sFirst[size_t(k)];
		sList.assign(sFirst[size_t(sc.n)], 0);
		{
			BigVec<uint32_t> at(sFirst.begin(), sFirst.end());
			for (size_t j = 0; j < wtris.size(); j++)
				if (wtris[j].y0 <= wtris[j].y1)
					for (int k = wtris[j].y0 / sc.rows; k <= wtris[j].y1 / sc.rows; k++) sList[at[size_t(k)]++] = uint32_t(j);
		}
		sc.first = sFirst.data(), sc.list = sList.data();
		auto drawSurf = [](void* a) {
			SCtx& c = *(SCtx*)a;
			for (int k; (k = c.next++) < c.n;) {
				const int r0 = k * c.rows, r1 = std::min(c.h, r0 + c.rows) - 1;
				for (uint32_t j = c.first[k]; j < c.first[k + 1]; j++) {
					const WTri& t = c.t[c.list[j]];
					const float *sx = t.sx, *sy = t.sy, d = t.d;
					for (int y = std::max(t.y0, r0); y <= std::min(t.y1, r1); y++) {
						const float py = y + 0.5f;
						auto in = [&](int x, float& l1, float& l2) {
							const float px = x + 0.5f;
							l1 = ((px - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (py - sy[0])) / d;
							l2 = ((sx[1] - sx[0]) * (py - sy[0]) - (px - sx[0]) * (sy[1] - sy[0])) / d;
							return !(l1 < 0 || l2 < 0 || l1 + l2 > 1);
						};
						// The row's run inside, its ends from where the edges cross the row, settled by the
						// per-pixel test (the same pixels as testing the whole box); then each inside pixel
						// tested still, as before, so a pixel the rounding leaves out stays out
						float xs[4];
						int nx = 0;
						for (int e = 0; e < 3; e++) {
							const float ya = sy[e], yb = sy[(e + 1) % 3];
							if (ya == yb) { if (ya == py && nx < 2) xs[nx++] = sx[e], xs[nx++] = sx[(e + 1) % 3]; continue; }
							if ((ya - py) * (yb - py) > 0) continue;
							if (nx < 3) xs[nx++] = sx[e] + (sx[(e + 1) % 3] - sx[e]) * (py - ya) / (yb - ya);
						}
						int xa = t.x0, xb = t.x1;
						if (nx) {
							float lo = xs[0], hi = xs[0];
							for (int q = 1; q < nx; q++) lo = fminf(lo, xs[q]), hi = fmaxf(hi, xs[q]);
							if (lo - 0.5f > float(xa)) xa = std::min(xb + 1, int(floorf(lo - 0.5f)));
							if (hi - 0.5f < float(xb)) xb = std::max(xa - 1, int(ceilf(hi - 0.5f)));
							float l1, l2;
							while (xa > t.x0 && in(xa - 1, l1, l2)) xa--;
							while (xb < t.x1 && in(xb + 1, l1, l2)) xb++;
						}
						for (int x = xa; x <= xb; x++) {
							float l1, l2;
							if (!in(x, l1, l2)) continue;
							const float h = t.h[0] + l1 * (t.h[1] - t.h[0]) + l2 * (t.h[2] - t.h[0]);
							const size_t i = size_t(y) * c.w + x;
							if (c.surf) c.surf[i] = fmaxf(c.surf[i], h);
							else {
								c.on->set(i);
								if ((*c.top)[i] <= -1e29f || h > (*c.top)[i]) c.above->set(i);  // (no floor: a filled hole, deep)
							}
						}
					}
				}
			}
		};
		if (g_parallel && g_strips > 1 && sc.n > 1) g_parallel(drawSurf, &sc, g_strips);
		else drawSurf(&sc);
		BigVec<WTri>().swap(wtris);
		mark("T-wsurf");
		std::atomic<size_t> wetAll{0};
		// The surface heights become the depths in place (one map of floats, not two): the depth under a
		// surface, 0 where a surface is over dry ground, -1 where there is no surface (no depth test below
		// tells 0 from -1; only the spread at the end asks whether a pixel has a surface at all).
		BigVec<float>& depthAt = surf;
		forPieces(img.h, 32, [&](int y0, int y1) {  // (each pixel on its own: in strips on the threads)
			size_t wet = 0;
			const size_t i0 = size_t(y0) * img.w, i1 = size_t(y1) * img.w;
			if (!needDepth)
				for (size_t i = i0; i < i1; i++)
					if (surfAbove[i] && !underwater && (!inVoid || img.top[i] > -1e29f)) waterMask.set(i), wet++;
			for (size_t i = i0; i < std::min(i1, surf.size()); i++) {
				if (surf[i] < -1e29f) { depthAt[i] = -1.f; continue; }
				const float floorH = img.top[i] > -1e29f ? img.top[i] : surf[i] - g_waterFull;  // a filled hole: deep
				const float depth = surf[i] - floorH;
				if (depth <= 0) { depthAt[i] = 0.f; continue; }
				depthAt[i] = depth;
				if (!underwater && (!inVoid || img.top[i] > -1e29f)) waterMask.set(i), wet++;  // (in a void: over a floor only)
			}
			wetAll += wet;
		});
		const size_t wet = wetAll;
		// From here on the heights are read only as "a floor or not": a bit a pixel, and the height map (4
		// bytes a pixel) given back before the shallows' distances are made (the see-through piece aside).
		floorAt = Mask<1>(size_t(img.w) * img.h);
		for (size_t i = 0; i < img.top.size(); i++)
			if (img.top[i] > -1e29f) floorAt.set(i);
		// Holes under a water surface counted as deep water: only those that touch water over a floor (the
		// open sea past the seabed's edge). Seams in the land and holes beyond the backdrop that the sea's
		// plane happens to span are land filled in, not water (white specks and lines in the mask).
		if (!underwater && !inVoid) {
			const int W = img.w, H = img.h;
			Mask<1> seen(size_t(W) * H);
			BigVec<uint32_t> comp;
			size_t dropped = 0;
			auto holeWet = [&](size_t i) { return waterMask[i] && !floorAt[i]; };
			for (int y = 0; y < H; y++)
				for (int x = 0; x < W; x++) {
					const size_t i0 = size_t(y) * W + x;
					if (seen[i0] || !holeWet(i0)) continue;
					comp.clear(), comp.push_back(uint32_t(y) << 16 | uint32_t(x)), seen.set(i0);
					bool sea = false;
					for (size_t k = 0; k < comp.size(); k++) {
						const int cx = int(comp[k] & 0xFFFF), cy = int(comp[k] >> 16);
						const size_t i = size_t(cy) * W + cx;
						auto look = [&](size_t j, int nx, int ny) {
							if (waterMask[j] && floorAt[j]) sea = true;
							else if (!seen[j] && holeWet(j)) seen.set(j), comp.push_back(uint32_t(ny) << 16 | uint32_t(nx));
						};
						if (cx > 0) look(i - 1, cx - 1, cy);
						if (cx + 1 < W) look(i + 1, cx + 1, cy);
						if (cy > 0) look(i - size_t(W), cx, cy - 1);
						if (cy + 1 < H) look(i + size_t(W), cx, cy + 1);
					}
					if (!sea)
						for (uint32_t e : comp) waterMask.clear(size_t(e >> 16) * W + (e & 0xFFFF)), dropped++;
				}
			if (dropped) fprintf(stderr, "water: %zu hole pixels away from the sea left dry\n", dropped);
		}
		if (!pngs && !anySeeThrough && movers.empty()) HeightBuf().swap(img.top);  // (movers: kHideCovered reads it)
		// How far each pixel is from the shallows (dry ground, or water not yet deep): the deep colour comes in
		// only gradually over that distance, a haze from the rock shores rather than a line where the floor
		// drops. Two-pass chamfer distance, in pixels.
		// (only for a stage with a deep colour, and some water: with none, nothing below reads it, and its
		// search for shallows took the whole map as one shallow area, every pixel in two lists of indices)
		mark("T-wdepth");
		bool anyDeep = false;
		for (size_t i = 0; i < surf.size() && !anyDeep; i++) anyDeep = depthAt[i] > 0;
		BigVec<float> dist;
		if (g_waterTint && g_waterDeep && anyDeep) {
			dist.assign(surf.size(), 0.f);
			const float far = 1e9f, mid = g_waterFull + 0.5f * (g_waterDeepAt - g_waterFull);
			// Only the map's own ground counts as shallows: objects standing in the water (coins, buoys,
			// platforms) pass the haze through, so they don't sit in halos of their own.
			for (size_t i = 0; i < dist.size(); i++) dist[i] = depthAt[i] > mid || !groundAt[i] ? far : 0.f;
			// and only large shallows: shores, not a lone pillar under a coin ring (its own haze ring).
			// Connected shallow areas smaller than ~2% of the map's width squared pass the haze through.
			{
				const size_t minArea = size_t(std::max(64.f, (0.02f * img.w) * (0.02f * img.w) * 4));
				// (coordinates packed y << 16 | x: no division a pixel; one member list, reused)
				const int W = img.w, H = img.h;
				BigVec<uint8_t> comp(dist.size(), 0);
				BigVec<uint32_t> stack, members;
				for (int y0 = 0; y0 < H; y0++)
					for (int x0 = 0; x0 < W; x0++) {
						const size_t s0 = size_t(y0) * W + x0;
						if (dist[s0] != 0.f || comp[s0]) continue;
						members.clear();
						stack.assign(1, uint32_t(y0) << 16 | uint32_t(x0)), comp[s0] = 1;
						while (!stack.empty()) {
							const uint32_t q = stack.back(); stack.pop_back();
							members.push_back(q);
							const int x = int(q & 0xFFFF), y = int(q >> 16);
							const size_t i = size_t(y) * W + x;
							auto push = [&](size_t j, int nx, int ny) {
								if (dist[j] == 0.f && !comp[j]) comp[j] = 1, stack.push_back(uint32_t(ny) << 16 | uint32_t(nx));
							};
							if (x > 0) push(i - 1, x - 1, y);
							if (x + 1 < W) push(i + 1, x + 1, y);
							if (y > 0) push(i - W, x, y - 1);
							if (y + 1 < H) push(i + W, x, y + 1);
						}
						if (members.size() < minArea)
							for (uint32_t q : members) dist[size_t(q >> 16) * W + (q & 0xFFFF)] = far;
					}
			}
			// The two chamfer sweeps, the same minima in the same order as pixel by pixel with edge tests; the
			// row's ends taken apart from its middle, so the middle runs without them
			const float d1 = 1.f, d2 = 1.4142f;
			const int W = img.w, H = img.h;
			for (int y = 0; y < H; y++) {
				float* r = &dist[size_t(y) * W];
				const float* u = y > 0 ? r - W : nullptr;
				for (int x = 0; x < W; x++) {
					float v = r[x];
					if (x > 0) v = fminf(v, r[x - 1] + d1);
					if (u) {
						v = fminf(v, u[x] + d1);
						if (x > 0) v = fminf(v, u[x - 1] + d2);
						if (x + 1 < W) v = fminf(v, u[x + 1] + d2);
					}
					r[x] = v;
					if (x == 0 && u && W > 2) {  // the middle: every test true
						for (x = 1; x < W - 1; x++) {
							float m = fminf(r[x], r[x - 1] + d1);
							m = fminf(m, u[x] + d1);
							m = fminf(m, u[x - 1] + d2);
							r[x] = fminf(m, u[x + 1] + d2);
						}
						x = W - 2;  // (the last one by the general code)
					}
				}
			}
			for (int y = H - 1; y >= 0; y--) {
				float* r = &dist[size_t(y) * W];
				const float* dn = y + 1 < H ? r + W : nullptr;
				for (int x = W - 1; x >= 0; x--) {
					float v = r[x];
					if (x + 1 < W) v = fminf(v, r[x + 1] + d1);
					if (dn) {
						v = fminf(v, dn[x] + d1);
						if (x + 1 < W) v = fminf(v, dn[x + 1] + d2);
						if (x > 0) v = fminf(v, dn[x - 1] + d2);
					}
					r[x] = v;
					if (x == W - 1 && dn && W > 2) {
						for (x = W - 2; x > 0; x--) {
							float m = fminf(r[x], r[x + 1] + d1);
							m = fminf(m, dn[x] + d1);
							m = fminf(m, dn[x + 1] + d2);
							r[x] = fminf(m, dn[x - 1] + d2);
						}
						x = 1;  // (the first one by the general code)
					}
				}
			}
		}
		mark("T-wdist");
		const float hazePx = fmaxf(1.f, g_waterHaze * img.w);
		if (g_waterDeep == kDeepOwn) {  // the average of what is drawn where the water is deepest, before the tint
			double sum[3] = {0, 0, 0};
			size_t n = 0;
			for (size_t i = 0; i < surf.size(); i++)
				if (depthAt[i] >= g_waterDeepAt)
					for (int k = 0; k < 3; k++) sum[k] += img.rgba[i * 4 + k], n += k == 0;
			g_waterDeep = n ? (uint32_t(sum[0] / n + 0.5) << 16 | uint32_t(sum[1] / n + 0.5) << 8 | uint32_t(sum[2] / n + 0.5)) : 0;
			fprintf(stderr, "water: deep colour %06x, the stage's own (%zu pixels at %.0f or deeper)\n", g_waterDeep, n, g_waterDeepAt);
		}
		// How far each water pixel has turned toward the deep colour: by depth and by distance from the
		// shallows, then blurred over the water, so the floor's ledges don't show as bands of colour.
		// (worked out in place of the distances, which nothing reads after; and blurred a row or a column at a
		// time through a copy of that line: the blur reads only water pixels, so what a pass leaves on dry
		// ones doesn't matter. One map of floats where there were three.)
		BigVec<float> turn;  // (only for a stage with a deep colour: 0 everywhere otherwise)
		if (g_waterTint && g_waterDeep && g_waterDeepAt > g_waterFull && anyDeep) {
			for (size_t i = 0; i < surf.size(); i++) {
				if (depthAt[i] <= 0) { dist[i] = 0.f; continue; }
				const float g = fminf(1.f, fmaxf(0.f, (depthAt[i] - g_waterFull) / (g_waterDeepAt - g_waterFull)));
				dist[i] = g * fminf(1.f, dist[i] / hazePx);
			}
			turn.swap(dist);
			const int r = std::max(1, int(hazePx / 3));
			for (int pass = 0; pass < 3; pass++) {  // box blur, rows then columns: water pixels only
				// (each row, then each column, on its own: shared out among the threads)
				forPieces(img.h, 1, [&](int ya0, int ya1) {
					std::vector<float> line(size_t(img.w));
					for (int y = ya0; y < ya1; y++) {
						memcpy(line.data(), &turn[size_t(y) * img.w], size_t(img.w) * sizeof(float));
						float sum = 0; int n = 0;
						for (int x = -r; x < img.w + r; x++) {
							const int xa = x + r, xr = x - r - 1;
							if (xa < img.w && depthAt[size_t(y) * img.w + xa] > 0) sum += line[size_t(xa)], n++;
							if (xr >= 0 && depthAt[size_t(y) * img.w + xr] > 0) sum -= line[size_t(xr)], n--;
							if (x >= 0 && x < img.w) turn[size_t(y) * img.w + x] = n ? sum / n : 0.f;
						}
					}
				});
				forPieces(img.w, 1, [&](int xa0, int xa1) {
					std::vector<float> line(size_t(img.h));
					for (int x = xa0; x < xa1; x++) {
						for (int y = 0; y < img.h; y++) line[size_t(y)] = turn[size_t(y) * img.w + x];
						float sum = 0; int n = 0;
						for (int y = -r; y < img.h + r; y++) {
							const int ya = y + r, yr = y - r - 1;
							if (ya < img.h && depthAt[size_t(ya) * img.w + x] > 0) sum += line[size_t(ya)], n++;
							if (yr >= 0 && depthAt[size_t(yr) * img.w + x] > 0) sum -= line[size_t(yr)], n--;
							if (y >= 0 && y < img.h && depthAt[size_t(y) * img.w + x] > 0) turn[size_t(y) * img.w + x] = n ? sum / n : 0.f;
						}
					}
				});
			}
		}
		mark("T-wturn");
		if (g_waterTint) forPieces(img.h, 1, [&](int y0, int y1) {
		for (size_t i = size_t(y0) * img.w; i < std::min(size_t(y1) * img.w, surf.size()); i++) {
			const float depth = depthAt[i];
			if (depth <= 0 || !g_waterTint) continue;
			const float f = fminf(1.f, depth / g_waterFull);
			const float a = f * float(g_waterTint & 0xFF) / 255.f;
			// ease out: the teal falls away quickly from the shore, then the deep colour settles in slowly
			const float tu = turn.empty() ? 0.f : turn[i];
			const float g = 1.f - (1.f - tu) * (1.f - tu) * (1.f - tu);
			for (int k = 0; k < 3; k++) {
				const float c0 = float((g_waterTint >> (24 - 8 * k)) & 0xFF), c1 = float((g_waterDeep >> (16 - 8 * k)) & 0xFF);
				const float c = c0 + (c1 - c0) * g;
				img.rgba[i * 4 + k] = uint8_t(img.rgba[i * 4 + k] * (1 - a) + c * a + 0.5f);
			}
		}
		});
		// Pixels outside every water surface but inside a hole filled from water keep the nearest pixel's
		// value, so the open sea the fill extended to the edges counts as water too (bounded: one ring a pass).
		// (ring by ring as a breadth-first spread: each ring takes the largest of its neighbours set before
		// it, all computed before any is written, as a pass over a copy of the whole map did, but each pixel
		// visited once instead of the whole map once a ring: Pianta's abyss took thousands of passes)
		mark("T-wtint");
		if (!underwater && !inVoid) {
			const int W = img.w, H = img.h;
			auto open = [&](size_t i) { return !waterMask[i] && !(floorAt.empty() ? img.top[i] > -1e29f : floorAt[i] != 0) && (needDepth ? depthAt[i] < 0 : !surfOn[i]); };
			// The open water spread from the mask ring by ring, as far as W + H rings: every pixel a ring reaches
			// has a neighbour already on, so each is turned on. (A breadth-first spread by rings, coordinates
			// packed y << 16 | x: no division a pixel.)
			Mask<1> queued(size_t(W) * H);
			// (each pixel queued once at most: room for all of them taken at once, in the map area. Grown in the
			// heap, it took several MB of the few the heap keeps: out of memory on Pianta)
			BigVec<uint32_t> q;
			q.reserve(size_t(W) * H);
			for (int y = 0; y < H; y++)
				for (int x = 0; x < W; x++) {
					const size_t i = size_t(y) * W + x;
					if (!open(i)) continue;
					if ((x > 0 && waterMask[i - 1]) || (x + 1 < W && waterMask[i + 1]) || (y > 0 && waterMask[i - size_t(W)]) ||
					    (y + 1 < H && waterMask[i + size_t(W)]))
						q.push_back(uint32_t(y) << 16 | uint32_t(x)), queued.set(i);
				}
			size_t at = 0;
			for (int pass = 0; pass < W + H && at < q.size(); pass++) {
				const size_t end = q.size();
				for (size_t k = at; k < end; k++) waterMask.set(size_t(q[k] >> 16) * W + (q[k] & 0xFFFF));
				for (size_t k = at; k < end; k++) {
					const int x = int(q[k] & 0xFFFF), y = int(q[k] >> 16);
					const size_t i = size_t(y) * W + x;
					auto look = [&](size_t j, int nx, int ny) {
						if (!queued[j] && open(j)) queued.set(j), q.push_back(uint32_t(ny) << 16 | uint32_t(nx));
					};
					if (x > 0) look(i - 1, x - 1, y);
					if (x + 1 < W) look(i + 1, x + 1, y);
					if (y > 0) look(i - size_t(W), x, y - 1);
					if (y + 1 < H) look(i + size_t(W), x, y + 1);
				}
				at = end;
			}
		}
		// (by the user's eye) the slide's secret stage: water only on its dark wooden run, not on the light yellow
		// stretch the same water surface spans (one material, its colour from the texture)
		if (strcmp(argv[2], "dolpic_ex4") == 0)
			for (size_t i = 0; i < waterMask.size(); i++) {
				const uint8_t* q = &img.rgba[i * 4];
				if (waterMask[i] && q[0] > 180 && q[1] > 80 && q[2] < 150) waterMask.clear(i);  // (and its orange rim)
			}
		if (!wet) fprintf(stderr, "water mask: none (no water effects on this map)\n");
		fprintf(stderr, "water: %zu surface triangles, %zu pixels under water, tint %08x full at %.0f\n",
		        surfTris, wet, g_waterTint, g_waterFull);
	}
	mark("water_mask");
	// the see-through piece, then what lies whole over the water (the sea's goop): each drawn alone, then laid
	// over the finished map where it is the higher surface
	for (int pass = 0; pass < 2; pass++) {
		auto picked = [pass](const Tri& t) { return pass == 0 ? t.seeThrough : t.over; };
		const float keep = pass == 0 ? g_seeThroughKeep : 1.f;
		bool any = false;
		for (const Tri& t : M.tris) any |= picked(t);
		if (any) {
			Image layer;
			layer.w = img.w, layer.h = img.h;
			layer.rgba.assign(size_t(img.w) * img.h * 4, 0);
			layer.top.assign(size_t(img.w) * img.h, -1e30f);
			layer.tag.assign(size_t(img.w) * img.h, -1);
			std::vector<uint8_t> wasHidden(M.tris.size());
			for (size_t k = 0; k < M.tris.size(); k++) wasHidden[k] = M.tris[k].hidden, M.tris[k].hidden = !picked(M.tris[k]);
			rasterStrips(M, layer, lo[0], lo[2], scale, false);
			for (size_t k = 0; k < M.tris.size(); k++) M.tris[k].hidden = wasHidden[k] != 0;
			size_t n = 0;
			for (size_t i = 0; i < layer.top.size(); i++) {
				if (layer.top[i] < -1e29f || layer.top[i] <= img.top[i]) continue;
				if (pass == 1 && (i >= waterMask.size() || !waterMask[i])) continue;  // (the sea's goop: on the sea only, not boats or piers)
				for (int k = 0; k < 3; k++)
					img.rgba[i * 4 + k] = uint8_t(layer.rgba[i * 4 + k] * keep + img.rgba[i * 4 + k] * (1 - keep) + 0.5f);
				img.rgba[i * 4 + 3] = 255, n++;
			}
			fprintf(stderr, "%s: %zu pixels at %.0f%%\n", pass == 0 ? "see-through" : "over the water", n, 100 * keep);
		}
	}
	fprintf(stderr, "bounds x %.0f..%.0f, y %.0f..%.0f, z %.0f..%.0f -> %dx%d\n", lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], img.w, img.h);
	mark("water+post");
	if (const char* md = getenv("MAPPREP_MAPDUMP"); md && (std::string(",") + md + ",").find(std::string(",") + argv[3] + ",") != std::string::npos) {
		// (debug: the finished map, as the pack takes it, for looking at: <dumpdir>map-<label>.ppm)
		char path[256];
		snprintf(path, sizeof path, "%smap-%s.ppm", getenv("MAPPREP_DUMPDIR") ? getenv("MAPPREP_DUMPDIR") : "", argv[3]);
		if (FILE* f = fopen(path, "wb")) {
			fprintf(f, "P6 %d %d 255\n", img.w, img.h);
			std::vector<uint8_t> row(size_t(img.w) * 3);
			for (int y = 0; y < img.h; y++) {
				for (int x = 0; x < img.w; x++) memcpy(&row[size_t(x) * 3], &img.rgba[(size_t(y) * img.w + x) * 4], 3);
				fwrite(row.data(), 1, row.size(), f);
			}
			fclose(f);
		}
	}
	if (getenv("MAPPREP_DUMP")) {  // for comparing episodes: w, h (u32 each) then RGB; and the water mask, a byte a pixel
		std::string base = argv[3];
		if (base.size() > 4 && base.compare(base.size() - 4, 4, ".png") == 0) base.resize(base.size() - 4);
		if (FILE* f = fopen((base + ".rgb").c_str(), "wb")) {
			const uint32_t wh[2] = {uint32_t(img.w), uint32_t(img.h)};
			fwrite(wh, 4, 2, f);
			for (size_t i = 0; i < size_t(img.w) * img.h; i++) fwrite(&img.rgba[i * 4], 1, 3, f);
			fclose(f);
		}
		if (FILE* f = fopen((base + ".wm").c_str(), "wb")) {
			const uint32_t wh[2] = {uint32_t(img.w), uint32_t(img.h)};
			fwrite(wh, 4, 2, f);
			for (size_t i = 0; i < waterMask.size(); i++) fputc(waterMask[i], f);
			fclose(f);
		}
	}

	if (pngs && !writePng(argv[3], img)) return 1;
	if (pngs) {
		Image wm{img.w, img.h, BigVec<uint8_t>(size_t(img.w) * img.h * 4), {}, {}};
		for (size_t i = 0; i < waterMask.size(); i++)
			wm.rgba[i * 4] = wm.rgba[i * 4 + 1] = wm.rgba[i * 4 + 2] = waterMask[i], wm.rgba[i * 4 + 3] = 255;
		std::string base = argv[3];
		if (base.size() > 4 && base.compare(base.size() - 4, 4, ".png") == 0) base.resize(base.size() - 4);
		writePng((base + "-water.png").c_str(), wm);
	}
	// Pack mode (MAPPREP_TILES=dir): the map cut into 64 x 64 blocks in its 3DS form (ETC1), and its water
	// mask at half the map's resolution (ripples are soft) in 32 x 32 blocks of 4-bit grey, each block kept
	// once under its content's hash in dir: an episode that moves one crate stores one block again, not a
	// whole map. A block of one colour all over is not stored (its colour is enough).
	if (tilesDir || g_pack) {
		const int B = 64, MB = B / 2, nx = (img.w + B - 1) / B, ny = (img.h + B - 1) / B;
		auto fnv = [](const uint8_t* d, size_t n) {
			uint64_t h = 1469598103934665603ull;
			for (size_t i = 0; i < n; i++) h = (h ^ d[i]) * 1099511628211ull;
			return h;
		};
		auto keep = [&](const std::vector<uint8_t>& b, const char* ext, size_t& fresh) -> uint64_t {
			// (the top bit clear: a grid entry with it set is a solid colour, MAPPREP_SOLID; half of the hashes
			// had it, and a reader could tell them apart only by the zero bits under the colour)
			const uint64_t h = fnv(b.data(), b.size()) & ~MAPPREP_SOLID;
			if (g_pack) {
				fresh += g_pack->block(h, ext[0] == 'l', b);
				return h;
			}
			char path[600];
			snprintf(path, sizeof path, "%s/%016llx.%s", tilesDir, (unsigned long long)h, ext);
			if (FILE* f = fopen(path, "rb")) { fclose(f); return h; }
			char tmp[640];
			snprintf(tmp, sizeof tmp, "%s.%zx.tmp", path, std::hash<std::thread::id>()(std::this_thread::get_id()));
			if (FILE* f = fopen(tmp, "wb")) fwrite(b.data(), 1, b.size(), f), fclose(f), rename(tmp, path), fresh++;
			return h;
		};
		// the pack's grids: the map's entries, then the water's (none, when both come from earlier entries)
		const bool ownMap = !(sameMap && !getenv("MAPPREP_ALL")), ownWater = !(sameWater && !getenv("MAPPREP_ALL"));
		std::vector<uint64_t>& gridMap = g_grid;
		std::vector<uint64_t> gridWater;
		gridMap.assign(size_t(nx) * ny, 0), gridWater.assign(size_t(nx) * ny, 0);
		size_t mapSolid = 0, mapFresh = 0, maskSolid = 0, maskFresh = 0;
		// Each block encoded on its own, so the threads share them out a row of blocks at a time (every block
		// into its own slot); then kept in order, one after another, as one thread would keep them.
		struct Enc {
			bool solid, dry, wet, known;  // known: its pixels' block kept before (blockH), not encoded
			uint64_t src, blockH;
			uint8_t col[3];
			uint8_t etc[MAPPREP_BLOCK * MAPPREP_BLOCK / 2], l4[MAPPREP_BLOCK * MAPPREP_BLOCK / 8];
		};
		static_assert(MAPPREP_BLOCK == 64, "B");
		BigVec<Enc> enc(size_t(nx) * ny);
		struct Ctx {
			const Image* img;
			const Mask<255>* water;
			Enc* enc;
			int nx, ny;
			bool ownMap, ownWater;
			std::atomic<int> next{0};
		} ec{&img, &waterMask, enc.data(), nx, ny, ownMap, ownWater};
		auto encodeRows = [](void* a) {
			Ctx& c = *(Ctx*)a;
			const Image& img = *c.img;
			const int B = MAPPREP_BLOCK, MB = B / 2;
			std::vector<uint8_t> rgba(size_t(B) * B * 4);
			const Etc1Effort fast = ETC1_EFFORT_FAST;
			auto px = [&](int x, int y) { return size_t(std::min(y, img.h - 1)) * img.w + std::min(x, img.w - 1); };  // (past the edge: the last row and column again)
			for (int by; (by = c.next++) < c.ny;)
				for (int bx = 0; bx < c.nx; bx++) {
					Enc& e = c.enc[size_t(by) * c.nx + bx];
					bool solid = true;
					for (int y = 0; y < B; y++)
						for (int x = 0; x < B; x++) {
							uint8_t* o = &rgba[(size_t(y) * B + x) * 4];
							memcpy(o, &img.rgba[px(bx * B + x, by * B + y) * 4], 3), o[3] = 255;
							solid = solid && memcmp(o, &rgba[0], 3) == 0;
						}
					e.solid = solid, memcpy(e.col, &rgba[0], 3), e.known = false;
					if (c.ownMap && !solid) {
						if (g_pack) {
							uint64_t h = 1469598103934665603ull;
							for (size_t q = 0; q < rgba.size(); q += 8) {
								uint64_t w;
								memcpy(&w, &rgba[q], 8);
								h = (h ^ w) * 1099511628211ull, h ^= h >> 29;
							}
							e.src = h, e.known = g_pack->srcFind(h, e.blockH);
						}
						if (!e.known) etc1_encode_tex(e.etc, B, B, rgba.data(), 0, &fast);
					}
					bool dry = true, wet = true;
					for (int y = 0; y < MB; y++)
						for (int x = 0; x < MB; x++) {
							bool any = false;  // (on where any of its four map pixels is)
							for (int k = 0; k < 4; k++) any = any || (*c.water)[px(bx * B + x * 2 + (k & 1), by * B + y * 2 + (k >> 1))];
							const uint8_t w = any ? 15 : 0;
							dry = dry && w == 0, wet = wet && w == 15;
							uint8_t& q = e.l4[(size_t(y) * MB + x) / 2];
							q = (x & 1) ? uint8_t((q & 0x0F) | (w << 4)) : uint8_t((q & 0xF0) | w);
						}
					e.dry = dry, e.wet = wet;
				}
		};
		if (g_parallel && g_strips > 1) g_parallel(encodeRows, &ec, g_strips);
		else encodeRows(&ec);
		std::vector<uint8_t> etc(size_t(B) * B / 2), l4(size_t(MB) * MB / 2);
		for (int by = 0; by < ny; by++)
			for (int bx = 0; bx < nx; bx++) {
				const Enc& e = enc[size_t(by) * nx + bx];
				uint64_t& gm = gridMap[size_t(by) * nx + bx];
				if (!ownMap) {}  // (the map is an earlier episode's: its water only)
				else if (e.solid) mapSolid++, gm = MAPPREP_SOLID | uint64_t(e.col[0]) << 16 | uint64_t(e.col[1]) << 8 | e.col[2];
				else if (e.known) gm = e.blockH;
				else {
					memcpy(etc.data(), e.etc, etc.size()), gm = keep(etc, "etc1", mapFresh);
					if (g_pack) g_pack->srcAdd(e.src, gm);
				}
				uint64_t& gw = gridWater[size_t(by) * nx + bx];
				if (!ownWater) {}
				else if (e.dry || e.wet) maskSolid++, gw = e.wet ? 1 : 0;
				else memcpy(l4.data(), e.l4, l4.size()), gw = keep(l4, "l4", maskFresh);
			}
		if (g_pack) {
			packName(g_rec.sameMap, ownMap ? "" : sameMap), packName(g_rec.sameWater, ownWater ? "" : sameWater);
			g_rec.w = uint16_t(img.w), g_rec.h = uint16_t(img.h), g_rec.nx = uint16_t(nx), g_rec.ny = uint16_t(ny);
			g_rec.x0 = lo[0], g_rec.z0 = lo[2], g_rec.unitsPerPixel = 1.f / scale;
			gridMap.insert(gridMap.end(), gridWater.begin(), gridWater.end());  // (a map that is sameMap's: its own entries 0)
		}
		fprintf(stderr, "blocks: %dx%d, map %zu solid %zu new, mask %zu solid %zu new\n", nx, ny, mapSolid, mapFresh, maskSolid,
		        maskFresh);
		if (FILE* f = tilesDir ? fopen(recipePath.c_str(), "wb") : nullptr) fputs(argv[3], f), fclose(f);  // for the episodes after
		mark("blocks");
	}


	moversPart(lo, img, scale, pngs, nullptr, argv[3]);
	if (g_pack) {  // (the movers' sheet and the grid are apart: a thread's blobs can meet another's between)
		if (!g_grid.empty()) g_rec.grid = g_pack->blob(g_grid.data(), g_grid.size() * 8);
		g_pack->map(g_rec);
	}
	return 0;
}

// The stage archives on the disc ("/data/scene/bianco0.szs" -> "bianco0"), as --scenes prints them.
static std::vector<std::string> sceneNames(const char* iso) {
	std::vector<std::string> out;
	FILE* f = fopen(iso, "rb");
	if (!f) return out;
	uint8_t head[0x440];
	if (fread(head, 1, sizeof head, f) != sizeof head) { fclose(f); return out; }
	std::vector<uint8_t> fst(be32(head + 0x428));
	if (fseek(f, be32(head + 0x424), SEEK_SET) != 0 || fread(fst.data(), 1, fst.size(), f) != fst.size()) { fclose(f); return out; }
	fclose(f);
	const uint32_t n = be32(&fst[8]);
	for (uint32_t i = 1; i < n && i < 100000; i++)
		if (!fst[i * 12]) {
			std::string nm = (const char*)&fst[size_t(n) * 12 + (be32(&fst[i * 12]) & 0xFFFFFF)];
			if (nm.size() > 4 && nm.compare(nm.size() - 4, 4, ".szs") == 0) out.push_back(nm.substr(0, nm.size() - 4));
		}
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
	return out;
}

// The maps to make: every stage archive's, but those with no stage (the title, menus, shared files), and
// each floor of a layered one.
struct Job { std::string scene; int layer, layers; };
static std::vector<Job> mapJobs(const char* iso) {
	static const char* const kNotMaps[] = {"common", "endsave", "game_6", "guide", "mario", "nintendo", "option", "params",
	                                       "particle", "select", "subtitle", "title", "yoshi", "bosshanachanJpa", "test11", "dolpic_ex0"};
	std::vector<Job> jobs;
	for (const std::string& sc : sceneNames(iso)) {
		bool skip = false;
		for (const char* k : kNotMaps) skip |= sc == k;
		if (skip) continue;
		int layers = 1;
		for (const char* k : {"dolpic5", "dolpic6", "dolpic7", "dolpic8", "dolpic10"}) if (sc == k) layers = 3;
		for (const char* k : {"monte0", "monte1", "monte2", "monte3", "monte4", "monte5", "monte6", "monte7"}) if (sc == k) layers = 2;
		for (const char* k : {"delfino0", "delfino1", "delfino2", "delfino3", "delfino4"}) if (sc == k) layers = 4;  // (kHotelFloorsVents)
		for (int l = 0; l < layers; l++) jobs.push_back({sc, l, layers});
	}
	return jobs;
}

static size_t s_maxSzs = 0, s_maxArc = 0;
static std::mutex s_liveLock;
static std::string s_liveName;
static std::atomic<uint32_t> s_mapsDone{0}, s_maps{0}, s_msMaps{0};
static void printStepTimes(const char* what) {
	std::vector<std::pair<double, std::string>> v;
	{
		std::lock_guard<std::mutex> g(s_stepLock);
		for (auto& [k, ms] : s_stepMs) v.push_back({ms, k});
	}
	std::sort(v.rbegin(), v.rend());
	fprintf(stderr, "mapprep: time by step, %s:", what);
	for (auto& [ms, k] : v) {
		const double par = s_stepParMs.count(k) ? s_stepParMs[k] : 0;
		fprintf(stderr, " %s %.1f s (one thread %.1f),", k.c_str(), ms / 1000, (ms - par) / 1000);
	}
	fprintf(stderr, "\n");
}
struct RunCtx {
	const char* iso;
	std::vector<Job> jobs;
	std::set<std::string> prefix;  // the stage files every map of which is a listed episode's (Archive::prefix)
	std::atomic<size_t> next{0};
};
static void runWork(void* arg) {
	RunCtx& c = *(RunCtx*)arg;
	// Two archives: the one whose maps are being made, and the next stage's, read meanwhile on the reader
	// thread (I/O and Yaz0 there, the drawing here). A stage's layers are one archive.
	Archive slot[2];
	std::vector<uint8_t> szs;
	szs.reserve(s_maxSzs);
	for (Archive& a : slot) a.arc.reserve(s_maxArc), a.szs = &szs;
	int cur = -1, pending = -1;
	void* reader = nullptr;
	for (size_t j; !g_stop && (j = c.next++) < c.jobs.size();) {
		const Job& jb = c.jobs[j];
		if (cur < 0 || slot[cur].scene != jb.scene) {
			if (pending >= 0 && slot[pending].scene == jb.scene) {
				if (reader) s_readerJoin(reader);
				reader = nullptr, cur = pending, pending = -1;
			}
			else {  // (no reader, or it read another: this one now, here)
				if (reader) s_readerJoin(reader), reader = nullptr, pending = -1;
				cur = cur < 0 ? 0 : cur ^ 1;
				slot[cur].iso = c.iso, slot[cur].scene = jb.scene, slot[cur].ok = false, slot[cur].prefix = c.prefix.count(jb.scene) > 0;
				readArchive(&slot[cur]);
			}
		}
		if (pending < 0 && s_readerStart)  // the next stage's, read ahead into the other slot
			for (size_t k = j + 1; k < c.jobs.size(); k++)
				if (c.jobs[k].scene != jb.scene) {
					const int o = cur ^ 1;
					slot[o].iso = c.iso, slot[o].scene = c.jobs[k].scene, slot[o].ok = false, slot[o].prefix = c.prefix.count(c.jobs[k].scene) > 0;
					if ((reader = s_readerStart(readArchive, &slot[o]))) pending = o;
					break;
				}
		g_ready = &slot[cur];
		std::string label = jb.scene + (jb.layers > 1 ? "-l" + std::to_string(jb.layer) : "");
		{ std::lock_guard<std::mutex> g(s_liveLock); s_liveName = label; }
		if (getenv("MAPPREP_TIMES")) fprintf(stderr, "mapprep: making %s\n", label.c_str());  // (where a run stops, if it does)
		std::string layer = std::to_string(jb.layer), a0 = "mapprep", a1 = c.iso, a2 = jb.scene, a4 = "1024";
		g_layerArg = layer.c_str();
		char* av[] = {a0.data(), a1.data(), a2.data(), label.data(), a4.data(), nullptr};
		const auto t = std::chrono::steady_clock::now();
		if (getenv("MAPPREP_BIGLOG")) { std::lock_guard<std::mutex> g(s_bigLogLock); s_bigPeak = s_bigNow, s_otherPeak = 0; }
		// (the rest of this stage's file, if a map needs it: the reader done first, as it reads into the same buffer)
		g_needArchive = [&](size_t n) {
			if (reader) s_readerJoin(reader), reader = nullptr;
			finishArchive(slot[cur], n);
		};
		makeMap(5, av);
		g_needArchive = nullptr;
		keptMaking(label, false);
		if (getenv("MAPPREP_BIGLOG")) fprintf(stderr, "map peak %s big %zu MB, other %zu MB, archive %zu KB\n", label.c_str(), s_bigPeak >> 20, s_otherPeak >> 20, slot[cur].arc.size() >> 10);
		g_ready = nullptr;
		if (s_arena.nRegions && s_arena.inUse)  // (should not happen: a map's buffer outlived it)
			fprintf(stderr, "mapprep: %s left %zu KB of the map area in use\n", label.c_str(), s_arena.inUse >> 10);
		s_msMaps += uint32_t(std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count() * 1000);
		if (++s_mapsDone % 20 == 0 && getenv("MAPPREP_TIMES")) {  // (so far: a part of a run compares too)
			char what[32];
			snprintf(what, sizeof what, "first %u maps", unsigned(s_mapsDone));
			printStepTimes(what);
		}
	}
	if (reader) s_readerJoin(reader);
}

void mapprepLive(MapprepStats* s, char* name, size_t n) {
	if (s) s->maps = s_maps, s->mapsDone = s_mapsDone, s->msMaps = s_msMaps, s->skipped = g_skipped;
	if (name && n) {
		std::lock_guard<std::mutex> g(s_liveLock);
		snprintf(name, n, "%s", s_liveName.c_str());
	}
}
void mapprepStop() { g_stop = true; }

const char* mapprepRun(const char* iso, const char* dir, int threads, MapprepParallel parallel, uint32_t budgetMB, MapprepStats* stats) {
	g_stop = false, s_mapsDone = 0, s_msMaps = 0, g_skipped = 0;
	RunCtx c;
	c.iso = iso, c.jobs = mapJobs(iso);
	{	// each episode sharing an earlier map's pictures (kSameAs) right after that map: it makes only its movers,
		// from what that map keeps, kept a short while
		auto label = [](const Job& jb) { return jb.scene + (jb.layers > 1 ? "-l" + std::to_string(jb.layer) : ""); };
		auto sourceOf = [](const std::string& l) -> const char* {
			for (const auto& e : kSameAs) if (l == e.scene) return e.map;
			return nullptr;
		};
		// (and every layer of a stage file together, so each file is read once: layer by layer, the hotel's,
		// the Plaza's and Pianta's files were read three or four times, 33 reads more of 105)
		auto sceneOf = [](const char* l) { std::string s(l); const size_t d = s.rfind("-l"); return d == std::string::npos ? s : s.substr(0, d); };
		std::vector<std::string> scenes, sharerScenes;
		for (const Job& jb : c.jobs) {
			auto& v = sourceOf(label(jb)) ? sharerScenes : scenes;
			if (std::find(v.begin(), v.end(), jb.scene) == v.end()) v.push_back(jb.scene);
		}
		std::vector<Job> out;
		auto add = [&](const std::string& sc) { for (const Job& jb : c.jobs) if (jb.scene == sc) out.push_back(jb); };
		std::vector<bool> placed(sharerScenes.size());
		for (const std::string& sc : scenes) {
			add(sc);
			for (size_t i = 0; i < sharerScenes.size(); i++)
				for (const Job& jb : c.jobs)
					if (!placed[i] && jb.scene == sharerScenes[i] && sourceOf(label(jb)) && sceneOf(sourceOf(label(jb))) == sc) { add(sharerScenes[i]), placed[i] = true; break; }
		}
		for (size_t i = 0; i < sharerScenes.size(); i++) if (!placed[i]) add(sharerScenes[i]);
		c.jobs.swap(out);
		// the stage files only listed episodes are made from: unpacked only to their object lists, as their
		// movers' sprites mostly come from the map they share (finished if one needs its models)
		if (!getenv("MAPPREP_ALL") && !getenv("MAPPREP_NOPREFIX")) {
			std::map<std::string, bool> all;
			for (const Job& jb : c.jobs) {
				auto it = all.emplace(jb.scene, true).first;
				bool listed = false;  // (its map and its water both another's: it makes only its movers)
				for (const auto& e : kSameAs) listed = listed || ((label(jb) == e.scene || jb.scene == e.scene) && e.map && e.water);
				it->second = it->second && listed;
			}
			for (auto& [sc, yes] : all) if (yes) c.prefix.insert(sc);
		}
		// (a map is being made from when it is first in the jobs' order, so its sharers wait for it)
		for (const Job& jb : c.jobs) keptMaking(label(jb), true);
	}
	if (const char* only = getenv("MAPPREP_ONLY")) {  // (testing: one map, by its label, e.g. bianco0 or dolpic5-l1)
		decltype(c.jobs) keep;
		if (only[0] == '.' && only[1] == '.') {  // "..label": every map up to and including that one
			for (auto& jb : c.jobs) {
				keep.push_back(jb);
				if (jb.scene + (jb.layers > 1 ? "-l" + std::to_string(jb.layer) : "") == only + 2) break;
			}
		} else
		for (auto& jb : c.jobs)
			if ((std::string(",") + only + ",").find("," + jb.scene + (jb.layers > 1 ? "-l" + std::to_string(jb.layer) : "") + ",") != std::string::npos)
				keep.push_back(jb);  // (several: separated by commas)
		c.jobs.swap(keep);
	}
	s_maps = uint32_t(c.jobs.size());
	if (c.jobs.empty() || !sceneSizes(iso, s_maxSzs, s_maxArc)) return "the disc image could not be read";
	if (g_objTable.empty()) {  // (once, before the threads)
		if (const char* tbl = getenv("MAPPREP_OBJTABLE")) readObjTable(tbl);
		else builtInObjTable();
	}
	if (g_objTable.empty()) return "this build has no map objects' table";
	mkdir(dir, 0777);
	const std::string path = std::string(dir) + "/" MAPPREP_PACK_NAME, tmp = path + ".tmp";
	MapPack pk;
	pk.f = fopen(tmp.c_str(), "wb");
	if (!pk.f) return "the pack could not be written";
	// (the SD card: a 2 KB write a block cost the console 20 ms each, most of the maps' time; few large ones)
	setvbuf(pk.f, nullptr, _IOFBF, 256u << 10);
	MapprepPackHeader hd{};
	pk.put(&hd, sizeof hd);
	g_pack = &pk;
	MemBudget::total = size_t(budgetMB) << 20, MemBudget::peak = 0;
	// one map at a time, its drawing shared out in strips (rasterStrips): a map's memory once, whatever the
	// threads (maps on threads of their own took a map's memory each, more than the console has)
	g_parallelRaw = parallel, g_parallel = parallel ? timedParallel : nullptr, g_strips = std::max(1, threads);
	runWork(&c);
	g_parallel = nullptr, g_strips = 1;
	g_pack = nullptr;
	if (getenv("MAPPREP_TIMES")) {
		printStepTimes("all maps");
		s_stepMs.clear(), s_stepParMs.clear();
	}
	if (stats) mapprepLive(stats, nullptr, 0), stats->blocks = uint32_t(pk.order.size()), stats->peakHeld = uint32_t(MemBudget::peak >> 20);
	if (g_stop) {
		fclose(pk.f), remove(tmp.c_str());
		return "stopped";
	}
	// the index: the blocks in the order they were written, the maps by name (the game's binary search)
	std::sort(pk.maps.begin(), pk.maps.end(), [](const MapprepMap& a, const MapprepMap& b) { return strcmp(a.name, b.name) < 0; });
	memcpy(hd.magic, "MAPP", 4), hd.version = MAPPREP_PACK_VERSION;
	hd.blocks = uint32_t(pk.order.size()), hd.blocksOffset = pk.put(pk.order.data(), pk.order.size() * sizeof(MapprepBlock));
	hd.maps = uint32_t(pk.maps.size()), hd.mapsOffset = pk.put(pk.maps.data(), pk.maps.size() * sizeof(MapprepMap));
	const bool ok = !pk.failed && fseek(pk.f, 0, SEEK_SET) == 0 && fwrite(&hd, sizeof hd, 1, pk.f) == 1;
	if (fclose(pk.f) != 0 || !ok) {
		remove(tmp.c_str());
		return "the pack could not be written";
	}
	remove(path.c_str());
	if (rename(tmp.c_str(), path.c_str()) != 0) return "the pack could not be written";
	if (stats) stats->bytesWritten = pk.at;
	return nullptr;
}

int mapprepTool(int argc, char** argv) {
	// mapprep <disc> --all <out dir> [threads]: every stage's maps (and its floors' and rooms'), the maps
	// shared out among the threads, as the console's first run will make them (MAPPREP_TILES for the pack)
	if (argc >= 4 && strcmp(argv[2], "--all") == 0) {
		std::vector<Job> jobs = mapJobs(argv[1]);
		if (const char* tbl = getenv("MAPPREP_OBJTABLE")) readObjTable(tbl);  // (once, before the threads)
		else builtInObjTable();
		const int nt = argc > 4 ? std::max(1, atoi(argv[4])) : 1;
		if (const char* b = getenv("MAPPREP_BUDGET_MB")) MemBudget::total = size_t(atoi(b)) << 20;
		std::atomic<size_t> next{0};
		std::mutex outLock;
		const auto t0 = std::chrono::steady_clock::now();
		auto work = [&]() {
			for (size_t j; (j = next++) < jobs.size();) {
				const Job& jb = jobs[j];
				std::string out = std::string(argv[3]) + "/" + jb.scene + (jb.layers > 1 ? "-l" + std::to_string(jb.layer) : "") + ".png";
				std::string layer = std::to_string(jb.layer);
				g_layerArg = layer.c_str();
				std::string a0 = argv[0], a1 = argv[1], a2 = jb.scene, a4 = "1024";
				char* av[] = {a0.data(), a1.data(), a2.data(), out.data(), a4.data(), nullptr};
				const auto t = std::chrono::steady_clock::now();
				const int rc = makeMap(5, av);
				std::lock_guard<std::mutex> g(outLock);
				long rss = 0;
				if (FILE* f = fopen("/proc/self/status", "r")) {
					char ln[128];
					while (fgets(ln, sizeof ln, f)) sscanf(ln, "VmRSS: %ld", &rss);
					fclose(f);
				}
				printf("%-16s %6.2f s  rc=%d  mem %ld MB\n", (jb.scene + (jb.layers > 1 ? "-l" + layer : "")).c_str(),
				       std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(), rc, rss >> 10);
				fflush(stdout);
			}
		};
		std::vector<std::thread> ths;
		for (int i = 0; i < nt; i++) ths.emplace_back(work);
		for (std::thread& t : ths) t.join();
		printf("TOTAL %.1f s on %d threads, %zu maps\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), nt, jobs.size());
		return 0;
	}
	// mapprep <disc> --pack <dir> [threads] [budget MB]: the pack, as the console's first run makes it
	if (argc >= 4 && strcmp(argv[2], "--pack") == 0) {
		const int nt = argc > 4 ? std::max(1, atoi(argv[4])) : 1;
		MapprepStats st{};
		const auto t0 = std::chrono::steady_clock::now();
		if (!getenv("MAPPREP_NOREADER"))
			mapprepSetReader([](void (*fn)(void*), void* arg) -> void* { return new std::thread(fn, arg); },
			                 [](void* t) { ((std::thread*)t)->join(), delete (std::thread*)t; });
		// MAPPREP_ARENA=heapMB,linearMB: the map area made of two blocks of those sizes, as the console's
		// (its heap's and its linear heap's), to see on PC whether every map fits in them
		std::vector<void*> areas;
		if (const char* ar = getenv("MAPPREP_ARENA")) {
			const char* comma = strchr(ar, ',');
			for (size_t mb : {size_t(atoi(ar)), comma ? size_t(atoi(comma + 1)) : size_t(0)})
				if (mb) areas.push_back(malloc(mb << 20)), mapprepArenaAdd(areas.back(), mb << 20);
		}
		const char* fail = mapprepRun(argv[1], argv[3], nt, [](void (*fn)(void*), void* arg, int n) {
			std::vector<std::thread> ths;
			for (int i = 0; i < n; i++) ths.emplace_back(fn, arg);
			for (std::thread& t : ths) t.join();
		}, argc > 5 ? uint32_t(atoi(argv[5])) : 0, &st);
		printf("%s: %u of %u maps, %u blocks, %llu KB, %.1f s on %d threads (maps %u ms summed), budget peak %u MB, %u left out\n", fail ? fail : "pack made",
		       st.mapsDone, st.maps, st.blocks, (unsigned long long)(st.bytesWritten >> 10),
		       std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), nt, st.msMaps, st.peakHeld, st.skipped);
		if (!areas.empty()) {
			size_t total, peak;
			mapprepArenaInfo(&total, &peak, nullptr);
			printf("map area %zu MB, peak %zu MB; archive slots %zu MB\n", total >> 20, peak >> 20, mapprepSharedBytes(argv[1]) >> 20);
			mapprepArenaClear();
			for (void* p : areas) free(p);
		}
		return fail ? 1 : 0;
	}
	g_layerArg = getenv("MAPPREP_LAYER");
	return makeMap(argc, argv);
}
