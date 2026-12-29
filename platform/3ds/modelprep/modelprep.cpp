// models.pak, made from the disc (modelprep.h, modelpak.h; memory model-pack-design). For every J3D
// model file: the model as the game's loader receives it (host order, port_endian_j3d) is hashed for
// its key; each of its materials is built by J3D's own factory with each set of load flags the game
// uses, its display list applied to the shared TEV core's register file, and baked for each vertex
// format the model's shapes draw with (the TEV cache key holds the draw's format). Entries stream to
// the pack model by model; only the index stays in memory.
#include "modelprep.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "../pack/disc.h"            // pack::discFiles/readAt/yaz0/Rarc/j3dSections, be16/be32
#include "../vertprep/vertprep.h"    // vertprep::shapeFormats (the draws' vertex formats)
#include "modelpak.h"

// The J3D side (the PC tool links the decomp's material factory; tools/modelprep/host) and the shared
// TEV core's bridge (gx3ds_tevxlat.cpp).
extern "C" int port_endian_j3d(void* data, uint32_t size);
extern "C" void modelprep_j3d_textures(const void* tex1);
extern "C" int modelprep_j3d_material_dl(const void* mat3, int idx, unsigned flags, const unsigned char** dl,
                                         unsigned* n);
extern "C" uint64_t gxbake_hash(const void* p, size_t n, uint64_t seed);
extern "C" uint32_t gxbake_layout();
extern "C" uint32_t gxbake_stage_bytes();
extern "C" uint32_t gxbake_tev_bytes();
extern "C" void gxbake_reset_frame(uint32_t scissorTL, uint32_t scissorBR, uint32_t peControl);
extern "C" int gxbake_apply_dl(const uint8_t* p, uint32_t n);
extern "C" int gxbake_bake(uint32_t fmt, uint8_t* out, char* text, size_t textBytes);
extern "C" uint32_t gxbake_symerr_off();
extern "C" uint32_t gxbake_notes_off();
extern "C" uint32_t gxbake_notes_end();

