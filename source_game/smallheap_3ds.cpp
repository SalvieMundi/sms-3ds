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
// The region is pages of 4 KB, each given to one size class (8 to 512 bytes) when needed. A page keeps
// its own free list and a count of its live blocks; when the count reaches 0 the page goes back to a
// pool for any class (#228: kept for its first class for good, all 512 pages were taken after Pinna
// with 1.2 of the 2 MB in blocks, and small requests went back to the heap). Blocks come from the
// class's list of pages with room; a page that gets a block back goes to the list's head. When the
// region is full a request goes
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
const uint16_t kNone = 0xFFFF;
struct FreeBlk {
	FreeBlk* next;
};
struct Page {
	FreeBlk* free;   // blocks freed in this page
	uint16_t live;   // blocks given out
	uint16_t bump;   // offset of the first block never given out
	uint16_t prev, next;  // in its class's list of pages with room, or the pool of empty pages
	uint8_t cls;     // kNoClass: in the pool, or never used
	bool listed;     // in its class's list
};
Page s_page[kPages];
uint16_t s_room[kClasses];  // per class: the first page with room
uint16_t s_pool = kNone;    // empty pages given back
uint32_t s_pagesUsed;       // pages ever handed out (the rest of the region never touched)
uint32_t s_pagesNow;        // pages given to a class now
uint32_t s_pagesBack;       // pages given back to the pool so far
uint32_t s_inUse, s_peak, s_fallbacks, s_fallbackBytes;

inline uint16_t pageOf(const void* p) { return uint16_t((uintptr_t(p) - uintptr_t(s_region)) / kPage); }
void unlink(uint16_t* head, uint16_t pg) {
	Page& P = s_page[pg];
	if (P.prev != kNone) s_page[P.prev].next = P.next; else *head = P.next;
	if (P.next != kNone) s_page[P.next].prev = P.prev;
	P.prev = P.next = kNone;
}
void pushFront(uint16_t* head, uint16_t pg) {
	Page& P = s_page[pg];
	P.prev = kNone;
	P.next = *head;
	if (*head != kNone) s_page[*head].prev = pg;
	*head = pg;
}
// A page for class c: one from the pool, else one never used, else kNone (the region is full).
uint16_t newPage(int c) {
	uint16_t pg = s_pool;
	if (pg != kNone) unlink(&s_pool, pg);
	else if (s_pagesUsed < kPages) pg = uint16_t(s_pagesUsed++);
	else return kNone;
	Page& P = s_page[pg];
	P.free = nullptr;
	P.live = 0;
	P.bump = 0;
	P.cls = uint8_t(c);
	P.listed = true;
	pushFront(&s_room[c], pg);
	s_pagesNow++;
	return pg;
}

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
	for (uint32_t i = 0; i < kPages; i++) {
		s_page[i].cls = kNoClass;
		s_page[i].prev = s_page[i].next = kNone;
	}
	for (int c = 0; c < kClasses; c++) s_room[c] = kNone;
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
		uint16_t pg = s_room[c];
		if (pg == kNone) pg = newPage(c);
		if (pg != kNone) {
			Page& P = s_page[pg];
			const uint32_t sz = kClassSize[c];
			if (FreeBlk* f = P.free) {
				P.free = f->next;
				p = f;
			} else {  // (a listed page has room: a free block or one never given out)
				p = s_region + uint32_t(pg) * kPage + P.bump;
				P.bump = uint16_t(P.bump + sz);
			}
			P.live++;
			if (!P.free && P.bump + sz > kPage) {  // full now: out of the list until a block comes back
				unlink(&s_room[c], pg);
				P.listed = false;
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
	const uint16_t pg = pageOf(p);
	LightLock_Lock(&s_lock);
	Page& P = s_page[pg];
	const int c = P.cls;
	s_inUse -= kClassSize[c];
	if (--P.live == 0) {  // empty: back to the pool for any class
		if (P.listed) unlink(&s_room[c], pg);
		P.listed = false;
		P.cls = kNoClass;
		pushFront(&s_pool, pg);
		s_pagesNow--;
		s_pagesBack++;
	} else {
		FreeBlk* f = static_cast<FreeBlk*>(p);
		f->next = P.free;
		P.free = f;
		if (!P.listed) {
			pushFront(&s_room[c], pg);
			P.listed = true;
		}
	}
	LightLock_Unlock(&s_lock);
	return 1;
}
// The usable size of a region block, 0 if p is not one.
size_t SMS3DS_SmallSize(const void* p) {
	if (!inRegion(p)) return 0;
	return kClassSize[s_page[pageOf(p)].cls];
}
// For the logs: bytes in blocks now, the most so far, pages given to classes now, pages given back
// to the pool so far, requests that found the region full (and their bytes).
void SMS3DS_SmallStats(uint32_t* inUse, uint32_t* peak, uint32_t* pages, uint32_t* pagesBack, uint32_t* fallbacks,
                       uint32_t* fallbackBytes) {
	*inUse = s_inUse;
	*peak = s_peak;
	*pages = s_pagesNow;
	*pagesBack = s_pagesBack;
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
