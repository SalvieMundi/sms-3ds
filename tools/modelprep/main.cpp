// modelprep, the PC tool: models.pak (platform/3ds/modelprep) made on the PC, as the console's first
// run will make it.
//   modelprep <disc image> <output dir> [--flags F,F,...] [--scissor TL,BR] [--pe N]
//   --flags    the J3D load flags to bake each material for (hex), default the set the game uses
//   --keytext  write each bake's key inputs to FILE (to match a game's misses against)
//   --sizes    write each record's disc file, model key and size to FILE (per-stage memory)
//   --scissor  the frame's scissor registers (hex), --pe its EFB format: what the TEV key holds of the frame
// Build: tools/modelprep/build.sh (from the repository's root, after scripts/prepare_pcport.sh and
// scripts/apply_patches.sh; it compiles the decomp's J3D material code for the PC).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../platform/3ds/modelprep/modelprep.h"

namespace {
// The material-deciding bits (0x5D1F0000: light on, PE full, texgen full, indirect, minimum TEV
// stages) of the flags SMS loads its J3D models with: 24 values in a nine-stage tour (models_pak =
// check, [perf] model load flags, 2026-12-28), these 16 once the other bits are masked off.
const uint32_t kFlags[] = {0x00000000, 0x00010000, 0x00040000, 0x10010000, 0x10020000, 0x10030000,
                           0x10040000, 0x10050000, 0x10100000, 0x11010000, 0x11020000, 0x11040000,
                           0x11100000, 0x15040000, 0x15100000, 0x50030000};
// The frame's scissor as the game sets it every frame (GC coordinates, offset 342), EFB format RGB8_Z24.
const uint32_t kScissorTL = 0x156156, kScissorBR = 0x3D5315;

void hexList(const char* s, std::vector<uint32_t>& out) {
	out.clear();
	while (s && *s) {
		char* end = nullptr;
		out.push_back(uint32_t(strtoul(s, &end, 16)));
		s = (end && *end == ',') ? end + 1 : nullptr;
	}
}
}  // namespace

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s <disc image> <output dir> [--flags F,F,...] [--scissor TL,BR] [--pe N] [--keytext FILE] [--sizes FILE]\n", argv[0]);
		return 2;
	}
	modelprep::Options opt;
	opt.loadFlags.assign(kFlags, kFlags + sizeof kFlags / sizeof kFlags[0]);
	opt.scissorTL = kScissorTL, opt.scissorBR = kScissorBR;
	for (int i = 3; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "--flags")) hexList(argv[i + 1], opt.loadFlags);
		else if (!strcmp(argv[i], "--scissor")) {
			std::vector<uint32_t> v;
			hexList(argv[i + 1], v);
			if (v.size() == 2) opt.scissorTL = v[0], opt.scissorBR = v[1];
		} else if (!strcmp(argv[i], "--pe")) opt.peControl = uint32_t(strtoul(argv[i + 1], nullptr, 16));
		else if (!strcmp(argv[i], "--keytext")) opt.keyText = fopen(argv[i + 1], "w");
		else if (!strcmp(argv[i], "--sizes")) opt.sizes = fopen(argv[i + 1], "w");
	}
	modelprep::ModelprepStats st;
	const char* err = modelprep::run(argv[1], argv[2], opt, &st, nullptr, nullptr);
	if (err) {
		fprintf(stderr, "modelprep: %s\n", err);
		return 1;
	}
	fprintf(stderr,
	        "modelprep: %llu J3D models, %u different files packed, %u materials built, %u combiners, %u KB | left out: "
	        "%u with more than 3 textures, %u goop-mask folds; %u lists with an unknown command, %u key conflicts\n",
	        (unsigned long long)st.models, st.distinctModels, st.materials, st.entries, st.bytesWritten >> 10,
	        st.skippedTextures, st.skippedFold, st.badLists, st.conflicts);
	fprintf(stderr, "modelprep: %u material entries, %u material lists the GX thread would refuse, %u KB of material blobs\n",
	        st.matEntries, st.matRefused, st.matBytes >> 10);
	fprintf(stderr, "modelprep: %llu shapes (%u drawn the old way), %llu runs in %llu pages, %llu vertices stored\n",
	        (unsigned long long)st.shapes, st.shapesSkipped, (unsigned long long)st.runs, (unsigned long long)st.pages,
	        (unsigned long long)st.storedVerts);
	if (opt.sizes) fclose(opt.sizes);
	return 0;
}
