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
#define TEXPREP_PACK_VERSION 3
// An entry's kind, in its alpha byte: an ETC1 encode (0), an ETC1A4 one (1), or a 2D picture shrunk
// ahead to the size it is drawn at (TEXPREP_PICTURE: RGBA8 as the GX decoder makes it, rows from
// the top, pw x ph its own size, not powers of 2; one level).
#define TEXPREP_PICTURE 2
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
// long); alpha says which kind; err the colour error of level 0 (texprepQuality). False: no memory.
bool texprepEncode(const uint8_t* data, uint32_t w, uint32_t h, uint8_t** out, uint32_t* bytes, bool* alpha,
                   uint32_t* pw, uint32_t* ph, uint64_t* err, const Etc1Effort* effort);

struct TexprepStats {
	uint32_t files, filesDone;     // disc files to look through, and looked through
	uint32_t found, written;        // CMPR textures found (each once), encodes written to the pack
	uint32_t thorough;              // encoded with the thorough encoder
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
