// Offline material/TEV pack (matpak): the disc's J3D materials' GameCube TEV setups compiled, once,
// into the PICA combiner programs the game draws from -- the same work the TEV translation cache does
// at run time (gx3ds_backend.cpp readTev + translateTev + tevSymCompile), lifted off the console's
// per-session path. A material is replayed through the GX setters so the register state the
// translation reads is reconstructed exactly as J3D would leave it; the translation then runs through
// the backend's own code (no reimplementation, so no drift), keyed by the game's own tevKey.
//
// P1 foundation: this walks the disc and enumerates the distinct J3D materials -- the set the bake
// will iterate. Reconstruction, the bake, and the pack come next (see memory matprep-plan).
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

#include "../pack/pak.h"  // pack::Writer

namespace matprep {

inline const char* kMagic = "MATP";
constexpr uint32_t kVersion = 1;

// What the walk/make found, for the first-run pass's log line.
struct MatprepStats {
	uint64_t models = 0;        // J3D models seen
	uint32_t materials = 0;     // distinct material entries across the disc (the bake's candidates)
	uint32_t entries = 0;       // baked combiner programs (set once the bake lands)
	uint32_t bytesWritten = 0;  // matpak size
};
typedef void (*MatprepProgress)(void* arg, uint32_t done, uint32_t total);

// Reads the disc image `iso` and (P1 foundation) counts the distinct materials; `log` (optional)
// receives one-line progress. Returns nullptr on success, else a short error string. The bake and the
// pack in `outDir` follow in later steps.
const char* run(const char* iso, const char* outDir, MatprepStats* st, MatprepProgress progress, void* progressArg);

}  // namespace matprep
