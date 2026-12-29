// modelprep's PC build: the allocation J3D expects from the game's heap. The aligned array new the
// game's JKRHeap provides, and a scratch arena for the materials the tool builds by the thousand (J3D
// never frees them): while it is on, every new comes from the arena, and turning it off resets it.
#include <stdint.h>
#include <stdlib.h>
#include <new>

namespace {
const size_t kArena = 16u << 20;
uint8_t* s_arena;
size_t s_used;
bool s_on;

bool inArena(void* p) { return s_arena && p >= s_arena && p < s_arena + kArena; }

void* get(size_t n, size_t align) {
	if (align < 16) align = 16;
	if (s_on) {
		if (!s_arena) s_arena = static_cast<uint8_t*>(malloc(kArena));
		const size_t at = (s_used + align - 1) & ~(align - 1);
		if (s_arena && at + n <= kArena) {
			s_used = at + n;
			return s_arena + at;
		}
	}
	void* p = nullptr;
	if (posix_memalign(&p, align, n ? n : 1) != 0) throw std::bad_alloc();
	return p;
}
void put(void* p) {
	if (p && !inArena(p)) free(p);
}
}  // namespace

extern "C" void modelprep_arena(int on) {
	s_on = on != 0;
	if (!s_on) s_used = 0;
}

void* operator new(size_t n) { return get(n, 16); }
void* operator new[](size_t n) { return get(n, 16); }
void* operator new[](size_t n, int align) { return get(n, size_t(align < 0 ? -align : align)); }
void operator delete(void* p) noexcept { put(p); }
void operator delete[](void* p) noexcept { put(p); }
void operator delete(void* p, size_t) noexcept { put(p); }
void operator delete[](void* p, size_t) noexcept { put(p); }
