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
#include <string.h>
#include <algorithm>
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
int THP3DS_ProbeDecode(void* file, void* y, void* u, void* v, void* work);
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
uint32_t GX3DS_MovieRgbCoeffs(uint16_t c[8]);
uint16_t* GX3DS_MovieRgbBuffer(uint32_t bytes);
void GX3DS_MovieRgbPublish(const void* y, const uint16_t* buf, uint32_t w, uint32_t h, uint32_t ver);
void GX3DS_MovieRgbForget(void);
void GX3DS_MovieRgbShow(const void* y);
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

// Small movies (Delfino Plaza's gates, 128x144) play while a stage is drawn, when the render thread
// fills core 2 and the GX thread core 1: below them, the worker and helper got only their idle
// moments, and a frame took ~350 ms (Azahar), 2-3 decoded a second of the 30 asked for. Such a frame
// is a few ms of work, so for them both run above those threads (s_small); the full-screen movies,
// whose frames are ~20 times larger, keep the threads' priority below them.
const u32 kSmallLines = 256;
std::atomic<int> s_small(0);
s32 s_basePrio = 0x30;  // the game thread's, which the worker and helper are created at
u32 s_curW, s_curH;     // this frame's size (THP3DS_DecodeRows)
void prioFor(s32& cur) {
	const s32 want = s_small.load() ? std::max<s32>(0x18, s_basePrio - 2) : s_basePrio;
	if (want != cur && R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, want))) cur = want;
}

// A small movie's frame also as RGB565 in the GPU's layout, converted here: the gates' material
// converts in more combiner stages than the PICA has, so the render thread converted each new frame
// on the CPU (gx3ds_backend's thpRgbTexture, ~15 ms a picture in Azahar), and now only copies the
// result in. The formula is Y2R's, with the coefficients the render side found in the material; Y2R
// itself took 45-47 ms a 128x144 frame on a New 3DS (its service, not the pixels); here 4.3 ms in
// Azahar. Written before the frame goes back to the player, into a buffer the render side no longer
// needs (GX3DS_MovieRgbBuffer), and drawn from the frame GX3DS_MovieRgbShow gives it.
uint32_t s_rgbVer;                                 // the coefficients the tables below are for
int32_t s_tR[256], s_tGU[256], s_tGV[256], s_tB[256];  // per U or V value, in 1/32 (offsets in the U terms)
uint64_t s_rgbTicks;                               // converting, on the worker
uint32_t s_rgbFrames;
bool s_probe;    // THP3DS_ProbeDecode's frame: decoded in place on the calling thread
bool s_rgbDone;  // this frame's picture was published (shown once the decode thread has it back)

inline uint8_t i8At(const uint8_t* plane, u32 w, u32 x, u32 y) {  // a GameCube I8 plane (8x4 tiles)
	return plane[((y >> 2) * (w >> 3) + (x >> 3)) * 32 + (y & 3) * 8 + (x & 7)];
}
inline u32 morton8(u32 x, u32 y) {
	return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}
