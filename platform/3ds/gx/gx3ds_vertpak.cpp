// Vertex pack (verts.pak) on the 3DS: for now only the byte-identity check (SMS_GX_VERTPAK_CHECK).
// The game, as it records a display list into its cache, derives the same key the offline tool keyed
// the list by (its bytes-hash folded with its attribute-array range hashes, GXPC_VertPakCheck in
// gx_fifo) and hands this code the runs it just decoded; here they are compared against the pack's
// runs for that key, to prove the offline decode equals the game's before anything relies on it.
// Reads the pack straight from the SD card (dev-only; the production path, loading per archive, comes
// later). See platform/3ds/vertprep for how the pack is made.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "gx_internal.h"            // GXPC_PakRun, GXPC_VertPakCheck
#include "../vertprep/vertprep.h"   // the pack's format (magic, version, Index, blob layout)

namespace {

const char* kVertPak = "sdmc:/sms/verts.pak";

struct VertPak {
	FILE* f = nullptr;
	std::vector<vertprep::Index> index;  // sorted by key (the pack writes it so)
	bool tried = false, ok = false;
	uint32_t checks = 0, hits = 0, misses = 0, mismatches = 0;
};
VertPak s_vp;

uint32_t rd32(const uint8_t* p) {
	uint32_t v;
	memcpy(&v, p, 4);  // the pack stores little-endian words, as this little-endian machine reads them
	return v;
}

void loadOnce() {
	if (s_vp.tried) return;
	s_vp.tried = true;
	FILE* f = fopen(kVertPak, "rb");
	if (!f) {
		fprintf(stderr, "[vertpak] %s not found: check off\n", kVertPak);
		return;
	}
	char magic[4];
	uint32_t version = 0, count = 0, indexOff = 0;
	if (fread(magic, 1, 4, f) != 4 || fread(&version, 4, 1, f) != 1 || fread(&count, 4, 1, f) != 1 ||
	    fread(&indexOff, 4, 1, f) != 1 ||
	    !pack::headerOk(magic, version, vertprep::kMagic, vertprep::kVersion)) {
		fprintf(stderr, "[vertpak] %s: bad header\n", kVertPak);
		fclose(f);
		return;
	}
	s_vp.index.resize(count);
	if (count && (fseek(f, long(indexOff), SEEK_SET) != 0 ||
	              fread(s_vp.index.data(), sizeof(vertprep::Index), count, f) != count)) {
		fprintf(stderr, "[vertpak] %s: index read failed\n", kVertPak);
		fclose(f);
		s_vp.index.clear();
		return;
	}
	s_vp.f = f;
	s_vp.ok = true;
	fprintf(stderr, "[vertpak] %s: %u lists, check on\n", kVertPak, count);
}

// The pack's blob for `ix` read into buf and compared, run for run, with the recorded runs. True when
// every run's format, counts, vertices, indices and box match.
bool blobMatches(const vertprep::Index& ix, const GXPC_PakRun* runs, int nruns, std::vector<uint8_t>& buf) {
	buf.resize(ix.blobLen);
	if (fseek(s_vp.f, long(ix.blobOff), SEEK_SET) != 0 || fread(buf.data(), 1, ix.blobLen, s_vp.f) != ix.blobLen)
		return false;
	const uint8_t* p = buf.data();
	const uint8_t* const end = p + buf.size();
	if (p + 4 > end) return false;
	const uint32_t pakRuns = rd32(p);
	p += 4;
	if (int(pakRuns) != nruns) return false;
	for (int i = 0; i < nruns; i++) {
		if (p + 4 + 16 + 24 > end) return false;
		const uint8_t cls = p[0], hasBox = p[1];
		p += 4;
		const uint32_t fmt = rd32(p), stride = rd32(p + 4), nverts = rd32(p + 8), nidx = rd32(p + 12);
		p += 16;
		const uint8_t* box = p;
		p += 24;
		const size_t vbytes = size_t(nverts) * stride, ibytes = size_t(nidx) * 4;
		if (p + vbytes + ibytes > end) return false;
		const uint8_t* verts = p;
		p += vbytes;
		const uint8_t* idx = p;
		p += ibytes;

		const GXPC_PakRun& r = runs[i];
		if (cls != r.cls || fmt != r.fmt || stride != r.stride || nverts != r.nverts || nidx != r.nidx) {
			if (s_vp.mismatches < 8)
				fprintf(stderr, "[vertpak]   run %d hdr: cls %u/%u fmt %x/%x stride %u/%u nv %u/%u ni %u/%u\n", i,
				        cls, r.cls, fmt, r.fmt, stride, r.stride, nverts, r.nverts, nidx, r.nidx);
			return false;
		}
		if (hasBox != r.hasBox) return false;
		if (hasBox && memcmp(box, r.box, 24) != 0) {
			if (s_vp.mismatches < 8) fprintf(stderr, "[vertpak]   run %d box differs\n", i);
			return false;
		}
		// The texmtx-index defaults (mtx[1..8]) are runtime register state, not disc geometry: the pack
		// stores a zero placeholder there and the game overlays them from its matrix-index registers on a
		// pack hit, so the check skips that range and validates the disc-derived bytes (geometry + pnmtx).
		uint32_t skipLo = 0, skipHi = 0;
		if (fmt & gx::VF_MTX) {
			const gx::VtxFmtLayout& lay = gx::vtxFmtLayout(fmt);
			skipLo = uint32_t(lay.mtx) + 1;
			skipHi = uint32_t(lay.mtx) + 9;
		}
		for (uint32_t vtx = 0; vtx < nverts; vtx++) {
			const uint8_t* a = verts + size_t(vtx) * stride;
			const uint8_t* b = r.verts + size_t(vtx) * stride;
			for (uint32_t o = 0; o < stride; o++) {
				if (skipHi > skipLo && o >= skipLo && o < skipHi) continue;  // runtime texmtx: game overlays
				if (a[o] != b[o]) {
					if (s_vp.mismatches < 8)
						fprintf(stderr, "[vertpak]   run %d vtx %u byte %u/%u (stride %u): %02x vs %02x\n", i, vtx, o,
						        stride, stride, a[o], b[o]);
					return false;
				}
			}
		}
		if (ibytes && memcmp(idx, r.idx, ibytes) != 0) {
			if (s_vp.mismatches < 8) fprintf(stderr, "[vertpak]   run %d idx differ\n", i);
			return false;
		}
	}
	return true;
}

}  // namespace

