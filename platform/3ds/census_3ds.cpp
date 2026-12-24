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
#include <string.h>

#include <JSystem/JKernel/JKRArchive.hpp>
#include <JSystem/JKernel/JKRFileLoader.hpp>
#include <JSystem/JKernel/JKRHeap.hpp>
#include <System/Application.hpp>

extern u32 port_mem1_size;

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
		if (tag == 'TEX1') k = kTex;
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
extern "C" void SMS3DS_ArenaCensus(unsigned area)
{
	u32 kb[kKinds] = {};
	struct Arc { const char* name; u32 bytes, files, resident; char mode; };
	Arc top[6] = {};
	u32 nArc = 0, total = 0;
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
			if (isModel(name)) addModel(d, e.mSize, kb);
			else kb[kindOf(name)] += e.mSize;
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
}
