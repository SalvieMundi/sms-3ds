// Movie (THP) video decoding on core 2.
//
// The game decodes each movie frame on its video-decode thread, one of the emulated threads that
// take turns on the game's core (sms-pc-port's os_thread.cpp). Here THPVideoDecode is wrapped
// (-Wl,--wrap=THPVideoDecode): the decode thread hands the frame to a worker on core 2 and sleeps
// like any blocked thread, so the game's other threads run meanwhile. When the worker finishes, an
// interrupt source wakes the decode thread, which then tells the GX layer the frame's textures
// changed (decomp patch 0010 keeps the decoder itself away from the GX layer).
//
// The player frees the texture set a frame was drawn from once GXDrawDone returns
// (THPPlayerDrawDone); here GXDrawDone does not wait for the render thread, which may not yet have
// read that set when the next decode starts writing it (frames torn with one a few frames later:
// the flicker in Bianco Hills' Petey Piranha movie). The worker first waits for the render side
// to finish the frame being recorded when the decode was asked for.
//
// The decode thread runs at priority 20, below the game thread's 16, so on a GameCube it decodes
// while the game thread sleeps until the next retrace. The port's frame wait does not sleep when a
// frame runs late (sms-pc-port's port_vi_frame_wait), so in a busy stage the decode thread may
// never run: the movie in Delfino Plaza's gates stayed on its first frames. With the worker, the
// decode thread's own time on the game's core is only the hand-over, so it runs above the game
// thread instead (the decode in place keeps 20).
//
// Within a frame the work is split again (THP3DS_DecodeRows): the worker reads the bit stream
// one MCU row at a time while a helper on core 1 turns the rows already read into pixels.
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <atomic>

extern "C" {
struct OSThreadQueue3ds {
	void* head;
	void* tail;
};
int __real_THPVideoDecode(void* file, void* tileY, void* tileU, void* tileV, void* work);
int __wrap_THPVideoDecode(void* file, void* tileY, void* tileU, void* tileV, void* work);
void THP3DS_DecodeOutput(void* out[3], u32 len[3]);
void THP3DS_DecodeWaitIdle(void);
void THP3DS_SetOverlap(int on);
int THP3DS_DecodeRows(u32 rows, u32 blocksPerRow);
void THP3DS_HuffRow(s16* blocks);
void THP3DS_IdctRow(const s16* blocks, u32 row);
uint32_t GX3DS_FrameRecording(void);
uint32_t GX3DS_FramesRendered(void);
void GX3DS_NoteMoviePlanes(const void* y, const void* u, const void* v);
void GX3DS_ForgetMoviePlanes(void);
int GX3DS_MovieDirect(void* const planes[3], void* data[3], uint32_t pw[3], uint32_t ph[3], int* half, uint32_t* freeAt);
void GX3DS_MovieDirectWritten(void* const planes[3]);
void GX3DS_MovieDirectDrop(void* const planes[3]);
void THP3DS_SetPicaOut(void* p[3], const u32 w[3], const u32 h[3], int half);
int OSDisableInterrupts(void);
int OSRestoreInterrupts(int level);
void* OSGetCurrentThread(void);
long OSGetThreadPriority(void* thread);
int OSSetThreadPriority(void* thread, long priority);
void OSSleepThread(OSThreadQueue3ds* queue);
void OSWakeupThread(OSThreadQueue3ds* queue);
void DCFlushRange(void* addr, u32 nBytes);
typedef void (*port_irq_poll_fn)(void);
void port_irq_add_source(port_irq_poll_fn fn);
void port_irq_kick(void);
}

