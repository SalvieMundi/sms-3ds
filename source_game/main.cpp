// Super Mario Sunshine 3DS - stage 2 boot attempt (MODE=game).
//
// Runs the real game (decomp + sms-pc-port platform layer) on a big-stack thread and shows
// progress on the bottom screen. Graphics are counted, not drawn yet (gx3ds_backend.cpp).
// Everything the port logs (port_log -> stderr) goes to sdmc:/sms/log.txt.
#include <3ds.h>
#include "pad_3ds.h"
#include "../platform/3ds/texprep/texprep.h"
#include "../platform/3ds/pack/pak.h"  // pack::headerOk
#include "../platform/3ds/mapprep/mapprep.h"
#include "../platform/3ds/mapprep/mapgpu_3ds.h"
#include "../platform/3ds/vertprep/vertprep.h"
#include <malloc.h>
#include <new>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sms3ds_version.h"  // SMS3DS_VERSION, made by the Makefile from git: v0.2.0a on a release tag, else git describe

extern "C" {
void port_init(int argc, char** argv);
void GX3DS_GetStats(uint32_t out[7]);
uint32_t pica_dropped(void);
int pica_cycle_view(void);
int pica_cycle_gpu_test(void);
int pica_view(void);
int pica_view_count(void);
void GX3DS_SetDebugColors(int on);
void GX3DS_TraceNextFrame(void);
void GX3DS_TraceState(int out[2]);  // armed or tracing, traces written
int GX3DS_GetDebugColors(void);
void GX3DS_GetCopyStats(uint32_t out[3]);
void GX3DS_GetPerf(float out[11]);
void GX3DS_SetGpuTransform(int on);
const char* pica_where(void);
extern "C" void pica_force_slider_3d(float v);
const char* pica_queue_state(void);
uint32_t pica_frame_draws(void);
int pica_selftest(void);
int pica_init(void);
void pica_vertex_bench(void);
void pica_set_gpu_check(int on);
void pica_set_split(int on);
void pica_set_vram_textures(int on);
void pica_set_vram_placement(int byUse);
void pica_set_vram_check(int on);
void pica_set_vertex_vram_check(int on);
void pica_set_state_skip(int on);
}
extern "C" {
void pica_set_overlap(int on);
void pica_set_big_ring(int on);
void pica_set_copy_arena_kb(uint32_t kb);
void pica_set_vram_hog_kb(uint32_t kb);
extern "C" void SMS3DS_ProfRequest(void);
extern "C" void SMS3DS_ProfRequestGame(void);  // part 4 alone: the game thread's steps
extern "C" int SMS3DS_ProfState(void);
extern "C" void SMS3DS_SampReport(const char* why);  // prof_3ds.cpp, SAMPLE=1 builds
extern "C" int port_os_stack_report(char* out, int n);  // patch 0029
void GX3DS_SetArena(int on);
void GX3DS_SetRenderThread(int on);
void GX3DS_SetGxThread(int on);
void GX3DS_SetListCopies(int on);
void GX3DS_SetResidentIndicesInPlace(int on);
void GX3DS_SetMergeDuplicates(int on);
void GX3DS_SetReorder(int on);
void GXPC_SetWriteFilter(int on);
extern int GXPC_CullOff;  // patch 0014: skip off-screen display-list draws
// Demo builds (make DEMO=slide, DEMO=test11): the stage and scenario the game boots into and
// returns to (decomp patch 0008); stage -1 in the normal build.
#ifndef SMS_DEMO_STAGE
#define SMS_DEMO_STAGE -1
#endif
#ifndef SMS_DEMO_SCENARIO
#define SMS_DEMO_SCENARIO 0
#endif
extern "C" int SMS3DS_DemoStage, SMS3DS_DemoScenario;
int SMS3DS_DemoStage = SMS_DEMO_STAGE, SMS3DS_DemoScenario = SMS_DEMO_SCENARIO;
// autorun.txt test_movie = N (0-19, the movie director's table): played in place of the first movie.
extern "C" int SMS3DS_TestMovie;
int SMS3DS_TestMovie = -1;
// settings.txt movie_aspect (0 original, 1 wide, 2 4:3, 3 stretch; decomp patch 3ds-0040), and the
// shape the game's frame is shown at on the top screen.
extern "C" int SMS3DS_MovieAspect;
int SMS3DS_MovieAspect = 3;
static bool s_frame43;
extern "C" double SMS3DS_MovieFrameShape(void) { return s_frame43 ? 4.0 / 3.0 : 400.0 / 240.0; }
// Unattended runs, driven from a computer (as in Azahar): sdmc:/sms/autorun.txt may give
// boot_stage (<stage>-<scenario>: booted into and returned to, as a demo build's; past the title and
// the file select, so no save is loaded: a new game's flags, Delfino Plaza's gates closed), skip_movies
// (on: the movies skipped, as settings.txt's skip_movies), profile_auto (seconds of free play
// before the low touch's run starts by itself; 0 off), profile_auto_quit (on: quit once that run
// is done) and quit_after (seconds of free play before quitting; 0 off). Free play: the stage's
// director in its play state, drawing a scene. It may also give perf_timers and draw_state_check,
// as settings.txt does, gx_detail (on: the GX thread's commands timed, as in profile runs),
// gx_zones (on: the GX and render threads' zones sampled, in a GX_ZONES=1 build), status_screen (off: the
// bottom screen not redrawn) and profile_steps (gpu: the profile run's windows are the GPU's
// ceilings; reverts: parts of this build put back as before, one window each; cache: the frame's
// cache work three ways; fixed: the GPU's fixed work by part; gpusplit: the GPU's time by part (#210);
// trades: quality trade-offs' ceilings).
static int s_profAuto, s_profAutoQuit, s_quitAfter, s_timelineAt, s_timelineFrames;
// profile_each_stage = on: the profile_auto run starts again in each stage (a stage_tour ranking
// each stage's game-logic objects, #191), not only once.
static bool s_profEachStage;
// autorun.txt profile_auto_full = on: profile_auto starts the whole profile run (its CPU part samples
// the game thread by function in a SAMPLE=1 build) rather than the low touch's run.
static int s_profAutoFull;
// autorun.txt buttons = <seconds>:<keys>[:<hold seconds>],... (keys A B X Y L R ZL ZR START SELECT
// UP DOWN LEFT RIGHT, the Circle Pad pushed all the way SUP SDOWN SLEFT SRIGHT, the C-stick CUP CDOWN
// CLEFT CRIGHT, joined by '+'): those held for 0.25 s (or the hold given) from that many seconds
// after launch (pad_3ds.c, pad3ds_script). shots = <seconds>,...: the frame drawn then saved as sdmc:/sms/shot-<tenths of a
// second>.ppm (pica_draw.c).
struct ScriptPress {
	float at, hold;
	u32 keys;
};
static ScriptPress s_press[64];
static int s_nPress;
static float s_shotAt[64];
// autorun.txt play_shots: shots at those game frames of free play (shot-<9000 + frame>.ppm), again
// for each stage of a stage_tour (the n-th stage after the first adds n * 100000 to the name).
static int s_playShot[64], s_nPlayShot, s_playShotNext;
static bool s_census;  // autorun.txt arena_census = on: the arena census once a stage (#278)
extern "C" void SMS3DS_ArenaCensus(unsigned area);
extern "C" void GX3DS_TexPathReset(void);  // platform/3ds/census_3ds.cpp
static uint32_t s_playFrame0;  // the free play's first frame on the current stage
static int s_playShotStage;     // stages before this one in the run: shot-<stage * 100000 + 9000 + frame>
static int s_nShot, s_shotNext;
static float s_newStageAt[16];  // autorun.txt new_stage_at = <seconds>,...: the renderer told a new stage loads (testing)
static int s_nNewStage, s_newStageNext;
// autorun.txt wipes = <seconds>:<wipe>,...: the game's fader asked for that screen wipe then (testing
// the wipes, hx_wiper.c: 1 iris open, 2 iris close, 3/4 corner circles, 5/6 mosaic, 7/8 spiral,
// 9/10 sweep, 11 door, 13 game over). TApplication's mFader is at 0x34 on the ARM build too.
static float s_wipeAt[16];
static int s_wipeNo[16], s_nWipe, s_wipeNext;
class TSMSFader {
public:
	void startWipe(unsigned long wipe, float rate, float delay);
};
static float s_memTestAt = -1.0f;  // autorun.txt mem_test = <seconds>: the heap run out then (the reserve's path, testing)
static float s_cpuPathAt = -1.0f;  // autorun.txt cpu_path_at = <seconds>: the CPU vertex path from then on (comparing the paths)
static float s_j3dOffAt = -1.0f;  // autorun.txt native_j3d_off_at = <seconds>: native J3D off from then on (comparing the paths)
extern "C" void GX3DS_SetTraceRect(float x0, float y0, float x1, float y1);  // gx3ds_backend.cpp
static float s_coloursAt[2] = {-1.0f, -1.0f};  // autorun.txt colours_at = <seconds>:<mode>,<seconds>:<mode> (colour modes: 1 flat, 2 opaque, 3 no alpha test)
static int s_coloursMode[2];
static float s_cullOffAt = -1.0f;  // autorun.txt cull_off_at = <seconds>: off-screen display lists drawn from then on
extern "C" void GXPC_SetNativeJ3DMode(int mode);  // gx_api.cpp: native J3D's mode, its buffers kept
extern "C" void GXPC_SetVertPak(int on);          // gx3ds_vertpak.cpp: serve recorded lists from verts.pak
extern "C" void GXPC_SetVertPakCheck(int on);     // gx3ds_vertpak.cpp: check recorded lists vs verts.pak
extern "C" void GX3DS_SetModelPak(int mode);      // gx3ds_modelpak.cpp: models.pak combiners (0 off, 1 on, 2 check)
extern "C" int SMS3DS_Native2D;                 // gx_api.cpp (sms-pc-port patch 0081): native 2D draws, 1 unless native_2d = off
static float s_traceAt = -1.0f;  // autorun.txt trace_at = <seconds>: that frame's GX commands traced (sdmc:/sms/trace-N.txt)
// autorun.txt teleport = <seconds>:<x>,<y>,<z>[,<degrees>];...: Mario put at that point (and turned to
// face that way, in degrees as the bottom screen shows them) in the first frame of play from that many
// seconds after launch on, in order (no spaces, as every value). The bottom screen and the log's [mar]
// lines say where he is.
struct Teleport {
	float at, x, y, z, deg;
	bool facing;
};
static Teleport s_tp[8];
static int s_nTp, s_tpNext;
static volatile int s_tpPending = -1;  // for the game thread's next PADRead (teleport_now); -1: none
static u64 s_launchMs;
extern "C" void pica_request_shot(int id);  // pica_draw.c
static u32 script_keys(const char* s)
{
	static const struct {
		const char* name;
		u32 key;
	} kKeys[] = {{"A", KEY_A},         {"B", KEY_B},          {"X", KEY_X},         {"Y", KEY_Y},
	             {"L", KEY_L},         {"R", KEY_R},          {"ZL", KEY_ZL},       {"ZR", KEY_ZR},
	             {"START", KEY_START}, {"SELECT", KEY_SELECT},
	             {"UP", KEY_DUP},      {"DOWN", KEY_DDOWN},   {"LEFT", KEY_DLEFT},  {"RIGHT", KEY_DRIGHT},
	             {"SUP", KEY_CPAD_UP}, {"SDOWN", KEY_CPAD_DOWN}, {"SLEFT", KEY_CPAD_LEFT}, {"SRIGHT", KEY_CPAD_RIGHT},
	             {"CUP", KEY_CSTICK_UP}, {"CDOWN", KEY_CSTICK_DOWN}, {"CLEFT", KEY_CSTICK_LEFT}, {"CRIGHT", KEY_CSTICK_RIGHT}};
	u32 keys = 0;
	while (*s) {
		size_t n = strcspn(s, "+");
		for (const auto& k : kKeys)
			if (strlen(k.name) == n && strncmp(s, k.name, n) == 0) keys |= k.key;
		s += n;
		if (*s == '+') s++;
	}
	return keys;
}
static bool s_statusDraw = true;  // autorun.txt status_screen = off: the bottom screen not redrawn
// settings.txt (or autorun.txt) debug_input = on: the touch screen's and the launch holds'
// debug and test modes (main). Off by default, so that a player's touch or held button changes nothing.
static bool s_debugInput;
extern "C" void SMS3DS_MapTouch(int down, int px, int py);  // mapview_3ds.cpp
extern "C" void SMS3DS_MapInit(void);
// settings.txt touch_screen (the settings panel's Touch Screen). Off: in the stages the bottom screen
// is left dark, its backlight off: no map, no HUD (drawn on the top screen, as the GameCube's), no
// touch. The title and the file select keep it, for the settings panel. s_bottomOff: in effect now.
static bool s_touchScreen = true, s_bottomOff, s_titleSeen, s_hudBottomCfg;
static bool s_bottomOffNow(void) { return s_bottomOff; }
extern "C" void GX3DS_SetBottomOff(int off);  // gx3ds_backend.cpp
extern "C" int SMS3DS_TouchScreenOn(void) { return s_touchScreen; }  // mapview_3ds.cpp: no map loaded while off
static void bottom_screen_update(unsigned stage, unsigned state)
{
	if (stage == 15 || state == 5) s_titleSeen = true;  // (the boot's credits come before both: never dark)
	const bool off = !s_touchScreen && s_titleSeen && stage != 15 && s_hudBottomCfg;
	if (off == s_bottomOff) return;
	s_bottomOff = off;
	GX3DS_SetBottomOff(off);
	if (R_SUCCEEDED(gspLcdInit())) {
		if (off) GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
		else GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
		gspLcdExit();
	}
	fprintf(stderr, "[3ds] touch screen: %s (touch_screen)\n", off ? "off, the bottom screen dark, the HUD on the top screen" : "on");
}
// Tapping FLUDD's tank on the bottom screen presses X (settings.txt touch_fludd; needs hud_screen = bottom).
static bool s_touchFludd;
// For the HUD (decomp patch 3ds-0054): FLUDD's X prompt is left out while tapping the tank is on.
extern "C" int SMS3DS_TouchFludd(void) { return s_touchFludd && !s_bottomOffNow(); }
// The health meter kept in its corner, never hidden (#127, decomp patch 3ds-0058; settings.txt
// health_meter = always, the default, with the HUD on the bottom screen).
static bool s_healthAlways;
extern "C" int SMS3DS_HealthAlways(void) { return s_healthAlways && !s_bottomOffNow(); }
// A movie's skip button on the bottom screen (#124, decomp patch 3ds-0056): its draws counted in
// [0], its box in touch-screen pixels in [1..4]. A tap in it presses A, which skips.
extern "C" volatile int SMS3DS_SkipBox[5];
volatile int SMS3DS_SkipBox[5];
extern "C" int SMS3DS_TimelineOn, SMS3DS_ProfOn;  // prof_3ds.cpp: the frame timeline (autorun.txt timeline)
extern "C" void SMS3DS_TimelineStart(int frames);
extern "C" void SMS3DS_TimelineReport(void);
// autorun.txt game_thread_core (profiling in Azahar, whose debugger stub reads fresh registers only
// for the threads of its later cores): the game thread made on that core with threadCreate (as
// libctru makes pthreads: priority 0x3F) instead of pthread_create's core 0. -1: as normal.
static int s_gameCore = -1;
extern "C" int pica_gx_core;  // pica_draw.c: the GX thread's core (autorun.txt gx_thread_core, profiling)
extern "C" unsigned SMS3DS_ProfRunsDone;  // prof_3ds.cpp: profile runs finished so far
void pica_request_stop(void);
void GX3DS_SetVerboseLog(int on);
void GX3DS_SetSkipTev(unsigned id, unsigned to);  // gx3ds_backend.cpp: autorun.txt skip_tev (debugging)
void GX3DS_SetFourTexDrop(int which);  // gx3ds_backend.cpp: autorun.txt tev4_drop (testing)
void GX3DS_NewStage(void);  // gx3ds_backend.cpp: a new stage loads (the renderer's caches of the last go)
void GX3DS_StageClear(void);  // gx3ds_backend.cpp: the same, done and waited for (SMS3DS_StageClear)
extern volatile uint64_t GX3DS_MainBusyTicks;  // gx3ds_backend.cpp: the [perf] "status screen" share

// Every thread's time in fopen, fread, fwrite and fclose, and the bytes moved (the Makefile's
// --wrap): the disc image, the memory card, the packs. fclose writes what is still buffered and
// opening on the SD card is slow, so a save's whole time shows. Read by the renderer's
// long_frame_ms lines (#83).
extern "C" {
volatile uint64_t SMS3DS_IoTicks, SMS3DS_IoBytes;
size_t __real_fread(void* p, size_t size, size_t n, FILE* f);
size_t __real_fwrite(const void* p, size_t size, size_t n, FILE* f);
size_t __wrap_fread(void* p, size_t size, size_t n, FILE* f) {
	const uint64_t t0 = svcGetSystemTick();
	const size_t got = __real_fread(p, size, n, f);
	__atomic_add_fetch(&SMS3DS_IoTicks, svcGetSystemTick() - t0, __ATOMIC_RELAXED);
	__atomic_add_fetch(&SMS3DS_IoBytes, uint64_t(got) * size, __ATOMIC_RELAXED);
	return got;
}
FILE* __real_fopen(const char* path, const char* mode);
int __real_fclose(FILE* f);
FILE* __wrap_fopen(const char* path, const char* mode) {
	const uint64_t t0 = svcGetSystemTick();
	FILE* f = __real_fopen(path, mode);
	__atomic_add_fetch(&SMS3DS_IoTicks, svcGetSystemTick() - t0, __ATOMIC_RELAXED);
	return f;
}
int __wrap_fclose(FILE* f) {
	const uint64_t t0 = svcGetSystemTick();
	const int r = __real_fclose(f);
	__atomic_add_fetch(&SMS3DS_IoTicks, svcGetSystemTick() - t0, __ATOMIC_RELAXED);
	return r;
}
size_t __wrap_fwrite(const void* p, size_t size, size_t n, FILE* f) {
	const uint64_t t0 = svcGetSystemTick();
	const size_t put = __real_fwrite(p, size, n, f);
	__atomic_add_fetch(&SMS3DS_IoTicks, svcGetSystemTick() - t0, __ATOMIC_RELAXED);
	__atomic_add_fetch(&SMS3DS_IoBytes, uint64_t(put) * size, __ATOMIC_RELAXED);
	return put;
}
}
int GX3DS_GetGpuTransform(void);
void GX3DS_GetPathStats(uint32_t out[2]);
void GX3DS_GetTexStats(uint32_t out[3]);
}
void SMS_main(void);  // the decomp's main(), renamed by port_compat.h (C++ linkage)

#define DISC_PATH "sdmc:/sms/GMSE01.iso"
#define SMS_DIR   "sdmc:/sms"
#define LOG_PATH  SMS_DIR "/log.txt"

static volatile int g_phase;  // 0 not started, 1 port_init, 2 SMS_main, 3 SMS_main returned

// --- scene probe ----------------------------------------------------------------------
// Reads the game's TApplication (System/Application.hpp) by offset, since this file is not
// built with the decomp's headers. Offsets checked with static_assert against the ARM build:
// mDirector 0x04, mAppState 0x08, mCurrArea 0x0E, mNextArea 0x12, mMovie 0x18; a
// TGameSequence is {u8 stage, u8 scenario, u16 flag}.
extern unsigned char gpApplication[];
// THPPlayer (libs/THPPlayer): state 0xA4, internalState 0xA5, playFlag 0xA6, curVideoNumber
// 0xF0, curAudioNumber 0xF4 (offsets from the ARM build). state 3 = played, 5 = stopped/error.
extern "C" unsigned char ActivePlayer[];
extern "C" uint32_t THPPlayerGetTotalFrame(void);
// TMarDirector (System/MarDirector.hpp): mState u8 at 0x64, TCardLoad* at 0x70; TCardLoad
// (GC2D/CardLoad.hpp): ints at 0x10, 0x14, 0x18. Checked with static_assert on the ARM build.
extern unsigned char _ZTV12TMarDirector[];
// The emulated OS scheduler (sms-pc-port platform/os/os_thread.cpp) and OSThread fields
// (dolphin/os/OSThread.h; offsets checked on the ARM build): state u16 0x2C8, suspend s32
// 0x2CC, priority s32 0x2D0, queue (thread queue it waits on) 0x2DC, mutex (waited on) 0x2F0.
extern "C" int port_os_thread_list(void** out, int max);
extern "C" void* __gCurrentThread;

// Writes every emulated thread to the log: resolve the addresses with nm on sms3ds.elf
// (global OSThreads, message queues and mutexes have symbols).
static void flush_log(void);

static void dump_os_threads(const char* why)
{
	void* list[48];
	int n = port_os_thread_list(list, 48);
	fprintf(stderr, "[threads] %s: %d emulated threads, current %08lx\n", why, n,
	        (unsigned long)(uintptr_t)__gCurrentThread);
	for (int i = 0; i < n && i < 48; i++) {
		const unsigned char* t = (const unsigned char*)list[i];
		uint16_t state;
		int32_t suspend, prio;
		uint32_t queue, mutex;
		memcpy(&state, t + 0x2C8, 2);
		memcpy(&suspend, t + 0x2CC, 4);
		memcpy(&prio, t + 0x2D0, 4);
		memcpy(&queue, t + 0x2DC, 4);
		memcpy(&mutex, t + 0x2F0, 4);
		const char* st = state == 1 ? "ready" : state == 2 ? "running" : state == 4 ? "waiting" : state == 8 ? "exited" : "?";
		fprintf(stderr, "[threads]   %08lx prio %2ld %-7s suspend %ld queue %08lx mutex %08lx\n",
		        (unsigned long)(uintptr_t)t, (long)prio, st, (long)suspend, (unsigned long)queue,
		        (unsigned long)mutex);
	}
}

static const char* app_state_name(unsigned s)
{
	static const char* const names[] = {"WAIT", "DEFAULT", "BOOT", "NLOGO", "DONE",
	                                    "GAMEPLAY", "MOVIE", "QUIT", "TITLE", "MENU"};
	return s < sizeof names / sizeof names[0] ? names[s] : "?";
}

struct SceneState {
	unsigned state, curr_stage, curr_scen, next_stage, next_scen, movie;
	uintptr_t director, director_vtbl;
	unsigned thp_state, thp_internal, thp_play;  // compared for changes; frame counters are not
	int mar_state;                               // TMarDirector::mState, -1 for other directors
	uintptr_t cardload;
	int cl10, cl14, cl18;
};

static void read_thp_frames(int32_t* video, int32_t* audio)
{
	memcpy(video, ActivePlayer + 0xF0, sizeof *video);
	memcpy(audio, ActivePlayer + 0xF4, sizeof *audio);
}

// The probe reads the game's objects from the main thread while the game changes them (a stage
// load frees and builds its directors), so it follows a pointer only into mapped memory: the
// regular heap (MEM1 and the game's heaps) or the program image. A stale TCardLoad pointer
// (0x7a060) followed while Pianta Village loaded faulted the main thread (crash dump 37).
extern "C" u32 __ctru_heap, __ctru_heap_size;
extern "C" char __start__[], __end__[];
static bool probe_readable(uintptr_t p, size_t n)
{
	const uintptr_t heap = __ctru_heap, image = (uintptr_t)__start__;
	return p + n >= p && ((p >= heap && p + n <= heap + __ctru_heap_size) || (p >= image && p + n <= (uintptr_t)__end__));
}

static SceneState read_scene()
{
	const unsigned char* a = gpApplication;
	SceneState s;
	uintptr_t dir;
	memcpy(&dir, a + 0x04, sizeof dir);
	s.director      = dir;
	s.director_vtbl = dir && probe_readable(dir, 4) ? *(const uintptr_t*)dir : 0;  // resolve with nm to get the class
	s.state         = a[0x08];
	s.curr_stage    = a[0x0E];
	s.curr_scen     = a[0x0F];
	s.next_stage    = a[0x12];
	s.next_scen     = a[0x13];
	memcpy(&s.movie, a + 0x18, sizeof s.movie);
	s.thp_state    = ActivePlayer[0xA4];
	s.thp_internal = ActivePlayer[0xA5];
	s.thp_play     = ActivePlayer[0xA6];
	s.mar_state = -1;
	s.cardload = 0;
	s.cl10 = s.cl14 = s.cl18 = 0;
	if (dir && s.director_vtbl == (uintptr_t)(_ZTV12TMarDirector + 8) && probe_readable(dir, 0x74)) {
		const unsigned char* d = (const unsigned char*)dir;
		s.mar_state = d[0x64];
		memcpy(&s.cardload, d + 0x70, sizeof s.cardload);
		if (s.cardload && probe_readable(s.cardload, 0x1C)) {
			memcpy(&s.cl10, (const unsigned char*)s.cardload + 0x10, 4);
			memcpy(&s.cl14, (const unsigned char*)s.cardload + 0x14, 4);
			memcpy(&s.cl18, (const unsigned char*)s.cardload + 0x18, 4);
		}
	}
	return s;
}

// The game's (MarioAccess.cpp): TMario::mPosition and TMario::mFaceAngle.y (0x10000 a turn), set as
// Mario is made and stale between stages: read only while a stage's director is up.
extern float* gpMarioPos;
extern s16* gpMarioAngleY;
extern "C" int SMS3DS_MapSpots(float* xyz, u8* kind, int max);  // decomp patch 3ds-0079 (Item.cpp): the map's markers
extern "C" void SMS3DS_MapMarkers(const float* xyz, const u8* kind, int n);  // mapview_3ds.cpp
extern "C" int SMS3DS_MapGoop(float* geo, int* dims, const unsigned char** bytes, unsigned* degree, int max);
extern "C" void SMS3DS_MapGoopSet(const float* geo, const int* dims, const u8* const* bytes, const unsigned* degree, int n);  // mapview_3ds.cpp
extern "C" int SMS3DS_MapMovers(const float* placed, const char (*model)[32], int n, float* out);  // decomp patch 3ds-0079: the movers, live
extern "C" int SMS3DS_MapMoverPlaces(float* xz, char (*model)[32], int max);                 // mapview_3ds.cpp
extern "C" void SMS3DS_MapMoversLive(const float* live, int n);            // mapview_3ds.cpp
static bool mario_where(float* p, int* deg)
{
	if (!gpMarioPos || !probe_readable((uintptr_t)gpMarioPos, 12) || !gpMarioAngleY ||
	    !probe_readable((uintptr_t)gpMarioAngleY, 2))
		return false;
	memcpy(p, gpMarioPos, 12);
	*deg = int((u16)*gpMarioAngleY * 360u >> 16);
	return true;
}

// The stage's warm-up (#111; decomp patch 3ds-0055, MarDirectorDirect.cpp; settings.txt stage_warmup):
// a stage's first frames after loading are the port's first sight of everything in view (textures
// converted and uploaded, display lists cached) and come slowly, hundreds of milliseconds each. They
// are kept off the top screen, which keeps the transition's cover, from the stage's first frame
// until two frames in a row come in under 80 ms (a New 3DS plays at 30 to 50), or 5 s at most. The
// game runs as ever: a frame is a tick or two however long it takes, so the opening loses a few.
// Its first two frames also draw the whole stage (#170: SMS3DS_DrawAll, decomp patch 3ds-0063), so
// what the camera turns to later (Bianco Hills' flyover, say) has been met already and does not hitch.
static bool s_warmupOn = true;
extern "C" volatile int SMS3DS_DrawAll;
volatile int SMS3DS_DrawAll;
static int s_warm;  // 0 off, 1 the stage's first frame, 2 timing
static u64 s_warmStart, s_warmLast;
static int s_warmFrames, s_warmCalm, s_warmCullWas;
static uint32_t s_warmFrom;
extern "C" uint32_t GX3DS_GameFrameRecording(void);
extern "C" void GX3DS_HideFrames(uint32_t from, uint32_t to);
extern "C" void SMS3DS_AudioHold(int on);
extern "C" void SMS3DS_StageReady(void)
{
	if (!s_warmupOn) return;
	s_warm = 1;
	s_warmFrom = GX3DS_GameFrameRecording();
	GX3DS_HideFrames(s_warmFrom, 0xFFFFFFFFu);
	SMS3DS_AudioHold(1);
	s_warmStart = svcGetSystemTick();
	s_warmFrames = s_warmCalm = 0;
	SMS3DS_DrawAll = 2;  // this frame and the next
	// The port's own off-screen culling too, until the warm-up ends (the GX and render threads draw a
	// frame or two behind this one): a run is first uploaded to the vertex arena when first drawn.
	s_warmCullWas = GXPC_CullOff;
	GXPC_CullOff = 1;
}
extern "C" void SMS3DS_MapMario(const float* p, int deg);  // mapview_3ds.cpp
extern "C" void SMS3DS_MapEarly(const float* p);  // mapview_3ds.cpp
extern "C" void SMS3DS_MapFade(u32 rgb, int cover, u32 appRgb);  // mapview_3ds.cpp
extern "C" void pica_set_bottom_skip(int on);                // pica_draw.c
extern "C" int SMS3DS_ScreenFade(u32* rgb, u32* appRgb);               // decomp patch 3ds-0076
// settings.txt cull_move (#195, lossy, off by default: Bianco Hills 1's Shine stopped in the air
// with it and far_move on): an actor the game has
// culled (off screen, so neither posed nor drawn) and more than cull_move_dist units from Mario
// moves every other frame, with a doubled step (decomp patch 3ds-0082), in free play only. Each
// actor alternates by its own moves (cull_turn). Its own timers and states advance once for two frames.
static bool s_cullMove;
static float s_cullMoveDist2 = 3000.f * 3000.f;
// settings.txt far_move (#195 D14, lossy, off by default, as cull_move): the same for actors on
// screen (not culled) more than far_move_dist units from Mario.
static bool s_farMove;
static float s_farMoveDist2 = 3000.f * 3000.f;
static u32 s_farSeen[4], s_farSkipped;  // (visible actors past 1000, 2000, 3000, 5000 units)
static u32 s_cullFrame;
// settings.txt cull_far and cull_far_objects (#195 C9, lossy, 1 by default while they are tried): the
// far distance past which the game culls actors (neither posed nor drawn), times this; cull_far for
// enemies, NPCs and other actors, cull_far_objects for map objects (decomp patch 3ds-0083). Bosses
// keep their own. Below 1: distant actors vanish sooner.
static float s_cullFar = 1.f, s_cullFarObjects = 1.f;
extern "C" float SMS3DS_CullFar(int kind) { return kind == 2 ? s_cullFarObjects : s_cullFar; }
static bool s_cullFreePlay;  // (free play only: in an intro or a cutscene the camera is not near Mario)
// Each actor's own turn: the one it took at its last move (1 doubled: the next is left out). By its
// own moves, not the frame's parity: an actor moved only every other frame (some are) would else get
// the same turn each time and stop (a goop ball frozen in mid-air, Bianco Hills' intro, 22 Dec).
// judged: s_cullFrame + 1 when this frame's move found it culled and far (what cull_sound, cull_clock
// and cull_shadow then leave out, SMS3DS_CullSkip); clock: its clock's turn.
struct CullTurn { const void* actor; u8 doubled, clock; u32 judged; };
static CullTurn s_cullTurn[2048];
static CullTurn* cull_entry(const void* actor, bool add)
{
	const uint32_t h = uint32_t(uintptr_t(actor) >> 4);
	for (uint32_t i = 0; i < 8; i++) {
		CullTurn& e = s_cullTurn[(h + i) & 2047];
		if (e.actor == actor) return &e;
		if (!e.actor) {
			if (!add) return nullptr;
			e.actor = actor;
			return &e;
		}
	}
	if (!add) return nullptr;
	CullTurn& e = s_cullTurn[h & 2047];  // (full here: this slot taken over)
	e = CullTurn{actor, 0, 0, 0};
	return &e;
}
static int cull_turn(CullTurn* e)
{
	e->doubled = !e->doubled;
	return e->doubled ? 2 : 1;
}
// settings.txt cull_sound, cull_clock, cull_shadow (#195 B, lossy, off by default with the rest of
// #195's settings since Bianco Hills 1's Shine stopped in the air; each gained little): an actor
// culled and more than cull_move_dist from Mario (as cull_move judges it, whether or not cull_move is on) plays no animation sounds, advances its animation clock on every other frame
// only (its animations at half speed while out of sight), or asks for no shadow (decomp patch 3ds-0082).
static bool s_cullSound, s_cullClock, s_cullShadow;
static u32 s_cullSkips[4];
extern "C" int SMS3DS_CullSkip(const void* actor, int what)
{
	if (!(what == 1 ? s_cullSound : what == 2 ? s_cullClock : s_cullShadow)) return 0;
	CullTurn* e = cull_entry(actor, false);
	if (!e || e->judged != s_cullFrame + 1) return 0;
	if (what == 2) {
		e->clock = !e->clock;
		if (!e->clock) return 0;
	}
	s_cullSkips[what]++;
	return 1;
}
static u32 s_cullSeen, s_cullNever, s_cullCulled, s_cullSkipped, s_cullDoubled, s_cullFrames;
// liveFlag: the actor's live flags (0x4 culled, 0x100 the game checks it for culling). radius: its
// entry radius; the distance is to its edge (a boss or a big platform is near where any of it is).
// moving_collision: it carries collision something can stand on (its own collision manager, or a map
// object's hasMapCollision: Bowser's bath and platforms, a lift): always every frame, or what rides it jumps with it (22 Dec, Bowser's fight).
extern "C" int SMS3DS_CullMove(const void* actor, const float* pos, const float* mario, u32 liveFlag, float radius,
                               int moving_collision)
{
	s_cullSeen++;
	if (!(liveFlag & 0x100)) s_cullNever++;
	if (liveFlag & 0x4) s_cullCulled++;
	// radius 0: no size to judge its edge by, and some such actors are big (Bowser's bath, which keeps
	// its collision in a list of its own that neither check sees: Mario fell through it, 22 Dec).
	if (!mario || !s_cullFreePlay || moving_collision || radius <= 0.f) return 0;
	const float dx = pos[0] - mario[0], dy = pos[1] - mario[1], dz = pos[2] - mario[2];
	float d2 = dx * dx + dy * dy + dz * dz;
	{  // (to the edge: the distance less the radius, none if within it)
		const float d = __builtin_sqrtf(d2) - radius;
		d2 = d > 0.f ? d * d : 0.f;
	}
	if (!(liveFlag & 0x4)) {  // on screen (or never culled)
		s_farSeen[0] += d2 > 1000.f * 1000.f, s_farSeen[1] += d2 > 2000.f * 2000.f;
		s_farSeen[2] += d2 > 3000.f * 3000.f, s_farSeen[3] += d2 > 5000.f * 5000.f;
		if (!s_farMove || d2 < s_farMoveDist2) return 0;
		CullTurn* e = cull_entry(actor, true);
		const int how = cull_turn(e);
		if (how == 1) s_farSkipped++;
		return how;
	}
	if (d2 < s_cullMoveDist2 || !(s_cullMove || s_cullSound || s_cullClock || s_cullShadow)) return 0;
	CullTurn* e = cull_entry(actor, true);
	e->judged = s_cullFrame + 1;
	if (!s_cullMove) return 0;
	const int how = cull_turn(e);
	if (how == 1) return s_cullSkipped++, 1;
	return s_cullDoubled++, 2;
}

