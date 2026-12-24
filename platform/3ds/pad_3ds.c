#include "pad_3ds.h"
#include <3ds.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* A stick on the GameCube's scale (the Circle Pad and the C-stick report about -156..156, the
 * GameCube's stick about -72..72), with a dead zone: a pad that doesn't rest exactly at the centre
 * read as a slight push, and Mario drifted (issue #1). Within the dead zone of the centre (the
 * Circle Pad's pad3ds_stick_deadzone, the C-stick's pad3ds_cstick_deadzone) it reads centred; past it the rest of the travel is spread over the whole range, so all the way
 * still reads all the way. Measured as a radius, so that diagonals keep their direction. */
volatile int pad3ds_stick_deadzone = 15, pad3ds_cstick_deadzone = 15;
volatile int pad3ds_invert_camera, pad3ds_invert_aim;
volatile int pad3ds_aiming;
volatile int pad3ds_stick_sensitivity = 50, pad3ds_cstick_sensitivity = 70;

/* sensitivity: settings.txt stick_sensitivity / cstick_sensitivity, 0 to 100 (#122). The push past
 * the dead zone, 0 to 1, is raised to (100 - s) / s * 7/3: 100 reads any push as a full one (Mario
 * runs at once), 0 only a stick pushed all the way, 70 is linear (the port's response before this
 * setting, too sensitive on hardware), and 50, the default, needs more travel before Mario runs. */
static void scale_stick(int dx, int dy, int8_t* ox, int8_t* oy, int sensitivity, int deadzone)
{
	const float full = 156.0f, dz = (float)deadzone;
	const float r = sqrtf((float)(dx * dx + dy * dy));
	*ox = *oy = 0;
	if (r <= dz || r <= 0.0f) return;
	float t = r >= full ? 1.0f : (r - dz) / (full - dz);
	if (sensitivity >= 100) t = 1.0f;
	else if (sensitivity <= 0) t = t >= 1.0f ? 1.0f : 0.0f;
	else if (sensitivity != 70) t = powf(t, (100.0f - (float)sensitivity) / (float)sensitivity * (7.0f / 3.0f));
	const float k = t * 72.0f / r;
	int x = (int)lroundf((float)dx * k), y = (int)lroundf((float)dy * k);
	*ox = (int8_t)(x > 72 ? 72 : x < -72 ? -72 : x);
	*oy = (int8_t)(y > 72 ? 72 : y < -72 ? -72 : y);
}

