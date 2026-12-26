// The arena census (#278): how much of the game's memory (MEM1, where all of its heaps live) holds
// GameCube-format resources, by kind, for the native path's first measurement. Stage archives are
// loaded from the disc whole and stay resident; the port keeps its own 3DS copies of much of them
// (ETC1 and VRAM textures, vertex buffers, the display-list cache), so these bytes are what a native
// path could leave out. A diagnostic only: main.cpp calls it once a stage, autorun.txt
// arena_census = on.
//
// It walks the game's mounted archives (JKRFileLoader's volume list). A memory-mounted archive holds
// every file; the others (ARAM, DVD, compressed) only the files they have fetched. A model file
// (.bmd/.bdl) is split by its sections: TEX1 textures, VTX1 vertex arrays, SHP1 shapes (their
// display lists), MAT3/MDL3 materials, the rest (joints, envelopes, scene graph).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <JSystem/JKernel/JKRArchive.hpp>
#include <JSystem/JKernel/JKRFileLoader.hpp>
#include <JSystem/JKernel/JKRHeap.hpp>
#include <System/Application.hpp>

extern u32 port_mem1_size;
extern "C" void GX3DS_TexPathEach(void (*cb)(const void* p, uint32_t bytes, uint32_t flags, void* ctx), void* ctx);

namespace {

enum Kind {
	kTex,         // TEX1 and .bti: texture headers and pixels
	kVtx,         // VTX1: vertex arrays
	kShp,         // SHP1: shapes, their display lists and matrix tables
	kMat,         // MAT3/MAT2/MDL3: materials (MDL3: their prebuilt display lists)
	kModelOther,  // INF1, JNT1, EVP1, DRW1 and the header
	kAnim,        // .bck .bca .btk .brk .btp .bpk .blk .bla .bva .bas
	kCol,         // .col: collision
	kParticle,    // .jpa .jpc: particles (with their own textures)
	kLayout,      // .blo .bfn: 2D layouts and fonts
	kOther,
	kKinds
};
const char* const kKindName[kKinds] = {"textures", "vertices", "shapes", "materials", "model-rest",
                                       "animation", "collision", "particles", "2D", "other"};

// A model file's 32-bit words are big-endian as on the disc, unless the port swapped them in place
// (its loader may); 'J3D2' at the start says which.
u32 word(const u8* p, bool be)
{
	return be ? (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]
	          : (u32)p[3] << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0];
}

u32 half(const u8* p, bool be) { return be ? (u32)p[0] << 8 | p[1] : (u32)p[1] << 8 | p[0]; }

// The archives' textures, by their pixels' address (as the renderer's texture path records key them).
struct ArcTex {
	const u8* p;
	u32 bytes;
	u32 flags;  // the renderer's TP_ bits (gx3ds_backend.cpp), 0: never drawn
	u8 kept;    // why its pixels are still here (#290): a Kept, kStubbed when the strip left a stub
};
// The groups #290 strips one at a time: what an archive texture still holding its pixels is.
enum Kept { kKeptBall, kKeptPalette, kKeptTiny, kKeptBlank, kKeptOther, kKeptGroups, kStubbed = 0xFF };
// (palette: the only palette-format files left are the memory card's save icon and banner, common's
// card/mario_icon.bti and mariobnr.bti; the game copies their bytes into the save file and never draws
// them, so they stay whole, #290: save data, not textures)
const char* const kKeptName[kKeptGroups] = {"goop-ball", "palette (save icon/banner)", "tiny", "blank-level0", "pack-miss/other"};
bool s_inBall;  // the file being noted is the goop ball's (pollut_ball*: left whole by the strip)
const u32 kMaxTex = 6000;
ArcTex* s_tex;
u32 s_nTex;

u32 levelBytes(u32 fmt, u32 w, u32 h)
{
	u32 bw, bh, bb;
	switch (fmt) {
	case 0: case 8: case 14: bw = 8, bh = 8, bb = 32; break;   // I4, CI4, CMPR
	case 1: case 2: case 9: bw = 8, bh = 4, bb = 32; break;    // I8, IA4, CI8
	case 3: case 4: case 5: case 10: bw = 4, bh = 4, bb = 32; break;
	case 6: bw = 4, bh = 4, bb = 64; break;                    // RGBA8
	default: return 0;
	}
	return (w + bw - 1) / bw * ((h + bh - 1) / bh) * bb;
}

