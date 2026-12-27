// Shared disc-image reading for the offline packs (texprep, mapprep, and the data types to come):
// the GameCube disc's file table, and Yaz0 decompression (whole and resumable). Portable C++ with
// no 3DS calls and integer arithmetic throughout, so the console's first-run pass and the PC tools
// read the player's disc the same way and make identical packs.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <string>
#include <vector>

namespace pack {

// Big-endian reads of the disc's words.
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

// A file in the disc image: its path ("/data/scene/dolpic0.szs") and where it lies.
struct DiscFile {
	std::string path;
	uint32_t off, size;
};

// Reads n bytes at off of f into out (one seek, one read).
bool readAt(FILE* f, uint64_t off, void* out, size_t n);

// Every file in the image's file table, in table order (f opened for reading). False: the header or
// table could not be read.
bool discFiles(FILE* f, std::vector<DiscFile>& out);

// The file at `want` in the image at `iso`: discLocate gives where it lies, discRead reads its
// bytes. False: not found, or the image could not be read.
bool discLocate(const char* iso, const std::string& want, uint32_t& off, uint32_t& size);
bool discRead(const char* iso, const std::string& want, std::vector<uint8_t>& out);

// Yaz0: out gets the decompressed bytes. False if d (n bytes) is not a Yaz0 stream or is malformed.
bool yaz0(const uint8_t* d, size_t n, std::vector<uint8_t>& out);
// Yaz0, or a copy of d when it is not a Yaz0 stream (some archives are stored raw): true unless a
// Yaz0 stream is malformed.
bool yaz0OrCopy(const std::vector<uint8_t>& d, std::vector<uint8_t>& out);

// Yaz0 that stops and resumes: a stage file unpacked only as far as a movers-only episode needs it,
// finished when it needs more. Yaz0Pos holds where the packed stream was left; `size` is the
// stream's total output (the Yaz0 header's), which the caller fills before the first run.
struct Yaz0Pos {
	size_t in = 16, out = 0, size = 0;
	uint8_t code = 0;
	int bit = 8;
};
// Unpacks from d (avail bytes of it read so far; all of it: last) into out until `until` output
// bytes exist. False: the stream is malformed, or ended before `until` with no more to come.
bool yaz0Run(const uint8_t* d, size_t avail, bool last, uint8_t* out, Yaz0Pos& z, size_t until);

}  // namespace pack
