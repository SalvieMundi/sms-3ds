// HEAPMAP=1 builds (make MODE=game HEAPMAP=1): where the heap's arena grows. newlib's malloc takes
// more of the heap (_sbrk_r) only when no free block fits a request, so each growth names an
// allocation the free pieces left behind could not hold: its size, the code that asked (the caller
// of operator new, or of malloc), and the thread. After a few stages a console's arena reached 84 of
// its 84.7 MB with 72-79 MB in use: these say which allocations leave the holes and which outgrow
// them. Kept in a ring and printed from the status thread (printing inside malloc's lock could
// allocate). A debugging build: the wraps cost a little on every allocation.
#if defined(SMS3DS_HEAPMAP)
#include <3ds.h>
#include <malloc.h>
#include <reent.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <utility>

extern "C" {
void* __real_malloc(size_t n);
void* __real_realloc(void* p, size_t n);
void* __real_memalign(size_t a, size_t n);
void* __real_calloc(size_t a, size_t b);
void* __real__Znwj(size_t n);
void* __real__Znaj(size_t n);
void* __real__sbrk_r(struct _reent* r, ptrdiff_t incr);
void __real_free(void* p);
void __malloc_lock(struct _reent*);
void __malloc_unlock(struct _reent*);
}

namespace {

struct Ev {
	uint32_t incr, req, thread, ms;
	void* caller;
};
const uint32_t kRing = 4096;
Ev s_ring[kRing];
volatile uint32_t s_head, s_tail, s_lost;
// The request being served on this thread and who asked (set before malloc's lock is taken).
__thread size_t t_req;
__thread void* t_caller;
__thread int t_inNew;

// Every live allocation's caller, by address (open addressing, linear probing, deletion by backward
// shift), in linear memory so the table does not change the heap it describes. newlib's own internal
// allocations (stdio buffers and the like) do not pass through the wraps and show as unknown.
const uint32_t kOwners = 1u << 18;
struct Owner {
	uintptr_t p;
	void* caller;
};
Owner* s_own;
uint32_t s_ownN, s_ownFull;
LightLock s_ownLock = 1;  // (what LightLock_Init stores: unlocked)
bool s_ownInit;
// Set while the table itself allocates (linearAlloc's own bookkeeping goes through malloc): those
// allocations are not recorded, so the wraps never wait on the lock their own thread holds.
__thread int t_inOwn;
inline uint32_t ownHash(uintptr_t p) { return uint32_t((p >> 3) * 2654435761u) & (kOwners - 1); }
void ownPut(void* ptr, void* caller) {
	if (!ptr || t_inOwn) return;
	if (!__atomic_load_n(&s_ownInit, __ATOMIC_ACQUIRE)) {  // the table, before taking the lock
		t_inOwn = 1;
		Owner* t = (Owner*)linearAlloc(sizeof(Owner) * kOwners);
		if (t) memset(t, 0, sizeof(Owner) * kOwners);
		t_inOwn = 0;
		LightLock_Lock(&s_ownLock);
		if (!s_ownInit) {
			s_own = t;
			__atomic_store_n(&s_ownInit, true, __ATOMIC_RELEASE);
			t = nullptr;
		}
		LightLock_Unlock(&s_ownLock);
		if (t) {
			t_inOwn = 1;
			linearFree(t);
			t_inOwn = 0;
		}
	}
	LightLock_Lock(&s_ownLock);
	if (s_own && s_ownN < kOwners * 3 / 4) {
		uint32_t i = ownHash(uintptr_t(ptr));
		while (s_own[i].p && s_own[i].p != uintptr_t(ptr)) i = (i + 1) & (kOwners - 1);
		if (!s_own[i].p) s_ownN++;
		s_own[i] = Owner{uintptr_t(ptr), caller};
	} else
		s_ownFull++;
	LightLock_Unlock(&s_ownLock);
}
void ownDel(void* ptr) {
	if (!ptr || !s_own || t_inOwn) return;
	LightLock_Lock(&s_ownLock);
	uint32_t i = ownHash(uintptr_t(ptr));
	while (s_own[i].p && s_own[i].p != uintptr_t(ptr)) i = (i + 1) & (kOwners - 1);
	if (s_own[i].p) {
		s_ownN--;
		uint32_t j = i;
		for (;;) {  // backward shift
			s_own[i].p = 0;
			for (;;) {
				j = (j + 1) & (kOwners - 1);
				if (!s_own[j].p) {
					LightLock_Unlock(&s_ownLock);
					return;
				}
				const uint32_t h = ownHash(s_own[j].p);
				if (i <= j ? (h <= i || h > j) : (h <= i && h > j)) break;
			}
			s_own[i] = s_own[j];
			i = j;
		}
	}
	LightLock_Unlock(&s_ownLock);
}
void* ownGet(uintptr_t ptr) {  // (caller holds s_ownLock)
	uint32_t i = ownHash(ptr);
	while (s_own[i].p && s_own[i].p != ptr) i = (i + 1) & (kOwners - 1);
	return s_own[i].p ? s_own[i].caller : nullptr;
}
uintptr_t s_base;  // the heap's start (the first growth)

uint32_t threadId() {
	u32 id = 0;
	svcGetThreadId(&id, CUR_THREAD_HANDLE);
	return id;
}

}  // namespace