namespace {

struct Job {
	void *file, *y, *u, *v, *work;
	uint32_t frame;  // the render side's frame to wait for before writing the planes
};

Job s_job;
int s_result;
std::atomic<int> s_busy(0);  // a job was handed to the worker and is not finished
std::atomic<int> s_wake(0);  // finished; the decode thread still has to be woken
LightEvent s_go;
OSThreadQueue3ds s_waiters;
int s_state;  // 0 not started, 1 worker running, -1 no worker (decode in place)
uint64_t s_ticks, s_frames, s_logTick;
uint32_t s_directFrames;  // frames written straight into the textures (movie_upload = direct)
// Where a frame's time goes outside the decoding, on the game's side: s_doneTick when the worker
// finished, s_backTick when the decode thread had the frame back (wake-up: their difference), then
// the player's own time until it asks for the next frame (its free plane set, its read buffer).
uint64_t s_doneTick, s_backTick, s_wakeTicks, s_playerTicks;

// Row pipeline: kSlots row buffers; the worker fills row r into slot r % kSlots once the helper
// has finished row r - kSlots.
const u32 kSlots = 4;
s16* s_rowBuf;
u32 s_rowBlocks, s_rows, s_capBlocks, s_curSlots;  // stride (blocks a row), rows, buffer size in blocks, slots
std::atomic<u32> s_read(0), s_built(0);  // rows read from the bit stream / turned into pixels
LightEvent s_rowRead, s_rowBuilt, s_helperGo;
int s_helper;  // 0 not started, 1 running, -1 none (rows decoded in place)
uint64_t s_waitTicks, s_helperTicks;  // worker waiting for a free slot; helper busy
uint64_t s_renderWaitTicks;           // worker waiting for the render side to leave the planes
uint32_t s_renderWaits;               // decodes that had to wait for it (each a torn frame before)
// movie_overlap: the bit stream is read without waiting, into a buffer for the whole frame, and only
// the helper, which writes the planes, waits for the render side first. The player keeps three
// plane sets and frees one only after the frame that drew it, so the wait is mostly for a frame
// that is already being drawn; in series with the whole decode it held movies at 5-9 frames a
// second (New 3DS: 47 ms of decoding plus 8-110 ms of waiting, every frame).
int s_overlap = 1;
uint32_t s_waitFrame;  // the render side's frame the planes' writer waits for
// movie_upload = direct: this frame's pixels go straight into the planes' GPU textures (the render
// side then only flushes them); in place: written to the game's planes after all (no helper).
bool s_direct, s_inPlace;

void waitRender(uint32_t frame) {
	// Signed difference (the counters wrap); 100 ms at most, should frames stop being drawn.
	const uint64_t w0 = svcGetSystemTick();
	if (int32_t(GX3DS_FramesRendered() - frame) < 0) s_renderWaits++;
	for (int i = 0; i < 100 && int32_t(GX3DS_FramesRendered() - frame) < 0; i++) svcSleepThread(1000000);
	s_renderWaitTicks += svcGetSystemTick() - w0;
}

// movie_overlap: rows turned into pixels by whichever core is free (THP3DS_IdctRow's output is per
// thread). The helper on core 1 takes rows as the worker reads them; the worker on core 2, once the
// whole frame's bit stream is read (a third of the pixels' time), takes rows too: alone, core 1 held
// a frame to its 22-27 ms of pixels while core 2 waited ~20 ms of it (New 3DS, opening movie).
std::atomic<u32> s_nextRow(0);   // the next row to claim
std::atomic<int> s_renderOk(0);  // the helper's wait for the render side is over: planes writable
uint64_t s_workerPixTicks;       // pixels on the worker's core

// One claimed row into pixels; false when none is left.
bool pixelsOfNextRow(u32 rows, uint64_t& ticks) {
	const u32 r = s_nextRow.fetch_add(1);
	if (r >= rows) return false;
	while (s_read.load(std::memory_order_acquire) <= r) LightEvent_Wait(&s_rowRead);
	const uint64_t t0 = svcGetSystemTick();
	THP3DS_IdctRow(s_rowBuf + (r % s_curSlots) * s_rowBlocks * 64, r);
	ticks += svcGetSystemTick() - t0;
	s_built.fetch_add(1, std::memory_order_release);
	LightEvent_Signal(&s_rowBuilt);
	return true;
}

void helper(void*) {
	for (;;) {
		LightEvent_Wait(&s_helperGo);
		const u32 rows = s_rows;
		if (s_overlap) {
			waitRender(s_waitFrame);
			s_renderOk.store(1, std::memory_order_release);
			while (pixelsOfNextRow(rows, s_helperTicks)) {
			}
			continue;
		}
		for (u32 r = 0; r < rows; r++) {
			while (s_read.load(std::memory_order_acquire) <= r) LightEvent_Wait(&s_rowRead);
			const uint64_t t0 = svcGetSystemTick();
			THP3DS_IdctRow(s_rowBuf + (r % s_curSlots) * s_rowBlocks * 64, r);
			s_helperTicks += svcGetSystemTick() - t0;
			s_built.store(r + 1, std::memory_order_release);
			LightEvent_Signal(&s_rowBuilt);
		}
	}
}

bool startHelper() {
	LightEvent_Init(&s_rowRead, RESET_ONESHOT);
	LightEvent_Init(&s_rowBuilt, RESET_ONESHOT);
	LightEvent_Init(&s_helperGo, RESET_ONESHOT);
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	// Core 1 (the system core) runs app threads only with a time limit set; the renderer may
	// already have asked for 80% when core 2 was not available.
	if (R_FAILED(APT_SetAppCpuTimeLimit(80)) || !threadCreate(helper, nullptr, 32u << 10, prio, 1, true)) {
		fprintf(stderr, "[thp] no helper thread on core 1: each frame decodes on one core\n");
		return false;
	}
	fprintf(stderr, "[thp] frames split across cores 2 (bit stream) and 1 (pixels)\n");
	return true;
}

void worker(void*) {
	for (;;) {
		LightEvent_Wait(&s_go);
		void* const planes[3] = {s_job.y, s_job.u, s_job.v};
		void* data[3];
		uint32_t pw[3], ph[3];
		int half = 0;
		uint32_t freeAt = 0;
		s_direct = GX3DS_MovieDirect(planes, data, pw, ph, &half, &freeAt) != 0;
		s_inPlace = false;
		THP3DS_SetPicaOut(s_direct ? data : nullptr, pw, ph, half);
		// Written into the game's planes, they wait for the frame being recorded: the player frees a
		// set only after the frame that drew it, and the render side runs at most a frame ahead of the
		// GPU. Written straight into textures, into the ones not being drawn (each plane has two), they
		// wait only for the last frame that drew those.
		s_waitFrame = s_direct ? freeAt : s_job.frame;
		if (!s_overlap) waitRender(s_waitFrame);
		const uint64_t t0 = svcGetSystemTick();
		s_result = __real_THPVideoDecode(s_job.file, s_job.y, s_job.u, s_job.v, s_job.work);
		s_ticks += svcGetSystemTick() - t0;
		THP3DS_SetPicaOut(nullptr, nullptr, nullptr, 0);
		if (s_direct) {
			if (s_inPlace) GX3DS_MovieDirectDrop(planes);
			else GX3DS_MovieDirectWritten(planes), s_directFrames++;
		}
		s_doneTick = svcGetSystemTick();
		s_busy.store(0);
		s_wake.store(1);
		port_irq_kick();
	}
}

// Interrupt source, polled on the game's core with the emulated CPU held.
void poll() {
	if (s_wake.exchange(0)) OSWakeupThread(&s_waiters);
}

bool start() {
	LightEvent_Init(&s_go, RESET_ONESHOT);
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	// Core 2, below the GX render thread (which runs one step above the game thread).
	if (!threadCreate(worker, nullptr, 64u << 10, prio, 2, true)) {
		fprintf(stderr, "[thp] no worker thread on core 2: movies decode on the game's core\n");
		return false;
	}
	port_irq_add_source(poll);
	fprintf(stderr, "[thp] movie frames decode on core 2\n");
	return true;
}

}  // namespace