// settings.txt far_pose (#195 D13, lossy, off by default): an actor on screen more
// than far_pose_dist units from Mario (to its edge) is posed (its animation and skeleton calculated)
// on every other frame, its last pose kept between; its view and draw still every frame (decomp patch
// 3ds-0082). Left alone as far_move leaves them: outside free play, with collision, with no size.
static bool s_farPose;
static float s_farPoseDist2 = 3000.f * 3000.f;
static u32 s_farPoseSeen, s_farPoseSkipped;
static struct { const void* actor; u8 skipped; } s_poseTurn[2048];
extern "C" int SMS3DS_FarPose(const void* actor, const float* pos, const float* mario, u32 liveFlag, float radius,
                              int moving_collision)
{
	(void)liveFlag;
	s_farPoseSeen++;
	if (!s_farPose || !mario || !s_cullFreePlay || moving_collision || radius <= 0.f) return 0;
	const float dx = pos[0] - mario[0], dy = pos[1] - mario[1], dz = pos[2] - mario[2];
	const float d = __builtin_sqrtf(dx * dx + dy * dy + dz * dz) - radius;
	if (d * d < s_farPoseDist2 || d <= 0.f) return 0;
	const uint32_t h = uint32_t(uintptr_t(actor) >> 4);
	for (uint32_t i = 0; i < 8; i++) {  // (its own turns, by its own poses: as cull_turn)
		auto& e = s_poseTurn[(h + i) & 2047];
		if (e.actor == actor || !e.actor) {
			e.actor = actor;
			e.skipped = !e.skipped;
			if (e.skipped) s_farPoseSkipped++;
			return e.skipped;
		}
	}
	return 0;
}

// autorun.txt mem_low = on: each area's lowest points, sampled every 10 frames, printed when the area
// changes: the game heap's free space and its largest block (SMS3DS_GameHeapFree), linear memory free,
// and the host heap's most in use. What MEM1 could give back, and where memory runs short.
extern "C" void SMS3DS_GameHeapFree(long* total, long* largest);  // census_3ds.cpp
static bool s_memLow;
static unsigned s_mlArea = ~0u, s_mlFrames;
static long s_mlHeapMin, s_mlBlockMin;
static size_t s_mlLinMin, s_mlHostMax;
// The area's lows so far, printed (at an area change, and when a stage_tour ends: its last area).
static void memLowReport()
{
	if (s_mlArea != ~0u && s_mlFrames)
		fprintf(stderr, "[memlow] area %u-%u (%u frames): game heap free at least %ld KB, its largest block at least %ld KB | "
		        "linear free at least %lu KB | host heap in use at most %lu KB\n", s_mlArea >> 8, s_mlArea & 0xFF, s_mlFrames,
		        s_mlHeapMin >> 10, s_mlBlockMin >> 10, (unsigned long)(s_mlLinMin >> 10), (unsigned long)(s_mlHostMax >> 10));
	s_mlFrames = 0;
}
static void memLowFrame()
{
	static unsigned s_n;
	if (++s_n % 10) return;
	const SceneState sc = read_scene();
	const unsigned area = sc.curr_stage << 8 | sc.curr_scen;
	unsigned& s_area = s_mlArea;
	unsigned& s_frames = s_mlFrames;
	long& s_heapMin = s_mlHeapMin;
	long& s_blockMin = s_mlBlockMin;
	size_t& s_linMin = s_mlLinMin;
	size_t& s_hostMax = s_mlHostMax;
	if (area != s_area) {
		memLowReport();
		s_area = area, s_frames = 0;
		s_heapMin = s_blockMin = 0x7FFFFFFF, s_linMin = ~size_t(0), s_hostMax = 0;
	}
	s_frames += 10;
	long total, largest;
	SMS3DS_GameHeapFree(&total, &largest);
	if (total >= 0 && total < s_heapMin) s_heapMin = total;
	if (largest >= 0 && largest < s_blockMin) s_blockMin = largest;
	const size_t lin = linearSpaceFree();
	if (lin < s_linMin) s_linMin = lin;
	const struct mallinfo mi = mallinfo();
	if (size_t(mi.uordblks) > s_hostMax) s_hostMax = size_t(mi.uordblks);
}

extern "C" void SMS3DS_StageFrame(void)
{
	if (s_memLow) memLowFrame();
	if (++s_cullFrames >= 300) {
		fprintf(stderr, "[3ds] cull_move: %.1f actor moves a frame (%.1f never culled), %.1f culled, %.1f left out, %.1f doubled\n",
		        double(s_cullSeen) / s_cullFrames, double(s_cullNever) / s_cullFrames, double(s_cullCulled) / s_cullFrames, double(s_cullSkipped) / s_cullFrames,
		        double(s_cullDoubled) / s_cullFrames);
		fprintf(stderr, "[3ds] far_move: on screen past 1000/2000/3000/5000 units from Mario: %.1f/%.1f/%.1f/%.1f a frame, %.1f left out\n",
		        double(s_farSeen[0]) / s_cullFrames, double(s_farSeen[1]) / s_cullFrames, double(s_farSeen[2]) / s_cullFrames,
		        double(s_farSeen[3]) / s_cullFrames, double(s_farSkipped) / s_cullFrames);
		s_farSeen[0] = s_farSeen[1] = s_farSeen[2] = s_farSeen[3] = s_farSkipped = 0;
		if (s_cullSound || s_cullClock || s_cullShadow)
			fprintf(stderr, "[3ds] culled and far, left out a frame: %.1f animation sounds, %.1f clock steps, %.1f shadows\n",
			        double(s_cullSkips[1]) / s_cullFrames, double(s_cullSkips[2]) / s_cullFrames, double(s_cullSkips[3]) / s_cullFrames);
		s_cullSkips[1] = s_cullSkips[2] = s_cullSkips[3] = 0;
		fprintf(stderr, "[3ds] far_pose: %.1f actors posed a frame, %.1f left out\n", double(s_farPoseSeen) / s_cullFrames,
		        double(s_farPoseSkipped) / s_cullFrames);
		s_farPoseSeen = s_farPoseSkipped = 0;
		s_cullSeen = s_cullNever = s_cullCulled = s_cullSkipped = s_cullDoubled = s_cullFrames = 0;
	}
	s_cullFrame++;
	{
		const bool free = read_scene().mar_state == 4;
		if (free != s_cullFreePlay) memset(s_cullTurn, 0, sizeof s_cullTurn), memset(s_poseTurn, 0, sizeof s_poseTurn);  // (stage changes pass through)
		s_cullFreePlay = free;
	}
	{  // Mario, for the bottom screen's map: only in free play (none in a stage's opening or a cutscene)
		float p[3];
		int deg;
		bottom_screen_update(read_scene().curr_stage, read_scene().state);
		if (s_bottomOff) {
		} else if (read_scene().mar_state == 4 && mario_where(p, &deg)) {
			SMS3DS_MapMario(p, deg);
			static float spots[3 * 256];  // the marked objects (shines, coins, nozzles, fruit, eggs)
			static u8 kinds[256];
			SMS3DS_MapMarkers(spots, kinds, SMS3DS_MapSpots(spots, kinds, 256));
			static float goopGeo[4 * 16];  // the flat goop layers (decomp patch 3ds-0080)
			static int goopDims[7 * 16];
			static const u8* goopBytes[3 * 16];
			static unsigned goopDegree[16];
			SMS3DS_MapGoopSet(goopGeo, goopDims, goopBytes, goopDegree, SMS3DS_MapGoop(goopGeo, goopDims, goopBytes, goopDegree, 16));
			static float moverXz[2 * 256], moverLive[7 * 256];  // the moving objects the map draws (up to 256: Pianta Village lists 135)
			static char moverModel[256][32];
			const int nm = SMS3DS_MapMoverPlaces(moverXz, moverModel, 256);
			SMS3DS_MapMoversLive(moverLive, SMS3DS_MapMovers(moverXz, moverModel, nm, moverLive));
		} else if (read_scene().state == 5 && mario_where(p, &deg)) {
			// the stage's opening: where he starts, so the map reads its first screen before free play
			// rather than in its first frames, beside the stage's own reads (#250)
			SMS3DS_MapEarly(p);
		}
		// and the screen's fade, which the map follows (once shown, it stays through a pause, a save
		// dialog or a cutscene, and fades as the top screen does)
		u32 rgb = 0, appRgb = 0;
		const int cover = SMS3DS_ScreenFade(&rgb, &appRgb);
		SMS3DS_MapFade(rgb, cover, appRgb);
	}
	if (SMS3DS_DrawAll && s_warm == 2) SMS3DS_DrawAll--;
	if (!s_warm) return;
	const u64 now = svcGetSystemTick();
	if (s_warm == 1) {  // (the frame the stage was set up in: its clock starts at the next)
		s_warm = 2, s_warmLast = now;
		return;
	}
	const double ms = (double)(now - s_warmLast) * 1000.0 / SYSCLOCK_ARM11;
	const double total = (double)(now - s_warmStart) * 1000.0 / SYSCLOCK_ARM11;
	s_warmLast = now;
	s_warmFrames++;
	s_warmCalm = ms < 80.0 ? s_warmCalm + 1 : 0;
	if (s_warmCalm < 2 && total < 5000.0) return;
	GX3DS_HideFrames(s_warmFrom, GX3DS_GameFrameRecording() - 1);  // (this frame on, shown)
	SMS3DS_AudioHold(0);
	GXPC_CullOff = s_warmCullWas;
	fprintf(stderr, "[3ds] stage warm-up: %d frames hidden, %.0f ms (%s)\n", s_warmFrames + 1, total,
	        s_warmCalm >= 2 ? "settled" : "the most allowed");
	s_warm = 0;
}

// On the game thread at its PADRead (pad3ds_frame_hook), before the frame's game code moves Mario:
// the teleport the main thread posted.
static void teleport_now()
{
	const int i = s_tpPending;
	if (i < 0) return;
	s_tpPending = -1;
	const Teleport& t = s_tp[i];
	float p[3];
	int deg;
	if (!mario_where(p, &deg)) return;
	gpMarioPos[0] = t.x;
	gpMarioPos[1] = t.y;
	gpMarioPos[2] = t.z;
	if (t.facing) *gpMarioAngleY = (s16)(u16)(int)(t.deg * (65536.0f / 360.0f) + (t.deg < 0 ? -0.5f : 0.5f));
	fprintf(stderr, "[3ds] autorun: Mario put at %.0f, %.0f, %.0f (from %.0f, %.0f, %.0f), facing %d\n", t.x, t.y,
	        t.z, p[0], p[1], p[2], t.facing ? int(t.deg) : deg);
}

// Logs once a second, and at once whenever the state, area, movie or director changes.
// frames and batches are GX3DS_GetStats totals; draws/frame is over the time since the last line.
// autorun.txt flags_on = <flag>,...: those game flags kept set (testing: Delfino Plaza's gates
// open without a save that has them, flags 0x10385 to 0x10387; TModelGate::loadAfter).
class TFlagManager {
public:
	static TFlagManager* smInstance;
	void setBool(bool value, u32 flag);
};
static u32 s_flagsOn[16];
static int s_nFlagsOn;
// autorun.txt boot_once = on: boot_stage only for the boot, so a test can leave the stage (an exit
// or a death goes where the game sends it, as in a hand-played session) rather than back to it.
static bool s_bootOnce;
// autorun.txt stage_tour = <stage>-<episode>:<frames>,...: a tour that runs by itself. The first
// is boot_stage's; once each has had that many game frames of free play, the next is warped to
// directly (decomp patch 3ds-0045, as the game's own stage changes), and after the last the game
// quits. Frames, not seconds: the same amount of play whatever the speed.
static int s_tour[16][3], s_nTour;
static bool s_recording, s_replay;  // input_record / input_replay (pad_3ds.c)
extern "C" volatile int SMS3DS_WarpStage, SMS3DS_WarpEpisode;
volatile int SMS3DS_WarpStage = -1, SMS3DS_WarpEpisode;

// The stage clear (decomp patch 3ds-0077): the game thread, in TApplication::proc, between freeing the
// stage it leaves (its heap's freeAll) and loading the next: the renderer's caches of the stage left
// behind are emptied then, before the next stage allocates anything, instead of when log_scene sees
// the new area a few frames into its load (#222: the next stage's big blocks found the heap in holes).
// log_scene's own GX3DS_NewStage is then left out for that area.
static volatile int s_clearedArea = -1;  // stage << 8 | scenario the clear was for (-1: none pending)
#if defined(SMS3DS_HEAPMAP)
extern "C" void SMS3DS_HeapMapWalk(uint32_t frame, const char* why);
#endif
extern "C" void SMS3DS_SmallStats(uint32_t* inUse, uint32_t* peak, uint32_t* pages, uint32_t* pagesBack, uint32_t* fallbacks,
                                  uint32_t* fallbackBytes);
extern "C" uint32_t SMS3DS_SmallRegionKB(void);  // smallheap_3ds.cpp
static void SMS3DS_MemReserveRetake(void);  // below: the out-of-heap reserve
extern "C" void SMS3DS_AudioStageClear(void);  // audio_3ds.cpp: its ADPCM checkpoints (#216)
extern "C" void SMS3DS_ShineListClear(void);  // decomp patch 3ds-0079: the map's shines
extern "C" void SMS3DS_StageClear(int stage, int scenario)
{
	const struct mallinfo m0 = mallinfo();
	GX3DS_StageClear();
	SMS3DS_AudioStageClear();
	SMS3DS_ShineListClear();
	SMS3DS_MapGoopSet(nullptr, nullptr, nullptr, nullptr, 0);  // (the goop layers go with the stage)
	SMS3DS_MapMoversLive(nullptr, 0);                          // (and its movers)
	SMS3DS_MemReserveRetake();
	const struct mallinfo m1 = mallinfo();
	s_clearedArea = (stage & 0xFF) << 8 | (scenario & 0xFF);
	fprintf(stderr, "[3ds] stage clear before %d-%d: heap %lu -> %lu KB in use, arena %lu KB, %lu KB free in it\n", stage, scenario,
	        (unsigned long)m0.uordblks >> 10, (unsigned long)m1.uordblks >> 10, (unsigned long)m1.arena >> 10,
	        (unsigned long)m1.fordblks >> 10);
#if !defined(SMS3DS_HEAPCHECK)
	uint32_t su, sp, spg, spb, sf, sfb;
	SMS3DS_SmallStats(&su, &sp, &spg, &spb, &sf, &sfb);
	fprintf(stderr, "[3ds] small blocks' region (%lu KB): %lu KB in blocks, %lu KB at most, %lu pages of %lu given to sizes "
	        "(%lu emptied and given back so far), %lu requests found it full (%lu KB)\n", (unsigned long)SMS3DS_SmallRegionKB(),
	        (unsigned long)su >> 10, (unsigned long)sp >> 10, (unsigned long)spg, (unsigned long)SMS3DS_SmallRegionKB() / 4,
	        (unsigned long)spb, (unsigned long)sf, (unsigned long)sfb >> 10);
#endif
#if defined(SMS3DS_HEAPMAP)
	SMS3DS_HeapMapWalk(0, "after the stage clear");
#endif
}

static void log_scene(uint32_t frames, uint32_t batches)
{
	if (TFlagManager* fm = TFlagManager::smInstance)
		for (int i = 0; i < s_nFlagsOn; i++) fm->setBool(true, s_flagsOn[i]);
	static uint32_t last_frames, last_batches;
	static SceneState last;
	static bool have_last;
	static u64 last_ms;
	SceneState s = read_scene();
	u64 now      = osGetTime();
	bool changed = !have_last || memcmp(&s, &last, sizeof s) != 0;
	// Another stage or scenario: a new stage loads, and the display lists cached for the last one
	// go (the stages left behind filled the heap: crash dump 41).
	if (have_last && (s.curr_stage != last.curr_stage || s.curr_scen != last.curr_scen)) {
		if (s_clearedArea == int(s.curr_stage << 8 | s.curr_scen)) s_clearedArea = -1;  // done by the stage clear
		else GX3DS_NewStage();
	}
	if (s_bootOnce && s.state == 5 && s.curr_stage == (unsigned)SMS3DS_DemoStage) {
		SMS3DS_DemoStage = -1;
		s_bootOnce = false;
		fprintf(stderr, "[3ds] boot_once: the boot stage reached; scene changes go where the game sends them\n");
	}
	if (!changed && now - last_ms < 1000)
		return;
	fprintf(stderr,
	        "[scene] f=%lu %sstate=%u(%s) area=%u-%u next=%u-%u movie=%u director=%08lx vtbl=%08lx\n",
	        (unsigned long)frames, changed ? "CHANGED " : "", s.state, app_state_name(s.state),
	        s.curr_stage, s.curr_scen, s.next_stage, s.next_scen, s.movie, (unsigned long)s.director,
	        (unsigned long)s.director_vtbl);
	// A stage whose setup never finishes sits in TMarDirector state 0: dump the threads after
	// 8 seconds of that, then every 30.
	static int state0_secs;
	if (s.mar_state == 0) {
		state0_secs++;
		if (state0_secs == 8 || (state0_secs > 8 && state0_secs % 30 == 8)) {
			SMS3DS_SampReport("stage setup not finished after 8 s");
			flush_log();
			dump_os_threads("stage setup not finished after 8 s");
		}
	} else {
		state0_secs = 0;
	}
	uint32_t df = frames - last_frames, db = batches - last_batches;
	last_frames = frames;
	last_batches = batches;
	if (s.mar_state >= 0) {
		float p[3];
		int deg;
		char at[48] = "";
		if (mario_where(p, &deg)) snprintf(at, sizeof at, " mario=%.0f,%.0f,%.0f,%d", p[0], p[1], p[2], deg);
		fprintf(stderr, "[mar] state=%d cardload=%08lx cl=%d,%d,%d draws/frame=%lu%s\n", s.mar_state,
		        (unsigned long)s.cardload, s.cl10, s.cl14, s.cl18, (unsigned long)(df ? db / df : 0), at);
	}
	if (s.thp_state || s.thp_internal || s.thp_play) {
		int32_t video, audio;
		read_thp_frames(&video, &audio);
		fprintf(stderr, "[thp] state=%u internal=%u play=%u video=%ld/%lu audio=%ld\n", s.thp_state,
		        s.thp_internal, s.thp_play, (long)video, (unsigned long)THPPlayerGetTotalFrame(),
		        (long)audio);
	}
	last      = s;
	have_last = true;
	last_ms   = now;
}

// No new frame for 5 s: says where the renderer is on the game thread and dumps the emulated
// threads, once, then every 30 s while it lasts. Batches still rising means the game is drawing
// but never presents; C3D_FrameBegin means the GPU never finished the last frame.
static void check_stall(uint32_t frames, uint32_t batches)
{
	static uint32_t last_frames = ~0u;
	static u64 since;
	static int reports;
	// Milliseconds from the system tick: osGetTime follows the clock, which steps back now and
	// then, and a step back read as a stall of billions of seconds (17 Oct log, frame 4588).
	u64 now = svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000);
	if (frames != last_frames) {
		if (reports)
			fprintf(stderr, "[stall] frames moving again at %lu, after %.1f s\n", (unsigned long)frames, double(now - since) / 1000.0);
		last_frames = frames;
		since = now;
		reports = 0;
		return;
	}
	u64 secs = (now - since) / 1000;
	if (secs < 5 || (reports && secs < 5 + 30u * (u64)reports)) return;
	reports++;
	fprintf(stderr, "[stall] no frame for %lu s at frame %lu: renderer %s, %lu draws this frame, %lu batches total, %s transform\n",
	        (unsigned long)secs, (unsigned long)frames, pica_where(), (unsigned long)pica_frame_draws(),
	        (unsigned long)batches, GX3DS_GetGpuTransform() ? "GPU" : "CPU");
	fprintf(stderr, "[stall]   %s\n", pica_queue_state());
	SMS3DS_SampReport("no frame for 5 s");  // sampling builds: the game thread's calls
	{
		char st[1024];
		if (port_os_stack_report(st, sizeof st)) fprintf(stderr, "[stall]   emulated threads' stacks (KB):%s\n", st);
	}
	flush_log();
	dump_os_threads("no frame for 5 s");
	flush_log();
	printf("\x1b[29;0Hstalled: %.30s", pica_where());
}

// The log's SD writes, on a thread of their own. stderr goes to the "log:" device, a 256 KB ring in
// memory, and log_writer moves the ring to sdmc:/sms/log.txt and commits it once a second. Written
// by the threads that logged, through stderr's lock, a slow SD card held every thread that logged
// meanwhile, the game thread too, for seconds (issue #1: 5.8 s once in Delfino Plaza, 1.4-3 s in
// 13 more windows of 5 s). Full, the ring drops what does not fit (counted in the log).
static FILE* s_logFile;  // the SD file: log_drain's alone
static char s_logRing[256 << 10];
static uint32_t s_logHead, s_logTail, s_logDropped;  // ring positions, counting from the start
static LightLock s_logRingLock, s_logFileLock;
static LightEvent s_logWake;
static bool s_logRingOn, s_logWriterOn;
static volatile bool s_logInPlace;  // quitting: flush_log writes on the caller's thread, and waits
// autorun.txt log_card_delay_ms: each of the writer's commits takes that much longer, as on a slow SD
// card (testing; issue #2's card held v0.1.1's loggers 5-7 s at a time, every 8-17 s).
static uint32_t s_logCardDelayMs;
static uint32_t s_logSlowWrites, s_logSlowestMs;  // commits over a second, and the longest

static ssize_t log_write(struct _reent*, void*, const char* p, size_t n)
{
	LightLock_Lock(&s_logRingLock);
	const uint32_t room = sizeof s_logRing - (s_logHead - s_logTail);
	const uint32_t k = n < room ? (uint32_t)n : room;
	for (uint32_t done = 0; done < k;) {
		const uint32_t at = (s_logHead + done) % sizeof s_logRing;
		const uint32_t run = k - done < sizeof s_logRing - at ? k - done : sizeof s_logRing - at;
		memcpy(s_logRing + at, p + done, run);
		done += run;
	}
	s_logHead += k;
	s_logDropped += (uint32_t)n - k;
	const bool half = s_logHead - s_logTail > sizeof s_logRing / 2;
	LightLock_Unlock(&s_logRingLock);
	if (half && s_logWriterOn) LightEvent_Signal(&s_logWake);
	return (ssize_t)n;
}

// The ring into the file, in order (the file's lock held throughout), then committed.
static void log_drain(void)
{
	static char chunk[16 << 10];
	static uint32_t saidDropped;
	LightLock_Lock(&s_logFileLock);
	const u64 t0 = svcGetSystemTick();
	uint32_t bytes = 0;
	for (;;) {
		LightLock_Lock(&s_logRingLock);
		uint32_t n = s_logHead - s_logTail;
		if (n > sizeof chunk) n = sizeof chunk;
		for (uint32_t done = 0; done < n;) {
			const uint32_t at = (s_logTail + done) % sizeof s_logRing;
			const uint32_t run = n - done < sizeof s_logRing - at ? n - done : sizeof s_logRing - at;
			memcpy(chunk + done, s_logRing + at, run);
			done += run;
		}
		s_logTail += n;
		const uint32_t dropped = s_logDropped;
		LightLock_Unlock(&s_logRingLock);
		if (s_logFile && n) fwrite(chunk, 1, n, s_logFile);
		bytes += n;
		if (s_logFile && dropped != saidDropped) {
			fprintf(s_logFile, "[log] %lu bytes of the log lost so far: the SD card fell behind\n", (unsigned long)dropped);
			saidDropped = dropped;
		}
		if (!n) break;
	}
	if (s_logFile) {
		fflush(s_logFile);
		fsync(fileno(s_logFile));
		if (s_logCardDelayMs && !s_logInPlace) svcSleepThread(s_logCardDelayMs * 1000000LL);
		// A slow card said in the log, after the lines it held: this thread alone waited for it.
		const uint32_t ms = uint32_t((svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000));
		if (ms >= 1000) {
			s_logSlowWrites++;
			if (ms > s_logSlowestMs) s_logSlowestMs = ms;
			fprintf(s_logFile, "[log] the SD card took %lu ms for %lu KB of the log (%lu commits over a second so far, the longest %lu ms; the game did not wait)\n",
			        (unsigned long)ms, (unsigned long)(bytes >> 10), (unsigned long)s_logSlowWrites, (unsigned long)s_logSlowestMs);
		}
	}
	LightLock_Unlock(&s_logFileLock);
}

static void log_writer(void*)
{
	for (;;) {
		LightEvent_WaitTimeout(&s_logWake, 1000000000LL);
		if (sms3ds_ending) sms3ds_park();
		if (!s_logInPlace) log_drain();
	}
}

// stderr into the ring, the SD file opened and its writer started; without the device, stderr goes
// straight to the file as before.
static void log_start(void)
{
	static devoptab_t dev;
	dev.name = "log";
	dev.structSize = sizeof(int);
	dev.open_r = [](struct _reent*, void*, const char*, int, int) { return 0; };
	dev.close_r = [](struct _reent*, void*) { return 0; };
	dev.write_r = log_write;
	LightLock_Init(&s_logRingLock);
	LightLock_Init(&s_logFileLock);
	LightEvent_Init(&s_logWake, RESET_ONESHOT);
	s_logFile = fopen(LOG_PATH, "w");
	static char fileBuf[32 << 10];
	if (s_logFile) setvbuf(s_logFile, fileBuf, _IOFBF, sizeof fileBuf);
	s_logRingOn = s_logFile && AddDevice(&dev) >= 0 && freopen("log:", "w", stderr);
	if (!s_logRingOn) {
		if (s_logFile) fclose(s_logFile);
		s_logFile = nullptr;
		freopen(LOG_PATH, "w", stderr);
		return;
	}
	// On the main thread's core at its priority: the writer mostly waits on the SD card, and the
	// game thread (lowest priority there) gets the core back as soon as it does.
	s_logWriterOn = threadCreate(log_writer, NULL, 16u << 10, 0x30, -2, true) != NULL;
}

// Commits the log to the SD card. Written data only becomes part of the file when it is flushed
// or closed, so a console turned off without this leaves gaps and stale bytes in log.txt. Hands the
// writing to log_writer; written here, waiting for the card, while quitting or without a writer.
static void flush_log(void)
{
	fflush(stderr);
	if (!s_logRingOn) {
		fsync(fileno(stderr));
	} else if (s_logWriterOn && !s_logInPlace && !sms3ds_ending) {
		LightEvent_Signal(&s_logWake);
	} else {
		log_drain();
	}
}

