// Small blocks (512 bytes or less) in a region of their own, set aside at the first allocation (#222).
//
// After a stage change the heap's holes were held open by small long-lived blocks, not by any stage's
// data: libctru's linear allocator keeps its block list in the heap (24-byte entries, one per linear
// block and gap), texture records that outlive a stage, map and hash table nodes. Allocated during play,
// they land between the big per-stage blocks, and when those are freed the free space around them is
// pieces the next stage's big blocks cannot use (6 MB of holes before Sand Bird, the arena then spread
// to the heap's end). Here every block of up to 512 bytes, whoever asks, comes from one region at the
// heap's bottom, so the rest of the heap holds only big blocks and frees back into big holes.
//
// The region is pages of 4 KB, each given to one size class (8 to 512 bytes) when first needed and
// kept for it; a freed block goes on its class's free list. When the region is full a request goes
// to the heap as before (counted: kRegionBytes is sized from those counts). Linked with --wrap for
// malloc, free, realloc and calloc (Makefile); HEAPMAP=1 builds' own wrappers call in here first;
// HEAPCHECK=1 builds go without it (they wrap free themselves).
#if !defined(SMS3DS_HEAPCHECK)
#include <3ds.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <malloc.h>

extern "C" {
void* __real_malloc(size_t n);
void* __real_realloc(void* p, size_t n);
void* __real_calloc(size_t a, size_t b);
void __real_free(void* p);
}

namespace {

const uint32_t kRegionBytes = 2u << 20;  // the Sand Bird route (12 stages) peaked at 1.5 MB
const uint32_t kPage = 4096;
const uint32_t kPages = kRegionBytes / kPage;
const uint32_t kMaxSmall = 512;
const uint16_t kClassSize[] = {8, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512};
const int kClasses = sizeof kClassSize / sizeof kClassSize[0];
const uint8_t kNoClass = 0xFF;

uint8_t* s_region;         // null: not set aside yet (or it could not be)
bool s_tried;
LightLock s_lock = 1;      // (LightLock_Init's unlocked value: usable before any constructor runs)
uint8_t s_pageClass[kPages];
uint32_t s_pagesUsed;
struct FreeBlk {
	FreeBlk* next;
};
FreeBlk* s_free[kClasses];
uint8_t* s_bump[kClasses];  // the class's newest page: the next unused block, and its page's end
uint8_t* s_bumpEnd[kClasses];
uint32_t s_inUse, s_peak, s_fallbacks, s_fallbackBytes;

inline int classFor(size_t n) {
	if (n <= 32) return n <= 8 ? 0 : int((n - 1) >> 3);
	for (int c = 4; c < kClasses; c++)
		if (n <= kClassSize[c]) return c;
	return -1;
}
inline bool inRegion(const void* p) {
	return s_region && uintptr_t(p) - uintptr_t(s_region) < kRegionBytes;
}
void setUp() {
	s_tried = true;
	s_region = static_cast<uint8_t*>(memalign(kPage, kRegionBytes));  // (not wrapped: the heap's, at its bottom)
	memset(s_pageClass, kNoClass, sizeof s_pageClass);
}

}  // namespace

extern "C" {

// A block from the region, or null (too big, or the region full: the caller goes to the heap).
void* SMS3DS_SmallAlloc(size_t n) {
	if (n > kMaxSmall) return nullptr;
	const int c = classFor(n ? n : 1);
	LightLock_Lock(&s_lock);
	if (!s_tried) setUp();
	void* p = nullptr;
	if (s_region) {
		if (FreeBlk* f = s_free[c]) {
			s_free[c] = f->next;
			p = f;
		} else {
			if (s_bump[c] + kClassSize[c] > s_bumpEnd[c] && s_pagesUsed < kPages) {
				const uint32_t pg = s_pagesUsed++;
				s_pageClass[pg] = uint8_t(c);
				s_bump[c] = s_region + pg * kPage;
				s_bumpEnd[c] = s_bump[c] + kPage;
			}
			if (s_bump[c] && s_bump[c] + kClassSize[c] <= s_bumpEnd[c]) {
				p = s_bump[c];
				s_bump[c] += kClassSize[c];
			}
		}
		if (p) {
			s_inUse += kClassSize[c];
			if (s_inUse > s_peak) s_peak = s_inUse;
		} else {
			s_fallbacks++;
			s_fallbackBytes += uint32_t(n);
		}
	}
	LightLock_Unlock(&s_lock);
	return p;
}
// The block given back if it is the region's (1), else 0 (the heap's: the caller frees it there).
int SMS3DS_SmallFree(void* p) {
	if (!inRegion(p)) return 0;
	const int c = s_pageClass[(uintptr_t(p) - uintptr_t(s_region)) / kPage];
	LightLock_Lock(&s_lock);
	FreeBlk* f = static_cast<FreeBlk*>(p);
	f->next = s_free[c];
	s_free[c] = f;
	s_inUse -= kClassSize[c];
	LightLock_Unlock(&s_lock);
	return 1;
}
// The usable size of a region block, 0 if p is not one.
size_t SMS3DS_SmallSize(const void* p) {
	if (!inRegion(p)) return 0;
	return kClassSize[s_pageClass[(uintptr_t(p) - uintptr_t(s_region)) / kPage]];
}
// For the logs: bytes in blocks now, the most so far, pages given to classes, requests that found
// the region full (and their bytes).
void SMS3DS_SmallStats(uint32_t* inUse, uint32_t* peak, uint32_t* pages, uint32_t* fallbacks, uint32_t* fallbackBytes) {
	*inUse = s_inUse;
	*peak = s_peak;
	*pages = s_pagesUsed;
	*fallbacks = s_fallbacks;
	*fallbackBytes = s_fallbackBytes;
}
uint32_t SMS3DS_SmallRegionKB(void) { return s_region ? kRegionBytes >> 10 : 0; }

#if !defined(SMS3DS_HEAPMAP)
// The wrappers (HEAPMAP=1 builds have their own, which call the functions above first).
void* __wrap_malloc(size_t n) {
	if (void* p = SMS3DS_SmallAlloc(n)) return p;
	return __real_malloc(n);
}
void __wrap_free(void* p) {
	if (!SMS3DS_SmallFree(p)) __real_free(p);
}
void* __wrap_calloc(size_t a, size_t b) {
	const uint64_t n = uint64_t(a) * b;
	if (n <= kMaxSmall)
		if (void* p = SMS3DS_SmallAlloc(size_t(n))) return memset(p, 0, size_t(n));
	return __real_calloc(a, b);
}
void* __wrap_realloc(void* p, size_t n) {
	if (!inRegion(p)) return __real_realloc(p, n);  // (null included: a new block from the heap, as before)
	if (!n) {
		SMS3DS_SmallFree(p);
		return nullptr;
	}
	const size_t have = SMS3DS_SmallSize(p);
	if (n <= have) return p;
	void* q = __wrap_malloc(n);
	if (!q) return nullptr;
	memcpy(q, p, have);
	SMS3DS_SmallFree(p);
	return q;
}
#endif

}  // extern "C"
#endif
