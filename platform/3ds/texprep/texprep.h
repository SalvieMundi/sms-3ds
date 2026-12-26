// texprep: the ETC1 encodes etc1_textures uses (docs/LOSSY.md), made ahead from the player's own
// disc image: every CMPR texture of every model and BTI file on it, encoded as the game would
// encode it when first drawn (gx3ds_backend.cpp's etcEncode), into the folder the game reads them
// from (sdmc:/sms/etc1/). Portable C++ with no 3DS calls: the console's first-run pass
// (source_game/main.cpp) and the PC tool (tools/texprep, run by scripts/cia/build_cia.py) share it.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "../pica/etc1_enc.h"

// The name a single encode is kept under, in dir (the game's own encodes of textures not in the
// pack): the hash of its CMPR data (level 0, as on the disc), its size on the PICA (powers of 2) and
// whether it has alpha (ETC1A4) or not (ETC1). An encode holds level 0 and then every level
// texture_reduce may use (2x2 averages), one after another: a reader takes as many as it wants.
void texprepPath(char* out, size_t n, const char* dir, uint64_t hash, uint32_t pw, uint32_t ph, bool alpha);

// The pack, dir/etc1.pak: every encode of the disc in one file, so the game opens one file once
// instead of one per texture (an SD card open costs 25-35 ms). A header, the encodes (each
// archive's together), then the index, sorted by (hash, pw, ph, alpha) for a binary search.
#define TEXPREP_PACK_NAME "etc1.pak"
#define TEXPREP_PACK_VERSION 12  // (7: I8 textures too, the ambiguous list, #278; 8: ETC1 entries' TexprepPlainHead; 9: the goop's CPU-read textures' disc bytes, #283; 10: particle textures in their 2D forms too, #290; 11: the fonts' glyph sheets, #290; 12: the goop ball's disc bytes, #290)
// Textures with the same level 0 and different mip levels (the file select's sea sparkle and another
// archive's: same image, other small levels): their entries that carry the disc's levels are named
// by texprepLevelsKey(level 0's hash, the hash of levels 1 and on, both texprepHash) instead, and
// their level-0 hashes listed after the groups (a uint32 count, then that many uint64), so the game
// knows which textures to hash the levels of to find theirs.
inline uint64_t texprepLevelsKey(uint64_t hash, uint64_t levelsHash) { return hash ^ (levelsHash * 0x9E3779B97F4A7C15ull) ^ 0x4C564C53ull; }
// An entry's kind, in its alpha byte: an ETC1 encode (0), an ETC1A4 one (1) (its bytes: a
// TexprepPlainHead of the decoded texels, then the encode: draws that read a texture as its average
// need that, and etc1_direct loads skip the decode that would measure it), or a 2D picture shrunk
// ahead to the size it is drawn at (TEXPREP_PICTURE: RGBA8 as the GX decoder makes it, rows from
// the top, pw x ph its own size, not powers of 2; one level).
#define TEXPREP_PICTURE 2
// Or a texture in its final PICA form (texconv.h, #169), as textureForMap makes it for a draw on a
// model (TEXPREP_PLAIN) or as a 2D picture (TEXPREP_PLAIN_2D): pw x ph its level 0, levels the
// levels held (the game's, or texture_reduce's), quality its PICA format (PICA_TF_*) | extra << 8
// (of the levels, texture_reduce's) | half << 12 (a picture kept at half size). Its bytes: a
// TexprepPlainHead, then every level tiled as the PICA reads it. Made with the default settings
// (TexconvOptions): the game uses them only under those.
#define TEXPREP_PLAIN 3
#define TEXPREP_PLAIN_2D 4
// Or as drawn flat in 2D but not as a picture (TEXCONV_2D_FLAT: the goop map passes' stamps).
#define TEXPREP_PLAIN_FLAT 5
// Or an indirect texture's level 0 exactly as on the disc (pw x ph its GX size, quality its GX
// format): the renderer reads indirect textures' texels on the CPU (the PICA has no indirect
// stages), decoding them as the game's own bytes.
#define TEXPREP_RAW 6
// The textures a J3D file's MAT3 section has its indirect stages read (by TEX1 index), into ind.
#include <vector>
void texprepIndirectTextures(const uint8_t* mat3, uint32_t len, std::vector<bool>& ind);
// BTI files the game's code draws as indirect textures (the Bowser bath's distortion).
inline bool texprepIndirectBti(const char* name) {
	const char* s = name;
	for (const char* p = name; *p; p++)
		if (*p == '/') s = p + 1;
	const char* w = "water_warp";
	for (size_t i = 0; w[i]; i++)
		if (!s[i] || (s[i] | 0x20) != w[i]) return false;
	return true;
}
// Files whose textures the goop's CPU frame reads (#283: the texture stamps' shapes, the models that
// stamp goop): their disc bytes too (TEXPREP_RAW), so the arena strip may leave them to the pack.
inline bool texprepGoopCpu(const char* name) {
	const char* s = name;
	for (const char* p = name; *p; p++)
		if (*p == '/') s = p + 1;
	static const char* const names[] = {"clean.bti", "down_osen.bti", "stamp_keeper_model1.bmd", "stamp_koopa_sign_model1.bmd",
	                                    "bosspakuPollut_white.bmd", "bgeso_dirty_white.bmd", "pollut_ball.bmd", "pollut_ball_stamp.bmd"};
	for (const char* n : names) {
		size_t i = 0;
		while (n[i] && s[i] && (s[i] | 0x20) == (n[i] | 0x20)) i++;
		if (!n[i] && !s[i]) return true;
	}
	const char* w = "pollute";  // pollute.bti, pollute00.bti, ... (not pollution*: the layers' own)
	for (size_t i = 0; w[i]; i++)
		if (!s[i] || (s[i] | 0x20) != w[i]) return false;
	return true;
}
// The model files the game draws in 2D (the goop stamps' models, drawn in the goop map passes; the
// sun's glare, flat on the screen): their textures made in the 2D forms too, as a BTI file's are.
// The arena strip (strip_3ds.cpp) may then leave them to the pack.
inline bool texprepModelIn2D(const char* name) {
	const char* s = name;
	for (const char* p = name; *p; p++)
		if (*p == '/') s = p + 1;
	auto starts = [s](const char* w) {
		for (size_t i = 0; w[i]; i++)
			if (!s[i] || (s[i] | 0x20) != w[i]) return false;
		return true;
	};
	return starts("stamp") || starts("glow");
}
struct TexprepPlainHead {
	uint32_t avg;  // level 0's average colour, 0xRRGGBBAA
	uint8_t minA, pad[3];
};
struct TexprepPackHeader {
	char magic[4];  // "ETCP"
	uint32_t version, count, indexOffset;
};
struct TexprepPackEntry {
	uint64_t hash;
	uint16_t pw, ph;
	uint8_t alpha, levels;
	uint16_t quality;  // level 0's colour against the disc's, in hundredths of a dB (texprepQuality)
	uint32_t offset, bytes;
};
static_assert(sizeof(TexprepPackHeader) == 16 && sizeof(TexprepPackEntry) == 24, "the pack's layout");
// After the index, the disc files' groups (#169), so the game can read a stage's textures while it
// loads instead of one at a time at their first draws: a uint32 count, that many TexprepPackGroup,
// then the hashes they list (uint64 each). A group: the textures one disc file holds (every entry
// with those hashes), named by texprepNameHash of the file's name.
struct TexprepPackGroup {
	uint64_t name;
	uint32_t first, count;  // its hashes, counted from the first after the groups
};
static_assert(sizeof(TexprepPackGroup) == 16, "the pack's layout");
// FNV-1a of a path's last part, lower case ("/data/scene/dolpic0.szs": "dolpic0.szs").
uint64_t texprepNameHash(const char* path);
// An encode's quality from texprepEncode's err (a pw x ph level 0): PSNR over red, green and blue,
// in hundredths of a dB (65535: exact). The game keeps those under etc1_min_quality decoded.
uint16_t texprepQuality(uint64_t err, uint32_t pw, uint32_t ph);
// Orders entries as the index does.
bool texprepEntryLess(const TexprepPackEntry& a, const TexprepPackEntry& b);