inline int32_t clamp255(int32_t v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

// Y2R's formula (libctru's y2r.h): R = trunc(Y + r_V V + 0.75 + r_offset), c[1-4] 2.8 fixed point,
// c[5-7] 11.5; the result in 8x8 blocks with rows from the bottom, image row 0 last, as the render
// side copies it in.
void rgbConvert(const void* y, const void* u, const void* v, u32 w, u32 h) {
	uint16_t c[8];
	const uint32_t ver = GX3DS_MovieRgbCoeffs(c);
	if (!ver || c[0] != 256 || (w & 15) || (h & 15) || w > 512 || h > kSmallLines) return;  // (render side converts)
	uint16_t* out = GX3DS_MovieRgbBuffer(w * h * 2);
	if (!out) return;
	if (ver != s_rgbVer) {
		for (int i = 0; i < 256; i++) {
			s_tR[i] = (int32_t(c[1]) * i >> 3) + int16_t(c[5]) + 24;
			s_tGV[i] = -int32_t(c[2]) * i;
			s_tGU[i] = -int32_t(c[3]) * i;
			s_tB[i] = (int32_t(c[4]) * i >> 3) + int16_t(c[7]) + 24;
		}
		s_rgbVer = ver;
	}
	const int32_t gOff = int16_t(c[6]) + 24;
	const uint8_t *py = (const uint8_t*)y, *pu = (const uint8_t*)u, *pv = (const uint8_t*)v;
	for (u32 iy = 0; iy < h; iy++) {
		const u32 line = h - 1 - iy;  // (rows from the bottom)
		uint16_t* row = out + (line >> 3) * (w >> 3) * 64;
		for (u32 x = 0; x < w; x++) {
			const int32_t Y = i8At(py, w, x, iy) * 32;
			const int U = i8At(pu, w / 2, x / 2, iy / 2), V = i8At(pv, w / 2, x / 2, iy / 2);
			const int32_t r = clamp255((Y + s_tR[V]) >> 5);
			const int32_t g = clamp255((Y + ((s_tGV[V] + s_tGU[U]) >> 3) + gOff) >> 5);
			const int32_t b = clamp255((Y + s_tB[U]) >> 5);
			row[(x >> 3) * 64 + morton8(x & 7, line & 7)] = uint16_t((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
		}
	}
	GX3DS_MovieRgbPublish(y, out, w, h, ver);
	s_rgbDone = true;
	s_rgbFrames++;
}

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
	s32 prio = s_basePrio;
	for (;;) {
		LightEvent_Wait(&s_helperGo);
		prioFor(prio);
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
	// Core 1 (the system core) runs app threads only with a time limit set; the renderer may
	// already have asked for 80% when core 2 was not available.
	if (R_FAILED(APT_SetAppCpuTimeLimit(80)) || !threadCreate(helper, nullptr, 32u << 10, s_basePrio, 1, true)) {
		fprintf(stderr, "[thp] no helper thread on core 1: each frame decodes on one core\n");
		return false;
	}
	fprintf(stderr, "[thp] frames split across cores 2 (bit stream) and 1 (pixels)\n");
	return true;
}

void worker(void*) {
	for (;;) {
		LightEvent_Wait(&s_go);
		s_rgbDone = false;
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
		} else if (s_small.load() && s_result == 0) {
			const uint64_t c0 = svcGetSystemTick();
			rgbConvert(s_job.y, s_job.u, s_job.v, s_curW, s_curH);
			s_rgbTicks += svcGetSystemTick() - c0;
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
	svcGetThreadPriority(&s_basePrio, CUR_THREAD_HANDLE);
	// Core 2, below the GX render thread (which runs one step above the game thread).
	if (!threadCreate(worker, nullptr, 64u << 10, s_basePrio, 2, true)) {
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
	if (s_probe) return 0;
	static s32 workerPrio = s_basePrio;  // (only the worker comes here)
	s_curW = blocksPerRow / 6 * 16, s_curH = rows * 16;  // (4:2:0: six blocks a 16x16 MCU)
	s_small.store(s_curH <= kSmallLines);
	prioFor(workerPrio);
	// Converted here, a small movie's planes are no longer read by the render side (it copies the
	// result in, under a lock): no waiting for it, which held the gates to ~5 frames a second.
	uint16_t coef[8];
	if (s_small.load() && !s_direct && GX3DS_MovieRgbCoeffs(coef)) s_waitFrame = GX3DS_FramesRendered();
	// A small frame is a few ms on one core; the helper on core 1 (the system core, where app threads
	// get at most 80% of the time) held it ~10-30 ms waiting for its turn.
	if (s_small.load()) {
		s_inPlace = true;
		if (s_overlap) waitRender(s_waitFrame);
		return 0;
	}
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
		if (s_rgbDone) GX3DS_MovieRgbShow(tileY);  // (here, on the game's core: see GX3DS_MovieRgbShow)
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
		        "back on the game's core %.1f ms/frame after decoding, then %.1f ms/frame in the player before the next; "
		        "%u converted to RGB here (%.2f ms/frame)\n",
		        s_ticks / ms, (s_ticks - s_waitTicks - s_workerPixTicks) / ms, s_workerPixTicks / ms, s_waitTicks / ms, s_helperTicks / ms,
		        150.0 * SYSCLOCK_ARM11 / double(now - s_logTick), s_renderWaits, s_renderWaitTicks / ms, s_directFrames,
		        s_wakeTicks / ms, s_playerTicks / ms, s_rgbFrames, s_rgbTicks / ms);
		s_rgbTicks = 0;
		s_rgbFrames = 0;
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
	GX3DS_MovieRgbForget();
}

void THP3DS_SetOverlap(int on) { s_overlap = on != 0; }

// One frame into the game's planes on the calling thread, at full size, for the player to look at
// before playing (decomp patch 3ds-0043: the bars baked into a movie).
int THP3DS_ProbeDecode(void* file, void* y, void* u, void* v, void* work) {
	while (s_busy.load()) svcSleepThread(200000);
	s_probe = true;
	THP3DS_SetPicaOut(nullptr, nullptr, nullptr, 0);
	const int result = __real_THPVideoDecode(file, y, u, v, work);
	s_probe = false;
	return result;
}
