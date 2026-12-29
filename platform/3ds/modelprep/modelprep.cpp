// models.pak, made from the disc (modelprep.h, modelpak.h; memory model-pack-design). For every J3D
// model file: the model as the game's loader receives it (host order, port_endian_j3d) is hashed for
// its key; each of its materials is built by J3D's own factory with each set of load flags the game
// uses, its display list applied to the shared TEV core's register file, and baked for each vertex
// format the model's shapes draw with (the TEV cache key holds the draw's format). Entries stream to
// the pack model by model; only the index stays in memory.
#include "modelprep.h"

#include <float.h>
#include <math.h>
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

// The arena's run storage, the renderer's own (a scratch vector is a plain static here).
#define SCRATCH(name, ...) static __VA_ARGS__ name
#include "../gx/gx3ds_runprep.inc"

// The J3D side (the PC tool links the decomp's material factory; tools/modelprep/host) and the shared
// TEV core's bridge (gx3ds_tevxlat.cpp).
extern "C" int port_endian_j3d(void* data, uint32_t size);
extern "C" void modelprep_j3d_textures(const void* tex1);
extern "C" int modelprep_j3d_material_dl(const void* mat3, int idx, unsigned flags, const unsigned char** dl,
                                         unsigned* n);
extern "C" int modelprep_j3d_material_texmtx(const void* mat3, int idx, unsigned flags, unsigned char out[8]);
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
extern "C" void gxbake_pe(uint32_t* zmode, uint32_t* cmode0);
extern "C" uint32_t gxbake_mtx_offset(uint32_t fmt);

