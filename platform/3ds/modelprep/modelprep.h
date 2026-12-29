// modelprep: models.pak from the disc (modelpak.h; memory model-pack-design). Each J3D model's record:
// its shapes decoded by the renderer's own vertex decode (gx_vertdec) and stored as its arena stores them
// (gx3ds_runprep.inc), and its materials, built by J3D's own factory and baked through the renderer's own
// TEV translation (the shared core, gx3ds_tevcore.inc); keyed per model by the hash of the model's bytes. The PC tool
// (tools/modelprep) makes it today; the console's first run will run the same code (phase M4).
#pragma once
#include <stdint.h>
#include <stdio.h>

#include <vector>

#include "../pack/pak.h"  // pack::Writer

namespace modelprep {

// What a draw's TEV cache key holds that a material does not decide: each set of load flags the game
// loads models with (a material's blocks depend on them), and the frame's scissor and EFB format.
struct Options {
	std::vector<uint32_t> loadFlags;
	uint32_t scissorTL = 0, scissorBR = 0, peControl = 0;
	FILE* keyText = nullptr;  // if set: each bake's key inputs, one line each (tevKeyText)
	FILE* sizes = nullptr;    // if set: one line per record: disc file, model key, record bytes
};

struct ModelprepStats {
	uint64_t models = 0;           // J3D models (bmd3) seen on the disc
	uint32_t distinctModels = 0;   // different model files packed
	uint32_t materials = 0;        // materials built (per load-flag set)
	uint32_t entries = 0;          // combiners written
	uint32_t badLists = 0;         // material lists with a command the bake does not apply
	uint32_t skippedTextures = 0;  // bakes left out: more than three textures
	uint32_t skippedFold = 0;      // bakes left out: a goop mask's step the texture decides
	uint32_t conflicts = 0;        // same key, a different result (the first is kept)
	uint32_t matEntries = 0;       // material entries written (distinct per record)
	uint32_t matRefused = 0;       // material lists the GX thread would refuse (those draw the old way)
	uint32_t matBytes = 0;         // material blobs written (one per record and flag set)
	uint64_t shapes = 0;           // shapes in the records
	uint32_t shapesSkipped = 0;    // shapes the game draws the old way (a packet that does not decode, a run too large)
	uint64_t runs = 0, pages = 0;  // runs stored, pages they fill
	uint64_t storedVerts = 0;      // vertices stored (after merging)
	uint32_t bytesWritten = 0;
};
typedef void (*ModelprepProgress)(void* arg, uint32_t done, uint32_t total);

// Reads the disc image `iso` and writes models.pak into `outDir`. Returns nullptr on success, else a
// short error string (no pack is left).
const char* run(const char* iso, const char* outDir, const Options& opt, ModelprepStats* st, ModelprepProgress progress,
                void* progressArg);

}  // namespace modelprep