// A w x h RGBA8 picture shrunk to tw x th (each output texel the area-weighted average of what it
// covers, colours weighted by alpha), in integers so every machine makes the same bytes.
void texprepShrink(const uint8_t* rgba, uint32_t w, uint32_t h, uint8_t* out, uint32_t tw, uint32_t th);

// The levels an encode of a w x h texture holds (texture_reduce's halvings while 8 texels a side or more, at most 2).
int texprepLevels(uint32_t pw, uint32_t ph);
// Bytes of level l of an encode.
uint32_t texprepLevelBytes(uint32_t pw, uint32_t ph, int l, bool alpha);
// The PICA side for a GX one (gx3ds_backend.cpp's pow2Side).
uint32_t texprepSide(uint32_t v);
// The 3DS build's hashBytes (seed 0): the texture cache's data hash, which names the encodes.
uint64_t texprepHash(const void* data, size_t n);
// The encode of a w x h CMPR texture (data: its level 0): out gets every level (malloc'd, *bytes
// long); alpha says which kind; err the colour error of level 0 (texprepQuality); avg and minA (if
// not null) the power-of-2 level 0's average RGBA (red in the top byte) and lowest alpha, as
// textureForMap measures a decode. False: no memory.
bool texprepEncode(const uint8_t* data, uint32_t w, uint32_t h, uint8_t** out, uint32_t* bytes, bool* alpha,
                   uint32_t* pw, uint32_t* ph, uint64_t* err, const Etc1Effort* effort, uint32_t* avg = nullptr,
                   uint8_t* minA = nullptr);

