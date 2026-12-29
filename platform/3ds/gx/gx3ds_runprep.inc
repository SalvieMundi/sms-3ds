// The arena's run storage, shared by the renderer (gx3ds_backend.cpp arenaUpload) and the model pack's
// tool (modelprep), so a run cooked offline is stored exactly as the game would store it at run time:
// duplicate vertices merged, triangles reordered for the vertex cache, boxes per chunk of indices for
// off-screen culling. The includer defines SCRATCH(name, type) (a static scratch vector) and includes
// <vector>, <algorithm>, <float.h>, <math.h>, <string.h>, <stdint.h> first. Portable C++.

// A run's triangles may be drawn in any order (so reordered) under this depth mode and blend mode
// (GX BP ZMODE, CMODE0): depth test and update on with an ordering compare (less or greater, with or
// without equal), and no blending, logic op or subtraction. (Exactly equal depths still go to the later
// triangle: coplanar overlaps in one run.) 0: free, else the first reason it is not.
static int runOrderWhy(uint32_t z, uint32_t c) {
	const uint32_t fn = (z >> 1) & 7;  // never, less, equal, lequal, greater, nequal, gequal, always
	if ((c & 3) || (c & (1u << 11))) return 1;
	if (!(z & 1)) return 2;
	if (!(z & 0x10)) return 3;
	if (!(fn == 1 || fn == 3 || fn == 4 || fn == 6)) return 4;
	return 0;
}

// Distinct vertices by content: canon[v] is the first vertex with v's bytes. Returns their count.
static uint32_t distinctVertices(const uint8_t* verts, uint32_t n, uint32_t stride, std::vector<uint32_t>& canon) {
	SCRATCH(table, std::vector<uint32_t>);
	canon.resize(n);
	uint32_t size = 16;
	while (size < n * 2) size <<= 1;
	table.assign(size, ~0u);
	uint32_t distinct = 0;
	for (uint32_t v = 0; v < n; v++) {
		const uint8_t* p = verts + size_t(v) * stride;
		uint32_t h = 2166136261u;
		for (uint32_t b = 0; b < stride; b++) h = (h ^ p[b]) * 16777619u;
		for (uint32_t at = h & (size - 1);; at = (at + 1) & (size - 1)) {
			if (table[at] == ~0u) {
				table[at] = v;
				canon[v] = v;
				distinct++;
				break;
			}
			if (memcmp(verts + size_t(table[at]) * stride, p, stride) == 0) {
				canon[v] = table[at];
				break;
			}
		}
	}
	return distinct;
}

