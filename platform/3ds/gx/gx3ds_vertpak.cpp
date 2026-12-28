// Vertex pack (verts.pak) on the 3DS: the offline-decoded display-list runs (platform/3ds/vertprep),
// read a disc file's worth at a time while the game loads it, so the game can skip decoding a list it
// is about to record. Two switches, both from autorun.txt (off by default):
//   vertpak       = on  -> serve runs from the pack (skip the decode), GXPC_VertPakServe
//   vertpak_check = on  -> decode as usual AND compare against the pack, to prove they are equal
// The pack is grouped by disc file (fileNameHash); GX3DS_VertPrefetch(path), called as the game opens
// an archive, reads that file's group in one coalesced pass into a RAM cache keyed by list key. A list
// not in the cache (never prefetched, or evicted) just decodes as before: the pack only ever removes
// work, never changes what is drawn.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <vector>

#include "gx_internal.h"            // GXPC_PakRun, GXPC_VertPakCheck
#include "../pack/disc.h"           // pack::fileNameHash (matches vertprep's grouping)
#include "../vertprep/vertprep.h"   // the pack's format (magic, version, Index, Group, blob layout)

namespace {

const char* kVertPak = "sdmc:/sms/verts.pak";

// The prefetched blobs are capped: a list whose blob was evicted (or never prefetched) decodes as
// before, so this only bounds memory, never correctness. A stage's group is a few MB; the cap leaves
// room for several loaded archives at once.
const size_t kCacheBudget = 20u << 20;
const uint32_t kGap = 16u << 10;    // blobs this close read through in one go (cheaper than a seek)
const uint32_t kRange = 1u << 20;   // the most read into one buffer at once

struct VertPak {
	FILE* f = nullptr;
	std::vector<vertprep::Index> index;      // sorted by key (the pack writes it so)
	std::vector<vertprep::Group> groups;     // one per disc file, by fileNameHash
	std::vector<uint64_t> groupKeys;         // the keys each group lists (Group::first/count index this)
	bool tried = false, ok = false;
	uint32_t checks = 0, hits = 0, misses = 0, mismatches = 0, fromCache = 0, fromRead = 0;
	uint32_t served = 0, fellBack = 0;  // vertpak=on: lists drawn from the pack vs decoded as before
};
VertPak s_vp;

struct Cache {
	std::map<uint64_t, std::vector<uint8_t>> blob;  // key -> its pack blob bytes
	std::vector<uint64_t> order;                    // insertion order, for FIFO eviction
	size_t bytes = 0, peak = 0;
	uint32_t prefetched = 0, reads = 0, readKB = 0, evicted = 0;
};
Cache s_cache;

uint32_t rd32(const uint8_t* p) {
	uint32_t v;
	memcpy(&v, p, 4);  // the pack stores little-endian words, as this little-endian machine reads them
	return v;
}

const vertprep::Index* findIndex(uint64_t key) {
	const vertprep::Index* begin = s_vp.index.data();
	const vertprep::Index* end = begin + s_vp.index.size();
	const vertprep::Index* it =
	    std::lower_bound(begin, end, key, [](const vertprep::Index& e, uint64_t k) { return e.key < k; });
	return (it != end && it->key == key) ? it : nullptr;
}

void loadOnce() {
	if (s_vp.tried) return;
	s_vp.tried = true;
	FILE* f = fopen(kVertPak, "rb");
	if (!f) {
		fprintf(stderr, "[vertpak] %s not found: off\n", kVertPak);
		return;
	}
	char magic[4];
	uint32_t version = 0, count = 0, indexOff = 0, groupsOff = 0;
	if (fread(magic, 1, 4, f) != 4 || fread(&version, 4, 1, f) != 1 || fread(&count, 4, 1, f) != 1 ||
	    fread(&indexOff, 4, 1, f) != 1 || fread(&groupsOff, 4, 1, f) != 1 ||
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
	uint32_t ng = 0;  // groups: count, Group[ng], then the keys they index into
	if (fseek(f, long(groupsOff), SEEK_SET) == 0 && fread(&ng, 4, 1, f) == 1 && ng) {
		s_vp.groups.resize(ng);
		if (fread(s_vp.groups.data(), sizeof(vertprep::Group), ng, f) == ng) {
			uint32_t nk = 0;
			for (const vertprep::Group& g : s_vp.groups) nk = std::max(nk, g.first + g.count);
			s_vp.groupKeys.resize(nk);
			if (nk && fread(s_vp.groupKeys.data(), sizeof(uint64_t), nk, f) != nk)
				s_vp.groups.clear(), s_vp.groupKeys.clear();
		} else {
			s_vp.groups.clear();
		}
	}
	s_vp.f = f;
	s_vp.ok = true;
	fprintf(stderr, "[vertpak] %s: %u lists, %zu disc-file groups\n", kVertPak, count, s_vp.groups.size());
}

void evictTo(size_t keep) {
	size_t i = 0;
	while (s_cache.bytes > keep && i < s_cache.order.size()) {
		auto it = s_cache.blob.find(s_cache.order[i++]);
		if (it != s_cache.blob.end()) {
			s_cache.bytes -= it->second.size();
			s_cache.blob.erase(it);
			s_cache.evicted++;
		}
	}
	s_cache.order.erase(s_cache.order.begin(), s_cache.order.begin() + i);
}

}  // namespace

// The two switches, set from autorun.txt (main.cpp). gx_fifo reads VertPakOn to serve from the pack and
// VertPakCheckOn to compare; both gate the per-list key work, so they cost nothing when off.
extern "C" int GXPC_VertPakOn = 0;
extern "C" int GXPC_VertPakCheckOn = 0;
extern "C" void GXPC_SetVertPak(int on) { GXPC_VertPakOn = on; }
extern "C" void GXPC_SetVertPakCheck(int on) { GXPC_VertPakCheckOn = on; }

// Called as the game opens a disc archive: read that file's group of list blobs in one coalesced pass
// into the cache, so they are resident before the lists record. Nothing if neither switch is on.
extern "C" void GX3DS_VertPrefetch(const char* path) {
	if (!GXPC_VertPakOn && !GXPC_VertPakCheckOn) return;
	loadOnce();
	if (!s_vp.ok || s_vp.groups.empty()) return;
	const uint64_t name = pack::fileNameHash(path);
	const vertprep::Group* g = nullptr;
	for (const vertprep::Group& x : s_vp.groups)
		if (x.name == name) { g = &x; break; }
	if (!g) return;

	std::vector<const vertprep::Index*> want;  // the group's blobs not already cached, by file offset
	want.reserve(g->count);
	for (uint32_t i = 0; i < g->count; i++) {
		const uint64_t key = s_vp.groupKeys[g->first + i];
		if (s_cache.blob.count(key)) continue;
		if (const vertprep::Index* ix = findIndex(key)) want.push_back(ix);
	}
	if (want.empty()) return;
	std::sort(want.begin(), want.end(),
	          [](const vertprep::Index* a, const vertprep::Index* b) { return a->blobOff < b->blobOff; });

	std::vector<uint8_t> buf;
	size_t j = 0;
	while (j < want.size()) {
		const uint32_t from = want[j]->blobOff;
		uint32_t to = from + want[j]->blobLen;
		size_t k = j + 1;
		while (k < want.size() && want[k]->blobOff <= to + kGap &&
		       want[k]->blobOff + want[k]->blobLen - from <= kRange) {
			to = std::max(to, want[k]->blobOff + want[k]->blobLen);
			k++;
		}
		buf.resize(to - from);
		if (fseek(s_vp.f, long(from), SEEK_SET) == 0 && fread(buf.data(), 1, to - from, s_vp.f) == to - from) {
			s_cache.reads++;
			s_cache.readKB += (to - from) >> 10;
			for (size_t m = j; m < k; m++) {
				const vertprep::Index* ix = want[m];
				std::vector<uint8_t>& dst = s_cache.blob[ix->key];
				dst.assign(buf.begin() + (ix->blobOff - from), buf.begin() + (ix->blobOff - from) + ix->blobLen);
				s_cache.bytes += dst.size();
				s_cache.order.push_back(ix->key);
				s_cache.prefetched++;
			}
		}
		j = k;
	}
	if (s_cache.bytes > kCacheBudget) evictTo(kCacheBudget);
	s_cache.peak = std::max(s_cache.peak, s_cache.bytes);
}

// The cached blob for `key`, or null if it was not prefetched (then the caller decodes as before).
extern "C" const uint8_t* GXPC_VertPakServe(uint64_t key, uint32_t* len) {
	if (!GXPC_VertPakOn) return nullptr;
	auto it = s_cache.blob.find(key);
	if (it == s_cache.blob.end()) return nullptr;
	*len = uint32_t(it->second.size());
	return it->second.data();
}

// Free a blob once it has been served (its runs copied into the display-list cache). The texture read-ahead
// instead keeps a taken texture -- the same one is often uploaded again -- and frees it only under memory
// pressure; a display list is different: it records once per stage visit, and a re-record whose arrays
// changed gets a new key, so a served blob is dead. Erasing it here holds the cache to the not-yet-recorded
// working set (rather than a whole stage's geometry duplicated beside the decoded copy in the DL cache).
// The stale key left in the FIFO order list is harmless (eviction skips keys no longer present).
extern "C" void GXPC_VertPakConsume(uint64_t key) {
	auto it = s_cache.blob.find(key);
	if (it == s_cache.blob.end()) return;
	s_cache.bytes -= it->second.size();
	s_cache.blob.erase(it);
}

// Drop every prefetched blob (called at each stage change, and by the out-of-heap handler freeing room).
// A blob is only needed from its archive's load until its lists record; the next stage prefetches its own
// group, so without this the blobs accumulate across stages (a 9-stage tour reached 17 MB and ran the game
// arena out of memory at Pianta) and survive memory pressure (the OOM recovery empties the other caches but
// not this one). The running served/fell-back totals and peak are kept.
extern "C" void GXPC_VertPakDropCache(void) {
	if (s_cache.blob.empty()) return;
	const size_t kb = s_cache.bytes >> 10;
	s_cache.blob.clear();
	std::vector<uint64_t>().swap(s_cache.order);
	s_cache.bytes = 0;
	fprintf(stderr, "[vertpak] cache dropped (%zu KB freed)\n", kb);
}

// Lists actually served from the pack (decode skipped) and lists that fell back to a full decode (not
// cached, or the blob could not be used). The GX thread reports each outcome; logged now and then so the
// share of records the pack removed is visible without the byte check running.
extern "C" void GXPC_VertPakServed(int served) {
	if (served)
		s_vp.served++;
	else
		s_vp.fellBack++;
	const uint32_t n = s_vp.served + s_vp.fellBack;
	if (n <= 4 || n % 200 == 0)
		fprintf(stderr, "[vertpak] served=%u fell-back=%u | cache %u lists %zu KB peak %zu KB in %u reads\n",
		        s_vp.served, s_vp.fellBack, s_cache.prefetched, s_cache.bytes >> 10, s_cache.peak >> 10,
		        s_cache.reads);
}

// Parse a pack blob into run descriptors that point into `blob` (no copy), the same layout blobMatches
// reads. Returns the run count, or -1 if the blob is malformed or holds more than `maxRuns` runs (then the
// caller decodes the list as before). Used by the GX thread to build a list's runs when serving it from the
// pack (vertpak=on); the texmtx-index defaults the blob left zero are overlaid by the caller.
extern "C" int GXPC_VertPakParse(const uint8_t* blob, uint32_t len, GXPC_PakRun* out, int maxRuns) {
	const uint8_t* p = blob;
	const uint8_t* const end = p + len;
	if (p + 4 > end) return -1;
	const uint32_t nruns = rd32(p);
	p += 4;
	if (int(nruns) > maxRuns) return -1;
	for (uint32_t i = 0; i < nruns; i++) {
		if (p + 4 + 16 + 24 > end) return -1;
		GXPC_PakRun& r = out[i];
		r.cls = p[0];
		r.hasBox = p[1];
		p += 4;
		r.fmt = rd32(p);
		r.stride = rd32(p + 4);
		r.nverts = rd32(p + 8);
		r.nidx = rd32(p + 12);
		p += 16;
		r.box = reinterpret_cast<const float*>(p);  // read only via memcpy by the caller (may be unaligned)
		p += 24;
		const size_t vbytes = size_t(r.nverts) * r.stride, ibytes = size_t(r.nidx) * 4;
		if (p + vbytes + ibytes > end) return -1;
		r.verts = p;
		p += vbytes;
		r.idx = reinterpret_cast<const uint32_t*>(p);  // 4-aligned: blob base is, run headers and verts are
		p += ibytes;
	}
	return int(nruns);
}

namespace {

// The pack blob `blob` (len bytes) compared, run for run, with the recorded runs. True when every run's
// format, counts, indices, box and disc-derived vertex bytes match (the texmtx-index defaults are
// skipped: runtime register state the game overlays, not disc geometry).
bool blobMatches(const uint8_t* blob, uint32_t len, const GXPC_PakRun* runs, int nruns) {
	const uint8_t* p = blob;
	const uint8_t* const end = p + len;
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
						fprintf(stderr, "[vertpak]   run %d vtx %u byte %u (stride %u): %02x vs %02x\n", i, vtx, o,
						        stride, a[o], b[o]);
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

// Compare the just-decoded runs against the pack's for this list's key (vertpak_check). Validates both
// the offline decode and that the prefetch cache holds the lists that record (fromCache vs fromRead).
extern "C" void GXPC_VertPakCheck(uint64_t key, const GXPC_PakRun* runs, int nruns) {
	if (!GXPC_VertPakCheckOn) return;
	loadOnce();
	if (!s_vp.ok) return;
	s_vp.checks++;

	const vertprep::Index* it = findIndex(key);
	if (!it) {
		s_vp.misses++;
	} else {
		const uint8_t* blob = nullptr;
		uint32_t len = 0;
		static std::vector<uint8_t> scratch;
		auto c = s_cache.blob.find(key);
		if (c != s_cache.blob.end()) {
			blob = c->second.data();
			len = uint32_t(c->second.size());
			s_vp.fromCache++;
		} else if (fseek(s_vp.f, long(it->blobOff), SEEK_SET) == 0 &&
		           (scratch.resize(it->blobLen), fread(scratch.data(), 1, it->blobLen, s_vp.f) == it->blobLen)) {
			blob = scratch.data();
			len = it->blobLen;
			s_vp.fromRead++;  // not prefetched: the grouped read missed this list
		}
		if (blob && blobMatches(blob, len, runs, nruns))
			s_vp.hits++;
		else {
			s_vp.mismatches++;
			if (s_vp.mismatches <= 12)
				fprintf(stderr, "[vertpak] MISMATCH key %016llx (%d runs)\n", (unsigned long long)key, nruns);
		}
	}
	if (s_vp.checks <= 4 || s_vp.checks % 100 == 0)
		fprintf(stderr,
		        "[vertpak] checks=%u hits=%u misses=%u mismatches=%u | cache %u lists %zu KB peak %zu KB in %u "
		        "reads (%u KB), served %u, read-fallback %u, evicted %u\n",
		        s_vp.checks, s_vp.hits, s_vp.misses, s_vp.mismatches, s_cache.prefetched, s_cache.bytes >> 10,
		        s_cache.peak >> 10, s_cache.reads, s_cache.readKB, s_vp.fromCache, s_vp.fromRead, s_cache.evicted);
}
