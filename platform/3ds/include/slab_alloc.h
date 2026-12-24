// Small long-lived objects (the nodes of the renderer's hash tables) kept together in 64 KB slabs of
// their own, instead of one malloc each.
//
// Why: the 3DS heap (~85 MB, ~75 MB in use) fragmented over a session. A heap walk (HEAPMAP=1
// builds) showed what kept its holes apart: thousands of hash-table nodes of a few dozen bytes,
// allocated one at a time in between the big temporary blocks (decoded vertices, batches) and outliving
// them. 44 KB of the per-texture tables' nodes sat beside 4.8 MB of free space. In slabs, the nodes
// never land in a hole, so the holes can join again when the big blocks go.
//
// Sizes up to kSlabMax bytes come from a free list per 16-byte class (a freed node is kept for the
// next of its class: the slabs are never given back); anything larger, such as a table's bucket
// array, goes to malloc as before. Shared by every table, so locked (a LightLock: insertions are rare
// next to lookups).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <functional>
#include <new>
#include <unordered_map>

namespace slab {
enum : size_t { kSlabMax = 1024, kStep = 16, kClasses = kSlabMax / kStep, kSlabBytes = 64u << 10 };
void* alloc(size_t bytes);           // (bytes <= kSlabMax)
void release(void* p, size_t bytes);  // (the same size it was allocated with)
}  // namespace slab

template <class T> struct SlabAlloc {
	using value_type = T;
	SlabAlloc() = default;
	template <class U> SlabAlloc(const SlabAlloc<U>&) {}
	T* allocate(size_t n) {
		const size_t b = n * sizeof(T);
		void* p = b <= slab::kSlabMax ? slab::alloc(b) : malloc(b);
		if (!p) throw std::bad_alloc();
		return static_cast<T*>(p);
	}
	void deallocate(T* p, size_t n) {
		const size_t b = n * sizeof(T);
		if (b <= slab::kSlabMax)
			slab::release(p, b);
		else
			free(p);
	}
	template <class U> bool operator==(const SlabAlloc<U>&) const { return true; }
	template <class U> bool operator!=(const SlabAlloc<U>&) const { return false; }
};

template <class K, class V, class H = std::hash<K>, class E = std::equal_to<K>>
using SlabMap = std::unordered_map<K, V, H, E, SlabAlloc<std::pair<const K, V>>>;