// Tipsify (Sander, Nehab and Barczak 2007): the triangles reordered for a FIFO vertex cache of k
// entries, each keeping its winding. For the [perf] estimate only (runReuse): reordering changes
// the drawing order, which blended triangles show.
static void tipsify(const uint32_t* idx, uint32_t nidx, uint32_t n, uint32_t k, std::vector<uint32_t>& out);
// Tipsify over a run whose vertices are first numbered in its triangles' spatial order (Morton order of
// their centres in the run's box). Tipsify goes from a triangle to its neighbours; where it runs out of
// them it starts again from the lowest-numbered vertex still in use, anywhere in the run as stored,
// so the chunks off-screen culling tests (chunkCull) spread over the run: renumbered, that vertex is
// the next one in space. Azahar, per frame, against tipsify alone: Delfino Plaza 94.8K indices left out
// (70.4K) and 62.7K vertices shaded by a 16-entry cache after culling (74.1K); Bianco Hills 27.0K
// (25.0K) and 86.7K (87.6K). Cutting the spatial order into groups tipsified apiece culled as well but
// shaded up to 26% more in Bianco Hills (the cache starting over at each group).
static void spatialTipsify(const uint32_t* idx, uint32_t nidx, const uint8_t* pos, uint32_t stride,
                         std::vector<uint32_t>& out) {
	SCRATCH(key, std::vector<std::pair<uint32_t, uint32_t>>);
	SCRATCH(gidx, std::vector<uint32_t>);
	SCRATCH(back, std::vector<uint32_t>);
	SCRATCH(sub, std::vector<uint32_t>);
	const uint32_t nt = nidx / 3;
	float lo[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, hi[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
	auto P = [&](uint32_t v, int k) {
		float q;
		memcpy(&q, pos + size_t(v) * stride + 4 * k, 4);
		return q;
	};
	for (uint32_t i = 0; i < nt * 3; i++)
		for (int k = 0; k < 3; k++) {
			const float q = P(idx[i], k);
			if (q < lo[k]) lo[k] = q;
			if (q > hi[k]) hi[k] = q;
		}
	for (int k = 0; k < 3; k++)
		if (!(lo[k] >= -FLT_MAX && hi[k] <= FLT_MAX)) {  // not finite: the order as it is
			out.assign(idx, idx + nt * 3);
			return;
		}
	auto spread = [](uint32_t x) {  // 10 bits to every third of 30
		x &= 1023;
		x = (x | (x << 16)) & 0x030000FF;
		x = (x | (x << 8)) & 0x0300F00F;
		x = (x | (x << 4)) & 0x030C30C3;
		x = (x | (x << 2)) & 0x09249249;
		return x;
	};
	key.resize(nt);
	for (uint32_t t = 0; t < nt; t++) {
		uint32_t m = 0;
		for (int k = 0; k < 3; k++) {
			const float c = (P(idx[3 * t], k) + P(idx[3 * t + 1], k) + P(idx[3 * t + 2], k)) / 3.f;
			const float span = hi[k] - lo[k];
			const uint32_t q = span > 0 ? uint32_t(std::min(1023.f, (c - lo[k]) / span * 1023.f)) : 0;
			m |= spread(q) << k;
		}
		key[t] = {m, t};
	}
	std::stable_sort(key.begin(), key.end());
	out.clear();
	{
		gidx.clear();
		back.clear();
		SCRATCH(num, std::vector<uint32_t>);
		uint32_t nv = 0;
		for (uint32_t i = 0; i < nt * 3; i++) nv = std::max(nv, idx[i] + 1);
		num.assign(nv, ~0u);
		for (uint32_t i = 0; i < nt; i++)
			for (int j = 0; j < 3; j++) {
				const uint32_t v = idx[3 * key[i].second + j];
				if (num[v] == ~0u) {
					num[v] = uint32_t(back.size());
					back.push_back(v);
				}
				gidx.push_back(num[v]);
			}
		tipsify(gidx.data(), uint32_t(gidx.size()), uint32_t(back.size()), 16, sub);
		if (sub.size() != gidx.size()) sub = gidx;
		for (uint32_t l : sub) out.push_back(back[l]);
	}
}
static void tipsify(const uint32_t* idx, uint32_t nidx, uint32_t n, uint32_t k, std::vector<uint32_t>& out) {
	SCRATCH(start, std::vector<uint32_t>);
	SCRATCH(adj, std::vector<uint32_t>);
	SCRATCH(live, std::vector<uint32_t>);
	SCRATCH(ctime, std::vector<uint32_t>);
	SCRATCH(dead, std::vector<uint32_t>);
	SCRATCH(done, std::vector<uint8_t>);
	const uint32_t nt = nidx / 3;
	start.assign(n + 1, 0);
	for (uint32_t i = 0; i < nt * 3; i++) start[idx[i] + 1]++;
	for (uint32_t v = 0; v < n; v++) start[v + 1] += start[v];
	live.assign(n, 0);
	for (uint32_t v = 0; v < n; v++) live[v] = start[v + 1] - start[v];
	adj.resize(nt * 3);
	{
		SCRATCH(fill, std::vector<uint32_t>);
		fill.assign(start.begin(), start.end() - 1);
		for (uint32_t t = 0; t < nt; t++)
			for (int j = 0; j < 3; j++) adj[fill[idx[t * 3 + j]]++] = t;
	}
	ctime.assign(n, 0);
	done.assign(nt, 0);
	dead.clear();
	out.clear();
	uint32_t s = k + 1, cursor = 0;
	SCRATCH(cand, std::vector<uint32_t>);
	int64_t f = 0;
	while (f >= 0 && live[uint32_t(f)] == 0) f = ++cursor < n ? int64_t(cursor) : -1;
	while (f >= 0) {
		cand.clear();
		for (uint32_t a = start[uint32_t(f)]; a < start[uint32_t(f) + 1]; a++) {
			const uint32_t t = adj[a];
			if (done[t]) continue;
			done[t] = 1;
			for (int j = 0; j < 3; j++) {
				const uint32_t v = idx[t * 3 + j];
				out.push_back(v);
				dead.push_back(v);
				cand.push_back(v);
				live[v]--;
				if (s - ctime[v] > k) ctime[v] = s++;
			}
		}
		int64_t best = -1, bp = -1;
		for (uint32_t v : cand) {
			if (!live[v]) continue;
			int64_t pr = 0;
			if (int64_t(s - ctime[v]) + 2 * int64_t(live[v]) <= int64_t(k)) pr = s - ctime[v];
			if (pr > bp) bp = pr, best = v;
		}
		if (best < 0) {
			while (!dead.empty() && best < 0) {
				const uint32_t d = dead.back();
				dead.pop_back();
				if (live[d]) best = d;
			}
			while (best < 0 && cursor < n) {
				if (live[cursor]) best = cursor;
				else cursor++;
			}
		}
		f = best;
	}
}

// A run as the arena stores it: with merge, its distinct vertices into dst (nstored of them) and its
// indices pointed at them, then, with reorder and at least two triangles, the triangles reordered
// (spatial: numbered in spatial order first); without merge, the vertices and indices as they are.
// out: the indices relative to dst's first vertex (nidx). Returns bit 0 when reordered.
static uint32_t runPrepStore(const uint8_t* verts, uint32_t n, uint32_t stride, const uint32_t* idx, uint32_t nidx,
                             bool merge, bool reorder, bool spatial, uint8_t* dst, uint32_t& nstored,
                             std::vector<uint32_t>& out) {
	uint32_t flags = 0;
	if (!merge) {
		memcpy(dst, verts, size_t(n) * stride);
		nstored = n;
		out.assign(idx, idx + nidx);
		return 0;
	}
	SCRATCH(canon, std::vector<uint32_t>);
	SCRATCH(slot, std::vector<uint32_t>);
	SCRATCH(order, std::vector<uint32_t>);
	distinctVertices(verts, n, stride, canon);
	slot.resize(n);
	nstored = 0;
	for (uint32_t v = 0; v < n; v++)
		if (canon[v] == v) {
			memcpy(dst + size_t(nstored) * stride, verts + size_t(v) * stride, stride);
			slot[v] = nstored++;
		}
	out.resize(nidx);
	for (uint32_t i = 0; i < nidx; i++) out[i] = slot[canon[idx[i]]];
	const uint32_t ntri = nidx - nidx % 3;
	if (reorder && ntri >= 6) {
		if (spatial) spatialTipsify(out.data(), ntri, dst, stride, order);
		else tipsify(out.data(), ntri, nstored, 16, order);
		if (order.size() == ntri) {
			memcpy(out.data(), order.data(), size_t(ntri) * 4);
			flags |= 1;
		}
	}
	return flags;
}

// The stored indices (nstore, relative to base, the page's first vertex; at: where they start in their
// block) folded into the block's boxes per chunk of `chunk` indices (chunkBox: 6 floats each, already
// started) and into rb, the run's own box. The position is three floats at a vertex's start; a chunk
// with a position that is not finite is never left out.
static void runPrepBoxes(const uint16_t* ix, uint32_t nstore, uint32_t at, uint32_t chunk, const uint8_t* base,
                         uint32_t stride, float* chunkBox, float rb[6]) {
	for (uint32_t i = 0; i < nstore; i++) {
		float* b = chunkBox + 6 * ((at + i) / chunk);
		float q[3];
		memcpy(q, base + size_t(ix[i]) * stride, 12);
		for (int k = 0; k < 3; k++) {
			if (!(q[k] >= -FLT_MAX && q[k] <= FLT_MAX)) {
				b[k] = rb[k] = -INFINITY;
				b[3 + k] = rb[3 + k] = INFINITY;
				continue;
			}
			if (q[k] < b[k]) b[k] = q[k];
			if (q[k] > b[3 + k]) b[3 + k] = q[k];
			if (q[k] < rb[k]) rb[k] = q[k];
			if (q[k] > rb[3 + k]) rb[3 + k] = q[k];
		}
	}
}
