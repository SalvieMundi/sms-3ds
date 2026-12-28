// The memory the offline packs' generators may hold at once (bytes in flight). A piece of work takes
// its estimate before it allocates and gives it back when done, waiting while the others hold too
// much; one estimate bigger than the whole budget waits to run alone, so a single large piece never
// deadlocks against itself. total == 0 means no budget and no waiting (the PC tools' default).
//
// It began as mapprep's per-map budget (MAPPREP_BUDGET_MB) and is shared here so that, when the preppers
// run together over one disc walk on the console's first run, texprep's and mapprep's work holds against
// the SAME ceiling instead of each assuming the whole of memory. The members are process-wide (one pack
// generation runs at a time); the PC tools are separate processes and so keep separate budgets.
#pragma once
#include <stddef.h>

#include <algorithm>
#include <condition_variable>
#include <mutex>

namespace pack {

struct Budget {
	static inline size_t total = 0, held = 0, peak = 0;
	static inline std::mutex m;
	static inline std::condition_variable cv;

	// Holds `want` bytes for its lifetime: waits until nothing else is held, or the budget has room.
	struct Hold {
		size_t n = 0;
		explicit Hold(size_t want) {
			if (!total) return;
			std::unique_lock<std::mutex> g(m);
			cv.wait(g, [&] { return held == 0 || held + want <= total; });
			n = want, held += n, peak = std::max(peak, held);
		}
		~Hold() {
			if (!n) return;
			{
				std::lock_guard<std::mutex> g(m);
				held -= n;
			}
			cv.notify_all();
		}
		Hold(const Hold&) = delete;
		Hold& operator=(const Hold&) = delete;
	};
};

}  // namespace pack
