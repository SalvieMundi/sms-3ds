// matprep, the PC tool: the offline material/TEV pack (platform/3ds/matprep) made on the PC, the same
// as the console's first-run pass will make it.
//   matprep <disc image> <output dir>     (P1 foundation: reports the distinct-material count)
// Build (from the repository's root, after scripts/prepare_pcport.sh):
//   g++ -O2 -std=c++17 -I build/pcport-3ds/platform/gx/src -o build/matprep/matprep \
//       tools/matprep/main.cpp platform/3ds/matprep/matprep.cpp platform/3ds/pack/disc.cpp platform/3ds/pack/pak.cpp
#include <stdio.h>

#include "../../platform/3ds/matprep/matprep.h"

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: %s <disc image> <output dir>\n", argv[0]);
		return 2;
	}
	matprep::MatprepStats st;
	const char* err = matprep::run(argv[1], argv[2], &st, nullptr, nullptr);
	if (err) {
		fprintf(stderr, "matprep: %s\n", err);
		return 1;
	}
	fprintf(stderr, "matprep: %llu J3D models, %u distinct materials\n", (unsigned long long)st.models, st.materials);
	return 0;
}
