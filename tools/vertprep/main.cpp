// vertprep, the PC tool: the offline vertex pack (platform/3ds/vertprep) made on the PC, the same as
// the console's first-run pass makes it.
//   vertprep <disc image> <output dir>     writes <output dir>/verts.pak
// Build (from the repository's root, after scripts/prepare_pcport.sh):
//   g++ -O2 -std=c++17 -I build/pcport-3ds/platform/gx/src -o build/vertprep/vertprep \
//       tools/vertprep/main.cpp platform/3ds/vertprep/vertprep.cpp \
//       build/pcport-3ds/platform/gx/src/gx_vertdec.cpp platform/3ds/pack/disc.cpp platform/3ds/pack/pak.cpp
#include <stdio.h>
#include <string.h>

#include "../../platform/3ds/vertprep/vertprep.h"

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s <disc image> <output dir>\n", argv[0]);
		return 2;
	}
	return vertprep::generate(argv[1], argv[2], stderr) ? 0 : 1;
}