static void read_now(Pad3DSStatus* out)
{
	memset(out, 0, sizeof(*out));
	u32 held = hidKeysHeld() | pad3ds_script;

	if (held & KEY_DLEFT)  out->button |= P3DS_BUTTON_LEFT;
	if (held & KEY_DRIGHT) out->button |= P3DS_BUTTON_RIGHT;
	if (held & KEY_DDOWN)  out->button |= P3DS_BUTTON_DOWN;
	if (held & KEY_DUP)    out->button |= P3DS_BUTTON_UP;
	if (held & KEY_A)      out->button |= P3DS_BUTTON_A;
	if (held & KEY_B)      out->button |= P3DS_BUTTON_B;
	if (held & KEY_X)      out->button |= P3DS_BUTTON_X;
	if (held & KEY_Y)      out->button |= P3DS_BUTTON_Y;
	if (held & KEY_START)  out->button |= P3DS_BUTTON_START;
	/* SELECT is Z (#243), held alone: with START it is the quit (main.cpp), never Z. ZL is a second L
	 * (crouch, ground pound). */
	if ((held & KEY_SELECT) && !(held & KEY_START)) out->button |= P3DS_TRIGGER_Z;
	if (held & (KEY_L | KEY_ZL)) { out->button |= P3DS_TRIGGER_L; out->triggerL = 255; }
	/* R is a hard press (the analog value and the click: Mario stops to aim), or a soft one with
	 * settings.txt r_press = soft (pad3ds_soft_r). ZR is the soft press, so FLUDD sprays while Mario
	 * moves; with settings.txt zr_press = opposite (pad3ds_zr_opposite) it is whichever press R is
	 * not, so hard while R is soft. Soft: past the analog level at which the game's spray pressure is
	 * full (150 of 255: TMario::getLRLevel, mAnalogLRToMaxVal), without the click. */
	const int zrHard = pad3ds_zr_opposite && pad3ds_soft_r;
	const int rHard = ((held & KEY_R) && !pad3ds_soft_r) || ((held & KEY_ZR) && zrHard);
	const int rSoft = ((held & KEY_R) && pad3ds_soft_r) || ((held & KEY_ZR) && !zrHard);
	if (rHard) {
		out->button |= P3DS_TRIGGER_R;
		out->triggerR = 255;
	} else if (rSoft) {
		out->triggerR = 180;
	}

	circlePosition cp;
	hidCircleRead(&cp);
	scale_stick(cp.dx, cp.dy, &out->stickX, &out->stickY, pad3ds_stick_sensitivity, pad3ds_stick_deadzone);

	circlePosition cs;
	irrstScanInput();
	irrstCstickRead(&cs);   // New 3DS C-stick (needs irrstInit)
	scale_stick(cs.dx, cs.dy, &out->substickX, &out->substickY, pad3ds_cstick_sensitivity, pad3ds_cstick_deadzone);

	/* settings.txt invert_camera (#121) flips the C-stick, which turns the camera; invert_aim (#189)
	 * flips the Circle Pad while it aims (R held with the spray nozzle, the first-person view,
	 * Pinna Park's coaster: the game sets pad3ds_aiming). Bit 1 across, bit 2 up and down. */
	const int inv = pad3ds_invert_camera;
	if (inv & 1) out->substickX = (int8_t)-out->substickX;
	if (inv & 2) out->substickY = (int8_t)-out->substickY;
	const int aim = pad3ds_aiming > 0 ? pad3ds_invert_aim : 0;
	if (aim & 1) out->stickX = (int8_t)-out->stickX;
	if (aim & 2) out->stickY = (int8_t)-out->stickY;

	/* autorun.txt buttons: the Circle Pad and C-stick pushed all the way (main.cpp) */
	u32 sc = pad3ds_script;
	if (sc & KEY_CPAD_RIGHT) out->stickX = 72;
	if (sc & KEY_CPAD_LEFT)  out->stickX = -72;
	if (sc & KEY_CPAD_UP)    out->stickY = 72;
	if (sc & KEY_CPAD_DOWN)  out->stickY = -72;
	if (sc & KEY_CSTICK_RIGHT) out->substickX = 72;
	if (sc & KEY_CSTICK_LEFT)  out->substickX = -72;
	if (sc & KEY_CSTICK_UP)    out->substickY = 72;
	if (sc & KEY_CSTICK_DOWN)  out->substickY = -72;
}

/* The main thread reads the buttons (pad3ds_poll, after its hidScanInput) and the game thread takes
 * the latest reading (pad3ds_read): HID is touched by one thread only, and never after the main
 * thread starts shutting the services down. */
static Pad3DSStatus s_latest;
volatile uint32_t pad3ds_script;
static LightLock s_lock = 1; /* 1: unlocked */
volatile int pad3ds_quit;
void (*volatile pad3ds_frame_hook)(void);
volatile int pad3ds_soft_r;
volatile int pad3ds_zr_opposite;
volatile int sms3ds_ending;
volatile int sms3ds_parked_threads;
volatile int sms3ds_suspended;
static LightEvent s_resumed;
static int s_resumedReady;

void sms3ds_set_suspended(int on)
{
	if (!s_resumedReady) LightEvent_Init(&s_resumed, RESET_STICKY), s_resumedReady = 1;
	if (on) {
		LightEvent_Clear(&s_resumed);
		sms3ds_suspended = 1;
	} else {
		sms3ds_suspended = 0;
		LightEvent_Signal(&s_resumed);
	}
}

void sms3ds_wait_resumed(void)
{
	while (sms3ds_suspended && !pad3ds_quit && !sms3ds_ending && s_resumedReady)
		LightEvent_WaitTimeout(&s_resumed, 100000000LL);
}

void sms3ds_park(void)
{
	__atomic_fetch_add(&sms3ds_parked_threads, 1, __ATOMIC_RELAXED);
	Handle never = 0;
	if (R_SUCCEEDED(svcCreateEvent(&never, RESET_ONESHOT)))
		for (;;) svcWaitSynchronization(never, U64_MAX);
	for (;;) svcSleepThread(3600000000000LL); /* (no event: an hour at a time) */
}
volatile int pad3ds_parked;