// A texture header (ResTIMG, 0x20 bytes) at h, its pixels counted from h: noted if it reads sensibly.
bool noteTimg(const u8* h, const u8* end, bool be)
{
	if (h + 0x20 > end) return false;
	const u32 fmt = h[0], w = half(h + 2, be), ht = half(h + 4, be), off = word(h + 0x1C, be);
	u32 mips = h[0x18];
	if (!w || !ht || w > 1024 || ht > 1024 || fmt > 14 || !off) return false;
	if (!mips) mips = 1;
	// (A stub (strip_3ds.cpp's TexStub, in the 3DS's order) is 32 bytes whatever the header says.)
	const u32* sw = (const u32*)(h + off);
	if (h + off + 8 <= end && !((uintptr_t)sw & 3) && sw[0] == 0x53334453u && sw[1] == ~0x53334453u) {
		if (s_tex && s_nTex < kMaxTex) s_tex[s_nTex++] = ArcTex{h + off, 32, 0, (u8)kStubbed};
		return true;
	}
	u32 b = 0;
	for (u32 l = 0; l < mips && (w >> l) && (ht >> l); l++) b += levelBytes(fmt, w >> l, ht >> l);
	if (!b || h + off + b > end) return false;
	// The strip's own tests, in its order (strip_3ds.cpp stripBlock).
	u8 kept = kKeptOther;
	const u32 l0 = levelBytes(fmt, w, ht);
	bool blank = mips > 1 && fmt != 1 && fmt <= 6 && !(w & (w - 1)) && !(ht & (ht - 1));
	for (u32 i = 0; i < l0 && blank; i++) blank = h[off + i] == 0;
	if (s_inBall) kept = kKeptBall;
	else if (fmt >= 8 && fmt <= 10) kept = kKeptPalette;
	else if (b <= 32) kept = kKeptTiny;
	else if (blank) kept = kKeptBlank;
	if (s_tex && s_nTex < kMaxTex) s_tex[s_nTex++] = ArcTex{h + off, b, 0, kept};
	return true;
}

void noteTex1(const u8* sec, u32 len, bool be)
{
	const u8* end = sec + len;
	const u32 n = half(sec + 8, be), hdr = word(sec + 12, be);
	if (hdr >= len) return;
	for (u32 i = 0; i < n; i++) {
		const u8* h = sec + hdr + i * 0x20;
		if (!noteTimg(h, end, be)) noteTimg(h, end, !be);
	}
}

void addModel(const u8* d, u32 size, u32 kb[kKinds])
{
	bool be;
	if (size >= 0x20 && word(d, true) == 'J3D2') be = true;
	else if (size >= 0x20 && word(d, false) == 'J3D2') be = false;
	else {
		kb[kModelOther] += size;
		return;
	}
	u32 at = 0x20, counted = 0x20;
	const u32 sections = word(d + 12, be);
	for (u32 s = 0; s < sections && at + 8 <= size; s++) {
		const u32 tag = word(d + at, be), len = word(d + at + 4, be);
		if (len < 8 || at + len > size) break;
		Kind k = kModelOther;
		if (tag == 'TEX1') k = kTex, noteTex1(d + at, len, be);
		else if (tag == 'VTX1') k = kVtx;
		else if (tag == 'SHP1') k = kShp;
		else if (tag == 'MAT3' || tag == 'MAT2' || tag == 'MDL3') k = kMat;
		kb[k] += len;
		counted += len;
		at += len;
	}
	kb[kModelOther] += counted < size ? size - counted + 0x20 : 0x20;
}

Kind kindOf(const char* name)
{
	const char* dot = strrchr(name, '.');
	if (!dot) return kOther;
	static const struct { const char* ext; Kind k; } kExt[] = {
	    {".bti", kTex},      {".bck", kAnim},     {".bca", kAnim},  {".btk", kAnim},  {".brk", kAnim},
	    {".btp", kAnim},     {".bpk", kAnim},     {".blk", kAnim},  {".bla", kAnim},  {".bva", kAnim},
	    {".bas", kAnim},     {".col", kCol},      {".jpa", kParticle}, {".jpc", kParticle},
	    {".blo", kLayout},   {".bfn", kLayout},
	};
	for (const auto& e : kExt)
		if (strcasecmp(dot, e.ext) == 0) return e.k;
	return kOther;
}

// The archive's tables are protected: read through a class derived from it (never made). A memory
// archive's data (private to JKRMemArchive) is found from its header, which sits just before the info
// block, rather than by fetching: a first fetch converts the file to native order in place.
struct ArcPeek : JKRArchive {
	static const SArcDataInfo* info(JKRArchive* a) { return ((ArcPeek*)a)->mArcInfoBlock; }
	static const SDIDirEntry* dirs(JKRArchive* a) { return ((ArcPeek*)a)->mDirectories; }
	static SDIFileEntry* files(JKRArchive* a) { return ((ArcPeek*)a)->mFileEntries; }
	static const char* strs(JKRArchive* a) { return ((ArcPeek*)a)->mStrTable; }
	static const u8* memData(JKRArchive* a)
	{
		const SArcDataInfo* i = info(a);
		if (!i) return nullptr;
		const SArcHeader* h = (const SArcHeader*)((const u8*)i - sizeof(SArcHeader));
		if (h->signature != 'RARC' || h->header_length != sizeof(SArcHeader)) return nullptr;
		return (const u8*)h + h->header_length + h->file_data_offset;
	}
};

