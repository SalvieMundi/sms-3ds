// mapprep, the PC tool (#89): platform/3ds/mapprep's maps made on the PC, for working on them.
//   mapprep <disc image> <stage archive, e.g. bianco0> <output.png> [size]  one map as a PNG
//   mapprep <disc image> --pack <dir> [threads] [budget MB]                 the pack, as the console makes it
//   mapprep <disc image> --all <dir> [threads]                              every map as PNGs
// MAPPREP_OBJTABLE=decomp/src/MoveBG/MapObjInit.cpp gives the map objects' table (the game's build has it
// built in). Build (from the repository's root):
//   g++ -O2 -std=c++17 -pthread -I ext/sms-pc-port/platform/gx/src -o build/mapprep/mapprep \
//       tools/mapprep/main.cpp platform/3ds/mapprep/mapprep.cpp platform/3ds/gx/gx3ds_texdecode.cpp \
//       platform/3ds/pack/disc.cpp platform/3ds/pica/etc1_enc.c
#include <stdlib.h>  // (first: it says whether this is glibc)
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "../../platform/3ds/mapprep/mapprep.h"
#if defined(__GLIBC__)
#include <execinfo.h>  // (MAPPREP_BIGNEW's callers: glibc only)
#endif
#include <new>
#include <stdio.h>

// MAPPREP_BIGNEW=KB (debugging): every heap request of that many KB or more, with its caller (for
// addr2line). With the map area on (MAPPREP_ARENA), what is left is what the console's heap must hold.
static size_t bigNewMin() {
	static const size_t kb = getenv("MAPPREP_BIGNEW") ? size_t(atoi(getenv("MAPPREP_BIGNEW"))) : 0;
	return kb << 10;
}
void* operator new(size_t n) {
	if (const size_t m = bigNewMin(); m && n >= m) {
		fprintf(stderr, "bignew %zu KB from", n >> 10);
#if defined(__GLIBC__)
		void* fr[8];
		const int k = backtrace(fr, 8);
		for (int i = 1; i < k; i++) fprintf(stderr, " %p", fr[i]);
#endif
		fprintf(stderr, "\n");
	}
	if (void* p = malloc(n ? n : 1)) return p;
	throw std::bad_alloc();
}
void operator delete(void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }

int main(int argc, char** argv) {
#ifdef __GLIBC__
	// big blocks (a map's per-pixel buffers) each their own mapping, handed back whole when freed: kept in
	// the heap, the holes one map left were too small for the next, and the process grew past the largest
	// map (the console's fixed heap would fail where the PC grows)
	mallopt(M_MMAP_THRESHOLD, 256 << 10);
#endif
	return mapprepTool(argc, argv);
}