/* Gyroscope aiming (#88): the main thread adds up how far the console has turned since the game last
 * looked, in degrees (yaw: turning right is positive; pitch: tilting the top away, aiming up, is
 * positive), and the game thread takes it once a frame (pad3ds_gyro_take, from PADRead). Turned into
 * angles rather than stick pushes, so the aim turns as far as the console does times the settings. */
volatile uint32_t pad3ds_touch_buttons;
volatile int pad3ds_gyro = 1;
volatile float pad3ds_gyro_sensitivity_h = 0.7f, pad3ds_gyro_sensitivity_v = 0.67f;
volatile float pad3ds_gyro_deadzone = 1.0f; /* degrees a second (settings.txt gyro_deadzone) */
static float s_gyroYaw, s_gyroPitch; /* under s_lock */
static float s_gyroCoef;             /* raw units per degree a second (HID) */
static u64 s_gyroTick;
static int s_gyroState; /* 0 not started, 1 first reading next, 2 running, -1 unavailable */
static float s_biasX, s_biasY; /* the sensor's reading when still, degrees a second */

static void gyro_poll(void)
{
	if (!pad3ds_gyro || s_gyroState < 0) return;
	if (s_gyroState == 0) {
		if (R_FAILED(HIDUSER_EnableGyroscope()) || R_FAILED(HIDUSER_GetGyroscopeRawToDpsCoefficient(&s_gyroCoef))
		    || s_gyroCoef <= 0.0f) {
			s_gyroState = -1;
			return;
		}
		s_gyroState = 1;
		s_gyroTick = svcGetSystemTick();
		return;
	}
	const u64 now = svcGetSystemTick();
	float dt = (float)(now - s_gyroTick) / (float)SYSCLOCK_ARM11;
	s_gyroTick = now;
	if (dt > 0.1f) dt = 0.1f; /* (a suspend or a long stall: not a turn) */
	angularRate r;
	hidGyroRead(&r);
	/* The sensor reads about a degree a second on every axis when still (measured on a New 3DS), which
	 * left in creeps the aim. The offset is tracked while the console is still (within 4 degrees a
	 * second of it) over about two seconds, and taken off; what is left under a degree a second is
	 * noise. Axes: turning right reads negative on y (so yaw is -y), and x as it reads is the game's
	 * pitch (checked on the console: up and down felt right, side to side wanted flipping). */
	const float rx = (float)r.x / s_gyroCoef, ry = (float)r.y / s_gyroCoef;
	if (s_gyroState == 1) s_biasX = rx, s_biasY = ry, s_gyroState = 2;
	const float k = dt / 2.0f;
	static float s_unsettled; /* seconds in a row away from the offset */
	if (fabsf(rx - s_biasX) < 4.0f && fabsf(ry - s_biasY) < 4.0f) {
		s_biasX += (rx - s_biasX) * k, s_biasY += (ry - s_biasY) * k;
		s_unsettled = 0.0f;
	} else if ((s_unsettled += dt) > 3.0f) {
		/* (the first reading came while the console was moving: start the offset over from here) */
		s_biasX = rx, s_biasY = ry, s_unsettled = 0.0f;
	}
	const float dz = pad3ds_gyro_deadzone;
	float yaw = -(ry - s_biasY), pitch = rx - s_biasX;
	yaw = fabsf(yaw) < dz ? 0.0f : yaw;
	pitch = fabsf(pitch) < dz ? 0.0f : pitch;
	LightLock_Lock(&s_lock);
	s_gyroYaw += yaw * dt;
	s_gyroPitch += pitch * dt;
	LightLock_Unlock(&s_lock);
}

void pad3ds_gyro_take(float* yawDeg, float* pitchDeg)
{
	LightLock_Lock(&s_lock);
	*yawDeg = s_gyroYaw * pad3ds_gyro_sensitivity_h;
	*pitchDeg = s_gyroPitch * pad3ds_gyro_sensitivity_v;
	s_gyroYaw = s_gyroPitch = 0.0f;
	LightLock_Unlock(&s_lock);
}

void pad3ds_poll(void)
{
	Pad3DSStatus st;
	read_now(&st);
	gyro_poll();
	LightLock_Lock(&s_lock);
	s_latest = st;
	LightLock_Unlock(&s_lock);
}

void pad3ds_read(Pad3DSStatus* out)
{
	LightLock_Lock(&s_lock);
	*out = s_latest;
	LightLock_Unlock(&s_lock);
}