bool isModel(const char* name)
{
	const char* dot = strrchr(name, '.');
	return dot && (strcasecmp(dot, ".bmd") == 0 || strcasecmp(dot, ".bdl") == 0);
}

}  // namespace

// Logs one [census] block: the archives' resident bytes by kind, the biggest archives, and the heaps.
// The game heap's free space (the application's heap, as the census reads it) and its largest free
// block: the stage's objects come from it, and a stage fails to load when no block is big enough.
extern "C" void SMS3DS_GameHeapFree(long* total, long* largest)
{
	JKRHeap* app = SMSGetApplication() ? SMSGetApplication()->mHeap : nullptr;
	*total = app ? long(app->getTotalFreeSize()) : -1L;
	*largest = app ? long(app->getFreeSize()) : -1L;
}

extern "C" void SMS3DS_ArenaCensus(unsigned area)
{
	u32 kb[kKinds] = {};
	if (!s_tex) s_tex = (ArcTex*)malloc(kMaxTex * sizeof(ArcTex));
	s_nTex = 0;
	struct Arc { const char* name; u32 bytes, files, resident; char mode; };
	Arc top[6] = {};
	u32 nArc = 0, total = 0, fontKB = 0, fonts = 0;
	for (JSUListIterator<JKRFileLoader> it = JKRFileLoader::getVolumeList().getFirst(); it != JKRFileLoader::getVolumeList().getEnd(); ++it) {
		JKRFileLoader* v = it.getObject();
		if (!v || v->getVolumeType() != 'RARC') continue;
		JKRArchive* a = (JKRArchive*)v;
		const JKRArchive::SDIFileEntry* fe = ArcPeek::files(a);
		const char* str = ArcPeek::strs(a);
		if (!ArcPeek::info(a) || !fe || !str) continue;
		const u32 mode = a->getMountMode();
		const u8* memData = mode == JKRArchive::MOUNT_MEM ? ArcPeek::memData(a) : nullptr;
		u32 bytes = 0, files = 0, resident = 0;
		for (u32 i = 0; i < a->countFile(); i++) {
			const JKRArchive::SDIFileEntry& e = fe[i];
			const u32 flags = e.mFlagsAndNameOffset >> 24;
			if (!(flags & 1) || (flags & 2)) continue;  // not a file, or a directory
			files++;
			const u8* d = e.mData ? (const u8*)e.mData : memData ? memData + e.mDataOffset : nullptr;
			if (!d || !e.mSize) continue;
			resident++;
			const char* name = str + (e.mFlagsAndNameOffset & 0xFFFFFF);
			s_inBall = !strncasecmp(name, "pollut_ball", 11);
			const char* dot = strrchr(name, '.');
			if (dot && !strcasecmp(dot, ".bfn")) fontKB += e.mSize, fonts++;
			if (isModel(name)) addModel(d, e.mSize, kb);
			else {
				const Kind k = kindOf(name);
				kb[k] += e.mSize;
				if (k == kTex && !noteTimg(d, d + e.mSize, true)) noteTimg(d, d + e.mSize, false);
			}
			bytes += e.mSize;
		}
		nArc++;
		total += bytes;
		const char* aname = str + (ArcPeek::dirs(a) ? ArcPeek::dirs(a)[0].mOffset : 0);
		Arc me = {aname, bytes, files, resident,
		          (char)(mode == JKRArchive::MOUNT_MEM ? 'M' : mode == JKRArchive::MOUNT_ARAM ? 'A'
		                 : mode == JKRArchive::MOUNT_DVD ? 'D' : mode == JKRArchive::MOUNT_COMP ? 'C' : '?')};
		for (int s = 0; s < 6; s++)
			if (me.bytes > top[s].bytes) {
				Arc t = top[s];
				top[s] = me;
				me = t;
			}
	}
	// The stage's objects come from the application's heap (it takes all the root heap left at boot, so the
	// root heap itself always reads empty): its free space is what freeing archive bytes would show in.
	JKRHeap* app = SMSGetApplication()->mHeap;
	fprintf(stderr, "[census] area %u-%u: %lu archives, %lu KB of their files resident in the game's memory (MEM1 %lu KB, game heap free %ld KB)\n",
	        area >> 8, area & 0xFF, (unsigned long)nArc, (unsigned long)(total >> 10), (unsigned long)(port_mem1_size >> 10),
	        app ? (long)(app->getTotalFreeSize() >> 10) : -1L);
	char line[512];
	int n = snprintf(line, sizeof line, "[census]   by kind (KB):");
	for (int k = 0; k < kKinds; k++) n += snprintf(line + n, sizeof line - n, " %s %lu", kKindName[k], (unsigned long)(kb[k] >> 10));
	fprintf(stderr, "%s\n", line);
	for (int s = 0; s < 6 && top[s].name; s++)
		fprintf(stderr, "[census]   archive %-16s %c %6lu KB, %lu of %lu files resident\n", top[s].name, top[s].mode,
		        (unsigned long)(top[s].bytes >> 10), (unsigned long)top[s].resident, (unsigned long)top[s].files);
	// The archives' textures by how the renderer made their 3DS copies (#278): those from the pack
	// alone could lose their GameCube pixels. One address may be several headers' (shared pixels).
	if (s_tex && s_nTex) {
		qsort(s_tex, s_nTex, sizeof(ArcTex), [](const void* a, const void* b) {
			const u8 *x = ((const ArcTex*)a)->p, *y = ((const ArcTex*)b)->p;
			return x < y ? -1 : x > y ? 1 : 0;
		});
		u32 w = 0;
		for (u32 i = 0; i < s_nTex; i++)
			if (!w || s_tex[w - 1].p != s_tex[i].p) s_tex[w++] = s_tex[i];
		s_nTex = w;
		struct Run { u32 n, kb[8]; } run = {};
		GX3DS_TexPathEach([](const void* p, uint32_t bytes, uint32_t flags, void* ctx) {
			u32 lo = 0, hi = s_nTex;
			while (lo < hi) {
				const u32 mid = (lo + hi) / 2;
				if (s_tex[mid].p < (const u8*)p) lo = mid + 1;
				else hi = mid;
			}
			if (lo < s_nTex && s_tex[lo].p == (const u8*)p) {
				s_tex[lo].flags |= flags;
				return;
			}
			Run& r = *(Run*)ctx;
			r.n++;
			const int k = (flags & 4) == 0 ? 0 : flags & 8 ? 1 : flags & 32 ? 2 : flags & 64 ? 3 : 4;
			r.kb[k] += bytes;
		}, &run);
		// pack (the ETC1 pack direct among them), ETC1 after a decode, never drawn, then decoded: goop, palette, movie, written, missed, CMPR 3D, other
		const char* const name[10] = {"pack", "etc1-after-decode", "never-drawn", "goop-pass", "palette", "movie",
		                              "written", "pack-miss", "cmpr-3d", "other"};
		u32 cn[10] = {}, ck[10] = {};
		for (u32 i = 0; i < s_nTex; i++) {
			const u32 f = s_tex[i].flags;
			int c = !f ? 2 : (f & 2) && (f & 4) ? 1 : !(f & 4) ? 0 : f & 8 ? 3 : f & 16 ? 4 : f & 32 ? 5 : f & 64 ? 6 : f & 128 ? 7 : f & 256 ? 8 : 9;
			cn[c]++, ck[c] += s_tex[i].bytes;
		}
		char tl[600];
		int m = snprintf(tl, sizeof tl, "[census]   archive textures (KB/count):");
		for (int c = 0; c < 10; c++) m += snprintf(tl + m, sizeof tl - m, " %s %lu/%lu", name[c], (unsigned long)(ck[c] >> 10), (unsigned long)cn[c]);
		fprintf(stderr, "%s\n", tl);
		// #290: what still holds pixels, by the strip's groups (one address once: shared pixels).
		u32 gn[kKeptGroups] = {}, gb[kKeptGroups] = {}, sn = 0;
		for (u32 i = 0; i < s_nTex; i++) {
			if (s_tex[i].kept == kStubbed) sn++;
			else gn[s_tex[i].kept]++, gb[s_tex[i].kept] += s_tex[i].bytes;
		}
		m = snprintf(tl, sizeof tl, "[census]   kept in the arena (#290, KB/count): stubbed %lu (%lu KB of stubs) |", (unsigned long)sn, (unsigned long)(sn * 32 >> 10));
		for (int g = 0; g < kKeptGroups; g++) m += snprintf(tl + m, sizeof tl - m, " %s %lu/%lu", kKeptName[g], (unsigned long)(gb[g] >> 10), (unsigned long)gn[g]);
		m += snprintf(tl + m, sizeof tl - m, " | fonts (.bfn) %lu/%lu", (unsigned long)(fontKB >> 10), (unsigned long)fonts);
		fprintf(stderr, "%s\n", tl);
		fprintf(stderr, "[census]   textures made at run time: %lu, KB: pack/etc %lu goop-pass %lu movie %lu written %lu other %lu\n",
		        (unsigned long)run.n, (unsigned long)(run.kb[0] >> 10), (unsigned long)(run.kb[1] >> 10), (unsigned long)(run.kb[2] >> 10),
		        (unsigned long)(run.kb[3] >> 10), (unsigned long)(run.kb[4] >> 10));
	}

}
