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

extern "C" {
void* __real_malloc(size_t n);
void* __real_realloc(void* p, size_t n);
void* __real_memalign(size_t a, size_t n);
void* __real_calloc(size_t a, size_t b);
void* __real__Znwj(size_t n);
void* __real__Znaj(size_t n);
void* __real__sbrk_r(struct _reent* r, ptrdiff_t incr);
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

uint32_t threadId() {
	u32 id = 0;
	svcGetThreadId(&id, CUR_THREAD_HANDLE);
	return id;
}

}  // namespace

extern "C" {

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
	t_req = a * b;
	t_caller = __builtin_return_address(0);
	return __real_calloc(a, b);
}
void* __wrap_malloc(size_t n) {
	if (!t_inNew) {
		t_req = n;
		t_caller = __builtin_return_address(0);
	}
	return __real_malloc(n);
}
void* __wrap_realloc(void* p, size_t n) {
	t_req = n;
	t_caller = __builtin_return_address(0);
	return __real_realloc(p, n);
}
void* __wrap_memalign(size_t a, size_t n) {
	t_req = n;
	t_caller = __builtin_return_address(0);
	return __real_memalign(a, n);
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
	return __real__sbrk_r(r, incr);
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

// The status thread, each redraw: the growths since the last, then the heap's state if any.
extern uint8_t* port_ar_memory(uint32_t* size, uint32_t** alloc);
void SMS3DS_HeapMapPoll(uint32_t frame) {
	stackReport(frame);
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