extern "C" {
// smallheap_3ds.cpp: blocks of up to 512 bytes come from their own region first (#222).
void* SMS3DS_SmallAlloc(size_t n);
int SMS3DS_SmallFree(void* p);
size_t SMS3DS_SmallSize(const void* p);

void* __wrap__Znwj(size_t n) {
	t_req = n;
	t_caller = __builtin_return_address(0);
	t_inNew = 1;
	void* p = __real__Znwj(n);
	t_inNew = 0;
	return p;
}
void* __wrap__Znaj(size_t n) {
	t_req = n;
	t_caller = __builtin_return_address(0);
	t_inNew = 1;
	void* p = __real__Znaj(n);
	t_inNew = 0;
	return p;
}
void* __wrap_calloc(size_t a, size_t b) {
	if (uint64_t(a) * b <= 512)
		if (void* p = SMS3DS_SmallAlloc(a * b)) return memset(p, 0, a * b);
	t_req = a * b;
	t_caller = __builtin_return_address(0);
	void* p = __real_calloc(a, b);
	ownPut(p, t_caller);
	return p;
}
void* __wrap_malloc(size_t n) {
	if (void* p = SMS3DS_SmallAlloc(n)) return p;
	if (!t_inNew) {
		t_req = n;
		t_caller = __builtin_return_address(0);
	}
	void* p = __real_malloc(n);
	ownPut(p, t_caller);
	return p;
}
void* __wrap_realloc(void* p, size_t n) {
	if (const size_t have = SMS3DS_SmallSize(p)) {  // a region block
		if (!n) {
			SMS3DS_SmallFree(p);
			return nullptr;
		}
		if (n <= have) return p;
		void* q = __wrap_malloc(n);
		if (q) {
			memcpy(q, p, have);
			SMS3DS_SmallFree(p);
		}
		return q;
	}
	t_req = n;
	t_caller = __builtin_return_address(0);
	void* q = __real_realloc(p, n);
	if (q || !n) ownDel(p);
	ownPut(q, t_caller);
	return q;
}
void* __wrap_memalign(size_t a, size_t n) {
	t_req = n;
	t_caller = __builtin_return_address(0);
	void* p = __real_memalign(a, n);
	ownPut(p, t_caller);
	return p;
}
void __wrap_free(void* p) {
	if (SMS3DS_SmallFree(p)) return;
	ownDel(p);
	__real_free(p);
}
// Linear memory's live blocks by caller (the GPU's heap: textures, rings, movie frames), to find what
// stays across stage changes.
struct LinBlk {
	void* p;
	uint32_t size;
	void* caller;
};
static const int kLin = 4096;
static LinBlk s_lin[kLin];
static LightLock s_linLock = 1;
static uint32_t s_linLost;
void* __real_linearAlloc(size_t n);
void* __real_linearMemAlign(size_t n, size_t a);
void __real_linearFree(void* p);
static void linPut(void* p, size_t n, void* caller) {
	if (!p) return;
	LightLock_Lock(&s_linLock);
	int i = 0;
	while (i < kLin && s_lin[i].p) i++;
	if (i < kLin) s_lin[i] = LinBlk{p, uint32_t(n), caller};
	else s_linLost++;
	LightLock_Unlock(&s_linLock);
}
void* __wrap_linearAlloc(size_t n) {
	void* p = __real_linearAlloc(n);
	linPut(p, n, __builtin_return_address(0));
	return p;
}
void* __wrap_linearMemAlign(size_t n, size_t a) {
	void* p = __real_linearMemAlign(n, a);
	linPut(p, n, __builtin_return_address(0));
	return p;
}
void __wrap_linearFree(void* p) {
	if (p) {
		LightLock_Lock(&s_linLock);
		for (int i = 0; i < kLin; i++)
			if (s_lin[i].p == p) {
				s_lin[i].p = nullptr;
				break;
			}
		LightLock_Unlock(&s_linLock);
	}
	__real_linearFree(p);
}

// (Inside malloc's lock: only the ring.)
void* __wrap__sbrk_r(struct _reent* r, ptrdiff_t incr) {
	if (incr > 0) {
		const uint32_t h = s_head;
		if (h - s_tail < kRing) {
			s_ring[h % kRing] = Ev{uint32_t(incr), uint32_t(t_req), threadId(), uint32_t(osGetTime()), t_caller};
			s_head = h + 1;
		} else {
			s_lost++;
		}
	}
	void* got = __real__sbrk_r(r, incr);
	if (!s_base && got != (void*)-1) s_base = uintptr_t(got);
	return got;
}

// The holes and what keeps them apart: newlib's chunks walked from the heap's start (each chunk's
// second word is its size, bit 0 whether the chunk before it is in use), with malloc's lock held.
// Each allocated chunk next to a free one is counted against its caller, with the free bytes beside
// it: the allocations that keep the holes from joining.
namespace {
struct Pin {
	void* caller;
	uint32_t n, bytes, freeBeside;
};
Pin s_pins[512];
uint32_t s_nPins;
void pinAdd(void* caller, uint32_t bytes, uint32_t freeBeside) {
	uint32_t i;
	for (i = 0; i < s_nPins; i++)
		if (s_pins[i].caller == caller) break;
	if (i == s_nPins) {
		if (s_nPins == 512) return;
		s_pins[s_nPins++] = Pin{caller, 0, 0, 0};
	}
	s_pins[i].n++;
	s_pins[i].bytes += bytes;
	s_pins[i].freeBeside += freeBeside;
}
}  // namespace
static LightLock s_walkLock = 1;  // one walk at a time: the status thread's, or one asked for (SMS3DS_HeapMapWalk)
static void holeReportLocked(uint32_t frame);
static void holeReport(uint32_t frame) {
	LightLock_Lock(&s_walkLock);
	holeReportLocked(frame);
	LightLock_Unlock(&s_walkLock);
}
static void holeReportLocked(uint32_t frame) {
	if (!s_base || !s_own) return;
	struct _reent* r = _REENT;
	__malloc_lock(r);
	LightLock_Lock(&s_ownLock);
	const uintptr_t end = uintptr_t(__real__sbrk_r(r, 0));
	uintptr_t c = (s_base + 7) & ~uintptr_t(7);
	// chunk sizes: (free chunks, not the top) by size class
	static const uint32_t kCls[] = {256, 4096, 32768, 131072, 524288, 0xFFFFFFFFu};
	uint32_t clsN[6] = {}, clsB[6] = {};
	s_nPins = 0;
	uint32_t prevSize = 0, nChunks = 0, bad = 0;
	bool prevFree = false;
	uintptr_t prevC = 0;
	while (c + 8 <= end) {
		const uint32_t sz = *(const uint32_t*)(c + 4) & ~7u;
		if (sz < 16 || c + sz > end) {
			bad = 1;
			break;
		}
		const uintptr_t next = c + sz;
		if (next + 8 > end) break;  // the top chunk
		const bool inuse = *(const uint32_t*)(next + 4) & 1;
		nChunks++;
		if (!inuse) {
			int k = 0;
			while (sz > kCls[k]) k++;
			clsN[k]++;
			clsB[k] += sz;
			if (prevC && !prevFree) pinAdd(ownGet(prevC + 8), prevSize, sz);  // the chunk before it
		} else if (prevFree)
			pinAdd(ownGet(c + 8), sz, prevSize);  // the chunk after a free one
		prevFree = !inuse;
		prevSize = sz;
		prevC = c;
		c = next;
	}
	LightLock_Unlock(&s_ownLock);
	__malloc_unlock(r);
	fprintf(stderr, "[holes] f=%lu: %lu chunks%s; free (not the top), by size <=256 B / 4 KB / 32 KB / 128 KB / 512 KB / more:",
	        (unsigned long)frame, (unsigned long)nChunks, bad ? " (WALK STOPPED: unexpected chunk)" : "");
	for (int k = 0; k < 6; k++) fprintf(stderr, " %lu (%lu KB)", (unsigned long)clsN[k], (unsigned long)(clsB[k] >> 10));
	fprintf(stderr, " | %lu owners known, %lu not recorded\n", (unsigned long)s_ownN, (unsigned long)s_ownFull);
	// the callers bordering the most free space
	for (int round = 0; round < 25; round++) {
		uint32_t best = 0xFFFFFFFFu, bestF = 0;
		for (uint32_t i = 0; i < s_nPins; i++)
			if (s_pins[i].freeBeside > bestF) best = i, bestF = s_pins[i].freeBeside;
		if (best == 0xFFFFFFFFu || bestF < (16u << 10)) break;
		const Pin& q = s_pins[best];
		fprintf(stderr, "[holes]   caller %p: %lu blocks (%lu KB) beside %lu KB free\n", q.caller, (unsigned long)q.n,
		        (unsigned long)(q.bytes >> 10), (unsigned long)(q.freeBeside >> 10));
		s_pins[best].freeBeside = 0;
	}
}

// The game thread's stack (kGameStack in main.cpp), painted below the entry's frame so the poll can
// find the deepest point used. The bottom 64 KB are left unpainted: threadCreate's block starts a
// little below the stack's real bottom, and reaching it would mean using all of it anyway.
static const uint32_t kPaint = 0x5AC3D1E7u;
static uint32_t* s_stackLo;
static uint32_t* s_stackHi;
static uint32_t s_stackMax;
void SMS3DS_StackPaint(size_t size) {
	uint8_t* sp = (uint8_t*)__builtin_frame_address(0);
	s_stackHi = (uint32_t*)(((uintptr_t)sp - (8u << 10)) & ~3u);
	s_stackLo = (uint32_t*)(((uintptr_t)sp - size + (64u << 10)) & ~3u);
	for (uint32_t* q = s_stackLo; q < s_stackHi; q++) *q = kPaint;
}
static void linReport(uint32_t frame) {
	struct Agg {
		void* caller;
		uint32_t n, bytes;
	};
	static Agg agg[256];
	int na = 0;
	uint32_t total = 0, blocks = 0;
	LightLock_Lock(&s_linLock);
	for (int i = 0; i < kLin; i++) {
		if (!s_lin[i].p) continue;
		blocks++;
		total += s_lin[i].size;
		int k = 0;
		while (k < na && agg[k].caller != s_lin[i].caller) k++;
		if (k == na && na < 256) agg[na++] = Agg{s_lin[i].caller, 0, 0};
		if (k < na) agg[k].n++, agg[k].bytes += s_lin[i].size;
	}
	LightLock_Unlock(&s_linLock);
	for (int a = 0; a < na; a++)
		for (int b = a + 1; b < na; b++)
			if (agg[b].bytes > agg[a].bytes) std::swap(agg[a], agg[b]);
	fprintf(stderr, "[linmap] f=%lu: %lu blocks, %lu KB live (%lu not tracked)\n", (unsigned long)frame,
	        (unsigned long)blocks, (unsigned long)(total >> 10), (unsigned long)s_linLost);
	for (int a = 0; a < na && a < 14; a++)
		fprintf(stderr, "[linmap]   caller %p: %lu blocks, %lu KB\n", agg[a].caller, (unsigned long)agg[a].n,
		        (unsigned long)(agg[a].bytes >> 10));
}
static void stackReport(uint32_t frame) {
	if (!s_stackLo) return;
	uint32_t* q = s_stackLo;
	while (q < s_stackHi && *q == kPaint) q++;
	const uint32_t used = (uint32_t)((uint8_t*)s_stackHi - (uint8_t*)q) + (8u << 10);
	if (used > s_stackMax) {
		s_stackMax = used;
		fprintf(stderr, "[heapmap] f=%lu: game thread stack, deepest so far %lu KB\n", (unsigned long)frame,
		        (unsigned long)(used >> 10));
	}
}

// A walk now, from the caller's thread (the GX thread, right after a new stage's caches were emptied:
// what is left beside the holes then outlived the stage before, #222).
void SMS3DS_HeapMapWalk(uint32_t frame, const char* why) {
	fprintf(stderr, "[holes] walk: %s\n", why);
	holeReport(frame);
}

// The status thread, each redraw: the growths since the last, then the heap's state if any.
extern uint8_t* port_ar_memory(uint32_t* size, uint32_t** alloc);
void SMS3DS_HeapMapPoll(uint32_t frame) {
	stackReport(frame);
	{
		static uint32_t last;
		if (frame - last >= 900) {
			last = frame;
			holeReport(frame);
		}
	}
	{
		static uint32_t last;
		if (frame - last >= 300) {
			last = frame;
			linReport(frame);
		}
	}
	{  // ARAM's 64 KB blocks holding anything but zeros: its audio part (JKRAram::create(0xF40000, ...)), the rest
		static uint32_t last;
		if (frame - last >= 1800) {
			last = frame;
			uint32_t size, *alloc;
			const uint8_t* a = port_ar_memory(&size, &alloc);
			uint32_t used[2] = {0, 0}, total[2] = {0, 0};
			for (uint32_t b = 0; a && b + 65536 <= size; b += 65536) {
				const uint32_t* w = (const uint32_t*)(a + b);
				bool nz = false;
				for (int k = 0; k < 16384 && !nz; k++) nz = w[k] != 0;
				const int part = b < 0xF40000 + 0x4000 ? 0 : 1;
				total[part]++;
				used[part] += nz;
			}
			fprintf(stderr, "[aram] f=%lu: blocks of 64 KB holding data: audio part %lu of %lu, the rest %lu of %lu\n",
			        (unsigned long)frame, (unsigned long)used[0], (unsigned long)total[0], (unsigned long)used[1],
			        (unsigned long)total[1]);
		}
	}
	const uint32_t h = s_head;
	if (h == s_tail) return;
	uint32_t total = 0;
	while (s_tail != h) {
		const Ev& e = s_ring[s_tail % kRing];
		total += e.incr;
		fprintf(stderr, "[heapmap] f=%lu t=%lu ms: arena +%lu KB for %lu bytes, thread %lu, caller %p\n", (unsigned long)frame,
		        (unsigned long)e.ms, (unsigned long)(e.incr >> 10), (unsigned long)e.req, (unsigned long)e.thread, e.caller);
		s_tail++;
	}
	const struct mallinfo mi = mallinfo();
	fprintf(stderr, "[heapmap] f=%lu: +%lu KB; arena %lu KB, in use %lu KB, free %lu KB (%lu KB of it at the top), %lu lost\n",
	        (unsigned long)frame, (unsigned long)(total >> 10), (unsigned long)(mi.arena >> 10), (unsigned long)(mi.uordblks >> 10),
	        (unsigned long)(mi.fordblks >> 10), (unsigned long)(mi.keepcost >> 10), (unsigned long)s_lost);
}

}  // extern "C"
#endif
