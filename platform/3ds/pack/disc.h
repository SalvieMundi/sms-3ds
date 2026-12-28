// Shared disc-image reading for the offline packs (texprep, mapprep, and the data types to come):
// the GameCube disc's file table, Yaz0 decompression (whole and resumable), and the container formats
// inside it (RARC archives, J3D models). Portable C++ with no 3DS calls and integer arithmetic
// throughout, so the console's first-run pass and the PC tools read the player's disc the same way
// and make identical packs.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

// FNV-1a over a path's last component, lower-cased: a disc file's identity, how the packs name the
// disc file their groups belong to. Matches texprep's texprepNameHash (ASCII paths), so a pack built
// here and the game name the same file the same way; the game hashes the archive path it opens.
inline uint64_t fileNameHash(const char* path) {
	const char* b = path;
	for (const char* p = path; *p; p++)
		if (*p == '/' || *p == '\\') b = p + 1;
	uint64_t h = 0xcbf29ce484222325ull;
	for (; *b; b++) {
		uint8_t c = uint8_t(*b);
		if (c >= 'A' && c <= 'Z') c = uint8_t(c + 32);
		h = (h ^ c) * 0x100000001b3ull;
	}
	return h;
}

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

// A RARC archive (magic "RARC", the unpacked form of a .szs/.arc), parsed for either traversal the
// preppers use: texprep walks the flat entry list [0, numEnt); mapprep walks the node hierarchy to
// build each file's path. Each prepper's output bytes depend on the order it visits files in, so this
// parses the format and leaves the walk, and its order, to the caller. All offsets are from the RARC's
// own base; a file's data lies at dataOff + Entry::start.
struct Rarc {
	const uint8_t* d = nullptr;
	size_t n = 0;
	uint32_t dataOff = 0, nodeOff = 0, entOff = 0, strOff = 0, numEnt = 0;

	// Reads the header. False if d (n bytes) is not a RARC archive or is too small.
	bool open(const uint8_t* buf, size_t len) {
		if (len < 0x40 || memcmp(buf, "RARC", 4) != 0) return false;
		d = buf, n = len;
		dataOff = be32(d + 0x0C) + 0x20;
		numEnt = be32(d + 0x28);
		nodeOff = be32(d + 0x24) + 0x20;
		entOff = be32(d + 0x2C) + 0x20;
		strOff = be32(d + 0x34) + 0x20;
		return true;
	}

	struct Entry {
		uint16_t flags = 0;           // bit 0x0200 set: a folder, not a file
		const char* name = "";        // into the string table ("" if its offset is out of range)
		uint32_t start = 0, size = 0; // a file's data at dataOff + start; a folder's node index in start
		bool isDir() const { return (flags & 0x0200) != 0; }
	};
	// Entry e (one of [0, numEnt), or any index a node's run names). False if its 16-byte record is
	// cut off by the end of the archive.
	bool entry(uint32_t e, Entry& out) const {
		const size_t q = entOff + size_t(e) * 0x14;
		if (q + 0x10 > n) return false;
		out.flags = be16(d + q + 4);
		const uint16_t noff = be16(d + q + 6);
		out.name = strOff + noff < n ? reinterpret_cast<const char*>(d + strOff + noff) : "";
		out.start = be32(d + q + 8);
		out.size = be32(d + q + 12);
		return true;
	}

	struct Node {
		uint32_t firstEntry = 0;
		uint16_t count = 0;
	};
	// Node ni (the root is 0); its entries are [firstEntry, firstEntry + count). False if out of range.
	bool node(uint32_t ni, Node& out) const {
		const size_t no = nodeOff + size_t(ni) * 16;
		if (no + 16 > n) return false;
		out.count = be16(d + no + 10);
		out.firstEntry = be32(d + no + 12);
		return true;
	}

	const uint8_t* fileData(const Entry& e) const { return d + dataOff + e.start; }
};

// Visits a J3D model's sections (buf, n bytes) as (tag, section start, size) in file order, until
// `visit` returns false or the sections run out. The caller has already checked buf is a J3D file
// ("J3D1"/"J3D2"): the magic differs between the preppers (texprep accepts both, mapprep only "J3D2"),
// so each keeps its own test and its own idea of which disc files are models, and this only iterates.
template <class F>
inline void j3dSections(const uint8_t* buf, size_t n, F&& visit) {
	if (n < 0x10) return;
	const uint32_t count = be32(buf + 0x0C);
	for (size_t s = 0, at = 0x20; s < count && at + 8 <= n; s++) {
		const uint32_t size = be32(buf + at + 4);
		if (!visit(reinterpret_cast<const char*>(buf + at), buf + at, size)) return;
		if (size < 8) return;
		at += size;
	}
}

}  // namespace pack
