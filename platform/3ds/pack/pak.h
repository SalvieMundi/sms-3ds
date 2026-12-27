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
