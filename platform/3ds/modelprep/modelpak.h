// models.pak: per J3D model file, what the renderer would otherwise work out at run time. Version 1
// holds each model's baked TEV combiners (docs: memory model-pack-design, phase M1). The game finds a
// model's record when J3D loads it (decomp patch 3ds-0104, gx3ds_modelpak.cpp) by modelKey (the
// model's sections but TEX1, in host order, as the loader receives them), and hands its combiners to
// the render thread. A combiner is used only for a draw whose full TEV cache key it was made for, so a baked
// entry is exact by construction; anything else is translated as before.
//
// Layout (little-endian, as both the console and the PC tool read and write it):
//   Header
//   Index[models]            sorted by (key, size)
//   records: per model, Entry[count], each EntryHead + stage bytes + TevSetup bytes (8-aligned)
#pragma once
#include <stdint.h>
#include <string.h>

namespace modelpak {

inline const char* kMagic = "MDLP";
constexpr uint32_t kVersion = 1;
inline const char* kFileName = "models.pak";

struct Header {
	char magic[4];
	uint32_t version;
	uint32_t models;       // index entries
	uint32_t indexOff;     // byte offset of Index[models]
	uint32_t layout;       // tevPackLayout() of the build that wrote it: the game refuses another
	uint32_t stageBytes;   // sizeof(PicaTevStage) * PICA_MAX_STAGES
	uint32_t tevBytes;     // sizeof(TevSetup)
	uint32_t entryBytes;   // one Entry, padded to 8
};
static_assert(sizeof(Header) == 32, "models.pak header");

struct Index {
	uint64_t key;    // modelKey of the model file
	uint32_t size;   // the bytes it hashed (a second check on the key)
	uint32_t off;    // its Entry array
	uint32_t count;  // entries
	uint32_t pad;
};
static_assert(sizeof(Index) == 24, "models.pak index");

// The fixed part of an entry; the combiner stages and the translated TevSetup follow it.
struct EntryHead {
	uint64_t key;     // the TEV cache key (tevCacheKey) the combiner answers
	uint8_t translated, nstages, bufRgb, bufAlpha;
	uint32_t bufColor;
};
static_assert(sizeof(EntryHead) == 16, "models.pak entry head");

inline uint32_t entryBytes(uint32_t stageBytes, uint32_t tevBytes) {
	return (uint32_t(sizeof(EntryHead)) + stageBytes + tevBytes + 7u) & ~7u;
}

// A model's key: its sections in file order, each tag, length and contents, but TEX1 left out. The
// arena strip (#278/#290, strip_3ds.cpp) rewrites a stage archive's models as they load without the
// TEX1 pixels the texture pack serves (so the file's size and bytes change, and TEX1 is the last
// section), while the combiners hang on MAT3 and the shapes' vertex formats only. p: the file in host
// order (sections' tag and length words swapped), n: its length. hash(p, n, seed) is gx::hashBytes.
// Returns 0 for a file whose sections run past n; bytes: what was hashed.
template <class Hash>
uint64_t modelKey(const uint8_t* p, uint32_t n, Hash hash, uint32_t& bytes) {
	bytes = 0;
	if (n < 0x20) return 0;
	uint32_t count;
	memcpy(&count, p + 0x0C, 4);
	uint64_t h = hash(p, 8, 0);  // magic and kind
	for (uint32_t i = 0, at = 0x20; i < count; i++) {
		uint32_t tag, len;
		if (at + 8 > n) return 0;
		memcpy(&tag, p + at, 4);
		memcpy(&len, p + at + 4, 4);
		if (len < 8 || len > n - at) return 0;
		if (tag != 0x54455831u) {  // 'TEX1'
			h = hash(p + at, len, h);
			bytes += len;
		}
		at += len;
	}
	return h ? h : 1;
}

}  // namespace modelpak