// sdmc:/sms/settings.txt as first written: the settings that do something on the 3DS, at its
// defaults. sms-pc-port reads the file at start (port_runtime.cpp, load_settings); any other
// sms-pc-port setting can be added by name.
static const char kDefaultSettings[] =
    "# Super Mario Sunshine (3DS) settings: one \"name = value\" a line, read at start.\n"
    "# Lines starting with # are ignored. Delete this file to get the defaults back.\n"
    "\n"
    "# Gameplay frame rate: 30 (the game's own) or 60. At 60 the game's logic runs twice as\n"
    "# often, which the 3DS cannot keep up with.\n"
    "frame_rate = 30\n"
    "\n"
    "# The heat-wave shimmer in sunny places, as the game draws it (on), or left out (off: faster,\n"
    "# saving a screen copy and a full-screen pass each frame there).\n"
    "heat_haze = on\n"
    "\n"
    "# Skip the game's movies: on or off.\n"
    "skip_movies = off\n"
    "\n"
    "# Game audio (docs/audio-3ds.md): on (music and sound effects, mixed by the 3DS's DSP), off (no\n"
    "# sound: a little faster), software (sms-pc-port's software mixer instead, to compare) or silent\n"
    "# (the game's sound driver runs and nothing plays, to measure). on and software need\n"
    "# sdmc:/3ds/dspfirm.cdc (made once by the DSP1 homebrew); without it the game runs without sound.\n"
    "audio = on\n"
    "# [lossy] JAudio updates each voice every N subframes of 2.5 ms: 2 (about half the work, the same\n"
    "# sound to the ear, since the 3DS's DSP takes a voice's state every 4.9 ms anyway) or 1 (the game's).\n"
    "audio_update_interval = 2\n"
    "# Where JAudio's sequencer and voice updates run: game (JAudio's own audio thread, taking turns\n"
    "# with the game thread on its core) or core2 (a thread on core 2, the game's sound code kept apart\n"
    "# from it by a lock, as the GameCube kept them apart by interrupts).\n"
    "# audio_thread = game\n"
    "# Where the goop maps' CPU work runs: core1 (a thread on core 1, the game thread only setting it\n"
    "# up) or game (on the game thread, as the GameCube's CPU ran it).\n"
    "# goop_thread = core1\n"
    "# With audio not off: every N seconds turn to the next of on, software and silent, and log what\n"
    "# each costs ([audio] lines). 0: stay.\n"
    "# audio_cycle = 10\n"
    "\n"
    "# [lossy] Delfino Plaza's Shine shadow: how many of its 5 shells to draw (0: all 5, as the\n"
    "# game). Each costs a pass over the screen or more; the 5 only step the shadow's edge.\n"
    "shine_shadow_shells = 1\n"
    "# [lossy] Actors (enemies, NPCs, objects) far from Mario (over 3000 units) can do less work, each on\n"
    "# for the game's own way: far_move and cull_move move them every other frame with a doubled step\n"
    "# (on screen and off); far_pose poses those on screen every other frame; cull_sound, cull_clock\n"
    "# and cull_shadow give those off screen no animation sounds, half-speed animations and no shadow.\n"
    "# All off: skipping steps broke a scripted Shine (Bianco Hills 1), and each gains little.\n"
    "far_move = off\n"
    "cull_move = off\n"
    "far_pose = off\n"
    "cull_sound = off\n"
    "cull_clock = off\n"
    "cull_shadow = off\n"
    "# The same shadow drawn with fewer passes over the screen: one a shell from inside it, and\n"
    "# from outside with the 3DS's stencil (on), or as the game draws it, four a shell (off).\n"
    "shine_shadow_one_pass = on\n"
    "# [lossy] The screens' pictures in 16 bits a pixel (RGB565: 5, 6 and 5 of red, green and blue)\n"
    "# rather than 24: about 500 KB more VRAM for textures and vertices, and lighter screen copies.\n"
    "# Smooth gradients (the sky) may band a little; 24 for the full colours.\n"
    "screen_bits = 16\n"
    "# With screen_bits = 16: the top screen's picture dithered (a fine grain in place of bands).\n"
    "screen_dither = on\n"
    "\n"
    "# The picture on the top screen: stretched over its width (stretch), at the GameCube's 4:3\n"
    "# with black bars at the sides (4:3), or the 3D view widened to fill the screen without\n"
    "# stretching it (wide, the default: more of the world at the sides; the HUD stays stretched).\n"
    "aspect = wide\n"
    "# The movies' shape: all at the widescreen movies' 1.87:1 (wide), all at 4:3 (4:3), all filling\n"
    "# the whole screen (stretch, the default; a 4:3 movie's baked-in bars are cropped), or each at\n"
    "# its own file's shape (original).\n"
    "# movie_aspect = stretch\n"
    "# The pixels the game draws, at most 512x256. Fewer are less work for the GPU, but less\n"
    "# detail, and screen copies (the water's, FLUDD's) come out coarser. 400x240 (the default) is\n"
    "# 1:1 with the screen with aspect = wide or stretch; 320x240 with aspect = 4:3.\n"
    "render_size = 400x240\n"
    "\n"
    "# Mipmapped textures drawn with their smaller levels, as the GameCube does (all), only the\n"
    "# small ones (small: at most 256x256 with 3 levels or more, a little less memory), or at full\n"
    "# size everywhere (off: shimmers in the distance, and slower).\n"
    "mipmaps = all\n"
    "\n"
    "# [lossy] Large textures kept at half or a quarter size while they are drawn too far away for\n"
    "# the difference to show (auto, the default: frees VRAM, so more textures fit there and the GPU\n"
    "# draws faster), or at full size as the GameCube does (off). Also: mipmapped textures without\n"
    "# their largest level (mips: close-up surfaces lose detail), and large textures without levels\n"
    "# at half size too (all). docs/LOSSY.md lists the defaults that are not exact.\n"
    "texture_reduce = auto\n"
    "\n"
    "# [lossy] Objects so small on screen that they could only be a speck left out, saving the time\n"
    "# each draw costs: the number is their size in pixels from middle to edge (2: about 4 pixels\n"
    "# across; 4 saves more, but pop-in far away can be seen when looked for). 0: none left out.\n"
    "tiny_draws = 2\n"
    "\n"
    "# [lossy] The same for animated objects (characters, enemies), with a smaller size of its own\n"
    "# as a moving thing popping is easier to see (1: about 2 pixels across). 0: none left out.\n"
    "tiny_skinned = 1\n"
    "\n"
    "# [lossy] Grass blades (Pianta Village) kept in video memory and moved each frame by a few\n"
    "# matrices (on: much less work for the processor, positions rounded a fraction of a unit\n"
    "# differently), or sent vertex by vertex every frame as the GameCube does (off).\n"
    "grass_matrices = on\n"
    "\n"
    "# [lossy] The game's compressed textures kept compressed as ETC1 (on: a quarter of the video\n"
    "# memory and of what the GPU reads for them, read from sms/etc1/etc1.pak, made from the disc\n"
    "# ahead), or decoded to 16 bits a texel (off).\n"
    "etc1_textures = on\n"
    "# Textures ETC1 holds badly can stay decoded: those whose encode is under this many dB against\n"
    "# the disc's colours (0: none, all ETC1; 28 keeps 9 of Pianta Village's 64 decoded, about 600 KB\n"
    "# more video memory).\n"
    "etc1_min_quality = 0\n"
    "\n"
    "# The 3D models' vertices the GPU reads most copied into the VRAM the textures leave free (on:\n"
    "# the GPU reads them faster while the processor uses memory, as it always does in play), or\n"
    "# read from main memory only (off). The same picture either way.\n"
    "vertex_vram = on\n"
    "\n"

    "# The HUD's and menus' pictures (not the fonts), made for 640x480: at half size (half, the\n"
    "# default: a quarter of the memory, and smoother at the 3DS's resolution) or as they are (full).\n"
    "hud_textures = half\n"
    "\n"
    "# Where the HUD is drawn: on the bottom screen (bottom, the default: the shines, coins and lives\n"
    "# then stay shown, and the status text there is not), or over the picture on the top screen, as\n"
    "# the GameCube shows it (top).\n"
    "hud_screen = bottom\n"
    "\n"
    "# With the HUD on the bottom screen: all of it redrawn every frame (always, the default) or only\n"
    "# where it changed (changes: less work, but 224 KB less video memory for the stage, slower where\n"
    "# that memory is short, such as Delfino Plaza).\n"
    "hud_redraw = always\n"
    "\n"
    "# Those pictures in 16 bits a texel (rgba4, the default: half the memory of 32, 4-bit colour\n"
    "# steps) or exact (exact: 32 bits where 16 do not hold them).\n"
    "hud_texture_format = rgba4\n"
    "\n"
    "# Textures in 16 bits a texel whatever they hold (on: less memory and more of them in VRAM, with\n"
    "# banding in smooth colours, as the 3DS port drew them before), only the compressed (CMPR) ones\n"
    "# (cmpr, the default: the colours between each block's two are off by at most 4 of 255, the rest\n"
    "# exact, for ~0.2 MB more in Delfino Plaza), or none (off: every texel exact, in 24 or 32 bits\n"
    "# where 16 do not hold it: ~2.4 MB more there).\n"
    "texture_16bit = cmpr\n"
    "\n"
    "# RGB5A3 textures that mix opaque and see-through texels in 16 bits a texel (rgba4, the default:\n"
    "# half the memory; the see-through texels exact, the opaque ones with 16 shades a channel instead\n"
    "# of 32), or exactly in 32 bits (exact).\n"
    "texture_rgb5a3 = rgba4\n"
    "\n"
    "# Textures taken ready-made from the texture pack (sms/etc1/etc1.pak) instead of converted while\n"
    "# the game runs (on, the default; the same texels), or converted here (off).\n"
    "pack_textures = on\n"
    "\n"
    "# Grey textures in 4-bit steps (the game's I4 data and the like) in 4 bits a texel in main memory\n"
    "# (on, the default: every texel exact, half the memory of 8 bits; a copy in GPU memory is 8 bits,\n"
    "# as the GPU breaks down reading 4-bit ones there), or in 8 bits everywhere (off: as fast, more\n"
    "# memory).\n"
    "texture_4bit = on\n"
    "\n"
    "# The game's GX state resets written as precomputed blocks (on), with the same result as its\n"
    "# own calls (off), which cost several ms a frame. Off is for comparing the two.\n"
    "gx_state_blocks = on\n"
    "\n"
    "# Each GX state reset sent to the GX thread as one command with its final values (on), or as\n"
    "# its separate register writes (off). The same registers either way.\n"
    "gx_state_block_ops = on\n"
    "\n"
    "# That command compiled once per block, its values in the order the API keeps them (on), or\n"
    "# worked out entry by entry each time (off). The same registers either way.\n"
    "gx_state_block_compiled = on\n"
    "\n"
    "# The whole linear heap flushed from the CPU caches at each frame's end, as citro3d does (on),\n"
    "# or only the buffers flushed by their own ranges (off: an experiment; the GPU hung at the\n"
    "# first scene change with it off).\n"
    "heap_flush = on\n"
    "\n"
    "# The reset the lights call loads its 8 null textures once (on), or twice as the original (off):\n"
    "# the second set rewrites every register the first set wrote, with the same values.\n"
    "reset_textures_once = on\n"
    "\n"
    "# The state-only display lists the GX thread has cached (materials, vertex formats) replayed as\n"
    "# register words, skipping writes that change nothing (on), or command by command (off). The\n"
    "# same result either way; off is for comparing the two.\n"
    "gx_fast_state_lists = on\n"
    "\n"
    "# J3D models drawn natively (docs/native-j3d.md): their GX calls sent as one op per material and\n"
    "# shape, drawn from what the GX thread compiled (on), the calls as before (off), or both, the\n"
    "# ops checked against what the calls leave (check), or on with the render thread's registers\n"
    "# checked before each native draw (verify), in the draw buffers named. On saves Delfino Plaza's\n"
    "# frame about 2 ms, with the same pixels (verify mode: 0 differences).\n"
    "# native_j3d = on\n"
    "# native_j3d_buffers = MapOpa,StaticMapObj_SunOpa\n"
    "# Native shapes drawn from compiled blocks once they have drawn natively (on), or found and\n"
    "# checked in the display-list cache on every draw (off). The same draws either way.\n"
    "# native_j3d_packages = on\n"
    "\n"
    "# The sea's vertices worked out once per column and row (on), or vertex by vertex as the\n"
    "# original (off). The same vertices, bit for bit; on saves most of its exact sines.\n"
    "sea_precomputed = on\n"
    "\n"
    "# Materials the renderer's stage-by-stage translation gets wrong (NPCs' colours, the Shine\n"
    "# Gate's graffiti, the hot Chain Chomp) compiled through their algebra and checked against the\n"
    "# GameCube's arithmetic (on), or drawn as translated (off).\n"
    "tev_compiler = on\n"
    "\n"
    "# Texture data and display lists nothing reported writing to are hashed again, in case something\n"
    "# did: textures every 120 frames and display lists never (textures; no such write was caught in a\n"
    "# stage tour), both every 120 frames (seldom), or textures every 8 and display lists every 30 as\n"
    "# sms-pc-port does (often: about 400 KB more hashing a frame; it once caught a texture Delfino Plaza\n"
    "# changes when a movie starts, which the write stamps now see).\n"
    "write_check = textures\n"
    "\n"
    "# Indirect texturing: one texture moving another's lookup per pixel, which the 3DS cannot do;\n"
    "# drawn instead by offsetting at the vertices of finely split triangles (on), or left out (off:\n"
    "# faster). Shadow Mario's colours: on (offsets worked out at his vertices on the CPU, the rest of\n"
    "# him drawn by the GPU), split (all of him on the CPU path, triangles split finer) or off:\n"
    "indirect_shadow_mario = on\n"
    "# The heat haze's shimmer (with heat_haze on): on (drawn on the GPU), split (as water, on the\n"
    "# CPU path) or off:\n"
    "indirect_heat_haze = on\n"
    "# How the GPU draws the haze: steps through its shimmer (1-4; fewer blur and double what it\n"
    "# moves, each costs the GPU about 0.8 ms a frame), sharp (on: each step's blend kept short, so\n"
    "# edges stay whole, as on the GameCube), and how far it moves things, in percent of the\n"
    "# GameCube's. With headroom, steps 4, sharp on and warp 50 are the closest to the GameCube that\n"
    "# still looked right on the 3DS's screen (its full warp looks busy there).\n"
    "indirect_heat_haze_steps = 2\n"
    "indirect_heat_haze_sharp = off\n"
    "indirect_heat_haze_warp = 100\n"
    "# Water's ripples (off by default: their draws then take the CPU path, which transforms and\n"
    "# lights their many vertices on the CPU; about 30 ms a frame in Bianco Hills in Azahar). The\n"
    "# warp gates' wobble in Delfino Plaza is drawn either way (4 vertices, cheap):\n"
    "indirect_water = off\n"
    "# How finely the heat haze and water are split for it: pieces of at least this many pixels of\n"
    "# the GameCube's 640x448 screen (4, 8, 16, 32, 64 or 128: smaller is closer to the GameCube and\n"
    "# costs more), and at most this many vertices a frame added by it (past them, offset at the\n"
    "# draws' own vertices only).\n"
    "indirect_heat_haze_piece = 8\n"
    "indirect_heat_haze_vertices = 6000\n"
    "indirect_water_piece = 32\n"
    "indirect_water_vertices = 4000\n"
    "\n"
    "# Draws with projective texgens (lookups of the screen or of a projected texture: shadows, the\n"
    "# sea, Bowser's hot tub) on the GPU path through a second shader (on, the default), or on the\n"
    "# CPU path, which transforms their vertices on the CPU (off). The same picture either way; on,\n"
    "# Bowser's fight ran about 2.5 times as fast in Azahar.\n"
    "gpu_projective = on\n"
    "\n"
    "# The news ticker's glyphs wholly outside its window left out (on), or every glyph of the\n"
    "# message drawn each frame as the original (off). The same pixels: the window's scissor\n"
    "# leaves nothing of a glyph outside it.\n"
    "ticker_clipped = on\n"
    "\n"
    "# The event watcher's lookups of objects by name answered from a cache (on), or each one a\n"
    "# full search of the scene's objects as the original (off). The same answers: the cache\n"
    "# drops them whenever the scene's objects change. verify: each answer checked against a full\n"
    "# search (slower).\n"
    "name_cache = on\n"
    "\n"
    "# The [perf] lines' breakdown of the renderer's time by phase (tex, tev, xform, submit, decode,\n"
    "# batch, append), timed (on) or not (off). It reads the clock thousands of times a frame: about\n"
    "# 2 ms a frame on a New 3DS and far more in Azahar. The frame and the threads' times are always\n"
    "# timed.\n"
    "# perf_timers = off\n"
    "\n"
    "# A [long] line in the log for each frame that takes longer than this many ms, with what that\n"
    "# frame spent its time on (the threads, the GPU, file reads and writes, texture uploads), to find\n"
    "# single hitches the [perf] averages hide. 0 is off.\n"
    "# long_frame_ms = 0\n"
    "\n"
    "# The queue of GX commands from the game thread to the GX thread, in KB (256 to 2048). A bigger\n"
    "# one lets the game run further ahead while the GX thread catches up, using more main memory.\n"
    "# gx_queue_kb = 1024\n"
    "# The queue from the GX thread to the render thread, in KB (1024, 2048, 4096 or 8192). Bigger\n"
    "# helps only if the [perf] lines show the GX thread waiting on a full queue.\n"
    "# render_queue_kb = 1024\n"
    "\n"
    "# Movies. movie_overlap (on): a frame's decoding starts at once, and only its last step, which\n"
    "# writes the picture, waits for the frame before to finish drawing (off: the whole decoding waits).\n"
    "# movie_upload: how each frame's planes become textures: direct (the decoder writes them in\n"
    "# the GPU's layout itself), pad (copied as they are into a larger texture), stretch (resampled\n"
    "# up to the next power of two, as before) or half (lossy: resampled down to the power of two\n"
    "# below, some rows and columns left out).\n"
    "# movie_decode = half [lossy] (with direct): each frame decoded at half its size, about the size\n"
    "# the movies are drawn at on the top screen, and drawn bilinear: full speed, and a little softer.\n"
    "# full decodes them at their own size (docs/LOSSY.md).\n"
    "# movie_overlap = on\n"
    "# movie_upload = direct\n"
    "# movie_decode = half\n"
    "\n"
    "# The port's debug and test controls (on): touching the screen (the top half shows the frame's\n"
    "# copies on the top screen; the bottom half traces a frame, switches between the GPU and CPU\n"
    "# vertex paths or starts a profile run) and buttons held at launch (test modes, named in the\n"
    "# log). Off: the port's only own control is START + SELECT (quit).\n"
    "debug_input = off\n"
    "\n"
    "# The R button as a soft press (soft: FLUDD sprays while Mario moves) or a hard one (hard: Mario\n"
    "# stops to aim, as the GameCube's R pushed all the way).\n"
    "r_press = hard\n"
    "\n"
    "# ZR: always the soft press (soft), or whichever press R is not (opposite: hard when r_press is\n"
    "# soft).\n"
    "zr_press = soft\n"
    "\n"
    "# The Circle Pad's (stick_deadzone) and the C-stick's (cstick_deadzone) dead zone, out of about 156\n"
    "# to the edge: within it a stick reads centred, for pads that don't rest exactly in the middle.\n"
    "# Raise it if Mario drifts or the camera creeps; 0: none.\n"
    "stick_deadzone = 15\n"
    "cstick_deadzone = 15\n"
    "\n"
    "# How sensitive the sticks are, 0 to 100: higher, a small push counts for more (100: any push is a\n"
    "# full one, so Mario runs at once); lower, more travel before Mario runs (0: only a full push\n"
    "# counts). 70 is how the port answered before this setting.\n"
    "stick_sensitivity = 50\n"
    "cstick_sensitivity = 70\n"
    "\n"
    "# The camera (C-stick): off, horizontal, vertical or both inverted. Off: pushing right turns right\n"
    "# and pushing up looks up. Horizontal is the GameCube game's.\n"
    "invert_camera = horizontal\n"
    "\n"
    "# Aiming (the Circle Pad with R held and the spray nozzle on, in first person and on the coaster):\n"
    "# off, horizontal, vertical or both inverted. Off: pushing right aims right and pushing up aims up.\n"
    "# Vertical is the GameCube game's.\n"
    "invert_aim = vertical\n"
    "\n"
    "# A stage's first frames, slow while everything in view is seen for the first time, spent with the\n"
    "# stage frozen before its opening starts (on/off).\n"
    "stage_warmup = on\n"
    "\n"
    "# Tapping FLUDD's tank on the bottom screen switches nozzles, as X does (on/off; with the HUD on\n"
    "# the bottom screen).\n"
    "touch_fludd = on\n"
    "\n"
    "# The touch screen (on/off). off: in the stages the bottom screen is left dark (no map, no HUD,\n"
    "# no touch), and the HUD is drawn on the top screen as the GameCube drew it; the title and the\n"
    "# file select keep it, for the settings panel there.\n"
    "touch_screen = on\n"
    "\n"
    "# The health meter: always shown in its corner (always), or only while Mario is hurt, as on the\n"
    "# GameCube (hurt). With the HUD on the bottom screen.\n"
    "health_meter = always\n"
    "\n"
    "# Aiming with the gyroscope, in first person and with R held: turning the console turns the aim\n"
    "# (on/off), as far as the console turns times the sensitivity, side to side (_h) and up and down\n"
    "# (_v); 1.0 is one to one.\n"
    "gyro = on\n"
    "gyro_sensitivity_h = 0.7\n"
    "gyro_sensitivity_v = 0.67\n"
    "# Turns slower than this, in degrees a second, count as the console held still (the sensor's\n"
    "# noise); raise it if the aim creeps, lower it for finer aiming.\n"
    "gyro_deadzone = 1.0\n"
    "\n"
    "# What touching the bottom right of the bottom screen low down runs (debug_input = on): the game\n"
    "# thread's steps (steps) or the game thread by object (objects). Higher up it starts the whole\n"
    "# profile run.\n"
    "profile_low_touch = steps\n";

// Mipmapped textures with their mip levels: 2 all, 1 the small ones, 0 none (GX3DS_SetMips;
// settings.txt mipmaps).
#ifndef SMS3DS_MIPS_DEFAULT
#define SMS3DS_MIPS_DEFAULT 2
#endif
extern "C" void GX3DS_SetMips(int mode);
// settings.txt texture_reduce: auto (the default, lossy: docs/LOSSY.md), off, mips (mipmapped
// textures without level 0) or all (also large 3D textures without levels at half size);
// gx3ds_backend.cpp.
extern "C" void GX3DS_SetTextureReduce(int mode);
extern "C" void GX3DS_SetTinyDraws(float px);
extern "C" void GX3DS_SetEtc1(int on);  // gx3ds_backend.cpp: settings.txt etc1_textures
extern "C" void GX3DS_SetEtc1MinQuality(int db);  // and etc1_min_quality
extern "C" void GX3DS_SetEtc1Now(int on);  // gx3ds_backend.cpp: autorun.txt etc1_now
extern "C" void GX3DS_SetTinySkinned(float px);
extern "C" void pica_set_vertex_vram(int on);  // settings.txt vertex_vram (pica_draw.c)
extern "C" void pica_set_screen_vram(int on);  // settings.txt screen_vram (pica_draw.c, #210)
extern "C" void pica_set_screen_copy_one(int on);  // settings.txt screen_copy (pica_draw.c, #219)
extern "C" void pica_set_screen_bits(int bits);  // settings.txt screen_bits (pica_draw.c)
extern "C" void pica_set_screen_dither(int on);  // settings.txt screen_dither (pica_draw.c)
extern "C" void GX3DS_SetHudTextures(int half, int rgba4);  // gx3ds_backend.cpp: settings.txt hud_textures, hud_texture_format
extern "C" void GX3DS_SetHudScreen(int bottom);
// #169: the disc files the game opens, so the texture pack can read their textures ahead
// (gx3ds_backend.cpp's GX3DS_PackPrefetch). Linked with --wrap (Makefile).
extern "C" void GX3DS_PackPrefetch(const char* path);
extern "C" void GX3DS_VertPrefetch(const char* path);  // gx3ds_vertpak.cpp: read this file's vertex group
extern "C" int __real_DVDConvertPathToEntrynum(char* path);
extern "C" int __wrap_DVDConvertPathToEntrynum(char* path) {
	GX3DS_PackPrefetch(path);
	GX3DS_VertPrefetch(path);
	return __real_DVDConvertPathToEntrynum(path);
}
extern "C" int __real_DVDOpen(char* name, void* fi);
extern "C" int __wrap_DVDOpen(char* name, void* fi) {
	GX3DS_PackPrefetch(name);
	GX3DS_VertPrefetch(name);
	return __real_DVDOpen(name, fi);
}  // gx3ds_backend.cpp: settings.txt hud_screen
extern "C" void GX3DS_SetStereo(int on);          // gx3ds_backend.cpp: settings.txt stereo
extern "C" void GX3DS_SetHudRedraw(int always);  // gx3ds_backend.cpp: settings.txt hud_redraw
extern "C" void GX3DS_SetTex4(int on);   // gx3ds_backend.cpp: settings.txt texture_4bit
extern "C" void GX3DS_SetChunkCull(int on);  // gx3ds_backend.cpp: autorun.txt chunk_cull
extern "C" void GX3DS_SetSpatialOrder(int on);  // gx3ds_backend.cpp: autorun.txt triangle_order
extern "C" void GX3DS_SetTex16(int on);  // gx3ds_backend.cpp: settings.txt texture_16bit
extern "C" void GX3DS_SetRgb5a3(int rgba4);  // gx3ds_backend.cpp: settings.txt texture_rgb5a3
extern "C" void GX3DS_SetPackTextures(int mode);  // settings.txt pack_textures
extern "C" void GX3DS_SetEtcDirect(int on);  // settings.txt etc1_direct (#278)
static bool s_arenaStrip = true;  // settings.txt arena_strip (#278, not in settings.txt): decomp patch 3ds-0088
extern "C" int SMS3DS_ArenaStripOn(void) { return s_arenaStrip; }
extern "C" int GX3DS_PackSettingsMatch(void);
extern "C" void GX3DS_SetTevCompiler(int on);  // gx3ds_backend.cpp: settings.txt tev_compiler
// gx3ds_backend.cpp: settings.txt indirect_shadow_mario, indirect_heat_haze, indirect_water,
// indirect_water_piece, indirect_water_vertices
extern "C" void GX3DS_SetIndirect(int shadowMario, int heatHaze, int water);
extern "C" void GX3DS_SetHaze(int steps, int warpPercent, int sharp);
// sms-pc-port (patch 0055): settings.txt write_check, how often unreported writes are looked for.
extern "C" void GXPC_SetRecheckFrames(uint32_t textures, uint32_t lists);
extern "C" void GX3DS_SetIndirectSplit(int kind, int piecePx, int maxVertices);  // kind 1 heat haze, 2 water
extern "C" int pica_set_projective_shader(int on);  // pica_draw.c: settings.txt gpu_projective
extern "C" int pica_gx_projective(void);           // ... its shader loaded
// The game's GX state resets as precomputed blocks (sms-pc-port patch 0031; settings.txt gx_state_blocks).
#ifndef SMS3DS_STATE_BLOCKS_DEFAULT
#define SMS3DS_STATE_BLOCKS_DEFAULT 1
#endif
extern "C" void GXPC_SetStateBlocks(int on);
// Cached state-only display lists replayed as register words (sms-pc-port patch 0033; settings.txt
// gx_fast_state_lists).
#ifndef SMS3DS_FAST_STATE_LISTS_DEFAULT
#define SMS3DS_FAST_STATE_LISTS_DEFAULT 1
#endif
extern "C" void GXPC_SetFastStateLists(int on);
// J3D drawn natively (decomp patch 3ds-0020, sms-pc-port patch 0035; settings.txt native_j3d,
// native_j3d_buffers): 0 off, 1 on, 2 check, 3 verify (on, the render side's registers checked).
#ifndef SMS3DS_NATIVE_J3D_DEFAULT
#define SMS3DS_NATIVE_J3D_DEFAULT 1
#endif
// The draw buffers (less "DrawBuf ", '_' for a space): the static ones TDrawBufObj draws.
#define SMS3DS_NATIVE_J3D_BUFFERS \
	"MapOpa,MapXlu,StaticMapObj_SunOpa,StaticMapObj_ShadowOpa,StaticMapObj_SunXlu,StaticMapObj_ShadowXlu," \
	"Mirror_Opa,Mirror_Xlu,Sky_Opa,Sky_Xlu,AfterIndirect_Xlu,ChrOpa,ChrXlu,AfterIndirect_Xlu"
