// texprep for the PC: the ETC1 encodes etc1_textures uses, made from the player's disc image
// (platform/3ds/texprep/texprep.h), the same as the console's first-run pass makes, into
// <output folder>/etc1.pak, the folder to copy to the SD card as sms/etc1/.
// Usage: texprep <disc image> <output folder> [threads].
// Build (from the repository's root; the encoder and the texture decoder are the console's own):
//   g++ -O2 -std=c++17 -pthread -I ext/sms-pc-port/platform/gx/src -o texprep tools/texprep/main.cpp \
//       platform/3ds/texprep/texprep.cpp platform/3ds/texprep/texconv.cpp platform/3ds/gx/gx3ds_texdecode.cpp \
//       platform/3ds/pack/disc.cpp platform/3ds/pack/pak.cpp -x c platform/3ds/pica/etc1_enc.c
#include "../../platform/3ds/texprep/texprep.h"

#include <atomic>
#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <thread>
#include <vector>

static void parallel(void (*fn)(void*), void* arg, int n) {
	std::vector<std::thread> t;
	for (int i = 0; i < n; i++) t.emplace_back(fn, arg);
	for (std::thread& x : t) x.join();
}

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: texprep <disc image> <output folder> [threads]\n");
		return 2;
	}
	int threads = argc > 3 ? atoi(argv[3]) : int(std::thread::hardware_concurrency());
	if (threads < 1) threads = 1;
	const auto t0 = std::chrono::steady_clock::now();
	std::atomic<bool> done{false};
	std::thread shown([&] {  // the progress, twice a second
		while (!done) {
			TexprepStats s{};
			texprepLive(&s, nullptr, 0);
			fprintf(stderr, "\r  %u of %u disc files, %u textures: %u encoded", unsigned(s.filesDone), unsigned(s.files), unsigned(s.found),
			        unsigned(s.written));
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
		}
	});
	TexprepStats st{};
	const char* fail = texprepRun(argv[1], argv[2], threads, parallel, &st);
	done = true;
	shown.join();
	const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	fprintf(stderr, "\n");
	if (fail) {
		fprintf(stderr, "texprep: %s\n", fail);
		return 1;
	}
	if (const char* mf = texprepMarkers(argv[1], argv[2])) fprintf(stderr, "texprep: the map's markers: %s\n", mf);
	if (const char* wf = texprepWater(argv[1], argv[2])) fprintf(stderr, "texprep: the map's water patterns: %s\n", wf);
	printf("texprep: %u textures, %u encoded (%.1f MB) into the pack, in %.1f s on %d threads\n", unsigned(st.found),
	       unsigned(st.written), st.bytesWritten / 1048576.0, s, threads);
	printf("  read %.1f s, unpack %.1f s, encode %.1f s, write %.1f s (summed over the threads); %u with the thorough encoder, %u shared level 0s told apart by their levels\n",
	       st.msRead / 1000.0, st.msUnpack / 1000.0, st.msEncode / 1000.0, st.msWrite / 1000.0, unsigned(st.thorough), unsigned(st.ambiguous));
	return 0;
}
