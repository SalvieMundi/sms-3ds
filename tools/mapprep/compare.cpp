// Compares two dumps (mapprep's MAPPREP_DUMP: w, h, then 3 bytes or 1 a pixel): prints the share of pixels
// that differ by more than a step (any channel), or "size" when the dumps are not the same size.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
static bool load(const char* p, uint32_t& w, uint32_t& h, std::vector<uint8_t>& d, size_t& ch) {
	FILE* f = fopen(p, "rb");
	if (!f) return false;
	fseek(f, 0, SEEK_END);
	const long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint32_t wh[2];
	if (fread(wh, 4, 2, f) != 2) return fclose(f), false;
	w = wh[0], h = wh[1], ch = size_t(n - 8) / (size_t(w) * h);
	d.resize(size_t(n - 8));
	const bool ok = fread(d.data(), 1, d.size(), f) == d.size();
	fclose(f);
	return ok;
}
int main(int argc, char** argv) {
	if (argc < 3) return fprintf(stderr, "compare a.dump b.dump [step]\n"), 2;
	const int step = argc > 3 ? atoi(argv[3]) : 24;
	uint32_t w1, h1, w2, h2;
	size_t c1, c2;
	std::vector<uint8_t> a, b;
	if (!load(argv[1], w1, h1, a, c1) || !load(argv[2], w2, h2, b, c2)) return printf("missing\n"), 1;
	if (w1 != w2 || h1 != h2 || c1 != c2) return printf("size\n"), 0;
	size_t diff = 0;
	for (size_t i = 0; i < size_t(w1) * h1; i++)
		for (size_t k = 0; k < c1; k++)
			if (abs(int(a[i * c1 + k]) - int(b[i * c1 + k])) > step) { diff++; break; }
	printf("%.4f\n", 100.0 * diff / (double(w1) * h1));
	return 0;
}