extern "C" void GXPC_SetNativeJ3D(int mode, const char* buffers);
extern "C" void GXPC_SetDirectJ3D(const char* buffers);  // #301: buffers drawn by direct records
// #301: the draw buffers whose materials go to the render thread as direct records (forwarded by
// the GX thread, compiled on the render thread). settings.txt direct_j3d_buffers ("" for none).
#define SMS3DS_DIRECT_J3D_BUFFERS "MapOpa,StaticMapObj_SunOpa,ChrOpa,MapXlu,Sky_Opa,Sky_Xlu,Mirror_Opa,Mirror_Xlu,StaticMapObj_SunXlu,StaticMapObj_ShadowOpa,StaticMapObj_ShadowXlu,ChrXlu,AfterIndirect_Xlu"
extern "C" int GX3DS_MatCompMode;  // #301: compiled materials (settings.txt material_compiled = on, off, check)
extern "C" int GXPC_J3DPackages;  // patch 0037: native shapes from compiled blocks (settings.txt native_j3d_packages)
extern "C" int GXPC_DlRefillOn;   // patch 0061: lists whose arrays alone change refilled (settings.txt list_refill)
extern "C" int SMS3DS_WaveMode;    // decomp patch 3ds-0022: the sea precomputed (settings.txt sea_precomputed)
extern "C" void GXPC_SetStateBlockOps(int mode);  // patch 0038: state resets as one command (gx_state_block_ops)
extern "C" int SMS3DS_ResetTexOnce;  // decomp patch 3ds-0024: the lights' reset loads its textures once
extern "C" int SMS3DS_TelopClip;     // decomp patch 3ds-0026: the ticker's glyphs outside its window left out
extern "C" int SMS3DS_NameCache;     // decomp patch 3ds-0029: the event watcher's name lookups cached
extern "C" int SMS3DS_RankCheck;     // decomp patch 3ds-0031: the scene sound's reused distances checked
extern "C" void GX3DS_StartZoneSampler(void);  // gx3ds_backend.cpp: autorun.txt gx_zones
extern "C" void SMS3DS_ProfGpuSteps(void);      // prof_3ds.cpp: autorun.txt profile_steps = gpu
extern "C" void SMS3DS_ProfRevertSteps(void);   // ... profile_steps = reverts
extern "C" void SMS3DS_ProfCacheSteps(void);    // ... profile_steps = cache
extern "C" void SMS3DS_ProfRankSteps(void);     // ... profile_steps = rank
extern "C" void SMS3DS_ProfFixedSteps(void);    // ... profile_steps = fixed
extern "C" void SMS3DS_ProfGpuSplitSteps(void); // ... profile_steps = gpusplit (#210)
extern "C" void SMS3DS_ProfTradeSteps(void);    // ... profile_steps = trades
extern "C" void SMS3DS_ProfLightingSteps(void);  // ... profile_steps = lighting
extern "C" void SMS3DS_ProfGxCostSteps(void);    // ... profile_steps = gxcost
extern "C" void SMS3DS_ProfContentionSteps(void);  // ... profile_steps = contention
extern "C" void SMS3DS_ProfReadbackSteps(void);  // ... profile_steps = readback
extern "C" void GX3DS_SetGxPoll(int on);        // gx3ds_backend.cpp: settings.txt gx_poll
extern "C" void THP3DS_SetOverlap(int on);       // thp_3ds.cpp: settings.txt movie_overlap
extern "C" void GX3DS_SetMovieUpload(int mode);  // gx3ds_backend.cpp: settings.txt movie_upload
extern "C" void GX3DS_SetMovieDecode(int half);  // gx3ds_backend.cpp: settings.txt movie_decode
extern "C" void GX3DS_SetQueueKB(int kb);       // gx3ds_backend.cpp: settings.txt gx_queue_kb
extern "C" void GX3DS_SetRenderQueueKB(int kb); // gx3ds_backend.cpp: settings.txt render_queue_kb
extern "C" void GX3DS_SetPerfTimers(int on);  // gx3ds_backend.cpp: the [perf] breakdown by phase timed
extern "C" void GX3DS_SetLongFrameMs(int ms);  // gx3ds_backend.cpp: [long] lines for frames over ms (#83)
extern "C" void GX3DS_SetDrawStateCheck(int on);  // ... draws taking the last draw's setup checked
extern "C" int GXPC_Detail;  // patch 0027: the GX thread's command timing, as in profile runs
extern "C" void GXPC_SetStateBlockCompiled(int on);  // patch 0039 (gx_state_block_compiled)
extern "C" void pica_set_heap_flush(int on);  // pica_draw.c (heap_flush)
extern "C" void pica_set_render_size(int w, int h);  // pica_draw.c (render_size)
extern "C" void pica_set_aspect_43(int on);          // pica_draw.c (aspect)
extern "C" void SMS3DS_DumpButtonGlyphs(const char* path);  // prompts_3ds.cpp (autorun glyph_dump)
extern "C" void GX3DS_SetShadowMarioGpu(int on);  // gx3ds_backend.cpp (settings.txt indirect_shadow_mario)
extern "C" void SMS3DS_ProfSetLowTouch(int part);  // prof_3ds.cpp (settings.txt profile_low_touch)
// Sound on the 3DS's DSP (platform/3ds/audio_3ds.cpp; settings.txt audio, audio_cycle): 1 on,
// 0 off, 2 software mixer, 3 silent.
#ifndef SMS3DS_AUDIO_DEFAULT
#define SMS3DS_AUDIO_DEFAULT 1
#endif
// Subframes between JAudio's updates of each voice (settings.txt audio_update_interval): the game's
// own, 1, unless settings.txt asks for 2, which halves most of that work in Delfino Plaza (0.5-0.6 ms
// a frame) and sounded the same.
#ifndef SMS3DS_AUDIO_UPDATE_INTERVAL_DEFAULT
#define SMS3DS_AUDIO_UPDATE_INTERVAL_DEFAULT 2
#endif
extern "C" int SMS3DS_AudioInit(int mode, int cycleSeconds);
extern "C" void SMS3DS_AudioBenchFull(int on);
extern "C" void SMS3DS_AudioSetUpdateInterval(int subframes);
extern "C" void SMS3DS_AudioSetThread(int core2);
extern "C" void SMS3DS_SetGoopThread(int on);  // goopjob_3ds.cpp (#292)
extern "C" void SMS3DS_AudioExit(void);

// Delfino Plaza's Shine shadow volume: shells drawn (decomp patch 3ds-0012; 0: all of them, as the
// game draws it).
#ifndef SMS3DS_SHINE_SHELLS_DEFAULT
#define SMS3DS_SHINE_SHELLS_DEFAULT 1  // lossy (docs/LOSSY.md)
#endif
extern "C" {
int SMS3DS_ShineShells = SMS3DS_SHINE_SHELLS_DEFAULT;
// ...drawn with fewer passes over the screen (decomp patch 3ds-0086).
int SMS3DS_ShineOnePass = 1;
extern "C" int SMS3DS_GrassLists;  // decomp patch 3ds-0060 (settings.txt grass_matrices)
int SMS3DS_GrassLists = 1;
}

// The value settings.txt gives `name` (a line "name = value"), into out; false when it gives none.
// Start-up reads about 120 settings, and opening the file on the SD card for each took about 4 s
// in Azahar before the game started. Until SMS_main, each file is read once and kept; after, a
// read goes to the file, which may have changed.
static bool s_settingsCacheOn = true;
struct SettingsFile {
	char path[96];
	char* text;  // NULL: no such file
};
static SettingsFile s_settingsFiles[8];
static int s_nSettingsFiles;

static const char* settings_text(const char* path, bool* cached)
{
	*cached = false;
	if (!s_settingsCacheOn) return NULL;
	for (int i = 0; i < s_nSettingsFiles; i++)
		if (!strcmp(s_settingsFiles[i].path, path)) {
			*cached = true;
			return s_settingsFiles[i].text;
		}
	if (s_nSettingsFiles == 8 || strlen(path) >= sizeof s_settingsFiles[0].path) return NULL;
	SettingsFile& e = s_settingsFiles[s_nSettingsFiles];
	e.text = NULL;
	if (FILE* f = fopen(path, "rb")) {
		fseek(f, 0, SEEK_END);
		const long n = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (n >= 0 && (e.text = (char*)malloc((size_t)n + 1))) e.text[fread(e.text, 1, (size_t)n, f)] = 0;
		fclose(f);
	}
	strcpy(e.path, path);
	s_nSettingsFiles++;
	*cached = true;
	return e.text;
}

// The files kept are dropped (settings_for_run writes the files; SMS_main ends the keeping).
static void settings_cache_drop(bool end)
{
	for (int i = 0; i < s_nSettingsFiles; i++) free(s_settingsFiles[i].text);
	s_nSettingsFiles = 0;
	if (end) s_settingsCacheOn = false;
}

// One line: "name = value"; true and the value in out if it is the setting asked for.
static bool setting_line(const char* line, const char* name, size_t n, char* out, size_t outSize)
{
	const char* p = line;
	while (*p == ' ' || *p == '\t') p++;
	if (strncmp(p, name, n) != 0) return false;
	p += n;
	while (*p == ' ' || *p == '\t') p++;
	if (*p++ != '=') return false;
	while (*p == ' ' || *p == '\t') p++;
	if (!*p || *p == '\n' || *p == '\r' || *p == '#') return false;
	size_t k = 0;
	while (p[k] && p[k] != '\n' && p[k] != '\r' && p[k] != ' ' && p[k] != '\t' && p[k] != '#' && k + 1 < outSize) {
		out[k] = p[k];
		k++;
	}
	out[k] = 0;
	return true;
}

// The settings.txt keys this port reads itself (here, in the GX backend, pica, pad and audio): the PC
// port's reader of the same file (port_runtime.cpp, patch 0065) asks here before calling a key it
// doesn't know unknown, so only misspelt or retired keys are logged (#157). A new 3DS setting goes here.
static const char* const k3dsSettings[] = {
	"audio_cycle", "audio_thread", "goop_thread", "cull_clock", "cull_far", "cull_far_objects", "cull_move", "cull_move_dist", "cull_shadow", "cull_sound", "far_move", "far_move_dist", "far_pose", "far_pose_dist", "audio_update_interval", "debug_input", "draw_state_check",
	"etc1_min_quality", "etc1_textures", "game_memory", "gpu_projective", "grass_matrices",
	"gx_fast_state_lists", "gx_poll", "gx_queue_kb", "gx_state_block_compiled", "gx_state_block_ops",
	"gx_state_blocks", "gyro", "gyro_sensitivity_h", "gyro_sensitivity_v", "gyro_deadzone", "health_meter", "heap_flush",
	"hud_redraw", "hud_screen", "hud_texture_format", "hud_textures", "indirect_heat_haze",
	"indirect_heat_haze_piece", "indirect_heat_haze_sharp", "indirect_heat_haze_vertices",
	"indirect_shadow_mario", "indirect_water", "indirect_water_piece", "indirect_water_vertices",
	"input_record", "list_refill", "long_frame_ms", "mipmaps", "movie_decode", "movie_overlap",
	"movie_upload", "name_cache", "native_j3d", "native_j3d_buffers", "native_j3d_packages", "material_compiled", "direct_j3d_buffers",
	"perf_timers", "profile_low_touch", "r_press", "render_queue_kb", "render_size",
	"reset_textures_once", "screen_bits", "screen_copy", "screen_dither", "screen_vram", "sea_precomputed", "shine_shadow_one_pass", "shine_shadow_shells", "stage_warmup", "stereo",
	"stick_deadzone", "cstick_deadzone", "stick_sensitivity", "cstick_sensitivity", "invert_camera", "invert_aim", "tev_compiler", "texture_16bit", "texture_rgb5a3", "pack_textures", "etc1_direct", "arena_strip", "texture_4bit", "texture_reduce", "ticker_clipped", "models_pak", "native_2d",
	"tiny_draws", "tiny_skinned", "touch_fludd", "touch_screen", "vertex_vram", "write_check", "zr_press"
};
extern "C" int port_platform_setting(const char* name) {
	for (const char* k : k3dsSettings)
		if (!strcmp(k, name)) return 1;
	return 0;
}

static bool setting_value(const char* path, const char* name, char* out, size_t outSize)
{
	const size_t n = strlen(name);
	bool cached;
	const char* text = settings_text(path, &cached);
	if (cached) {
		if (!text) return false;
		for (const char* line = text; *line;) {
			if (setting_line(line, name, n, out, outSize)) return true;
			const char* nl = strchr(line, '\n');
			if (!nl) break;
			line = nl + 1;
		}
		return false;
	}
	FILE* f = fopen(path, "r");
	if (!f) return false;
	char line[256];
	bool found = false;
	while (!found && fgets(line, sizeof line, f)) found = setting_line(line, name, n, out, outSize);
	fclose(f);
	return found;
}

// Where settings are read from: settings.txt, or with an autorun.txt its copy with the run's values
// in (settings_for_run).
static const char* s_settingsPath = SMS_DIR "/settings.txt";

