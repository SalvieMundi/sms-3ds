// Offline material/TEV pack -- P1 foundation: walk the disc, enumerate the distinct J3D materials.
// See matprep.h and memory matprep-plan for the plan (reconstruction, bake and pack follow).
#include "matprep.h"

#include <stdint.h>
#include <string.h>

#include <unordered_set>
#include <vector>

#include "../pack/disc.h"  // pack::discFiles/readAt/yaz0/Rarc/j3dSections, be16/be32

namespace matprep {
namespace {
using pack::be16;
using pack::be32;

// FNV-1a over a material entry's bytes: distinct materials are counted by distinct entry bytes (the
// MAT3 index table shares one entry between several material indices).
uint64_t hashBytes(const uint8_t* p, size_t n) {
	uint64_t h = 1469598103934665603ULL;
	for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ULL;
	return h;
}

// The MAT3 section of a J3D model, or null. (RARC entries and bare files are both tried by the caller.)
const uint8_t* j3dMat3(const uint8_t* buf, size_t n) {
	if (n < 0x20 || memcmp(buf, "J3D", 3) != 0) return nullptr;
	const uint8_t* mat = nullptr;
	pack::j3dSections(buf, n, [&](const char* tag, const uint8_t* sec, uint32_t) {
		if (!memcmp(tag, "MAT3", 4)) mat = sec;
		return true;
	});
	return mat;
}

// Each material entry is 0x14C bytes; the count is be16(mat+0x08); entry i is reached through the index
// table at be32(mat+0x10) (one be16 per material index) into the entry array at be32(mat+0x0C). Distinct
// entries are the materials the bake will reconstruct. `seen` dedups across the whole disc.
void enumerateMaterials(const uint8_t* mat, size_t n, std::unordered_set<uint64_t>& seen, MatprepStats& st) {
	const uint32_t count = be16(mat + 0x08);
	const uint32_t entTabOff = be32(mat + 0x0C), idxTabOff = be32(mat + 0x10);
	if (entTabOff >= n || idxTabOff >= n) return;
	for (uint32_t mi = 0; mi < count; mi++) {
		if (idxTabOff + (mi + 1) * 2 > n) break;
		const uint32_t ei = be16(mat + idxTabOff + mi * 2);
		const size_t off = entTabOff + size_t(ei) * 0x14C;
		if (off + 0x14C > n) continue;
		if (seen.insert(hashBytes(mat + off, 0x14C)).second) st.materials++;
	}
}

void tryModel(const uint8_t* buf, size_t n, std::unordered_set<uint64_t>& seen, MatprepStats& st) {
	const uint8_t* mat = j3dMat3(buf, n);
	if (!mat) return;
	st.models++;
	enumerateMaterials(mat, n - size_t(mat - buf), seen, st);
}

}  // namespace

const char* run(const char* iso, const char* outDir, MatprepStats* stOut, MatprepProgress progress, void* progressArg) {
	(void)outDir;
	FILE* f = fopen(iso, "rb");
	if (!f) return "cannot open the disc image";
	std::vector<pack::DiscFile> files;
	if (!pack::discFiles(f, files)) {
		fclose(f);
		return "the disc image is not readable";
	}

	MatprepStats st;
	std::unordered_set<uint64_t> seen;
	std::vector<uint8_t> raw, dec;
	const uint32_t total = uint32_t(files.size());
	uint32_t done = 0;
	constexpr uint32_t kMaxModelFile = 16u << 20;  // models are a few MB; the .thp movies above this hold none
	for (const pack::DiscFile& df : files) {
		if (df.size <= kMaxModelFile) {
			raw.resize(df.size);
			if (pack::readAt(f, df.off, raw.data(), df.size)) {
				const uint8_t* data = raw.data();
				size_t dlen = raw.size();
				bool ok = true;
				if (raw.size() >= 16 && memcmp(raw.data(), "Yaz0", 4) == 0) {
					ok = pack::yaz0(raw.data(), raw.size(), dec);
					data = dec.data();
					dlen = dec.size();
				}
				if (ok) {
					pack::Rarc ar;
					if (ar.open(data, dlen)) {
						for (uint32_t i = 0; i < ar.numEnt; i++) {
							pack::Rarc::Entry en;
							if (!ar.entry(i, en) || en.isDir() || en.size < 0x20) continue;
							if (size_t(en.start) + en.size > dlen - ar.dataOff) continue;
							tryModel(ar.fileData(en), en.size, seen, st);
						}
					} else {
						tryModel(data, dlen, seen, st);
					}
				}
			}
		}
		if (progress) progress(progressArg, ++done, total);
	}
	fclose(f);

	if (stOut) *stOut = st;
	return nullptr;
}

}  // namespace matprep