namespace modelprep {
namespace {
using pack::be16;
using pack::be32;

struct Ctx {
	Options opt;
	pack::Writer* w = nullptr;
	std::vector<modelpak::Index> index;
	std::set<std::pair<uint64_t, uint32_t>> seen;  // (key, size) already packed
	uint32_t entryBytes = 0;
	std::vector<uint8_t> entry;                      // one bake, reused
	ModelprepStats st;
};

// The section with tag (4 bytes) of a J3D model, or null.
const uint8_t* section(const uint8_t* buf, size_t n, const char* tag) {
	const uint8_t* found = nullptr;
	pack::j3dSections(buf, n, [&](const char* t, const uint8_t* sec, uint32_t) {
		if (!memcmp(t, tag, 4)) found = sec;
		return true;
	});
	return found;
}

// Two bakes of one key: equal apart from what the game does not take from an entry (the per-texture
// notes, the draw's own) and the solver's error measurements (int16 symErrOld, symErrNew: from its memo).
bool sameBake(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
	if (a.size() != b.size()) return false;
	const size_t t = 16 + gxbake_stage_bytes(), n0 = t + gxbake_notes_off(), n1 = t + gxbake_notes_end(),
	             e0 = t + gxbake_symerr_off(), e1 = e0 + 4;
	return !memcmp(a.data(), b.data(), n0) && !memcmp(a.data() + n1, b.data() + n1, e0 - n1) &&
	       !memcmp(a.data() + e1, b.data() + e1, a.size() - e1);
}

void bakeModel(const uint8_t* disc, size_t n, Ctx& c) {
	if (n < 0x20 || memcmp(disc, "J3D2bmd3", 8) != 0) return;  // (bmd2/bdl lack MAT3: as the loader's v26 path)
	const uint8_t* mat = section(disc, n, "MAT3");
	if (!mat) return;
	c.st.models++;
	const uint32_t size = be32(disc + 8);
	if (size < 0x20 || size > n) return;
	std::vector<uint32_t> fmts;
	vertprep::shapeFormats(disc, size, fmts);
	if (fmts.empty()) return;

	std::vector<uint8_t> host(disc, disc + size);
	port_endian_j3d(host.data(), size);
	uint32_t keyBytes = 0;
	const uint64_t key = modelpak::modelKey(host.data(), size, gxbake_hash, keyBytes);
	if (!key || !c.seen.insert({key, keyBytes}).second) return;
	c.st.distinctModels++;
	const uint8_t* tex1 = section(disc, size, "TEX1");
	modelprep_j3d_textures(tex1 ? host.data() + (tex1 - disc) : nullptr);
	const uint8_t* hostMat = host.data() + (mat - disc);

	// Material index -> entry (the index table shares entries): one build per distinct entry.
	const uint32_t count = be16(mat + 0x08), idxTabOff = be32(mat + 0x10);
	std::vector<int> firstIdx;
	std::set<uint32_t> entrySeen;
	for (uint32_t mi = 0; mi < count; mi++) {
		if (size_t(mat - disc) + idxTabOff + (mi + 1) * 2 > size) break;
		if (entrySeen.insert(be16(mat + idxTabOff + mi * 2)).second) firstIdx.push_back(int(mi));
	}

	std::map<uint64_t, std::vector<uint8_t>> ents;  // TEV key -> entry (sorted, so the pack is deterministic)
	for (uint32_t flags : c.opt.loadFlags)
		for (int mi : firstIdx) {
			const unsigned char* dl = nullptr;
			unsigned dn = 0;
			if (!modelprep_j3d_material_dl(hostMat, mi, flags, &dl, &dn)) continue;
			c.st.materials++;
			gxbake_reset_frame(c.opt.scissorTL, c.opt.scissorBR, c.opt.peControl);
			if (gxbake_apply_dl(dl, dn) != 1) {
				c.st.badLists++;
				continue;
			}
			for (uint32_t fmt : fmts) {
				char text[1024];
				const int r = gxbake_bake(fmt, c.entry.data(), c.opt.keyText ? text : nullptr, sizeof text);
				if (r == 1 && c.opt.keyText) fprintf(c.opt.keyText, "%s\n", text);
				if (r == -1) c.st.skippedTextures++;
				if (r == -2) c.st.skippedFold++;
				if (r != 1) continue;
				uint64_t k;
				memcpy(&k, c.entry.data(), 8);
				auto it = ents.find(k);
				if (it == ents.end()) ents.emplace(k, c.entry);
				else if (!sameBake(it->second, c.entry)) c.st.conflicts++;  // same key, other result: first kept
			}
		}
	if (ents.empty()) return;
	modelpak::Index ix{};
	ix.key = key;
	ix.size = keyBytes;
	ix.off = c.w->tell();
	ix.count = uint32_t(ents.size());
	for (const auto& e : ents) c.w->write(e.second.data(), e.second.size());
	c.index.push_back(ix);
	c.st.entries += ix.count;
}

// A buffer that may be a model, a RARC of files, or Yaz0 of either: SMS nests them, so both container
// kinds recurse (depth bounds a malformed disc; each Yaz0 level decompresses into its own buffer).
void walk(const uint8_t* data, size_t dlen, Ctx& c, int depth) {
	if (dlen < 0x20 || depth > 8) return;
	if (memcmp(data, "Yaz0", 4) == 0) {
		std::vector<uint8_t> dec;
		if (pack::yaz0(data, dlen, dec)) walk(dec.data(), dec.size(), c, depth + 1);
		return;
	}
	pack::Rarc ar;
	if (ar.open(data, dlen)) {
		for (uint32_t i = 0; i < ar.numEnt; i++) {
			pack::Rarc::Entry en;
			if (!ar.entry(i, en) || en.isDir() || en.size < 0x20) continue;
			if (size_t(en.start) + en.size > dlen - ar.dataOff) continue;
			walk(ar.fileData(en), en.size, c, depth + 1);
		}
		return;
	}
	bakeModel(data, dlen, c);
}

}  // namespace

const char* run(const char* iso, const char* outDir, const Options& opt, ModelprepStats* stOut,
                ModelprepProgress progress, void* progressArg) {
	FILE* f = fopen(iso, "rb");
	if (!f) return "cannot open the disc image";
	std::vector<pack::DiscFile> files;
	if (!pack::discFiles(f, files)) {
		fclose(f);
		return "the disc image is not readable";
	}
	pack::Writer w;
	if (!w.open(outDir, modelpak::kFileName, 256u << 10)) {
		fclose(f);
		return "cannot write the pack";
	}
	Ctx c;
	c.opt = opt;
	c.w = &w;
	modelpak::Header hd{};
	memcpy(hd.magic, modelpak::kMagic, 4);
	hd.version = modelpak::kVersion;
	hd.layout = gxbake_layout();
	hd.stageBytes = gxbake_stage_bytes();
	hd.tevBytes = gxbake_tev_bytes();
	hd.entryBytes = modelpak::entryBytes(hd.stageBytes, hd.tevBytes);
	c.entryBytes = hd.entryBytes;
	c.entry.assign(hd.entryBytes, 0);
	w.write(&hd, sizeof hd);  // rewritten at the end with the index's place

	std::vector<uint8_t> raw;
	const uint32_t total = uint32_t(files.size());
	uint32_t done = 0;
	constexpr uint32_t kMaxModelFile = 16u << 20;  // models are a few MB; the .thp movies above this hold none
	for (const pack::DiscFile& df : files) {
		if (df.size <= kMaxModelFile) {
			raw.resize(df.size);
			if (pack::readAt(f, df.off, raw.data(), df.size)) walk(raw.data(), raw.size(), c, 0);
		}
		if (progress) progress(progressArg, ++done, total);
	}
	fclose(f);

	std::sort(c.index.begin(), c.index.end(), [](const modelpak::Index& a, const modelpak::Index& b) {
		return a.key != b.key ? a.key < b.key : a.size < b.size;
	});
	hd.models = uint32_t(c.index.size());
	hd.indexOff = w.tell();
	if (!c.index.empty()) w.write(c.index.data(), c.index.size() * sizeof(modelpak::Index));
	c.st.bytesWritten = w.tell();
	if (!w.seekStart() || !w.write(&hd, sizeof hd) || !w.finish(true)) return "the pack could not be written";
	if (stOut) *stOut = c.st;
	return nullptr;
}

}  // namespace modelprep