// Called on the worker by __THPDecompressYUV; 0: no helper, the caller decodes the rows itself.
int THP3DS_DecodeRows(u32 rows, u32 blocksPerRow) {
	if (s_helper == 0) s_helper = startHelper() ? 1 : -1;
	const u32 slots = s_overlap ? rows : kSlots;
	if (s_helper < 0 || rows == 0) s_inPlace = true;
	if (s_helper < 0 || rows == 0) {
		if (s_overlap) waitRender(s_waitFrame);  // decoded in place: it writes the planes from the start
		return 0;
	}
	if (blocksPerRow * slots > s_capBlocks) {
		free(s_rowBuf);
		s_rowBuf = (s16*)aligned_alloc(32, slots * blocksPerRow * 64 * sizeof(s16));
		s_capBlocks = s_rowBuf ? slots * blocksPerRow : 0;
		if (!s_rowBuf) {
			s_rowBlocks = 0;
			s_inPlace = true;
			if (s_overlap) waitRender(s_waitFrame);
			return 0;
		}
	}
	s_rowBlocks = blocksPerRow;
	s_rows = rows;
	s_curSlots = slots;
	s_read.store(0);
	s_built.store(0);
	s_nextRow.store(0);
	s_renderOk.store(0);
	LightEvent_Signal(&s_helperGo);
	for (u32 r = 0; r < rows; r++) {
		if (r >= slots && s_built.load(std::memory_order_acquire) <= r - slots) {
			const uint64_t t0 = svcGetSystemTick();
			while (s_built.load(std::memory_order_acquire) <= r - slots) LightEvent_Wait(&s_rowBuilt);
			s_waitTicks += svcGetSystemTick() - t0;
		}
		s16* blocks = s_rowBuf + (r % slots) * s_rowBlocks * 64;
		THP3DS_HuffRow(blocks);
		s_read.store(r + 1, std::memory_order_release);
		LightEvent_Signal(&s_rowRead);
	}
	if (s_overlap) {  // the rest of the rows shared with the helper, once the planes are writable
		const uint64_t w0 = svcGetSystemTick();
		while (!s_renderOk.load(std::memory_order_acquire)) svcSleepThread(200000);
		s_waitTicks += svcGetSystemTick() - w0;
		while (pixelsOfNextRow(rows, s_workerPixTicks)) {
		}
	}
	const uint64_t t0 = svcGetSystemTick();
	while (s_built.load(std::memory_order_acquire) < rows) LightEvent_Wait(&s_rowBuilt);
	s_waitTicks += svcGetSystemTick() - t0;
	return 1;
}