struct TexprepStats {
	uint32_t files, filesDone;     // disc files to look through, and looked through
	uint32_t found, written;        // textures found (each once), entries written to the pack
	uint32_t thorough;              // encoded with the thorough encoder
	uint32_t ambiguous;             // level 0s shared by textures with different mip levels (told apart by texprepLevelsKey)
	uint64_t bytesWritten;
	// Where the time went, in ms, summed over the threads: reading the disc image, unpacking (Yaz0,
	// archives, models), decoding and encoding, and writing the pack.
	uint32_t msRead, msUnpack, msEncode, msWrite;
};
// Runs fn(arg) on n threads and returns when all are done.
typedef void (*TexprepParallel)(void (*fn)(void*), void* arg, int n);
// Every CMPR texture on the disc image at iso, and the few 2D pictures on texprep.cpp's kShrinkList,
// into the pack dir/etc1.pak (dir made if missing; the
// pack written whole or not at all), on `threads` threads through parallel: the fast encoder, and
// the thorough one for the few on texprep.cpp's kThoroughList. The PC tool and the console's pass
// make the same encodes (integer arithmetic throughout), so every player sees the same textures.
// Returns 0, or a message saying what failed ("stopped" after texprepStop).
const char* texprepRun(const char* iso, const char* dir, int threads, TexprepParallel parallel, TexprepStats* stats);
// A running texprepRun's progress so far, and the disc file it last read (any thread, any time).
void texprepLive(TexprepStats* s, char* file, size_t n);
// Asks a running texprepRun to stop (its threads end after their current texture).
void texprepStop();
static_assert(sizeof(TexprepPlainHead) == 8, "the pack's layout");

// ---- The bottom screen map's markers (mapview_3ds.cpp) ----
// Pictures from the disc made once, beside the pack, at the size the map draws them: each fits a
// square (TEXPREP_MARK_SIDE, the coins smaller), its proportions kept, some tinted (the coins, from one grey picture) or
// recoloured (the egg's spots). One sheet: TEXPREP_MARK_SHEET_W x _H RGBA8, rows from the top.
enum TexprepMark {
	TEXPREP_MARK_SHINE, TEXPREP_MARK_COIN, TEXPREP_MARK_BLUE_COIN, TEXPREP_MARK_RED_COIN,
	TEXPREP_MARK_HOVER, TEXPREP_MARK_ROCKET, TEXPREP_MARK_TURBO,
	TEXPREP_MARK_BANANA, TEXPREP_MARK_DURIAN, TEXPREP_MARK_PAPAYA, TEXPREP_MARK_PINEAPPLE, TEXPREP_MARK_COCONUT,
	TEXPREP_MARK_EGG,
	TEXPREP_MARK_COUNT
};
#define TEXPREP_MARK_SIDE 18
#define TEXPREP_MARK_SHEET_W 128
#define TEXPREP_MARK_SHEET_H 64
#define TEXPREP_MARK_NAME "markers.bin"
#define TEXPREP_MARK_VERSION 2
struct TexprepMarkHeader {
	char magic[4];  // "MRKS"
	uint32_t version, count;  // TEXPREP_MARK_VERSION, TEXPREP_MARK_COUNT
	uint8_t rect[TEXPREP_MARK_COUNT][4];  // each one's x, y, w, h on the sheet (w 0: not found on the disc)
};
// Makes dir/TEXPREP_MARK_NAME from the disc image (a few of its archives): null, or why not.
const char* texprepMarkers(const char* iso, const char* dir);

// The map's water patterns (#89): dir/water.bin, a header then TEXPREP_WATER_COUNT patterns of
// TEXPREP_WATER_SIDE squared RGBA8 (white, the pattern in alpha, rows top first), from the disc's water
// and ripple textures; the bottom screen lays one over the water.
#define TEXPREP_WATER_COUNT 1
#define TEXPREP_WATER_SIDE 64
#define TEXPREP_WATER_NAME "water.bin"
#define TEXPREP_WATER_VERSION 6
struct TexprepWaterHeader {
	char magic[4];  // "WTRS"
	uint32_t version, count;
};
const char* texprepWater(const char* iso, const char* dir);