namespace modelprep {
namespace {
using pack::be16;
using pack::be32;

// Indices per culling box: the renderer's kChunk (gx3ds_backend.cpp). The header carries it; a game
// with another refuses the pack.
constexpr uint32_t kChunk = 96;
constexpr uint32_t kPageVerts = 65535;  // 16-bit indices

struct Ctx {
	Options opt;
	pack::Writer* w = nullptr;
	std::vector<modelpak::Index> index;
	std::set<std::pair<uint64_t, uint32_t>> seen;  // (key, size) already packed
	uint32_t entryBytes = 0;
	std::vector<uint8_t> entry;                      // one bake, reused
	ModelprepStats st;
	const char* file = nullptr;                      // the disc file being walked (sizes report)
	std::map<uint64_t, uint32_t> recBytes;           // model key -> its record's size (sizes report)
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

// Each shape's material, from INF1 (J3DModelData::makeHierarchy): a material node adds to its joint's
// meshes, a shape node goes to the joint's latest one. 0xFFFF where none.
void shapeMaterials(const uint8_t* inf, size_t avail, uint32_t nshapes, std::vector<uint16_t>& out) {
	out.assign(nshapes, 0xFFFF);
	if (!inf || avail < 0x18) return;
	const uint32_t hoff = be32(inf + 0x14);
	std::vector<int> joints;     // the joint of each open level
	std::map<int, int> latest;   // joint -> its latest material
	int cur = -1;                // the level's joint (makeHierarchy's root_node)
	int last = -1;               // the last joint node read (what a child level opens under)
	for (size_t at = hoff; at + 4 <= avail; at += 4) {
		const uint16_t type = be16(inf + at), value = be16(inf + at + 2);
		if (type == 0x00) break;
		if (type == 0x01) {
			joints.push_back(cur);
			cur = last;
		} else if (type == 0x02) {
			if (joints.empty()) break;
			cur = joints.back();
			joints.pop_back();
		} else if (type == 0x10) {
			last = value;
		} else if (type == 0x11) {
			if (cur >= 0) latest[cur] = value;
		} else if (type == 0x12) {
			auto it = latest.find(cur);
			if (cur >= 0 && it != latest.end() && value < nshapes) out[value] = uint16_t(it->second);
		}
	}
}

// A model's shapes decoded and stored as the arena stores them, laid out as a record (modelpak.h) after
// `combiners`. reorderOf(material) says whether a material allows reordering.
struct DecodedShapes {
	std::vector<std::vector<std::pair<bool, vertprep::List>>> shapes;  // per shape, per packet
	std::vector<uint32_t> vcdLo;                                        // per shape: its vertex descriptor's low word
};
void collectPacket(void* arg, uint32_t shape, uint32_t packet, const vertprep::List* list) {
	auto& d = *static_cast<DecodedShapes*>(arg);
	if (d.shapes.size() <= shape) d.shapes.resize(shape + 1);
	auto& v = d.shapes[shape];
	if (v.size() <= packet) v.resize(packet + 1);
	v[packet].first = list != nullptr;
	if (list) v[packet].second = *list;
}

template <class T> void put(std::vector<uint8_t>& b, size_t at, const T& x) { memcpy(b.data() + at, &x, sizeof x); }
size_t align(size_t x, size_t a) { return (x + a - 1) & ~(a - 1); }

void buildRecord(const DecodedShapes& d, const std::vector<uint16_t>& mats, const std::vector<uint8_t>& reorderOf,
                 const std::vector<uint32_t>& mtxRegs, const std::vector<std::vector<uint8_t>>& combiners,
                 std::vector<uint8_t>& rec, ModelprepStats& st) {
	using namespace modelpak;
	std::vector<Shape> shapes;
	std::vector<Group> groups;
	std::vector<Run> runs;
	std::vector<Page> pages;
	std::vector<std::vector<uint8_t>> pageVerts;
	std::vector<std::vector<uint16_t>> pageIdx;
	std::vector<int> curPage(256, -1);  // by stride
	std::vector<uint8_t> stored;
	std::vector<uint32_t> merged;
	for (size_t si = 0; si < d.shapes.size(); si++) {
		Shape sh{};
		sh.firstGroup = uint32_t(groups.size());
		sh.ngroups = uint16_t(d.shapes[si].size());
		sh.material = si < mats.size() ? mats[si] : 0xFFFF;
		sh.ok = 1;
		sh.reorder = sh.material < reorderOf.size() ? reorderOf[sh.material] : 0;
		if (2 * si + 1 < mtxRegs.size()) sh.matA = mtxRegs[2 * si], sh.matB = mtxRegs[2 * si + 1];
		if (si < d.vcdLo.size()) {
			sh.texDefault = uint8_t(~(d.vcdLo[si] >> 1) & 0xFF);
			sh.pnDefault = uint8_t(~d.vcdLo[si] & 1);
		}
		for (const auto& pk : d.shapes[si]) {
			Group g{};
			g.firstRun = uint32_t(runs.size());
			if (!pk.first) {
				sh.ok = 0;
				groups.push_back(g);
				continue;
			}
			g.listKey = pk.second.key;
			for (const vertprep::Run& r : pk.second.runs) {
				if (r.nverts == 0 || r.stride == 0 || r.stride >= 256 || r.idx.empty()) continue;  // (arenaUpload's refusals)
				if (r.nverts > kPageVerts) {
					sh.ok = 0;
					continue;
				}
				stored.resize(size_t(r.nverts) * r.stride);
				uint32_t nstored = 0;
				const uint32_t fl = runPrepStore(r.verts.data(), r.nverts, r.stride, r.idx.data(), uint32_t(r.idx.size()),
				                                 true, sh.reorder != 0, true, stored.data(), nstored, merged);
				int& pi = curPage[r.stride];
				if (pi < 0 || pages[size_t(pi)].nverts + nstored > kPageVerts) {
					Page pg{};
					pg.stride = r.stride;
					pages.push_back(pg);
					pageVerts.emplace_back();
					pageIdx.emplace_back();
					pi = int(pages.size() - 1);
				}
				Page& pg = pages[size_t(pi)];
				Run x{};
				x.cls = r.cls;
				x.flags = uint8_t((fl & 1) | (r.hasBox ? 2 : 0));
				x.page = uint32_t(pi);
				x.fmt = r.fmt;
				x.stride = r.stride;
				x.nverts = r.nverts;
				x.nstored = nstored;
				x.nidx = uint32_t(r.idx.size());
				x.nstore = (x.nidx + 5) / 6 * 6;
				x.base = pg.nverts;
				x.at = uint32_t(pageIdx[size_t(pi)].size());
				memcpy(x.box, r.box, sizeof x.box);
				const uint32_t mo = gxbake_mtx_offset(r.fmt);
				memset(x.tex, 0xFF, 8);
				if (mo != ~0u) {  // arenaRunMtx, over the decoded vertices
					uint8_t pn = 0, tex[8];
					memcpy(tex, r.verts.data() + mo + 1, 8);
					for (uint32_t i = 0; i < r.nverts; i++) {
						const uint8_t* m = r.verts.data() + size_t(i) * r.stride + mo;
						if (m[0] > pn) pn = m[0];
						for (int k = 0; k < 8; k++)
							if (m[1 + k] != tex[k]) tex[k] = 0xFF;
					}
					x.pn = pn;
					memcpy(x.tex, tex, 8);
				}
				auto& pv = pageVerts[size_t(pi)];
				pv.insert(pv.end(), stored.begin(), stored.begin() + size_t(nstored) * r.stride);
				auto& ix = pageIdx[size_t(pi)];
				for (uint32_t i = 0; i < x.nidx; i++) ix.push_back(uint16_t(merged[i] + x.base));
				for (uint32_t i = x.nidx; i < x.nstore; i++) ix.push_back(ix.back());
				pg.nverts += nstored;
				pg.nidx = uint32_t(ix.size());
				runs.push_back(x);
				g.nruns++;
				g.verts += r.nverts;
				st.runs++;
				st.storedVerts += nstored;
			}
			groups.push_back(g);
		}
		shapes.push_back(sh);
		if (!sh.ok) st.shapesSkipped++;
	}
	// Boxes per page, then the runs' own boxes (rb), over the stored indices.
	std::vector<float> boxes;
	for (size_t pi = 0; pi < pages.size(); pi++) {
		Page& pg = pages[pi];
		pg.nchunks = pg.nidx / kChunk + 1;
		pg.boxesOff = uint32_t(boxes.size());  // in floats, fixed below
		for (uint32_t k = 0; k < pg.nchunks; k++) {
			const float b[6] = {FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX};
			boxes.insert(boxes.end(), b, b + 6);
		}
	}
	for (Run& x : runs) {
		const Page& pg = pages[x.page];
		float rb[6] = {FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX};
		runPrepBoxes(pageIdx[x.page].data() + x.at, x.nstore, x.at, kChunk, pageVerts[x.page].data(), pg.stride,
		             boxes.data() + pg.boxesOff, rb);
		memcpy(x.rb, rb, sizeof rb);
	}

	// Layout: Record, shapes, groups, runs, pages, boxes, combiners | 16-aligned: per page vertices, indices.
	Record hd{};
	hd.nshapes = uint16_t(shapes.size());
	hd.ngroups = uint32_t(groups.size());
	hd.nruns = uint32_t(runs.size());
	hd.npages = uint32_t(pages.size());
	hd.ncombiners = uint32_t(combiners.size());
	size_t at = sizeof(Record);
	hd.shapesOff = uint32_t(at), at += shapes.size() * sizeof(Shape);
	at = align(at, 8);
	hd.groupsOff = uint32_t(at), at += groups.size() * sizeof(Group);
	hd.runsOff = uint32_t(at), at += runs.size() * sizeof(Run);
	hd.pagesOff = uint32_t(at), at += pages.size() * sizeof(Page);
	hd.boxesOff = uint32_t(at), at += boxes.size() * sizeof(float);
	at = align(at, 8);
	hd.combinersOff = uint32_t(at);
	for (const auto& e : combiners) at += e.size();
	at = align(at, 16);
	hd.gpuOff = uint32_t(at);
	for (size_t pi = 0; pi < pages.size(); pi++) {
		pages[pi].vtxOff = uint32_t(at);
		at = align(at + pageVerts[pi].size(), 16);
		pages[pi].idxOff = uint32_t(at);
		at = align(at + pageIdx[pi].size() * 2, 16);
		pages[pi].boxesOff = hd.boxesOff + pages[pi].boxesOff * uint32_t(sizeof(float));
	}
	hd.gpuBytes = uint32_t(at - hd.gpuOff);
	hd.bytes = uint32_t(at);
	rec.assign(at, 0);
	put(rec, 0, hd);
	if (!shapes.empty()) memcpy(rec.data() + hd.shapesOff, shapes.data(), shapes.size() * sizeof(Shape));
	if (!groups.empty()) memcpy(rec.data() + hd.groupsOff, groups.data(), groups.size() * sizeof(Group));
	if (!runs.empty()) memcpy(rec.data() + hd.runsOff, runs.data(), runs.size() * sizeof(Run));
	if (!pages.empty()) memcpy(rec.data() + hd.pagesOff, pages.data(), pages.size() * sizeof(Page));
	if (!boxes.empty()) memcpy(rec.data() + hd.boxesOff, boxes.data(), boxes.size() * sizeof(float));
	size_t ca = hd.combinersOff;
	for (const auto& e : combiners) memcpy(rec.data() + ca, e.data(), e.size()), ca += e.size();
	for (size_t pi = 0; pi < pages.size(); pi++) {
		if (!pageVerts[pi].empty()) memcpy(rec.data() + pages[pi].vtxOff, pageVerts[pi].data(), pageVerts[pi].size());
		if (!pageIdx[pi].empty()) memcpy(rec.data() + pages[pi].idxOff, pageIdx[pi].data(), pageIdx[pi].size() * 2);
	}
	st.shapes += shapes.size();
	st.pages += pages.size();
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
	if (!key) return;
	if (!c.seen.insert({key, keyBytes}).second) {  // (packed already: the sizes report still lists it here)
		auto it = c.recBytes.find(key);
		if (c.opt.sizes && c.file && it != c.recBytes.end())
			fprintf(c.opt.sizes, "%s\t%08x%08x\t%u\n", c.file, uint32_t(key >> 32), uint32_t(key), it->second);
		return;
	}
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
	std::vector<uint8_t> reorderOf(count, 0);       // per material: its depth and blend modes allow reordering
	std::vector<uint8_t> peDone(count, 0);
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
			if (!peDone[size_t(mi)]) {  // (the first load flags': depth and blend do not depend on them)
				uint32_t z, cm;
				gxbake_pe(&z, &cm);
				const uint16_t entry = be16(mat + idxTabOff + size_t(mi) * 2);
				for (uint32_t mj = 0; mj < count; mj++)  // every material sharing the entry
					if (be16(mat + idxTabOff + mj * 2) == entry) {
						reorderOf[mj] = runOrderWhy(z, cm) == 0;
						peDone[mj] = 1;
					}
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
	// Each shape's matrix-index registers as J3DShape::draw sends them: position matrix 0, and each
	// texture coordinate's texgen matrix from the shape's material (J3DMaterial::setCurrentMtx, every
	// frame). The lists are decoded with them, as the game's decode takes its defaults from them.
	const uint8_t* shp = section(disc, size, "SHP1");
	const uint32_t nshapes = shp ? be16(shp + 0x08) : 0;
	const uint8_t* inf = section(disc, size, "INF1");
	std::vector<uint16_t> mats;
	shapeMaterials(inf, inf ? size - size_t(inf - disc) : 0, nshapes, mats);
	std::vector<uint32_t> mtxRegs(size_t(nshapes) * 2);
	for (uint32_t si = 0; si < nshapes; si++) {
		unsigned char t[8] = {60, 60, 60, 60, 60, 60, 60, 60};  // GX_IDENTITY
		const uint16_t mi = si < mats.size() ? mats[si] : 0xFFFF;
		if (mi < count) modelprep_j3d_material_texmtx(hostMat, mi, c.opt.loadFlags.empty() ? 0 : c.opt.loadFlags[0], t);
		mtxRegs[2 * si] = uint32_t(t[0]) << 6 | uint32_t(t[1]) << 12 | uint32_t(t[2]) << 18 | uint32_t(t[3]) << 24;
		mtxRegs[2 * si + 1] = uint32_t(t[4]) | uint32_t(t[5]) << 6 | uint32_t(t[6]) << 12 | uint32_t(t[7]) << 18;
	}
	DecodedShapes d;
	vertprep::decodeShapes(disc, size, collectPacket, &d, mtxRegs.data());
	for (uint32_t si = 0; si < nshapes; si++) d.vcdLo.push_back(vertprep::shapeVcdLo(disc, size, si));
	std::vector<std::vector<uint8_t>> combiners;
	for (auto& e : ents) combiners.push_back(std::move(e.second));
	std::vector<uint8_t> rec;
	buildRecord(d, mats, reorderOf, mtxRegs, combiners, rec, c.st);

	static const uint8_t zero[16] = {};
	const uint32_t pad = uint32_t(align(c.w->tell(), 16) - c.w->tell());
	if (pad) c.w->write(zero, pad);
	modelpak::Index ix{};
	ix.key = key;
	ix.size = keyBytes;
	ix.off = c.w->tell();
	ix.bytes = uint32_t(rec.size());
	c.w->write(rec.data(), rec.size());
	c.index.push_back(ix);
	c.recBytes[key] = ix.bytes;
	c.st.entries += uint32_t(combiners.size());
	if (c.opt.sizes && c.file) fprintf(c.opt.sizes, "%s\t%08x%08x\t%u\n", c.file, uint32_t(key >> 32), uint32_t(key), ix.bytes);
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
	hd.chunk = kChunk;
	hd.flags = modelpak::kMerged | modelpak::kReordered | modelpak::kSpatial;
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
			c.file = df.path.c_str();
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