int __wrap_THPVideoDecode(void* file, void* tileY, void* tileU, void* tileV, void* work) {
	if (s_state == 0) s_state = start() ? 1 : -1;
	GX3DS_NoteMoviePlanes(tileY, tileU, tileV);  // (their upload: movie_upload)
	int result;
	if (s_state < 0) {
		result = __real_THPVideoDecode(file, tileY, tileU, tileV, work);
	} else {
		void* self = OSGetCurrentThread();  // each movie makes a new decode thread
		if (OSGetThreadPriority(self) > 15) OSSetThreadPriority(self, 15);
		if (s_backTick) s_playerTicks += svcGetSystemTick() - s_backTick;
		s_job = {file, tileY, tileU, tileV, work, GX3DS_FrameRecording()};
		s_busy.store(1);
		LightEvent_Signal(&s_go);
		const int level = OSDisableInterrupts();
		while (s_busy.load()) OSSleepThread(&s_waiters);
		OSRestoreInterrupts(level);
		s_backTick = svcGetSystemTick();
		s_wakeTicks += s_backTick - s_doneTick;
		result = s_result;
	}
	// The textures changed behind the GX layer's back (LCStoreData no longer flushes).
	void* out[3];
	u32 len[3];
	THP3DS_DecodeOutput(out, len);
	if (!(s_state > 0 && s_direct && !s_inPlace))  // (direct: the game's planes were not written)
		for (int i = 0; i < 3; i++)
			if (out[i] && len[i]) DCFlushRange(out[i], len[i]);
	if (s_state > 0 && s_frames == 0) s_logTick = svcGetSystemTick();
	if (s_state > 0 && ++s_frames % 150 == 0) {
		const uint64_t now = svcGetSystemTick();
		const double ms = 150.0 * (SYSCLOCK_ARM11 / 1000.0);
		fprintf(stderr,
		        "[thp] decode %.1f ms/frame (last 150 frames): bit stream on core 2 %.1f, pixels there %.1f, waiting for core 1 %.1f; "
		        "pixels on core 1 %.1f; %.1f frames decoded per second; %u waited %.1f ms/frame for the "
		        "render side to finish with their planes; %u written straight into their textures; "
		        "back on the game's core %.1f ms/frame after decoding, then %.1f ms/frame in the player before the next\n",
		        s_ticks / ms, (s_ticks - s_waitTicks - s_workerPixTicks) / ms, s_workerPixTicks / ms, s_waitTicks / ms, s_helperTicks / ms,
		        150.0 * SYSCLOCK_ARM11 / double(now - s_logTick), s_renderWaits, s_renderWaitTicks / ms, s_directFrames,
		        s_wakeTicks / ms, s_playerTicks / ms);
		s_ticks = s_waitTicks = s_helperTicks = s_renderWaitTicks = s_workerPixTicks = s_wakeTicks = s_playerTicks = 0;
		s_renderWaits = s_directFrames = 0;
		s_logTick = now;
	}
	return result;
}

// Before the player frees its buffers: the frame on the worker must be finished.
void THP3DS_DecodeWaitIdle(void) {
	while (s_busy.load()) svcSleepThread(200000);
	GX3DS_ForgetMoviePlanes();
}

void THP3DS_SetOverlap(int on) { s_overlap = on != 0; }
