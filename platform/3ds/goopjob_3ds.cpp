// #292: the goop maps' CPU work (decomp patch 0098, PollutionCount.cpp) on a thread of its own on
// core 1, the game thread left to set it up. The game thread is the frame's limit in every stage. The
// worker runs above the GX thread's priority: below it (or below the render thread on core 2) its 4-5 ms
// job got only the gaps the core's own thread left and stretched over the frame, the game thread then
// waiting for it; above the render thread on core 2 it held up the frame's drawing (Azahar, Plaza's
// Goop Piranha: frame 38.2 ms on the game thread, 46.0 below the render thread, 42.0 above it, 37.8 on
// core 1 above the GX thread, the game thread's goop 4.5 -> 0.4 ms). One job at a time: the game thread
// waits for the last before it hands over the next, so the goop's caches and the map stay one thread's
// at a time; the goop counts the game reads are a frame late (as the GPU pass's readback always was).
#include <3ds.h>
#include <stdint.h>
#include <stdio.h>

extern "C" {
// running totals for the [perf] report (gx3ds_backend.cpp): ticks the worker spent, and ticks the game
// thread waited for it
volatile uint32_t SMS3DS_GoopWorkTicks, SMS3DS_GoopWaitTicks;
}

static int s_mode = 1;  // goop_thread: 1 core1, 0 game (the job run where it is handed over)
static bool s_tried, s_busy;
static Thread s_thread;
static LightEvent s_go, s_done;
static void (*volatile s_fn)(void*);
static void* volatile s_arg;

static void goopWorker(void*) {
	for (;;) {
		LightEvent_Wait(&s_go);
		void (*fn)(void*) = s_fn;
		if (!fn) break;
		const uint64_t t0 = svcGetSystemTick();
		fn(s_arg);
		SMS3DS_GoopWorkTicks += uint32_t(svcGetSystemTick() - t0);
		LightEvent_Signal(&s_done);
	}
}

static bool goopWorkerUp() {
	if (s_tried) return s_thread != nullptr;
	s_tried = true;
	if (!s_mode) return false;
	LightEvent_Init(&s_go, RESET_ONESHOT);
	LightEvent_Init(&s_done, RESET_ONESHOT);
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	prio -= 2;  // (the game thread's less two: above the GX and render threads, the game's less one)
	s_thread = threadCreate(goopWorker, nullptr, 32 * 1024, prio, 1, true);
	fprintf(stderr, "[3ds] goop work: %s\n", s_thread ? "a thread on core 1 (goop_thread = core1)"
	                                                   : "on the game thread (no thread on core 1)");
	return s_thread != nullptr;
}

extern "C" void SMS3DS_SetGoopThread(int on) {
	s_mode = on ? 1 : 0;
	if (!on) fprintf(stderr, "[3ds] goop work: on the game thread (goop_thread = game)\n");
}

// The game thread: wait for the job handed over last, if it is still running.
extern "C" void SMS3DS_GoopJobWait(void) {
	if (!s_busy) return;
	const uint64_t t0 = svcGetSystemTick();
	LightEvent_Wait(&s_done);
	SMS3DS_GoopWaitTicks += uint32_t(svcGetSystemTick() - t0);
	s_busy = false;
}

// The game thread: run fn(arg) on the worker (after the last job), or here without one.
extern "C" void SMS3DS_GoopJobRun(void (*fn)(void*), void* arg) {
	SMS3DS_GoopJobWait();
	if (!goopWorkerUp()) {
		fn(arg);
		return;
	}
	s_fn = fn, s_arg = arg, s_busy = true;
	LightEvent_Signal(&s_go);
}
