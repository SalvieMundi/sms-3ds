// GameCube PAD -> 3DS input mapping (counterpart of the PAD layer in sms-pc-port/aurora).
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bit layout matches the GameCube SDK's P3DS_BUTTON_* values.
#define P3DS_BUTTON_LEFT   0x0001
#define P3DS_BUTTON_RIGHT  0x0002
#define P3DS_BUTTON_DOWN   0x0004
#define P3DS_BUTTON_UP     0x0008
#define P3DS_TRIGGER_Z     0x0010
#define P3DS_TRIGGER_R     0x0020
#define P3DS_TRIGGER_L     0x0040
#define P3DS_BUTTON_A      0x0100
#define P3DS_BUTTON_B      0x0200
#define P3DS_BUTTON_X      0x0400
#define P3DS_BUTTON_Y      0x0800
#define P3DS_BUTTON_START  0x1000

typedef struct {
	uint16_t button;
	int8_t   stickX, stickY;       // -72..72 on real hardware
	int8_t   substickX, substickY; // C-stick
	uint8_t  triggerL, triggerR;   // analog 0..255 (digital on 3DS)
	int8_t   err;                  // 0 = OK
} Pad3DSStatus;

// Main thread, after each hidScanInput(): takes a reading. Game thread: the latest reading.
void pad3ds_poll(void);
void pad3ds_read(Pad3DSStatus* out);
// Input recording and replay by game frame (pad_3ds.c): PADRead calls pad3ds_input_frame once a frame.
int pad3ds_record_start(void);
int pad3ds_replay_load(const char* path);
void pad3ds_input_frame(Pad3DSStatus* in);
void pad3ds_record_flush(const char* path);
int pad3ds_replay_done(void);
uint32_t pad3ds_frames(void);
uint32_t pad3ds_record_lost(void);
// 3DS KEY_* buttons an autorun script holds now (main.cpp: autorun.txt buttons), as if pressed.
extern volatile uint32_t pad3ds_script;
// R as a soft press (1: the trigger's analog value only, so Mario sprays while he moves) or a hard
// one (0: the analog value and the click at the bottom, so he stops to aim, as the GameCube's R
// pushed all the way). The main thread switches it on SELECT (main.cpp).
extern volatile int pad3ds_soft_r;
// ZR as the other press from R (settings.txt zr_press = opposite: hard while R is soft), else always
// the soft one (main.cpp reads it at start).
extern volatile int pad3ds_zr_opposite;
// The sticks' dead zones, in their raw units of about 156 to the edge (settings.txt stick_deadzone
// for the Circle Pad, cstick_deadzone for the C-stick; 15 unless it says otherwise): within it a
// stick reads centred.
extern volatile int pad3ds_stick_deadzone, pad3ds_cstick_deadzone;
// The flips settings.txt invert_camera (the C-stick camera, #121) and invert_aim (the Circle Pad
// while it aims, #189) ask for, on top of the game's own directions: bit 1 across, bit 2 up and
// down. 0 by default: the game as on the GameCube (its camera inverted across, its aiming up and
// down). main.cpp turns the settings, which say what players see, into these flips.
extern volatile int pad3ds_invert_camera, pad3ds_invert_aim;
// The Circle Pad aims (R held with the spray nozzle, the first-person view, Pinna Park's coaster):
// the game sets it to 2 each frame there (decomp patch 3ds-0061) and PADRead counts it down.
extern volatile int pad3ds_aiming;
// The Circle Pad's and the C-stick's sensitivity (settings.txt stick_sensitivity, cstick_sensitivity;
// 0 to 100, 50 by default; #122): 100 reads any push as a full one, 0 only a full push (pad_3ds.c).
extern volatile int pad3ds_stick_sensitivity, pad3ds_cstick_sensitivity;
// Buttons a tap on the bottom screen's HUD presses (main.cpp, #90: FLUDD's tank is X), P3DS_* bits:
// the next PADRead adds them to that one game frame and clears them, so a tap is one press.
extern volatile uint32_t pad3ds_touch_buttons;
// Gyroscope aiming (#88; settings.txt gyro, gyro_sensitivity_h/_v): how far the console has turned
// since the last call, in degrees times the sensitivities (yaw: right positive; pitch: aiming up positive).
// PADRead takes it once a frame into sms3ds_gyro_yaw / sms3ds_gyro_pitch for the game's aim code.
extern volatile int pad3ds_gyro;
extern volatile float pad3ds_gyro_sensitivity_h, pad3ds_gyro_sensitivity_v;
// Turns slower than this, in degrees a second, read as still (settings.txt gyro_deadzone; 1.0): the
// sensor's noise left over once its resting offset is taken off.
extern volatile float pad3ds_gyro_deadzone;
void pad3ds_gyro_take(float* yawDeg, float* pitchDeg);
// Set by the main thread when quitting: the game thread stops at its next PADRead.
extern volatile int pad3ds_quit;
// Called by the game thread at each PADRead, at the start of its frame and before the frame's
// game code: for changes to the game's objects (main.cpp's autorun.txt teleport). NULL: none.
extern void (*volatile pad3ds_frame_hook)(void);
// Set by the main thread once the game thread has stopped, as the services are about to shut down:
// from then on the threads that wake up on their own park (sms3ds_park).
extern volatile int sms3ds_ending;
extern volatile int sms3ds_parked_threads;  // how many have parked (the log's at the end)
// Never returns: the calling thread waits in the kernel, on an event nothing signals, until the
// process ends. For the threads that would otherwise wake up on their own while the app quits: as
// a .cia, the system can take the process's memory away while they still run (crash dump 49: the
// render thread, polling for a GPU completion on core 2, faulted on its own stack).
void sms3ds_park(void);
extern volatile int pad3ds_parked;  // set by the game thread once it stops for the quit
// The HOME Menu: set while the app is suspended (pica_draw.c's APT hook), so that the threads that
// wake up on their own wait in the kernel until it is back (sms3ds_wait_resumed): the game thread
// at PADRead, the VI retrace timer, the status screen. With only the drawing stopped the HOME Menu
// lagged, the game still running behind it.
extern volatile int sms3ds_suspended;
void sms3ds_set_suspended(int on);
// Waits while the app is suspended (in steps of 100 ms), and returns once it is back or quitting.
void sms3ds_wait_resumed(void);

// Mapping:
//   Circle Pad -> main stick        C-stick (New 3DS) -> C-stick
//   A/B/X/Y    -> A/B/X/Y           L / R             -> L / R (full press; R soft: pad3ds_soft_r)
//   ZL         -> L (as L)          ZR (New 3DS)      -> R part of the way (soft; zr_press)
//   D-pad      -> D-pad             Start             -> Start
//   Select     -> Z (Start + Select: quit)

#ifdef __cplusplus
}
#endif