// The name of a "name = value" line (also "# name = ..." when commented is true) into key: false
// when the line is not one.
static bool line_key(const char* line, bool commented, char* key, size_t keySize)
{
	const char* p = line;
	while (*p == ' ' || *p == '\t') p++;
	if (commented && *p == '#') {
		p++;
		while (*p == ' ' || *p == '\t') p++;
	}
	size_t k = 0;
	while (((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_') && k + 1 < keySize) key[k++] = *p++;
	key[k] = 0;
	while (*p == ' ' || *p == '\t') p++;
	return k > 0 && *p == '=';
}
// Whether `key` is a setting: one this port reads itself (k3dsSettings), or one settings.txt or the
// defaults (kDefaultSettings) name, set or commented out.
static bool setting_known(const char* key, const char* settingsText)
{
	char k[48];
	for (const char* known : k3dsSettings)  // (a setting left out of both texts: gx_poll, ...)
		if (strcmp(known, key) == 0) return true;
	const char* texts[2] = {settingsText, kDefaultSettings};
	for (const char* text : texts)
		for (const char* l = text; l && *l;) {
			if (line_key(l, true, k, sizeof k) && strcmp(k, key) == 0) return true;
			const char* nl = strchr(l, '\n');
			l = nl ? nl + 1 : nullptr;
		}
	return false;
}
// The file select screen's settings panel on the bottom screen (#143; drawn and touched in decomp patch
// 3ds-0087, TCardLoad): its entries and their values as the panel shows them (whole numbers). Changes
// wait in the panel until its Save button, which puts them on the pad and the gyroscope and writes
// them to settings.txt.
static int s_invertSeen[2] = {1, 2};  // invert_camera, invert_aim as players see them (0 off .. 3 both)
static volatile uint32_t s_touchNow;  // the stylus: bit 31 down, x << 16 | y in bottom-screen pixels
extern "C" int SMS3DS_TouchNow(int* x, int* y)
{
	const uint32_t t = s_touchNow;
	*x = int(t >> 16 & 0x7FFF), *y = int(t & 0xFFFF);
	return t >> 31;
}
struct PanelEntry {
	const char* key;
	const char* label;
	int kind, lo, hi;  // kind: 0 on/off, 1 a number (a slider), 2 one of the names below
};
static const PanelEntry kPanel[] = {
	{"gyro", "Gyro Aim Assist", 0, 0, 1},
	{"gyro_sensitivity_h", "Gyro Horizontal Sensitivity", 1, 0, 200},  // percent: 70 is 0.70
	{"gyro_sensitivity_v", "Gyro Vertical Sensitivity", 1, 0, 200},
	{"gyro_deadzone", "Gyro Dead Zone", 1, 0, 50},  // tenths of a degree a second: 10 is 1.0
	{"invert_camera", "Invert Camera", 2, 0, 3},
	{"invert_aim", "Invert Aim", 2, 0, 3},
	{"stick_sensitivity", "Circle Pad Sensitivity", 1, 0, 100},
	{"stick_deadzone", "Circle Pad Dead Zone", 1, 0, 100},
	{"cstick_sensitivity", "C-Stick Sensitivity", 1, 0, 100},
	{"cstick_deadzone", "C-Stick Dead Zone", 1, 0, 100},
	{"touch_screen", "Touch Screen", 0, 0, 1},
};
static const char* const kInvertNames[4] = {"off", "horizontal", "vertical", "both"};
static const char* const kInvertShown[4] = {"Off", "Horizontal", "Vertical", "Both"};
static int s_panelShown[sizeof kPanel / sizeof kPanel[0]];  // the panel's values, not yet saved
extern "C" int SMS3DS_PanelCount(void) { return int(sizeof kPanel / sizeof kPanel[0]); }
extern "C" const char* SMS3DS_PanelLabel(int i) { return kPanel[i].label; }
// The settings panel's info line: the version bug reports ask for.
extern "C" const char* SMS3DS_Version(void) { return SMS3DS_VERSION; }
extern "C" void SMS3DS_PanelRange(int i, int* kind, int* lo, int* hi)
{
	*kind = kPanel[i].kind, *lo = kPanel[i].lo, *hi = kPanel[i].hi;
}
// The values in use (on the pad and the gyroscope).
static int panel_live(int i)
{
	switch (i) {
	case 0: return pad3ds_gyro ? 1 : 0;
	case 1: return (int)(pad3ds_gyro_sensitivity_h * 100.0f + 0.5f);
	case 2: return (int)(pad3ds_gyro_sensitivity_v * 100.0f + 0.5f);
	case 3: return (int)(pad3ds_gyro_deadzone * 10.0f + 0.5f);
	case 4: return s_invertSeen[0];
	case 5: return s_invertSeen[1];
	case 6: return pad3ds_stick_sensitivity;
	case 7: return pad3ds_stick_deadzone;
	case 8: return pad3ds_cstick_sensitivity;
	case 9: return pad3ds_cstick_deadzone;
	case 10: return s_touchScreen ? 1 : 0;
	}
	return 0;
}
static void panel_apply(int i, int v)
{
	switch (i) {
	case 0: pad3ds_gyro = v; break;
	case 1: pad3ds_gyro_sensitivity_h = v / 100.0f; break;
	case 2: pad3ds_gyro_sensitivity_v = v / 100.0f; break;
	case 3: pad3ds_gyro_deadzone = v / 10.0f; break;
	case 4: s_invertSeen[0] = v, pad3ds_invert_camera = v ^ 1; break;
	case 5: s_invertSeen[1] = v, pad3ds_invert_aim = v ^ 2; break;
	case 6: pad3ds_stick_sensitivity = v; break;
	case 7: pad3ds_stick_deadzone = v; break;
	case 8: pad3ds_cstick_sensitivity = v; break;
	case 9: pad3ds_cstick_deadzone = v; break;
	case 10: s_touchScreen = v != 0; break;
	}
}
// The panel opened: its values the ones in use (what it showed last time, unsaved, is dropped).
extern "C" void SMS3DS_PanelBegin(void)
{
	for (int k = 0; k < SMS3DS_PanelCount(); k++) s_panelShown[k] = panel_live(k);
}
extern "C" int SMS3DS_PanelGet(int i) { return s_panelShown[i]; }
extern "C" void SMS3DS_PanelSet(int i, int v)
{
	s_panelShown[i] = v < kPanel[i].lo ? kPanel[i].lo : v > kPanel[i].hi ? kPanel[i].hi : v;
}
// The name a value has in settings.txt.
static void panel_value_text(int i, int v, char* out, size_t n)
{
	switch (kPanel[i].kind) {
	case 0: snprintf(out, n, "%s", v ? "on" : "off"); break;
	case 2: snprintf(out, n, "%s", kInvertNames[v & 3]); break;
	default:
		if (i == 1 || i == 2) snprintf(out, n, "%.2f", v / 100.0);
		else if (i == 3) snprintf(out, n, "%.1f", v / 10.0);
		else snprintf(out, n, "%d", v);
	}
}
extern "C" const char* SMS3DS_PanelText(int i, int v) { return kInvertShown[v & 3]; }
// Whether the panel shows a value other than the one in use (the Save button lit).
extern "C" int SMS3DS_PanelChanged(void)
{
	for (int k = 0; k < SMS3DS_PanelCount(); k++)
		if (s_panelShown[k] != panel_live(k)) return 1;
	return 0;
}
// The panel's values put in use, and settings.txt rewritten with them: each one's line changed where it has one, the rest
// added at the end; every other line kept as it was. Written whole to a new file, then put in place.
extern "C" int SMS3DS_PanelSave(void)
{
	static const char kFile[] = SMS_DIR "/settings.txt", kNew[] = SMS_DIR "/settings.new";
	static char text[16 << 10];
	size_t len = 0;
	if (FILE* f = fopen(kFile, "r")) {
		len = fread(text, 1, sizeof text - 1, f);
		fclose(f);
	}
	text[len] = 0;
	FILE* out = fopen(kNew, "w");
	if (!out) {
		fprintf(stderr, "[3ds] settings panel: could not write %s\n", kNew);
		return 0;
	}
	const int n = SMS3DS_PanelCount();
	bool done[sizeof kPanel / sizeof kPanel[0]] = {};
	char key[48], value[24];
	for (const char* l = text; *l;) {
		const char* nl = strchr(l, '\n');
		const size_t len1 = nl ? size_t(nl - l + 1) : strlen(l);
		int hit = -1;
		if (line_key(l, false, key, sizeof key))
			for (int i = 0; i < n && hit < 0; i++)
				if (!done[i] && strcmp(kPanel[i].key, key) == 0) hit = i;
		if (hit >= 0) {
			panel_value_text(hit, SMS3DS_PanelGet(hit), value, sizeof value);
			fprintf(out, "%s = %s\n", kPanel[hit].key, value);
			done[hit] = true;
		} else {
			fwrite(l, 1, len1, out);
		}
		l += len1;
	}
	if (len && text[len - 1] != '\n') fputc('\n', out);
	for (int i = 0; i < n; i++)
		if (!done[i]) {
			panel_value_text(i, SMS3DS_PanelGet(i), value, sizeof value);
			fprintf(out, "%s = %s\n", kPanel[i].key, value);
		}
	const bool ok = fclose(out) == 0;
	if (!ok || (remove(kFile), rename(kNew, kFile)) != 0) {
		fprintf(stderr, "[3ds] settings panel: could not replace %s\n", kFile);
		return 0;
	}
	for (int k = 0; k < n; k++) panel_apply(k, s_panelShown[k]);
	fprintf(stderr, "[3ds] settings panel: saved to %s\n", kFile);
	return 1;
}

// autorun.txt's values for settings (test runs: scripts/local/run.sh, console.sh): with an
// autorun.txt, settings.txt is copied to settings-run.txt with each setting autorun.txt also gives
// set to autorun.txt's value (added when settings.txt leaves it out), and everything that reads
// settings reads the copy: main.cpp's own settings and sms-pc-port's (SMS_SETTINGS,
// port_runtime.cpp). So a run tests with chosen settings (the quality trades left out, say)
// whatever the SD card's settings.txt says, without changing it. Keys only autorun.txt knows
// (boot_stage, shots, ...) stay out of the copy. Without an autorun.txt the copy is deleted and
// settings.txt is read.
static void settings_for_run(void)
{
	settings_cache_drop(false);  // (it writes them)

	static const char kFile[] = SMS_DIR "/settings.txt", kRun[] = SMS_DIR "/settings-run.txt",
	                  kAuto[] = SMS_DIR "/autorun.txt";
	if (FILE* f = fopen(kFile, "r")) {  // settings.txt with the 3DS's defaults when there is none
		fclose(f);
	} else if ((f = fopen(kFile, "w"))) {
		fputs(kDefaultSettings, f);
		fclose(f);
		fprintf(stderr, "[3ds] wrote %s with the 3DS defaults\n", kFile);
	}
	FILE* a = fopen(kAuto, "r");
	if (!a) {
		remove(kRun);
		return;
	}
	struct Override {
		char key[48], value[96];
		bool used;
	};
	static Override ov[64];
	int nov = 0;
	char line[256];
	while (nov < 64 && fgets(line, sizeof line, a)) {
		Override& o = ov[nov];
		if (!line_key(line, false, o.key, sizeof o.key)) continue;
		const char* v = strchr(line, '=') + 1;
		while (*v == ' ' || *v == '\t') v++;
		size_t k = 0;
		while (v[k] && v[k] != '\n' && v[k] != '\r' && v[k] != '#' && k + 1 < sizeof o.value) {
			o.value[k] = v[k];
			k++;
		}
		while (k > 0 && (o.value[k - 1] == ' ' || o.value[k - 1] == '\t')) k--;
		o.value[k] = 0;
		bool dup = false;  // the first of a key counts, as setting_value reads it
		for (int i = 0; i < nov && !dup; i++) dup = strcmp(ov[i].key, o.key) == 0;
		if (k && !dup) {
			o.used = false;
			nov++;
		}
	}
	fclose(a);
	// settings.txt whole, then the copy: its lines with the run's values put in, the rest added.
	static char text[16 << 10];
	size_t len = 0;
	if (FILE* f = fopen(kFile, "r")) {
		len = fread(text, 1, sizeof text - 1, f);
		fclose(f);
	}
	text[len] = 0;
	FILE* out = fopen(kRun, "w");
	if (!out) return;
	char key[48];
	for (const char* l = text; *l;) {
		const char* nl = strchr(l, '\n');
		const size_t n = nl ? size_t(nl - l + 1) : strlen(l);
		int hit = -1;
		if (line_key(l, false, key, sizeof key))
			for (int i = 0; i < nov && hit < 0; i++)
				if (!ov[i].used && strcmp(ov[i].key, key) == 0) hit = i;
		if (hit >= 0) {
			fprintf(out, "%s = %s\n", ov[hit].key, ov[hit].value);
			ov[hit].used = true;
		} else {
			fwrite(l, 1, n, out);
		}
		l += n;
	}
	if (len && text[len - 1] != '\n') fputc('\n', out);
	static char given[1024];
	size_t ng = 0;
	given[0] = 0;
	int applied = 0;
	for (int i = 0; i < nov; i++) {
		if (!ov[i].used && setting_known(ov[i].key, text)) {
			fprintf(out, "%s = %s\n", ov[i].key, ov[i].value);
			ov[i].used = true;
		}
		if (!ov[i].used || ng + 1 >= sizeof given) continue;
		const int w = snprintf(given + ng, sizeof given - ng, "%s%s = %s", applied ? ", " : "", ov[i].key, ov[i].value);
		applied++;
		if (w > 0) ng = ng + size_t(w) < sizeof given ? ng + size_t(w) : sizeof given - 1;
	}
	fclose(out);
	if (!applied) {
		remove(kRun);
		return;
	}
	s_settingsPath = kRun;
	setenv("SMS_SETTINGS", kRun, 1);
	fprintf(stderr, "[3ds] autorun.txt gives %d settings, read from %s: %s\n", applied, kRun, given);
}

// Whether settings.txt gives `name` a value (a line "name = value").
static bool setting_given(const char* path, const char* name)
{
	FILE* f = fopen(path, "r");
	if (!f) return false;
	char line[256];
	const size_t n = strlen(name);
	bool found = false;
	while (!found && fgets(line, sizeof line, f)) {
		const char* p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (strncmp(p, name, n) != 0) continue;
		p += n;
		while (*p == ' ' || *p == '\t') p++;
		if (*p++ != '=') continue;
		while (*p == ' ' || *p == '\t') p++;
		found = *p && *p != '\n' && *p != '\r' && *p != '#';
	}
	fclose(f);
	return found;
}

#if defined(SMS3DS_HEAPMAP)
extern "C" void SMS3DS_StackPaint(size_t size);  // heapmap_3ds.cpp
extern "C" { int SMS3DS_GameHeapMeasure = 1; }  // the game heaps' least free space (decomp patch 0046)
#else
extern "C" { int SMS3DS_GameHeapMeasure = 0; }
#endif
static void* game_thread(void*)
{
#if defined(SMS3DS_HEAPMAP)
	SMS3DS_StackPaint(256u << 10);  // (kGameStack)
#endif
	static char a0[] = "sms3ds";
	static char a1[] = DISC_PATH;
	char* argv[] = {a0, a1, NULL};
	// Everything the game keeps lives under sdmc:/sms/, next to the disc image: the memory card
	// (sms-pc-port's card.cpp: SMS_SAVE_DIR), settings.txt (port_runtime.cpp: SMS_SETTINGS), and,
	// through the working directory, the relative lookups (mods/, mods/languages/,
	// mods/hd-cutscenes/). Without this they went to a PC-style ./.local/share/sms-port path.
	mkdir(SMS_DIR, 0777);
	chdir(SMS_DIR "/");
	setenv("SMS_SAVE_DIR", SMS_DIR "/card-a", 0);
	// settings.txt, or its copy with autorun.txt's values (settings_for_run, at launch, which also
	// writes settings.txt with the 3DS's defaults when there is none, so they can be seen and changed).
	const char* const kSettingsPath = s_settingsPath;
	setenv("SMS_SETTINGS", kSettingsPath, 0);
	{  // settings.txt game_memory = full: the GameCube's 24 MB of main memory, not 21 (sms-port patch 0059)
		char gm[16];
		if (setting_value(kSettingsPath, "game_memory", gm, sizeof gm) && strcmp(gm, "full") == 0) setenv("SMS_MEM_MB", "24", 1);
	}
	// Gameplay at the game's own 30 fps unless settings.txt says otherwise. sms-pc-port defaults
	// to 60, which runs the game's logic twice as often: on a New 3DS that doubled the CPU work
	// per second of play and halved the speed of a game that already cannot keep up. (An
	// environment variable wins over settings.txt, so it is only set when the file has none.)
	if (!setting_given(kSettingsPath, "frame_rate")) setenv("SMS_FRAME_RATE", "30", 0);
	// The heat-wave shimmer is the game's own unless settings.txt turns it off (heat_haze = off).
	// Sound on the 3DS's DSP unless settings.txt says otherwise (audio = off, software or silent).
	// With audio = off, or when the DSP cannot be used (no sdmc:/3ds/dspfirm.cdc), MSound gets an
	// empty sound configuration and the AI DMA stays idle (sms-pc-port's noaudio.cpp,
	// SMS_NO_AUDIO): the game runs silently, as before there was a 3DS DSP backend. (sms-pc-port
	// also reads `audio` itself, as SMS_AUDIO: anything but off, or 0 set here for silent, leaves
	// its output on.)
	{
		char v[16];
		int mode = SMS3DS_AUDIO_DEFAULT, cycle = 0;
		// (autorun.txt's audio, for an unattended run, before settings.txt's)
		if (setting_value(SMS_DIR "/autorun.txt", "audio", v, sizeof v) || setting_value(kSettingsPath, "audio", v, sizeof v))
			mode = strcmp(v, "off") == 0 ? 0 : strcmp(v, "on") == 0 ? 1 : strcmp(v, "software") == 0 ? 2
			     : strcmp(v, "silent") == 0 ? 3 : SMS3DS_AUDIO_DEFAULT;
		if (setting_value(kSettingsPath, "audio_cycle", v, sizeof v)) cycle = atoi(v);
		{
			char b[8] = "";
			SMS3DS_AudioBenchFull(setting_value(SMS_DIR "/autorun.txt", "audio_bench", b, sizeof b) && !strcmp(b, "on"));
		}
		if (!mode || !SMS3DS_AudioInit(mode, cycle)) {
			mode = 0;
			setenv("SMS_NO_AUDIO", "1", 0);
		} else if (mode == 3 && cycle <= 0) {
			setenv("SMS_AUDIO", "0", 0);  // no output: ai.cpp paces the AI DMA from the host clock
		}
		if (mode)
			SMS3DS_AudioSetUpdateInterval(setting_value(kSettingsPath, "audio_update_interval", v, sizeof v)
			                                  ? atoi(v) : SMS3DS_AUDIO_UPDATE_INTERVAL_DEFAULT);
		// (autorun.txt's audio_thread, for an unattended run, before settings.txt's)
		if (mode && (setting_value(SMS_DIR "/autorun.txt", "audio_thread", v, sizeof v) ||
		             setting_value(kSettingsPath, "audio_thread", v, sizeof v)))
			SMS3DS_AudioSetThread(strcmp(v, "core2") == 0);
		// (#292: autorun.txt's first too, for an A/B)
		if (setting_value(SMS_DIR "/autorun.txt", "goop_thread", v, sizeof v) || setting_value(kSettingsPath, "goop_thread", v, sizeof v))
			SMS3DS_SetGoopThread(strcmp(v, "game") != 0);
		static const char* const kAudio[] = {"off", "on (the 3DS DSP)", "software mixer", "silent (no voice plays)"};
		fprintf(stderr, "[3ds] audio: %s (audio%s)\n", kAudio[mode], cycle > 0 && mode ? ", audio_cycle" : "");
	}
	{
		char v[16];
		if (setting_value(kSettingsPath, "shine_shadow_shells", v, sizeof v)) SMS3DS_ShineShells = atoi(v);
		if (setting_value(kSettingsPath, "shine_shadow_one_pass", v, sizeof v)) SMS3DS_ShineOnePass = strcmp(v, "off") != 0;
		fprintf(stderr, "[3ds] Delfino Plaza's Shine shadow: %d shell%s (shine_shadow_shells; 0: all 5)%s, %s (shine_shadow_one_pass)\n",
		        SMS3DS_ShineShells, SMS3DS_ShineShells == 1 ? "" : "s",
		        SMS3DS_ShineShells > 0 && SMS3DS_ShineShells < 5 ? ", lossy" : "",
		        SMS3DS_ShineOnePass ? "fewer passes" : "as the game draws it");
		int mips = SMS3DS_MIPS_DEFAULT;
		if (setting_value(kSettingsPath, "mipmaps", v, sizeof v)) mips = !strcmp(v, "off") ? 0 : !strcmp(v, "small") ? 1 : 2;
		GX3DS_SetMips(mips);
		int reduce = 3;  // auto: lossy, but no difference seen on the console (docs/LOSSY.md)
		if (setting_value(kSettingsPath, "texture_reduce", v, sizeof v))
			reduce = !strcmp(v, "off") ? 0 : !strcmp(v, "mips") ? 1 : !strcmp(v, "all") ? 2 : 3;
		GX3DS_SetTextureReduce(reduce);
		float tinyPx = 2.f;  // lossy, but not seen (docs/LOSSY.md)
		if (setting_value(kSettingsPath, "tiny_draws", v, sizeof v)) tinyPx = float(atof(v));
		GX3DS_SetTinyDraws(tinyPx);
		if (tinyPx > 0.f) fprintf(stderr, "[3ds] draws within %.1f pixels of their middle (about %.0f across) left out (tiny_draws, lossy)\n", double(tinyPx), double(2.f * tinyPx));
		else fprintf(stderr, "[3ds] tiny draws: all drawn (tiny_draws = 0)\n");
		float tinySkinPx = 1.f;  // lossy (docs/LOSSY.md)
		if (setting_value(kSettingsPath, "tiny_skinned", v, sizeof v)) tinySkinPx = float(atof(v));
		GX3DS_SetTinySkinned(tinySkinPx);
		if (tinySkinPx > 0.f)
			fprintf(stderr, "[3ds] animated objects within %.1f pixels of their middle (about %.0f across) left out (tiny_skinned, lossy)\n",
			        double(tinySkinPx), double(2.f * tinySkinPx));
		else fprintf(stderr, "[3ds] tiny animated objects: all drawn (tiny_skinned = 0)\n");
		s_cullMove = setting_value(kSettingsPath, "cull_move", v, sizeof v) && strcmp(v, "on") == 0;  // lossy (#195)
		if (setting_value(kSettingsPath, "cull_move_dist", v, sizeof v)) s_cullMoveDist2 = float(atof(v)) * float(atof(v));
		if (setting_value(kSettingsPath, "cull_far", v, sizeof v)) s_cullFar = float(atof(v));  // lossy (#195)
		if (setting_value(kSettingsPath, "cull_far_objects", v, sizeof v)) s_cullFarObjects = float(atof(v));
		if (s_cullFar != 1.f || s_cullFarObjects != 1.f)
			fprintf(stderr, "[3ds] actors culled past %.2f of the game's far distance, map objects past %.2f (cull_far, lossy)\n",
			        double(s_cullFar), double(s_cullFarObjects));
		s_cullSound = setting_value(kSettingsPath, "cull_sound", v, sizeof v) && strcmp(v, "on") == 0;  // lossy (#195)
		s_cullClock = setting_value(kSettingsPath, "cull_clock", v, sizeof v) && strcmp(v, "on") == 0;
		s_cullShadow = setting_value(kSettingsPath, "cull_shadow", v, sizeof v) && strcmp(v, "on") == 0;
		if (s_cullSound || s_cullClock || s_cullShadow)
			fprintf(stderr, "[3ds] culled actors far from Mario: %s%s%s (cull_sound/clock/shadow, lossy)\n",
			        s_cullSound ? "no animation sounds; " : "", s_cullClock ? "animation clock every other frame; " : "",
			        s_cullShadow ? "no shadow" : "");
		s_farPose = setting_value(kSettingsPath, "far_pose", v, sizeof v) && strcmp(v, "on") == 0;  // lossy (#195)
		if (setting_value(kSettingsPath, "far_pose_dist", v, sizeof v)) s_farPoseDist2 = float(atof(v)) * float(atof(v));
		if (s_farPose)
			fprintf(stderr, "[3ds] actors on screen over %.0f units from Mario posed every other frame (far_pose, lossy)\n",
			        double(__builtin_sqrtf(s_farPoseDist2)));
		s_farMove = setting_value(kSettingsPath, "far_move", v, sizeof v) && strcmp(v, "on") == 0;  // lossy (#195)
		if (setting_value(kSettingsPath, "far_move_dist", v, sizeof v)) s_farMoveDist2 = float(atof(v)) * float(atof(v));
		if (s_farMove)
			fprintf(stderr, "[3ds] actors on screen over %.0f units from Mario move every other frame, a doubled step (far_move, lossy)\n",
			        double(__builtin_sqrtf(s_farMoveDist2)));
		if (s_cullMove)
			fprintf(stderr, "[3ds] culled actors over %.0f units from Mario move every other frame, a doubled step (cull_move, lossy)\n",
			        double(__builtin_sqrtf(s_cullMoveDist2)));
		SMS3DS_GrassLists = !setting_value(kSettingsPath, "grass_matrices", v, sizeof v) || strcmp(v, "off") != 0;  // lossy (docs/LOSSY.md)
		fprintf(stderr, SMS3DS_GrassLists ? "[3ds] grass blades kept as lists, moved by matrices (grass_matrices, lossy)\n"
		                                  : "[3ds] grass blades sent vertex by vertex (grass_matrices = off)\n");
		const bool etc1 = !setting_value(kSettingsPath, "etc1_textures", v, sizeof v) || strcmp(v, "off") != 0;  // lossy (docs/LOSSY.md)
		GX3DS_SetEtc1(etc1);
		const int etc1Floor = setting_value(kSettingsPath, "etc1_min_quality", v, sizeof v) ? atoi(v) : 0;
		GX3DS_SetEtc1MinQuality(etc1Floor);
		// autorun.txt etc1_now = on: the encodes made at upload, on the render thread, and kept on the SD
		// card (slow frames: to fill the card in one run, as in Azahar).
		GX3DS_SetEtc1Now(setting_value(SMS_DIR "/autorun.txt", "etc1_now", v, sizeof v) && strcmp(v, "on") == 0);
		if (etc1 && etc1Floor > 0) fprintf(stderr, "[3ds] compressed textures kept as ETC1 (etc1_textures, lossy), unless under %d dB (etc1_min_quality)\n", etc1Floor);
		else if (etc1) fprintf(stderr, "[3ds] compressed textures kept as ETC1 (etc1_textures, lossy), all of them (etc1_min_quality = 0)\n");
		else fprintf(stderr, "[3ds] compressed textures decoded to 16 bits (etc1_textures = off)\n");
		const bool vertexVram = !setting_value(kSettingsPath, "vertex_vram", v, sizeof v) || strcmp(v, "off") != 0;
		pica_set_vertex_vram(vertexVram);
		fprintf(stderr, "[3ds] resident vertices copied into free VRAM: %s (vertex_vram)\n", vertexVram ? "on" : "off");
		fprintf(stderr, "[3ds] textures reduced: %s (texture_reduce%s)\n",
		        reduce == 3   ? "each while its draws show it at 2 texels a pixel or more"
		        : reduce == 2 ? "mipmapped ones without level 0, large ones without levels at half size"
		        : reduce == 1 ? "mipmapped ones without level 0"
		                      : "none, as on the GameCube",
		        reduce ? ", lossy" : "");
		fprintf(stderr, "[3ds] mipmapped textures: %s (mipmaps)\n", mips == 2 ? "all with their mip levels" : mips ? "the small ones with their mip levels" : "level 0 only");
		bool hudHalf = true, hudRgba4 = true;
		if (setting_value(kSettingsPath, "hud_textures", v, sizeof v)) hudHalf = strcmp(v, "full") != 0;
		if (setting_value(kSettingsPath, "hud_texture_format", v, sizeof v)) hudRgba4 = strcmp(v, "exact") != 0;
		GX3DS_SetHudTextures(hudHalf, hudRgba4);
		fprintf(stderr, "[3ds] HUD pictures: %s, %s (hud_textures, hud_texture_format)\n", hudHalf ? "half size" : "full size",
		        hudRgba4 ? "16 bits where 32 would hold them" : "exact");
		int tex16 = 1;  // CMPR only, unless settings.txt says on or off
		if (setting_value(kSettingsPath, "texture_16bit", v, sizeof v)) tex16 = strcmp(v, "on") == 0 ? 2 : strcmp(v, "off") == 0 ? 0 : 1;
		GX3DS_SetTex16(tex16);
		bool rgb5a3 = true;
		if (setting_value(kSettingsPath, "texture_rgb5a3", v, sizeof v)) rgb5a3 = strcmp(v, "exact") != 0;
		GX3DS_SetRgb5a3(rgb5a3);
		fprintf(stderr, "[3ds] RGB5A3 textures with opaque and translucent texels: %s (texture_rgb5a3)\n",
		        rgb5a3 ? "in RGBA4, 16 bits" : "exact, in RGBA8");
		int packTex = 1;  // pack_textures (#169): on, off, or check (made here and compared with the pack's)
		if (setting_value(kSettingsPath, "pack_textures", v, sizeof v)) packTex = strcmp(v, "off") == 0 ? 0 : strcmp(v, "check") == 0 ? 2 : 1;
		GX3DS_SetPackTextures(packTex);
		{  // etc1_direct (#278, not in settings.txt): the ETC1 pack's copies without a decode first, on by default
			const bool etcDirect = !setting_value(kSettingsPath, "etc1_direct", v, sizeof v) || strcmp(v, "off") != 0;
			GX3DS_SetEtcDirect(etcDirect);
			// arena_strip (#278): a stage archive's pack-served textures without their GameCube pixels
			s_arenaStrip = !setting_value(kSettingsPath, "arena_strip", v, sizeof v) || strcmp(v, "off") != 0;
		}
		const bool packMatch = GX3DS_PackSettingsMatch();
		fprintf(stderr, "[3ds] textures from the pack: %s (pack_textures)\n",
		        !packTex ? "off" : !packMatch ? "not used: texture settings differ from the ones the pack is made with"
		                 : packTex == 2 ? "check (made here and compared with the pack's)" : "on");
		bool tex4 = true;
		if (setting_value(kSettingsPath, "texture_4bit", v, sizeof v)) tex4 = strcmp(v, "off") != 0;
		GX3DS_SetTex4(tex4);
		fprintf(stderr, "[3ds] 4-bit grey textures: %s (texture_4bit)\n", tex4 ? "in 4 bits in main memory, 8 in VRAM" : "in 8 bits");
		fprintf(stderr, "[3ds] textures: %s (texture_16bit)\n",
		        tex16 == 2 ? "16 bits a texel where they have colour" : tex16 ? "CMPR in 16 bits, the rest exactly" : "in formats that hold them exactly");
		int blocks = SMS3DS_STATE_BLOCKS_DEFAULT;
		if (setting_value(kSettingsPath, "gx_state_blocks", v, sizeof v)) blocks = strcmp(v, "off") != 0;
		GXPC_SetStateBlocks(blocks);
		fprintf(stderr, "[3ds] GX state resets: %s (gx_state_blocks)\n", blocks ? "as precomputed blocks" : "as the game's calls");
		int fastLists = SMS3DS_FAST_STATE_LISTS_DEFAULT;
		if (setting_value(kSettingsPath, "gx_fast_state_lists", v, sizeof v)) fastLists = strcmp(v, "off") != 0;
		GXPC_SetFastStateLists(fastLists);
		fprintf(stderr, "[3ds] cached state-only display lists: %s (gx_fast_state_lists)\n",
		        fastLists ? "replayed as register words" : "replayed command by command");
		int nativeJ3D = SMS3DS_NATIVE_J3D_DEFAULT;
		if (setting_value(kSettingsPath, "native_j3d", v, sizeof v))
			nativeJ3D = strcmp(v, "on") == 0 ? 1 : strcmp(v, "check") == 0 ? 2 : strcmp(v, "verify") == 0 ? 3 : 0;
		char bufs[256] = SMS3DS_NATIVE_J3D_BUFFERS;
		setting_value(kSettingsPath, "native_j3d_buffers", bufs, sizeof bufs);
		GXPC_SetNativeJ3D(nativeJ3D, bufs);
		{
			char dir[256] = SMS3DS_DIRECT_J3D_BUFFERS;
			if (!setting_value(SMS_DIR "/autorun.txt", "direct_j3d_buffers", dir, sizeof dir))
				setting_value(kSettingsPath, "direct_j3d_buffers", dir, sizeof dir);
			if (strcmp(dir, "none") == 0) dir[0] = 0;
			GXPC_SetDirectJ3D(dir);
			fprintf(stderr, "[3ds] direct J3D records (#301) in: %s\n", dir[0] ? dir : "none");
		}
		if (setting_value(kSettingsPath, "native_j3d_packages", v, sizeof v)) GXPC_J3DPackages = strcmp(v, "off") != 0;
		if (setting_value(SMS_DIR "/autorun.txt", "material_compiled", v, sizeof v) || setting_value(kSettingsPath, "material_compiled", v, sizeof v))
			GX3DS_MatCompMode = strcmp(v, "off") == 0 ? 0 : strcmp(v, "check") == 0 ? 2 : 1;
		if (setting_value(SMS_DIR "/autorun.txt", "list_refill", v, sizeof v) || setting_value(kSettingsPath, "list_refill", v, sizeof v))
			GXPC_DlRefillOn = strcmp(v, "off") != 0;
		if (setting_value(kSettingsPath, "sea_precomputed", v, sizeof v)) SMS3DS_WaveMode = strcmp(v, "off") != 0;
		if (setting_value(kSettingsPath, "gx_state_block_ops", v, sizeof v)) GXPC_SetStateBlockOps(strcmp(v, "off") != 0);
		if (setting_value(kSettingsPath, "reset_textures_once", v, sizeof v)) SMS3DS_ResetTexOnce = strcmp(v, "off") != 0;
		if (setting_value(kSettingsPath, "gx_state_block_compiled", v, sizeof v)) GXPC_SetStateBlockCompiled(strcmp(v, "off") != 0);
		if (setting_value(kSettingsPath, "heap_flush", v, sizeof v)) pica_set_heap_flush(strcmp(v, "off") != 0);
		if (setting_value(kSettingsPath, "ticker_clipped", v, sizeof v)) SMS3DS_TelopClip = strcmp(v, "off") != 0;
		if (setting_value(kSettingsPath, "name_cache", v, sizeof v))
			SMS3DS_NameCache = strcmp(v, "off") == 0 ? 0 : strcmp(v, "verify") == 0 ? 2 : 1;
		if (setting_value(kSettingsPath, "perf_timers", v, sizeof v)) GX3DS_SetPerfTimers(strcmp(v, "on") == 0);
		if (setting_value(kSettingsPath, "long_frame_ms", v, sizeof v)) GX3DS_SetLongFrameMs(atoi(v));
		if (setting_value(kSettingsPath, "gx_poll", v, sizeof v)) GX3DS_SetGxPoll(strcmp(v, "off") != 0);
		if (setting_value(kSettingsPath, "gx_queue_kb", v, sizeof v)) GX3DS_SetQueueKB(atoi(v));
		if (setting_value(kSettingsPath, "render_queue_kb", v, sizeof v)) GX3DS_SetRenderQueueKB(atoi(v));
		if (setting_value(kSettingsPath, "movie_overlap", v, sizeof v)) THP3DS_SetOverlap(strcmp(v, "off") != 0);
		if (setting_value(kSettingsPath, "movie_upload", v, sizeof v))
			GX3DS_SetMovieUpload(strcmp(v, "stretch") == 0 ? 0 : strcmp(v, "half") == 0 ? 2 : strcmp(v, "pad") == 0 ? 1 : 3);
		{
			const bool full = setting_value(kSettingsPath, "movie_decode", v, sizeof v) && strcmp(v, "full") == 0;
			GX3DS_SetMovieDecode(!full);
			if (!full) fprintf(stderr, "[3ds] movies decoded at half their size, drawn bilinear (movie_decode = half, lossy)\n");
		}
		if (setting_value(kSettingsPath, "draw_state_check", v, sizeof v)) {
			GX3DS_SetDrawStateCheck(strcmp(v, "on") == 0);
			SMS3DS_RankCheck = strcmp(v, "on") == 0;
		}
		static const char kAutoPath[] = SMS_DIR "/autorun.txt";
		if (setting_value(kAutoPath, "boot_stage", v, sizeof v)) {
			int stage = -1, scenario = 0;
			if (sscanf(v, "%d-%d", &stage, &scenario) >= 1) {
				SMS3DS_DemoStage = stage;
				SMS3DS_DemoScenario = scenario;
			}
		}
		if (setting_value(kAutoPath, "boot_once", v, sizeof v)) s_bootOnce = strcmp(v, "on") == 0;
		char tour[192];  // (longer than v)
		if (setting_value(kAutoPath, "stage_tour", tour, sizeof tour)) {
			for (char* p = strtok(tour, ","); p && s_nTour < 16; p = strtok(nullptr, ","))
				if (sscanf(p, "%d-%d:%d", &s_tour[s_nTour][0], &s_tour[s_nTour][1], &s_tour[s_nTour][2]) == 3) s_nTour++;
			if (s_nTour) {  // boot into the first; the warps (not boot_stage) take it on from there
				SMS3DS_DemoStage = s_tour[0][0];
				SMS3DS_DemoScenario = s_tour[0][1];
				s_bootOnce = true;
			}
		}
		if (setting_value(kAutoPath, "test_movie", v, sizeof v)) SMS3DS_TestMovie = atoi(v);
		// Input recording (settings.txt input_record = on, a hand-played session) and replay (autorun.txt
		// input_replay = <file in sdmc:/sms/>): pad_3ds.c, by game frame.
		{
			char rp[64];
			if (setting_value(kAutoPath, "input_replay", rp, sizeof rp)) {
				char path[96];
				snprintf(path, sizeof path, SMS_DIR "/%s", rp);
				const int n = pad3ds_replay_load(path);
				s_replay = n > 0;
				fprintf(stderr, "[3ds] input_replay: %s, %d changes%s\n", path, n, n > 0 ? "" : " (not read: no replay)");
			} else if ((setting_value(kAutoPath, "input_record", v, sizeof v) ||
			            setting_value(kSettingsPath, "input_record", v, sizeof v)) && strcmp(v, "on") == 0) {
				rename(SMS_DIR "/input.txt", SMS_DIR "/input-prev.txt");
				s_recording = pad3ds_record_start();
				fprintf(stderr, "[3ds] input_record: the pad's changes by game frame to " SMS_DIR "/input.txt%s\n",
				        s_recording ? "" : " (no memory: off)");
			}
		}
		if (setting_value(kAutoPath, "skip_movies", v, sizeof v) && strcmp(v, "on") == 0)
			setenv("SMS_SKIP_MOVIES", "1", 1);
		// tev_compiler = off: materials drawn as the stage-by-stage translation gives them, never
		// compiled through their algebra (gx3ds_tevsym.cpp; on by default).
		{
			const bool tevc = !((setting_value(kAutoPath, "tev_compiler", v, sizeof v) ||
			                     setting_value(kSettingsPath, "tev_compiler", v, sizeof v)) &&
			                    strcmp(v, "off") == 0);
			GX3DS_SetTevCompiler(tevc);
			fprintf(stderr, "[3ds] materials the translation gets wrong: %s (tev_compiler)\n",
			        tevc ? "compiled through their algebra" : "drawn as translated");
		}
		// Indirect texturing by kind (on by default), and the water's split.
		{
			auto on = [&](const char* key) {
				return !((setting_value(kAutoPath, key, v, sizeof v) || setting_value(kSettingsPath, key, v, sizeof v)) &&
				         strcmp(v, "off") == 0);
			};
			auto num = [&](const char* key, int def) {
				return setting_value(kAutoPath, key, v, sizeof v) || setting_value(kSettingsPath, key, v, sizeof v) ? atoi(v)
				                                                                                                     : def;
			};
			const bool sm = on("indirect_shadow_mario");
			// Shadow Mario: on (his offsets per vertex, drawn on the GPU), split (the CPU path's) or off.
			const bool smSplit = (setting_value(kAutoPath, "indirect_shadow_mario", v, sizeof v) ||
			                      setting_value(kSettingsPath, "indirect_shadow_mario", v, sizeof v)) &&
			                     strcmp(v, "split") == 0;
			GX3DS_SetShadowMarioGpu(!smSplit);
			// The heat haze: on (on the GPU), split (as water, on the CPU path) or off.
			const bool hazeSplit = (setting_value(kAutoPath, "indirect_heat_haze", v, sizeof v) ||
			                        setting_value(kSettingsPath, "indirect_heat_haze", v, sizeof v)) &&
			                       strcmp(v, "split") == 0;
			const int haze = !on("indirect_heat_haze") ? 0 : hazeSplit ? 1 : 2;
			const bool water = (setting_value(kAutoPath, "indirect_water", v, sizeof v) ||
			                    setting_value(kSettingsPath, "indirect_water", v, sizeof v)) &&
			                   strcmp(v, "on") == 0;
			const int hp = num("indirect_heat_haze_piece", 8), hv = num("indirect_heat_haze_vertices", 6000);
			const int wp = num("indirect_water_piece", 32), wv = num("indirect_water_vertices", 4000);
			GX3DS_SetIndirect(sm, haze, water);
			const int hs = num("indirect_heat_haze_steps", 2), hw = num("indirect_heat_haze_warp", 100);
			const bool hsharp = (setting_value(kAutoPath, "indirect_heat_haze_sharp", v, sizeof v) ||
			                     setting_value(kSettingsPath, "indirect_heat_haze_sharp", v, sizeof v)) &&
			                    strcmp(v, "on") == 0;
			GX3DS_SetHaze(hs, hw, hsharp);
			GX3DS_SetIndirectSplit(1, hp, hv);
			GX3DS_SetIndirectSplit(2, wp, wv);
			fprintf(stderr, "[3ds] indirect texturing: Shadow Mario %s, heat haze %s (GPU: %d steps%s, warp %d%%; split: pieces of %d px, %d vertices a frame), "
			        "water %s (%d px, %d vertices)\n", !sm ? "off" : smSplit ? "split" : "on (GPU)", haze == 2 ? "on (GPU)" : haze ? "split" : "off", hs, hsharp ? " sharp" : "", hw, hp, hv,
			        water ? "on" : "off", wp, wv);
		}
		// Data nothing reported writing to, hashed again in case something wrote it (#248, #249):
		// textures every 120 frames and display lists never (textures, the default: none was caught in
		// a stage tour and Delfino Plaza's movie), both every 120 (seldom), or every 8 and 30 frames as
		// sms-pc-port does (often).
		{
			const bool given = setting_value(kAutoPath, "write_check", v, sizeof v) ||
			                   setting_value(kSettingsPath, "write_check", v, sizeof v);
			const bool often = given && strcmp(v, "often") == 0, seldom = given && strcmp(v, "seldom") == 0;
			const int tex = often ? 8 : 120, lists = often ? 30 : seldom ? 120 : 0;  // (lists 0: never)
			GXPC_SetRecheckFrames(tex, lists);
			if (lists)
				fprintf(stderr, "[3ds] write check: textures every %d frames, display lists every %d (write_check = %s)\n",
				        tex, lists, often ? "often" : "seldom");
			else
				fprintf(stderr, "[3ds] write check: textures every %d frames, display lists never (write_check = textures)\n",
				        tex);
		}
		// gpu_projective (read before the renderer starts, with hud_screen, in main):
		fprintf(stderr, "[3ds] projective texgens: %s (gpu_projective)\n",
		        pica_gx_projective() ? "on the GPU path (gx_proj shader)" : "on the CPU path");
		// autorun.txt vram_textures = off: every texture drawn from FCRAM, as holding ZL at launch (testing).
		if (setting_value(kAutoPath, "vram_textures", v, sizeof v) && strcmp(v, "off") == 0) {
			pica_set_vram_textures(0);
			fprintf(stderr, "[3ds] autorun.txt: textures in FCRAM only (no VRAM textures)\n");
		}
		// autorun.txt triangle_order = tipsify | off: stored runs' triangles reordered by tipsify alone, or
		// not at all, instead of in spatial order then by tipsify (testing).
		if (setting_value(kAutoPath, "triangle_order", v, sizeof v)) {
			if (strcmp(v, "tipsify") == 0) GX3DS_SetSpatialOrder(0);
			if (strcmp(v, "off") == 0) GX3DS_SetReorder(0);
			fprintf(stderr, "[3ds] autorun.txt: triangles of stored runs %s (triangle_order)\n",
			        strcmp(v, "off") == 0 ? "in their own order" : strcmp(v, "tipsify") == 0 ? "reordered by tipsify alone" : "in spatial order, then tipsify");
		}
		// autorun.txt chunk_cull = off: batches drawn whole, as before culling within them (testing).
		if (setting_value(kAutoPath, "chunk_cull", v, sizeof v) && strcmp(v, "off") == 0) {
			GX3DS_SetChunkCull(0);
			fprintf(stderr, "[3ds] autorun.txt: no off-screen culling within batches (chunk_cull)\n");
		}

		// autorun.txt vram_placement = first | use: VRAM textures first come, first served (as before
		// pica_draw.c's vram_place ranked them), or to those draws bind most, to compare (testing).
		if (setting_value(kAutoPath, "vram_placement", v, sizeof v)) {
			const int m = strcmp(v, "first") != 0;
			pica_set_vram_placement(m);
			fprintf(stderr, "[3ds] autorun.txt: VRAM textures %s (vram_placement)\n", m ? "to those drawn most" : "first come, first served");
		}
		if (setting_value(kAutoPath, "log_card_delay_ms", v, sizeof v)) {
			s_logCardDelayMs = (uint32_t)atoi(v);
			fprintf(stderr, "[3ds] autorun.txt: each log commit %lu ms longer (a slow SD card)\n", (unsigned long)s_logCardDelayMs);
		}
		if (setting_value(kAutoPath, "quit_after", v, sizeof v)) s_quitAfter = atoi(v);
		// renderer_log = on: the renderer's once-per-kind [tevdump], [tev] and [copy] lines (as holding
		// X at launch, without the goop map files).
		if (setting_value(kAutoPath, "renderer_log", v, sizeof v) && strcmp(v, "on") == 0) GX3DS_SetVerboseLog(1);
		// cpu_path = on: every draw on the CPU vertex path, as B held at launch (comparing the paths)
		if (setting_value(kAutoPath, "cpu_path", v, sizeof v) && strcmp(v, "on") == 0) {
			GX3DS_SetGpuTransform(0);
			pica_set_big_ring(1);
		}
		// skip_tev = N or N-M: draws of the renderer log's TEV setups #N (to #M) left out (with
		// renderer_log; debugging)
		// tev4_drop = 0-3: which texture of the four-texture character material is read as its
		// average (0 the mask, 1 and 2 the two it chooses between, 3 the shading ramp; testing)
		if (setting_value(kAutoPath, "tev4_drop", v, sizeof v)) GX3DS_SetFourTexDrop(atoi(v));
		if (setting_value(kAutoPath, "skip_tev", v, sizeof v)) {
			unsigned a = 0, b = 0;
			if (sscanf(v, "%u-%u", &a, &b) < 2) b = a;
			GX3DS_SetSkipTev(a, b);
		}
		{
			char list[256];
			if (setting_value(kAutoPath, "buttons", list, sizeof list))
				for (char* p = strtok(list, ","); p && s_nPress < 64; p = strtok(nullptr, ",")) {
					char* c = strchr(p, ':');
					if (!c) continue;
					*c = 0;
					char* h = strchr(c + 1, ':');
					if (h) *h = 0;
					s_press[s_nPress++] = ScriptPress{float(atof(p)), h ? float(atof(h + 1)) : 0.25f, script_keys(c + 1)};
				}
			if (setting_value(kAutoPath, "arena_census", list, sizeof list)) s_census = !strcmp(list, "on");
			if (setting_value(kAutoPath, "play_shots", list, sizeof list))
				for (char* p = strtok(list, ","); p && s_nPlayShot < 64; p = strtok(nullptr, ",")) s_playShot[s_nPlayShot++] = atoi(p);
			if (setting_value(kAutoPath, "shots", list, sizeof list))
				for (char* p = strtok(list, ","); p && s_nShot < 64; p = strtok(nullptr, ",")) s_shotAt[s_nShot++] = float(atof(p));
			if (setting_value(kAutoPath, "trace_at", list, sizeof list)) s_traceAt = float(atof(list));
			if (setting_value(kAutoPath, "cpu_path_at", list, sizeof list)) s_cpuPathAt = float(atof(list));
			if (setting_value(kAutoPath, "native_j3d_off_at", list, sizeof list)) s_j3dOffAt = float(atof(list));
			if (setting_value(kAutoPath, "cull_off_at", list, sizeof list)) s_cullOffAt = float(atof(list));
			if (setting_value(kAutoPath, "colours_at", list, sizeof list))
				sscanf(list, "%f:%d,%f:%d", &s_coloursAt[0], &s_coloursMode[0], &s_coloursAt[1], &s_coloursMode[1]);
			if (setting_value(kAutoPath, "trace_rect", list, sizeof list)) {
				float r[4];
				if (sscanf(list, "%f,%f,%f,%f", &r[0], &r[1], &r[2], &r[3]) == 4) GX3DS_SetTraceRect(r[0], r[1], r[2], r[3]);
			}
			if (setting_value(kAutoPath, "mem_test", list, sizeof list)) s_memTestAt = float(atof(list));
			if (setting_value(kAutoPath, "wipes", list, sizeof list))
				for (char* p = strtok(list, ","); p && s_nWipe < 16; p = strtok(nullptr, ","))
					if (sscanf(p, " %f : %d", &s_wipeAt[s_nWipe], &s_wipeNo[s_nWipe]) == 2) s_nWipe++;
			if (setting_value(kAutoPath, "new_stage_at", list, sizeof list))
				for (char* p = strtok(list, ","); p && s_nNewStage < 16; p = strtok(nullptr, ","))
					s_newStageAt[s_nNewStage++] = float(atof(p));
			if (setting_value(kAutoPath, "flags_on", list, sizeof list))
				for (char* p = strtok(list, ","); p && s_nFlagsOn < 16; p = strtok(nullptr, ","))
					s_flagsOn[s_nFlagsOn++] = (u32)strtoul(p, nullptr, 0);
			if (setting_value(kAutoPath, "teleport", list, sizeof list)) {
				for (char* p = strtok(list, ";"); p && s_nTp < 8; p = strtok(nullptr, ";")) {
					Teleport& tp = s_tp[s_nTp];
					const int n = sscanf(p, " %f : %f , %f , %f , %f", &tp.at, &tp.x, &tp.y, &tp.z, &tp.deg);
					tp.facing = n == 5;
					if (n >= 4) s_nTp++;
				}
				if (s_nTp) pad3ds_frame_hook = teleport_now;
				fprintf(stderr, "[3ds] autorun.txt: %d teleports\n", s_nTp);
			}
			if (s_nPress || s_nShot)
				fprintf(stderr, "[3ds] autorun.txt: %d scripted button presses, %d screenshots\n", s_nPress, s_nShot);
		}
		if (setting_value(kAutoPath, "timeline", v, sizeof v)) s_timelineAt = atoi(v);
		// timeline_frames: the timeline for that many frames rather than until the next check
		if (setting_value(kAutoPath, "timeline_frames", v, sizeof v)) s_timelineFrames = atoi(v);
		if (setting_value(kAutoPath, "perf_timers", v, sizeof v)) GX3DS_SetPerfTimers(strcmp(v, "on") == 0);
		if (setting_value(kAutoPath, "long_frame_ms", v, sizeof v)) GX3DS_SetLongFrameMs(atoi(v));
		if (setting_value(kAutoPath, "draw_state_check", v, sizeof v)) {
			GX3DS_SetDrawStateCheck(strcmp(v, "on") == 0);
			SMS3DS_RankCheck = strcmp(v, "on") == 0;
		}
		if (setting_value(kAutoPath, "gx_detail", v, sizeof v) && strcmp(v, "on") == 0) GXPC_Detail = 1;
		if (setting_value(kAutoPath, "status_screen", v, sizeof v) && strcmp(v, "off") == 0) s_statusDraw = false;
		// gx_zones = on: the GX and render threads' zones sampled (a GX library built with GX_ZONES=1, and make
		// ZONES=1 for the render thread's inside submit and present).
		if (setting_value(kAutoPath, "gx_zones", v, sizeof v) && strcmp(v, "on") == 0) GX3DS_StartZoneSampler();
		if (setting_value(kAutoPath, "profile_auto", v, sizeof v)) s_profAuto = atoi(v);
		if (setting_value(kAutoPath, "profile_each_stage", v, sizeof v)) s_profEachStage = strcmp(v, "on") == 0;
		if (setting_value(kAutoPath, "mem_low", v, sizeof v)) s_memLow = strcmp(v, "on") == 0;
		// profile_steps = gpu: the profile run's windows are the GPU's ceilings (prof_3ds.cpp, kGpuSteps);
		// reverts: parts of this build put back as before, one window each (kRvSteps); cache: the frame's
		// cache work three ways (kCacheSteps); fixed: the GPU's fixed work by part (kFixedSteps).
		if (setting_value(kAutoPath, "profile_steps", v, sizeof v)) {
			if (strcmp(v, "gpu") == 0) SMS3DS_ProfGpuSteps();
			if (strcmp(v, "reverts") == 0) SMS3DS_ProfRevertSteps();
			if (strcmp(v, "cache") == 0) SMS3DS_ProfCacheSteps();
			if (strcmp(v, "rank") == 0) SMS3DS_ProfRankSteps();
			if (strcmp(v, "fixed") == 0) SMS3DS_ProfFixedSteps();
			if (strcmp(v, "gpusplit") == 0) SMS3DS_ProfGpuSplitSteps();
			if (strcmp(v, "trades") == 0) SMS3DS_ProfTradeSteps();
			if (strcmp(v, "lighting") == 0) SMS3DS_ProfLightingSteps();
			if (strcmp(v, "gxcost") == 0) SMS3DS_ProfGxCostSteps();
			if (strcmp(v, "contention") == 0) SMS3DS_ProfContentionSteps();
			if (strcmp(v, "readback") == 0) SMS3DS_ProfReadbackSteps();
		}
		if (setting_value(kAutoPath, "profile_auto_quit", v, sizeof v)) s_profAutoQuit = strcmp(v, "on") == 0;
		if (setting_value(kAutoPath, "profile_auto_full", v, sizeof v)) s_profAutoFull = strcmp(v, "on") == 0;
		if (SMS3DS_DemoStage >= 0 || s_profAuto > 0 || s_quitAfter > 0)
			fprintf(stderr,
			        "[3ds] autorun.txt: boot stage %d-%d, movies %s, the low touch's run after %d s of free play%s, "
			        "quit after %d s of it\n",
			        SMS3DS_DemoStage, SMS3DS_DemoScenario, getenv("SMS_SKIP_MOVIES") ? "skipped" : "played", s_profAuto,
			        s_profAutoQuit ? " (then quit)" : "", s_quitAfter);
		fprintf(stderr, "[3ds] the sea: %s (sea_precomputed)\n", SMS3DS_WaveMode ? "worked out once per column and row" : "vertex by vertex");
		// autorun.txt may give it too, for an unattended run by object (profile_auto).
		if (setting_value(kAutoPath, "profile_low_touch", v, sizeof v) ||
		    setting_value(kSettingsPath, "profile_low_touch", v, sizeof v))
			SMS3DS_ProfSetLowTouch(strcmp(v, "objects") == 0 ? 5 : 4);
		fprintf(stderr, "[3ds] J3D drawn natively: %s, in %s, %s (native_j3d, native_j3d_buffers, native_j3d_packages)\n",
		        nativeJ3D == 1 ? "on" : nativeJ3D == 2 ? "check" : nativeJ3D == 3 ? "verify" : "off", bufs,
		        GXPC_J3DPackages ? "compiled shapes" : "no compiled shapes");
	}
	g_phase = 1;
	settings_cache_drop(true);
	port_init(2, argv);
	g_phase = 2;
	fprintf(stderr, "[3ds] entering SMS_main\n");
	SMS_main();
	fprintf(stderr, "[3ds] SMS_main returned\n");
	g_phase = 3;
	return NULL;
}

// The bottom screen's status text. Drawing it takes tens of milliseconds (the console draws
// every glyph with the CPU): on the game's core, at the main thread's priority, each redraw held
// the game thread that long, twice a second. It runs on core 1 (status_thread) when it can.
// The guard after MEM1 (patch 0030): logged when its changed words change.
extern "C" int port_mem1_guard_check(u32* first, u32* last, u32* count, u32 words[8]);
static void check_mem1_guard(uint32_t frame)
{
	static u32 lastCount;
	u32 first, last, count, w[8];
	if (!port_mem1_guard_check(&first, &last, &count, w) || count == lastCount)
		return;
	lastCount = count;
	fprintf(stderr, "[heap] written past MEM1's end (frame %lu): %lu words changed, from byte %lu to byte %lu past the end; at the first: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
	        (unsigned long)frame, (unsigned long)count, (unsigned long)first, (unsigned long)last, (unsigned long)w[0], (unsigned long)w[1],
	        (unsigned long)w[2], (unsigned long)w[3], (unsigned long)w[4], (unsigned long)w[5], (unsigned long)w[6], (unsigned long)w[7]);
	flush_log();
}
#if defined(SMS3DS_HEAPCHECK)
extern "C" void SMS3DS_HeapCheckPoll(uint32_t frame);  // heapcheck_3ds.cpp, HEAPCHECK=1 builds
#endif
#if defined(SMS3DS_HEAPMAP)
extern "C" void SMS3DS_HeapMapPoll(uint32_t frame);  // heapmap_3ds.cpp, HEAPMAP=1 builds
#endif
static void draw_status(const uint32_t* s) {
	check_mem1_guard(s[0]);
#if defined(SMS3DS_HEAPCHECK)
	SMS3DS_HeapCheckPoll(s[0]);
#endif
	static const char* const phase[] = {"waiting", "port_init", "SMS_main (running)", "SMS_main returned"};
	printf("\x1b[8;0Hphase: %-22s\nframes %6lu  batches %7lu\nverts %8lu  tris %8lu\n", phase[g_phase],
	       (unsigned long)s[0], (unsigned long)s[1], (unsigned long)s[2], (unsigned long)s[3]);
	if (g_phase == 2) {
		SceneState sc = read_scene();
		printf("\nscene: %-9s area %2u-%-2u next %2u-%-2u\nmovie %u  director %08lx\n",
		       app_state_name(sc.state), sc.curr_stage, sc.curr_scen, sc.next_stage, sc.next_scen,
		       sc.movie, (unsigned long)sc.director_vtbl);
		// Where Mario is, for autorun.txt's teleport.
		float p[3];
		int deg;
		if (sc.mar_state >= 0 && mario_where(p, &deg))
			printf("\x1b[14;0HMario %6.0f %6.0f %6.0f facing %3d ", p[0], p[1], p[2], deg);
		else
			printf("\x1b[14;0H%38s", "");
	}
	printf("\x1b[16;0Hdropped draws %lu\ncolours: %-14s\n", (unsigned long)pica_dropped(),
	       GX3DS_GetDebugColors() == 1 ? "debug (per draw)" : GX3DS_GetDebugColors() == 2 ? "opaque"
	       : GX3DS_GetDebugColors() == 3 ? "no alpha test" : "material");
	uint32_t cs[3];
	GX3DS_GetCopyStats(cs);
	printf("draws: %3lu before copy, %3lu after\ntexture copies/frame: %lu  \n", (unsigned long)cs[0],
	       (unsigned long)cs[1], (unsigned long)cs[2]);
	uint32_t ts[3];
	GX3DS_GetTexStats(ts);
	{
		int tst[2];
		GX3DS_TraceState(tst);
		printf("\x1b[23;0Htrace: %-8s %d written (sms/trace-N.txt)  ", tst[0] ? "ARMED" : "idle", tst[1]);
		static const char* const profState[] = {"idle: bottom right, low=game", "timing the CPU...", "GPU, pixels cut...", "GPU, object by object...", "game thread runs..."};
		const int ps = SMS3DS_ProfState();
		printf("\x1b[24;0Hprofile: %-28s", ps == 0 && !s_debugInput ? "idle" : profState[ps]);
	}
	printf("\x1b[22;0Htop shows: %s %d of %d%s\n", pica_view() ? "EFB copy" : "frame", pica_view(),
	       pica_view_count(), s_debugInput ? "  (touch top: next)" : "");
	printf("\x1b[20;0Htextures: %lu uploads, %lu KB\nEFB-copy texture draws: %lu   \n", (unsigned long)ts[0],
	       (unsigned long)(ts[1] >> 10), (unsigned long)ts[2]);
	float pf[11];
	GX3DS_GetPerf(pf);
	// Renderer profile (ms per frame, averaged over 60 frames): see gx3ds_backend.cpp.
	printf("\x1b[24;0Hframe %5.1fms %4.1ffps dec%5.1f oth%5.1f\n"
	       "tex %4.1f tev %4.1f xform %4.1f sub %4.1f\n"
	       "copy %4.1f present %4.1f  %4.0f draws  \n",
	       pf[6], pf[6] > 0 ? 1000.0f / pf[6] : 0.0f, pf[10], pf[7], pf[0], pf[1], pf[2], pf[3], pf[4], pf[5], pf[8]);
	uint32_t ps2[2];
	GX3DS_GetPathStats(ps2);
	printf("transform: %s  gpu %lu cpu %lu   \n", GX3DS_GetGpuTransform() ? "GPU" : "CPU", (unsigned long)ps2[0],
	       (unsigned long)ps2[1]);
	printf("\x1b[28;0HR %s, ZR %s  ", pad3ds_soft_r ? "soft" : "hard",
	       pad3ds_zr_opposite && pad3ds_soft_r ? "hard" : "soft");
	// No gfxSwapBuffers: citro3d swaps the top screen, and the console's bottom screen is
	// single-buffered, so writing back the CPU cache is enough.
	gfxFlushBuffers();
}

static Thread s_statusThread;
static volatile bool s_statusRun = true;
static void status_thread(void*) {
	while (s_statusRun) {
		// Twice a second, in 50 ms steps, so a quit does not wait half a second for this thread.
		for (int i = 0; i < 10 && s_statusRun; i++) svcSleepThread(50000000LL);
		if (!s_statusRun) break;
		if (sms3ds_suspended) continue;  // the HOME Menu is up: no drawing, no SD writes (core 1 is the system's)
		uint32_t s[7];
		GX3DS_GetStats(s);
		if (s_statusDraw) draw_status(s);
#if defined(SMS3DS_HEAPMAP)
		SMS3DS_HeapMapPoll(s[0]);  // (whether or not the status screen is drawn)
#endif
		if (s_recording) pad3ds_record_flush(SMS_DIR "/input.txt");
		static unsigned n;
		if (++n % 2 == 0) flush_log();  // the log's SD write, once a second, off the game's core too
	}
}

// Quitting: libctru's last step (__libctru_exit, weak) unmaps the linear heap and the app heap,
// then ends the process. The port's other threads are still alive then (the GX and render
// threads, the VI retrace timer, the game thread parked at PADRead), their stacks and data in
// those heaps, and one that woke in between faulted on its own stack (crash dumps 35 and 36: the
// render thread, then the retrace timer). When nothing runs in this process afterwards (no loader
// return address), the heaps are left to svcExitProcess, which stops every thread before it frees
// the process's memory; a loader that returns into the process gets them back first, as there.
// A fatal error on another thread (abort(): OSPanic, the GX layer's fatal(), a thread that could
// not be made; or exit()) ends the process through libctru's __appExit with the main loop still
// running, and libctru's own version lost the error: abort() does not flush stdio, so its message
// was still in the log's buffer when the SD card was closed, and hidExit unmapped HID's shared
// memory under the main loop, whose next hidScanInput faulted (crash dump 41, on the way back to
// Delfino Plaza after Bianco Hills' first episode). Here the log is written first, with the
// thread and the code addresses on its stack, and HID stays mapped (the process's end frees it).
static u32 s_mainThreadId;
extern "C" char __start__[], __exidx_start[];  // 3dsx.ld: code and read-only data
// PGO=gen builds (scripts/build_game_lib.sh): the profile's counts, written to sdmc:/sms/pgo/ while
// the SD card is still there. The build strips the objects' own folders from their file names.
extern "C" void SMS3DS_PgoDump(void) __attribute__((weak));
extern "C" const int SMS3DS_PgoStrip __attribute__((weak));
static void pgo_dump()
{
	if (!SMS3DS_PgoDump || !&SMS3DS_PgoStrip) return;
	mkdir(SMS_DIR "/pgo", 0777);
	char strip[16];
	snprintf(strip, sizeof strip, "%d", SMS3DS_PgoStrip);
	setenv("GCOV_PREFIX", SMS_DIR "/pgo", 1);
	setenv("GCOV_PREFIX_STRIP", strip, 1);
	SMS3DS_PgoDump();
	fprintf(stderr, "[3ds] PGO counts written to " SMS_DIR "/pgo\n");
}

extern "C" void __appExit(void)
{
	u32 id = 0;
	svcGetThreadId(&id, CUR_THREAD_HANDLE);
	if (id != s_mainThreadId) {
		fprintf(stderr, "[3ds] the process is ending from thread %lu, not the main thread (%lu): a fatal error there\n",
		        (unsigned long)id, (unsigned long)s_mainThreadId);
		// Words on this thread's stack that point into code or read-only data, nearest first: its
		// callers among them (build/elf-archive's ELF, addr2line).
		const u32* sp = (const u32*)__builtin_frame_address(0);
		const u32 lo = (u32)(uintptr_t)__start__, hi = (u32)(uintptr_t)__exidx_start;
		fprintf(stderr, "[3ds]   code addresses on its stack:");
		for (int i = 0, shown = 0; i < 256 && shown < 40; i++)
			if (sp[i] >= lo && sp[i] < hi && !(sp[i] & 3)) fprintf(stderr, " %08lx", (unsigned long)sp[i]), shown++;
		fputc('\n', stderr);
		dump_os_threads("at the fatal error");
	}
	pgo_dump();
	// aptExit before the SD card is closed, so that the log says whether it returned (after a close
	// from the HOME Menu the process did not end, somewhere past graphics).
	if (s_bottomOff && R_SUCCEEDED(gspLcdInit())) {  // (the backlight as the system left it)
		GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
		gspLcdExit();
	}
	fprintf(stderr, "[3ds] quit: aptExit\n");
	flush_log();
	aptExit();
	fprintf(stderr, "[3ds] quit: aptExit returned; the SD card and the service manager next\n");
	flush_log();
	archiveUnmountAll();
	fsExit();
	srvExit();
}

extern "C" {
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;
extern void (*__system_retAddr)(void);
void envDestroyHandles(void);
void __sync_fini(void);
void __libctru_exit(int rc)
{
	(void)rc;
	if (__system_retAddr) {
		u32 tmp = 0;
		svcControlMemory(&tmp, __ctru_linear_heap, 0, __ctru_linear_heap_size, MEMOP_FREE, (MemPerm)0);
		svcControlMemory(&tmp, __ctru_heap, 0, __ctru_heap_size, MEMOP_FREE, (MemPerm)0);
	}
	envDestroyHandles();
	__sync_fini();
	if (__system_retAddr) __system_retAddr();
	svcExitProcess();
}
}

// Out of heap (an operator new with no room). After two hours of play a console's heap was taken to
// 85 of its 86 MB, 71 MB in use and the rest in pieces, and recording Pianta Village's display lists
// found no block for a buffer: std::bad_alloc ended the game. A reserve is held from the start: the
// first failure gives it back (the allocation is tried again, in its room), and the GX thread then
// empties its caches between two frames, as for a new stage, and takes the reserve again
// (SMS3DS_MemReserveSpent, SMS3DS_MemReserveRestore). Only with the reserve spent does the
// allocation fail as before (the process ends: the [3ds] exiting lines name the thread and its stack).
static const size_t kMemReserve = 4u << 20;
// libctru's split of the application's memory (its weak default: 32 MB linear, the rest the heap).
// Linear memory (textures, vertex pages, GPU buffers, the texture pack's read-ahead) never fell under
// 6.3 MB free in a long console session, and the read-ahead it held then gives itself back under 4 MB;
// the heap ran out after Sand Bird (79 of 83.5 MB in use, #222). 3 MB moved: the heap gets 84 MB.
// 27.7 MB (#228) was too tight: stage loads ran linear memory out and textures went unmade (Bianco
// Hills' third episode's goop map came up fully covered); those now make the read-ahead give way.
// #300: MEM1 shrank by 3 MB (sms-port patch 0059) and linear memory, whose lowest was then 3.1 MB free
// on a console tour against the heap's ~10 MB, takes those 3 MB: the heap stays the size it was.
extern "C" { u32 __ctru_linear_heap_size = 32u << 20; }
static void* s_memReserve;
static volatile int s_memReserveSpent;
// The reserve given back, if it is held (1): operator new's handler, and a thread start that found no
// room for its stack (sms-port patch 0058, os_thread.cpp).
extern "C" int SMS3DS_MemReserveGiveBack(const char* why)
{
	if (!s_memReserve) return 0;
	const struct mallinfo mi = mallinfo();
	free(s_memReserve);
	s_memReserve = nullptr;
	s_memReserveSpent = 1;
	fprintf(stderr, "[mem] out of memory for %s (%lu KB in use, arena %lu of %lu KB): the %lu KB reserve given back, the "
	        "caches to be emptied\n", why, (unsigned long)mi.uordblks >> 10, (unsigned long)mi.arena >> 10,
	        (unsigned long)__ctru_heap_size >> 10, (unsigned long)(kMemReserve >> 10));
	return 1;
}
static void out_of_memory()
{
	if (SMS3DS_MemReserveGiveBack("an allocation")) return;  // (operator new tries again)
	const struct mallinfo mi = mallinfo();
	fprintf(stderr, "[mem] out of memory: %lu KB in use, arena %lu of %lu KB (the rest free in pieces too small), no reserve left\n",
	        (unsigned long)mi.uordblks >> 10, (unsigned long)mi.arena >> 10, (unsigned long)__ctru_heap_size >> 10);
	fflush(stderr);
	std::set_new_handler(nullptr);
}
// The GX thread (gx3ds_backend.cpp), between two frames: whether the reserve went, and taking it again
// once its caches are emptied. Emptied once either way: when the reserve finds no room, the GX thread
// used to empty its caches again every frame, everything recorded and uploaded again each time, 2 fps
// for the rest of the session (#222) while 69 of 83 MB were in use. The next stage clear (with the
// stage left behind freed, the most room there is) tries the reserve again (SMS3DS_MemReserveRetake).
extern "C" int SMS3DS_MemReserveSpent(void) { return s_memReserveSpent; }
extern "C" void SMS3DS_MemReserveRestore(void)
{
	s_memReserveSpent = 0;
	if (s_memReserve) return;
	s_memReserve = malloc(kMemReserve);
	const struct mallinfo mi = mallinfo();
	fprintf(stderr, "[mem] caches emptied: %lu KB in use, arena %lu KB; the reserve %s\n", (unsigned long)mi.uordblks >> 10,
	        (unsigned long)mi.arena >> 10,
	        s_memReserve ? "taken again" : "not taken again (no room; tried again at the next stage clear): a failure before then ends the game");
}
// The stage clear (SMS3DS_StageClear): the reserve taken again if an emergency left it given back.
static void SMS3DS_MemReserveRetake(void)
{
	if (s_memReserve) return;
	s_memReserve = malloc(kMemReserve);
	fprintf(stderr, "[mem] the stage clear: the reserve %s\n", s_memReserve ? "taken again" : "still not taken again (no room)");
}

// ---- Before the game: the disc image, and the one-time texture pass ----
// Both use libctru's text console on both screens; the streams it takes over (stdout, stderr and
// their buffering) are put back afterwards, so the log and the HUD's bottom screen are as before.
struct StartupScreens {
	PrintConsole top, bottom;
	const devoptab_t* out;
	const devoptab_t* err;
	StartupScreens() {
		out = devoptab_list[STD_OUT];
		err = devoptab_list[STD_ERR];
		fflush(stderr);
		consoleInit(GFX_TOP, &top);
		consoleInit(GFX_BOTTOM, &bottom);
	}
	void restore(char* logBuf, size_t logBufSize) {
		consoleClear();
		consoleSelect(&top);
		consoleClear();
		gfxFlushBuffers();
		gfxSwapBuffers();
		gspWaitForVBlank();
		devoptab_list[STD_OUT] = out;
		devoptab_list[STD_ERR] = err;
		setvbuf(stderr, logBuf, _IOFBF, logBufSize);
		// As gfxInitDefault left them; the renderer and the HUD set their own from here.
		gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
		gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
		gfxSetDoubleBuffering(GFX_TOP, true);
		gfxSetDoubleBuffering(GFX_BOTTOM, true);
	}
};

static void startup_present() {
	gfxFlushBuffers();
	gfxSwapBuffers();
	gspWaitForVBlank();
}

// The first run's passes (the textures, then the maps) share one set of text screens, handed back to
// the renderer once both are done: set up again straight after being handed back, the maps' stayed
// black. HOME is off meanwhile (a press asked the pass to stop, and the game then started without it).
alignas(StartupScreens) static unsigned char s_screensMem[sizeof(StartupScreens)];
static StartupScreens* s_screens;
static StartupScreens& startup_screens(char* logBuf, size_t logBufSize) {
	if (!s_screens) {
		s_screens = new (s_screensMem) StartupScreens;
		devoptab_list[STD_ERR] = s_screens->err;  // (the log stays on the SD card: the consoles take stdout)
		setvbuf(stderr, logBuf, _IOFBF, logBufSize);
		aptSetHomeAllowed(false);
	}
	consoleSelect(&s_screens->bottom);
	consoleClear();
	consoleSelect(&s_screens->top);
	consoleClear();
	return *s_screens;
}
static void startup_screens_done(char* logBuf, size_t logBufSize) {
	if (!s_screens) return;
	s_screens->restore(logBuf, logBufSize);
	s_screens->~StartupScreens();
	s_screens = nullptr;
	aptSetHomeAllowed(true);
}

// The disc image is missing or another game's: say so on both screens until START, then quit.
static void startup_disc_error(const char* found) {
	StartupScreens sc;
	consoleSelect(&sc.top);
	printf("\n  SMS-3DS cannot start: no disc image\n\n");
	if (found)
		printf("  The file at sd:/sms/GMSE01.iso is not the\n"
		       "  North American release of the game:\n"
		       "  its game ID is %s, GMSE01 is needed.\n\n", found);
	else
		printf("  No disc image was found at\n\n"
		       "      sd:/sms/GMSE01.iso\n\n");
	printf("  SMS-3DS plays from a disc image of your own\n"
	       "  copy of the game (North American release,\n"
	       "  game ID GMSE01), kept on the SD card.\n\n"
	       "  Put it in the sms folder on the SD card,\n"
	       "  named GMSE01.iso, then start SMS-3DS again.\n"
	       "  README.md has the details.\n");
	consoleSelect(&sc.bottom);
	printf("\n\n\n\n\n\n\n\n\n\n\n\n\n          Press START to exit.\n");
	fprintf(stderr, "[3ds] no usable disc image at " DISC_PATH " (%s): the player told, quitting\n", found ? found : "missing");
	flush_log();
	while (aptMainLoop()) {
		hidScanInput();
		if (hidKeysDown() & KEY_START) break;
		startup_present();
	}
	flush_log();
	gfxExit();
	_exit(0);
}

// texprep's threads, one on each core (core 0's below the main thread's priority), while the main
// thread redraws the progress every 250 ms.
static PrintConsole* s_startupBottom;
static u64 s_startupT0;
static void startup_draw() {
	TexprepStats s{};
	char file[64] = "";
	texprepLive(&s, file, sizeof file);
	consoleSelect(s_startupBottom);
	const unsigned pct = s.files ? unsigned(s.filesDone * 100u / s.files) : 0;
	char bar[33];
	for (int i = 0; i < 32; i++) bar[i] = i < int(pct * 32 / 100) ? '#' : '.';
	bar[32] = 0;
	const unsigned secs = unsigned((osGetTime() - s_startupT0) / 1000);
	printf("\x1b[8;1H  Preparing textures: %3u%%\x1b[K\n\n   [%s]\x1b[K\n\n", pct, bar);
	printf("  Disc files: %u of %u\x1b[K\n", unsigned(s.filesDone), unsigned(s.files));
	printf("  Textures prepared: %u\x1b[K\n", unsigned(s.written));
	printf("  Time so far: %u:%02u\x1b[K\n\n", secs / 60, secs % 60);
	const char* base = strrchr(file, '/');
	printf("  %.36s\x1b[K\n", base ? base + 1 : file);
	startup_present();
}

static void startup_parallel(void (*fn)(void*), void* arg, int n) {
	Thread t[3] = {nullptr, nullptr, nullptr};
	const int cores[3] = {0, 2, 1};
	for (int i = 0; i < n && i < 3; i++) t[i] = threadCreate(fn, arg, 64u << 10, i == 0 ? 0x31 : 0x30, cores[i], false);
	if (!t[0]) fn(arg);  // (no thread on core 0: the main thread works instead)
	for (Thread& x : t) {
		if (!x) continue;
		// (A timeout's result, 0x09401BFE, is not R_FAILED: wait on while that is what came back.)
		while (R_DESCRIPTION(threadJoin(x, 250000000ULL)) == RD_TIMEOUT) {
			startup_draw();
			if (!aptMainLoop()) texprepStop();  // (the player closed the software from the HOME Menu)
		}
		threadFree(x);
	}
}

// The bottom screen map's markers (sdmc:/sms/etc1/markers.bin, mapview_3ds.cpp): made from a few of the
// disc image's archives when missing or from another version, by the CIA tool on the PC or here (about a
// second). Without it the map marks shines with a drawn star and nothing else.
static void startup_markers() {
	if (FILE* f = fopen("sdmc:/sms/etc1/" TEXPREP_MARK_NAME, "rb")) {
		TexprepMarkHeader hd;
		const bool ok = fread(&hd, sizeof hd, 1, f) == 1 && pack::headerOk(hd.magic, hd.version, "MRKS", TEXPREP_MARK_VERSION) &&
		                hd.count == TEXPREP_MARK_COUNT;
		fclose(f);
		if (ok) return;
	}
	const u64 t0 = osGetTime();
	const char* fail = texprepMarkers(DISC_PATH, "sdmc:/sms/etc1");
	fprintf(stderr, "[3ds] map markers: %s, in %u ms\n", fail ? fail : "made", unsigned(osGetTime() - t0));
}
// The map's water patterns beside them (texprepWater), the same way
static void startup_water() {
	if (FILE* f = fopen("sdmc:/sms/etc1/" TEXPREP_WATER_NAME, "rb")) {
		TexprepWaterHeader hd;
		const bool ok = fread(&hd, sizeof hd, 1, f) == 1 && pack::headerOk(hd.magic, hd.version, "WTRS", TEXPREP_WATER_VERSION) &&
		                hd.count == TEXPREP_WATER_COUNT;
		fclose(f);
		if (ok) return;
	}
	const u64 t0 = osGetTime();
	const char* fail = texprepWater(DISC_PATH, "sdmc:/sms/etc1");
	fprintf(stderr, "[3ds] map water patterns: %s, in %u ms\n", fail ? fail : "made", unsigned(osGetTime() - t0));
}

// etc1_textures (on) reads the game's compressed textures from sdmc:/sms/etc1/etc1.pak, made from
// the player's disc image: by the CIA tool on the PC, or here the first time the game starts
// without one, before anything else runs, on all three cores. Shown on both screens meanwhile.
static void startup_texture_pass(char* logBuf, size_t logBufSize) {
	char v[8];
	if (setting_value(s_settingsPath, "etc1_textures", v, sizeof v) && strcmp(v, "off") == 0) return;
	// autorun.txt texprep_force = on (testing): the pack made again.
	const bool force = setting_value(SMS_DIR "/autorun.txt", "texprep_force", v, sizeof v) && strcmp(v, "on") == 0;
	if (FILE* f = force ? nullptr : fopen("sdmc:/sms/etc1/" TEXPREP_PACK_NAME, "rb")) {
		TexprepPackHeader hd;
		const bool ok = fread(&hd, sizeof hd, 1, f) == 1 && pack::headerOk(hd.magic, hd.version, "ETCP", TEXPREP_PACK_VERSION);
		fclose(f);
		if (ok) return;
		fprintf(stderr, "[3ds] ETC1 pack from another version: made again\n");
	}
	StartupScreens& sc = startup_screens(logBuf, logBufSize);
	printf("\n  SMS-3DS: one-time texture preparation\n\n"
	       "  The game's textures are being converted from\n"
	       "  your disc image into a form the 3DS draws\n"
	       "  faster, and saved on the SD card\n"
	       "  (sms/etc1/etc1.pak).\n\n"
	       "  This only happens once: you won't see this\n"
	       "  screen again. The game starts by itself\n"
	       "  when it's done.\n\n"
	       "  Please don't turn off the console, press\n"
	       "  HOME or take out the SD card until then.\n");
	consoleSelect(&sc.bottom);
	printf("\n\n  Reading the disc image...\n");
	startup_present();
	const bool limit = R_SUCCEEDED(APT_SetAppCpuTimeLimit(80));  // (core 1: the system's, 80% ours)
	s_startupBottom = &sc.bottom;
	s_startupT0 = osGetTime();
	TexprepStats st{};
	fprintf(stderr, "[3ds] first run: making the ETC1 pack from " DISC_PATH " on %d cores\n", limit ? 3 : 2);
	flush_log();
	const char* fail = texprepRun(DISC_PATH, "sdmc:/sms/etc1", limit ? 3 : 2, startup_parallel, &st);
	const unsigned secs = unsigned((osGetTime() - s_startupT0) / 1000);
	fprintf(stderr, "[3ds] first run: %s: %u textures, %u encoded (%u KB, %u with the thorough encoder, %u shared level 0s told apart by their levels), in %u s (summed over the threads: read %u ms, "
	        "unpack %u, encode %u, write %u)\n", fail ? fail : "pack made", unsigned(st.found), unsigned(st.written), unsigned(st.bytesWritten >> 10),
	        unsigned(st.thorough), unsigned(st.ambiguous), secs, unsigned(st.msRead), unsigned(st.msUnpack), unsigned(st.msEncode), unsigned(st.msWrite));
	flush_log();
	if (fail) {
		consoleSelect(&sc.bottom);
		consoleClear();
		printf("\n  The textures could not be prepared:\n  %s.\n\n"
		       "  The game starts anyway, with its\n  textures as they are (slower).\n"
		       "  It tries again next time.\n\n  Press A to continue.\n", fail);
		while (aptMainLoop()) {
			hidScanInput();
			if (hidKeysDown() & KEY_A) break;
			startup_present();
		}
	}
}

// The bottom screen's maps (#89): drawn from the player's disc image the first time the game starts
// without sdmc:/sms/maps/maps.pak (or with one of another version), after the texture pack, which they
// draw their textures from. On the three cores, the drawing on the GPU; about 5 minutes on a New 3DS.
// The map step's threads are made once and kept: making them per call took their stacks (256 KB
// each, a map's drawing goes deeper than a texture's encode) from the heap thousands of times,
// between the maps' own buffers, and left it in pieces too small for the next map.
struct MapWorker {
	Thread t = nullptr;
	LightEvent go, done;
	void (*fn)(void*) = nullptr;
	void* arg = nullptr;
	volatile bool quit = false;
};
static MapWorker s_mapWorkers[4];  // 0-2 share a map's work, 3 reads the next disc file ahead
static void map_worker_main(void* p) {
	MapWorker& w = *static_cast<MapWorker*>(p);
	for (;;) {
		LightEvent_Wait(&w.go);
		if (w.quit) return;
		w.fn(w.arg);
		LightEvent_Signal(&w.done);
	}
}
static bool map_workers_start(int n) {
	const int cores[4] = {0, 2, 1, 1};
	for (int i = 0; i < 4; i++) {
		if (i < 3 && i >= n) continue;
		MapWorker& w = s_mapWorkers[i];
		LightEvent_Init(&w.go, RESET_ONESHOT);
		LightEvent_Init(&w.done, RESET_ONESHOT);
		w.quit = false;
		w.t = threadCreate(map_worker_main, &w, i == 3 ? 64u << 10 : 256u << 10, i == 0 ? 0x31 : 0x30, cores[i], false);
		if (!w.t && i == 3) w.t = threadCreate(map_worker_main, &w, 64u << 10, 0x30, 0, false);
		if (!w.t) return false;
	}
	return true;
}
static void map_workers_stop() {
	for (MapWorker& w : s_mapWorkers) {
		if (!w.t) continue;
		w.quit = true;
		LightEvent_Signal(&w.go);
		threadJoin(w.t, U64_MAX);
		threadFree(w.t);
		w.t = nullptr;
	}
}
// The bottom screen during the maps (as the texture pass's): redrawn from the wait below, every 250 ms
static PrintConsole* s_mapScreen;
static void map_progress_draw() {
	MapprepStats st{};
	char name[32] = "";
	mapprepLive(&st, name, sizeof name);
	consoleSelect(s_mapScreen);
	const unsigned pct = st.maps ? unsigned(st.mapsDone * 100u / st.maps) : 0;
	char bar[33];
	for (int i = 0; i < 32; i++) bar[i] = i < int(pct * 32 / 100) ? '#' : '.';
	bar[32] = 0;
	const unsigned secs = unsigned((osGetTime() - s_startupT0) / 1000);
	printf("\x1b[8;1H  Preparing maps: %3u%%\x1b[K\n\n   [%s]\x1b[K\n\n", pct, bar);
	printf("  Maps: %u of %u\x1b[K\n", unsigned(st.mapsDone), unsigned(st.maps));
	printf("  Time so far: %u:%02u\x1b[K\n\n", secs / 60, secs % 60);
	printf("  %.36s\x1b[K\n", name);
	gfxFlushBuffers();
	gfxSwapBuffers();  // (no wait for the blank: the workers are waiting on this thread)
}
static void map_parallel(void (*fn)(void*), void* arg, int n) {
	int used = 0;
	for (int i = 0; i < n && i < 3; i++) {
		MapWorker& w = s_mapWorkers[i];
		if (!w.t) break;
		w.fn = fn, w.arg = arg;
		LightEvent_Signal(&w.go);
		used++;
	}
	if (!used) fn(arg);
	// stderr's 64 KB buffer is handed on by the main loop once a second, and there is none during the
	// maps: here it is, across the steps (with the GPU no one step takes 10 s, and the log stayed
	// in the buffer for minutes)
	static u64 last = 0, lastFlush = 0;
	if (!last) last = lastFlush = osGetTime();
	for (int i = 0; i < used; i++) {
		for (;;) {
			if (!LightEvent_WaitTimeout(&s_mapWorkers[i].done, 250000000LL)) break;  // non-zero: timed out
			if (!aptMainLoop()) mapprepStop();
			if (s_mapScreen) map_progress_draw();
			if (osGetTime() - last >= 10000) {
				MapprepStats st{};
				char name[32];
				mapprepLive(&st, name, sizeof name);
				fprintf(stderr, "[3ds] mapprep: %u of %u maps, at %s, %u s\n", unsigned(st.mapsDone), unsigned(st.maps), name, unsigned((osGetTime() - s_startupT0) / 1000));
				flush_log();
				last = lastFlush = osGetTime();
			} else if (osGetTime() - lastFlush >= 1000) {
				flush_log();
				lastFlush = osGetTime();
			}
		}
	}
}
static void* map_reader_start(void (*fn)(void*), void* arg) {
	MapWorker& w = s_mapWorkers[3];
	if (!w.t) return nullptr;
	w.fn = fn, w.arg = arg;
	LightEvent_Signal(&w.go);
	return &w;
}
static void map_reader_join(void* p) { LightEvent_Wait(&static_cast<MapWorker*>(p)->done); }
static void startup_map_pass(char* logBuf, size_t logBufSize) {
	if (FILE* f = fopen("sdmc:/sms/maps/" MAPPREP_PACK_NAME, "rb")) {
		MapprepPackHeader hd;
		const bool ok = fread(&hd, sizeof hd, 1, f) == 1 && pack::headerOk(hd.magic, hd.version, "MAPP", MAPPREP_PACK_VERSION);
		fclose(f);
		if (ok) return;
		fprintf(stderr, "[3ds] mapprep: map pack from another version: made again\n");
	}
	const int threads = 3;
	setenv("MAPPREP_GPU", "replace", 1);
	mapprepSetGpuDraw(mapGpuDraw);
	mapprepSetGpuHas(mapGpuHas);  // (textures in the texture pack drawn from it, compressed, not built here)
	// (the GPU side's own: vertex buffer 1 MB, readback 2 MB, the strips handed back 0.8 MB, and the textures
	// VRAM can't hold, read compressed from the texture pack, with their staging)
	const size_t gpuLinear = 9u << 20;
	const bool limit = threads >= 3 && R_SUCCEEDED(APT_SetAppCpuTimeLimit(80));
	// The map area: the maps' buffers in memory set aside once, before the first, and given back whole by
	// each map (from the heap between maps, they left it in pieces too small for the next: out of memory
	// after about 60 maps with half the heap free). Most of the linear heap, which nothing uses before the
	// game starts, and a block of the heap; the heap keeps the archive slots and a margin for small things.
	const size_t linBytes = linearSpaceFree() > gpuLinear + (1u << 20) ? linearSpaceFree() - (512u << 10) - gpuLinear : 0;
	void* lin = linBytes ? linearAlloc(linBytes) : nullptr;
	if (lin) mapprepArenaAdd(lin, linBytes);
	struct mallinfo mi = mallinfo();
	const size_t heapLeft = size_t(__ctru_heap_size) - size_t(mi.arena) + size_t(mi.fordblks);
	// (a map's own small allocations take about 3 MB of heap besides the slots)
	const size_t keep = mapprepSharedBytes(DISC_PATH) + (8u << 20);
	size_t heapBytes = heapLeft > keep + (8u << 20) ? heapLeft - keep : 0;
	void* heapArea = nullptr;
	while (heapBytes >= (8u << 20) && !(heapArea = malloc(heapBytes))) heapBytes -= 1u << 20;
	if (heapArea) mapprepArenaAdd(heapArea, heapBytes);
	fprintf(stderr, "[3ds] mapprep: map area %u MB of linear and %u MB of heap (%u MB kept for the archive slots and small things)\n",
	        unsigned((lin ? linBytes : 0) >> 20), unsigned(heapArea ? heapBytes >> 20 : 0), unsigned(keep >> 20));
	mi = mallinfo();
	fprintf(stderr, "[3ds] mapprep: %d threads%s; heap in use %u MB of %u, linear free %u MB before\n", threads,
	        threads >= 3 && !limit ? " (core 1 refused)" : "", unsigned(mi.uordblks >> 20), unsigned(__ctru_heap_size >> 20),
	        unsigned(linearSpaceFree() >> 20));
	flush_log();
	s_startupT0 = osGetTime();
	const bool workers = map_workers_start(threads);
	if (workers) mapprepSetReader(map_reader_start, map_reader_join);
	// Both screens say what is happening (as the texture pass's do); the log stays on the SD card: the text
	// console takes stdout only, stderr and its buffer given back to the log
	StartupScreens& sc = startup_screens(logBuf, logBufSize);
	printf("\n  SMS-3DS: one-time map preparation\n\n"
	       "  Maps of every stage for the bottom screen\n"
	       "  are being drawn from your disc image and\n"
	       "  saved on the SD card (sms/maps/maps.pak).\n\n"
	       "  This only happens once: you won't see this\n"
	       "  screen again. The game starts by itself\n"
	       "  when it's done.\n\n"
	       "  Please don't turn off the console, press\n"
	       "  HOME or take out the SD card until then.\n");
	s_mapScreen = &sc.bottom;
	map_progress_draw();
	MapprepStats st{};
	const char* fail = mapprepRun(DISC_PATH, "sdmc:/sms/maps", threads, map_parallel, 0, &st);
	s_mapScreen = nullptr;
	mapprepSetReader(nullptr, nullptr);
	map_workers_stop();
	mapGpuEnd(), mapprepSetGpuDraw(nullptr), mapprepSetGpuHas(nullptr);  // (its citro3d session closed before the renderer's starts)
	size_t areaTotal = 0, areaPeak = 0;
	mapprepArenaInfo(&areaTotal, &areaPeak, nullptr);
	mapprepArenaClear();
	if (lin) linearFree(lin);
	free(heapArea);
	fprintf(stderr, "[3ds] mapprep: map area peak %u of %u MB\n", unsigned(areaPeak >> 20), unsigned(areaTotal >> 20));
	if (!workers) fprintf(stderr, "[3ds] mapprep: a worker thread was refused\n");
	mi = mallinfo();
	fprintf(stderr, "[3ds] mapprep: %s: %u of %u maps, %u blocks, %u KB, in %u s (maps %u ms summed over the threads), "
	        "%u left out (no room), heap arena %u MB (in use %u MB after), linear free %u MB after\n", fail ? fail : "pack made", unsigned(st.mapsDone), unsigned(st.maps), unsigned(st.blocks),
	        unsigned(st.bytesWritten >> 10), unsigned((osGetTime() - s_startupT0) / 1000), unsigned(st.msMaps), unsigned(st.skipped), unsigned(mi.arena >> 20),
	        unsigned(mi.uordblks >> 20), unsigned(linearSpaceFree() >> 20));
	flush_log();
}

// The disc's vertex geometry (platform/3ds/vertprep): the GameCube display lists decoded once into the
// packed PICA layout the game draws from, saved as sms/verts.pak, so the game loads a stage's geometry
// at the stage change instead of decoding it every session (gx3ds_vertpak.cpp serves it when autorun
// vertpak = on). Made the first time the game starts without the pack, or with one of another version,
// like the texture and map packs. A third pass, after the maps, so the map step's big buffers are freed.
static PrintConsole* s_vertScreen;
static void vertprep_progress(void* arg, uint32_t done, uint32_t total) {
	(void)arg;
	if (s_vertScreen) {
		consoleSelect(s_vertScreen);
		if (done % 8 == 0 || done == total) printf(".");  // a growing line: the pass is alive (single core)
	}
	startup_present();
}
static void startup_vertex_pass(char* logBuf, size_t logBufSize) {
	char v[8];
	// Made whenever it is missing or a version mismatch (or forced for testing), like the texture and map
	// packs -- not gated on a setting. (vertprep_force = on remakes it even when present and current.)
	const bool force = setting_value(SMS_DIR "/autorun.txt", "vertprep_force", v, sizeof v) && strcmp(v, "on") == 0;
	if (FILE* f = force ? nullptr : fopen(SMS_DIR "/verts.pak", "rb")) {
		char magic[4] = {0};
		uint32_t version = 0;
		const bool ok = fread(magic, 1, 4, f) == 4 && fread(&version, 4, 1, f) == 1 &&
		                pack::headerOk(magic, version, vertprep::kMagic, vertprep::kVersion);
		fclose(f);
		if (ok) return;
		fprintf(stderr, "[3ds] vertprep: vertex pack from another version: made again\n");
	}
	StartupScreens& sc = startup_screens(logBuf, logBufSize);
	printf("\n  SMS-3DS: one-time vertex preparation\n\n"
	       "  The stages' geometry is being decoded from\n"
	       "  your disc image into the form the 3DS draws\n"
	       "  and saved on the SD card (sms/verts.pak).\n\n"
	       "  This only happens once: you won't see this\n"
	       "  screen again. The game starts by itself\n"
	       "  when it's done.\n\n"
	       "  Please don't turn off the console, press\n"
	       "  HOME or take out the SD card until then.\n");
	consoleSelect(&sc.bottom);
	printf("\n\n  Reading the disc image");
	startup_present();
	s_vertScreen = &sc.bottom;
	s_startupT0 = osGetTime();
	fprintf(stderr, "[3ds] first run: making the vertex pack from " DISC_PATH "\n");
	flush_log();
	vertprep::VertprepStats st{};
	const char* fail = vertprep::run(DISC_PATH, SMS_DIR, &st, vertprep_progress, nullptr);
	s_vertScreen = nullptr;
	const unsigned secs = unsigned((osGetTime() - s_startupT0) / 1000);
	fprintf(stderr, "[3ds] first run: %s: %llu models, %u lists, %u poisoned, %u groups, %u KB, in %u s\n",
	        fail ? fail : "vertex pack made", (unsigned long long)st.models, st.lists, st.poisoned, st.groups,
	        unsigned(st.bytesWritten >> 10), secs);
	flush_log();
	if (fail) {
		consoleSelect(&sc.bottom);
		consoleClear();
		printf("\n  The vertex geometry could not be prepared:\n  %s.\n\n"
		       "  The game starts anyway; it decodes its\n  geometry as before.\n"
		       "  It tries again next time.\n\n  Press A to continue.\n", fail);
		while (aptMainLoop()) {
			hidScanInput();
			if (hidKeysDown() & KEY_A) break;
			startup_present();
		}
	}
}

// The disc image: there, and this game (its first 6 bytes, the game ID).
static void startup_check_disc() {
	FILE* f = fopen(DISC_PATH, "rb");
	if (!f) startup_disc_error(nullptr);
	char id[7] = {0};
	const bool read = fread(id, 1, 6, f) == 6;
	fclose(f);
	if (!read || memcmp(id, "GMSE01", 6) != 0) {
		for (char& c : id)
			if (c && (c < 32 || c > 126)) c = '?';
		startup_disc_error(read ? id : "unreadable");
	}
}

int main()
{
	std::set_new_handler(out_of_memory);
	s_memReserve = malloc(kMemReserve);
	s_launchMs = osGetTime();
	svcGetThreadId(&s_mainThreadId, CUR_THREAD_HANDLE);  // (__appExit: who ended the process)
	osSetSpeedupEnable(true);
	gfxInitDefault();

	// Everything the port prints goes to the SD card (sdmc:/sms/log.txt).
	// The previous run's log is kept as log-prev.txt (FAT's rename does not replace a file).
	remove(SMS_DIR "/log-prev.txt");
	rename(LOG_PATH, SMS_DIR "/log-prev.txt");
	log_start();
	// A 64 KB buffer, handed on once a second by the main loop (flush_log). Unbuffered, every line
	// was its own write: slow, and garbled when threads wrote at once. A crash loses at most the
	// last second (Luma's crash dump has the rest).
	static char logBuf[64 << 10];
	setvbuf(stderr, logBuf, _IOFBF, sizeof logBuf);
	settings_for_run();
	startup_check_disc();
	startup_texture_pass(logBuf, sizeof logBuf);
	startup_markers();
	startup_water();
	startup_map_pass(logBuf, sizeof logBuf);
	startup_vertex_pass(logBuf, sizeof logBuf);
	startup_screens_done(logBuf, sizeof logBuf);
	{  // the stage's map under the bottom screen's HUD (mapview_3ds.cpp); autorun map_view = off: none, the
	   // HUD redrawn only where it changes, for timing what the map's full redraw costs
		char v[8];
		if (!(setting_value(SMS_DIR "/autorun.txt", "map_view", v, sizeof v) && strcmp(v, "off") == 0)) SMS3DS_MapInit();
		else fprintf(stderr, "[map] off (autorun map_view)\n");
		if (setting_value(SMS_DIR "/autorun.txt", "bottom_skip", v, sizeof v) && strcmp(v, "off") == 0) pica_set_bottom_skip(0);
	}
	// The top screen belongs to the renderer (platform/3ds/pica, citro3d on the game thread). The
	// bottom one shows the HUD (settings.txt hud_screen, bottom by default: the renderer
	// draws it there, double-buffered in RGB565), or with hud_screen = top this status text.
	{
		char v[12];
		// gpu_projective (on by default): draws with projective texgens (shadows, the sea, Bowser's hot
		// tub's water) on the GPU path, through shaders/gx_proj.v.pica, in place of the CPU path; off
		// leaves them on the CPU path. Before the renderer starts: pica_init loads that shader.
		if (!(setting_value(s_settingsPath, "gpu_projective", v, sizeof v) && strcmp(v, "off") == 0))
			pica_set_projective_shader(1);
		const bool hudBottom = !(setting_value(s_settingsPath, "hud_screen", v, sizeof v) && strcmp(v, "top") == 0);
		s_hudBottomCfg = hudBottom;
		s_touchScreen = !(setting_value(s_settingsPath, "touch_screen", v, sizeof v) && strcmp(v, "off") == 0);
		if (hudBottom) fprintf(stderr, "[3ds] touch screen in the stages: %s (touch_screen)\n", s_touchScreen ? "on" : "off");
		if (hudBottom) {
			gfxSetScreenFormat(GFX_BOTTOM, GSP_RGB565_OES);
			gfxSetDoubleBuffering(GFX_BOTTOM, true);
			s_statusDraw = false;
			GX3DS_SetHudScreen(1);
			// hud_redraw: always by default. With the map under the HUD, "changes" needs the HUD's own layer
			// and a redraw cache (224 KB of VRAM): console tour of 22 Dec, Delfino Plaza 3.4 ms faster
			// without them (vertices kept in VRAM 44% -> 60% of what its draws read), the other stages
			// 0.3-0.9 ms slower.
			GX3DS_SetHudRedraw(!(setting_value(s_settingsPath, "hud_redraw", v, sizeof v) && strcmp(v, "changes") == 0));
		} else {
			consoleInit(GFX_BOTTOM, NULL);
		}
		// Stereoscopic 3D (#87): while the 3D slider is up, each frame is drawn a second time for the
		// right eye. stereo = off: the slider does nothing.
		{
			const bool stereo = !(setting_value(s_settingsPath, "stereo", v, sizeof v) && strcmp(v, "off") == 0);
			GX3DS_SetStereo(stereo);
			if (setting_value(SMS_DIR "/autorun.txt", "stereo_slider", v, sizeof v)) {  // (testing: Azahar's slider stays down)
				pica_force_slider_3d((float)atof(v));
				fprintf(stderr, "[3ds] autorun: the 3D slider read as %s (stereo_slider)\n", v);
			}
			fprintf(stderr, "[3ds] stereoscopic 3D: %s (stereo)\n", stereo ? "on while the 3D slider is up" : "off");
		}
		// The top screen's framebuffers in VRAM (#210): the frame's transfer to the screen is cheaper
		// for the GPU there (two buffers, 562 KB; in 3D one an eye, which may tear). screen_vram =
		// off: libctru's, in FCRAM.
		if (setting_value(s_settingsPath, "screen_vram", v, sizeof v) && strcmp(v, "off") == 0) pica_set_screen_vram(0);
		// Both screens' pictures sent in one transfer (#219): each GSP job after the frame's first waits
		// for GSP's turn on core 1, about 1.5 ms before the second screen's. Costs about 525 KB of VRAM
		// (a console tour, 12-22: frames 0.26 ms faster on average, resident vertices 230-430 KB fewer).
		// screen_copy = one (the default); two: a transfer a screen.
		pica_set_screen_copy_one(!(setting_value(s_settingsPath, "screen_copy", v, sizeof v) && strcmp(v, "two") == 0));
		// [lossy] The screens' pictures and buffers in RGB565 rather than RGB8 (docs/LOSSY.md): about
		// 506 KB of VRAM given to the texture pool (with screen_copy = one), and lighter screen
		// transfers. screen_bits = 16 (the default); 24: RGB8. screen_dither = on (the default): the
		// top screen's picture dithered as it is written, so gradients grain rather than band.
		{
			const bool bits24 = setting_value(s_settingsPath, "screen_bits", v, sizeof v) && strcmp(v, "24") == 0;
			pica_set_screen_bits(bits24 ? 24 : 16);
			const bool dither = !(setting_value(s_settingsPath, "screen_dither", v, sizeof v) && strcmp(v, "off") == 0);
			pica_set_screen_dither(dither);
			if (!bits24)
				fprintf(stderr, "[3ds] the screens' pictures in RGB565%s (screen_bits, lossy)\n", dither ? ", dithered" : "");
		}
		fprintf(stderr, "[3ds] HUD on the %s screen (hud_screen)\n", hudBottom ? "bottom" : "top");
		s_touchFludd = hudBottom && !(setting_value(s_settingsPath, "touch_fludd", v, sizeof v) && strcmp(v, "off") == 0);
		s_healthAlways = hudBottom && !(setting_value(s_settingsPath, "health_meter", v, sizeof v) && strcmp(v, "hurt") == 0);
		fprintf(stderr, "[3ds] health meter: %s (health_meter)\n", s_healthAlways ? "always shown" : "shown while hurt");
		s_warmupOn = !(setting_value(s_settingsPath, "stage_warmup", v, sizeof v) && strcmp(v, "off") == 0);
		fprintf(stderr, "[3ds] stage warm-up: %s (stage_warmup)\n", s_warmupOn ? "on" : "off");
		fprintf(stderr, "[3ds] tapping FLUDD's tank on the bottom screen switches nozzles: %s (touch_fludd)\n",
		        s_touchFludd ? "on" : "off");
	}

	bool isNew = false;
	APT_CheckNew3DS(&isNew);
	printf("SMS 3DS stage 2 (%s 3DS) %s %s\n", isNew ? "New" : "Old", __DATE__, __TIME__);
	fprintf(stderr, "[3ds] build %s %s, %s\n", __DATE__, __TIME__, SMS3DS_VERSION);
	printf("heap %lu MB, linear free %lu MB\n", (unsigned long)(envGetHeapSize() >> 20),
	       (unsigned long)(linearSpaceFree() >> 20));
	printf("app mem free %lu MB\n", (unsigned long)(osGetMemRegionFree(MEMREGION_APPLICATION) >> 20));
	fprintf(stderr, "[3ds] %s 3DS, heap %lu MB, linear free %lu MB\n", isNew ? "New" : "Old",
	        (unsigned long)(envGetHeapSize() >> 20), (unsigned long)(linearSpaceFree() >> 20));
	fprintf(stderr, "[3ds] at quit: %s\n",
	        __system_retAddr ? "the loader returns into this process (the heaps handed back first)"
	                         : "the process ends (its heaps left to svcExitProcess)");
	{
		char v[8];
		s_debugInput = (setting_value(SMS_DIR "/autorun.txt", "debug_input", v, sizeof v) ||
		                setting_value(s_settingsPath, "debug_input", v, sizeof v)) &&
		               strcmp(v, "on") == 0;
	}
	fprintf(stderr, "[3ds] debug input: %s (debug_input)\n",
	        s_debugInput ? "on (the touch screen, buttons held at launch)" : "off");
	{
		char v[8];
		pad3ds_soft_r = setting_value(s_settingsPath, "r_press", v, sizeof v) && strcmp(v, "soft") == 0;
	}
	fprintf(stderr, "[3ds] R: %s press (r_press)\n", pad3ds_soft_r ? "soft" : "hard");
	{
		char v[12];
		pad3ds_zr_opposite =
		    setting_value(s_settingsPath, "zr_press", v, sizeof v) && strcmp(v, "opposite") == 0;
		const char* dzKey[2] = {"stick_deadzone", "cstick_deadzone"};
		volatile int* dzTo[2] = {&pad3ds_stick_deadzone, &pad3ds_cstick_deadzone};
		for (int i = 0; i < 2; i++)
			if (setting_value(s_settingsPath, dzKey[i], v, sizeof v)) {
				const int dz = atoi(v);
				*dzTo[i] = dz < 0 ? 0 : dz > 100 ? 100 : dz;
			}
		// invert_camera and invert_aim, as players see them (bit 1 across, bit 2 up and down), made
		// flips on top of the game's own directions: its camera turns inverted across, its aiming
		// inverted up and down. Their defaults are the game's (no flips).
		static const char* const kInvert[4] = {"off", "horizontal", "vertical", "both"};
		auto invertSetting = [&](const char* name, int game) {
			int seen = game;
			if (setting_value(s_settingsPath, name, v, sizeof v))
				for (int i = 0; i < 4; i++)
					if (!strcmp(v, kInvert[i])) seen = i;
			fprintf(stderr, "[3ds] %s: %s\n", name, kInvert[seen]);
			s_invertSeen[game - 1] = seen;
			return seen ^ game;
		};
		pad3ds_invert_camera = invertSetting("invert_camera", 1);
		pad3ds_invert_aim = invertSetting("invert_aim", 2);
		const char* key[2] = {"stick_sensitivity", "cstick_sensitivity"};
		volatile int* to[2] = {&pad3ds_stick_sensitivity, &pad3ds_cstick_sensitivity};
		for (int i = 0; i < 2; i++)
			if (setting_value(s_settingsPath, key[i], v, sizeof v)) {
				const int k = atoi(v);
				*to[i] = k < 0 ? 0 : k > 100 ? 100 : k;
			}
	}
	{
		char v[12];
		if (setting_value(s_settingsPath, "gyro", v, sizeof v)) pad3ds_gyro = strcmp(v, "off") != 0;
		const char* key[2] = {"gyro_sensitivity_h", "gyro_sensitivity_v"};
		volatile float* to[2] = {&pad3ds_gyro_sensitivity_h, &pad3ds_gyro_sensitivity_v};
		for (int i = 0; i < 2; i++)
			if (setting_value(s_settingsPath, key[i], v, sizeof v)) {
				const float k = (float)atof(v);
				*to[i] = k < 0.0f ? 0.0f : k > 10.0f ? 10.0f : k;
			}
		if (setting_value(s_settingsPath, "gyro_deadzone", v, sizeof v)) {
			const float k = (float)atof(v);
			pad3ds_gyro_deadzone = k < 0.0f ? 0.0f : k > 10.0f ? 10.0f : k;
		}
		fprintf(stderr, "[3ds] gyroscope aiming: %s, sensitivity %.2f across, %.2f up and down, dead zone %.1f "
		        "degrees a second (gyro, gyro_sensitivity_h/_v, gyro_deadzone)\n",
		        pad3ds_gyro ? "on" : "off", pad3ds_gyro_sensitivity_h, pad3ds_gyro_sensitivity_v, pad3ds_gyro_deadzone);
	}
	fprintf(stderr, "[3ds] ZR: %s (zr_press); dead zone %d Circle Pad, %d C-stick, of 156 (stick_deadzone, "
	        "cstick_deadzone); sensitivity %d Circle Pad, %d C-stick (stick_sensitivity, cstick_sensitivity)\n",
	        pad3ds_zr_opposite ? "the opposite of R" : "the soft press", pad3ds_stick_deadzone,
	        pad3ds_cstick_deadzone, pad3ds_stick_sensitivity, pad3ds_cstick_sensitivity);
	printf("log: %s\nSTART+SELECT: exit\n", LOG_PATH);
	if (s_debugInput) printf("touch: top=view  bottom: L=trace M=GPU R=profile\n");

	// Holding B at launch starts on the CPU vertex path (as the BR touch toggle), to tell a GPU
	// lock-up in the GPU transform path from other hangs on hardware.
	// The first HID reads after launch can come back empty: watch the buttons for half a second.
	// The test modes below are debug_input's; without it a button held through launch only isn't
	// taken as a press.
	u32 launchHeld = 0;
	for (int i = 0; i < 30; i++) {
		hidScanInput();
		launchHeld |= hidKeysHeld();
		gspWaitForVBlank();
	}
	const u32 testHeld = s_debugInput ? launchHeld : 0;
	// Holding Y at launch waits for the GPU after every draw and logs the one it never finishes.
	if (testHeld & KEY_Y) {
		pica_set_gpu_check(1);
		printf("Y held: GPU check after every draw (slow)\n");
		fprintf(stderr, "[3ds] Y held at launch: GPU check after every draw\n");
	}
	// Holding X at launch logs each new TEV setup, unsupported TEV pattern and EFB copy kind.
	if (testHeld & KEY_X) {
		GX3DS_SetVerboseLog(1);
		printf("X held: detailed renderer log\n");
		fprintf(stderr, "[3ds] X held at launch: [tevdump]/[tev]/[copy] lines on\n");
	}
	// Holding R at launch sends frames to the GPU in parts as they are made (experimental: GSP
	// stopped reporting GPU completions with it, at level loads).
	if (testHeld & KEY_R) {
		pica_set_split(1);
		printf("R held: mid-frame GPU submission (experimental)\n");
		fprintf(stderr, "[3ds] R held at launch: mid-frame GPU submission on\n");
	} else {
		fprintf(stderr, "[3ds] mid-frame GPU submission off (hold R at launch to try it)\n");
	}
	// Holding L at launch draws everything, off-screen map pieces included (to compare).
	if (testHeld & KEY_L) {
		GXPC_CullOff = 1;
		printf("L held: off-screen culling off\n");
		fprintf(stderr, "[3ds] L held at launch: off-screen culling off\n");
	}
	// Holding D-pad up at launch copies cached geometry into every frame again (resident
	// vertices off, to compare).
	if (testHeld & KEY_DUP) {
		GX3DS_SetArena(0);
		pica_set_big_ring(1);  // every vertex copied each frame
		printf("Up held: resident vertices off\n");
		fprintf(stderr, "[3ds] Up held at launch: cached geometry copied every frame (no resident vertices)\n");
	}
	// Holding D-pad left at launch draws on the game thread, as before the render thread (to compare).
	if (testHeld & KEY_DLEFT) {
		GX3DS_SetRenderThread(0);
		printf("Left held: no render thread\n");
		fprintf(stderr, "[3ds] Left held at launch: renderer on the game thread (no render thread)\n");
	}
	// Holding D-pad right at launch keeps GX command parsing on the game thread (no GX thread).
	if (testHeld & KEY_DRIGHT) {
		GX3DS_SetGxThread(0);
		printf("Right held: GX on the game thread\n");
		fprintf(stderr, "[3ds] Right held at launch: GX thread off\n");
	}
	// Holding ZL at launch keeps every texture in FCRAM, as before VRAM textures (to compare).
	if (testHeld & KEY_ZL) {
		pica_set_vram_textures(0);
		printf("ZL held: textures in FCRAM only\n");
		fprintf(stderr, "[3ds] ZL held at launch: textures in FCRAM only (no VRAM textures)\n");
	}
	// autorun.txt vertex_vram_check = on: the VRAM copies of resident vertices checked ([vmcheck] lines).
	{
		char v[8];
		if (setting_value(SMS_DIR "/autorun.txt", "vertex_vram_check", v, sizeof v) && !strcmp(v, "on")) {
			pica_set_vertex_vram_check(1);
			fprintf(stderr, "[3ds] VRAM copies of resident vertices checked against their pages (vertex_vram_check)\n");
		}
	}
	// autorun.txt vertpak = on: serve a recorded list's runs from the offline vertex pack (verts.pak),
	// skipping its decode; vertpak_check = on: decode as usual AND compare against the pack ([vertpak]).
	{
		char v[8];
		if (setting_value(SMS_DIR "/autorun.txt", "vertpak", v, sizeof v) && !strcmp(v, "on")) {
			GXPC_SetVertPak(1);
			fprintf(stderr, "[3ds] recorded display lists served from verts.pak (vertpak)\n");
		}
		if (setting_value(SMS_DIR "/autorun.txt", "vertpak_check", v, sizeof v) && !strcmp(v, "on")) {
			GXPC_SetVertPakCheck(1);
			fprintf(stderr, "[3ds] recorded display lists checked against verts.pak (vertpak_check)\n");
		}
		// models_pak = on: J3D models' shapes drawn from their records in models.pak, and their baked TEV
		// combiners used in place of translating them; check: shapes drawn the old way, each compared
		// once with its record.
		if (setting_value(SMS_DIR "/autorun.txt", "models_pak", v, sizeof v) && (!strcmp(v, "on") || !strcmp(v, "check"))) {
			GX3DS_SetModelPak(!strcmp(v, "on") ? 1 : 2);
			fprintf(stderr, "[3ds] J3D models from models.pak (models_pak = %s)\n", v);
		}
		// native_2d = off: J2D's pictures drawn through GX as before the native draw layer (to compare).
		if (setting_value(SMS_DIR "/autorun.txt", "native_2d", v, sizeof v) && !strcmp(v, "off")) {
			SMS3DS_Native2D = 0;
			fprintf(stderr, "[3ds] 2D drawn through GX (native_2d = off)\n");
		}
	}
	// Holding ZR at launch (or autorun.txt vram_check = on) checks VRAM texture copies against their
	// originals ([vram] lines).
	char vck[8];
	if ((testHeld & KEY_ZR) || (setting_value(SMS_DIR "/autorun.txt", "vram_check", vck, sizeof vck) && !strcmp(vck, "on"))) {
		pica_set_vram_check(1);
		fprintf(stderr, "[3ds] VRAM texture copies checked against their originals (ZR at launch or vram_check)\n");
	}
	// Holding START at launch sends every GPU setting again whenever a draw's state differs at
	// all, as before unchanged settings were skipped piece by piece (to compare).
	if (testHeld & KEY_START) {
		pica_set_state_skip(0);
		printf("START held: GPU settings sent in full\n");
		fprintf(stderr, "[3ds] START held at launch: unchanged GPU settings sent again (no skipping)\n");
	}
	// Holding SELECT at launch sends every display-list call by address, as before copies of the
	// lists the game rewrites: each rewrite waits for the GX thread instead (to compare).
	if (testHeld & KEY_SELECT) {
		GX3DS_SetListCopies(0);
		printf("SELECT held: display lists by address\n");
		fprintf(stderr, "[3ds] SELECT held at launch: display-list copies off (rewrites wait for the GX thread)\n");
	}
	// Circle pad left at launch: every GX register write is sent, as before the write filter
	// (gx_api.cpp, patch 0023) left out those that change nothing (to compare).
	if (testHeld & KEY_CPAD_LEFT) {
		GXPC_SetWriteFilter(0);
		printf("Circle pad left: GX write filter off\n");
		fprintf(stderr, "[3ds] circle pad left at launch: GX write filter off (every register write sent)\n");
	}
	// Circle pad down at launch: the write filter's check mode (patch 0026): every write is sent, and
	// each one the filter would have left out is checked against the GX thread's register.
	if (testHeld & KEY_CPAD_DOWN) {
		GXPC_SetWriteFilter(2);
		printf("Circle pad down: GX write filter check\n");
		fprintf(stderr, "[3ds] circle pad down at launch: GX write filter check mode (nothing left out, each skip checked)\n");
	}
	// Circle pad up at launch: resident display-list runs' indices are copied into the GPU ring each
	// frame, rebased to the batch (the render thread's copy, as before), not drawn where stored.
	if (testHeld & KEY_CPAD_UP) {
		GX3DS_SetResidentIndicesInPlace(0);
		printf("Circle pad up: resident indices copied\n");
		fprintf(stderr, "[3ds] circle pad up at launch: resident indices copied into the ring, rebased (not in place)\n");
	}
	// Circle pad right at launch: resident display-list runs keep their duplicate vertices (each
	// stored as recorded), as before they were merged (to compare).
	if (testHeld & KEY_CPAD_RIGHT) {
		GX3DS_SetMergeDuplicates(0);
		printf("Circle pad right: duplicate vertices kept\n");
		fprintf(stderr, "[3ds] circle pad right at launch: resident runs keep their duplicate vertices (not merged)\n");
	}
	// A held through launch: resident runs keep their triangles in the order recorded (merged runs
	// are otherwise reordered for the vertex cache where order makes no difference).
	if (testHeld & KEY_A) {
		GX3DS_SetReorder(0);
		printf("A held: triangle order kept\n");
		fprintf(stderr, "[3ds] A held at launch: resident runs keep their triangle order (not reordered)\n");
	}
	if (testHeld & KEY_B) {
		GX3DS_SetGpuTransform(0);
		pica_set_big_ring(1);  // CPU-transformed vertices are larger
		printf("B held: CPU vertex path\n");
		fprintf(stderr, "[3ds] B held at launch: starting on the CPU vertex path\n");
	}

	{
		// What one profiler clock read costs (svcGetSystemTick is a kernel call): the [perf]
		// timers make several per draw and two per decoded primitive.
		const u64 t0 = svcGetSystemTick();
		for (int i = 0; i < 10000; i++) (void)svcGetSystemTick();
		const u64 t1 = svcGetSystemTick();
		fprintf(stderr, "[perf] one svcGetSystemTick: %.0f ns\n", double(t1 - t0) / 10000.0 / 0.268111856);
	}
	// autorun.txt copy_arena_kb: a smaller arena for the EFB-copy textures; vram_hog_kb: that much VRAM
	// taken away. The copies then run short of VRAM (testing their fallbacks). Before the renderer starts.
	{
		char v[12];
		if (setting_value(SMS_DIR "/autorun.txt", "copy_arena_kb", v, sizeof v)) pica_set_copy_arena_kb((uint32_t)atoi(v));
		if (setting_value(SMS_DIR "/autorun.txt", "vram_hog_kb", v, sizeof v)) pica_set_vram_hog_kb((uint32_t)atoi(v));
	}
	// The picture's size and shape are fixed when the renderer starts, which the GPU start below does.
	// autorun.txt can give them too, to compare them without editing settings.txt.
	{
		const char* const kSet = s_settingsPath;
		static const char kAuto[] = SMS_DIR "/autorun.txt";
		// Without a setting: wide at 400x240, the screen's own shape and pixels.
		char v[32];
		if (setting_value(kAuto, "aspect", v, sizeof v) || setting_value(kSet, "aspect", v, sizeof v) ||
		    (snprintf(v, sizeof v, "wide"), true)) {
			pica_set_aspect_43(strcmp(v, "4:3") == 0);
			s_frame43 = strcmp(v, "4:3") == 0;
			// wide: the game camera's width widened to the screen's 5:3 (sms-pc-port's widescreen, 1.25
			// times the 4:3 width), so the stretch that shows the frame on the screen restores its shape.
			// Only the camera: the HUD and other 2D stay stretched as with aspect = stretch.
			if (strcmp(v, "wide") == 0)
				setenv("SMS_WIDESCREEN", "5:3", 1);
			else
				setenv("SMS_WIDESCREEN", "off", 1);  // settings.txt's own widescreen would not fit the screen
		}
		if (setting_value(kAuto, "movie_aspect", v, sizeof v) || setting_value(kSet, "movie_aspect", v, sizeof v))
			SMS3DS_MovieAspect = !strcmp(v, "original") ? 0 : !strcmp(v, "4:3") ? 2 : !strcmp(v, "stretch") ? 3 : 1;
		int rw = 400, rh = 240;
		if (setting_value(kAuto, "render_size", v, sizeof v) || setting_value(kSet, "render_size", v, sizeof v))
			sscanf(v, "%dx%d", &rw, &rh);
		pica_set_render_size(rw, rh);
	}
	// autorun.txt glyph_dump = on (testing): the 3DS button glyphs into sdmc:/sms/glyphs.ppm.
	{
		char v[8];
		if (setting_value(SMS_DIR "/autorun.txt", "glyph_dump", v, sizeof v) && strcmp(v, "on") == 0)
			SMS3DS_DumpButtonGlyphs(SMS_DIR "/glyphs.ppm");
	}
	// autorun.txt gpu_selftest = on (testing): a few test frames, one draw path each, before the game,
	// with a [gputest] log line per step, to find which one hangs the GPU. Off, the renderer just
	// starts: the test's squares stayed on screen until the game's first frame.
	char stOn[8] = "";
	setting_value(SMS_DIR "/autorun.txt", "gpu_selftest", stOn, sizeof stOn);
	bool gpuOk;
	if (!strcmp(stOn, "on")) {
		printf("GPU self-test... ");
		gpuOk = pica_selftest() != 0;
		printf(gpuOk ? "ok\n" : "HUNG: see log; game not started\n");
	} else {
		gpuOk = pica_init() != 0;
		if (!gpuOk) printf("GPU start failed: see log; game not started\n");
	}
	// Touching the screen at launch times what a vertex costs the GPU under different vertex
	// formats and memory ([vbench] lines, a few seconds); also autorun.txt vertex_bench = on.
	char vbOn[8] = "";
	setting_value(SMS_DIR "/autorun.txt", "vertex_bench", vbOn, sizeof vbOn);
	if (gpuOk && ((testHeld & KEY_TOUCH) || !strcmp(vbOn, "on"))) {
		printf("GPU vertex benchmark... ");
		pica_vertex_bench();
		printf("done\n");
	}
	// Overlapped frames (after the self-test, which runs one frame at a time): the CPU builds
	// the next frame while the GPU draws the last. D-pad down at launch keeps them apart.
	if (testHeld & KEY_DDOWN) {
		printf("Down held: frames not overlapped\n");
		fprintf(stderr, "[3ds] Down held at launch: CPU and GPU frames not overlapped\n");
	} else if (!(testHeld & (KEY_R | KEY_Y))) {
		pica_set_overlap(1);
	}
	flush_log();

	{
		char v[16];
		if (setting_value(SMS_DIR "/autorun.txt", "game_thread_core", v, sizeof v)) s_gameCore = atoi(v);
		if (setting_value(SMS_DIR "/autorun.txt", "gx_thread_core", v, sizeof v)) pica_gx_core = atoi(v);
	}
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	// The game thread's stack: painted and measured (HEAPMAP=1 builds), the deepest point in a tour of
	// every stage twice was 11 KB. It was 4 MB, which the heap (~85 MB, ~75 MB in use) could not spare.
	static const size_t kGameStack = 256u << 10;
	pthread_attr_setstacksize(&attr, kGameStack);
	pthread_t th;
	if (!gpuOk) {
	} else if (s_gameCore >= 0) {
		if (!threadCreate([](void* a) { game_thread(a); }, NULL, kGameStack, 0x3F, s_gameCore, true)) {
			printf("cannot start the game thread\n");
			fprintf(stderr, "[3ds] threadCreate on core %d failed\n", s_gameCore);
		} else {
			fprintf(stderr, "[3ds] the game thread on core %d (autorun.txt game_thread_core)\n", s_gameCore);
		}
		// A hung GPU would only stop the game at its first frame again.
	} else if (pthread_create(&th, &attr, game_thread, NULL) != 0) {
		printf("cannot start the game thread\n");
		fprintf(stderr, "[3ds] pthread_create failed\n");
	}
	pthread_attr_destroy(&attr);
	// Status text on core 1 (the system core lends apps up to 80% when asked), below everything
	// else there; on the game's core only when core 1 is not available.
	if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(80)))
		s_statusThread = threadCreate(status_thread, NULL, 32u << 10, 0x3F, 1, false);
	fprintf(stderr, "[3ds] status screen %s\n", s_statusThread ? "redrawn on core 1" : "redrawn on the game's core");

	while (aptMainLoop()) {
		// Edges are detected on the held state (the game's PADRead once scanned HID too, consuming
		// presses before hidKeysDown() saw them). START alone is the game's Start button, so quitting
		// needs START+SELECT.
		hidScanInput();
		if (s_nPress || s_nShot || s_nPlayShot || s_census || s_traceAt >= 0.0f || s_cpuPathAt >= 0.0f || s_nNewStage ||
		    s_tpNext < s_nTp || s_wipeNext < s_nWipe || s_j3dOffAt >= 0.0f || s_cullOffAt >= 0.0f || s_coloursAt[0] >= 0.0f || s_coloursAt[1] >= 0.0f) {  // autorun.txt timed keys
			const float t = float(osGetTime() - s_launchMs) / 1000.0f;
			// A teleport once it is time and a stage is in play (the stage's director playing).
			if (s_tpNext < s_nTp && t >= s_tp[s_tpNext].at && s_tpPending < 0 && g_phase == 2) {
				const SceneState sc = read_scene();
				if (sc.state == 5 && sc.mar_state == 4) s_tpPending = s_tpNext++;
			}
			while (s_newStageNext < s_nNewStage && t >= s_newStageAt[s_newStageNext]) s_newStageNext++, GX3DS_NewStage();
			// (a request the fader takes at its next frame: three stores, harmless from this thread)
			if (s_wipeNext < s_nWipe && t >= s_wipeAt[s_wipeNext] && g_phase == 2) {
				TSMSFader* f;
				memcpy(&f, gpApplication + 0x34, sizeof f);
				if (f) {
					f->startWipe((unsigned long)s_wipeNo[s_wipeNext], 1.0f, 0.0f);
					fprintf(stderr, "[3ds] autorun: wipe %d\n", s_wipeNo[s_wipeNext]);
				}
				s_wipeNext++;
			}
			if (s_cpuPathAt >= 0.0f && t >= s_cpuPathAt) {
				GX3DS_SetGpuTransform(0);
				s_cpuPathAt = -1.0f;
			}
			if (s_j3dOffAt >= 0.0f && t >= s_j3dOffAt) {
				GXPC_SetNativeJ3DMode(0);
				s_j3dOffAt = -1.0f;
				fprintf(stderr, "[3ds] autorun: native J3D off (native_j3d_off_at)\n");
			}
			if (s_cullOffAt >= 0.0f && t >= s_cullOffAt) {
				GXPC_CullOff = 1;
				s_cullOffAt = -1.0f;
				fprintf(stderr, "[3ds] autorun: off-screen culling off (cull_off_at)\n");
			}
			for (int c = 0; c < 2; c++)
				if (s_coloursAt[c] >= 0.0f && t >= s_coloursAt[c]) {
					GX3DS_SetDebugColors(s_coloursMode[c]);
					s_coloursAt[c] = -1.0f;
					fprintf(stderr, "[3ds] autorun: colours mode %d (colours_at)\n", s_coloursMode[c]);
				}
			if (s_memTestAt >= 0.0f && t >= s_memTestAt) {
				s_memTestAt = -1.0f;
				// Megabytes taken until operator new finds no room (out_of_memory gives the reserve back
				// and the last one is placed in it), then all given back: the game goes on.
				static char* blocks[128];
				int n = 0;
				while (n < 128 && !s_memReserveSpent) blocks[n++] = new (std::nothrow) char[1u << 20];
				for (int i = 0; i < n; i++) delete[] blocks[i];
				fprintf(stderr, "[mem] test: %d MB taken before the heap ran out, given back\n", n);
			}
			if (s_traceAt >= 0.0f && t >= s_traceAt) {
				GX3DS_TraceNextFrame();
				s_traceAt = -1.0f;
			}
			u32 keys = 0;
			for (int i = 0; i < s_nPress; i++)
				if (t >= s_press[i].at && t < s_press[i].at + s_press[i].hold) keys |= s_press[i].keys;
			pad3ds_script = keys;
			while (s_shotNext < s_nShot && t >= s_shotAt[s_shotNext]) pica_request_shot(int(s_shotAt[s_shotNext++] * 10.0f + 0.5f));
			if (s_nPlayShot) {
				// A stage change (stage_tour) starts the list again, counted from that stage's free play.
				static unsigned shotArea = ~0u;
				const SceneState sc = read_scene();
				const unsigned area = sc.curr_stage << 8 | sc.curr_scen;
				if (sc.state == 5 && area != shotArea) {
					if (shotArea != ~0u) s_playShotNext = 0, s_playFrame0 = 0, s_playShotStage++;
					shotArea = area;
				}
			}
			if (s_playShotNext < s_nPlayShot) {
				uint32_t st[7];
				GX3DS_GetStats(st);
				if (!s_playFrame0) {
					const SceneState sc = read_scene();
					if (sc.state == 5 && sc.mar_state == 4) s_playFrame0 = st[0] ? st[0] : 1;
				}
				while (s_playFrame0 && s_playShotNext < s_nPlayShot && st[0] - s_playFrame0 >= (uint32_t)s_playShot[s_playShotNext])
					pica_request_shot(s_playShotStage * 100000 + 9000 + s_playShot[s_playShotNext++]);
			}
			if (s_census) {  // once a stage, 250 frames into its free play
				static unsigned censusArea = ~0u;
				static uint32_t censusFrom;
				const SceneState sc = read_scene();
				const unsigned area = sc.curr_stage << 8 | sc.curr_scen;
				static unsigned pathArea = ~0u;
				if (area != pathArea) GX3DS_TexPathReset(), pathArea = area;  // each stage's own texture paths
				if (area != censusArea && sc.state == 5 && sc.mar_state == 4) {
					uint32_t st[7];
					GX3DS_GetStats(st);
					if (!censusFrom) censusFrom = st[0] ? st[0] : 1;
					if (st[0] - censusFrom >= 250) {  // (late in a stage_tour slot of 300: most of its textures drawn)
						SMS3DS_ArenaCensus(area);
						censusArea = area, censusFrom = 0;
					}
				}
			}
		}
		pad3ds_poll();  // the game's PADRead takes this reading (pad_3ds.c)
		static u32 prevHeld = launchHeld;  // buttons held through launch are not presses
		u32 held = hidKeysHeld(), pressed = held & ~prevHeld;
		prevHeld = held;
		if ((held & (KEY_START | KEY_SELECT)) == (KEY_START | KEY_SELECT))
			break;
		// Unattended runs (autorun.txt), checked once a second. Free play: the stage's director in its
		// play state (TMarDirector state 4) drawing a scene (100 or more draw batches a frame; an
		// arrival movie draws a few quads). The low touch's run starts after profile_auto seconds of
		// it, and the app quits once that run is done or after quit_after seconds of it.
		if (s_replay && pad3ds_replay_done()) {
			fprintf(stderr, "[3ds] input_replay: done at game frame %lu, quitting\n", (unsigned long)pad3ds_frames());
			break;
		}
		if (s_nTour && g_phase == 2) {
			static int i;              // the tour's stage now (or the one being warped to)
			static uint32_t played, frames0;
			uint32_t st[7];
			GX3DS_GetStats(st);
			const SceneState sc = read_scene();
			const bool here = sc.curr_stage == (unsigned)s_tour[i][0] && sc.curr_scen == (unsigned)s_tour[i][1];
			if (here && sc.state == 5 && sc.mar_state == 4 && SMS3DS_WarpStage < 0) played += st[0] - frames0;
			frames0 = st[0];
			// Plaza, warped to, first asks whether to watch its arrival movie: A pressed a sixth of a
			// second each second until free play starts answers it.
			static unsigned aTick;
			const bool askA = i > 0 && s_tour[i][0] == 1 && !(here && sc.state == 5 && sc.mar_state == 4);
			if (askA) pad3ds_script = (++aTick % 60) < 10 ? (pad3ds_script | KEY_A) : (pad3ds_script & ~KEY_A);
			else if (aTick) pad3ds_script &= ~KEY_A, aTick = 0;
			if (played >= (uint32_t)s_tour[i][2]) {
				if (++i >= s_nTour) {
					if (s_memLow) memLowReport();
					fprintf(stderr, "[3ds] stage_tour: done, quitting\n");
					break;
				}
				played = 0;
				SMS3DS_WarpEpisode = s_tour[i][1];
				SMS3DS_WarpStage = s_tour[i][0];
				fprintf(stderr, "[3ds] stage_tour: %u-%u played; warping to %d-%d\n", sc.curr_stage, sc.curr_scen,
				        s_tour[i][0], s_tour[i][1]);
			}
		}
		if ((s_profAuto > 0 || s_profAutoQuit || s_quitAfter > 0) && g_phase == 2) {
			static unsigned autoTick, autoSecs, playSecs, autoFrames0, autoBatches0;
			static bool autoStarted;
			if (++autoTick % 60 == 0) {
				const SceneState sc = read_scene();
				uint32_t st[7];
				GX3DS_GetStats(st);
				const uint32_t df = st[0] - autoFrames0, db = st[1] - autoBatches0;
				autoFrames0 = st[0];
				autoBatches0 = st[1];
				const bool freePlay = sc.state == 5 && sc.mar_state == 4 && df && db >= 100 * df;  // (THP plays as world textures)
				if (freePlay) playSecs++;
				// The frame timeline (autorun.txt timeline): phases timed for a sixth of a second
				// after that many seconds of free play, then its report.
				static int timelineState;
				if (s_timelineAt > 0 && timelineState == 0 && playSecs >= (unsigned)s_timelineAt && !SMS3DS_ProfOn) {
					SMS3DS_ProfOn = 2;
					if (s_timelineFrames > 0)
						SMS3DS_TimelineStart(s_timelineFrames);
					else
						SMS3DS_TimelineOn = 1;
					timelineState = 1;
				} else if (timelineState == 1 && !(s_timelineFrames > 0 && SMS3DS_TimelineOn)) {
					SMS3DS_TimelineOn = 0;
					SMS3DS_ProfOn = 0;
					SMS3DS_TimelineReport();
					timelineState = 2;
				}
				if (s_quitAfter > 0 && playSecs >= (unsigned)s_quitAfter) {
					fprintf(stderr, "[3ds] autorun: %u s of free play, quitting\n", playSecs);
					break;
				}
				static unsigned autoArea = ~0u;
				const unsigned area = sc.curr_stage << 8 | sc.curr_scen;
				if (s_profEachStage && autoStarted && area != autoArea && SMS3DS_ProfState() == 0) {
					autoStarted = false;  // a new stage: its own run (profile_each_stage)
					autoSecs = 0;
				}
				if (s_profAuto > 0 && !autoStarted) {
					autoArea = area;
					autoSecs = freePlay ? autoSecs + 1 : 0;
					if (autoSecs >= (unsigned)s_profAuto) {
						autoStarted = true;
						fprintf(stderr, "[3ds] autorun: the %s run starts after %u s of gameplay\n",
						        s_profAutoFull ? "whole profile" : "low touch's", autoSecs);
						if (s_profAutoFull)
							SMS3DS_ProfRequest();
						else
							SMS3DS_ProfRequestGame();
					}
				} else if (s_profAutoQuit && SMS3DS_ProfRunsDone) {  // also after a run started by touch
					fprintf(stderr, "[3ds] autorun: the run is done, quitting\n");
					break;
				}
			}
		}
		// Debug input stays on the touch screen, which the game does not use (its buttons all
		// reach the game through pad_3ds.c): the top half cycles the top screen through the last
		// frame's EFB copies, the bottom half logs the next frame's draws to sdmc:/sms/log.txt.
		// Tapping FLUDD's tank (#90): X, as the button switches nozzles. The tank sits in the HUD's
		// bottom right (GX x 400 on, its top near y 317, of 640x448), which the bottom screen shows at
		// half width and 240/448 height; the area reaches a little above it for a finger. Only in play
		// (the director's play state), so a tap in a menu or a cutscene presses nothing.
		if ((pressed & KEY_TOUCH) && s_touchFludd && !s_bottomOff && !s_debugInput) {
			touchPosition tp;
			hidTouchRead(&tp);
			const SceneState sc = read_scene();
			if (tp.px >= 224 && tp.py >= 144 && sc.state == 5 && sc.mar_state == 4) {
				__atomic_or_fetch(&pad3ds_touch_buttons, (uint32_t)P3DS_BUTTON_X, __ATOMIC_ACQ_REL);
				fprintf(stderr, "[touch] FLUDD's tank at %d,%d: X\n", tp.px, tp.py);
			}
		}
		// The bottom screen's map is dragged with the stylus (mapview_3ds.cpp; a touch on FLUDD's tank is the tank's)
		{
			touchPosition tp{};
			const bool down = (held & KEY_TOUCH) && !s_debugInput;
			if (down) hidTouchRead(&tp);
			SMS3DS_MapTouch(down && !s_bottomOff, tp.px, tp.py);
			s_touchNow = down ? 0x80000000u | uint32_t(tp.px) << 16 | tp.py : 0;
		}
		// The movie's skip button (#124): A, while it is drawn (its count moved in the last 200 ms).
		{
			static int seen;
			static u64 seenAt;
			const int n = SMS3DS_SkipBox[0];
			const u64 now = osGetTime();
			if (n != seen) {
				seen = n;
				seenAt = now;
			}
			if ((pressed & KEY_TOUCH) && !s_debugInput && n && now - seenAt < 200) {
				touchPosition tp;
				hidTouchRead(&tp);
				if (tp.px >= SMS3DS_SkipBox[1] && tp.px < SMS3DS_SkipBox[3] && tp.py >= SMS3DS_SkipBox[2] &&
				    tp.py < SMS3DS_SkipBox[4]) {
					__atomic_or_fetch(&pad3ds_touch_buttons, (uint32_t)P3DS_BUTTON_A, __ATOMIC_ACQ_REL);
					fprintf(stderr, "[touch] the movie's skip button at %d,%d: A\n", tp.px, tp.py);
				}
			}
		}
		if ((pressed & KEY_TOUCH) && s_debugInput) {
			touchPosition tp;
			hidTouchRead(&tp);
			fprintf(stderr, "[touch] %d,%d: %s\n", tp.px, tp.py,
			        tp.py < 120 ? "top half (view)" : tp.px < 107 ? "bottom left (trace)" :
			        tp.px < 213 ? "bottom middle (GPU transform)" :
			        tp.py < 180 ? "bottom right (profile run)" : "bottom right, low (game thread by object)");
			if (tp.py < 120)
				pica_cycle_view();
			else if (tp.px < 107)
				GX3DS_TraceNextFrame();
			else if (tp.px < 213)
				GX3DS_SetGpuTransform(!GX3DS_GetGpuTransform());
			else if (tp.py < 180)
				SMS3DS_ProfRequest();  // [prof] lines: CPU by phase and class, then GPU pixels vs vertices
			else
				SMS3DS_ProfRequestGame();  // [prof] lines: the game thread by object (prof_3ds.cpp, part 5)
		}
		uint32_t s[7];
		GX3DS_GetStats(s);
		if (g_phase == 2) {
			log_scene(s[0], s[1]);
			check_stall(s[0], s[1]);
		}
		// The status text is redrawn twice a second, not every vblank: this thread shares the
		// game thread's core, and redrawing it 60 times a second took a large share of the
		// frame on a New 3DS. Only the redraw is timed, for the [perf] "status screen" figure.
		static unsigned statusTick;
		if (s_statusThread || ++statusTick % 30 != 0) {
			gspWaitForVBlank();
			continue;
		}
		const u64 busy0 = svcGetSystemTick();
		draw_status(s);
		GX3DS_MainBusyTicks += svcGetSystemTick() - busy0;
		static u64 lastFlush;
		if (osGetTime() - lastFlush >= 1000) {
			lastFlush = osGetTime();
			flush_log();
		}
		gspWaitForVBlank();
	}

	// Closed from the HOME Menu the app is still suspended here, and every wait below is bounded: an
	// unbounded one kept the process from ending, and the next app the HOME Menu started had a black
	// screen until the console was turned off. Each step is logged as it ends, to tell which one.
	const bool homeClose = aptShouldClose();
	s_logInPlace = true;  // the quit's lines written as they come (the writer parks with the rest)
	fprintf(stderr, "[3ds] exiting (%s)\n", homeClose ? "closed from the HOME Menu" : "START+SELECT or autorun");
	flush_log();
	if (s_statusThread) {
		s_statusRun = false;
		if (R_SUCCEEDED(threadJoin(s_statusThread, 1000000000ull)))  // at most 1 s
			threadFree(s_statusThread);
		else
			fprintf(stderr, "[3ds] quit: the status thread did not stop within 1 s\n");
	}
	// The game thread may be mid-frame: stop it submitting GPU work and let what is in flight
	// finish, so gfxExit does not free the screens under a running display transfer (a quit
	// that sometimes did not return cleanly).
	// Park the game thread at its next PADRead (once a frame; a slow frame is ~200 ms), so it is not
	// running game or GX code while the services and the heap go away.
	pad3ds_quit = 1;
	for (int i = 0; i < 40 && !pad3ds_parked; i++) svcSleepThread(10000000LL);  // at most 400 ms
	fprintf(stderr, "[3ds] quit: the game thread %s\n", pad3ds_parked ? "stopped at PADRead" : "still out after 400 ms (blocked)");
	flush_log();
	// From here the threads that wake up on their own (the render thread's GPU waits, the retrace
	// timer) park in the kernel: as a .cia the system can take the process's memory away before
	// svcExitProcess stops them (crash dump 49). Parked, none runs again.
	sms3ds_ending = 1;
	pica_request_stop();
	SMS3DS_AudioExit();  // the DSP stops playing what it was given
	svcSleepThread(100000000LL);
	fprintf(stderr, "[3ds] ending: %d threads parked (the game thread, then any that woke on their own)\n",
	        sms3ds_parked_threads);
	flush_log();
	// _exit, not a return from main: exit's atexit handlers and static destructors can wait on
	// the game thread (its locks, its emulated OS), and a stuck game thread then kept the
	// console from quitting. _exit still runs libctru's service cleanup.
	gfxExit();
	fprintf(stderr, "[3ds] quit: graphics stopped; the services next, then the process ends\n");
	flush_log();
	_exit(0);
}