/* ---- input recording and replay, by game frame ---------------------------------------------------
 * settings.txt input_record = on: every change of the game's pad state (what PADRead hands the game)
 * goes to sdmc:/sms/input.txt with the game frame it came in (PADRead's calls, one a frame), so a real
 * session can be played again. autorun.txt input_replay = <file>: the game's pad state from that file
 * instead, frame by frame, and the game quits after the last. Frames, not seconds: a replay keeps its
 * place whatever the speed. The game thread only fills a ring; the status thread writes it out. */
#include <stdlib.h>
typedef struct {
	uint32_t f;
	Pad3DSStatus s;
} PadRec;
#define REC_RING 16384u
static PadRec* s_rec;
static volatile uint32_t s_recHead, s_recTail, s_recLost;
static PadRec* s_play;
static uint32_t s_playN, s_playI;
static volatile int s_playDone;
static uint32_t s_padFrames;
static Pad3DSStatus s_recLast;

int pad3ds_record_start(void)
{
	s_rec = (PadRec*)malloc(REC_RING * sizeof(PadRec));
	return s_rec != NULL;
}

int pad3ds_replay_load(const char* path)
{
	FILE* f = fopen(path, "r");
	if (!f) return 0;
	uint32_t cap = 4096;
	s_play = (PadRec*)malloc(cap * sizeof(PadRec));
	char line[96];
	while (s_play && fgets(line, sizeof line, f)) {
		unsigned fr, b;
		int sx, sy, cx, cy, tl, tr;
		if (sscanf(line, "%u %x %d %d %d %d %d %d", &fr, &b, &sx, &sy, &cx, &cy, &tl, &tr) != 8) continue;
		if (s_playN == cap) {
			PadRec* n = (PadRec*)realloc(s_play, (cap *= 2) * sizeof(PadRec));
			if (!n) break;
			s_play = n;
		}
		PadRec* r = &s_play[s_playN++];
		memset(r, 0, sizeof *r);
		r->f = fr;
		r->s.button = (uint16_t)b;
		r->s.stickX = (int8_t)sx, r->s.stickY = (int8_t)sy;
		r->s.substickX = (int8_t)cx, r->s.substickY = (int8_t)cy;
		r->s.triggerL = (uint8_t)tl, r->s.triggerR = (uint8_t)tr;
	}
	fclose(f);
	return (int)s_playN;
}

/* PADRead, once a game frame: the reading recorded, or replaced by the replay's. */
void pad3ds_input_frame(Pad3DSStatus* in)
{
	const uint32_t f = s_padFrames++;
	if (s_play) {
		while (s_playI + 1 < s_playN && s_play[s_playI + 1].f <= f) s_playI++;
		if (s_playN && s_play[s_playI].f <= f) *in = s_play[s_playI].s;
		else memset(in, 0, sizeof *in);
		if (s_playI + 1 >= s_playN && f > s_play[s_playN - 1].f) s_playDone = 1;
		return;
	}
	if (!s_rec || (f && memcmp(in, &s_recLast, sizeof *in) == 0)) return;
	s_recLast = *in;
	const uint32_t h = s_recHead;
	if (h - s_recTail >= REC_RING) {
		s_recLost++;
		return;
	}
	s_rec[h % REC_RING].f = f;
	s_rec[h % REC_RING].s = *in;
	__atomic_store_n(&s_recHead, h + 1, __ATOMIC_RELEASE);
}

/* The status thread: what has been recorded since, appended to the file. */
void pad3ds_record_flush(const char* path)
{
	const uint32_t h = __atomic_load_n(&s_recHead, __ATOMIC_ACQUIRE);
	if (!s_rec || h == s_recTail) return;
	FILE* f = fopen(path, "a");
	if (!f) return;
	for (uint32_t t = s_recTail; t != h; t++) {
		const PadRec* r = &s_rec[t % REC_RING];
		fprintf(f, "%lu %04x %d %d %d %d %d %d\n", (unsigned long)r->f, r->s.button, r->s.stickX, r->s.stickY,
		        r->s.substickX, r->s.substickY, r->s.triggerL, r->s.triggerR);
	}
	fclose(f);
	s_recTail = h;
}
int pad3ds_replay_done(void) { return s_playDone; }
uint32_t pad3ds_frames(void) { return s_padFrames; }
uint32_t pad3ds_record_lost(void) { return s_recLost; }