// Whether the check runs, set from autorun.txt vertpak_check (main.cpp). gx_fifo reads it to skip
// building the key and run list when off.
extern "C" int GXPC_VertPakCheckOn = 0;
extern "C" void GXPC_SetVertPakCheck(int on) { GXPC_VertPakCheckOn = on; }

extern "C" void GXPC_VertPakCheck(uint64_t key, const GXPC_PakRun* runs, int nruns) {
	if (!GXPC_VertPakCheckOn) return;
	loadOnce();
	if (!s_vp.ok) return;
	s_vp.checks++;

	const vertprep::Index* begin = s_vp.index.data();
	const vertprep::Index* endI = begin + s_vp.index.size();
	const vertprep::Index* it =
	    std::lower_bound(begin, endI, key, [](const vertprep::Index& e, uint64_t k) { return e.key < k; });
	if (it == endI || it->key != key) {
		s_vp.misses++;
		if (s_vp.misses <= 8)
			fprintf(stderr, "[vertpak] MISS key %016llx  nearest %016llx  range[%016llx..%016llx]\n",
			        (unsigned long long)key, (unsigned long long)(it == endI ? (endI - 1)->key : it->key),
			        (unsigned long long)begin->key, (unsigned long long)(endI - 1)->key);
	} else {
		static std::vector<uint8_t> buf;
		if (blobMatches(*it, runs, nruns, buf))
			s_vp.hits++;
		else {
			s_vp.mismatches++;
			if (s_vp.mismatches <= 12)
				fprintf(stderr, "[vertpak] MISMATCH key %016llx (%d runs)\n", (unsigned long long)key, nruns);
		}
	}
	if (s_vp.checks <= 4 || s_vp.checks % 100 == 0)
		fprintf(stderr, "[vertpak] checks=%u hits=%u misses=%u mismatches=%u\n", s_vp.checks, s_vp.hits,
		        s_vp.misses, s_vp.mismatches);
}
