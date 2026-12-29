// models.pak on the console (modelpak.h; memory model-pack-design, phases M2-M3). J3D's model load
// (decomp patch 3ds-0104) calls SMS3DS_ModelLoad on the game thread with the model's bytes: the model
// is hashed, its record read in one go, and its baked TEV combiners queued for the render thread, which
// takes them at its next frame (gx3ds_backend.cpp bakedTake) and uses one for a draw whose full TEV
// cache key it was made for, instead of translating. The stage clear empties the queue (the game
// thread waits for it, so nothing is queued meanwhile). settings.txt models_pak: off, on.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "gx_internal.h"                 // gx::hashBytes (the 3DS branch the tool copies)
#include "../modelprep/modelpak.h"

extern "C" int GX3DS_ModelPakMode = 0;  // 0 off, 1 on
extern "C" void GX3DS_SetModelPak(int mode) { GX3DS_ModelPakMode = mode; }

namespace {

const char* kPath = "sdmc:/sms/models.pak";

struct Pak {
	FILE* f = nullptr;
	modelpak::Header hd{};
	std::vector<modelpak::Index> index;
	bool tried = false, ok = false;
};
Pak s_pak;

std::mutex s_mu;                 // the queue: game thread appends, render thread takes
std::vector<uint8_t> s_pending;  // whole entries, back to back (hd.entryBytes each)
std::atomic<bool> s_have{false};  // set with the queue (released after it), so the render thread
                                  // checks one flag per miss instead of taking the lock

// Models found since the last stage clear (game thread; the stage clear reads it while the game thread
// waits for it): for the one line per stage that says the pack was used.
uint32_t s_found = 0;

// The build's own layout signature (gx3ds_backend.cpp, from the shared TEV core), set before the
// first model loads; the pack is refused unless the tool that wrote it had the same.
uint32_t s_layout = 0, s_stageBytes = 0, s_tevBytes = 0;

void loadOnce() {
	if (s_pak.tried) return;
	s_pak.tried = true;
	FILE* f = fopen(kPath, "rb");
	if (!f) {
		fprintf(stderr, "[modelpak] %s not found: off\n", kPath);
		return;
	}
	modelpak::Header& hd = s_pak.hd;
	if (fread(&hd, sizeof hd, 1, f) != 1 || memcmp(hd.magic, modelpak::kMagic, 4) != 0 ||
	    hd.version != modelpak::kVersion) {
		fprintf(stderr, "[modelpak] %s: not a version %u pack: off\n", kPath, unsigned(modelpak::kVersion));
		fclose(f);
		return;
	}
	if (hd.layout != s_layout || hd.stageBytes != s_stageBytes || hd.tevBytes != s_tevBytes ||
	    hd.entryBytes != modelpak::entryBytes(s_stageBytes, s_tevBytes)) {
		fprintf(stderr, "[modelpak] %s: made by a build with other structures (layout %08lx, this one %08lx): off\n",
		        kPath, (unsigned long)hd.layout, (unsigned long)s_layout);
		fclose(f);
		return;
	}
	s_pak.index.resize(hd.models);
	if (hd.models && (fseek(f, long(hd.indexOff), SEEK_SET) != 0 ||
	                  fread(s_pak.index.data(), sizeof(modelpak::Index), hd.models, f) != hd.models)) {
		fprintf(stderr, "[modelpak] %s: index read failed: off\n", kPath);
		fclose(f);
		s_pak.index.clear();
		return;
	}
	s_pak.f = f;
	s_pak.ok = true;
	fprintf(stderr, "[modelpak] %s: %u models, %u-byte entries\n", kPath, unsigned(hd.models), unsigned(hd.entryBytes));
}

const modelpak::Index* findModel(uint64_t key, uint32_t size) {
	const modelpak::Index* b = s_pak.index.data();
	const modelpak::Index* e = b + s_pak.index.size();
	const modelpak::Index* it = std::lower_bound(b, e, key, [](const modelpak::Index& x, uint64_t k) { return x.key < k; });
	for (; it != e && it->key == key; ++it)
		if (it->size == size) return it;
	return nullptr;
}

}  // namespace

// gx3ds_backend.cpp: its structures' signature, before any model loads (GX3DS init).
extern "C" void GX3DS_ModelPakLayout(uint32_t layout, uint32_t stageBytes, uint32_t tevBytes) {
	s_layout = layout, s_stageBytes = stageBytes, s_tevBytes = tevBytes;
}

// Decomp patch 3ds-0104: J3DModelLoaderDataBase::load, on the game thread, before the loader reads
// the model (so the bytes are the file as loaded, host order: the port swapped them as the resource
// came in, as the tool does with port_endian_j3d).
extern "C" void SMS3DS_ModelLoad(const void* data, unsigned flags) {
	if (!GX3DS_ModelPakMode || !data) return;
	const uint8_t* p = static_cast<const uint8_t*>(data);
	if (memcmp(p, "2D3J", 4) != 0 && memcmp(p, "J3D2", 4) != 0) return;  // (the magic as a host word)
	uint32_t size;
	memcpy(&size, p + 8, 4);
	if (size < 0x20 || size > (32u << 20)) return;
	(void)flags;
	loadOnce();
	if (!s_pak.ok) return;
	uint32_t keyBytes = 0;
	const uint64_t key = modelpak::modelKey(p, size, gx::hashBytes, keyBytes);
	const modelpak::Index* ix = key ? findModel(key, keyBytes) : nullptr;
	if (!ix || ix->bytes < sizeof(modelpak::Record)) return;
	modelpak::Record hd;
	if (fseek(s_pak.f, long(ix->off), SEEK_SET) != 0 || fread(&hd, sizeof hd, 1, s_pak.f) != 1) return;
	const size_t bytes = size_t(hd.ncombiners) * s_pak.hd.entryBytes;
	if (!bytes || hd.combinersOff + bytes > ix->bytes) return;
	std::vector<uint8_t> rec(bytes);
	if (fseek(s_pak.f, long(ix->off + hd.combinersOff), SEEK_SET) != 0 || fread(rec.data(), 1, bytes, s_pak.f) != bytes) return;
	s_found++;
	std::lock_guard<std::mutex> lk(s_mu);
	s_pending.insert(s_pending.end(), rec.begin(), rec.end());
	s_have.store(true, std::memory_order_release);
}

namespace gx {

// The render thread, once a frame: the entries queued since, swapped out (false when none).
bool modelpakTake(std::vector<uint8_t>& out, uint32_t& entryBytes) {
	if (!s_have.load(std::memory_order_acquire)) return false;
	std::lock_guard<std::mutex> lk(s_mu);
	s_have.store(false, std::memory_order_relaxed);
	if (s_pending.empty()) return false;
	out.swap(s_pending);
	s_pending.clear();
	entryBytes = s_pak.hd.entryBytes;
	return true;
}

// The render thread's stage clear: what the stage left behind queued is dropped with its entries, and
// one line says how much of the pack the stage used (served: the backend's count of combiners used).
void modelpakStageClear(uint32_t served) {
	if (GX3DS_ModelPakMode)
		fprintf(stderr, "[modelpak] the stage just left: %lu models found, %lu combiners served\n", (unsigned long)s_found,
		        (unsigned long)served);
	s_found = 0;
	std::lock_guard<std::mutex> lk(s_mu);
	std::vector<uint8_t>().swap(s_pending);
	s_have.store(false, std::memory_order_relaxed);
}

}  // namespace gx
