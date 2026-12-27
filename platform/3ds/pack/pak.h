// Shared container pieces for the offline packs: the header magic/version check every pack's reader
// repeats, a typed binary search over a sorted index, and Writer, the "whole file or none of it"
// output (a .tmp renamed into place) the generators share. Portable, integer-only, no 3DS calls, so
// the same code runs on the console's first-run pass and in the PC/Linux tools.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <string>

namespace pack {

// A pack begins with char magic[4] then uint32 version. True when both are the ones the reader wants.
inline bool headerOk(const char magic[4], uint32_t version, const char* wantMagic, uint32_t wantVersion) {
	return memcmp(magic, wantMagic, 4) == 0 && version == wantVersion;
}

// The display-list key hash: a portable copy of the game's list-bytes hash (gx_fifo.cpp hashBytes, the
// 32-bit-lane xxHash32 variant the ARM11 build uses, seed 0) so the offline vertex pack and the game
// agree on a list's key. The game side reuses the DlEntry hash it already computes (e.hash == this on
// the ARM build); the tool calls this. It reads the raw list bytes as little-endian 32-bit words (both
// the 3DS and the PC/Linux tools are little-endian), so it hashes the same bytes the game sees.
inline uint32_t hashRotl(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }
inline uint32_t hashMix(uint32_t h) {
	h ^= h >> 15;
	h *= 0x85EBCA77u;
	h ^= h >> 13;
	h *= 0xC2B2AE3Du;
	h ^= h >> 16;
	return h;
}
inline uint64_t hashDL(const void* data, size_t n) {
	const uint32_t P1 = 0x9E3779B1u, P2 = 0x85EBCA77u, P3 = 0xC2B2AE3Du, P4 = 0x27D4EB2Fu;
	const uint8_t* p = static_cast<const uint8_t*>(data);
	const uint32_t s0 = uint32_t(n), s1 = 0x165667B1u;  // seed 0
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

// A display-list's key for the vertex pack: the hash of its bytes folded with the hashes of the
// attribute-array ranges it reads (each paired with its CP array slot, in ascending slot order). Two
// lists with the same byte stream but different arrays -- common, since many models share an index
// topology -- get different keys, so one never serves the other's geometry. `n` is at most 16 (the CP
// array count). The game computes the same from a recorded list's e.hash and its DlArray hashes.
struct ArrHash {
	uint8_t slot;
	uint64_t hash;
};
inline uint64_t hashDLKey(uint64_t dlHash, const ArrHash* arr, int n) {
	uint8_t buf[8 + 16 * 9];
	size_t o = 0;
	memcpy(buf + o, &dlHash, 8);
	o += 8;
	for (int i = 0; i < n && i < 16; i++) {
		buf[o++] = arr[i].slot;
		memcpy(buf + o, &arr[i].hash, 8);
		o += 8;
	}
	return hashDL(buf, o);
}

// The first entry equal to key under less in a sorted index [idx, idx+n), or null. Entries that
// compare equal keep the disc's order (lower_bound), so the caller may walk on while they stay equal.
template <class E, class Less>
const E* find(const E* idx, size_t n, const E& key, Less less) {
	const E* it = std::lower_bound(idx, idx + n, key, less);
	return it != idx + n && !less(key, *it) ? it : nullptr;
}

// A pack written to <dir>/<name> through <dir>/<name>.tmp, put in place only once whole: FAT's rename
// does not replace a file, so the old one is removed first, after the new one is complete. Tracks the
// running byte offset (tell) and any write failure. Not thread-safe: a threaded generator serialises
// its writes (texprep holds a lock while it appends a texture's blobs).
class Writer {
public:
	// Opens <dir>/<name>.tmp for writing (dir created if missing). bufBytes>0 sets a write buffer of
	// that size (the SD card wants few large writes). False if the file could not be opened.
	bool open(const char* dir, const char* name, size_t bufBytes = 0);
	bool isOpen() const { return f_ != nullptr; }
	FILE* file() const { return f_; }
	uint32_t tell() const { return at_; }  // bytes written so far, i.e. the next append's offset
	bool failed() const { return failed_; }
	void setFailed() { failed_ = true; }
	bool write(const void* p, size_t n);  // appends n bytes; tracks the offset; records any short write
	bool seekStart();                     // back to byte 0, to rewrite a header filled in at the end
	// Closes the file. If keep and nothing failed, atomically replaces <dir>/<name>; otherwise discards
	// the .tmp. Returns true only when the final file is in place.
	bool finish(bool keep);

private:
	FILE* f_ = nullptr;
	std::string path_, tmp_;
	uint32_t at_ = 0;
	bool failed_ = false;
};

}  // namespace pack
